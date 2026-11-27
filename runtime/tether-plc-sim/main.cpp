/* tether-plc-sim — L2 process-sim runner (doc 14 §1): publishes the
 * image as master, spawns the real tether-plc with --sim, then steps
 * a deterministic scenario — sim clock + %I writes in, %Q captures
 * out — and diffs expectations. Divergence is reported per step and
 * byte offset, exit 1 on any mismatch (TPLC_E_SIM_DIVERGENCE class).
 *
 * step-file line format:
 *   step <idx> time=<ns> [in <off>=<hex>[,<hex>..]] [expect <off>=<hex>..]
 *              [expectf <blob_off>=<hex>..]
 *              [shadow_load[@N]] [shadow_promote[@N]]
 *              [shadow_drop@N]
 *              [expect_shadow[@N] <off>=<hex>..]
 *   `expect` compares process-image %Q bytes; `expectf` reads back
 *   program-blob bytes through the ctl channel (DBG_READ), so field
 *   expectations like timer ET/CV values can be checked. expectf
 *   requires --ctl to point at a real socket path.
 *   Shadow directives (doc 19 §6): `shadow_load@N` loads the Nth
 *   --shadow package as a shadow candidate at the step boundary
 *   (bare `shadow_load` = @0); `expect_shadow@N` reconstructs that
 *   candidate's would-be %Q from the image plus the newest
 *   SHADOW_COMPARE entries (N is the SHADOW_LIST position, resolved
 *   to a uuid selector; bare = no selector, single-shadow only);
 *   `shadow_promote@N` commits the Nth candidate and drops its peers
 *   (bare = no selector, single-shadow only). Task suspension
 *   survives promotion, so the step-per-cycle contract holds.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/tplc_image.h>
#include "../../tools/ctl_client.h"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

static uint64_t mono_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* one ctl round-trip: send `type` with `plen` bytes, skip pushed
   event frames, return reply length or -1 on error. rbuf/rcap hold
   the reply payload.                                                    */
static int ctl_call(int fd, uint16_t type, const void* pl, uint32_t plen,
                    uint8_t* rbuf, uint32_t rcap) {
    if (ctl_send(fd, type, pl, plen) != 0) return -1;
    for (int tr = 0; tr < 8; tr++) {
        uint32_t len = rcap;
        uint16_t fl = 0;
        uint64_t req = 0;
        int t = ctl_recv(fd, rbuf, &len, &fl, &req);
        if (t < 0) return -1;
        if (t == type && !(fl & TPLC_CTL_F_ERROR))
            return (int)len;
        if (fl & TPLC_CTL_F_ERROR) return -2;
    }
    return -1;
}

struct ShadowExpect {
    int idx = -1;   /* SHADOW_LIST position; -1 = no selector */
    uint32_t off = 0;
    std::vector<uint8_t> bytes;
};

struct Step {
    uint32_t idx = 0;
    uint64_t time_ns = 0;
    int shadow_load = -1;          /* --shadow arg index, -1 = none */
    bool shadow_promote = false;
    int shadow_promote_idx = -1;   /* SHADOW_LIST pos, -1 = no sel */
    int shadow_drop = -1;          /* SHADOW_LIST pos, -1 = none */
    std::vector<std::pair<uint32_t,std::vector<uint8_t>>> in, expect,
                                                          expectf;
    std::vector<ShadowExpect> expect_shadow;
};

/* hex bytes, with or without separators: "0600" and "06,00" both
   mean two bytes (the comma form is what expectf emits) */
static bool hex_bytes(const std::string& s, std::vector<uint8_t>& out) {
    int hi = -1;
    for (char c : s) {
        if (c == ',' || c == ' ' || c == ':') continue;
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;
        if (hi < 0) {
            hi = v;
        } else {
            out.push_back((uint8_t)((hi << 4) | v));
            hi = -1;
        }
    }
    return hi < 0;
}

static bool parse_steps(const std::string& path,
                        std::vector<Step>& steps) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    Step cur;
    bool have = false;
    auto flush = [&] { if (have) steps.push_back(cur); cur = Step{}; };
    uint32_t ln = 0;
    while (std::getline(f, line)) {
        ln++;
        size_t h = line.find('#');
        if (h != std::string::npos) line.resize(h);
        std::istringstream is(line);
        std::string w;
        std::vector<std::string> t;
        while (is >> w) t.push_back(w);
        if (t.empty()) continue;
        if (t[0] != "step") { fprintf(stderr, "line %u: want step\n", ln); return false; }
        flush();
        have = true;
        cur.idx = (uint32_t)strtoul(t.size() > 1 ? t[1].c_str() : "0", 0, 0);
        for (size_t i = 2; i < t.size(); i++) {
            std::string& w2 = t[i];
            if (w2.compare(0, 5, "time=") == 0) {
                /* numeric ns, or a unit suffix: us/ms/s (checked
                   longest-first); strtoull alone would silently parse
                   "1s" as 1 ns and timers would never advance */
                const char* tv = w2.c_str() + 5;
                char* end = nullptr;
                uint64_t v = strtoull(tv, &end, 0);
                uint64_t mul = 1;
                if (end) {
                    if (strcmp(end, "ms") == 0) mul = 1000000ull;
                    else if (strcmp(end, "us") == 0) mul = 1000ull;
                    else if (strcmp(end, "ns") == 0) mul = 1;
                    else if (strcmp(end, "s") == 0) mul = 1000000000ull;
                }
                cur.time_ns = v * mul;
            } else if (w2 == "shadow_load" ||
                       w2.compare(0, 12, "shadow_load@") == 0) {
                cur.shadow_load = w2.size() > 12
                    ? atoi(w2.c_str() + 12) : 0;
            } else if (w2 == "shadow_promote" ||
                       w2.compare(0, 15, "shadow_promote@") == 0) {
                cur.shadow_promote = true;
                cur.shadow_promote_idx = w2.size() > 15
                    ? atoi(w2.c_str() + 15) : -1;
            } else if (w2.compare(0, 12, "shadow_drop@") == 0) {
                cur.shadow_drop = atoi(w2.c_str() + 12);
            } else if (w2 == "in" || w2 == "expect" || w2 == "expectf" ||
                       w2 == "expect_shadow" ||
                       w2.compare(0, 14, "expect_shadow@") == 0) {
                if (i + 1 >= t.size()) return false;
                std::string spec = t[++i];
                size_t eq = spec.find('=');
                if (eq == std::string::npos) return false;
                uint32_t off = (uint32_t)strtoul(spec.c_str(), 0, 0);
                std::vector<uint8_t> bytes;
                if (!hex_bytes(spec.substr(eq + 1), bytes)) {
                    fprintf(stderr, "line %u: bad hex\n", ln);
                    return false;
                }
                if (w2 == "in") {
                    cur.in.push_back({off, bytes});
                } else if (w2 == "expect") {
                    cur.expect.push_back({off, bytes});
                } else if (w2 == "expectf") {
                    cur.expectf.push_back({off, bytes});
                } else {
                    ShadowExpect se;
                    se.idx = w2.size() > 14 ? atoi(w2.c_str() + 14) : -1;
                    se.off = off;
                    se.bytes = std::move(bytes);
                    cur.expect_shadow.push_back(std::move(se));
                }
            }
        }
    }
    flush();
    return true;
}

/* resolve SHADOW_LIST[idx] to its 16-byte program uuid so the sim
   can address a specific candidate through the [sel] tail        */
static bool shadow_uuid(int fd, int idx, uint8_t uuid[16]) {
    uint8_t rb[64 * 1024];
    int n = ctl_call(fd, TPLC_OP_SHADOW_LIST, nullptr, 0,
                     rb, sizeof rb);
    if (n < 4) return false;
    uint32_t cnt;
    memcpy(&cnt, rb, 4);
    size_t esz = sizeof(TplcCtlShadowStatus);
    if ((size_t)n < 4 + (size_t)cnt * esz ||
        idx < 0 || (uint32_t)idx >= cnt)
        return false;
    memcpy(uuid, rb + 4 + (size_t)idx * esz, 16);
    return true;
}

/* append the {u16 slen=16, uuid} selector tail to a request      */
static void append_uuid_sel(std::vector<uint8_t>& rq,
                            const uint8_t uuid[16]) {
    uint16_t sl = 16;
    rq.insert(rq.end(), (uint8_t*)&sl, (uint8_t*)&sl + 2);
    rq.insert(rq.end(), uuid, uuid + 16);
}

int main(int argc, char** argv) {
    std::string image_path, pkg_path, steps_path, plc_bin;
    std::vector<std::string> shadow_pkgs;
    std::string dump_q_path, ctl_path = "none";
    uint32_t in_size = 64, out_size = 64;
    int wait_running_ms = 5000;
    int hold_ms = 0;
    int settle_ms = 0;
    int scan_mode = 0;   /* --scan: one ctl TASK_STEP per step      */
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if      (a == "--image")  image_path = argv[++i];
        else if (a == "--package") pkg_path   = argv[++i];
        else if (a == "--steps")  steps_path  = argv[++i];
        else if (a == "--plc")    plc_bin     = argv[++i];
        else if (a == "--ctl")    ctl_path    = argv[++i];
        else if (a == "--shadow") shadow_pkgs.push_back(argv[++i]);
        else if (a == "--dump-q") dump_q_path = argv[++i];
        else if (a == "--hold-ms") hold_ms    = atoi(argv[++i]);
        else if (a == "--settle-ms") settle_ms = atoi(argv[++i]);
        else if (a == "--scan")   scan_mode  = 1;
        else if (a == "--in")     in_size     = (uint32_t)strtoul(argv[++i],0,0);
        else if (a == "--out")    out_size    = (uint32_t)strtoul(argv[++i],0,0);
        else if (a == "--help" || a == "-h") {
            fprintf(stderr,
                "usage: %s --image X --package P --steps F "
                "[--plc PATH] [--ctl PATH] [--shadow PKG]... "
                "[--in N] [--out N] [--dump-q FILE] "
                "[--scan] [--settle-ms N] [--hold-ms N]\n",
                argv[0]);
            return 0;
        }
    }
    if (image_path.empty() || pkg_path.empty() || steps_path.empty()) {
        fprintf(stderr, "--image, --package, --steps required\n");
        return 2;
    }
    if (plc_bin.empty()) plc_bin = "./build/tether-plc";

    std::vector<Step> steps;
    if (!parse_steps(steps_path, steps)) {
        fprintf(stderr, "sim: cannot parse %s\n", steps_path.c_str());
        return 1;
    }

    TplcImage img;
    if (tplc_image_create(&img, image_path.c_str(), in_size, out_size)) {
        fprintf(stderr, "sim: image create failed\n");
        return 1;
    }
    tplc_image_set_master_status(&img, TPLC_IMG_MASTER_RUN);

    pid_t pid = fork();
    if (pid == 0) {
        if (scan_mode)
            execlp(plc_bin.c_str(), plc_bin.c_str(),
                   "--image", image_path.c_str(),
                   "--package", pkg_path.c_str(),
                   "--ctl", ctl_path.c_str(), "--sim", "--stopped",
                   (char*)nullptr);
        else
            execlp(plc_bin.c_str(), plc_bin.c_str(),
                   "--image", image_path.c_str(),
                   "--package", pkg_path.c_str(),
                   "--ctl", ctl_path.c_str(), "--sim", (char*)nullptr);
        _exit(127);
    }
    if (pid < 0) { fprintf(stderr, "sim: fork failed\n"); return 1; }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    /* wait for plc RUN */
    int rc = 1;
    uint64_t t0 = mono_ns();
    while (mono_ns() - t0 < (uint64_t)wait_running_ms * 1000000ull) {
        if (tplc_image_plc_status(&img) == TPLC_IMG_PLC_RUN) break;
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            fprintf(stderr, "sim: plc exited during startup\n");
            goto out;
        }
        usleep(5000);
    }
    if (tplc_image_plc_status(&img) != TPLC_IMG_PLC_RUN) {
        fprintf(stderr, "sim: plc never reached RUN\n");
        goto out;
    }
    fprintf(stderr, "sim: plc running, %zu steps\n", steps.size());

    {
        uint32_t divergent = 0;
        int ctl_fd = -1;   /* lazy ctl connection for expectf/scan */
        auto ctl_ensure = [&]() -> int {
            if (ctl_fd < 0 && ctl_path != "none") {
                ctl_fd = ctl_connect(ctl_path.c_str(), 3000);
                if (ctl_fd >= 0 &&
                    ctl_hello(ctl_fd, "tether-plc-sim") != 0) {
                    close(ctl_fd);
                    ctl_fd = -1;
                }
            }
            return ctl_fd;
        };
        /* scan mode: the plc was spawned --stopped, so no task has
           run yet. Suspend task 0 first (registered at load, holds
           through start), then START — the program comes up with the
           task already held, so the scenario's first TASK_STEP is
           exactly cycle 0 with no free-run race                 */
        if (scan_mode) {
            uint8_t rb[64];
            uint32_t idx = 0;
            if (ctl_ensure() < 0 ||
                ctl_call(ctl_fd, TPLC_OP_TASK_SUSPEND, &idx, 4,
                         rb, sizeof rb) < 0 ||
                ctl_call(ctl_fd, TPLC_OP_PROG_START, nullptr, 0,
                         rb, sizeof rb) < 0) {
                fprintf(stderr, "sim: --scan needs a live ctl "
                        "socket and a suspendable task\n");
                goto out;
            }
        }
        /* settle window: the plc is up but the sim clock is still 0,
           so ctl clients can arm watches/traces before the scenario
           runs                                                    */
        if (settle_ms > 0) usleep((useconds_t)settle_ms * 1000);
        std::ofstream dump_q;
        if (!dump_q_path.empty()) {
            dump_q.open(dump_q_path);
            if (!dump_q) {
                fprintf(stderr, "sim: cannot open %s\n",
                        dump_q_path.c_str());
                goto out;
            }
        }
        std::vector<uint8_t> obuf(out_size);
        /* TASK_STEP is a mutating ctl op: the runtime rate-limits them
           (20/s, burst 40). Pace scan steps under the limit or every
           step past the burst is denied. */
        uint64_t last_taskstep_ns = 0;
        for (auto& s : steps) {
            if (g_stop) break;
            uint64_t seq0 = tplc_img_load_u64(&img.hdr->out_seq);
            /* shadow ops run on the step boundary BEFORE the clock
               advances: the plc loop is free-running, so publishing
               the new instant first would let it scan the shadow at
               that instant ahead of a promote meant for it        */
            if (s.shadow_load >= 0) {
                if ((size_t)s.shadow_load >= shadow_pkgs.size() ||
                    ctl_ensure() < 0) {
                    fprintf(stderr, "step %u: shadow_load needs "
                            "--shadow[@N] and --ctl\n", s.idx);
                    divergent++;
                    continue;
                }
                const std::string& sp = shadow_pkgs[s.shadow_load];
                uint16_t plen = (uint16_t)sp.size();
                std::vector<uint8_t> rq(2 + plen), rb(512);
                memcpy(rq.data(), &plen, 2);
                memcpy(rq.data() + 2, sp.data(), plen);
                if (ctl_call(ctl_fd, TPLC_OP_SHADOW_LOAD, rq.data(),
                             (uint32_t)rq.size(), rb.data(),
                             (uint32_t)rb.size()) < 0) {
                    fprintf(stderr, "step %u: SHADOW_LOAD failed\n",
                            s.idx);
                    divergent++;
                    continue;
                }
            }
            if (s.shadow_promote) {
                uint8_t rb[128];
                std::vector<uint8_t> rq;
                if (s.shadow_promote_idx >= 0) {
                    uint8_t uuid[16];
                    if (ctl_ensure() < 0 ||
                        !shadow_uuid(ctl_fd, s.shadow_promote_idx,
                                     uuid)) {
                        fprintf(stderr, "step %u: shadow_promote@%d "
                                "cannot resolve SHADOW_LIST\n",
                                s.idx, s.shadow_promote_idx);
                        divergent++;
                        continue;
                    }
                    append_uuid_sel(rq, uuid);
                }
                if (ctl_ensure() < 0 ||
                    ctl_call(ctl_fd, TPLC_OP_SHADOW_PROMOTE,
                             rq.empty() ? nullptr : rq.data(),
                             (uint32_t)rq.size(),
                             rb, sizeof rb) < 0) {
                    fprintf(stderr, "step %u: SHADOW_PROMOTE failed\n",
                            s.idx);
                    divergent++;
                    continue;
                }
                /* adoption carries the suspended-task set across —
                   the next TASK_STEP stays exactly one cycle       */
            }
            if (s.shadow_drop >= 0) {
                uint8_t rb[128];
                std::vector<uint8_t> rq;
                uint8_t uuid[16];
                if (ctl_ensure() < 0 ||
                    !shadow_uuid(ctl_fd, s.shadow_drop, uuid)) {
                    fprintf(stderr, "step %u: shadow_drop@%d cannot "
                            "resolve SHADOW_LIST\n",
                            s.idx, s.shadow_drop);
                    divergent++;
                    continue;
                }
                append_uuid_sel(rq, uuid);
                if (ctl_call(ctl_fd, TPLC_OP_SHADOW_DROP,
                             rq.data(), (uint32_t)rq.size(),
                             rb, sizeof rb) < 0) {
                    fprintf(stderr, "step %u: SHADOW_DROP failed\n",
                            s.idx);
                    divergent++;
                    continue;
                }
            }
            tplc_image_sim_set_now(&img, s.time_ns);
            tplc_image_master_heartbeat(&img, mono_ns());
            for (auto& [off, bytes] : s.in)
                tplc_image_write_inputs(&img, bytes.data(), off,
                                        (uint32_t)bytes.size());
            if (scan_mode) {
                uint8_t rq[8], rb[64];
                uint32_t zero = 0, one = 1;
                memcpy(rq, &zero, 4);
                memcpy(rq + 4, &one, 4);
                if (last_taskstep_ns) {
                    uint64_t dt = mono_ns() - last_taskstep_ns;
                    if (dt < 60000000ull) usleep((useconds_t)(60000000ull - dt) / 1000);
                }
                last_taskstep_ns = mono_ns();
                if (ctl_call(ctl_fd, TPLC_OP_TASK_STEP, rq, sizeof rq,
                             rb, sizeof rb) < 0) {
                    fprintf(stderr, "step %u: TASK_STEP failed\n",
                            s.idx);
                    divergent++;
                    continue;
                }
            }
            /* wait for the plc to commit at least one new scan */
            uint64_t wt = mono_ns();
            while (tplc_img_load_u64(&img.hdr->out_seq) == seq0 &&
                   mono_ns() - wt < 2000000000ull)
                usleep(500);
            /* seqlock reads can lose to a fast-scanning plc — retry
               transient SEQ_EXHAUSTED/EPOCH a bounded number of times
               before calling the step divergent */
            int rc2 = -1;
            for (int att = 0; att < 200; att++) {
                rc2 = tplc_image_read_outputs(&img, obuf.data(), 0,
                                              out_size);
                if (rc2 == 0 ||
                    (rc2 != TPLC_E_IMG_SEQ_EXHAUSTED &&
                     rc2 != TPLC_E_IMG_EPOCH))
                    break;
                usleep(1000);
            }
            if (rc2 != 0) {
                fprintf(stderr, "step %u: read_outputs rc=%d\n",
                        s.idx, rc2);
                divergent++;
                continue;
            }
            if (dump_q) {
                dump_q << "step " << s.idx << " ";
                for (uint32_t j = 0; j < out_size; j++)
                    dump_q << std::hex << std::setw(2)
                           << std::setfill('0') << (int)obuf[j];
                dump_q << "\n";
            }
            for (auto& [off, exp] : s.expect) {
                if (off + exp.size() > out_size) continue;
                if (memcmp(obuf.data() + off, exp.data(),
                           exp.size()) != 0) {
                    divergent++;
                    fprintf(stderr,
                            "step %u: DIVERGENT out[%u] expected ",
                            s.idx, off);
                    for (auto b : exp) fprintf(stderr, "%02x", b);
                    fprintf(stderr, " got ");
                    for (size_t k = 0; k < exp.size(); k++)
                        fprintf(stderr, "%02x", obuf[off + k]);
                    fprintf(stderr, "\n");
                }
            }
            /* shadow %Q reconstruction (doc 19 §6): the candidate's
               would-be outputs = image %Q overlaid with the newest
               compare-cycle diff entries. Entries group by SHADOW_LIST
               index; each group gets its own SELECTed compare.     */
            if (!s.expect_shadow.empty()) {
                if (ctl_ensure() < 0) {
                    fprintf(stderr, "step %u: expect_shadow needs "
                                    "--ctl\n", s.idx);
                    divergent += (uint32_t)s.expect_shadow.size();
                } else {
                    std::vector<int> idxs;
                    for (auto& se : s.expect_shadow)
                        if (std::find(idxs.begin(), idxs.end(),
                                      se.idx) == idxs.end())
                            idxs.push_back(se.idx);
                    std::sort(idxs.begin(), idxs.end());
                    for (int eidx : idxs) {
                        uint8_t uuid[16];
                        std::vector<uint8_t> rq(4);
                        uint32_t mx = 256;
                        memcpy(rq.data(), &mx, 4);
                        if (eidx >= 0) {
                            if (!shadow_uuid(ctl_fd, eidx, uuid)) {
                                fprintf(stderr, "step %u: "
                                        "expect_shadow@%d cannot "
                                        "resolve SHADOW_LIST\n",
                                        s.idx, eidx);
                                divergent++;
                                continue;
                            }
                            append_uuid_sel(rq, uuid);
                        }
                        uint8_t rb[64 * 1024];
                        int clen = ctl_call(ctl_fd,
                                            TPLC_OP_SHADOW_COMPARE,
                                            rq.data(),
                                            (uint32_t)rq.size(),
                                            rb, sizeof rb);
                        uint32_t nd = 0;
                        if (clen >= 4) memcpy(&nd, rb, 4);
                        uint32_t ngrp = 0;
                        for (auto& se : s.expect_shadow)
                            if (se.idx == eidx) ngrp++;
                        if (clen < 4 ||
                            clen < (int)(4 + nd * 84)) {
                            fprintf(stderr, "step %u: SHADOW_COMPARE"
                                    "@%d rc=%d\n", s.idx, eidx,
                                    clen);
                            divergent += ngrp;
                            continue;
                        }
                        /* entries past the newest compare cycle are
                           stale — keep only cycle == max          */
                        uint64_t maxc = 0;
                        for (uint32_t k = 0; k < nd; k++) {
                            uint64_t c;
                            memcpy(&c, rb + 4 + k * 84, 8);
                            if (c > maxc) maxc = c;
                        }
                        for (auto& se : s.expect_shadow) {
                            if (se.idx != eidx) continue;
                            uint32_t off = se.off;
                            auto& exp = se.bytes;
                            for (size_t j = 0; j < exp.size(); j++) {
                                if (off + j >= out_size) break;
                                uint8_t got = obuf[off + j];
                                for (uint32_t k = 0; k < nd; k++) {
                                    const uint8_t* e = rb + 4 + k * 84;
                                    uint64_t c, io; uint32_t l;
                                    memcpy(&c, e, 8);
                                    memcpy(&io, e + 8, 8);
                                    memcpy(&l, e + 16, 4);
                                    if (c != maxc ||
                                        off + j < io ||
                                        off + j >= io + l)
                                        continue;
                                    got = e[20 + 32 + (off + j - io)];
                                    break;
                                }
                                if (got != exp[j]) {
                                    divergent++;
                                    fprintf(stderr, "step %u: "
                                            "DIVERGENT shadow@%d[%u]"
                                            " expected %02x got %02x\n",
                                            s.idx, eidx,
                                            off + (uint32_t)j,
                                            exp[j], got);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            /* blob-field expectations via ctl DBG_READ */
            if (!s.expectf.empty()) {
                if (ctl_ensure() < 0) {
                    fprintf(stderr, "step %u: expectf needs a live "
                                    "ctl socket (--ctl)\n", s.idx);
                    divergent += (uint32_t)s.expectf.size();
                } else {
                    for (auto& [off, exp] : s.expectf) {
                        uint8_t rq[12], rb[4096];
                        uint64_t off64 = off;
                        uint32_t rl = (uint32_t)exp.size();
                        memcpy(rq, &off64, 8);
                        memcpy(rq + 8, &rl, 4);
                        int blen = ctl_call(ctl_fd, TPLC_OP_DBG_READ,
                                            rq, sizeof rq, rb,
                                            sizeof rb);
                        if (blen == (int)exp.size() &&
                            memcmp(rb, exp.data(), exp.size()) == 0)
                            continue;
                        divergent++;
                        fprintf(stderr, "step %u: DIVERGENT field[%u] "
                                        "expected ", s.idx, off);
                        for (auto b : exp) fprintf(stderr, "%02x", b);
                        fprintf(stderr, " got ");
                        if (blen > 0)
                            for (int k = 0;
                                 k < blen && k < (int)exp.size(); k++)
                                fprintf(stderr, "%02x", rb[k]);
                        else
                            fprintf(stderr, "<dbg-read rc=%d>", blen);
                        fprintf(stderr, "\n");
                    }
                }
            }
            int st;
            if (waitpid(pid, &st, WNOHANG) == pid) {
                fprintf(stderr, "step %u: plc died\n", s.idx);
                divergent++;
                break;
            }
        }
        if (divergent == 0) {
            fprintf(stderr, "sim: %zu steps all matched\n",
                    steps.size());
            rc = 0;
        } else {
            fprintf(stderr, "sim: %u divergent check(s)\n", divergent);
        }
        /* keep the plc alive so external ctl clients can inspect
           the frozen post-scenario state (debug-plane parity) */
        if (hold_ms > 0) usleep((useconds_t)hold_ms * 1000);
        if (ctl_fd >= 0) close(ctl_fd);
    }

out:
    kill(pid, SIGTERM);
    int st;
    for (int i = 0; i < 100 && waitpid(pid, &st, WNOHANG) == 0; i++)
        usleep(20000);
    if (waitpid(pid, &st, WNOHANG) == 0) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
    tplc_image_close(&img);
    tplc_image_unlink(image_path.c_str());
    return rc;
}
