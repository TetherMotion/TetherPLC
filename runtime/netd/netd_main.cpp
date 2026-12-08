/* netd_main.cpp — tplc-netd: the out-of-sandbox network helper.
 *
 * Spawned by tether-plc/-sim BEFORE installSandbox over a
 * SOCK_STREAM socketpair; speaks the framed ABI of netd_proto.h
 * and executes HTTP(S) jobs with libcurl. Deliberately small and
 * fixed: no dynamic loading, no config files, no scripting —
 * the whole network/TLS attack surface of the PLC runtime is
 * confined to this process.
 *
 * Single-threaded: poll() on the control socket with a timeout
 * clamped from curl_multi_timeout; curl_multi_perform is never
 * starved and control frames are handled within milliseconds.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "netd_proto.h"

#include <curl/curl.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>

#include <poll.h>
#include <unistd.h>

namespace {

constexpr size_t SPILL_CAP = 256 * 1024;
constexpr size_t TXQ_CAP = 512 * 1024;

/* ---------------- framed control IO ---------------- */

int ctrl_fd = -1;
std::vector<uint8_t> txq;       /* pending output bytes            */
size_t txq_off = 0;
uint8_t rxb[NETD_MAX_FRAME];
size_t rx_len = 0;

void queue_frame(uint16_t type, uint32_t id, const void* payload,
                 uint32_t len) {
    if (txq.size() - txq_off + len + sizeof(netd_frame_hdr) > TXQ_CAP)
        return;   /* helper overload: drop — the job will time out */
    netd_frame_hdr h{len, type, 0, id};
    const uint8_t* hp = reinterpret_cast<const uint8_t*>(&h);
    txq.insert(txq.end(), hp, hp + sizeof(h));
    if (payload && len) {
        const uint8_t* pp = static_cast<const uint8_t*>(payload);
        txq.insert(txq.end(), pp, pp + len);
    }
}

/* returns bytes written or -1; never blocks */
ssize_t flush_txq() {
    while (txq_off < txq.size()) {
        ssize_t n = write(ctrl_fd, txq.data() + txq_off,
                          txq.size() - txq_off);
        if (n > 0) { txq_off += size_t(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return -1;
    }
    if (txq_off == txq.size()) { txq.clear(); txq_off = 0; }
    else if (txq_off > 4096) {
        txq.erase(txq.begin(), txq.begin() + long(txq_off));
        txq_off = 0;
    }
    return 0;
}

/* ---------------- jobs ---------------- */

struct Job {
    CURL* easy = nullptr;
    curl_slist* hdrs = nullptr;
    /* response header capture (reset per status line) */
    std::string hdr_cap;
    bool hdr_done = false;
    bool meta_sent = false;
    uint32_t http_code = 0;
    /* download: spill ring + credit */
    std::vector<uint8_t> spill;
    uint32_t credit = 0;
    bool write_paused = false;
    bool finishing = false;
    bool done_sent = false;
    int result = 0;
    /* upload: feed ring */
    std::vector<uint8_t> up;
    bool feed_end = false;
    bool read_paused = false;
    bool streaming_body = false;
};

std::unordered_map<uint32_t, Job> jobs;
CURLM* multi = nullptr;

size_t write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t len = size * nmemb;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
    if (j->spill.size() + len > SPILL_CAP) {
        j->write_paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    j->spill.insert(j->spill.end(), p, p + len);
    return len;
}

size_t read_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t cap = size * nmemb;
    if (cap == 0) return 0;
    if (!j->up.empty()) {
        const size_t n = j->up.size() < cap ? j->up.size() : cap;
        memcpy(ptr, j->up.data(), n);
        j->up.erase(j->up.begin(), j->up.begin() + long(n));
        return n;
    }
    if (j->feed_end) return 0;
    j->read_paused = true;
    return CURL_READFUNC_PAUSE;
}

size_t header_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t len = size * nmemb;
    if (len >= 5 && memcmp(ptr, "HTTP/", 5) == 0) {
        j->hdr_cap.clear();   /* new response block — keep the last */
        j->hdr_done = false;
    } else if (len == 2 && memcmp(ptr, "\r\n", 2) == 0) {
        j->hdr_done = true;
    }
    if (j->hdr_cap.size() + len < 8192)
        j->hdr_cap.append(ptr, len);
    return len;
}

/* drain spill -> DATA frames within credit */
void drain_job(Job& j, uint32_t id) {
    while (!j.spill.empty() && j.credit > 0) {
        size_t n = j.spill.size() < size_t(j.credit)
                       ? j.spill.size() : size_t(j.credit);
        if (n > 61440) n = 61440;   /* stay well under frame cap */
        queue_frame(NETD_MSG_DATA, id, j.spill.data(), uint32_t(n));
        j.credit -= uint32_t(n);
        j.spill.erase(j.spill.begin(), j.spill.begin() + long(n));
    }
    if (!j.spill.empty() && j.credit == 0 && j.write_paused) {
        /* wait for credit — already paused */
    } else if (j.write_paused && j.spill.size() < SPILL_CAP / 2) {
        j.write_paused = false;
        curl_easy_pause(j.easy, CURLPAUSE_RECV_CONT);
    }
    (void)id;
    /* completion: only report DONE once the spill is drained so no
       tail bytes are lost */
    if (j.finishing && j.spill.empty() && !j.done_sent) {
        struct {
            int32_t result;
            int32_t err;
            uint32_t code;
        } d{ j.result == CURLE_OK ? 0 : 1,
             j.result == CURLE_OK ? 0 : j.result, j.http_code };
        queue_frame(NETD_MSG_DONE, id, &d, sizeof(d));
        j.done_sent = true;
    }
}

void emit_meta(Job& j, uint32_t id) {
    if (j.meta_sent) return;
    long code = 0;
    curl_easy_getinfo(j.easy, CURLINFO_RESPONSE_CODE, &code);
    j.http_code = uint32_t(code);
    if (code == 0 || !j.hdr_done) return;   /* headers not complete */
    /* a bare response (HEAD/204/304) may complete without the empty
       line — finishing jobs emit META regardless */
    (void)0;
    /* headers blob: strip the status line for the client? keep it —
       full capture is more useful for diagnostics */
    uint32_t hlen = uint32_t(j.hdr_cap.size());
    std::vector<uint8_t> pl(8 + hlen);
    memcpy(pl.data(), &code, 4);
    memcpy(pl.data() + 4, &hlen, 4);
    memcpy(pl.data() + 8, j.hdr_cap.data(), hlen);
    queue_frame(NETD_MSG_META, id, pl.data(), uint32_t(pl.size()));
    j.meta_sent = true;
}

void drop_job(uint32_t id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    Job& j = it->second;
    if (j.easy) {
        curl_multi_remove_handle(multi, j.easy);
        curl_easy_cleanup(j.easy);
    }
    if (j.hdrs) curl_slist_free_all(j.hdrs);
    jobs.erase(it);
}

/* ---------------- SUBMIT parsing ---------------- */

struct SubmitSpec {
    uint32_t timeout_ms = 30000;
    uint32_t tls_flags = 0;
    uint32_t body_mode = 0;
    uint32_t dl_credit = 16384;
    std::string method, url, hdrs, body;
    bool ok = false;
};

SubmitSpec parse_submit(const uint8_t* p, uint32_t len) {
    SubmitSpec s;
    if (len < 16) return s;
    memcpy(&s.timeout_ms, p, 4);
    memcpy(&s.tls_flags, p + 4, 4);
    memcpy(&s.body_mode, p + 8, 4);
    memcpy(&s.dl_credit, p + 12, 4);
    const uint8_t* end = p + len;
    p += 16;
    auto take = [&](uint32_t width) -> std::string {
        if (p + width > end) throw 0;
        uint32_t n = 0;
        memcpy(&n, p, width == 2 ? 2 : 4);
        if (width == 2) n &= 0xffff;
        p += width;
        if (p + n > end) throw 0;
        std::string out(reinterpret_cast<const char*>(p), n);
        p += n;
        return out;
    };
    try {
        s.method = take(2);
        s.url = take(4);
        s.hdrs = take(4);
        s.body = take(4);
        s.ok = !s.method.empty() && !s.url.empty();
    } catch (...) {
        s.ok = false;
    }
    return s;
}

void reject(uint32_t id, int32_t reason) {
    queue_frame(NETD_MSG_REJECT, id, &reason, sizeof(reason));
}

void handle_submit(uint32_t id, const uint8_t* p, uint32_t len) {
    if (jobs.count(id)) { reject(id, -3); return; }
    SubmitSpec s = parse_submit(p, len);
    if (!s.ok) { reject(id, -1); return; }
    if (s.timeout_ms == 0 || s.timeout_ms > 300000) s.timeout_ms = 30000;

    Job j;
    j.easy = curl_easy_init();
    if (!j.easy) { reject(id, -2); return; }
    j.credit = s.dl_credit;
    j.streaming_body = s.body_mode == 1;
    if (!s.body.empty())
        j.up.assign(s.body.begin(), s.body.end());

    curl_easy_setopt(j.easy, CURLOPT_URL, s.url.c_str());
    curl_easy_setopt(j.easy, CURLOPT_CUSTOMREQUEST, s.method.c_str());
    curl_easy_setopt(j.easy, CURLOPT_TIMEOUT_MS, long(s.timeout_ms));
    curl_easy_setopt(j.easy, CURLOPT_CONNECTTIMEOUT_MS,
                     long(s.timeout_ms < 10000 ? s.timeout_ms : 10000));
    curl_easy_setopt(j.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(j.easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(j.easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(j.easy, CURLOPT_HEADERFUNCTION, header_cb);
    if (s.tls_flags & 1u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYPEER, 0L);
    if (s.tls_flags & 2u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYHOST, 0L);

    /* request headers */
    if (!s.hdrs.empty()) {
        std::string cur;
        for (char c : s.hdrs) {
            if (c == '\n') {
                while (!cur.empty() && cur.back() == '\r') cur.pop_back();
                if (!cur.empty())
                    j.hdrs = curl_slist_append(j.hdrs, cur.c_str());
                cur.clear();
            } else {
                cur += c;
            }
        }
        while (!cur.empty() && cur.back() == '\r') cur.pop_back();
        if (!cur.empty())
            j.hdrs = curl_slist_append(j.hdrs, cur.c_str());
        if (j.hdrs) curl_easy_setopt(j.easy, CURLOPT_HTTPHEADER, j.hdrs);
    }

    if (s.body_mode == 1) {
        /* streamed request body: chunked transfer encoding. suppress
           Expect: 100-continue — scan-fed bodies are small and the
           one-second continue wait dominates transaction latency */
        j.hdrs = curl_slist_append(j.hdrs, "Expect:");
        curl_easy_setopt(j.easy, CURLOPT_HTTPHEADER, j.hdrs);
        curl_easy_setopt(j.easy, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(j.easy, CURLOPT_READFUNCTION, read_cb);
        curl_easy_setopt(j.easy, CURLOPT_HTTP_VERSION,
                         long(CURL_HTTP_VERSION_1_1));
    }

    auto res = jobs.emplace(id, std::move(j));
    Job& stored = res.first->second;
    curl_easy_setopt(stored.easy, CURLOPT_WRITEDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_HEADERDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_READDATA, &stored);
    if (curl_multi_add_handle(multi, stored.easy) != CURLM_OK) {
        drop_job(id);
        reject(id, -2);
    }
}

void handle_frame(uint16_t type, uint32_t id, const uint8_t* p,
                  uint32_t len) {
    switch (type) {
    case NETD_MSG_SUBMIT:
        handle_submit(id, p, len);
        break;
    case NETD_MSG_FEED: {
        auto it = jobs.find(id);
        if (it == jobs.end()) break;
        it->second.up.insert(it->second.up.end(), p, p + len);
        if (it->second.read_paused) {
            it->second.read_paused = false;
            curl_easy_pause(it->second.easy, CURLPAUSE_CONT);
        }
        break;
    }
    case NETD_MSG_FEED_END: {
        auto it = jobs.find(id);
        if (it == jobs.end()) break;
        it->second.feed_end = true;
        if (it->second.read_paused) {
            it->second.read_paused = false;
            curl_easy_pause(it->second.easy, CURLPAUSE_CONT);
        }
        break;
    }
    case NETD_MSG_ABORT:
        drop_job(id);
        break;
    case NETD_MSG_CREDIT: {
        auto it = jobs.find(id);
        if (it == jobs.end() || len < 4) break;
        uint32_t add = 0;
        memcpy(&add, p, 4);
        it->second.credit += add;
        drain_job(it->second, id);
        break;
    }
    default:
        break;
    }
}

/* pull complete frames out of rxb */
void process_rx() {
    for (;;) {
        if (rx_len < sizeof(netd_frame_hdr)) return;
        netd_frame_hdr h;
        memcpy(&h, rxb, sizeof(h));
        if (h.len > NETD_MAX_FRAME) {
            fprintf(stderr, "tplc-netd: oversize frame %u — exit\n", h.len);
            exit(2);
        }
        if (rx_len < sizeof(h) + h.len) return;
        handle_frame(h.type, h.id, rxb + sizeof(h), h.len);
        rx_len -= sizeof(h) + h.len;
        memmove(rxb, rxb + sizeof(h) + h.len, rx_len);
    }
}

} /* namespace */

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-netd <control-fd>\n");
        return 2;
    }
    ctrl_fd = atoi(argv[1]);
    if (ctrl_fd <= 0) return 2;

    curl_global_init(CURL_GLOBAL_DEFAULT);
    multi = curl_multi_init();
    if (!multi) return 2;

    uint32_t ver = NETD_ABI_VERSION;
    queue_frame(NETD_MSG_HELLO_ACK, 0, &ver, sizeof(ver));
    flush_txq();

    for (;;) {
        /* with live jobs poll tightly: a paused upload resumed by a
           feed has no socket event to wake us, and a 100ms floor
           multiplies into seconds of scan-visible latency */
        int timeout_ms = jobs.empty() ? 100 : 2;
        long ct = 0;
        if (curl_multi_timeout(multi, &ct) == CURLM_OK && ct >= 0) {
            int cap = jobs.empty() ? 100 : 2;
            timeout_ms = ct > cap ? cap : int(ct) + 1;
        }
        if (!txq.empty()) timeout_ms = 0;

        /* poll the control fd AND curl's transfer sockets — without
           the curl fds every network round trip would stall until
           the poll timeout expired */
        struct pollfd pfds[64];
        nfds_t np = 0;
        pfds[np++] = { ctrl_fd, POLLIN, 0 };
        fd_set cr, cw, ce;
        FD_ZERO(&cr); FD_ZERO(&cw); FD_ZERO(&ce);
        int maxfd = -1;
        curl_multi_fdset(multi, &cr, &cw, &ce, &maxfd);
        for (int f = 0; f <= maxfd && np < 64; f++) {
            short ev = 0;
            if (FD_ISSET(f, &cr)) ev |= POLLIN;
            if (FD_ISSET(f, &cw)) ev |= POLLOUT;
            if (ev) pfds[np++] = { f, ev, 0 };
        }
        int pr = poll(pfds, np, timeout_ms);
        if (pr < 0 && errno != EINTR) break;
        struct pollfd pfd = pfds[0];

        if (pfd.revents & POLLIN) {
            if (rx_len + 4096 > sizeof(rxb)) {
                fprintf(stderr, "tplc-netd: rx overflow — exit\n");
                return 2;
            }
            ssize_t n = read(ctrl_fd, rxb + rx_len, 4096);
            if (n == 0) break;          /* parent gone — exit      */
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
            if (n > 0) { rx_len += size_t(n); process_rx(); }
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

        int running = 0;
        curl_multi_perform(multi, &running);
        for (;;) {
            int left = 0;
            CURLMsg* msg = curl_multi_info_read(multi, &left);
            if (!msg) break;
            if (msg->msg != CURLMSG_DONE) continue;
            for (auto& kv : jobs) {
                if (kv.second.easy != msg->easy_handle) continue;
                kv.second.finishing = true;
                kv.second.result = int(msg->data.result);
                curl_multi_remove_handle(multi, kv.second.easy);
                /* keep the easy handle for getinfo; re-pump drain */
            }
        }
        for (auto& kv : jobs) {
            emit_meta(kv.second, kv.first);
            drain_job(kv.second, kv.first);
        }
        /* retire jobs once DONE is queued */
        for (auto it = jobs.begin(); it != jobs.end();) {
            if (it->second.done_sent) {
                uint32_t id = it->first;
                (void)id;
                if (it->second.easy) {
                    curl_easy_cleanup(it->second.easy);
                    it->second.easy = nullptr;
                }
                if (it->second.hdrs) {
                    curl_slist_free_all(it->second.hdrs);
                    it->second.hdrs = nullptr;
                }
                it = jobs.erase(it);
            } else {
                ++it;
            }
        }
        if (flush_txq() < 0) break;
    }
    return 0;
}
