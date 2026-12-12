/* tether-plc — the PLC runtime process (P0-07 slice of plan doc 04).
 * Attaches to the SHM process image (plc role), loads a program
 * module, schedules its tasks, publishes heartbeats/status, and
 * serves the control channel. SPDX-License-Identifier:
 * Apache-2.0 OR MPL-2.0 */

#include <tplc/tplc_abi.h>
#include <tplc/tplc_image.h>
#include <tplc/tplc_ctl.h>
#include <tplc/tplc_mqtt.h>
#include <tplc/host/Module.hpp>
#include <tplc/host/EmbeddedPackage.hpp>
#include <tplc/host/ElfScan.hpp>
#include <tplc/pkg/Package.hpp>
#include <tplc/host/Program.hpp>
#include <tplc/host/Scheduler.hpp>
#include <tplc/host/CtlServer.hpp>
#include <tplc/host/RetainStore.hpp>
#include <tplc/host/Sandbox.hpp>
#include <tplc/host/AuditLog.hpp>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <thread>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <optional>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unistd.h>
#include "tether_plc_support.hpp"
#include "protocol_engines.hpp"
#include "image_map_pump.hpp"
#include "../netd/netd_spawn.hpp"
#include "../mqttd/mqttd_spawn.hpp"
#include "../modbusd/modbusd_spawn.hpp"
#include "../sockd/sockd_spawn.hpp"
#include "../uaad/uaad_spawn.hpp"
#include "../mmsd/mmsd_spawn.hpp"

#ifdef TPLC_ENABLE_ECMASTER
#include "ecpump_thread.hpp"
#endif

enum ProgState : uint8_t { PS_STOPPED = 0, PS_RUNNING = 1, PS_FAULT = 2,
                           PS_EMPTY = 3 };

static void on_sig(int) { g_stop = 1; }

int main(int argc, char** argv) {
    /* default timer slack coalesces nanosleep/epoll wakes by up to
       ~1 ms; release timing needs precise wakes */
    prctl(PR_SET_TIMERSLACK, 1UL);
    std::string image_path, module_path, package_path, ctl_path;
    std::string ec_iface, ec_map, ec_bus, ec_buses;
    std::string sim_dir = "/tmp/tplc_sim";
    std::string retain_dir, runbook_dir, instance_name, packages_dir;
    std::string freeze_path, resume_path;
    bool        resume_required = false;
    std::string sig_policy = "open";               /* doc 15 §4.1 */
    std::string update_auth = "open";              /* plan 20: strict = updates need trusted sigs */
    std::vector<std::string> update_auth_specs;    /* --update-auth-map entries */
    std::string trust_dir  = "/etc/tether/trust";
    std::string authz_path, audit_path;            /* doc 15 §5   */
    uint64_t retain_flush_ms = 1000;
    uint64_t wcet_hard_ns = 0;
    int      quarantine_cycles = 10;
    bool     auto_rollback = false;
    bool     no_sandbox = false;
    uint64_t hang_timeout_ms = 2000;
    uint8_t  fault_policy = 0;
    uint32_t restart_max = 3;
    int wait_ms = 10000;
    uint64_t poll_ns = 1000 * 1000;          /* 1 ms max idle         */
    uint64_t shadow_budget_ns = 200000;      /* slack needed to tick  */
    bool     stopped_boot = false;
    bool     no_map_pump = false;
    uint32_t ctx_flags = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--"))
            return supervise(argv, i);
    }
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            return i + 1 < argc ? argv[++i] : "";
        };
        if (a == "--image") image_path = next();
        else if (a == "--ec") ec_iface = next();
        else if (a == "--ec-map") ec_map = next();
        else if (a == "--ec-bus") ec_bus = next();
        else if (a == "--ec-buses") ec_buses = next();
        else if (a == "--no-map-pump") no_map_pump = true;
        else if (a == "--simdir") sim_dir = next();
        else if (a == "--module") module_path = next();
        else if (a == "--package") package_path = next();
        else if (a == "--ctl") ctl_path = next();
        else if (a == "--wait-ms") wait_ms = atoi(next().c_str());
        else if (a == "--poll-ns") poll_ns = strtoull(next().c_str(), 0, 0);
        else if (a == "--retain") retain_dir = next();
        else if (a == "--retain-flush-ms")
            retain_flush_ms = strtoull(next().c_str(), 0, 0);
        else if (a == "--freeze") freeze_path = next();
        else if (a == "--resume") resume_path = next();
        else if (a == "--resume-required") {
            resume_path = next();
            resume_required = true;
        }
        else if (a == "--wcet-hard-ns")
            wcet_hard_ns = strtoull(next().c_str(), 0, 0);
        else if (a == "--hang-timeout-ms")
            hang_timeout_ms = strtoull(next().c_str(), 0, 0);
        else if (a == "--fault-policy") {
            std::string p = next();
            fault_policy = p == "restart" ? 1 : p == "unload" ? 2 : 0;
        }
        else if (a == "--restart-max")
            restart_max = (uint32_t)atoi(next().c_str());
        else if (a == "--runbook") runbook_dir = next();
        else if (a == "--instance") instance_name = next();
        else if (a == "--packages") packages_dir = next();
        else if (a == "--quarantine-cycles")
            quarantine_cycles = atoi(next().c_str());
        else if (a == "--shadow-budget-ns")
            shadow_budget_ns = strtoull(next().c_str(), 0, 0);
        else if (a == "--auto-rollback") auto_rollback = true;
        else if (a == "--stopped") stopped_boot = true;
        else if (a == "--sig-policy") sig_policy = next();
        else if (a == "--trust-dir") trust_dir = next();
        else if (a == "--update-auth") update_auth = next();
        else if (a == "--update-auth-map")
            update_auth_specs.push_back(next());
        else if (a == "--no-sandbox") no_sandbox = true;
        else if (a == "--authz") authz_path = next();
        else if (a == "--audit-log") audit_path = next();
        else if (a == "--sim") ctx_flags |= TPLC_CTXF_SIM;
        else if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }
    /* A monolithic executable contains exactly one program. Package
       arguments may still supply metadata/compatibility for existing
       tooling (notably tether-plc-sim), but never select different
       executable code; --module is meaningful only in the legacy
       runtime binary where the weak static symbols are absent. */
    const bool static_boot = tplc::Module::staticProgramAvailable();
    if (image_path.empty() ||
        (module_path.empty() && package_path.empty() && !static_boot)) {
        usage(argv[0]);
        return 2;
    }
    if (packages_dir.empty()) packages_dir = "packages";
    /* The embedded package's content hash is this artifact's identity.
       Bootgen lineage files are namespaced by it so independent
       monoliths sharing a packages dir never adopt each other's
       deployed generation, and a runtime-updated artifact (new
       embedded hash) naturally ignores the predecessor's lineage. */
    uint8_t embedded_pkg_hash[32] = {};
    bool have_embedded_hash = false;
    if (static_boot) {
        const auto span = tplc::embeddedPackageSpan();
        if (span.data) {
            auto epkg = tplc::Package::parse(span.data, span.size);
            if (epkg.ok()) {
                memcpy(embedded_pkg_hash, epkg.value.header().content_hash, 32);
                have_embedded_hash = true;
            }
        }
    }
    auto bootgen_path = [&]() -> std::string {
        if (!have_embedded_hash)
            return packages_dir + "/bootgen.tplc";
        char hex[9];
        for (int i = 0; i < 4; i++)
            snprintf(hex + i * 2, 3, "%02x", embedded_pkg_hash[i]);
        hex[8] = 0;
        return packages_dir + "/bootgen-" + hex + ".tplc";
    };
    if (ctl_path.empty()) ctl_path = image_path + ".ctl";
    const bool ctl_enabled = (ctl_path != "none");

    /* per-channel update authentication: key=policy[@trust-dir];
       strict floors every channel at require-trusted so a weaker
       entry is a startup error, never a silent bypass. */
    std::unordered_map<uint8_t, UpdateAuthRule> update_auth_map;
    std::unordered_map<uint32_t, UpdateAuthRule> update_auth_uid;
    for (const auto& spec : update_auth_specs) {
        auto bad = [&]() {
            fprintf(stderr,
                    "tether-plc: bad --update-auth-map '%s' "
                    "(want role-or-uid=policy[@trust-dir])\n",
                    spec.c_str());
        };
        auto eq = spec.find('=');
        if (eq == std::string::npos) { bad(); return 2; }
        std::string key = spec.substr(0, eq);
        std::string val = spec.substr(eq + 1);
        auto at = val.find('@');
        std::string pol = at == std::string::npos ? val : val.substr(0, at);
        std::string tdir = at == std::string::npos ? "" : val.substr(at + 1);
        if ((pol != "open" && pol != "require" &&
             pol != "require-trusted") ||
            (!tdir.empty() && tdir.front() != '/')) {
            bad(); return 2;
        }
        if (update_auth == "strict" && pol != "require-trusted") {
            fprintf(stderr,
                    "tether-plc: --update-auth strict cannot be "
                    "weakened per channel ('%s')\n", spec.c_str());
            return 2;
        }
        bool numeric = !key.empty() &&
            std::all_of(key.begin(), key.end(),
                        [](char c) { return std::isdigit((unsigned char)c); });
        if (numeric) {
            update_auth_uid[(uint32_t)strtoul(key.c_str(), nullptr, 10)] =
                {pol, tdir};
        } else {
            int role = role_by_name(key);
            if (role == tplc::TPLC_ROLE_NONE) { bad(); return 2; }
            update_auth_map[(uint8_t)role] = {pol, tdir};
        }
    }

    /* ---------------- attach image (plc role) ---------------- */
    TplcImage img;
    int rc = tplc_image_attach(&img, image_path.c_str(), wait_ms);
    if (rc != 0) {
        fprintf(stderr, "tether-plc: attach %s failed (%d)\n",
                image_path.c_str(), rc);
        return 1;
    }
    tplc_image_set_plc_status(&img, TPLC_IMG_PLC_OPEN);

    /* Engines run in-process in every mode — the monolithic
       architecture is the universal one: hot-swap works regardless
       (swap generations are dlopened modules either way), and the
       helper-process split only ever existed to keep network sockets
       out of the scan process's seccomp reach. That containment was
       re-signed-off as not claimable inside one process; see
       docs/plc/monolith-security.md. Threads start BEFORE
       installSandbox — the profile permits clone/AF_UNIX. IEC 61850
       is the deliberate temporary exception and remains an external
       helper until its licensing/architecture decision is made. */
    tplc::ProtocolEngines protocol_engines;
    int netd_fd = protocol_engines.startNetd();
    int mqttd_fd = protocol_engines.startMqttd();
    int modbusd_fd = protocol_engines.startModbusd();
    int sockd_fd = protocol_engines.startSockd();
    int uaad_fd = protocol_engines.startUaad();
    /* IEC 61850 deliberately stays an external helper even in
       monolithic builds — the libiec61850 licensing/architecture
       decision is unresolved; see the program plan. */
    int mmsd_fd = tplc::spawnMmsd();

    /* process sandbox (doc 15 §3): default-on, --no-sandbox is the
       journaled escape. Install before any module bytes are touched;
       the whitelist keeps dlopen/ctl/retain paths working. */
    if (!no_sandbox) {
        tplc::Status sbst = tplc::installSandbox();
        if (!sbst.ok()) {
            fprintf(stderr, "tether-plc: sandbox failed (%d) %s\n",
                    sbst.code, sbst.msg.c_str());
            tplc_image_close(&img);
            return 1;
        }
    } else {
        fprintf(stderr, "tether-plc: WARNING --no-sandbox: process "
                        "containment disabled\n");
    }

    /* durable audit journal (doc 15 §5): append-only, fsync'd per
       record, survives restart. Default path: runbook dir → retain
       dir → cwd. An explicit --audit-log that fails is fatal — a
       silently absent audit trail is worse than no start.        */
    tplc::AuditLog audit_log;
    std::string al_path = audit_path;
    if (al_path.empty()) {
        const std::string& base = !runbook_dir.empty() ? runbook_dir
                                : !retain_dir.empty() ? retain_dir
                                : std::string(".");
        al_path = base + "/audit.log";
    }
    if (tplc::Status ast = audit_log.open(al_path); !ast.ok()) {
        if (!audit_path.empty()) {
            fprintf(stderr, "tether-plc: %s\n", ast.msg.c_str());
            tplc_image_close(&img);
            return 1;
        }
        fprintf(stderr, "tether-plc: audit journal unavailable "
                        "(%s) — stderr only\n", ast.msg.c_str());
    }
    if (no_sandbox)
        audit_log.record((uint32_t)getpid(), (uint32_t)getuid(),
                         (uint32_t)getgid(), 0, "runtime",
                         "runtime.no_sandbox",
                         "containment disabled at boot", 0);

    /* ---------------- package → extracted module -------------- */
    std::string extracted_so;
    std::vector<uint8_t> boot_layd, boot_smap,
                        boot_iomap, boot_migd;  /* sections from --package */
    uint8_t  boot_hash[32] = {};
    char     boot_ver[32] = {};
    /* Bootgen lineage: a monolith that was hot-swapped must recover
       the DEPLOYED generation after a process restart, not the
       factory program embedded at build time — the industrial
       analogue of a boot project in flash.  Successful swaps/
       prepares/promotes mirror their package at
       <packages>/bootgen.tplc; when one exists and no explicit
       --package was given, boot it exactly like a --package boot
       (dynamic dlopen path — the embedded program stays dormant).
       Anything unreadable falls back to the embedded artifact, which
       is always a bootable generation.  Dynamic --package boots are
       unaffected: generation bookkeeping there is the deploy tool's
       explicit artifact management. */
    /* self-managed = static binary without an operator-supplied
       --package. Captured BEFORE the bootgen override mutates
       package_path — a bootgen-recovered boot is still a
       self-managed deployment and must keep mirroring its lineage. */
    const bool bootgen_self_managed = static_boot && package_path.empty();
    if (package_path.empty() && static_boot) {
        const std::string bootgen = bootgen_path();
        if (FILE* probe = fopen(bootgen.c_str(), "rb")) {
            fclose(probe);
            /* probe first: a corrupt/half-written mirror must fall
               back to the embedded generation, not fail the boot */
            auto bres = tplc::Package::open(bootgen);
            if (bres.ok()) {
                package_path = bootgen;
                fprintf(stderr,
                        "tether-plc: bootgen lineage — booting the last "
                        "deployed generation (%s)\n", bootgen.c_str());
            } else {
                fprintf(stderr,
                        "tether-plc: bootgen %s unreadable (%d) — "
                        "falling back to the embedded program\n",
                        bootgen.c_str(), bres.st.code);
            }
        }
    }
    if (!package_path.empty() || static_boot) {
        std::optional<tplc::Package> pkg_holder;
        if (!package_path.empty()) {
            auto pres = tplc::Package::open(package_path);
            if (!pres.ok()) {
                fprintf(stderr, "tether-plc: package %s unreadable (%d) %s\n",
                        package_path.c_str(), pres.st.code, pres.st.msg.c_str());
                tplc_image_close(&img);
                return 1;
            }
            pkg_holder.emplace(std::move(pres.value));
        } else {
            const auto span = tplc::embeddedPackageSpan();
            if (!span.data) {
                fprintf(stderr, "tether-plc: WARNING no embedded package metadata\n");
            } else {
                auto pres = tplc::Package::parse(span.data, span.size);
                if (!pres.ok()) {
                    fprintf(stderr, "tether-plc: embedded package unreadable (%d) %s\n",
                            pres.st.code, pres.st.msg.c_str());
                    tplc_image_close(&img);
                    return 1;
                }
                pkg_holder.emplace(std::move(pres.value));
            }
        }
        if (pkg_holder) {
        tplc::Package& pkg = *pkg_holder;
        auto sigst = pkg.verifySignature(sig_policy, trust_dir);
        if (!sigst.ok()) {
            fprintf(stderr, "tether-plc: signature policy (%d) %s\n",
                    sigst.code, sigst.msg.c_str());
            tplc_image_close(&img);
            return 1;
        }
        {
            tplc::PkgSection sig{};
            if (!pkg.section(TPLC_SEC_SIGNATURE, sig))
                fprintf(stderr,
                        "tether-plc: WARNING package is unsigned"
                        " (signature.policy=open)\n");
        }
        auto vst = pkg.validateForLoad(false);
        if (!vst.ok()) {
            fprintf(stderr, "tether-plc: package not loadable (%d) %s\n",
                    vst.code, vst.msg.c_str());
            tplc_image_close(&img);
            return 1;
        }
        {
            auto rst = pkg.checkRequires(tplc_image_in_size(&img),
                                         tplc_image_out_size(&img));
            if (!rst.ok()) {
                fprintf(stderr, "tether-plc: requires unmet (%d) %s\n",
                        rst.code, rst.msg.c_str());
                tplc_image_close(&img);
                return 1;
            }
        }
        tplc::PkgSection obj{}, b_layd{}, b_smap{}, b_iomap{};
        /* v1: first target_obj (multi-target selection comes with
           manifest.targets[] parsing). A static boot does not extract it:
           the same program code is already linked into this executable. */
        if (!pkg.section(TPLC_SEC_TARGET_OBJ, obj)) {
            fprintf(stderr, "tether-plc: no target_obj section\n");
            tplc_image_close(&img);
            return 1;
        }
        if (static_boot) {
            /* The statically linked program executes only after the same
               post-link audit applied to dlopen'ed modules. The embedded
               target_obj is byte-identical to the generated code link
               input, so this remains a meaningful gate even though the
               machine code physically resides in this executable. */
            tplc::Status escan = tplc::scanModuleImage(obj.data, (size_t)obj.size);
            if (!escan.ok()) {
                fprintf(stderr, "tether-plc: embedded program scan failed (%d) %s\n",
                        escan.code, escan.msg.c_str());
                tplc_image_close(&img);
                return 1;
            }
        }
        /* copy section bytes: PkgSection points into `pkg`, which dies
           at the end of this block */
        if (pkg.section(TPLC_SEC_LAYOUT_DESC, b_layd) && b_layd.data)
            boot_layd.assign(b_layd.data, b_layd.data + b_layd.size);
        if (pkg.section(TPLC_SEC_SYMMAP, b_smap) && b_smap.data)
            boot_smap.assign(b_smap.data, b_smap.data + b_smap.size);
        if (pkg.section(TPLC_SEC_DEPLOY_MAP, b_iomap) && b_iomap.data)
            boot_iomap.assign(b_iomap.data,
                              b_iomap.data + b_iomap.size);
        {
            tplc::PkgSection b_migd{};
            if (pkg.section(TPLC_SEC_MIGRATE_DESC, b_migd) && b_migd.data)
                boot_migd.assign(b_migd.data, b_migd.data + b_migd.size);
        }
        memcpy(boot_hash, pkg.header().content_hash, 32);
        std::string bv = manifest_str(pkg.manifestJson(), "version");
        snprintf(boot_ver, sizeof boot_ver, "%s", bv.c_str());
        /* extraction is driven by boot INTENT, not binary shape: an
           explicit --package always loads dynamically, and so does a
           bootgen-recovered generation inside a monolith — only the
           factory-embedded boot (no package path at all) executes the
           statically linked program */
        if (!package_path.empty()) {
            char tpath[] = "/tmp/tplc_pkg_XXXXXX";
            int fd = mkstemp(tpath);
            if (fd < 0 || write(fd, obj.data, obj.size) != (ssize_t)obj.size) {
                fprintf(stderr, "tether-plc: extract target_obj failed\n");
                if (fd >= 0) close(fd);
                tplc_image_close(&img);
                return 1;
            }
            close(fd);
            extracted_so = tpath;
            module_path = extracted_so;
            fprintf(stderr, "tether-plc: package %s → %s\n",
                    package_path.c_str(), extracted_so.c_str());
        }
        }
    }

    /* ---------------- scheduler + swappable program --------------
       ctl prepare/unload swap the loaded program: sched unregisters
       the old Program before it is destroyed (module dlclose order
       matters — Program holds Module*), then the new one loads
       stopped (READY) and the start op runs tplc_init.            */
    tplc::Scheduler sched;
    ProgState prog_state = PS_EMPTY;
    int32_t last_fault = 0;
    /* management lineage (doc 16 §3.3): package identity + who put it
       here; epoch bumps on every program-set change (prepare, swap,
       unload, rollback) so bridge catalogs can invalidate stale views */
    uint8_t  pkg_hash[32] = {};
    char     pkg_version[32] = {};
    uint64_t lin_deployed_at_ns = 0;
    uint32_t lin_deployed_by = 0;
    uint8_t  lin_predecessor[16] = {};
    uint32_t fault_task = 0;
    uint64_t fault_cycle = 0;
    uint64_t mgmt_epoch = 0;
    uint8_t  retain_restored = 0;
    uint64_t retain_last_flush_ns = 0;
    bool     prog_started = false;

    /* engine/helper fds stay runtime-owned originals — each program
       generation receives dup()s (Program::create), so generation
       churn never EOFs an engine mid-runtime and the original closes
       exactly once at shutdown (process teardown /
       ProtocolEngines::stop). */
    tplc::ProgramConfig pcfg;
    pcfg.netd_fd = netd_fd;
    pcfg.mqttd_fd = mqttd_fd;
    pcfg.modbusd_fd = modbusd_fd;
    pcfg.sockd_fd = sockd_fd;
    pcfg.uaad_fd = uaad_fd;
    pcfg.mmsd_fd = mmsd_fd;
    pcfg.ctx_flags = ctx_flags;
    pcfg.wcet_hard_ns = wcet_hard_ns;
    pcfg.fault_policy = fault_policy;
    pcfg.host_caps = TPLC_EXT_EVENT_TASKS;
    pcfg.restart_max = restart_max;

    std::deque<uint64_t> fault_restarts;
    /* heap Module: Program::mod_ binds its address — unique_ptr keeps
       the object stable across quar/mod ownership moves (doc 08)   */
    std::unique_ptr<tplc::Module>    mod;
    std::optional<tplc::Program>     prog;
    std::optional<tplc::RetainStore> retain;
    TplcProgramDescriptor            d{};
    std::vector<uint8_t>             pkg_layd;   /* for OP_PROG_LAYOUT */
    std::vector<uint8_t>             pkg_smap;   /* for OP_DBG_RESOLVE   */
    std::vector<uint8_t>             pkg_iomap;  /* for safety-boundary  */
    /* what the last committed swap's migrate rules did: MIGD bytes
       (rule table + embedded predecessor LAYD), the frozen pre-swap
       blob snapshot, and the old symmap for name lookups           */
    struct StateDiff {
        bool                 ready = false;
        bool                 same_layout = false;
        uint32_t             mig_status = 0;
        std::vector<uint8_t> migd;
        std::vector<uint8_t> old_blob;
        std::vector<uint8_t> old_smap;
    } sdiff;
    /* force table (doc 12 §6): blob-offset overrides re-stamped at
       every task boundary so program writes cannot undo them.
       mask[i]&bit set → val bit wins; a full-0xFF mask is the
       plain overwrite case                                         */
    struct Force {
        uint32_t              handle;
        uint64_t              off;
        std::vector<uint8_t>  val;
        std::vector<uint8_t>  mask;
    };
    /* ---------------- process-restart handoff (freeze/resume) ----
       A monolith cannot hot-swap in-process: its update is an
       orchestrated executable replacement. State continuity travels
       in a freeze file — the live blob plus the identity the
       successor needs to decide between byte-copy and MIGRAtion:

         0   u8  magic[8]   "TPLCFRZ1"
         8   u32 format_version = 1
         12  u32 flags        bit0: program was in RUNNING state
         16  u8  program_uuid[16]
         32  u8  layout_hash[32]
         64  u32 abi_version
         68  u32 pad
         72  u64 cycle_no
         80  u64 realtime_ns
         88  u64 blob_size
         96  u8  blob[blob_size]
         end u32 crc32 over everything before it (zlib poly)
    */
    auto crc32_zlib = [](const uint8_t* pp, size_t nn) {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < nn; i++) {
            crc ^= pp[i];
            for (int b = 0; b < 8; b++)
                crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320u : 0);
        }
        return ~crc;
    };
    auto freeze_write = [&](const std::string& path,
                            const tplc::Program& pr,
                            bool was_running,
                            uint64_t cycle_no,
                            std::string* err) -> bool {
        if (path.empty()) { *err = "no freeze path"; return false; }
        const uint64_t bs = pr.blobSize();
        const uint64_t total = 96 + bs + 4;
        std::vector<uint8_t> buf((size_t)total);
        memcpy(buf.data(), "TPLCFRZ1", 8);
        uint32_t u32; uint64_t u64;
        u32 = 1;            memcpy(buf.data() + 8, &u32, 4);
        u32 = was_running ? 1u : 0u; memcpy(buf.data() + 12, &u32, 4);
        memcpy(buf.data() + 16, d.program_uuid, 16);
        memcpy(buf.data() + 32, d.layout_hash, 32);
        u32 = d.abi_version; memcpy(buf.data() + 64, &u32, 4);
        u32 = 0;            memcpy(buf.data() + 68, &u32, 4);
        u64 = cycle_no;     memcpy(buf.data() + 72, &u64, 8);
        u64 = realtime_ns(); memcpy(buf.data() + 80, &u64, 8);
        u64 = bs;           memcpy(buf.data() + 88, &u64, 8);
        memcpy(buf.data() + 96, pr.blob(), (size_t)bs);
        u32 = crc32_zlib(buf.data(), (size_t)(total - 4));
        memcpy(buf.data() + total - 4, &u32, 4);
        /* atomic: tmp file in the same directory + rename, so a
           successor never reads a half-written handoff           */
        std::string tmp = path + ".tmp";
        int ffd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (ffd < 0) { *err = "open: " + tmp; return false; }
        const uint8_t* wp = buf.data();
        size_t left = (size_t)total;
        while (left) {
            ssize_t w = write(ffd, wp, left);
            if (w <= 0) { close(ffd); unlink(tmp.c_str());
                          *err = "write"; return false; }
            wp += w; left -= (size_t)w;
        }
        fsync(ffd);
        close(ffd);
        if (rename(tmp.c_str(), path.c_str()) != 0) {
            unlink(tmp.c_str());
            *err = "rename";
            return false;
        }
        return true;
    };
    struct FreezeImage {
        uint8_t  uuid[16];
        uint8_t  layout_hash[32];
        uint32_t abi_version = 0;
        uint32_t flags = 0;
        uint64_t cycle_no = 0;
        uint64_t ts_ns = 0;
        std::vector<uint8_t> blob;
    };
    auto freeze_read = [&](const std::string& path,
                           FreezeImage& out,
                           std::string* err) -> bool {
        int ffd = open(path.c_str(), O_RDONLY);
        if (ffd < 0) { *err = "open"; return false; }
        struct stat st{};
        if (fstat(ffd, &st) != 0 || st.st_size < 100) {
            close(ffd); *err = "size"; return false;
        }
        std::vector<uint8_t> buf((size_t)st.st_size);
        uint8_t* rp = buf.data();
        size_t left = buf.size();
        while (left) {
            ssize_t r = read(ffd, rp, left);
            if (r <= 0) { close(ffd); *err = "read"; return false; }
            rp += r; left -= (size_t)r;
        }
        close(ffd);
        if (memcmp(buf.data(), "TPLCFRZ1", 8) != 0) {
            *err = "magic"; return false;
        }
        uint32_t ver; memcpy(&ver, buf.data() + 8, 4);
        if (ver != 1) { *err = "version"; return false; }
        uint32_t crc, want;
        memcpy(&crc, buf.data() + buf.size() - 4, 4);
        want = crc32_zlib(buf.data(), buf.size() - 4);
        if (crc != want) { *err = "crc"; return false; }
        uint64_t bs; memcpy(&bs, buf.data() + 88, 8);
        if (96 + bs + 4 != (uint64_t)buf.size()) {
            *err = "extent"; return false;
        }
        memcpy(out.uuid, buf.data() + 16, 16);
        memcpy(out.layout_hash, buf.data() + 32, 32);
        memcpy(&out.abi_version, buf.data() + 64, 4);
        memcpy(&out.flags, buf.data() + 12, 4);
        memcpy(&out.cycle_no, buf.data() + 72, 8);
        memcpy(&out.ts_ns, buf.data() + 80, 8);
        out.blob.assign(buf.data() + 96, buf.data() + 96 + bs);
        return true;
    };


    std::vector<Force>               forces;
    uint32_t                         next_force_h = 1;
    static const size_t              MAX_FORCES = 64;
    /* trigger expressions (doc 12 §M): a bounded stack machine over
       resolved symmap paths; every path is a slot sampled once per
       scan so changed()/rising()/falling() see a stable previous   */
    enum ExprOp : uint8_t {
        XO_LIT = 0x01,   /* u16 lit idx → push lit                  */
        XO_SLOT = 0x02,  /* u8 slot idx → push sampled field value  */
        XO_NEG = 0x03, XO_NOT = 0x04,
        XO_ADD = 0x05, XO_SUB = 0x06, XO_MUL = 0x07,
        XO_DIV = 0x08, XO_MOD = 0x09,
        XO_EQ = 0x0A, XO_NE = 0x0B, XO_LT = 0x0C,
        XO_LE = 0x0D, XO_GT = 0x0E, XO_GE = 0x0F,
        XO_AND = 0x10, XO_OR = 0x11,
        XO_CHANGED = 0x12, XO_RISING = 0x13, XO_FALLING = 0x14,
    };
    struct Expr {
        struct Slot { uint64_t off; uint32_t len; };
        std::vector<Slot>    slots;          /* blob ranges sampled */
        std::vector<int64_t> prev;           /* last scan's values  */
        std::vector<int64_t> lits;
        std::vector<uint8_t> code;
    };
    /* break_when (doc 12 §5): conditional suspend, evaluated at the
       post-tick boundary — fires only on a fresh suspension        */
    struct Break {
        uint32_t handle;
        uint32_t task_idx;
        uint64_t off;
        uint32_t len;      /* 1/2/4/8  */
        uint8_t  cmp;      /* 0== 1!= 2< 3<= 4> 5>= */
        uint64_t val;
        uint64_t hits = 0; /* triggers fired      */
        bool     capture = false; /* freeze recorder, not suspend */
        bool     stale = false;   /* unresolved after a swap       */
        std::optional<Expr> x;    /* set → expression trigger        */
        std::string src;          /* expr text for re-resolution   */
    };
    std::vector<Break>               breaks;
    uint32_t                         next_break_h = 1;
    static const size_t              MAX_BREAKS = 32;
    /* flight recorder (doc 12 §7): fixed-capacity ring of per-scan
       samples — one frame per scan that ran ≥1 task, seq-numbered
       so ring wrap shows as a gap rather than silent loss         */
    struct TraceCh { uint64_t off; uint32_t len; };
    struct TraceFrame { uint64_t seq; uint64_t ts; uint8_t data[64]; };
    std::vector<TraceCh>             trace_ch;
    /* HIST_CONF channel names (parallel to trace_ch; empty for
       offset-armed TRACE_CONF channels)                          */
    std::vector<std::string>         hist_names;
    std::vector<TraceFrame>          trace_ring;
    uint64_t                         trace_wr = 0;  /* frames written */
    uint32_t                         trace_flags = 0;
    bool                             trace_frozen = false;
    static const size_t              TRACE_CAP = 4096;
    static const size_t              MAX_TRACE_CH = 8;
    static const uint32_t            TRACE_NO_FAULT_FREEZE = 1;
    /* flight recorder is ON BY DEFAULT (doc 12 §6): at each program
       start, if nothing is armed, record the program's I/O-bound
       blob fields so a fault always leaves pre-fault history. A
       user TRACE_CONF replaces the defaults; TRACE_CLEAR disarms
       until the next start transition.                          */
    auto arm_default_trace = [&] {
        if (!trace_ch.empty() || !prog) return;
        const TplcProgramDescriptor& dd = prog->desc();
        size_t frame = 0;
        for (uint32_t i = 0; i < dd.io_binding_count &&
                trace_ch.size() < MAX_TRACE_CH; i++) {
            const TplcIoBinding& b = dd.io_bindings[i];
            if (b.region == TPLC_REGION_MARKER) continue;
            uint32_t bl = b.size ? b.size : 1;
            if (bl > 8) bl = 8;
            if (frame + bl > sizeof(TraceFrame::data)) break;
            if (b.blob_offset + bl > prog->blobSize()) continue;
            trace_ch.push_back({(uint64_t)b.blob_offset, bl});
            frame += bl;
        }
    };
    /* watch (doc 12 §3): named blob-range read sets; stream arms a
       per-watch push of EV_DBG_WATCH at ≤ rate_hz, sampled at task
       boundaries like the recorder                                 */
    /* a watch item may carry the symbol path it was armed with so a
       swap can re-resolve it through the new symmap; offset-only
       items and vanished paths go stale (len=0 rows, listed)      */
    struct WatchItem {
        uint64_t    off;
        uint32_t    len;
        std::string path;
        bool        stale = false;
        int         shadow_idx = -1; /* -1 active, else shadows[i] */
    };
    struct Watch {
        uint32_t              handle;
        std::vector<WatchItem> chs;
        uint32_t              rate_hz = 0;
        uint64_t              next_emit = 0;
        uint64_t              seq = 0;
    };
    std::vector<Watch>               watches;
    /* assigned once the expr machinery exists; re-resolves named
       watch items and expression triggers through the live symmap,
       marking unresolved entries stale. Called on swap commit and
       rollback.                                                   */
    std::function<void()>            reresolve_subs;
    uint32_t                         next_watch_h = 1;
    static const size_t              MAX_WATCHES = 256;
    static const size_t              MAX_WATCH_ITEMS = 16;
    static const size_t              MAX_WATCH_LEN = 512;
    static const size_t              MAX_WATCH_STREAMS = 8;
    /* online-change quarantine (doc 08 §7): the swapped-out program
       + module stay live for quarantine_cycles scans so rollback is
       a pointer swap back to untouched pre-swap state              */
    struct Quarantine {
        std::unique_ptr<tplc::Module> mod;
        std::optional<tplc::Program> prog;
        std::vector<uint8_t>         layd;
        std::vector<uint8_t>         smap;
        uint8_t                      hash[32] = {};
        char                         ver[32] = {};
        int                          cycles_left = 0;
    } quar;

    /* shadow run (doc 19): a candidate program on the same latched
       %I stream. Its %Q stays inside its own image_out buffer —
       structurally unreachable by the image. Runs after the active
       commit on a slack budget; promotion is a pointer swap.      */
    struct ShadowDiff {
        uint64_t cycle;
        uint64_t img_off;
        uint32_t len;
        uint8_t  active_bytes[32];
        uint8_t  shadow_bytes[32];
    };
    struct Shadow {
        std::unique_ptr<tplc::Module> mod;
        std::optional<tplc::Program>  prog;
        tplc::Scheduler               sched;
        std::vector<uint8_t>          layd;
        std::vector<uint8_t>          smap;
        std::vector<uint8_t>          imap;
        std::string                   pkg_path;
        uint8_t  pkg_hash[32] = {};
        char     pkg_version[32] = {};
        /* migrate outcome from SHADOW_LOAD (for STATE_DIFF after
           promotion and SHADOW_RESET reporting)                   */
        bool     mig_ready = false;
        bool     same_layout = false;
        uint32_t mig_status = 0;
        std::vector<uint8_t> migd;
        uint64_t cycles = 0, missed = 0;
        uint64_t diff_count = 0, last_diff_cycle = 0;
        std::vector<ShadowDiff> diffs;
        uint64_t diff_wr = 0;
        bool     faulted = false;    /* set by shooks.fault; the
                                        scan loop drops the slot
                                        after sched.tick returns  */
        uint64_t last_now = UINT64_MAX; /* one cycle per scan
                                           instant per candidate */
    };
    static const size_t SHADOW_DIFF_CAP = 256;
    static const size_t MAX_SHADOWS = 4;
    /* heap-allocated slots: the Scheduler keeps Program* into each
       candidate's optional, so a Shadow must never relocate once
       its program is registered                                */
    std::vector<std::unique_ptr<Shadow>> shadows;

    auto drop_shadow_at = [&](size_t i, const char* why) {
        if (i >= shadows.size()) return;
        shadows.erase(shadows.begin() + i);
        audit_log.record((uint32_t)getpid(), (uint32_t)geteuid(), 0,
                         0, "-", "shadow.drop", why, 0);
    };
    auto drop_all_shadows = [&](const char* why) {
        for (size_t i = shadows.size(); i-- > 0;)
            drop_shadow_at(i, why);
    };
    /* resolve the optional trailing selector {u16 slen, sel} that
       follows `fixed` payload bytes: sel is the 16-byte program
       uuid or the program name. No selector picks the only loaded
       shadow; several loaded without a selector is ambiguous.     */
    auto pick_shadow = [&](const uint8_t* p, uint32_t n,
                           uint32_t fixed, size_t* idx,
                           const char** msg) -> int32_t {
        *idx = SIZE_MAX; *msg = nullptr;
        const uint8_t* sel = nullptr;
        uint32_t seln = 0;
        if (n != fixed) {
            if (n < fixed + 2) {
                *msg = "bad shadow selector";
                return TPLC_E_CTL_PAYLOAD;
            }
            uint16_t sl; memcpy(&sl, p + fixed, 2);
            if ((uint32_t)fixed + 2 + sl != n || sl == 0) {
                *msg = "bad shadow selector";
                return TPLC_E_CTL_PAYLOAD;
            }
            sel = p + fixed + 2; seln = sl;
        }
        if (sel) {
            for (size_t i = 0; i < shadows.size(); i++) {
                const auto& sd = shadows[i]->prog->desc();
                if (seln == 16 &&
                    !memcmp(sel, sd.program_uuid, 16)) {
                    *idx = i; return 0;
                }
                size_t nl = strnlen((const char*)sd.name,
                                    TPLC_PROG_NAME_MAX);
                if (seln == nl && !memcmp(sel, sd.name, seln)) {
                    *idx = i; return 0;
                }
            }
            *msg = "unknown shadow";
            return TPLC_E_MGMT_STATE;
        }
        if (shadows.empty()) return 0;
        if (shadows.size() == 1) { *idx = 0; return 0; }
        *msg = "shadow selector required";
        return TPLC_E_MGMT_STATE;
    };

    /* task-control preservation across program adoption: fresh
       addProgram entries come up running — a suspended task must
       not silently resume across swap/promote/rollback          */
    std::vector<uint32_t> adopt_suspended;
    auto adopt_begin = [&] {
        adopt_suspended.clear();
        if (prog)
            for (uint32_t i = 0; i < d.task_count; i++)
                if (sched.suspended(*prog, i))
                    adopt_suspended.push_back(i);
    };
    auto adopt_end = [&] {
        for (uint32_t i : adopt_suspended) sched.suspend(*prog, i);
        adopt_suspended.clear();
    };

    /* armed once the ctl server exists (below): wires the active
       program's event journal to EV_USER broadcast + audit, and
       migrates transition history out of the quarantined program   */
    std::function<void()> arm_eventlog;

    auto unload_program = [&] {
        /* monitor thread skips non-RUNNING states, so clearing state
           first makes destruction race-free */
        prog_state = PS_EMPTY;
        if (prog) { sched.removeProgram(*prog); prog.reset(); }
        mod.reset();
        drop_all_shadows("unload");
        if (retain) retain->close();
        quar = Quarantine{};
        pkg_layd.clear();
        pkg_smap.clear();
        pkg_iomap.clear();
        sdiff = StateDiff{};
        forces.clear();
        next_force_h = 1;
        breaks.clear();
        next_break_h = 1;
        trace_ch.clear();
        hist_names.clear();
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        watches.clear();
        next_watch_h = 1;
        d = TplcProgramDescriptor{};
        prog_started = false;
        memset(pkg_hash, 0, 32); pkg_version[0] = 0;
        memset(lin_predecessor, 0, 16);
        retain_restored = 0;
    };

    auto load_program = [&](const std::string& mpath) -> tplc::Status {
        unload_program();
        auto mres = mpath.empty()
            ? tplc::Module::openStatic(TPLC_EXT_EVENT_TASKS)
            : tplc::Module::open(mpath, TPLC_EXT_EVENT_TASKS);
        if (!mres.ok()) return mres.st;
        mod = std::make_unique<tplc::Module>(std::move(mres.value));
        const TplcProgramDescriptor& nd = mod->descriptor();
        if (nd.image_in_bytes > tplc_image_in_size(&img) ||
            nd.image_out_bytes > tplc_image_out_size(&img))
            return tplc::Status::Err(TPLC_E_IMG_TOO_SMALL,
                                     "image too small");
        auto pres = tplc::Program::create(*mod, pcfg);
        if (!pres.ok()) { unload_program(); return pres.st; }
        prog.emplace(std::move(pres.value));
        if (arm_eventlog) arm_eventlog();
        d = mod->descriptor();
        /* retain store (doc 04 §5): mirror retain_region to
           <dir>/<uuid>.bin; uuid+layout-hash match restores bytes */
        if (!retain_dir.empty()) {
            if (!retain) retain.emplace();
            uint64_t lh;
            memcpy(&lh, d.layout_hash, 8);
            tplc::Status rst = retain->open(retain_dir, d.program_uuid,
                                            lh, prog->retainSize());
            if (!rst.ok()) { unload_program(); return rst; }
            if (retain->load(prog->retainRegion())) {
                prog->setRetainRestored();
                retain_restored = 1;
                fprintf(stderr, "tether-plc: retain restored (%s)\n",
                        retain->path().c_str());
            }
        }
        sched.addProgram(*prog);
        prog_state = PS_STOPPED;
        last_fault = 0;
        fault_restarts.clear();
        return tplc::Status::Ok();
    };

    /* rollback (doc 08 §7): quarantined pre-swap program+module swap
       back in — its blob is untouched since the snapshot, so the
       restore is a pure pointer swap (retain file is re-opened under
       the old identity but not re-loaded: the blob already holds it) */
    /* a swap/promote/rollback rebuilds scheduler entries, so the
       debug-plane hold state must travel with the program: a task
       that was suspended (or mid single-step) must not start
       free-running under its replacement                      */
    auto snapshot_suspension = [&](const tplc::Program& p) {
        std::vector<bool> v(p.desc().task_count);
        for (uint32_t i = 0; i < v.size(); i++)
            v[i] = sched.suspended(p, i);
        return v;
    };
    auto apply_suspension = [&](tplc::Program& p,
                                const std::vector<bool>& v) {
        for (uint32_t i = 0; i < p.desc().task_count && i < v.size(); i++)
            if (v[i]) sched.suspend(p, i);
    };

    auto do_rollback = [&]() -> bool {
        if (!quar.prog) return false;
        /* same storage-address rule as commit: the scheduler keeps
           Program* — move objects between homes explicitly, then
           register the final address (heap Modules never move)     */
        adopt_begin();
        std::vector<bool> susp = snapshot_suspension(*prog);
        sched.removeProgram(*prog);
        tplc::Program oldp = std::move(*quar.prog);
        quar.prog.reset();
        tplc::Program newp = std::move(*prog);
        prog.reset();
        quar.prog.emplace(std::move(newp));
        prog.emplace(std::move(oldp));
        if (arm_eventlog) arm_eventlog();
        std::swap(mod, quar.mod);
        std::swap(pkg_layd, quar.layd);
        std::swap(pkg_smap, quar.smap);
        drop_all_shadows("rollback");  /* candidate is stale post-rollback */
        forces.clear();   /* blob identity changed — forces stale */
        trace_ch.clear();
        hist_names.clear();
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        if (reresolve_subs) reresolve_subs();
        sched.addProgram(*prog);
        apply_suspension(*prog, susp);
        adopt_end();
        d = mod->descriptor();
        /* lineage restore (doc 16 §3.3): the rolled-back program
           reclaims its package identity; the failed program becomes
           the predecessor                                            */
        std::swap(pkg_hash, quar.hash);
        std::swap(pkg_version, quar.ver);
        memcpy(lin_predecessor, quar.prog->desc().program_uuid, 16);
        mgmt_epoch++;
        if (retain) {
            retain->close();
            if (!retain_dir.empty()) {
                uint64_t lh;
                memcpy(&lh, d.layout_hash, 8);
                retain->open(retain_dir, d.program_uuid, lh,
                             prog->retainSize());
            }
        }
        quar = Quarantine{};
        prog_state = PS_RUNNING;
        prog_started = true;
        arm_default_trace();
        return true;
    };

    /* force stamping (doc 12 §6): applied at every task boundary.
       where: 0 → the blob itself; 1 → translate into img_in_
       (post-latch, pre-copyInputsIn); 2 → img_out_ (post-copy,
       pre-commit). I/O-bound ranges translate through io_bindings —
       BOOL forces become bit ops on the image byte.              */
    auto stamp_forces = [&](int where) {
        if (!prog || forces.empty()) return;
        const TplcProgramDescriptor& dd = prog->desc();
        if (where == 0) {
            for (auto& f : forces) {
                uint8_t* dst = prog->blob() + f.off;
                for (size_t i = 0; i < f.val.size(); i++)
                    dst[i] = (uint8_t)((dst[i] & ~f.mask[i]) |
                                       (f.val[i] & f.mask[i]));
            }
            return;
        }
        uint8_t  reg   = where == 1 ? TPLC_REGION_IMAGE_IN
                                    : TPLC_REGION_IMAGE_OUT;
        uint8_t* img_p = where == 1 ? prog->imageIn() : prog->imageOut();
        for (auto& f : forces)
            for (uint32_t i = 0; i < dd.io_binding_count; i++) {
                const TplcIoBinding& b = dd.io_bindings[i];
                if (b.region != reg) continue;
                uint32_t bs = b.size ? b.size : 1;
                if (f.off < b.blob_offset ||
                    f.off + f.val.size() >
                        (uint64_t)b.blob_offset + bs)
                    continue;
                if (b.type_code == TPLC_IOT_BOOL) {
                    if (f.val.size() != 1) break;
                    if (!(f.mask[0] & 1)) break;
                    uint8_t bit = (uint8_t)(1u << (b.unit & 7u));
                    if (f.val[0] & 1) img_p[b.image_offset] |= bit;
                    else              img_p[b.image_offset] &=
                                          (uint8_t)~bit;
                } else {
                    uint8_t* dst = img_p + b.image_offset +
                                   (f.off - b.blob_offset);
                    for (size_t i = 0; i < f.val.size(); i++)
                        dst[i] = (uint8_t)((dst[i] & ~f.mask[i]) |
                                           (f.val[i] & f.mask[i]));
                }
                break;
            }
    };

    tplc::Status lst = load_program(module_path);
    if (!lst.ok()) {
        fprintf(stderr, "tether-plc: program load failed (%d) %s\n",
                lst.code, lst.msg.c_str());
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_FAULT);
        tplc_image_set_fault(&img, (uint64_t)-lst.code);
        tplc_image_close(&img);
        return 1;
    }
    /* descriptors captured at --package extraction outlive the load's
       internal unload (which clears pkg_* for swap-time use) */
    pkg_layd = std::move(boot_layd);
    pkg_smap = std::move(boot_smap);
    pkg_iomap = std::move(boot_iomap);
    memcpy(pkg_hash, boot_hash, 32);
    snprintf(pkg_version, sizeof pkg_version, "%s", boot_ver);
    lin_deployed_at_ns = realtime_ns();
    lin_deployed_by = (uint32_t)getuid();   /* boot deploy = self */
    memset(lin_predecessor, 0, 16);
    mgmt_epoch++;
    /* process-restart handoff: stage the predecessor's freeze image.
       Application is deferred to the first successful start because
       tplc_init writes defaults over the whole blob — state must be
       overlaid afterwards, exactly like the in-process swap migrate.
       One-shot: consumed by the first start, never re-applied — a
       stale freeze must never resurrect across later generations. */
    std::optional<FreezeImage> pending_resume;
    if (!resume_path.empty()) {
        FreezeImage fz;
        std::string ferr;
        auto resume_fail = [&](const char* why) -> bool {
            if (resume_required) {
                fprintf(stderr, "tether-plc: resume required but %s "
                        "(%s) — refusing boot\n", why, resume_path.c_str());
                tplc_image_close(&img);
                return false;
            }
            fprintf(stderr, "tether-plc: resume skipped — %s (%s); "
                    "booting fresh\n", why, resume_path.c_str());
            return true;
        };
        if (!freeze_read(resume_path, fz, &ferr)) {
            if (!resume_fail(ferr.c_str())) return 1;
        } else if (fz.abi_version != d.abi_version) {
            if (!resume_fail("abi version mismatch")) return 1;
        } else {
            pending_resume = std::move(fz);
        }
    }
    /* returns 0 applied, 1 rejected (stale/incompatible), -1 hard
       failure under --resume-required (caller must abort the boot
       or the ctl op)                                                  */
    auto apply_pending_resume = [&]() -> int {
        if (!pending_resume || !prog) return 1;
        FreezeImage fz = std::move(*pending_resume);
        pending_resume.reset();
        bool same = memcmp(fz.layout_hash, d.layout_hash, 32) == 0;
        const char* how = nullptr;
        if (same) {
            if (fz.blob.size() != prog->blobSize()) {
                fprintf(stderr, "tether-plc: resume rejected — blob "
                        "size %zu vs %llu\n", fz.blob.size(),
                        (unsigned long long)prog->blobSize());
                return resume_required ? -1 : 1;
            }
            memcpy(prog->blob(), fz.blob.data(), fz.blob.size());
            how = "byte-copy (same layout)";
        } else {
            /* cross-layout: the embedded/packaged MIGD must chain to
               the frozen layout — the SWAP_RACE rule of the
               in-process path, applied to a file instead of a live
               program                                              */
            if (boot_migd.size() < 32 ||
                memcmp(boot_migd.data(), fz.layout_hash, 32) != 0) {
                fprintf(stderr, "tether-plc: resume rejected — no "
                        "migration chain from frozen layout\n");
                return resume_required ? -1 : 1;
            }
            if (!mod->hasMigrate()) {
                fprintf(stderr, "tether-plc: resume rejected — "
                        "module has no migrate entrypoint\n");
                return resume_required ? -1 : 1;
            }
            TplcMigrateCtx mo{};
            int32_t mrc = prog->migrateFromBlob(
                fz.blob.data(), fz.blob.size(), fz.layout_hash,
                fz.abi_version, boot_migd.data(), boot_migd.size(), &mo);
            if (mrc != 0) {
                fprintf(stderr, "tether-plc: resume migrate rc=%d "
                        "status=%u\n", mrc, mo.out_status);
                return resume_required ? -1 : 1;
            }
            how = "migrated (layout changed)";
        }
        prog->ctx().cycle_no = fz.cycle_no;
        fprintf(stderr, "tether-plc: state resumed from %s — %s, "
                "cycle %llu, age %.1f s\n", resume_path.c_str(), how,
                (unsigned long long)fz.cycle_no,
                (double)(realtime_ns() - fz.ts_ns) / 1e9);
        prog->setRetainRestored();   /* blob carries the retain region */
        retain_restored = 1;
        return 0;
    };

    /* --stopped: program stays loaded + registered but unstarted until
       a ctl 'start'. Lets a stepper (sim --scan, commissioning UI)
       suspend tasks before the first free-run can fire — without it
       the first_run race makes startup-state vectors nondeterministic */
    tplc::Status st = tplc::Status::Ok();
    if (!stopped_boot) {
        st = prog->start();
        if (!st.ok()) {
            fprintf(stderr, "tether-plc: init failed (%d) %s\n",
                    st.code, st.msg.c_str());
            tplc_image_set_fault(&img, (uint64_t)-st.code);
            tplc_image_set_plc_status(&img, TPLC_IMG_PLC_FAULT);
            tplc_image_close(&img);
            return 1;
        }
        if (apply_pending_resume() < 0) {
            tplc_image_close(&img);
            return 1;
        }
        prog_started = true;
        prog_state = PS_RUNNING;
        arm_default_trace();
    }

    tplc::TickHooks hooks;
    hooks.latch = [&](tplc::Program& p, uint32_t) -> int32_t {
        int32_t rc = tplc_image_latch_inputs(&img, p.imageIn(), 0,
                                             p.desc().image_in_bytes);
        if (rc == 0) stamp_forces(1);  /* forced inputs reach task */
        return rc;
    };
    hooks.commit = [&](tplc::Program& p, uint32_t) -> int32_t {
        stamp_forces(2);               /* forced outs reach field  */
        return tplc_image_commit_outputs(&img, p.imageOut(), 0,
                                         p.desc().image_out_bytes);
    };
    /* shadow hooks (doc 19): identical inputs by construction — the
       latch copies the active program's already-latched %I buffer,
       never re-reads the image. The commit is a no-op: img_out_ is
       a private per-program buffer, i.e. the shadow output region —
       nothing in this path can steer the real image.             */
    /* Embedded deploy map: the monolith owns file/simdir pumping itself;
       no tether-plc-bridge child is required. pdo channels on buses with
       an in-process pump (raw OR udp — EcPumpThread owns both kinds)
       are excluded from the file pump because the pump owns their
       logical-image copies directly. pdo channels naming a bus with no
       configured link keep the file pump as an emulation fallback, and
       key= file-transport channels are always file-pumped here. This is
       the monolith-side mirror of the bridge's --skip-pdo ownership
       partitioning. */
    tplc::ImageMapPump image_map_pump;
    /* The in-process pump is the universal architecture, not a
       monolith special case: whenever the boot package carries a
       deploy map and no external pumper owns the transports, this
       process pumps it. Bridge-supervised children pass
       --no-map-pump because the bridge owns the file transports in
       that topology — exactly one pumper ever exists per channel. */
    if (!no_map_pump && !pkg_iomap.empty()) {
        mkdir(sim_dir.c_str(), 0755);
        const std::string map_text((const char*)pkg_iomap.data(),
                                   (size_t)pkg_iomap.size());
        /* EcPumpThread still consumes a map path. Materialize the boot
           package's map at whatever ec_map path is in effect — the
           boot artifact is authoritative over any pre-existing file
           there; the runtime itself does not depend on the file
           pre-existing. An explicitly passed --ec-map must not
           suppress this (serve passes the path for diagnostics). */
        if (ec_map.empty())
            ec_map = sim_dir + "/deploy.map";
        {
            bool same = false;
            {
                std::ifstream ef(ec_map, std::ios::binary);
                if (ef) {
                    std::stringstream es;
                    es << ef.rdbuf();
                    same = es.str() == map_text;
                }
            }
            if (!same) {
                const std::string tmp = ec_map + ".tmp";
                {
                    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                    if (f) {
                        f << map_text;
                        f.close();
                        rename(tmp.c_str(), ec_map.c_str());
                    }
                }
            }
        }

        auto pres = tplc::parse_map(map_text);
        if (!pres.ok()) {
            fprintf(stderr, "tether-plc: embedded deploy map parse failed: %s\n",
                    pres.st.msg.c_str());
        } else {
            tplc::IoMap map = std::move(pres.value);
            auto norm_bus = [](std::string b) {
                return b.empty() ? std::string("default") : b;
            };
            std::vector<std::string> raw_buses;
            auto add_raw = [&](const std::string& b) {
                const std::string n = norm_bus(b);
                if (std::find(raw_buses.begin(), raw_buses.end(), n) == raw_buses.end())
                    raw_buses.push_back(n);
            };
            /* every bus that will have an in-process pump: the manual
               --ec bus plus each buses.json entry with a usable link —
               raw needs iface, udp needs peer.  The enabled bit does not
               matter for ownership: a stopped in-process bus is owned
               too (its channels freeze instead of being stolen by the
               file pump, which would write stale endpoint files over
               the pump's when the bus restarts). */
            if (!ec_iface.empty()) add_raw(ec_bus);
            if (!ec_buses.empty()) {
                std::ifstream bf(ec_buses);
                if (bf) {
                    std::string text((std::istreambuf_iterator<char>(bf)),
                                     std::istreambuf_iterator<char>());
                    for (size_t pos = 0;
                         (pos = text.find('{', pos)) != std::string::npos;) {
                        const size_t end = text.find('}', pos);
                        if (end == std::string::npos) break;
                        const std::string obj = text.substr(pos, end - pos);
                        pos = end + 1;
                        auto field = [&](const char* key) -> std::string {
                            const std::string pat = std::string("\"") + key + "\"";
                            size_t k = obj.find(pat);
                            if (k == std::string::npos) return {};
                            k = obj.find('"', k + pat.size());
                            if (k == std::string::npos) return {};
                            const size_t e = obj.find('"', k + 1);
                            if (e == std::string::npos) return {};
                            return obj.substr(k + 1, e - k - 1);
                        };
                        const std::string name = field("name");
                        const std::string kind = field("kind");
                        const std::string iface = field("iface");
                        const std::string peer = field("peer");
                        if (name.empty()) continue;
                        if (kind == "raw" && !iface.empty()) add_raw(name);
                        if (kind == "udp" && !peer.empty()) add_raw(name);
                    }
                }
            }
            if (!raw_buses.empty()) {
                auto& ch = map.channels;
                ch.erase(std::remove_if(ch.begin(), ch.end(),
                    [&](const tplc::MapChannel& c) {
                        if (c.pdo.empty()) return false;
                        const auto slash = c.pdo.find('/');
                        const std::string b = slash == std::string::npos
                            ? "default" : c.pdo.substr(0, slash);
                        return std::find(raw_buses.begin(), raw_buses.end(), b) !=
                               raw_buses.end();
                    }), ch.end());
                /* Filtering is ownership partitioning, not a semantic map
                   edit; a legacy explicit epoch hash can no longer apply. */
                map.hash.clear();
            }

            if (!map.channels.empty()) {
                tplc::BusCatalog bus;
                const tplc::BusCatalog* busp = nullptr;
                std::string buswarn;
                auto bres = tplc::load_bus_catalog(sim_dir, &buswarn);
                if (bres.ok()) {
                    bus = std::move(bres.value);
                    if (!bus.endpoints.empty()) busp = &bus;
                }
                auto viol = tplc::validate_map(map, busp);
                if (!viol.empty()) {
                    fprintf(stderr, "tether-plc: deploy map validation failed:");
                    for (const auto& x : viol)
                        fprintf(stderr, " [%s %d %s]", x.rule.c_str(), x.code,
                                x.detail.c_str());
                    fprintf(stderr, "\n");
                } else {
                    tplc::infer_map_geometry(map, busp);
                    if (image_map_pump.start(std::move(map), &img, sim_dir, 500))
                        fprintf(stderr, "tether-plc: deploy-map file pump in-process (%s)\n",
                                sim_dir.c_str());
                }
            }
        }
    }

#ifdef TPLC_ENABLE_ECMASTER    /* In-process EtherCAT master: one scan-aligned pump thread per bus.
       The pump owns the NIC for its lifetime — no orphan pumps, no
       split-brain.  Wire exchange is scan-paced: scanIterationDone()
       wakes it once per PLC iteration, and both the host copies and
       the wire frame are whole-block tear-free.  Falls back to a slow
       free-wheel when the scan stalls so slaves hold OP.

       Buses come from two sources:
         --ec <iface> [--ec-bus <name>]   manual single bus (direct use)
         --ec-buses <buses.json>          serve-managed config, re-read
                                          every 2 s so bus_start/stop/
                                          delete propagate without a
                                          PLC restart                  */
    std::mutex ec_mtx;
    struct EcBusLink {
        std::string bus;
        std::string kind;
        std::string iface;
        std::string peer;
        uint16_t port = 0;

        std::string desc() const {
            if (kind == "udp")
                return "udp " + peer + ":" + std::to_string(port);
            return "raw " + iface;
        }
        bool sameWire(const EcBusLink& o) const {
            return kind == o.kind && iface == o.iface &&
                   peer == o.peer && port == o.port;
        }
    };
    struct EcPumpEntry {
        EcBusLink link;
        std::unique_ptr<tplc::ec::EcPumpThread> pump;
    };
    std::vector<EcPumpEntry> ec_pumps;
    std::map<std::string, std::string> ec_start_errors;

    auto ec_state_path = [&](const std::string& bus) -> std::string {
        /* .state artifact next to the deploy map — same convention the
           standalone pump uses (<simdir>/<bus>/.state, root bus at the
           simdir root; the serve "default" bus IS the root bus) so
           tplc bus / serve / WebUI health reads work unchanged      */
        const auto slash = ec_map.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : ec_map.substr(0, slash);
        const bool root = bus.empty() || bus == "default";
        if (!root) {
            const std::string sub = dir + "/" + bus;
            mkdir(sub.c_str(), 0755);   /* best effort */
        }
        return root ? dir + "/.state" : dir + "/" + bus + "/.state";
    };

    /* Bring-up is SLOW (multi-second slave OP transitions) — it must
       never run on the scan thread and never under ec_mtx, or scan
       pacing wedges behind it and the stall watchdog kills the PLC.
       The ec manager thread below is the sole writer of ec_pumps /
       ec_start_errors; the mutex only covers the fast pointer
       mutations so scan-side readers see a consistent vector.      */
    auto ec_start_pump = [&](const EcBusLink& link,
                             std::string& errOut)
            -> std::unique_ptr<tplc::ec::EcPumpThread> {
        auto pump = std::make_unique<tplc::ec::EcPumpThread>();
        const std::string rootbus = (link.bus == "default") ? std::string() : link.bus;
        bool ok = false;
        if (link.kind == "udp")
            ok = pump->startUdp(link.peer, link.port, ec_map, rootbus,
                                &img, ec_state_path(link.bus));
        else
            ok = pump->start(link.iface, ec_map, rootbus,
                             &img, ec_state_path(link.bus));
        if (!ok) {
            errOut = pump->error();
            fprintf(stderr, "tether-plc: EtherCAT bring-up on %s failed: %s\n",
                    link.desc().c_str(), errOut.c_str());
            return nullptr;
        }
        fprintf(stderr, "tether-plc: EtherCAT bus '%s' in OP on %s: %s\n",
                link.bus.empty() ? "<root>" : link.bus.c_str(),
                link.desc().c_str(), pump->describe().c_str());
        return pump;
    };

    /* manual --ec bus: synchronous at startup, before scanning and
       before the manager thread exists — direct CLI use expects the
       bus up (or the error visible) by the time the runtime runs   */
    if (!ec_iface.empty()) {
        EcBusLink manual;
        manual.bus = ec_bus;
        manual.kind = "raw";
        manual.iface = ec_iface;
        std::string err;
        auto pump = ec_start_pump(manual, err);
        std::lock_guard lk(ec_mtx);
        if (pump) {
            ec_start_errors.erase(manual.bus);
            ec_pumps.push_back(EcPumpEntry{manual, std::move(pump)});
        } else {
            ec_start_errors[manual.bus] = err;
        }
    }

    /* lenient extractor for serve's buses.json — flat schema, only
       name/kind/iface string fields matter here.  NOT a general JSON
       parser; suffices because serve is the only writer.           */
    auto ec_sync_buses_file = [&]() {
        if (ec_buses.empty()) return;
        std::ifstream bf(ec_buses);
        if (!bf) return;
        std::string text((std::istreambuf_iterator<char>(bf)),
                         std::istreambuf_iterator<char>());
        std::vector<EcBusLink> want;
        for (size_t pos = 0; (pos = text.find('{', pos)) != std::string::npos;) {
            const size_t end = text.find('}', pos);
            if (end == std::string::npos) break;
            const std::string obj = text.substr(pos, end - pos);
            pos = end + 1;
            auto field = [&](const char* key) -> std::string {
                const std::string pat = std::string("\"") + key + "\"";
                size_t k = obj.find(pat);
                if (k == std::string::npos) return {};
                k = obj.find('"', k + pat.size());
                if (k == std::string::npos) return {};
                const size_t e = obj.find('"', k + 1);
                if (e == std::string::npos) return {};
                return obj.substr(k + 1, e - k - 1);
            };
            auto boolField = [&](const char* key, bool def) -> bool {
                const std::string pat = std::string("\"") + key + "\"";
                size_t k = obj.find(pat);
                if (k == std::string::npos) return def;
                k = obj.find(':', k + pat.size());
                if (k == std::string::npos) return def;
                ++k;
                while (k < obj.size() && isspace((unsigned char)obj[k])) ++k;
                if (obj.compare(k, 5, "false") == 0) return false;
                if (obj.compare(k, 4, "true") == 0) return true;
                return def;
            };
            auto uintField = [&](const char* key, uint64_t def) -> uint64_t {
                const std::string pat = std::string("\"") + key + "\"";
                size_t k = obj.find(pat);
                if (k == std::string::npos) return def;
                k = obj.find(':', k + pat.size());
                if (k == std::string::npos) return def;
                ++k;
                while (k < obj.size() && isspace((unsigned char)obj[k])) ++k;
                uint64_t v = 0;
                bool any = false;
                while (k < obj.size() && isdigit((unsigned char)obj[k])) {
                    any = true;
                    v = v * 10 + (uint64_t)(obj[k++] - '0');
                }
                return any ? v : def;
            };
            EcBusLink link;
            link.bus = field("name");
            link.kind = field("kind");
            link.iface = field("iface");
            link.peer = field("peer");
            link.port = (uint16_t)uintField("port", 34980);
            const bool enabled = boolField("enabled", true);
            /* enabled is serve's persistent bus_start/bus_stop lifecycle
               bit; absent in older buses.json means enabled.  Both raw
               NICs and UDP slave-chain emulators are pumped in-process. */
            const bool raw_ok = link.kind == "raw" && !link.iface.empty();
            const bool udp_ok = link.kind == "udp" && !link.peer.empty() && link.port != 0;
            if (!link.bus.empty() && enabled && (raw_ok || udp_ok))
                want.push_back(link);
        }
        /* This function runs ONLY on the ec manager thread, which is
           the sole writer of ec_pumps/ec_start_errors — decisions need
           no lock; the mutex covers only the fast vector/map mutations
           so scan-side readers never block behind a multi-second
           bring-up.                                                */
        auto wanted = [&](const std::string& b) {
            for (const auto& wl : want) if (wl.bus == b) return true;
            return false;
        };
        /* stop buses whose config disappeared or was disabled, and
           restart active ones whose wiring changed: extract under the
           lock, join/destroy outside it                             */
        std::vector<std::unique_ptr<tplc::ec::EcPumpThread>> retiring;
        std::vector<EcBusLink> starting;
        {
            std::lock_guard lk(ec_mtx);
            for (size_t i = ec_pumps.size(); i-- > 0;) {
                const std::string& b = ec_pumps[i].link.bus;
                if (!ec_iface.empty() && b == ec_bus) continue;   /* manual */
                bool drop = !wanted(b);
                const EcBusLink* wl = nullptr;
                for (const auto& w : want) if (w.bus == b) wl = &w;
                if (!drop && wl && !ec_pumps[i].link.sameWire(*wl)) {
                    fprintf(stderr,
                            "tether-plc: EtherCAT bus '%s' restarting on %s (was %s)\n",
                            b.empty() ? "<root>" : b.c_str(),
                            wl->desc().c_str(), ec_pumps[i].link.desc().c_str());
                    drop = true;
                }
                if (drop) {
                    if (!wanted(b))
                        fprintf(stderr, "tether-plc: EtherCAT bus '%s' stopped (disabled or config removed)\n",
                                b.empty() ? "<root>" : b.c_str());
                    retiring.push_back(std::move(ec_pumps[i].pump));
                    ec_pumps.erase(ec_pumps.begin() + i);
                    ec_start_errors.erase(b);
                }
            }
            for (auto it = ec_start_errors.begin(); it != ec_start_errors.end();) {
                const std::string& b = it->first;
                if (!ec_iface.empty() && b == ec_bus) { ++it; continue; }
                if (!wanted(b)) it = ec_start_errors.erase(it);
                else ++it;
            }
            /* buses to start: wanted, not active, not the manual bus —
               plus wire-changed ones just extracted above            */
            for (const auto& link : want) {
                if (!ec_iface.empty() && link.bus == ec_bus) continue;
                const bool active = std::any_of(ec_pumps.begin(), ec_pumps.end(),
                    [&](const EcPumpEntry& e) { return e.link.bus == link.bus; });
                if (!active) starting.push_back(link);
            }
        }
        retiring.clear();   /* pump thread joins happen here, outside the lock */

        /* slow bring-up outside the lock; publish under it.  A failed
           start lands in ec_start_errors and is retried on the next
           sync pass — with the error visible on RT_STATUS meanwhile  */
        for (const auto& link : starting) {
            std::string err;
            auto pump = ec_start_pump(link, err);
            std::lock_guard lk(ec_mtx);
            if (pump) {
                ec_start_errors.erase(link.bus);
                ec_pumps.push_back(EcPumpEntry{link, std::move(pump)});
            } else {
                ec_start_errors[link.bus] = err;
            }
        }
    };

    /* buses.json sync runs on its own thread — never on the scan
       thread.  First pass immediately (the scan must not wait for
       multi-second OP transitions; the image stays zero/default until
       the bus reaches OP, exactly like a fieldbus that comes up late),
       then roughly every 2 s.                                       */
    std::atomic<bool> ec_mgr_stop{false};
    std::thread ec_mgr;
    if (!ec_buses.empty()) {
        ec_mgr = std::thread([&]() {
            while (!ec_mgr_stop.load(std::memory_order_acquire)) {
                ec_sync_buses_file();
                for (int i = 0; i < 20; ++i) {
                    if (ec_mgr_stop.load(std::memory_order_acquire)) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        });
    }
#endif

    tplc::TickHooks shooks;
    shooks.latch = [&](tplc::Program& p, uint32_t) -> int32_t {
        if (!prog) return tplc::TPLC_E_HOST_STATE;
        uint64_t n = std::min((uint64_t)p.desc().image_in_bytes,
                              (uint64_t)prog->desc().image_in_bytes);
        memcpy(p.imageIn(), prog->imageIn(), n);
        return 0;
    };
    shooks.commit = [](tplc::Program&, uint32_t) -> int32_t {
        return 0;
    };
    shooks.fault = [&](tplc::Program& p, uint32_t ti, int32_t rc) {
        /* cannot destroy the Shadow inside sched.tick — flag its
           owner and let the scan loop drop the slot after the
           tick returns                                            */
        for (auto& sp : shadows)
            if (sp->prog && &*sp->prog == &p) {
                sp->faulted = true;
                break;
            }
        fprintf(stderr,
                "tether-plc: shadow task %u fault rc=%d "
                "(active unaffected)\n", ti, rc);
    };
    tplc::CtlServer ctl;
    /* doc 16 §4: every program-set transition emits a state event a
       subscriber can drive a §2 state machine from — uuid + from/to +
       reason + epoch, no polling needed                             */
    auto emit_transition = [&](uint8_t from, uint8_t to,
                               uint8_t reason) {
        if (!ctl_enabled) return;
        TplcCtlEvTransition ev{};
        memcpy(ev.program_uuid, d.program_uuid, 16);
        ev.from_state = from; ev.to_state = to; ev.reason = reason;
        ev.ts_ns = realtime_ns(); ev.epoch = mgmt_epoch;
        ctl.event(TPLC_EV_PROG_TRANSITION,
                  1u << (TPLC_EV_PROG_TRANSITION & 0xFF),
                  &ev, sizeof ev);
    };
    hooks.fault = [&](tplc::Program& p, uint32_t ftask, int32_t frc) {
            /* doc 02 §4.6 / doc 04 §6: task fault → program policy.
           hold = stay faulted; restart = warm reset bounded by
           restart_max/60s then hold; unload = stop+deschedule.      */
        last_fault = frc;
        fault_task = ftask;
        fault_cycle = p.ctx().cycle_no;
        /* flight recorder (doc 12 §6): faults freeze the ring by
           default — the last pre-fault scans are the post-mortem  */
        if (!trace_ch.empty() &&
            !(trace_flags & TRACE_NO_FAULT_FREEZE))
            trace_frozen = true;
        tplc_image_set_fault(&img, (uint64_t)-frc);
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_FAULT);
        /* doc 08 §7: a fault inside the quarantine window restores
           the prior program — alarm loud, never silently healthy   */
        if (auto_rollback && quar.prog) {
            fprintf(stderr,
                    "tether-plc: new program faulted rc=%d within "
                    "quarantine — auto-rollback\n", frc);
            do_rollback();
            emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_RUNNING,
                            2);
            tplc_image_set_plc_status(&img, TPLC_IMG_PLC_RUN);
            runbook_write(runbook_dir, instance_name,
                          package_path.empty() ? module_path.c_str()
                                               : package_path.c_str(),
                          d.program_uuid, "error");
            return;
        }
        if (ctl_enabled)
            ctl.event(TPLC_EV_FAULT, 1u << (TPLC_EV_FAULT & 0xFF),
                  &frc, sizeof frc);
        if (fault_policy == 1) {
            uint64_t now = mono_ns();
            while (!fault_restarts.empty() &&
                   now - fault_restarts.front() >
                       pcfg.restart_window_ns)
                fault_restarts.pop_front();
            if (fault_restarts.size() < pcfg.restart_max) {
                fault_restarts.push_back(now);
                tplc::Status rs = p.reset(/*warm=*/true);
                if (rs.ok()) {
                    tplc_image_set_plc_status(&img, TPLC_IMG_PLC_RUN);
                    fprintf(stderr,
                            "tether-plc: fault rc=%d — warm restart\n",
                            frc);
                    return;
                }
                fprintf(stderr,
                        "tether-plc: restart failed %s\n",
                        rs.msg.c_str());
            }
            fprintf(stderr,
                    "tether-plc: fault rc=%d — restart budget out\n",
                    frc);
        } else if (fault_policy == 2) {
            fprintf(stderr,
                    "tether-plc: fault rc=%d — safe unload\n", frc);
            p.stop();
        } else {
            fprintf(stderr, "tether-plc: program fault rc=%d\n", frc);
        }
        prog_state = PS_FAULT;
        emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_FAULT, 1);
        runbook_write(runbook_dir, instance_name,
                      package_path.empty() ? module_path.c_str()
                                           : package_path.c_str(),
                      d.program_uuid, "error");
    };

    /* audit trail (doc 12 §8 / doc 15 §5): every mutating op logs
       who(session+name+kernel uid/gid/pid), what, the operand hash
       and the result — stderr (service journal) + the durable
       fsync'd AuditLog that survives restart                      */
    auto audit = [&](int fd, const char* op,
                     const std::string& detail, int32_t rc = 0) {
        uint64_t s = 0; std::string nm;
        uint32_t pid = 0, uid = 0, gid = 0;
        ctl.clientInfo(fd, &s, &nm);
        ctl.peerCred(fd, &pid, &uid, &gid);
        fprintf(stderr, "audit s%llu %s: %s %s\n",
                (unsigned long long)s,
                nm.empty() ? "?" : nm.c_str(), op,
                detail.c_str());
        audit_log.record(pid, uid, gid, s,
                         nm.empty() ? "-" : nm.c_str(), op, detail,
                         rc);
    };

    /* authZ + rate limiting at the dispatch gate */
    if (!authz_path.empty()) {
        bool azok = false;
        auto azm = load_authz(authz_path, &azok);
        if (!azok) {
            fprintf(stderr, "tether-plc: --authz %s unreadable or "
                            "bad role\n", authz_path.c_str());
            tplc_image_close(&img);
            return 1;
        }
        ctl.setRoleResolver([azm](uint32_t uid) -> int {
            auto it = azm.find(uid);
            if (it != azm.end()) return it->second;
            return (uid == 0 || uid == geteuid())
                 ? tplc::TPLC_ROLE_COMMISSIONER
                 : tplc::TPLC_ROLE_OBSERVER;
        });
    }
    ctl.setOpMinRole([](uint16_t t) { return op_min_role(t); });
    ctl.setMutRate(20.0, 40.0);              /* 20 ops/s, burst 40  */
    ctl.setDenyHook([&](int fd, uint16_t type, int32_t code) {
        char op[24];
        snprintf(op, sizeof op, "op.0x%04x.denied", type);
        audit(fd, op, "gate", code);
    });

    /* event journal wiring: every eventlog transition broadcasts
       TPLC_EV_USER to notify subscribers and lands in the durable
       audit journal; on program adoption the outgoing program's
       transition history is imported so alarm history survives
       online swaps/updates                                     */
    arm_eventlog = [&] {
        if (!prog) return;
        auto& el = prog->services().eventlog();
        if (quar.prog) {
            auto& old = quar.prog->services().eventlog();
            std::vector<TplcEventlogRecord> recs(512);
            uint32_t n = 0;
            auto& ot = old.tableMut();
            if (ot.ev_history &&
                ot.ev_history(&ot, recs.data(),
                              (uint32_t)recs.size(), &n) == 0 && n) {
                auto& nt = el.tableMut();
                if (nt.ev_import)
                    nt.ev_import(&nt, recs.data(), n);
            }
        }
        el.setNotify([&](uint32_t id, uint32_t state,
                         const TplcEventlogInfo* info) {
            uint32_t payload[5] = {id, state,
                                   info ? info->event_class : 0,
                                   info ? info->event_id : 0,
                                   info ? info->severity : 0};
            ctl.event(TPLC_EV_USER,
                      1u << (TPLC_EV_USER & 0xFF),
                      payload, sizeof payload);
            char det[160];
            snprintf(det, sizeof det, "id=%u state=%u sev=%u %.*s",
                     id, state, info ? info->severity : 0,
                     info ? (int)info->text_len : 0,
                     info ? (const char*)info->text : "");
            audit_log.record((uint32_t)getpid(),
                             (uint32_t)getuid(), (uint32_t)getgid(),
                             0, "eventlog",
                             state == TPLC_EVENTLOG_ST_RAISED
                                 ? "event.raise"
                             : state == TPLC_EVENTLOG_ST_CLEARED
                                 ? "event.clear" : "event.confirm",
                             det, 0);
        });
    };
    arm_eventlog();   /* boot package (loaded before ctl existed) */

    /* ---- trigger expressions (doc 12 §M) ------------------------
       Compiler + evaluator for the bounded stack machine; paths
       resolve through the symmap at arm time                      */
    auto smap_find_in = [&](const std::vector<uint8_t>& smap,
                            std::string_view want,
                            uint64_t* off, uint32_t* len) -> bool {
        const uint8_t* sm = smap.data();
        if (smap.size() < 32 || memcmp(sm, "SMAP", 4) != 0)
            return false;
        uint32_t count, stroff, strln;
        memcpy(&count, sm + 8, 4);
        memcpy(&stroff, sm + 12, 4);
        memcpy(&strln, sm + 16, 4);
        if ((uint64_t)stroff + strln > smap.size() ||
            32ull + (uint64_t)count * 64 > smap.size())
            return false;
        const uint8_t* strs = sm + stroff;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = sm + 32 + (size_t)i * 64;
            uint32_t noff; memcpy(&noff, e, 4);
            if (noff >= strln) continue;
            const char* nm = (const char*)strs + noff;
            if (!memchr(nm, 0, strln - noff)) continue;
            if (want != nm) continue;
            memcpy(off, e + 12, 8);
            memcpy(len, e + 20, 4);
            return true;
        }
        return false;
    };
    auto smap_find = [&](std::string_view want,
                         uint64_t* off, uint32_t* len) -> bool {
        return smap_find_in(pkg_smap, want, off, len);
    };
    /* compile expr text into X; returns "" or an error phrase */
    auto expr_compile = [&](std::string_view src,
                            Expr& X) -> std::string {
        struct C {
            Expr* X;
            std::string_view s;
            C(Expr* x, std::string_view sv) : X(x), s(sv) {}
            size_t i = 0;
            std::string err;
            void ws() { while (i < s.size() &&
                         (s[i] == ' ' || s[i] == '\t')) i++; }
            bool tok(std::string_view t) {
                ws();
                if (s.substr(i, t.size()) == t) { i += t.size();
                    return true; }
                return false;
            }
            bool ident(std::string_view& out) {
                ws();
                size_t b = i;
                while (i < s.size() &&
                       (isalnum((uint8_t)s[i]) || s[i] == '_' ||
                        s[i] == '.' || s[i] == '[' || s[i] == ']'))
                    i++;
                out = s.substr(b, i - b);
                return !out.empty() &&
                       !(isdigit((uint8_t)out[0]));
            }
            bool number(int64_t* v) {
                ws();
                size_t b = i;
                if (i + 1 < s.size() && s[i] == '0' &&
                    (s[i + 1] == 'x' || s[i + 1] == 'X')) {
                    i += 2;
                    while (i < s.size() && isxdigit((uint8_t)s[i])) i++;
                    if (i - b <= 2) return false;
                    *v = (int64_t)strtoll(
                        std::string(s.substr(b, i - b)).c_str(),
                        nullptr, 16);
                    return true;
                }
                while (i < s.size() && isdigit((uint8_t)s[i])) i++;
                if (i == b) return false;
                *v = strtoll(
                    std::string(s.substr(b, i - b)).c_str(),
                    nullptr, 10);
                return true;
            }
            bool emit(uint8_t op) {
                if (ops >= 64) { err = "expr too long";
                    return false; }
                ops++;
                X->code.push_back(op);
                return true;
            }
            int ops = 0;
            bool lit(int64_t v) {
                if (X->lits.size() >= 32) { err = "too many literals";
                    return false; }
                if (!emit(XO_LIT)) return false;
                uint16_t k = (uint16_t)(X->lits.size());
                X->lits.push_back(v);
                X->code.push_back((uint8_t)k);
                X->code.push_back((uint8_t)(k >> 8));
                return true;
            }
            int slot(std::string_view path) {
                for (size_t i = 0; i < slots.size(); i++)
                    if (slotnames[i] == path) return (int)i;
                if (slots.size() >= 16) { err = "too many paths";
                    return -1; }
                uint64_t off; uint32_t len;
                if (!find(path, &off, &len)) {
                    err = "unknown path " + std::string(path);
                    return -1;
                }
                if (len == 0 || len > 8) {
                    err = "path not scalar " + std::string(path);
                    return -1;
                }
                X->slots.push_back({off, len});
                X->prev.push_back(0);
                slots.push_back(1); slotnames.emplace_back(path);
                return (int)(X->slots.size() - 1);
            }
            std::vector<int> slots;
            std::vector<std::string> slotnames;
            std::function<bool(std::string_view, uint64_t*, uint32_t*)>
                find;
            bool e_or() {
                if (!e_and()) return false;
                while (tok("||")) {
                    if (!e_and() || !emit(XO_OR)) return false;
                }
                return true;
            }
            bool e_and() {
                if (!e_cmp()) return false;
                while (tok("&&")) {
                    if (!e_cmp() || !emit(XO_AND)) return false;
                }
                return true;
            }
            bool e_cmp() {
                if (!e_add()) return false;
                ws();
                uint8_t op = 0;
                if (tok("==")) op = XO_EQ;
                else if (tok("!=")) op = XO_NE;
                else if (tok("<=")) op = XO_LE;
                else if (tok(">=")) op = XO_GE;
                else if (tok("<"))  op = XO_LT;
                else if (tok(">"))  op = XO_GT;
                if (!op) return true;
                if (!e_add() || !emit(op)) return false;
                return true;
            }
            bool e_add() {
                if (!e_mul()) return false;
                for (;;) {
                    if (tok("+")) {
                        if (!e_mul() || !emit(XO_ADD)) return false;
                    } else if (tok("-")) {
                        if (!e_mul() || !emit(XO_SUB)) return false;
                    } else return true;
                }
            }
            bool e_mul() {
                if (!e_unary()) return false;
                for (;;) {
                    if (tok("*")) {
                        if (!e_unary() || !emit(XO_MUL)) return false;
                    } else if (tok("/")) {
                        if (!e_unary() || !emit(XO_DIV)) return false;
                    } else if (tok("%")) {
                        if (!e_unary() || !emit(XO_MOD)) return false;
                    } else return true;
                }
            }
            bool e_unary() {
                if (tok("!")) {
                    if (!e_unary() || !emit(XO_NOT)) return false;
                    return true;
                }
                if (tok("-")) {
                    if (!e_unary() || !emit(XO_NEG)) return false;
                    return true;
                }
                return e_prim();
            }
            bool e_prim() {
                int64_t v;
                if (number(&v)) return lit(v);
                if (tok("(")) {
                    if (!e_or() || !tok(")")) {
                        if (err.empty()) err = "missing )";
                        return false;
                    }
                    return true;
                }
                std::string_view id;
                if (!ident(id)) { err = "operand expected";
                    return false; }
                if (id == "true")  return lit(1);
                if (id == "false") return lit(0);
                if (id == "changed" || id == "rising" ||
                    id == "falling") {
                    uint8_t op = id == "changed" ? XO_CHANGED
                                 : id == "rising" ? XO_RISING
                                                  : XO_FALLING;
                    if (!tok("(")) { err = "missing ( after " +
                        std::string(id); return false; }
                    std::string_view path;
                    if (!ident(path) || !tok(")")) {
                        if (err.empty()) err = "bad " +
                            std::string(id) + " arg";
                        return false;
                    }
                    int si = slot(path);
                    if (si < 0) return false;
                    if (!emit(op)) return false;
                    X->code.push_back((uint8_t)si);
                    return true;
                }
                int si = slot(id);
                if (si < 0) return false;
                if (!emit(XO_SLOT)) return false;
                X->code.push_back((uint8_t)si);
                return true;
            }
        } c(&X, src);
        c.find = [&](std::string_view p, uint64_t* o, uint32_t* l) {
            return smap_find(p, o, l);
        };
        if (!c.e_or()) return c.err.empty() ? "syntax" : c.err;
        c.ws();
        if (c.i != c.s.size()) return "trailing input";
        return "";
    };
    /* evaluate X against the current blob; updates slot prev values */
    auto expr_eval = [&](Expr& X) -> bool {
        int64_t v[16];
        for (size_t i = 0; i < X.slots.size(); i++) {
            uint64_t u = 0;
            memcpy(&u, prog->blob() + X.slots[i].off, X.slots[i].len);
            switch (X.slots[i].len) {
                case 1: v[i] = (int8_t)u; break;
                case 2: v[i] = (int16_t)u; break;
                case 4: v[i] = (int32_t)u; break;
                default: v[i] = (int64_t)u; break;
            }
        }
        int64_t st[64]; int sp = 0;
        auto bin = [&](uint8_t op) {
            int64_t b = st[--sp], a = st[--sp];
            switch (op) {
                case XO_ADD: st[sp++] = a + b; break;
                case XO_SUB: st[sp++] = a - b; break;
                case XO_MUL: st[sp++] = a * b; break;
                case XO_DIV: st[sp++] = b ? a / b : 0; break;
                case XO_MOD: st[sp++] = b ? a % b : 0; break;
                case XO_EQ:  st[sp++] = a == b; break;
                case XO_NE:  st[sp++] = a != b; break;
                case XO_LT:  st[sp++] = a <  b; break;
                case XO_LE:  st[sp++] = a <= b; break;
                case XO_GT:  st[sp++] = a >  b; break;
                default:     st[sp++] = a >= b; break;
                case XO_AND: st[sp++] = a && b; break;
                case XO_OR:  st[sp++] = a || b; break;
            }
        };
        for (size_t pc = 0; pc < X.code.size();) {
            uint8_t op = X.code[pc++];
            if (op == XO_LIT) {
                uint16_t k = X.code[pc] | (X.code[pc + 1] << 8);
                pc += 2;
                st[sp++] = X.lits[k];
            } else if (op == XO_SLOT) {
                st[sp++] = v[X.code[pc++]];
            } else if (op == XO_NEG) {
                st[sp - 1] = -st[sp - 1];
            } else if (op == XO_NOT) {
                st[sp - 1] = !st[sp - 1];
            } else if (op >= XO_CHANGED) {
                uint8_t si = X.code[pc++];
                int64_t cur = v[si], pr = X.prev[si];
                st[sp++] = op == XO_CHANGED ? cur != pr
                          : op == XO_RISING  ? !pr && cur
                                             : pr && !cur;
            } else {
                bin(op);
            }
        }
        for (size_t i = 0; i < X.slots.size(); i++)
            X.prev[i] = v[i];
        return sp > 0 && st[sp - 1] != 0;
    };
    /* seed slot history from the current blob; used at arm time and
       after a swap re-resolves an expression against the new map   */
    auto expr_seed = [&](Expr& X) {
        for (size_t i = 0; i < X.slots.size(); i++) {
            uint64_t u = 0;
            memcpy(&u, prog->blob() + X.slots[i].off,
                   X.slots[i].len);
            switch (X.slots[i].len) {
                case 1: X.prev[i] = (int8_t)u; break;
                case 2: X.prev[i] = (int16_t)u; break;
                case 4: X.prev[i] = (int32_t)u; break;
                default: X.prev[i] = (int64_t)u; break;
            }
        }
    };

    /* subscriptions re-resolve against the live symmap: named
       watch items re-bind to their new range, expression triggers
       recompile and re-seed; vanished paths and offset-bound
       entries go stale instead of silently dropping so the client
       sees what broke                                             */
    reresolve_subs = [&] {
        for (auto& wt : watches)
            for (auto& it : wt.chs) {
                uint64_t o2 = 0; uint32_t l2 = 0;
                it.stale = it.path.empty() ||
                    it.shadow_idx >= 0 ||
                    !smap_find(it.path, &o2, &l2) || l2 > 64;
                if (!it.stale) { it.off = o2; it.len = l2; }
            }
        for (auto& b : breaks) {
            if (b.src.empty()) { b.stale = true; continue; }
            Expr X;
            if (expr_compile(b.src, X).empty()) {
                expr_seed(X);
                b.x = std::move(X);
                b.stale = false;
            } else b.stale = true;
        }
    };

    /* ---------------- control channel -------------------------- */
    if (ctl_enabled) {
        tplc::Status cst = ctl.open(ctl_path, 0660);
        if (!cst.ok())
            fprintf(stderr, "tether-plc: ctl %s failed: %s\n",
                    ctl_path.c_str(), cst.msg.c_str());
        /* else: keep running headless — ctl is optional per spec   */
    }

    uint64_t started_ns = mono_ns();

    ctl.on(TPLC_OP_PING, [&](int fd, uint16_t t,
                           const uint8_t*, uint32_t, uint64_t req) {
        tplc::CtlServer::W w;
        w.u64(mono_ns());
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    auto write_prog_status = [&](tplc::CtlServer::W& w) {
        TplcCtlProgStatus ps{};
        memcpy(ps.program_uuid, d.program_uuid, 16);
        memcpy(ps.name, d.name, TPLC_PROG_NAME_MAX);
        ps.state = prog_state;
        ps.task_count = d.task_count;
        ps.cycles = prog ? prog->ctx().cycle_no : 0;
        ps.last_fault_code = last_fault;
        ps.force_count = (uint32_t)forces.size();
        /* v2 (doc 16 §3.3): provenance + lineage + retain + swap */
        memcpy(ps.package_hash, pkg_hash, 32);
        memcpy(ps.layout_hash, d.layout_hash, 32);
        memcpy(ps.version, pkg_version, sizeof ps.version);
        ps.fault_task = fault_task;
        ps.fault_cycle = fault_cycle;
        ps.retain_restored = retain_restored;
        ps.retain_dirty_bytes =
            (prog && retain && retain->attached() && retain->dirty())
                ? (uint64_t)prog->retainSize() : 0;
        ps.retain_last_flush_ns = retain_last_flush_ns;
        ps.deployed_at_ns = lin_deployed_at_ns;
        ps.deployed_by_uid = lin_deployed_by;
        memcpy(ps.predecessor_uuid, lin_predecessor, 16);
        ps.swap_stage = quar.prog ? 1 : 0;
        ps.quarantine_left = quar.prog ? (uint32_t)quar.cycles_left : 0;
        ps.epoch = mgmt_epoch;
        /* proto-v3 shadow tail aggregates every loaded candidate —
           per-shadow detail lives on SHADOW_LIST / SHADOW_STATUS  */
        ps.shadow_state = 0;
        for (auto& sp : shadows)
            if (sp->prog) {
                ps.shadow_state = 1;
                ps.shadow_cycles += sp->cycles;
                ps.shadow_missed += sp->missed;
                ps.shadow_diff_count += sp->diff_count;
                if (sp->last_diff_cycle > ps.shadow_last_diff_cycle)
                    ps.shadow_last_diff_cycle = sp->last_diff_cycle;
            }
        w.bytes(&ps, sizeof ps);
        for (uint32_t i = 0; i < d.task_count; i++) {
            const TplcTaskDesc& td = d.tasks[i];
            TplcCtlTaskStat ts{};
            memcpy(ts.name, td.name, TPLC_TASK_NAME_MAX);
            ts.kind = td.kind;
            ts.state = prog_state == PS_RUNNING ? 1 : 0;
            if (prog && sched.suspended(*prog, i)) ts.state = 2;
            ts.period_ns = td.period_ns;
            if (prog) if (const auto* s = sched.stats(*prog, i)) {
                ts.runs = s->runs; ts.late = s->late;
                ts.faults = s->faults;
                ts.overruns = s->overruns;
                ts.exec_max_ns = s->exec_max_ns;
                ts.exec_avg_ns = s->execAvgNs();
                ts.last_late_ns = (int32_t)s->max_late_ns;
            }
            w.bytes(&ts, sizeof ts);
        }
    };

    ctl.on(TPLC_OP_PROG_STATUS, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        tplc::CtlServer::W w;
        write_prog_status(w);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_TASK_STATS, [&](int fd, uint16_t t,
                                   const uint8_t*, uint32_t,
                                   uint64_t req) {
        tplc::CtlServer::W w;
        write_prog_status(w);   /* same payload for now */
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_PROG_LIST, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        tplc::CtlServer::W w;
        w.u32(prog ? 1 : 0);            /* program count */
        if (prog) {
            w.bytes(d.program_uuid, 16);
            w.strn((const char*)d.name, TPLC_PROG_NAME_MAX);
            w.u8(prog_state); w.u8(0); w.u16(0);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_PROG_STOP, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        /* STOP halts scheduling only — state is kept (doc 04 §4);
           forces drop on stop (doc 12 §8 force_on_stop default:
           a hidden force surviving a stop is a safety hazard)      */
        /* doc 16 §2: illegal transitions error with current+requested
           — no silent no-ops                                        */
        if (prog_state != PS_RUNNING) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=stop",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        prog_state = PS_STOPPED;
        drop_all_shadows("stop");
        forces.clear();
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_STOPPED);
        audit(fd, "prog.stop", "");
        emit_transition(PS_RUNNING, PS_STOPPED, 0);
        TplcCtlProgStateChange sc{PS_RUNNING, PS_STOPPED, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });
    ctl.on(TPLC_OP_PROG_START, [&](int fd, uint16_t t,
                                   const uint8_t*, uint32_t,
                                   uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (prog_state != PS_STOPPED) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=start",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        prog->clearAbort();
        if (!prog_started) {
            tplc::Status sst = prog->start();
            if (!sst.ok()) {
                ctl.errorReply(fd, t, sst.code, sst.msg.c_str(),
                               req);
                return;
            }
            if (apply_pending_resume() < 0) {
                /* orchestrated replacement depends on the handoff —
                   a runtime that boots fresh under --resume-required
                   would silently lose the plant state, so dying is
                   the only honest outcome; the supervisor observes
                   the death and rolls back                          */
                fprintf(stderr, "tether-plc: resume required but "
                        "rejected at ctl start — exiting\n");
                exit(2);
            }
            prog_started = true;
        }
        prog_state = PS_RUNNING;
        arm_default_trace();
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_RUN);
        audit(fd, "prog.start", "");
        emit_transition(PS_STOPPED, PS_RUNNING, 0);
        TplcCtlProgStateChange sc{PS_STOPPED, PS_RUNNING, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });
    /* kill: set the abort flag and deschedule immediately — ctl ops
       run between ticks, so no task is in-flight (doc 04 §4 kill)  */
    ctl.on(TPLC_OP_PROG_KILL, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        if (!prog || prog_state != PS_RUNNING) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=kill",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        /* ctl ops run between ticks, so no task is in-flight: set the
           abort flag (harmless pending), deschedule immediately, and
           let start clear the flag — immediate kill per doc 04 §4   */
        prog->requestAbort();
        prog_state = PS_STOPPED;
        drop_all_shadows("kill");
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_STOPPED);
        emit_transition(PS_RUNNING, PS_STOPPED, 0);
        TplcCtlProgStateChange sc{PS_RUNNING, PS_STOPPED, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });
    /* reset {u8 warm}: warm keeps retain bytes + file, cold zeroes
       both (doc 04 §4). Requires STOPPED.                         */
    ctl.on(TPLC_OP_PROG_RESET, [&](int fd, uint16_t t,
                                   const uint8_t* payload, uint32_t len,
                                   uint64_t req) {
        if (!prog || prog_state != PS_STOPPED) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=reset",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        bool warm = len >= 1 ? payload[0] != 0 : true;
        if (!warm && retain && retain->attached()) retain->clear();
        tplc::Status rst = prog->reset(warm);
        if (!rst.ok()) {
            ctl.errorReply(fd, t, rst.code, rst.msg.c_str(), req);
            return;
        }
        prog_started = true;
        TplcCtlProgStateChange sc{PS_STOPPED, PS_STOPPED, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });
    ctl.on(TPLC_OP_PROG_UNLOAD, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (prog_state == PS_RUNNING) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                           "current=running requested=unload", req);
            return;
        }
        unload_program();
        /* an intentionally empty plc recovers empty — drop the
           bootgen lineage mirror with the program */
        ::unlink(bootgen_path().c_str());
        mgmt_epoch++;
        emit_transition(PS_STOPPED, PS_EMPTY, 0);
        TplcCtlProgStateChange sc{PS_STOPPED, PS_EMPTY, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });
    /* prepare {u16 len + path} or {16B package_uuid in --packages}:
       load (or swap to) a module — lands STOPPED; start runs init */
    /* plan 20: update ops authenticate against the update policy —
       strict upgrades every update to require-trusted regardless of
       the boot --sig-policy. --update-auth-map overrides per channel
       (peer uid, then role) and may name a different trust root;
       channels without an entry use the global policy. */
    const std::string update_policy =
        update_auth == "strict" ? "require-trusted" : sig_policy;
    auto update_auth_for = [&](int fd)
            -> std::pair<std::string, std::string> {
        uint32_t pid, uid, gid;
        if (ctl.peerCred(fd, &pid, &uid, &gid)) {
            auto u = update_auth_uid.find(uid);
            if (u != update_auth_uid.end())
                return {u->second.policy,
                        u->second.trust_dir.empty()
                            ? trust_dir : u->second.trust_dir};
        }
        auto it = update_auth_map.find(ctl.roleOf(fd));
        if (it == update_auth_map.end())
            return {update_policy, trust_dir};
        return {it->second.policy,
                it->second.trust_dir.empty() ? trust_dir
                                             : it->second.trust_dir};
    };
    /* Bootgen lineage mirror: the last successfully activated package
       is copied to <packages>/bootgen.tplc so a process restart boots
       the deployed generation instead of the factory-embedded one.
       Best-effort — the in-memory online change is already committed;
       a mirror failure degrades crash recovery to the embedded
       artifact and is worth a loud warning, never a failed swap. */
    /* Only monolith-self-managed deployments mirror: a static binary
       booted without an explicit --package owns its generation
       lineage itself. Dynamic boots leave generation bookkeeping to
       the operator/deploy tooling that owns the artifact flow —
       writing bootgen there would be pure pollution. */
    const bool bootgen_active = bootgen_self_managed;
    auto bootgen_mirror = [&](const std::string& src) {
        if (!bootgen_active) return;
        mkdir(packages_dir.c_str(), 0755);
        const std::string dst = bootgen_path();
        const std::string staging = dst + ".tmp";
        std::error_code ec;
        std::filesystem::copy_file(src, staging,
                                   std::filesystem::copy_options::overwrite_existing,
                                   ec);
        if (ec || ::rename(staging.c_str(), dst.c_str()) != 0) {
            ::unlink(staging.c_str());
            fprintf(stderr, "tether-plc: WARNING bootgen mirror of %s "
                            "failed — crash recovery boots the embedded "
                            "generation\n", src.c_str());
        }
    };

    ctl.on(TPLC_OP_PROG_PREPARE, [&](int fd, uint16_t t,
                                     const uint8_t* payload,
                                     uint32_t len, uint64_t req) {
        if (prog_state == PS_RUNNING) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                           "current=running requested=prepare", req);
            return;
        }
        std::string path;
        if (!uuid_or_path(payload, len, packages_dir, path)) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "uuid or path", req);
            return;
        }
        std::string mpath = path;
        std::string tmp_so;
        std::vector<uint8_t> layd_b, smap_b, iomap_b; /* sections borrow pk */
        uint8_t new_hash[32] = {};
        std::string new_ver;
        /* .tplc → extract target_obj; .so → load directly */
        if (path.size() >= 5 &&
            path.compare(path.size() - 5, 5, ".tplc") == 0) {
            auto pres = tplc::Package::open(path);
            if (!pres.ok()) {
                ctl.errorReply(fd, t, pres.st.code,
                               pres.st.msg.c_str(), req);
                return;
            }
            tplc::Package pk = std::move(pres.value);
            auto ua = update_auth_for(fd);
            tplc::Status sgst = pk.verifySignature(ua.first, ua.second);
            if (!sgst.ok()) {
                ctl.errorReply(fd, t, sgst.code, sgst.msg.c_str(), req);
                return;
            }
            auto vst = pk.validateForLoad(false);
            if (!vst.ok()) {
                ctl.errorReply(fd, t, vst.code, vst.msg.c_str(), req);
                return;
            }
            auto rst = pk.checkRequires(tplc_image_in_size(&img),
                                        tplc_image_out_size(&img));
            if (!rst.ok()) {
                ctl.errorReply(fd, t, rst.code, rst.msg.c_str(), req);
                return;
            }
            tplc::PkgSection sec{};
            if (pk.section(TPLC_SEC_LAYOUT_DESC, sec))
                layd_b.assign(sec.data, sec.data + sec.size);
            if (pk.section(TPLC_SEC_SYMMAP, sec))
                smap_b.assign(sec.data, sec.data + sec.size);
            if (pk.section(TPLC_SEC_DEPLOY_MAP, sec))
                iomap_b.assign(sec.data, sec.data + sec.size);
            memcpy(new_hash, pk.header().content_hash, 32);
            new_ver = manifest_str(pk.manifestJson(), "version");
            tplc::PkgSection obj{};
            if (!pk.section(TPLC_SEC_TARGET_OBJ, obj)) {
                ctl.errorReply(fd, t, TPLC_E_PKG_TOC,
                               "no target_obj", req);
                return;
            }
            char tp[] = "/tmp/tplc_prep_XXXXXX";
            int tfd = mkstemp(tp);
            if (tfd < 0 ||
                write(tfd, obj.data, obj.size) != (ssize_t)obj.size) {
                if (tfd >= 0) close(tfd);
                ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                               "extract failed", req);
                return;
            }
            close(tfd);
            tmp_so = tp; mpath = tmp_so;
        } else {
            /* a raw module path carries no signature section — only
               the open policy may load it; require* needs a .tplc
               package so the image is authenticated */
            auto ua = update_auth_for(fd);
            if (ua.first != "open") {
                ctl.errorReply(fd, t, TPLC_E_SIG_REQUIRED,
                               "unsigned module: .tplc package required",
                               req);
                return;
            }
        }
        /* the program being replaced (if any) is the predecessor —
           load_program destroys it, so capture its uuid first       */
        uint8_t old_uuid[16] = {};
        if (prog) memcpy(old_uuid, prog->desc().program_uuid, 16);
        tplc::Status lst = load_program(mpath);
        if (!lst.ok()) {
            ctl.errorReply(fd, t, lst.code, lst.msg.c_str(), req);
            return;
        }
        /* install the package's debug descriptors so resolve/watch/
           expr ops see symbols for prepare-loaded programs too */
        pkg_layd = std::move(layd_b);
        pkg_smap = std::move(smap_b);
        pkg_iomap = std::move(iomap_b);
        /* management lineage (doc 16 §3.3): deployer is the
           kernel-attested uid of the requesting client              */
        memcpy(lin_predecessor, old_uuid, 16);
        memcpy(pkg_hash, new_hash, 32);
        snprintf(pkg_version, sizeof pkg_version, "%s", new_ver.c_str());
        lin_deployed_at_ns = realtime_ns();
        uint32_t _p, _g;
        ctl.peerCred(fd, &_p, &lin_deployed_by, &_g);
        mgmt_epoch++;
        audit(fd, "prog.prepare",
              std::string((const char*)d.name,
                          strnlen((const char*)d.name,
                                  TPLC_PROG_NAME_MAX)));
        /* bootgen mirrors packages only — a bare-module prepare has
           no package artifact to recover. Use the ctl-supplied package
           path here, not mpath: .tplc input is extracted to a temporary
           module before load_program, so testing mpath would never
           mirror the stop/prepare/start deployment path. */
        if (path.size() >= 5 &&
            path.compare(path.size() - 5, 5, ".tplc") == 0)
            bootgen_mirror(path);
        emit_transition(PS_EMPTY, PS_STOPPED, 0);
        tplc_image_set_plc_status(&img, TPLC_IMG_PLC_STOPPED);
        TplcCtlProgStateChange sc{PS_EMPTY, PS_STOPPED, 0};
        ctl.reply(fd, t, &sc, sizeof sc, req);
    });

    /* ---------------- online change (doc 08) ----------------------
       PROG_LAYOUT: live layout query for `tplcc --change-against`.
       PROG_SWAP: migrate-and-swap of the running program against a
       staged package — snapshot → tplc_migrate → pointer commit →
       quarantine. PROG_ROLLBACK: restore inside the window.       */
    ctl.on(TPLC_OP_PROG_LAYOUT, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        std::vector<uint8_t> out(48 + pkg_layd.size());
        memcpy(out.data(), d.program_uuid, 16);
        memcpy(out.data() + 16, d.layout_hash, 32);
        if (!pkg_layd.empty())
            memcpy(out.data() + 48, pkg_layd.data(), pkg_layd.size());
        ctl.reply(fd, t, out.data(), (uint32_t)out.size(), req);
    });

    ctl.on(TPLC_OP_PROG_ROLLBACK, [&](int fd, uint16_t t,
                                      const uint8_t*, uint32_t,
                                      uint64_t req) {
        if (!quar.prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no quarantined program", req);
            return;
        }
        do_rollback();
        audit(fd, "prog.rollback",
              std::string((const char*)d.name,
                          strnlen((const char*)d.name,
                                  TPLC_PROG_NAME_MAX)));
        emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_RUNNING, 2);
        fprintf(stderr, "tether-plc: rollback restored prior program\n");
        ctl.replyEmpty(fd, t, req);
    });

    /* process-restart handoff (doc 08 §9): serialize the live blob
       for a successor process. ctl servicing already quiesces the
       scan the same way the swap snapshot relies on, so the blob is
       consistent without extra locking. */
    ctl.on(TPLC_OP_PROG_FREEZE, [&](int fd, uint16_t t,
                                    const uint8_t* payload,
                                    uint32_t len, uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        std::string path = freeze_path;
        if (len >= 2) {
            uint16_t plen;
            memcpy(&plen, payload, 2);
            if (2u + plen > len) {
                ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                               "{u16 plen, path}", req);
                return;
            }
            if (plen) path.assign((const char*)payload + 2, plen);
        }
        if (path.empty()) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "no --freeze default and no path given", req);
            return;
        }
        uint64_t cyc = prog->ctx().cycle_no;
        std::string ferr;
        if (!freeze_write(path, *prog, prog_state == PS_RUNNING,
                          cyc, &ferr)) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_RESOURCE, ferr.c_str(),
                           req);
            return;
        }
        audit(fd, "prog.freeze", path);
        fprintf(stderr, "tether-plc: state frozen → %s "
                "(%llu bytes blob, cycle %llu)\n", path.c_str(),
                (unsigned long long)prog->blobSize(),
                (unsigned long long)cyc);
        ctl.replyEmpty(fd, t, req);
    });

    ctl.on(TPLC_OP_PROG_SWAP, [&](int fd, uint16_t t,
                                  const uint8_t* payload,
                                  uint32_t len, uint64_t req) {
        if (prog_state != PS_RUNNING || !prog) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=swap",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        /* resolve the staged package — 16B uuid or {len,path} */
        std::string path;
        if (!uuid_or_path(payload, len, packages_dir, path)) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "uuid or path", req);
            return;
        }
        auto pres = tplc::Package::open(path);
        if (!pres.ok()) {
            ctl.errorReply(fd, t, pres.st.code, pres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Package pk = std::move(pres.value);
        auto ua = update_auth_for(fd);
        tplc::Status sgst = pk.verifySignature(ua.first, ua.second);
        if (!sgst.ok()) {
            ctl.errorReply(fd, t, sgst.code, sgst.msg.c_str(), req);
            return;
        }
        auto vst = pk.validateForLoad(false);
        if (!vst.ok()) {
            ctl.errorReply(fd, t, vst.code, vst.msg.c_str(), req);
            return;
        }
        auto rst = pk.checkRequires(tplc_image_in_size(&img),
                                    tplc_image_out_size(&img));
        if (!rst.ok()) {
            ctl.errorReply(fd, t, rst.code, rst.msg.c_str(), req);
            return;
        }
        tplc::PkgSection obj{}, migd{}, layd{}, smap{}, imap{};
        if (!pk.section(TPLC_SEC_TARGET_OBJ, obj)) {
            ctl.errorReply(fd, t, TPLC_E_PKG_TOC, "no target_obj",
                           req);
            return;
        }
        bool has_migd = pk.section(TPLC_SEC_MIGRATE_DESC, migd);
        /* references are layout-relative: the migrate plan resets them
           (kind=3 dropped, aux bit1) and the swap says so loudly    */
        if (has_migd && migd.size >= 38) {
            const uint8_t* m = migd.data;
            uint16_t vlen; memcpy(&vlen, m + 32, 2);
            size_t at = 34 + vlen;
            at += (4 - (at % 4)) % 4;
            if (at + 4 <= migd.size) {
                uint32_t nr; memcpy(&nr, m + at, 4); at += 4;
                uint32_t refs = 0, kept = 0;
                for (uint32_t i = 0; i < nr && at + 16 <= migd.size;
                     i++, at += 16) {
                    uint8_t kind = m[at];
                    uint32_t aux; memcpy(&aux, m + at + 12, 4);
                    if (kind == 3 && (aux & 2)) refs++;
                    /* bit2: a reference copy the planner kept because
                       the referenced layout did not move */
                    if (kind == 0 && (aux & 4)) kept++;
                }
                if (refs || kept)
                    fprintf(stderr,
                            "tether-plc: online change: %u reference "
                            "field(s) preserved (layout unchanged), "
                            "%u reset (layout moved)\n", kept, refs);
            }
        }
        pk.section(TPLC_SEC_LAYOUT_DESC, layd);
        pk.section(TPLC_SEC_SYMMAP, smap);
        pk.section(TPLC_SEC_DEPLOY_MAP, imap);
        char tp[] = "/tmp/tplc_swap_XXXXXX";
        int tfd = mkstemp(tp);
        if (tfd < 0 ||
            write(tfd, obj.data, obj.size) != (ssize_t)obj.size) {
            if (tfd >= 0) close(tfd);
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                           "extract failed", req);
            return;
        }
        close(tfd);
        auto mres = tplc::Module::open(tp, TPLC_EXT_EVENT_TASKS);
        if (!mres.ok()) {
            ctl.errorReply(fd, t, mres.st.code, mres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Module nmod = std::move(mres.value);
        const TplcProgramDescriptor& nd = nmod.descriptor();
        if (nd.image_in_bytes > tplc_image_in_size(&img) ||
            nd.image_out_bytes > tplc_image_out_size(&img)) {
            ctl.errorReply(fd, t, TPLC_E_IMG_TOO_SMALL,
                           "image too small", req);
            return;
        }
        bool same_layout =
            memcmp(nd.layout_hash, d.layout_hash, 32) == 0;
        if (!same_layout) {
            if (!nmod.hasMigrate() || !has_migd) {
                ctl.errorReply(fd, t, TPLC_E_MIGRATE_LAYOUT,
                               "no migrate path in package", req);
                return;
            }
            /* §8.2 race gate: migd predecessor hash vs live layout */
            if (migd.size < 32 ||
                memcmp(migd.data, d.layout_hash, 32) != 0) {
                uint8_t rep[64] = {};
                memcpy(rep, d.layout_hash, 32);
                if (migd.size >= 32)
                    memcpy(rep + 32, migd.data, 32);
                ctl.reply(fd, t, rep, sizeof rep, req); /* both hashes */
                fprintf(stderr,
                        "tether-plc: swap refused — SWAP_RACE "
                        "(compiled against stale layout)\n");
                return;
            }
        }
        auto nres = tplc::Program::create(nmod, pcfg);
        if (!nres.ok()) {
            ctl.errorReply(fd, t, nres.st.code, nres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Program nprog = std::move(nres.value);
        tplc::Status ist = nprog.start();      /* tplc_init: defaults */
        if (!ist.ok()) {
            ctl.errorReply(fd, t, ist.code, ist.msg.c_str(), req);
            return;
        }
        /* the pause: blob snapshot — everything else runs off-cycle
           relative to the old program which simply is not ticked
           while ctl is being serviced                              */
        std::vector<uint8_t> snap = prog->snapshotBlob();
        TplcMigrateCtx mo{};
        memset(&mo, 0, sizeof mo);
        if (same_layout) {
            if (nprog.blobSize() == snap.size())
                memcpy(nprog.blob(), snap.data(), snap.size());
        } else {
            int32_t mrc = nprog.migrateFrom(*prog, migd.data,
                                            migd.size, &mo);
            if (mrc != 0) {
                /* migrate refused/failed — old program untouched */
                uint8_t rep[8];
                memcpy(rep, &mo.out_status, 4);
                memcpy(rep + 4, &mo.out_first_error, 4);
                ctl.reply(fd, t, rep, sizeof rep, req);
                fprintf(stderr,
                        "tether-plc: migrate rc=%d status=%u — "
                        "swap aborted, old program running\n",
                        mrc, mo.out_status);
                return;
            }
        }
        /* commit: quarantine old, adopt new — the scheduler keeps
           Program* pointers, so registration happens only after
           every object rests at its final storage address (heap
           Modules move owners freely — their address never does)   */
        adopt_begin();
        std::vector<bool> susp = snapshot_suspension(*prog);
        sched.removeProgram(*prog);
        tplc::Program oldp = std::move(*prog);
        prog.reset();
        quar.prog.emplace(std::move(oldp));
        quar.mod = std::move(mod);
        mod.reset();
        quar.layd = std::move(pkg_layd);
        quar.smap = std::move(pkg_smap);
        sdiff.ready = true;
        sdiff.same_layout = same_layout;
        sdiff.mig_status = same_layout ? 0 : mo.out_status;
        sdiff.migd.clear();
        /* only a real migrate ran the MIGD rules; same-layout swaps
           byte-copy the blob and the embedded table is a stale
           description of the packaged predecessor                  */
        if (!same_layout && migd.data && migd.size)
            sdiff.migd.assign(migd.data, migd.data + migd.size);
        sdiff.old_blob = std::move(snap);
        sdiff.old_smap = quar.smap;
        drop_all_shadows("swap");   /* candidate is stale post-swap    */
        forces.clear();   /* new blob layout — overrides are stale */
        trace_ch.clear();
        hist_names.clear();
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        quar.cycles_left = quarantine_cycles;
        mod = std::make_unique<tplc::Module>(std::move(nmod));
        /* rebind: Program::create captured &nmod — retarget the new
           program's mod_ to the heap Module before it ticks        */
        prog.emplace(std::move(nprog));
        prog->rebindModule(*mod);
        if (arm_eventlog) arm_eventlog();
        sched.addProgram(*prog);
        apply_suspension(*prog, susp);
        adopt_end();
        d = mod->descriptor();
        if (layd.data && layd.size)
            pkg_layd.assign(layd.data, layd.data + layd.size);
        else
            pkg_layd.clear();
        if (smap.data && smap.size)
            pkg_smap.assign(smap.data, smap.data + smap.size);
        else
            pkg_smap.clear();
        if (imap.data && imap.size)
            pkg_iomap.assign(imap.data, imap.data + imap.size);
        else
            pkg_iomap.clear();
        if (!retain_dir.empty()) {
            if (!retain) retain.emplace();
            retain->close();
            uint64_t lh;
            memcpy(&lh, d.layout_hash, 8);
            /* no load(): the migrated blob already carries retain */
            retain->open(retain_dir, d.program_uuid, lh,
                         prog->retainSize());
        }
        reresolve_subs();
        prog_state = PS_RUNNING;
        prog_started = true;
        arm_default_trace();
        last_fault = 0;
        fprintf(stderr,
                "tether-plc: online change committed (%s, "
                "quarantine %d scans)\n",
                same_layout ? "module-swap" : "migrated",
                quarantine_cycles);
        /* lineage (doc 16 §3.3): quarantined program is the
           predecessor; deployer is the requesting client's uid      */
        memcpy(lin_predecessor, quar.prog->desc().program_uuid, 16);
        /* quarantined side keeps the prior package identity so
           rollback restores lineage, not just code                  */
        memcpy(quar.hash, pkg_hash, 32);
        snprintf(quar.ver, sizeof quar.ver, "%s", pkg_version);
        memcpy(pkg_hash, pk.header().content_hash, 32);
        snprintf(pkg_version, sizeof pkg_version, "%s",
                 manifest_str(pk.manifestJson(), "version").c_str());
        lin_deployed_at_ns = realtime_ns();
        {
            uint32_t _p, _g;
            ctl.peerCred(fd, &_p, &lin_deployed_by, &_g);
        }
        mgmt_epoch++;
        audit(fd, "prog.swap",
              std::string((const char*)d.name,
                          strnlen((const char*)d.name,
                                  TPLC_PROG_NAME_MAX)));
        bootgen_mirror(path);
        emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_RUNNING, 0);
        uint8_t rep[8];
        memcpy(rep, &mo.out_status, 4);
        memcpy(rep + 4, &mo.out_first_error, 4);
        ctl.reply(fd, t, rep, sizeof rep, req);
    });

    /* ---- shadow run ops (doc 19 §3) -----------------------------

       SHADOW_LOAD stages a candidate program: sig-checked like a
       swap, blob seeded by migrate-from-active (or same-layout byte
       copy), tasks registered on the shadow scheduler.            */
    ctl.on(TPLC_OP_SHADOW_LOAD, [&](int fd, uint16_t t,
                                    const uint8_t* payload,
                                    uint32_t len, uint64_t req) {
        if (prog_state != PS_RUNNING || !prog) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=shadow.load",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        if (shadows.size() >= MAX_SHADOWS) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                           "shadow slots full", req);
            return;
        }
        std::string path;
        if (!uuid_or_path(payload, len, packages_dir, path)) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "uuid or path", req);
            return;
        }
        auto pres = tplc::Package::open(path);
        if (!pres.ok()) {
            ctl.errorReply(fd, t, pres.st.code, pres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Package pk = std::move(pres.value);
        auto ua = update_auth_for(fd);
        tplc::Status sgst = pk.verifySignature(ua.first, ua.second);
        if (!sgst.ok()) {
            ctl.errorReply(fd, t, sgst.code, sgst.msg.c_str(), req);
            return;
        }
        auto vst = pk.validateForLoad(false);
        if (!vst.ok()) {
            ctl.errorReply(fd, t, vst.code, vst.msg.c_str(), req);
            return;
        }
        auto rst = pk.checkRequires(tplc_image_in_size(&img),
                                    tplc_image_out_size(&img));
        if (!rst.ok()) {
            ctl.errorReply(fd, t, rst.code, rst.msg.c_str(), req);
            return;
        }
        tplc::PkgSection obj{}, migd{}, layd{}, smap{}, imap{};
        if (!pk.section(TPLC_SEC_TARGET_OBJ, obj)) {
            ctl.errorReply(fd, t, TPLC_E_PKG_TOC, "no target_obj",
                           req);
            return;
        }
        bool has_migd = pk.section(TPLC_SEC_MIGRATE_DESC, migd);
        /* references are layout-relative: the migrate plan resets them
           (kind=3 dropped, aux bit1) and the swap says so loudly    */
        if (has_migd && migd.size >= 38) {
            const uint8_t* m = migd.data;
            uint16_t vlen; memcpy(&vlen, m + 32, 2);
            size_t at = 34 + vlen;
            at += (4 - (at % 4)) % 4;
            if (at + 4 <= migd.size) {
                uint32_t nr; memcpy(&nr, m + at, 4); at += 4;
                uint32_t refs = 0, kept = 0;
                for (uint32_t i = 0; i < nr && at + 16 <= migd.size;
                     i++, at += 16) {
                    uint8_t kind = m[at];
                    uint32_t aux; memcpy(&aux, m + at + 12, 4);
                    if (kind == 3 && (aux & 2)) refs++;
                    /* bit2: a reference copy the planner kept because
                       the referenced layout did not move */
                    if (kind == 0 && (aux & 4)) kept++;
                }
                if (refs || kept)
                    fprintf(stderr,
                            "tether-plc: online change: %u reference "
                            "field(s) preserved (layout unchanged), "
                            "%u reset (layout moved)\n", kept, refs);
            }
        }
        pk.section(TPLC_SEC_LAYOUT_DESC, layd);
        pk.section(TPLC_SEC_SYMMAP, smap);
        pk.section(TPLC_SEC_DEPLOY_MAP, imap);
        char tp[] = "/tmp/tplc_shadow_XXXXXX";
        int tfd = mkstemp(tp);
        if (tfd < 0 ||
            write(tfd, obj.data, obj.size) != (ssize_t)obj.size) {
            if (tfd >= 0) close(tfd);
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                           "extract failed", req);
            return;
        }
        close(tfd);
        auto mres = tplc::Module::open(tp, TPLC_EXT_EVENT_TASKS);
        if (!mres.ok()) {
            ctl.errorReply(fd, t, mres.st.code, mres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Module nmod = std::move(mres.value);
        const TplcProgramDescriptor& nd = nmod.descriptor();
        for (auto& sp : shadows)
            if (sp->prog &&
                !memcmp(nd.program_uuid,
                        sp->prog->desc().program_uuid, 16)) {
                ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                               "shadow already loaded", req);
                return;
            }
        if (nd.image_in_bytes > tplc_image_in_size(&img) ||
            nd.image_out_bytes > tplc_image_out_size(&img)) {
            ctl.errorReply(fd, t, TPLC_E_IMG_TOO_SMALL,
                           "image too small", req);
            return;
        }
        bool same_layout =
            memcmp(nd.layout_hash, d.layout_hash, 32) == 0;
        if (!same_layout) {
            if (!nmod.hasMigrate() || !has_migd) {
                ctl.errorReply(fd, t, TPLC_E_MIGRATE_LAYOUT,
                               "no migrate path in package", req);
                return;
            }
            if (migd.size < 32 ||
                memcmp(migd.data, d.layout_hash, 32) != 0) {
                uint8_t rep[64] = {};
                memcpy(rep, d.layout_hash, 32);
                if (migd.size >= 32)
                    memcpy(rep + 32, migd.data, 32);
                ctl.reply(fd, t, rep, sizeof rep, req);
                fprintf(stderr,
                        "tether-plc: shadow load refused — SWAP_RACE "
                        "(compiled against stale layout)\n");
                return;
            }
        }
        auto nres = tplc::Program::create(nmod, pcfg);
        if (!nres.ok()) {
            ctl.errorReply(fd, t, nres.st.code, nres.st.msg.c_str(),
                           req);
            return;
        }
        tplc::Program nprog = std::move(nres.value);
        tplc::Status ist = nprog.start();
        if (!ist.ok()) {
            ctl.errorReply(fd, t, ist.code, ist.msg.c_str(), req);
            return;
        }
        /* seed the shadow blob from the live program: same-layout
           byte copy, or tplc_migrate with the package MIGD          */
        TplcMigrateCtx mo{};
        memset(&mo, 0, sizeof mo);
        std::vector<uint8_t> snap = prog->snapshotBlob();
        if (same_layout) {
            if (nprog.blobSize() == snap.size())
                memcpy(nprog.blob(), snap.data(), snap.size());
        } else {
            int32_t mrc = nprog.migrateFrom(*prog, migd.data,
                                            migd.size, &mo);
            if (mrc != 0) {
                uint8_t rep[8];
                memcpy(rep, &mo.out_status, 4);
                memcpy(rep + 4, &mo.out_first_error, 4);
                ctl.reply(fd, t, rep, sizeof rep, req);
                fprintf(stderr,
                        "tether-plc: shadow migrate rc=%d "
                        "status=%u — not loaded\n", mrc, mo.out_status);
                return;
            }
        }
        Shadow sh;
        sh.mig_ready = true;
        sh.same_layout = same_layout;
        sh.mig_status = same_layout ? 0 : mo.out_status;
        if (!same_layout && migd.data && migd.size)
            sh.migd.assign(migd.data, migd.data + migd.size);
        if (layd.data && layd.size)
            sh.layd.assign(layd.data, layd.data + layd.size);
        if (smap.data && smap.size)
            sh.smap.assign(smap.data, smap.data + smap.size);
        if (imap.data && imap.size)
            sh.imap.assign(imap.data, imap.data + imap.size);
        memcpy(sh.pkg_hash, pk.header().content_hash, 32);
        snprintf(sh.pkg_version, sizeof sh.pkg_version, "%s",
                 manifest_str(pk.manifestJson(), "version").c_str());
        sh.mod = std::make_unique<tplc::Module>(std::move(nmod));
        sh.prog.emplace(std::move(nprog));
        sh.prog->rebindModule(*sh.mod);
        /* the scheduler keeps Program* — register only after the
           Program rests at its final address inside the heap slot */
        sh.pkg_path = path;
        auto sp = std::make_unique<Shadow>(std::move(sh));
        sp->sched.addProgram(*sp->prog);
        shadows.push_back(std::move(sp));
        audit(fd, "shadow.load", path);
        fprintf(stderr, "tether-plc: shadow loaded (%.*s)\n",
                TPLC_PROG_NAME_MAX, (const char*)nd.name);
        tplc::CtlServer::W w;
        w.u8(1);                    /* loaded */
        w.bytes(shadows.back()->prog->desc().program_uuid, 16);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    auto write_shadow_status = [&](tplc::CtlServer::W& w, Shadow& s) {
        const TplcProgramDescriptor& sd = s.prog->desc();
        TplcCtlShadowStatus ss{};
        memcpy(ss.program_uuid, sd.program_uuid, 16);
        memcpy(ss.name, sd.name, TPLC_PROG_NAME_MAX);
        ss.state = 1;
        ss.cycles = s.cycles;
        ss.missed = s.missed;
        ss.diff_count = s.diff_count;
        ss.last_diff_cycle = s.last_diff_cycle;
        for (uint32_t i = 0; i < sd.task_count; i++)
            if (const auto* st = s.sched.stats(*s.prog, i))
                ss.runs += st->runs;
        w.bytes(&ss, sizeof ss);
    };

    /* every shadow op resolves its target through pick_shadow: an
       optional trailing {u16 slen, sel} (uuid or name); no selector
       means "the only one loaded"                          */
    ctl.on(TPLC_OP_SHADOW_STATUS, [&](int fd, uint16_t t,
                                      const uint8_t* p, uint32_t n,
                                      uint64_t req) {
        size_t idx; const char* msg;
        int32_t rc = pick_shadow(p, n, 0, &idx, &msg);
        if (rc) { ctl.errorReply(fd, t, rc, msg, req); return; }
        tplc::CtlServer::W w;
        if (idx == SIZE_MAX) w.u8(0);
        else write_shadow_status(w, *shadows[idx]);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* SHADOW_LIST: every loaded candidate, insertion order — the
       enumeration STATUS alone cannot give with several shadows  */
    ctl.on(TPLC_OP_SHADOW_LIST, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        tplc::CtlServer::W w;
        w.u32((uint32_t)shadows.size());
        for (auto& sp : shadows) write_shadow_status(w, *sp);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    ctl.on(TPLC_OP_SHADOW_COMPARE, [&](int fd, uint16_t t,
                                       const uint8_t* p, uint32_t n,
                                       uint64_t req) {
        size_t idx; const char* msg;
        int32_t rc = pick_shadow(p, n, 4, &idx, &msg);
        if (rc) { ctl.errorReply(fd, t, rc, msg, req); return; }
        if (n < 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 max}", req);
            return;
        }
        uint32_t maxn; memcpy(&maxn, p, 4);
        tplc::CtlServer::W w;
        if (idx == SIZE_MAX) {
            w.u32(0); ctl.reply(fd, t, w.data(), w.size(), req);
            return;
        }
        Shadow& sh = *shadows[idx];
        size_t have = sh.diffs.size();
        size_t take = std::min<size_t>(maxn, have);
        /* ring holds chronological entries; reply the newest `take`
           oldest-first                                              */
        w.u32((uint32_t)take);
        for (size_t i = have - take; i < have; i++) {
            const ShadowDiff& df = sh.diffs[i];
            w.u64(df.cycle); w.u64(df.img_off); w.u32(df.len);
            w.bytes(df.active_bytes, 32);
            w.bytes(df.shadow_bytes, 32);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* shadow→image preview: read the candidate's would-be %Q region
       live, without promoting — same range/bounds rules as DBG_READ */
    ctl.on(TPLC_OP_SHADOW_IMAGE, [&](int fd, uint16_t t,
                                     const uint8_t* p, uint32_t n,
                                     uint64_t req) {
        size_t idx; const char* msg;
        int32_t rc = pick_shadow(p, n, 12, &idx, &msg);
        if (rc) { ctl.errorReply(fd, t, rc, msg, req); return; }
        if (n < 12) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u64 off, u32 len}", req);
            return;
        }
        if (idx == SIZE_MAX) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                           req);
            return;
        }
        Shadow& sh = *shadows[idx];
        uint64_t off; uint32_t rl;
        memcpy(&off, p, 8); memcpy(&rl, p + 8, 4);
        const uint64_t outb = sh.prog->desc().image_out_bytes;
        if (off > outb || rl > outb - off) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range outside shadow image", req);
            return;
        }
        ctl.reply(fd, t, sh.prog->imageOut() + off, rl, req);
    });

    ctl.on(TPLC_OP_SHADOW_DROP, [&](int fd, uint16_t t,
                                    const uint8_t* p, uint32_t n,
                                    uint64_t req) {
        size_t idx; const char* msg;
        int32_t rc = pick_shadow(p, n, 0, &idx, &msg);
        if (rc) { ctl.errorReply(fd, t, rc, msg, req); return; }
        if (idx == SIZE_MAX) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                           req);
            return;
        }
        drop_shadow_at(idx, "op");
        audit(fd, "shadow.drop", "op");
        ctl.replyEmpty(fd, t, req);
    });

    ctl.on(TPLC_OP_SHADOW_RESET, [&](int fd, uint16_t t,
                                     const uint8_t* p, uint32_t n,
                                     uint64_t req) {
        size_t idx; const char* msg;
        int32_t rc = pick_shadow(p, n, 0, &idx, &msg);
        if (rc) { ctl.errorReply(fd, t, rc, msg, req); return; }
        if (idx == SIZE_MAX) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                           req);
            return;
        }
        Shadow& sh = *shadows[idx];
        TplcMigrateCtx mo{};
        memset(&mo, 0, sizeof mo);
        std::vector<uint8_t> snap = prog->snapshotBlob();
        if (sh.same_layout) {
            if (sh.prog->blobSize() == snap.size())
                memcpy(sh.prog->blob(), snap.data(), snap.size());
            mo.out_status = 0;
        } else {
            if (sh.migd.empty()) {
                ctl.errorReply(fd, t, TPLC_E_MIGRATE_LAYOUT,
                               "no migrate descriptor", req);
                return;
            }
            int32_t mrc = sh.prog->migrateFrom(
                *prog, sh.migd.data(), sh.migd.size(), &mo);
            if (mrc != 0) {
                uint8_t rep[8];
                memcpy(rep, &mo.out_status, 4);
                memcpy(rep + 4, &mo.out_first_error, 4);
                ctl.reply(fd, t, rep, sizeof rep, req);
                return;
            }
        }
        sh.diffs.clear(); sh.diff_wr = 0;
        sh.diff_count = 0; sh.last_diff_cycle = 0;
        audit(fd, "shadow.reset", "resync");
        uint8_t rep[8];
        memcpy(rep, &mo.out_status, 4);
        memcpy(rep + 4, &mo.out_first_error, 4);
        ctl.reply(fd, t, rep, sizeof rep, req);
    });

    /* SHADOW_PROMOTE: quarantine active, adopt the selected shadow —
       same commit dance as swap, except the blob is already live
       and no migrate runs here (it ran at SHADOW_LOAD). Promoting
       drops every other candidate: their blobs were seeded from
       the pre-promote program and their migrate descriptors no
       longer match the new active layout                     */
    ctl.on(TPLC_OP_SHADOW_PROMOTE, [&](int fd, uint16_t t,
                                       const uint8_t* p, uint32_t n,
                                       uint64_t req) {
        if (prog_state != PS_RUNNING || !prog) {
            char m[64];
            snprintf(m, sizeof m, "current=%u requested=promote",
                     prog_state);
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, m, req);
            return;
        }
        size_t pidx; const char* pmsg;
        int32_t prc = pick_shadow(p, n, 0, &pidx, &pmsg);
        if (prc) { ctl.errorReply(fd, t, prc, pmsg, req); return; }
        if (pidx == SIZE_MAX) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                           req);
            return;
        }
        Shadow& csel = *shadows[pidx];
        const std::string promote_pkg_path = csel.pkg_path;
        sdiff.old_blob = prog->snapshotBlob();
        adopt_begin();
        std::vector<bool> susp = snapshot_suspension(*prog);
        sched.removeProgram(*prog);
        quar.prog.emplace(std::move(*prog));
        prog.reset();
        quar.mod = std::move(mod);
        mod.reset();
        quar.layd = std::move(pkg_layd);
        quar.smap = std::move(pkg_smap);
        memcpy(quar.hash, pkg_hash, 32);
        snprintf(quar.ver, sizeof quar.ver, "%s", pkg_version);
        quar.cycles_left = quarantine_cycles;
        sdiff.ready = csel.mig_ready;
        sdiff.same_layout = csel.same_layout;
        sdiff.mig_status = csel.mig_status;
        sdiff.migd = std::move(csel.migd);
        sdiff.old_smap = quar.smap;
        mod = std::move(csel.mod);
        prog.emplace(std::move(*csel.prog));
        prog->rebindModule(*mod);
        if (arm_eventlog) arm_eventlog();
        sched.addProgram(*prog);
        apply_suspension(*prog, susp);
        adopt_end();
        d = mod->descriptor();
        pkg_layd = std::move(csel.layd);
        pkg_smap = std::move(csel.smap);
        pkg_iomap = std::move(csel.imap);
        memcpy(pkg_hash, csel.pkg_hash, 32);
        snprintf(pkg_version, sizeof pkg_version, "%s",
                 csel.pkg_version);
        for (size_t i = 0; i < shadows.size(); i++)
            if (i != pidx)
                audit_log.record((uint32_t)getpid(),
                                 (uint32_t)geteuid(), 0, 0, "-",
                                 "shadow.drop", "promote", 0);
        shadows.clear();
        if (!retain_dir.empty()) {
            if (!retain) retain.emplace();
            retain->close();
            uint64_t lh;
            memcpy(&lh, d.layout_hash, 8);
            retain->open(retain_dir, d.program_uuid, lh,
                         prog->retainSize());
        }
        forces.clear();   /* new program state — overrides stale */
        trace_ch.clear();
        hist_names.clear();
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        memcpy(lin_predecessor, quar.prog->desc().program_uuid, 16);
        lin_deployed_at_ns = realtime_ns();
        {
            uint32_t _p, _g;
            ctl.peerCred(fd, &_p, &lin_deployed_by, &_g);
        }
        reresolve_subs();
        arm_default_trace();
        last_fault = 0;
        mgmt_epoch++;
        emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_RUNNING, 3);
        if (!promote_pkg_path.empty())
            bootgen_mirror(promote_pkg_path);
        audit(fd, "shadow.promote", "adopted");
        fprintf(stderr,
                "tether-plc: shadow promoted (quarantine %d scans)\n",
                quarantine_cycles);
        tplc::CtlServer::W w;
        w.bytes(d.program_uuid, 16);
        w.u64(mgmt_epoch);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* map.get / journal.tail (doc 16 §3.2): the deploy map and the
       durable audit tail, read-only at observer role               */
    ctl.on(TPLC_OP_MAP_GET, [&](int fd, uint16_t t,
                                const uint8_t*, uint32_t,
                                uint64_t req) {
        ctl.reply(fd, t, pkg_iomap.empty() ? nullptr : pkg_iomap.data(),
                  (uint32_t)pkg_iomap.size(), req);
    });
    ctl.on(TPLC_OP_JOURNAL_TAIL, [&](int fd, uint16_t t,
                                     const uint8_t* payload,
                                     uint32_t len, uint64_t req) {
        uint32_t n = 20;
        if (len >= 4) memcpy(&n, payload, 4);
        if (n > 256) n = 256;
        tplc::CtlServer::W w;
        auto lines = audit_log.tail(n);
        w.u32((uint32_t)lines.size());
        for (auto& l : lines) w.str(l.c_str(), (uint32_t)l.size());
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* eventlog ops (0x0F00): live alarm journal + transition
       history. Reads are observer-level; CONFIRM is the HMI
       acknowledge path (engineer floor via op_min_role).         */
    auto evlog_svc = [&]() -> TplcEventlogService* {
        if (!prog) return nullptr;
        return &prog->services().eventlog().tableMut();
    };
    /* wire form of TplcEventlogInfo + leading journal id so HMI
       clients can ack without a second round-trip               */
    auto ev_write_info = [&](tplc::CtlServer::W& w, uint32_t id,
                             const TplcEventlogInfo& e) {
        w.u32(id);
        w.u32(e.event_class); w.u32(e.event_id);
        w.u32(e.severity);    w.u32(e.state); w.u32(e.args);
        w.u64(e.raised_ns);   w.u64(e.cleared_ns);
        w.u64(e.confirmed_ns);
        w.u8(e.text_len);
        w.bytes(e.text, e.text_len);
    };
    ctl.on(TPLC_OP_EVTLOG_LIST, [&](int fd, uint16_t t,
                                    const uint8_t* payload,
                                    uint32_t len, uint64_t req) {
        auto* svc = evlog_svc();
        if (!svc || !svc->ev_query) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no program",
                           req);
            return;
        }
        uint32_t cap = 128;
        if (len >= 4) memcpy(&cap, payload, 4);
        if (cap > TPLC_EVENTLOG_MAX_EVENTS) cap = TPLC_EVENTLOG_MAX_EVENTS;
        /* per-id query keeps journal ids on the wire; ev_list
           snapshots lack them                                          */
        std::vector<std::pair<uint32_t, TplcEventlogInfo>> live;
        for (uint32_t id = 1; id <= TPLC_EVENTLOG_MAX_EVENTS &&
                            live.size() < cap; id++) {
            TplcEventlogInfo e{};
            if (svc->ev_query(svc, id, &e) == 0)
                live.emplace_back(id, e);
        }
        tplc::CtlServer::W w;
        w.u32((uint32_t)live.size());
        w.u32((uint32_t)live.size());
        for (auto& [id, e] : live) ev_write_info(w, id, e);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_EVTLOG_QUERY, [&](int fd, uint16_t t,
                                     const uint8_t* payload,
                                     uint32_t len, uint64_t req) {
        auto* svc = evlog_svc();
        if (!svc || !svc->ev_query || len < 4) {
            ctl.errorReply(fd, t, len < 4 ? TPLC_E_CTL_PAYLOAD
                                          : TPLC_E_MGMT_STATE,
                           len < 4 ? "short query" : "no program",
                           req);
            return;
        }
        uint32_t id; memcpy(&id, payload, 4);
        TplcEventlogInfo e{};
        int32_t rc = svc->ev_query(svc, id, &e);
        if (rc != 0) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no such event",
                           req);
            return;
        }
        tplc::CtlServer::W w;
        ev_write_info(w, id, e);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_EVTLOG_STATS, [&](int fd, uint16_t t,
                                     const uint8_t*, uint32_t,
                                     uint64_t req) {
        auto* svc = evlog_svc();
        if (!svc || !svc->ev_stats) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no program",
                           req);
            return;
        }
        TplcEventlogStats st{};
        svc->ev_stats(svc, &st);
        ctl.reply(fd, t, &st, sizeof st, req);
    });
    ctl.on(TPLC_OP_EVTLOG_HISTORY, [&](int fd, uint16_t t,
                                       const uint8_t* payload,
                                       uint32_t len, uint64_t req) {
        auto* svc = evlog_svc();
        if (!svc || !svc->ev_history) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no program",
                           req);
            return;
        }
        uint32_t cap = 64;
        if (len >= 4) memcpy(&cap, payload, 4);
        if (cap > TPLC_EVENTLOG_HIST_CAP) cap = TPLC_EVENTLOG_HIST_CAP;
        std::vector<TplcEventlogRecord> buf(cap ? cap : 1);
        uint32_t n = 0;
        svc->ev_history(svc, buf.data(), cap, &n);
        tplc::CtlServer::W w;
        w.u32(n);
        for (uint32_t i = 0; i < n; i++) {
            const TplcEventlogRecord& r = buf[i];
            w.u64(r.ts_ns); w.u32(r.journal_id);
            w.u32(r.event_class); w.u32(r.event_id);
            w.u32(r.severity); w.u32(r.state);
            w.u8(r.text_len);
            w.bytes(r.text, r.text_len);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_EVTLOG_CONFIRM, [&](int fd, uint16_t t,
                                       const uint8_t* payload,
                                       uint32_t len, uint64_t req) {
        auto* svc = evlog_svc();
        if (!svc || !svc->ev_confirm || len < 4) {
            ctl.errorReply(fd, t, len < 4 ? TPLC_E_CTL_PAYLOAD
                                          : TPLC_E_MGMT_STATE,
                           len < 4 ? "short confirm" : "no program",
                           req);
            return;
        }
        uint32_t id; memcpy(&id, payload, 4);
        int32_t rc = svc->ev_confirm(svc, id);
        if (rc != 0) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "ack failed",
                           req);
            return;
        }
        char det[32];
        snprintf(det, sizeof det, "id=%u", id);
        audit(fd, "eventlog.confirm", det);
        ctl.replyEmpty(fd, t, req);
    });

    ctl.on(TPLC_OP_IMAGE_STATS, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        TplcCtlImageStats is{};
        is.epoch       = tplc_image_epoch(&img);
        is.in_seq      = tplc_img_load_u64(&img.hdr->in_seq);
        is.out_seq     = tplc_img_load_u64(&img.hdr->out_seq);
        is.in_writes   = tplc_image_in_writes(&img);
        is.out_writes  = tplc_image_out_writes(&img);
        is.in_retries  = tplc_image_in_retries(&img);
        is.out_retries = tplc_image_out_retries(&img);
        is.in_size     = tplc_image_in_size(&img);
        is.out_size    = tplc_image_out_size(&img);
        ctl.reply(fd, t, &is, sizeof is, req);
    });
    /* IMAGE_READ {u8 region, u64 off, u32 len} → raw image bytes.
       region 0 = %I (seqlock-latched like the plc's own latch),
       1 = %Q (manual seqlock read — the plc is the %Q *writer*, so
       there is no library read op on this side). For IDE live views. */
    ctl.on(TPLC_OP_IMAGE_READ, [&](int fd, uint16_t t,
                                   const uint8_t* p, uint32_t n,
                                   uint64_t req) {
        if (n != 13) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u8 region, u64 off, u32 len}", req);
            return;
        }
        const uint8_t region = p[0];
        uint64_t off; uint32_t len;
        memcpy(&off, p + 1, 8); memcpy(&len, p + 9, 4);
        if (len > 4096) len = 4096;
        std::vector<uint8_t> buf(len);
        int rc = -1;
        if (region == 0) {
            for (int tries = 0; tries < 64 && rc != 0; ++tries)
                rc = tplc_image_latch_inputs(&img, buf.data(), off, len);
        } else if (region == 1) {
            /* seqlock read of out_area — same discipline as
               tplc_image.c's seq_read (odd seq = write in flight) */
            const uint64_t out_size = tplc_img_load_u64(&img.hdr->out_size);
            if (off + len > out_size) {
                ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                               "range outside %Q", req);
                return;
            }
            for (int tries = 0; tries < 64 && rc != 0; ++tries) {
                const uint64_t s1 = tplc_img_load_u64(&img.hdr->out_seq);
                if (!(s1 & 1u)) {
                    std::atomic_thread_fence(std::memory_order_acquire);
                    memcpy(buf.data(), img.out_area + off, len);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    rc = (tplc_img_load_u64(&img.hdr->out_seq) == s1) ? 0 : -1;
                }
                /* same starvation guard as tplc_image.c seq_read — a
                   preempted writer needs wall-clock, not 64 instant tries */
                if (rc != 0)
                    std::this_thread::sleep_for(
                        std::chrono::microseconds(50 * (tries + 1)));
            }
        } else {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "region must be 0 (%I) or 1 (%Q)", req);
            return;
        }
        if (rc != 0) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "image read failed (seqlock exhausted)", req);
            return;
        }
        ctl.reply(fd, t, buf.data(), len, req);
    });
    ctl.on(TPLC_OP_RETAIN_STATUS, [&](int fd, uint16_t t,
                                      const uint8_t*, uint32_t,
                                      uint64_t req) {
        tplc::CtlServer::W w;
        bool att = retain && retain->attached();
        w.u8(att ? 1 : 0);
        w.u8(att && retain->dirty() ? 1 : 0);
        w.u16(0);
        w.u64(att ? retain->len() : 0);
        w.u64(att ? retain->generation() : 0);
        w.u64(att ? retain->flushes() : 0);
        w.u64(att ? retain->restores() : 0);
        w.u64(att ? retain->losses() : 0);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    /* ---------------- object dictionary (doc 16 §7) ----------------
       CiA-405-style index/subindex view over the same state the
       status ops expose; entry-level authz below the op gate.     */
    enum : uint8_t { OD_T_U8 = 0, OD_T_U16, OD_T_U32, OD_T_U64,
                     OD_T_I32, OD_T_STR, OD_T_BYTES };
    enum : uint8_t { OD_RO = 0, OD_RW, OD_WO };

    struct OdRow {
        uint16_t index;
        uint8_t  sub;
        uint8_t  type;
        uint8_t  access;
        uint8_t  min_role;
        const char* name;
        std::vector<uint8_t> bytes;
    };
    /* enumerate the dictionary — `sub == 0xFF` means "any sub" */
    auto od_rows = [&](uint16_t index, uint8_t sub) {
        std::vector<OdRow> rows;
        auto add = [&](uint16_t i, uint8_t sb, uint8_t ty, uint8_t acc,
                       uint8_t role, const char* nm,
                       std::vector<uint8_t> b) {
            rows.push_back(OdRow{i, sb, ty, acc, role, nm, std::move(b)});
        };
        auto want = [&](uint16_t i, uint8_t sb) {
            return (index == 0xFFFF || index == i) &&
                   (sub == 0xFF || sub == sb);
        };
        if (want(0x2000, 0)) {
            add(0x2000, 0, OD_T_U8, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "state", {(uint8_t)prog_state});
        }
        if (want(0x2001, 0)) {
            std::vector<uint8_t> b(d.program_uuid,
                                   d.program_uuid + 16);
            add(0x2001, 0, OD_T_BYTES, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "program_uuid", std::move(b));
        }
        if (want(0x2002, 0)) {
            uint64_t cyc = prog ? prog->ctx().cycle_no : 0;
            std::vector<uint8_t> b(8);
            memcpy(b.data(), &cyc, 8);
            add(0x2002, 0, OD_T_U64, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "cycles", std::move(b));
        }
        if (want(0x2003, 0)) {
            int32_t lf = last_fault;
            std::vector<uint8_t> b(4);
            memcpy(b.data(), &lf, 4);
            add(0x2003, 0, OD_T_I32, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "last_fault", std::move(b));
        }
        if (want(0x2004, 0)) {
            uint64_t e = mgmt_epoch;
            std::vector<uint8_t> b(8);
            memcpy(b.data(), &e, 8);
            add(0x2004, 0, OD_T_U64, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "epoch", std::move(b));
        }
        if (want(0x2100, 0)) {
            uint32_t n = d.task_count;
            std::vector<uint8_t> b(4);
            memcpy(b.data(), &n, 4);
            add(0x2100, 0, OD_T_U32, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "task_count", std::move(b));
        }
        /* per-task stats rows: runs, late, faults, overruns, max_late,
           exec_max, exec_avg (7 × u64) */
        if (prog) {
            for (uint32_t i = 0; i < d.task_count; i++) {
                if (!want(0x2100, (uint8_t)(i + 1))) continue;
                const tplc::Scheduler::TaskStats* st =
                    sched.stats(*prog, i);
                if (!st) continue;
                uint64_t v[7] = { st->runs, st->late, st->faults,
                                  st->overruns,
                                  (uint64_t)st->max_late_ns,
                                  st->exec_max_ns, st->execAvgNs() };
                std::vector<uint8_t> b(sizeof v);
                memcpy(b.data(), v, sizeof v);
                add(0x2100, (uint8_t)(i + 1), OD_T_BYTES, OD_RO,
                    tplc::TPLC_ROLE_OBSERVER, "task_stats", std::move(b));
            }
        }
        if (want(0x2200, 0)) {
            uint32_t n = tplc_image_in_size(&img);
            std::vector<uint8_t> b(4);
            memcpy(b.data(), &n, 4);
            add(0x2200, 0, OD_T_U32, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "image_in_size", std::move(b));
        }
        if (want(0x2201, 0)) {
            uint32_t n = tplc_image_out_size(&img);
            std::vector<uint8_t> b(4);
            memcpy(b.data(), &n, 4);
            add(0x2201, 0, OD_T_U32, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "image_out_size", std::move(b));
        }
        if (want(0x2300, 0)) {
            std::vector<uint8_t> b(pkg_version,
                                   pkg_version + strlen(pkg_version));
            add(0x2300, 0, OD_T_STR, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "version", std::move(b));
        }
        if (want(0x2301, 0)) {
            std::vector<uint8_t> b(d.layout_hash, d.layout_hash + 32);
            add(0x2301, 0, OD_T_BYTES, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "layout_hash", std::move(b));
        }
        if (want(0x2400, 0)) {
            uint64_t n = (prog && retain && retain->attached() &&
                          retain->dirty()) ? (uint64_t)prog->retainSize()
                                           : 0;
            std::vector<uint8_t> b(8);
            memcpy(b.data(), &n, 8);
            add(0x2400, 0, OD_T_U64, OD_RO, tplc::TPLC_ROLE_OBSERVER,
                "retain_dirty_bytes", std::move(b));
        }
        if (want(0x2400, 1)) {
            add(0x2400, 1, OD_T_U8, OD_WO,
                tplc::TPLC_ROLE_COMMISSIONER, "retain_flush", {});
        }
        return rows;
    };

    ctl.on(TPLC_OP_OD_READ, [&](int fd, uint16_t t, const uint8_t* p,
                                uint32_t n, uint64_t req) {
        if (n < 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u16 index, u8 sub}", req);
            return;
        }
        uint16_t idx; uint8_t sub;
        memcpy(&idx, p, 2);
        sub = p[2];
        auto rows = od_rows(idx, sub);
        if (rows.empty()) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_OP,
                           "no such object", req);
            return;
        }
        const OdRow& r = rows[0];
        if (r.access == OD_WO) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_SCHEMA,
                           "write-only object", req);
            return;
        }
        tplc::CtlServer::W w;
        w.u8(r.type);
        w.u8(r.access);
        w.u16((uint16_t)r.bytes.size());
        w.bytes(r.bytes.data(), r.bytes.size());
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    ctl.on(TPLC_OP_OD_LIST, [&](int fd, uint16_t t, const uint8_t*,
                                uint32_t, uint64_t req) {
        auto rows = od_rows(0xFFFF, 0xFF);
        tplc::CtlServer::W w;
        w.u32((uint32_t)rows.size());
        for (const auto& r : rows) {
            w.u16(r.index);
            w.u8(r.sub);
            w.u8(r.access);
            w.u16((uint16_t)r.bytes.size());
            w.str(r.name, (uint32_t)strlen(r.name));
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    ctl.on(TPLC_OP_OD_WRITE, [&](int fd, uint16_t t, const uint8_t* p,
                                 uint32_t n, uint64_t req) {
        if (n < 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u16 index, u8 sub, u16 len, data}", req);
            return;
        }
        uint16_t idx, dlen; uint8_t sub;
        memcpy(&idx, p, 2);
        sub = p[2];
        memcpy(&dlen, p + 4, 2);
        if (n < 8 + (uint32_t)dlen) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "payload shorter than len", req);
            return;
        }
        auto rows = od_rows(idx, sub);
        if (rows.empty()) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_OP,
                           "no such object", req);
            return;
        }
        const OdRow& r = rows[0];
        if (r.access == OD_RO) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_SCHEMA,
                           "read-only object", req);
            return;
        }
        if (ctl.roleOf(fd) < r.min_role) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_AUTHZ,
                           "object needs a higher role", req);
            return;
        }
        if (idx == 0x2400 && sub == 1) {
            if (dlen != 1) {
                ctl.errorReply(fd, t, TPLC_E_MGMT_SCHEMA,
                               "retain_flush takes u8", req);
                return;
            }
            if (!retain || !retain->attached() || !prog) {
                ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                               "no retain store", req);
                return;
            }
            retain->stage(prog->retainRegion());
            tplc::Status fs = retain->flush();
            if (!fs.ok()) {
                ctl.errorReply(fd, t, fs.code, fs.msg.c_str(), req);
                return;
            }
            audit(fd, "od.write", "0x2400/1 retain_flush");
            uint8_t ok = 1;
            ctl.reply(fd, t, &ok, 1, req);
            return;
        }
        ctl.errorReply(fd, t, TPLC_E_MGMT_OP, "no writer", req);
    });

    ctl.on(TPLC_OP_RETAIN_FLUSH, [&](int fd, uint16_t t,
                                     const uint8_t*, uint32_t,
                                     uint64_t req) {
        if (!retain || !retain->attached() || !prog) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "no retain store", req);
            return;
        }
        retain->stage(prog->retainRegion());
        tplc::Status fs = retain->flush();
        if (fs.ok()) ctl.replyEmpty(fd, t, req);
        else ctl.errorReply(fd, t, fs.code, fs.msg.c_str(), req);
    });
    ctl.on(TPLC_OP_RETAIN_CLEAR, [&](int fd, uint16_t t,
                                     const uint8_t*, uint32_t,
                                     uint64_t req) {
        if (!retain || !retain->attached()) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "no retain store", req);
            return;
        }
        tplc::Status cs = retain->clear();
        if (cs.ok()) ctl.replyEmpty(fd, t, req);
        else ctl.errorReply(fd, t, cs.code, cs.msg.c_str(), req);
    });
    ctl.on(TPLC_OP_RETAIN_DUMP, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        ctl.reply(fd, t, prog->retainRegion(),
                  (uint32_t)prog->retainSize(), req);
    });

    /* ---------------- debug plane (doc 12) ---------------------- */
    /* every op lands at the ctl drain point between scheduler
       ticks, so reads/writes see a task-boundary-consistent blob   */
    ctl.on(TPLC_OP_TASK_SUSPEND, [&](int fd, uint16_t t,
                                     const uint8_t* p, uint32_t n,
                                     uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task_idx}", req);
            return;
        }
        uint32_t idx; memcpy(&idx, p, 4);
        if (!sched.suspend(*prog, idx)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                           "no such task", req);
            return;
        }
        audit(fd, "task.suspend", std::to_string(idx));
        ctl.replyEmpty(fd, t, req);
    });
    ctl.on(TPLC_OP_TASK_RESUME, [&](int fd, uint16_t t,
                                    const uint8_t* p, uint32_t n,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task_idx}", req);
            return;
        }
        uint32_t idx; memcpy(&idx, p, 4);
        if (!sched.resume(*prog, idx)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                           "no such task", req);
            return;
        }
        audit(fd, "task.resume", std::to_string(idx));
        ctl.replyEmpty(fd, t, req);
    });
    ctl.on(TPLC_OP_TASK_STEP, [&](int fd, uint16_t t,
                                  const uint8_t* p, uint32_t n,
                                  uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n != 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task_idx, u32 n}", req);
            return;
        }
        uint32_t idx, count;
        memcpy(&idx, p, 4); memcpy(&count, p + 4, 4);
        if (count == 0) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "n=0", req);
            return;
        }
        if (idx >= d.task_count) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                           "no such task", req);
            return;
        }
        if (!sched.step(*prog, idx, count)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "task not suspended", req);
            return;
        }
        audit(fd, "task.step",
              std::to_string(idx) + " n=" + std::to_string(count));
        ctl.replyEmpty(fd, t, req);
    });
    ctl.on(TPLC_OP_TASK_EVENT, [&](int fd, uint16_t t,
                                   const uint8_t* p, uint32_t n,
                                   uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task_idx}", req);
            return;
        }
        uint32_t idx; memcpy(&idx, p, 4);
        if (!sched.raiseEvent(*prog, idx)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                           "no such event task", req);
            return;
        }
        audit(fd, "task.event", std::to_string(idx));
        ctl.replyEmpty(fd, t, req);
    });

    /* resolve: qualified symbol name → identity + placement
       reply {u8 uuid[16], u32 sym_idx, u8 kind, u8 flags, u8 region,
              u8 access, u32 type_ref, u64 offset, u32 size}         */
    ctl.on(TPLC_OP_DBG_RESOLVE, [&](int fd, uint16_t t,
                                    const uint8_t* p, uint32_t n,
                                    uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 2) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u16 nlen, name}", req);
            return;
        }
        uint16_t nl; memcpy(&nl, p, 2);
        if ((uint32_t)nl + 2 > n) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "name overruns payload", req);
            return;
        }
        /* doc 19 §3.2: SHADOW[<i>].<sym> resolves through the i-th
           candidate's symmap (bare SHADOW. = first); the reply
           uuid identifies the program                              */
        std::string_view want((const char*)p + 2, nl);
        uint32_t sidx = 0;
        std::string_view ssym;
        bool to_shadow = shadow_path(want, &sidx, &ssym);
        Shadow* selt = nullptr;
        if (to_shadow) {
            if (sidx < 1 || sidx > shadows.size() ||
                !shadows[sidx - 1]->prog) {
                ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                               req);
                return;
            }
            selt = shadows[sidx - 1].get();
            want = ssym;
        }
        const std::vector<uint8_t>& rsmap =
            to_shadow ? selt->smap : pkg_smap;
        const uint8_t* rsm = rsmap.data();
        if (rsmap.size() < 32 || memcmp(rsm, "SMAP", 4) != 0) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "no symbol map", req);
            return;
        }
        uint32_t count, stroff, strln;
        memcpy(&count, rsm + 8, 4);
        memcpy(&stroff, rsm + 12, 4);
        memcpy(&strln, rsm + 16, 4);
        if ((uint64_t)stroff + strln > rsmap.size() ||
            32ull + (uint64_t)count * 64 > rsmap.size()) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "corrupt symbol map", req);
            return;
        }
        const uint8_t* strs = rsm + stroff;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = rsm + 32 + (size_t)i * 64;
            uint32_t noff; memcpy(&noff, e, 4);
            if (noff >= strln) continue;
            const char* nm = (const char*)strs + noff;
            if (!memchr(nm, 0, strln - noff)) continue;
            if (want != nm) continue;
            tplc::CtlServer::W w;
            if (to_shadow)
                w.bytes(selt->prog->desc().program_uuid, 16);
            else
                w.bytes(d.program_uuid, 16);
            w.u32(i);
            w.bytes(e + 4, 4);   /* kind flags region access */
            w.bytes(e + 8, 4);   /* type_ref  */
            w.bytes(e + 12, 8);  /* offset    */
            w.bytes(e + 20, 4);  /* size      */
            ctl.reply(fd, t, w.data(), w.size(), req);
            return;
        }
        /* a miss that the last swap's predecessor symmap still holds
           is stale (-411), not merely unknown (-410)               */
        if (!to_shadow && sdiff.ready) {
            uint64_t oo; uint32_t ol;
            if (smap_find_in(sdiff.old_smap, want, &oo, &ol)) {
                ctl.errorReply(fd, t, TPLC_E_DBG_STALE,
                               "symbol removed by online change", req);
                return;
            }
        }
        ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                       "symbol not found", req);
    });

    ctl.on(TPLC_OP_DBG_READ, [&](int fd, uint16_t t,
                                 const uint8_t* p, uint32_t n,
                                 uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        /* doc 19 §3.2: 13th byte selects the program — 0/default
           active, N = shadows[N-1] blob (read-only via this path);
           indices line up with SHADOW_LIST order                  */
        if (n != 12 && n != 13) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u64 off, u32 len[, u8 sel]}", req);
            return;
        }
        uint64_t off; uint32_t rl;
        memcpy(&off, p, 8); memcpy(&rl, p + 8, 4);
        tplc::Program* tgt = prog ? &*prog : nullptr;
        if (n == 13 && p[12] != 0) {
            uint32_t si = p[12];
            if (si < 1 || si > shadows.size() ||
                !shadows[si - 1]->prog) {
                ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                               "no shadow", req);
                return;
            }
            tgt = &*shadows[si - 1]->prog;
        }
        if (off > tgt->blobSize() || rl > tgt->blobSize() - off) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range outside blob", req);
            return;
        }
        ctl.reply(fd, t, tgt->blob() + off, rl, req);
    });

    /* read-only ranges: LAYD field flags bit1 marks VAR_CONSTANT
       fields; writes and forces intersecting one are denied. A
       program without layout descriptors has no annotation, so
       nothing is ro by default                                    */
    auto layd_ro_range = [&](uint64_t off, uint64_t len) {
        const uint8_t* b = pkg_layd.data();
        size_t n = pkg_layd.size();
        auto r32 = [](const uint8_t* p) {
            uint32_t v; memcpy(&v, p, 4); return v; };
        auto r64 = [](const uint8_t* p) {
            uint64_t v; memcpy(&v, p, 8); return v; };
        if (!b || n < 24 || memcmp(b, "LAYD", 4)) return false;
        uint32_t nreg = r32(b + 8);
        size_t at = 24 + (size_t)nreg * 24;
        if (at + 4 > n) return false;
        uint32_t nf = r32(b + at); at += 4;
        if (at + (uint64_t)nf * 32 > n) return false;
        for (uint32_t i = 0; i < nf; i++) {
            const uint8_t* f = b + at + (size_t)i * 32;
            uint64_t fo = r64(f + 8), fs = r64(f + 16);
            if ((f[5] & 2) && off < fo + fs && off + len > fo)
                return true;
        }
        return false;
    };

    /* safety boundary (doc 15 §2): channels whose endpoint key is
       listed in a `safety` line of the package's DEPLOY_MAP section
       (bridge-format deploy map) are read-only for user logic. A
       force/write whose blob range backs a binding intersecting a
       safety channel's image range is denied at the resolver.
       Parsed lazily — the section swaps with the program.        */
    auto safety_denied = [&](uint64_t off, uint64_t len) {
        if (pkg_iomap.empty() || !prog) return false;
        std::unordered_map<std::string, bool> skeys;
        struct Ch { bool in; std::string key; uint64_t off, size; };
        std::vector<Ch> chs;
        std::istringstream is(
            std::string(pkg_iomap.begin(), pkg_iomap.end()));
        std::string line;
        while (std::getline(is, line)) {
            std::istringstream ls(line);
            std::string t0;
            if (!(ls >> t0) || t0[0] == '#') continue;
            if (t0 == "safety") {
                std::string k;
                if (ls >> k) skeys[k] = true;
                continue;
            }
            if (t0 != "in" && t0 != "out") continue;
            Ch c{t0 == "in", "", 0, 0};
            std::string tk;
            while (ls >> tk) {
                auto eq = tk.find('=');
                if (eq == std::string::npos) continue;
                std::string k = tk.substr(0, eq),
                            v = tk.substr(eq + 1);
                if      (k == "key")  c.key = v;
                else if (k == "off")  c.off = strtoull(v.c_str(), 0, 0);
                else if (k == "size") c.size = strtoull(v.c_str(), 0, 0);
            }
            chs.push_back(c);
        }
        const TplcProgramDescriptor& dd = prog->desc();
        for (uint32_t i = 0; i < dd.io_binding_count; i++) {
            const TplcIoBinding& b = dd.io_bindings[i];
            bool in = b.region == TPLC_REGION_IMAGE_IN;
            if (!in && b.region != TPLC_REGION_IMAGE_OUT) continue;
            for (auto& c : chs) {
                if (c.in != in || !c.size || !skeys.count(c.key))
                    continue;
                uint32_t bs = b.size ? b.size : 1;
                if ((uint64_t)b.image_offset < c.off + c.size &&
                    (uint64_t)b.image_offset + bs > c.off &&
                    off < (uint64_t)b.blob_offset + bs &&
                    off + len > b.blob_offset)
                    return true;
            }
        }
        return false;
    };

    ctl.on(TPLC_OP_DBG_WRITE, [&](int fd, uint16_t t,
                                  const uint8_t* p, uint32_t n,
                                  uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 12) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u64 off, u32 len, bytes}", req);
            return;
        }
        uint64_t off; uint32_t wl;
        memcpy(&off, p, 8); memcpy(&wl, p + 8, 4);
        if ((uint64_t)wl + 12 != n) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "len/byte count mismatch", req);
            return;
        }
        if (off > prog->blobSize() || wl > prog->blobSize() - off) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range outside blob", req);
            return;
        }
        if (layd_ro_range(off, wl)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range intersects a read-only field", req);
            return;
        }
        if (safety_denied(off, wl)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "safety channel is read-only", req);
            return;
        }
        memcpy(prog->blob() + off, p + 12, wl);
        /* writes into the retain region must reach the store */
        if (retain && retain->attached() && prog->retainSize() > 0) {
            uint64_t roff =
                (uint64_t)(prog->retainRegion() - prog->blob());
            uint64_t rlen = prog->retainSize();
            if (off < roff + rlen && off + wl > roff)
                retain->noteDirty();
        }
        audit(fd, "dbg.write", "off=" + std::to_string(off) +
              " len=" + std::to_string(wl));
        ctl.replyEmpty(fd, t, req);
    });

    /* reply {u8 uuid[16], u64 blob_size, u64 retain_off,
              u64 retain_len, u32 sym_count}                        */
    ctl.on(TPLC_OP_DBG_STATE, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        uint64_t roff = 0;
        if (prog->retainSize() > 0)
            roff = (uint64_t)(prog->retainRegion() - prog->blob());
        uint32_t scount = 0;
        if (pkg_smap.size() >= 32 &&
            memcmp(pkg_smap.data(), "SMAP", 4) == 0)
            memcpy(&scount, pkg_smap.data() + 8, 4);
        tplc::CtlServer::W w;
        w.bytes(d.program_uuid, 16);
        w.u64(prog->blobSize());
        w.u64(roff);
        w.u64(prog->retainSize());
        w.u32(scount);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* force (doc 12 §6): {u64 off, u32 len, bytes} → {u32 handle}.
       the override re-stamps every boundary until cleared — a
       one-shot DBG_WRITE can be overwritten by the program, a
       force cannot. overlaps are denied, not merged               */
    ctl.on(TPLC_OP_DBG_FORCE, [&](int fd, uint16_t t,
                                  const uint8_t* p, uint32_t n,
                                  uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 12) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u64 off, u32 len, bytes}", req);
            return;
        }
        uint64_t off; uint32_t wl;
        memcpy(&off, p, 8); memcpy(&wl, p + 8, 4);
        if (wl == 0 ||
            (n != 12 + (uint64_t)wl && n != 12 + 2 * (uint64_t)wl)) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "len/byte count mismatch (mask optional)",
                           req);
            return;
        }
        if (off > prog->blobSize() || wl > prog->blobSize() - off) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range outside blob", req);
            return;
        }
        if (forces.size() >= MAX_FORCES) {
            ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                           "force table full", req);
            return;
        }
        for (auto& f : forces)
            if (off < f.off + f.val.size() && off + wl > f.off) {
                ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                               "overlaps existing force", req);
                return;
            }
        /* a range intersecting a non-forceable io binding is denied;
           MARKER bindings have no image copy to translate into      */
        const TplcProgramDescriptor& dd = prog->desc();
        for (uint32_t i = 0; i < dd.io_binding_count; i++) {
            const TplcIoBinding& b = dd.io_bindings[i];
            uint32_t bs = b.size ? b.size : 1;
            if (b.region == TPLC_REGION_MARKER &&
                off < (uint64_t)b.blob_offset + bs &&
                off + wl > b.blob_offset) {
                ctl.errorReply(fd, t, TPLC_E_FORCE_DENIED,
                               "marker bindings are not forceable",
                               req);
                return;
            }
            if (b.region != TPLC_REGION_MARKER &&
                off < (uint64_t)b.blob_offset + bs &&
                off + wl > b.blob_offset &&
                !(b.flags & TPLC_IOB_FORCEABLE)) {
                ctl.errorReply(fd, t, TPLC_E_FORCE_DENIED,
                               "binding not forceable", req);
                return;
            }
        }
        if (layd_ro_range(off, wl)) {
            ctl.errorReply(fd, t, TPLC_E_FORCE_DENIED,
                           "constant fields are not forceable", req);
            return;
        }
        if (safety_denied(off, wl)) {
            ctl.errorReply(fd, t, TPLC_E_FORCE_DENIED,
                           "safety channel is read-only", req);
            return;
        }
        bool masked = n == 12 + 2 * (uint64_t)wl;
        forces.push_back({next_force_h++, off,
                          std::vector<uint8_t>(p + 12, p + 12 + wl),
                          masked
                              ? std::vector<uint8_t>(p + 12 + wl,
                                                     p + 12 + 2 * wl)
                              : std::vector<uint8_t>(wl, 0xFF)});
        stamp_forces(0);   /* effective even while stopped */
        audit(fd, "dbg.force", "h=" +
              std::to_string(forces.back().handle) +
              " off=" + std::to_string(off) +
              " len=" + std::to_string(wl) +
              (masked ? " masked" : ""));
        tplc::CtlServer::W w;
        w.u32(forces.back().handle);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    /* {u32 n, {u32 handle, u64 off, u32 len, u8 val[len],
                u8 mask[len]}*}                                    */
    ctl.on(TPLC_OP_DBG_FORCE_LIST, [&](int fd, uint16_t t,
                                       const uint8_t*, uint32_t,
                                       uint64_t req) {
        tplc::CtlServer::W w;
        w.u32((uint32_t)forces.size());
        for (auto& f : forces) {
            w.u32(f.handle);
            w.u64(f.off);
            w.u32((uint32_t)f.val.size());
            w.bytes(f.val.data(), f.val.size());
            w.bytes(f.mask.data(), f.mask.size());
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_DBG_FORCE_CLEAR, [&](int fd, uint16_t t,
                                        const uint8_t* p, uint32_t n,
                                        uint64_t req) {
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle}", req);
            return;
        }
        uint32_t h; memcpy(&h, p, 4);
        if (h == 0xFFFFFFFFu) {
            forces.clear();
            audit(fd, "dbg.force.clear", "all");
            ctl.replyEmpty(fd, t, req);
            return;
        }
        for (auto it = forces.begin(); it != forces.end(); ++it)
            if (it->handle == h) {
                forces.erase(it);
                audit(fd, "dbg.force.clear", std::to_string(h));
                ctl.replyEmpty(fd, t, req);
                return;
            }
        ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                       "no such force", req);
    });

    /* break_when (doc 12 §5): arm a conditional suspend; capture_on
       shares the payload but freezes the flight recorder instead.
       {u32 task_idx, u64 off, u32 len, u8 cmp, u8 pad[3], u64 val}
       → {u32 handle}                                              */
    auto arm_break = [&](int fd, uint16_t t,
                         const uint8_t* p, uint32_t n,
                         uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n != 28) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task, u64 off, u32 len, u8 cmp, "
                           "u64 val}", req);
            return;
        }
        uint32_t task_idx, len; uint64_t off, val; uint8_t cmp;
        memcpy(&task_idx, p, 4);
        memcpy(&off, p + 4, 8);
        memcpy(&len, p + 12, 4);
        cmp = p[16];
        memcpy(&val, p + 20, 8);
        if (task_idx >= d.task_count) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                           "no such task", req);
            return;
        }
        if (len != 1 && len != 2 && len != 4 && len != 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "len must be 1,2,4,8", req);
            return;
        }
        if (cmp > 5) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "cmp out of range", req);
            return;
        }
        if (off > prog->blobSize() || len > prog->blobSize() - off) {
            ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                           "range outside blob", req);
            return;
        }
        if (breaks.size() >= MAX_BREAKS) {
            ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                           "break table full", req);
            return;
        }
        breaks.push_back({next_break_h++, task_idx, off, len,
                          cmp, val, 0,
                          t == TPLC_OP_DBG_CAPTURE, false,
                          std::nullopt, {}});
        audit(fd, t == TPLC_OP_DBG_CAPTURE ? "dbg.capture"
                                           : "dbg.break",
              "h=" + std::to_string(breaks.back().handle) +
              " task=" + std::to_string(task_idx) +
              " off=" + std::to_string(off) +
              " len=" + std::to_string(len) +
              " cmp=" + std::to_string(cmp) +
              " val=" + std::to_string(val));
        tplc::CtlServer::W w;
        w.u32(breaks.back().handle);
        ctl.reply(fd, t, w.data(), w.size(), req);
    };
    ctl.on(TPLC_OP_DBG_BREAK, arm_break);
    ctl.on(TPLC_OP_DBG_CAPTURE, arm_break);
    /* expression triggers (doc 12 §M): {u32 task_idx, u16 elen,
       char expr[]} → {u32 handle}. Compile failures carry the
       offending term in the error detail                          */
    auto arm_break_expr = [&](int fd, uint16_t t,
                              const uint8_t* p, uint32_t n,
                              uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 6) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 task_idx, u16 elen, char expr[]}",
                           req);
            return;
        }
        uint32_t task_idx; uint16_t el;
        memcpy(&task_idx, p, 4);
        memcpy(&el, p + 4, 2);
        if ((uint32_t)el + 6 != n || el == 0 || el > 256) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "expr len 1..256", req);
            return;
        }
        if (task_idx >= d.task_count) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "no such task", req);
            return;
        }
        if (breaks.size() >= MAX_BREAKS) {
            ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                           "break table full", req);
            return;
        }
        Expr X;
        std::string err = expr_compile(
            std::string_view((const char*)p + 6, el), X);
        if (!err.empty()) {
            ctl.errorReply(fd, t,
                           err.rfind("unknown", 0) == 0
                               ? TPLC_E_DBG_RESOLVE
                               : TPLC_E_CTL_PAYLOAD,
                           err.c_str(), req);
            return;
        }
        /* seed slot history at arm time so changed/rising/falling
           start from the current value, not zero                  */
        expr_seed(X);
        Break b{next_break_h++, task_idx, 0, 0, 0xFF, 0, 0,
                t == TPLC_OP_DBG_CAPTURE_EXPR, false, std::move(X),
                std::string((const char*)p + 6, el)};
        breaks.push_back(std::move(b));
        audit(fd, t == TPLC_OP_DBG_CAPTURE_EXPR ? "dbg.capture.expr"
                                                : "dbg.break.expr",
              "h=" + std::to_string(breaks.back().handle) +
              " task=" + std::to_string(task_idx) + " \"" +
              std::string((const char*)p + 6, el) + "\"");
        tplc::CtlServer::W w;
        w.u32(breaks.back().handle);
        ctl.reply(fd, t, w.data(), w.size(), req);
    };
    ctl.on(TPLC_OP_DBG_BREAK_EXPR, arm_break_expr);
    ctl.on(TPLC_OP_DBG_CAPTURE_EXPR, arm_break_expr);
    /* state.diff: report the last committed swap's migrate rules —
       MIGD rows resolved to names/offsets via the embedded old LAYD
       and the live LAYD, values sampled from the frozen snapshot
       and the running blob                                       */
    ctl.on(TPLC_OP_DBG_STATE_DIFF,
           [&](int fd, uint16_t t, const uint8_t*, uint32_t,
               uint64_t req) {
        if (!sdiff.ready || !prog) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "no committed swap", req);
            return;
        }
        auto r16 = [](const uint8_t* p) { uint16_t v;
            memcpy(&v, p, 2); return v; };
        auto r32 = [](const uint8_t* p) { uint32_t v;
            memcpy(&v, p, 4); return v; };
        auto r64 = [](const uint8_t* p) { uint64_t v;
            memcpy(&v, p, 8); return v; };
        /* LAYD field i → {sym_entry, off, len} */
        auto layd_field = [&](const uint8_t* b, size_t n, uint32_t i,
                              uint32_t* sym, uint64_t* off,
                              uint64_t* len) -> bool {
            if (!b || n < 24 || memcmp(b, "LAYD", 4)) return false;
            uint32_t nreg = r32(b + 8);
            size_t at = 24 + (size_t)nreg * 24;
            if (at + 4 > n) return false;
            uint32_t nf = r32(b + at); at += 4;
            if (i >= nf || at + (uint64_t)i * 32 + 32 > n) return false;
            const uint8_t* f = b + at + (size_t)i * 32;
            *sym = r32(f); *off = r64(f + 8); *len = r64(f + 16);
            return true;
        };
        auto smap_name = [&](const uint8_t* sm, size_t n,
                             uint32_t idx) -> std::string {
            if (!sm || n < 32 || memcmp(sm, "SMAP", 4)) return "";
            uint32_t cnt = r32(sm + 8), so = r32(sm + 12),
                     sl = r32(sm + 16);
            if ((uint64_t)so + sl > n ||
                32ull + (uint64_t)cnt * 64 > n || idx >= cnt)
                return "";
            uint32_t noff = r32(sm + 32 + (size_t)idx * 64);
            if (noff >= sl) return "";
            const char* nm = (const char*)sm + so + noff;
            size_t mx = sl - noff;
            const void* z = memchr(nm, 0, mx);
            return std::string(nm, z ? (const char*)z - nm : mx);
        };
        /* walk the MIGD: [32 hash][u16 vlen][ver][pad4]
           [u32 nrules][16B rules][predecessor LAYD]              */
        const uint8_t* m = sdiff.migd.data();
        size_t mn = sdiff.migd.size();
        struct R { uint8_t kind, sev; uint16_t tid;
                   uint32_t of, nf, aux; };
        std::vector<R> rules;
        const uint8_t* olayd = nullptr;
        size_t oln = 0;
        if (mn >= 34) {
            size_t at = 34 + r16(m + 32);
            at += (4 - (at % 4)) % 4;
            if (at + 4 <= mn) {
                uint32_t nr = r32(m + at); at += 4;
                for (uint32_t i = 0; i < nr && at + 16 <= mn; i++) {
                    rules.push_back({m[at], m[at + 1],
                                     r16(m + at + 2), r32(m + at + 4),
                                     r32(m + at + 8), r32(m + at + 12)});
                    at += 16;
                }
                if (at < mn) { olayd = m + at; oln = mn - at; }
            }
        }
        tplc::CtlServer::W w;
        w.u8(sdiff.same_layout ? 1 : 0);
        w.u8((uint8_t)sdiff.mig_status);
        w.u16(0);
        w.u32((uint32_t)rules.size());
        for (const R& r : rules) {
            uint32_t os = 0xFFFFFFFFu, ns = 0xFFFFFFFFu;
            uint64_t oo = 0, no = 0, ol = 0, nl = 0;
            if (r.of != 0xFFFFFFFFu)
                layd_field(olayd, oln, r.of, &os, &oo, &ol);
            if (r.nf != 0xFFFFFFFFu)
                layd_field(pkg_layd.data(), pkg_layd.size(),
                           r.nf, &ns, &no, &nl);
            w.u8(r.kind); w.u8(r.sev); w.u16(r.tid); w.u32(r.aux);
            w.u64(oo); w.u32((uint32_t)ol); w.u32(os);
            w.u64(no); w.u32((uint32_t)nl); w.u32(ns);
            uint8_t ovl = 0, nvl = 0;
            if (oo + ol <= sdiff.old_blob.size())
                ovl = (uint8_t)(ol < 8 ? ol : 8);
            if (no + nl <= prog->blobSize())
                nvl = (uint8_t)(nl < 8 ? nl : 8);
            w.u8(ovl); w.u8(nvl); w.u16(0);
            uint8_t pv[8] = {0};
            if (ovl) memcpy(pv, sdiff.old_blob.data() + oo, ovl);
            w.bytes(pv, 8);
            memset(pv, 0, 8);
            if (nvl) memcpy(pv, prog->blob() + no, nvl);
            w.bytes(pv, 8);
            std::string on = os != 0xFFFFFFFFu
                ? smap_name(sdiff.old_smap.data(),
                            sdiff.old_smap.size(), os) : "";
            std::string nn = ns != 0xFFFFFFFFu
                ? smap_name(pkg_smap.data(), pkg_smap.size(), ns) : "";
            w.str(on.data(), (uint32_t)on.size());
            w.str(nn.data(), (uint32_t)nn.size());
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    /* blob layout browser (doc 12 §7): per-field rows from LAYD +
       SMAP so a client can enumerate the loaded program's fields.
       Optional {u8 sel} payload (doc 19 §3.2): sel=N enumerates
       shadows[N-1]'s fields — indices line up with SHADOW_LIST    */
    ctl.on(TPLC_OP_DBG_FIELDS, [&](int fd, uint16_t t,
                                   const uint8_t* p, uint32_t pn,
                                   uint64_t req) {
        const std::vector<uint8_t>* layd_p = &pkg_layd;
        const std::vector<uint8_t>* smap_p = &pkg_smap;
        if (pn == 1 && p[0] != 0) {
            uint32_t si = p[0];
            if (si > shadows.size() || !shadows[si - 1]->prog) {
                ctl.errorReply(fd, t, TPLC_E_MGMT_STATE, "no shadow",
                               req);
                return;
            }
            layd_p = &shadows[si - 1]->layd;
            smap_p = &shadows[si - 1]->smap;
        } else if (pn != 0 && !(pn == 1 && p[0] == 0)) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u8 sel}", req);
            return;
        }
        const uint8_t* b = layd_p->data();
        size_t n = layd_p->size();
        auto r32 = [](const uint8_t* p) {
            uint32_t v; memcpy(&v, p, 4); return v; };
        auto r64 = [](const uint8_t* p) {
            uint64_t v; memcpy(&v, p, 8); return v; };
        if (!b || n < 24 || memcmp(b, "LAYD", 4)) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "no layout descriptors", req);
            return;
        }
        uint32_t nreg = r32(b + 8);
        size_t at = 24 + (size_t)nreg * 24;
        if (at + 4 > n) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "corrupt layout", req);
            return;
        }
        uint32_t nf = r32(b + at); at += 4;
        if (at + (uint64_t)nf * 32 > n) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "corrupt layout", req);
            return;
        }
        /* SMAP rows carry name + region + access per sym_entry   */
        const uint8_t* sm = smap_p->data();
        bool have_sm = sm && smap_p->size() >= 32 &&
                       !memcmp(sm, "SMAP", 4);
        uint32_t scnt = have_sm ? r32(sm + 8) : 0;
        uint32_t so = have_sm ? r32(sm + 12) : 0;
        uint32_t sl = have_sm ? r32(sm + 16) : 0;
        if (have_sm && ((uint64_t)so + sl > smap_p->size() ||
                        32ull + (uint64_t)scnt * 64 >
                            smap_p->size()))
            have_sm = false;
        tplc::CtlServer::W w;
        w.u32(nf);
        for (uint32_t i = 0; i < nf; i++) {
            const uint8_t* f = b + at + (size_t)i * 32;
            uint32_t sym = r32(f);
            uint64_t off = r64(f + 8), sz = r64(f + 16);
            w.u64(off); w.u64(sz); w.u32(r32(f + 24));
            uint8_t region = 0, access = 0;
            std::string nm;
            if (have_sm && sym < scnt) {
                const uint8_t* e = sm + 32 + (size_t)sym * 64;
                region = e[6]; access = e[7];
                uint32_t noff = r32(e);
                if (noff < sl) {
                    const char* p = (const char*)sm + so + noff;
                    size_t mx = sl - noff;
                    const void* z = memchr(p, 0, mx);
                    nm.assign(p, z ? (const char*)z - p : mx);
                }
            }
            w.u8(f[4]); w.u8(f[5]); w.u8(region); w.u8(access);
            w.u8((uint8_t)(nm.size() > 255 ? 255 : nm.size()));
            w.bytes(nm.data(), nm.size() > 255 ? 255 : nm.size());
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    /* {u32 n, {u32 handle, u32 task, u64 off, u32 len, u8 cmp,
                u8 pad[3], u64 val, u64 hits}*}                    */
    ctl.on(TPLC_OP_DBG_BREAK_LIST, [&](int fd, uint16_t t,
                                       const uint8_t*, uint32_t,
                                       uint64_t req) {
        tplc::CtlServer::W w;
        w.u32((uint32_t)breaks.size());
        for (auto& b : breaks) {
            w.u32(b.handle); w.u32(b.task_idx); w.u64(b.off);
            w.u32(b.len); w.u8(b.cmp); w.u8(b.capture ? 1 : 0);
            w.u8(b.stale ? 1 : 0); w.u8(0);
            w.u64(b.val); w.u64(b.hits);
            /* trailing {u16 slen, char src[slen]}: the expression
               source text for expr triggers (empty for cmp triggers)
               — lets clients correlate armed triggers with their
               source-level origin across reconnects */
            w.u16((uint16_t)b.src.size());
            w.bytes(b.src.data(), b.src.size());
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_DBG_BREAK_CLEAR, [&](int fd, uint16_t t,
                                        const uint8_t* p, uint32_t n,
                                        uint64_t req) {
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle}", req);
            return;
        }
        uint32_t h; memcpy(&h, p, 4);
        if (h == 0xFFFFFFFFu) {
            breaks.clear();
            audit(fd, "dbg.break.clear", "all");
            ctl.replyEmpty(fd, t, req);
            return;
        }
        for (auto it = breaks.begin(); it != breaks.end(); ++it)
            if (it->handle == h) {
                breaks.erase(it);
                audit(fd, "dbg.break.clear", std::to_string(h));
                ctl.replyEmpty(fd, t, req);
                return;
            }
        ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                       "no such break", req);
    });

    /* flight recorder (doc 12 §7) — see enum block for the wire
       shapes. CONF validates all channels before arming; a bad set
       leaves the previous config untouched.                        */
    ctl.on(TPLC_OP_TRACE_CONF, [&](int fd, uint16_t t,
                                   const uint8_t* p, uint32_t n,
                                   uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 8 || (n - 8) % 16 != 0) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 n_ch, u32 pad, {u64 off, u32 len, "
                           "u32 pad}*}", req);
            return;
        }
        uint32_t nch, flags;
        memcpy(&nch, p, 4);
        memcpy(&flags, p + 4, 4);
        if (nch > MAX_TRACE_CH || n != 8 + nch * 16) {
            ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                           "channel count/frame shape", req);
            return;
        }
        std::vector<TraceCh> chs;
        uint32_t total = 0;
        for (uint32_t i = 0; i < nch; i++) {
            uint64_t off; uint32_t len;
            memcpy(&off, p + 8 + i * 16, 8);
            memcpy(&len, p + 8 + i * 16 + 8, 4);
            if (len == 0 || len > 8 ||
                off > prog->blobSize() ||
                len > prog->blobSize() - off) {
                ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                               "channel range outside blob", req);
                return;
            }
            total += len;
            if (total > 64) {
                ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                               "frame > 64B", req);
                return;
            }
            chs.push_back({off, len});
        }
        trace_ch = std::move(chs);
        hist_names.clear();      /* offset channels carry no names */
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = flags;
        trace_frozen = false;
        audit(fd, "trace.conf", "ch=" + std::to_string(nch) +
              " flags=" + std::to_string(flags));
        tplc::CtlServer::W w;
        w.u32(total);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_TRACE_STATUS, [&](int fd, uint16_t t,
                                     const uint8_t*, uint32_t,
                                     uint64_t req) {
        uint32_t fl = 0;
        for (auto& c : trace_ch) fl += c.len;
        tplc::CtlServer::W w;
        w.u32((uint32_t)trace_ch.size());
        w.u32(fl);
        w.u64(trace_wr);
        w.u64((uint64_t)trace_ring.size());
        w.u32(trace_frozen ? 1u : 0u);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_TRACE_READ, [&](int fd, uint16_t t,
                                   const uint8_t* p, uint32_t n,
                                   uint64_t req) {
        if (n != 12) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u64 from_seq, u32 max}", req);
            return;
        }
        if (trace_ring.empty() && trace_ch.empty()) {
            ctl.errorReply(fd, t, TPLC_E_DBG_STATE,
                           "no trace armed", req);
            return;
        }
        uint64_t from; uint32_t mx;
        memcpy(&from, p, 8);
        memcpy(&mx, p + 8, 4);
        uint64_t oldest = trace_wr - trace_ring.size();
        uint64_t first = from > oldest ? from : oldest;
        if (first > trace_wr) first = trace_wr;
        uint64_t avail = trace_wr - first;
        uint32_t n_out = (uint32_t)(avail < (uint64_t)mx ? avail : mx);
        if (n_out > 512) n_out = 512;
        uint32_t fl = 0;
        for (auto& c : trace_ch) fl += c.len;
        tplc::CtlServer::W w;
        w.u64(first);
        w.u32(n_out);
        w.u32(fl);
        for (uint32_t i = 0; i < n_out; i++) {
            const TraceFrame& f =
                trace_ring[(first + i) % TRACE_CAP];
            w.u64(f.seq);
            w.u64(f.ts);
            w.bytes(f.data, fl);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_TRACE_CLEAR, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t n,
                                    uint64_t req) {
        if (n != 0) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "{}", req);
            return;
        }
        trace_ch.clear();
        hist_names.clear();
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        audit(fd, "trace.clear", "");
        ctl.replyEmpty(fd, t, req);
    });

    /* historian (0x0F10): HIST_CONF arms the flight-recorder ring
       with named symbol channels — same storage/sampling as
       TRACE_CONF but resolved through the symmap so clients speak
       `pv`/`temp.sp` instead of blob offsets. Payload:
       {u32 n, {u16 nlen, name[nlen], u32 len, u32 pad}*} — len 0
       takes the symbol's natural width (≤8 enforced).            */
    ctl.on(TPLC_OP_HIST_CONF, [&](int fd, uint16_t t,
                                  const uint8_t* p, uint32_t n,
                                  uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 n, entries}", req);
            return;
        }
        uint32_t cnt; memcpy(&cnt, p, 4);
        if (cnt > MAX_TRACE_CH) {
            ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                           "too many channels", req);
            return;
        }
        const uint8_t* q = p + 4;
        const uint8_t* end = p + n;
        std::vector<TraceCh> chs;
        std::vector<std::string> names;
        uint32_t total = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            if (end - q < 2) {
                ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                               "truncated entry", req);
                return;
            }
            uint16_t nl; memcpy(&nl, q, 2); q += 2;
            if (nl == 0 || end - q < nl + 8) {
                ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                               "bad name/len", req);
                return;
            }
            std::string nm((const char*)q, nl); q += nl;
            uint32_t want, pad;
            memcpy(&want, q, 4); memcpy(&pad, q + 4, 4); q += 8;
            uint64_t off; uint32_t slen;
            if (!smap_find(nm, &off, &slen)) {
                ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                               ("unknown symbol: " + nm).c_str(),
                               req);
                return;
            }
            uint32_t len = want ? want : slen;
            if (len == 0 || len > 8 || len > slen ||
                off > prog->blobSize() ||
                len > prog->blobSize() - off) {
                ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                               ("bad width for " + nm).c_str(), req);
                return;
            }
            total += len;
            if (total > 64) {
                ctl.errorReply(fd, t, TPLC_E_TRACE_CONFIG,
                               "frame > 64B", req);
                return;
            }
            chs.push_back({off, len});
            names.push_back(std::move(nm));
        }
        if (end - q != 0) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "trailing bytes", req);
            return;
        }
        trace_ch = std::move(chs);
        hist_names = std::move(names);
        trace_ring.clear();
        trace_wr = 0;
        trace_flags = 0;
        trace_frozen = false;
        audit(fd, "hist.conf", "ch=" + std::to_string(cnt));
        tplc::CtlServer::W w;
        w.u32(total);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_HIST_LIST, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        tplc::CtlServer::W w;
        w.u32((uint32_t)hist_names.size());
        for (size_t i = 0; i < hist_names.size() &&
                            i < trace_ch.size(); i++) {
            w.str(hist_names[i].c_str(),
                  (uint32_t)hist_names[i].size());
            w.u64(trace_ch[i].off);
            w.u32(trace_ch[i].len);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* mqtt ops (0x0F20): broker connection inventory + the
       service-side receive journal (ABI v2).  Drives the IDE's
       MQTT history viewer; entries exist only for messages the
       program actually polled via mqtt_receive. */
    auto mqtt_svc = [&]() -> TplcMqttService* {
        if (!prog) return nullptr;
        return static_cast<TplcMqttService*>(
            prog->services().getService("tplc-mqtt", 9));
    };
    ctl.on(TPLC_OP_MQTT_STATUS, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        auto* svc = mqtt_svc();
        tplc::CtlServer::W w;
        uint32_t n = 0;
        if (svc && svc->mqtt_status && svc->mqtt_journal &&
            svc->mqtt_info) {
            for (uint32_t h = 1; h <= TPLC_MQTT_HDL_MAX; ++h) {
                TplcMqttStatus st{};
                TplcMqttConnInfo ci{};
                int32_t jr = svc->mqtt_journal(svc, h, 0, nullptr);
                /* skip never-allocated handles: journal returns
                   E_HANDLE and info E_HANDLE for them            */
                if (svc->mqtt_info(svc, h, &ci) != TPLC_MQTT_OK)
                    continue;
                svc->mqtt_status(svc, h, &st);
                w.u32(h);
                w.u32(uint32_t(st.state < 0 ? 0 : st.state));
                w.u32(jr > 0 ? uint32_t(jr) : 0);
                w.u32(ci.port); w.u32(ci.transport);
                w.u32(ci.tls);   w.u32(ci.mqtt_version);
                w.str(ci.host, uint32_t(strnlen(ci.host,
                                                sizeof ci.host)));
                w.str(ci.client_id, uint32_t(strnlen(
                    ci.client_id, sizeof ci.client_id)));
                ++n;
            }
        }
        /* n was counted while writing — prepend count */
        tplc::CtlServer::W h2;
        h2.u32(n);
        h2.bytes(w.data(), w.size());
        ctl.reply(fd, t, h2.data(), h2.size(), req);
    });
    ctl.on(TPLC_OP_MQTT_JOURNAL, [&](int fd, uint16_t t,
                                     const uint8_t* p, uint32_t n,
                                     uint64_t req) {
        auto* svc = mqtt_svc();
        if (!svc || !svc->mqtt_journal) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                           "mqtt service unavailable", req);
            return;
        }
        uint32_t h = 0, idx = 0, maxn = 64;
        if (n >= 4) memcpy(&h, p, 4);
        if (n >= 8) memcpy(&idx, p + 4, 4);
        if (n >= 12) memcpy(&maxn, p + 8, 4);
        if (h == 0 || h > TPLC_MQTT_HDL_MAX || maxn > 64) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle, u32 idx, u32 max<=64}",
                           req);
            return;
        }
        int32_t total = svc->mqtt_journal(svc, h, 0, nullptr);
        if (total < 0) {
            ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                           "bad mqtt handle", req);
            return;
        }
        tplc::CtlServer::W w;
        w.i32(total);
        /* entries are buffered separately so the leading count is
           known before the payload is appended                  */
        tplc::CtlServer::W body;
        uint32_t got = 0;
        for (uint32_t i = 0; i < maxn &&
             uint64_t(idx) + i < uint64_t(total); ++i) {
            TplcMqttJournalEntry e{};
            if (svc->mqtt_journal(svc, h, idx + i, &e) < 0) break;
            body.u64(e.ts_ms);
            body.u32(e.qos); body.u32(e.retain);
            body.u32(e.message_id);
            body.str(e.topic, uint32_t(strnlen(
                e.topic, sizeof e.topic)));
            body.u32(e.payload_len);
            body.bytes(e.payload, e.payload_len);
            ++got;
        }
        w.u32(got);
        w.bytes(body.data(), body.size());
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* watch (doc 12 §3): ADD shares the TRACE_CONF channel list;
       GET returns the boundary-consistent bytes right now; STREAM
       arms a ≤50 Hz EV_DBG_WATCH push sampled at task boundaries  */
    ctl.on(TPLC_OP_DBG_WATCH_ADD, [&](int fd, uint16_t t,
                                      const uint8_t* p, uint32_t n,
                                      uint64_t req) {
        if (!prog) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_STATE,
                           "no program", req);
            return;
        }
        if (n < 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 n, {u64 off, u32 len, u16 nlen,"
                           " char name[nlen]}*}",
                           req);
            return;
        }
        uint32_t ni; memcpy(&ni, p, 4);
        if (ni == 0 || ni > MAX_WATCH_ITEMS) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "item count/shape", req);
            return;
        }
        /* items {u64 off, u32 len, u16 nlen, char name[nlen]}: a
           named item resolves its range through the symmap and the
           path is kept for post-swap re-resolution                */
        std::vector<WatchItem> chs;
        uint32_t total = 0;
        size_t at = 8;
        for (uint32_t i = 0; i < ni; i++) {
            if (at + 14 > n) {
                ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                               "item truncated", req);
                return;
            }
            uint64_t off; uint32_t l; uint16_t nl2;
            memcpy(&off, p + at, 8);
            memcpy(&l, p + at + 8, 4);
            memcpy(&nl2, p + at + 12, 2);
            if (nl2 > 127 || at + 14 + nl2 > n) {
                ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                               "item name truncated", req);
                return;
            }
            std::string path((const char*)p + at + 14, nl2);
            at += 14 + nl2;
            /* doc 19 §3.2: SHADOW[<i>].<sym> items resolve through
               the i-th candidate's symmap and sample its blob     */
            uint32_t wsidx = 0;
            std::string_view wsym;
            bool item_shadow = shadow_path(path, &wsidx, &wsym);
            int wsel = -1;
            if (item_shadow) {
                if (wsidx < 1 || wsidx > shadows.size() ||
                    !shadows[wsidx - 1]->prog) {
                    ctl.errorReply(fd, t, TPLC_E_MGMT_STATE,
                                   "no shadow", req);
                    return;
                }
                wsel = (int)wsidx - 1;
            }
            if (nl2) {
                bool found;
                if (item_shadow) {
                    found = smap_find_in(shadows[wsel]->smap, wsym,
                                         &off, &l);
                } else {
                    found = smap_find(path, &off, &l);
                }
                if (!found) {
                    if (!item_shadow && sdiff.ready &&
                        smap_find_in(sdiff.old_smap, path, &off, &l)) {
                        ctl.errorReply(fd, t, TPLC_E_DBG_STALE,
                                       ("path removed by online "
                                        "change " + path).c_str(),
                                       req);
                    } else {
                        ctl.errorReply(fd, t, TPLC_E_DBG_RESOLVE,
                                       ("unknown path " + path)
                                           .c_str(), req);
                    }
                    return;
                }
                if (l > 64) {
                    ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                                   "symbol too large", req);
                    return;
                }
            } else if (l == 0 || l > 64 ||
                       off > prog->blobSize() ||
                       l > prog->blobSize() - off) {
                ctl.errorReply(fd, t, TPLC_E_DBG_ACCESS,
                               "item outside blob", req);
                return;
            }
            total += l;
            if (total > MAX_WATCH_LEN) {
                ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                               "watch payload > 512 B", req);
                return;
            }
            chs.push_back({off, l, std::move(path), false, wsel});
        }
        if (at != n) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "trailing bytes", req);
            return;
        }
        if (watches.size() >= MAX_WATCHES) {
            ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                           "watch table full", req);
            return;
        }
        watches.push_back({next_watch_h++, std::move(chs), 0, 0, 0});
        audit(fd, "dbg.watch.add",
              "h=" + std::to_string(watches.back().handle) +
              " items=" + std::to_string(ni));
        tplc::CtlServer::W w;
        w.u32(watches.back().handle);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    /* {u32 handle} → {u32 n, {u32 len, u8 data[len]}*} */
    ctl.on(TPLC_OP_DBG_WATCH_GET, [&](int fd, uint16_t t,
                                      const uint8_t* p, uint32_t n,
                                      uint64_t req) {
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle}", req);
            return;
        }
        uint32_t h; memcpy(&h, p, 4);
        for (auto& wt : watches)
            if (wt.handle == h) {
                tplc::CtlServer::W w;
                w.u32((uint32_t)wt.chs.size());
                for (auto& c : wt.chs) {
                    tplc::Program* src =
                        c.shadow_idx >= 0
                            ? (c.shadow_idx < (int)shadows.size() &&
                               shadows[c.shadow_idx]->prog
                                   ? &*shadows[c.shadow_idx]->prog
                                   : nullptr)
                            : (prog ? &*prog : nullptr);
                    bool stale = c.stale || !src ||
                        c.off > src->blobSize() ||
                        c.len > src->blobSize() - c.off;
                    w.u32(stale ? 0 : c.len);
                    if (!stale)
                        w.bytes(src->blob() + c.off, c.len);
                }
                ctl.reply(fd, t, w.data(), w.size(), req);
                return;
            }
        ctl.errorReply(fd, t, TPLC_E_DBG_STATE, "no such watch", req);
    });
    /* {u32 handle, u32 rate_hz} — rate 1..50 arm, 0 disarm */
    ctl.on(TPLC_OP_DBG_WATCH_STREAM, [&](int fd, uint16_t t,
                                         const uint8_t* p, uint32_t n,
                                         uint64_t req) {
        if (n != 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle, u32 rate_hz}", req);
            return;
        }
        uint32_t h, hz;
        memcpy(&h, p, 4); memcpy(&hz, p + 4, 4);
        if (hz > 50) {
            ctl.errorReply(fd, t, TPLC_E_DBG_RATE,
                           "rate > 50 Hz", req);
            return;
        }
        uint32_t armed = 0;
        for (auto& wt : watches)
            if (wt.rate_hz) armed++;
        for (auto& wt : watches)
            if (wt.handle == h) {
                if (hz && !wt.rate_hz && armed >= MAX_WATCH_STREAMS) {
                    ctl.errorReply(fd, t, TPLC_E_DBG_OVERLOAD,
                                   "stream slots full", req);
                    return;
                }
                wt.rate_hz = hz;
                /* emit first frame at the next boundary */
                wt.next_emit = 0;
                audit(fd, "dbg.watch.stream",
                      "h=" + std::to_string(h) +
                      " hz=" + std::to_string(hz));
                ctl.replyEmpty(fd, t, req);
                return;
            }
        ctl.errorReply(fd, t, TPLC_E_DBG_STATE, "no such watch", req);
    });
    /* {u32 handle} 0xFFFFFFFF = all */
    ctl.on(TPLC_OP_DBG_WATCH_REMOVE, [&](int fd, uint16_t t,
                                         const uint8_t* p, uint32_t n,
                                         uint64_t req) {
        if (n != 4) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "{u32 handle}", req);
            return;
        }
        uint32_t h; memcpy(&h, p, 4);
        if (h == 0xFFFFFFFFu) {
            watches.clear();
            audit(fd, "dbg.watch.remove", "all");
            ctl.replyEmpty(fd, t, req);
            return;
        }
        for (auto it = watches.begin(); it != watches.end(); ++it)
            if (it->handle == h) {
                watches.erase(it);
                audit(fd, "dbg.watch.remove", std::to_string(h));
                ctl.replyEmpty(fd, t, req);
                return;
            }
        ctl.errorReply(fd, t, TPLC_E_DBG_STATE, "no such watch", req);
    });
    /* → {u32 n, {u32 handle, u32 n_items, u32 rate_hz,
                  u32 total_len}*}                                 */
    ctl.on(TPLC_OP_DBG_WATCH_LIST, [&](int fd, uint16_t t,
                                       const uint8_t*, uint32_t,
                                       uint64_t req) {
        tplc::CtlServer::W w;
        w.u32((uint32_t)watches.size());
        for (auto& wt : watches) {
            uint32_t tl = 0, nst = 0;
            for (auto& c : wt.chs)
                if (c.stale) nst++; else tl += c.len;
            w.u32(wt.handle); w.u32((uint32_t)wt.chs.size());
            w.u32(wt.rate_hz); w.u32(tl); w.u32(nst);
        }
        ctl.reply(fd, t, w.data(), w.size(), req);
    });

    /* ---------------- deploy group (doc 04 §I.1 0x0200) ---------- */
    DeployUpload up;
    ctl.on(TPLC_OP_DEPLOY_BEGIN, [&](int fd, uint16_t t,
                                     const uint8_t* payload,
                                     uint32_t len, uint64_t req) {
        if (len < 41) { /* u64 size + 32 sha + u8 mode */
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "short", req);
            return;
        }
        if (up.active) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "upload in progress", req);
            return;
        }
        uint64_t sz;
        memcpy(&sz, payload, 8);
        if (sz == 0 || sz > 64ull * 1024 * 1024) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "bad size", req);
            return;
        }
        ::mkdir(packages_dir.c_str(), 0755);
        char tp[] = "/tmp/tplc_dep_XXXXXX";
        int ufd = mkstemp(tp);
        if (ufd < 0) {
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                           "tmp open failed", req);
            return;
        }
        up.size = sz; up.mode = payload[40];
        memcpy(up.sha, payload + 8, 32);
        up.fd = ufd; up.tmp_path = tp;
        static uint64_t up_ctr = 0;
        up.id = ++up_ctr; up.active = true; up.received = 0;
        up.last_ns = mono_ns();
        tplc::CtlServer::W w;
        w.u64(up.id); w.u32(64 * 1024);       /* max_chunk */
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_DEPLOY_CHUNK, [&](int fd, uint16_t t,
                                     const uint8_t* payload,
                                     uint32_t len, uint64_t req) {
        if (len < 16) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "short", req);
            return;
        }
        uint64_t id, off;
        memcpy(&id, payload, 8); memcpy(&off, payload + 8, 8);
        if (!up.active || id != up.id) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "no upload", req);
            return;
        }
        if (off != up.received) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "out of order", req);
            return;
        }
        uint32_t dlen = len - 16;
        ssize_t wn = write(up.fd, payload + 16, dlen);
        if (wn != (ssize_t)dlen) {
            up.drop();
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                           "write failed", req);
            return;
        }
        up.received += dlen;
        up.last_ns = mono_ns();
        ctl.replyEmpty(fd, t, req);
    });
    ctl.on(TPLC_OP_DEPLOY_COMMIT, [&](int fd, uint16_t t,
                                      const uint8_t* payload,
                                      uint32_t len, uint64_t req) {
        if (len < 8) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "short", req);
            return;
        }
        uint64_t id;
        memcpy(&id, payload, 8);
        if (!up.active || id != up.id) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "no upload", req);
            return;
        }
        if (up.received != up.size) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD,
                           "incomplete", req);
            return;
        }
        uint8_t got[32];
        sha256_file(up.fd, got);
        if (memcmp(got, up.sha, 32) != 0) {
            up.drop();
            ctl.errorReply(fd, t, TPLC_E_PKG_HASH_CONTENT,
                           "sha256 mismatch", req);
            return;
        }
        /* package_uuid = first 16B of sha256; store atomically. The
           tmp file may live on a different fs than packages_dir, so
           copy into dst.tmp then rename inside the same dir. */
        char hex[33]; uuid_hex(got, hex);
        std::string dst = packages_dir + "/" + hex + ".tplc";
        std::string staging = dst + ".tmp";
        ::close(up.fd); up.fd = -1;
        std::error_code ec;
        std::filesystem::copy_file(up.tmp_path, staging,
                                   std::filesystem::copy_options::overwrite_existing,
                                   ec);
        if (ec || ::rename(staging.c_str(), dst.c_str()) != 0) {
            ::unlink(up.tmp_path.c_str());
            ::unlink(staging.c_str());
            up.drop();
            ctl.errorReply(fd, t, tplc::TPLC_E_HOST_DLOPEN,
                           "store failed", req);
            return;
        }
        ::unlink(up.tmp_path.c_str());
        auto pres = tplc::Package::open(dst);
        if (!pres.ok()) {
            ::unlink(dst.c_str());
            up.drop();
            ctl.errorReply(fd, t, pres.st.code,
                           pres.st.msg.c_str(), req);
            return;
        }
        up.drop();
        tplc::CtlServer::W w;
        w.u8(0);                            /* result: ok */
        w.bytes(got, 16);                   /* package_uuid */
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_DEPLOY_ABORT, [&](int fd, uint16_t t,
                                     const uint8_t*, uint32_t,
                                     uint64_t req) {
        up.drop();
        ctl.replyEmpty(fd, t, req);
    });
    ctl.on(TPLC_OP_PKG_LIST, [&](int fd, uint16_t t,
                                 const uint8_t*, uint32_t,
                                 uint64_t req) {
        tplc::CtlServer::W w;
        DIR* dp = opendir(packages_dir.c_str());
        uint32_t count = 0;
        if (dp) {
            struct dirent* e;
            while ((e = readdir(dp))) {
                std::string n = e->d_name;
                if (n.size() != 37 ||
                    n.compare(32, 5, ".tplc") != 0) continue;
                uint8_t u[16];
                if (!hex_uuid(n.substr(0, 32), u)) continue;
                std::string p = packages_dir + "/" + n;
                struct stat stf;
                if (stat(p.c_str(), &stf) != 0) continue;
                w.bytes(u, 16);
                w.u64((uint64_t)stf.st_size);
                count++;
            }
            closedir(dp);
        }
        /* count leads the entry list */
        std::vector<uint8_t> buf;
        buf.resize(4);
        memcpy(buf.data(), &count, 4);
        buf.insert(buf.end(), w.data(), w.data() + w.size());
        ctl.reply(fd, t, buf.data(), (uint32_t)buf.size(), req);
    });
    ctl.on(TPLC_OP_PKG_INFO, [&](int fd, uint16_t t,
                                 const uint8_t* payload,
                                 uint32_t len, uint64_t req) {
        if (len < 16) {
            ctl.errorReply(fd, t, TPLC_E_CTL_PAYLOAD, "short", req);
            return;
        }
        char hex[33]; uuid_hex(payload, hex);
        std::string p = packages_dir + "/" + hex + ".tplc";
        struct stat stf;
        if (stat(p.c_str(), &stf) != 0) {
            ctl.errorReply(fd, t, TPLC_E_CTL_STATE,
                           "not found", req);
            return;
        }
        tplc::CtlServer::W w;
        w.bytes(payload, 16);
        w.u64((uint64_t)stf.st_size);
        ctl.reply(fd, t, w.data(), w.size(), req);
    });
    ctl.on(TPLC_OP_RT_STATUS, [&](int fd, uint16_t t,
                                  const uint8_t*, uint32_t,
                                  uint64_t req) {
        TplcCtlRtStatus rs{};
        rs.proto_ver = TPLC_CTL_PROTO_VER;
        rs.uptime_s = (uint32_t)((mono_ns() - started_ns) / 1000000000ull);
        rs.prog_count = 1;
        rs.running_count = prog_state == PS_RUNNING ? 1 : 0;
        rs.master_status = tplc_image_master_status(&img);
        rs.plc_status = tplc_image_plc_status(&img);
        rs.master_hb_ns = tplc_image_master_hb_ns(&img);
        rs.plc_hb_ns = tplc_image_plc_hb_ns(&img);
        memcpy(rs.version, "tether-plc 0.1", 14);
        rs.pid = (uint32_t)getpid();
#ifdef TPLC_ENABLE_ECMASTER
        std::vector<TplcCtlEcBusStatus> rows;
        {
            std::lock_guard lk(ec_mtx);
            for (const auto& pe : ec_pumps) {
                const auto& bus = pe.link.bus;
                const auto& pump = pe.pump;
                TplcCtlEcBusStatus es{};
                const std::string label = bus.empty() ? "<root>" : bus;
                memcpy(es.name, label.c_str(),
                       std::min(label.size(), sizeof es.name - 1));
                es.running = pump->running() ? 1 : 0;
                es.link = pump->link() ? 1 : 0;
                es.inprocess = 1;
                es.endpoint_count = pump->endpointCount();
                es.slave_count = pump->slaveCount();
                es.cycles = pump->cycles();
                es.errors = pump->errors();
                es.last_cycle_unix_ms = pump->lastCycleUnixMs();
                {
                    const auto st = pump->stats();
                    es.stall_events = st.stall_events;
                    es.stall_gap_ns_last = st.stall_gap_ns_last;
                    es.stall_gap_ns_max = st.stall_gap_ns_max;
                    es.drained_frames = st.drained_frames;
                    es.consecutive_timeouts = st.consecutive_timeouts;
                    es.timeout_errors = st.timeout_errors;
                    es.wkc_errors = st.wkc_errors;
                    es.rtt_ns_max = st.rtt_ns_max;
                }
                rs.ec_running_count += es.running;
                rs.ec_cycles += es.cycles;
                rs.ec_errors += es.errors;
                rows.push_back(es);
            }
            /* a configured bus whose bring-up failed must not vanish
               from health surfacing just because no pump object exists —
               report it as stopped/never-exchanged; stderr carries why */
            for (const auto& [bus, err] : ec_start_errors) {
                (void)err;
                TplcCtlEcBusStatus es{};
                const std::string label = bus.empty() ? "<root>" : bus;
                memcpy(es.name, label.c_str(),
                       std::min(label.size(), sizeof es.name - 1));
                es.inprocess = 1;
                rows.push_back(es);
            }
        }
        rs.ec_bus_count = (uint32_t)rows.size();
        tplc::CtlServer::W w;
        w.bytes(&rs, sizeof rs);
        for (const auto& es : rows) w.bytes(&es, sizeof es);
        ctl.reply(fd, t, w.data(), w.size(), req);
#else
        ctl.reply(fd, t, &rs, sizeof rs, req);
#endif
    });
    ctl.on(TPLC_OP_RT_SHUTDOWN, [&](int fd, uint16_t t,
                                    const uint8_t*, uint32_t,
                                    uint64_t req) {
        ctl.replyEmpty(fd, t, req);
        g_stop = 1;
    });

    /* ---------------- signals + main loop ----------------------- */
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    uint64_t last_flush_ns = mono_ns();
    /* watchdog monitor (doc 04 §6): the scan path is this thread, so
       a hang inside a task stalls progress counting — the monitor is
       the backstop that aborts cooperatively, then self-terminates
       for supervisor respawn */
    std::atomic<uint64_t> progress{0};
    std::atomic<bool>     mon_running{true};
    /* ctl.event isn't thread-safe from the monitor — it flags the
       fault transition and the scan loop emits it (doc 16 §4)      */
    std::atomic<bool>     stall_fault_ev{false};
    std::thread monitor([&] {
        uint64_t last_seen = 0;
        uint64_t stale_since = mono_ns();
        uint64_t fault_since = 0;
        while (mon_running.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            uint64_t p = progress.load();
            uint64_t now = mono_ns();
            if (p != last_seen) {
                last_seen = p; stale_since = now; fault_since = 0;
            }
            if (prog_state != PS_RUNNING) {
                /* escalation: only the stall WE flagged counts — the
                   wedged task never returns to service ctl, so self-
                   termination is the only escape. A cooperative fault
                   (task aborted, operator can still ctl) keeps the
                   process alive for diagnosis. */
                if (fault_since &&
                    (now - fault_since) / 1000000ull > hang_timeout_ms) {
                    fprintf(stderr,
                            "tether-plc: unrecovered stall — exiting\n");
                    _exit(2);
                }
                if (!fault_since) stale_since = now;
                continue;
            }
            uint64_t stale_ms = (now - stale_since) / 1000000ull;
            if (stale_ms > hang_timeout_ms &&
                prog_state == PS_RUNNING && prog) {
                prog->requestAbort();
                prog_state = PS_FAULT;
                stall_fault_ev = true;
                tplc_image_set_fault(&img, (uint64_t)-TPLC_TASK_E_FAULT);
                tplc_image_set_plc_status(&img, TPLC_IMG_PLC_FAULT);
                fault_since = now;
                fprintf(stderr,
                        "tether-plc: scan stall %llums — fault + abort\n",
                        (unsigned long long)stale_ms);
            }
        }
    });

    tplc_image_set_plc_status(&img, TPLC_IMG_PLC_RUN);
    runbook_write(runbook_dir, instance_name,
                  package_path.empty() ? module_path.c_str()
                                       : package_path.c_str(),
                  d.program_uuid, "running");
    fprintf(stderr, "tether-plc: running (module=%s image=%s ctl=%s)\n",
            module_path.c_str(), image_path.c_str(), ctl_path.c_str());

    const bool sim_mode = (ctx_flags & TPLC_CTXF_SIM) != 0;
    /* break_when evaluation (doc 12 §5): each armed condition is a
       ≤8B blob read at the post-tick boundary — bounded work. A
       break fires only when it newly suspends its task (resuming
       while the condition holds re-arms it).                      */
    auto eval_breaks = [&]() {
        if (!prog || breaks.empty()) return;
        for (auto& b : breaks) {
            if (b.stale) continue;
            /* suspend-breaks skip while their task is held; capture
               breaks skip while the recorder is already frozen    */
            if (b.capture ? trace_frozen
                          : sched.suspended(*prog, b.task_idx))
                continue;
            uint64_t cur = 0;
            bool hit;
            if (b.x) {
                hit = expr_eval(*b.x);
                cur = (uint64_t)hit;
            } else {
                memcpy(&cur, prog->blob() + b.off, b.len);
                switch (b.cmp) {
                    case 0: hit = cur == b.val; break;
                    case 1: hit = cur != b.val; break;
                    case 2: hit = cur <  b.val; break;
                    case 3: hit = cur <= b.val; break;
                    case 4: hit = cur >  b.val; break;
                    default: hit = cur >= b.val; break;
                }
            }
            if (!hit) continue;
            bool fired = b.capture
                ? (trace_frozen = true)
                : sched.suspend(*prog, b.task_idx);
            if (fired) {
                b.hits++;
                tplc::CtlServer::W w;
                w.u32(b.handle); w.u32(b.task_idx); w.u64(cur);
                ctl.event(TPLC_EV_DBG_BREAK,
                          1u << (TPLC_EV_DBG_BREAK & 0xFF),
                          w.data(), w.size());
            }
        }
    };

    /* watch streams (doc 12 §3): armed watches push one
       EV_DBG_WATCH frame when their interval elapses — the sample
       is the boundary-consistent blob bytes of that scan          */
    auto eval_watches = [&](uint64_t now) {
        if (!prog || watches.empty()) return;
        for (auto& wt : watches) {
            if (!wt.rate_hz) continue;
            if (wt.next_emit && now < wt.next_emit) continue;
            wt.next_emit = now + 1000000000ull / wt.rate_hz;
            tplc::CtlServer::W w;
            w.u32(wt.handle); w.u64(wt.seq++);
            w.u32((uint32_t)wt.chs.size());
            for (auto& c : wt.chs) {
                tplc::Program* src =
                    c.shadow_idx >= 0
                        ? (c.shadow_idx < (int)shadows.size() &&
                           shadows[c.shadow_idx]->prog
                               ? &*shadows[c.shadow_idx]->prog
                               : nullptr)
                        : prog ? &*prog : nullptr;
                bool stale = c.stale || !src ||
                    c.off > src->blobSize() ||
                    c.len > src->blobSize() - c.off;
                w.u32(stale ? 0 : c.len);
                if (!stale)
                    w.bytes(src->blob() + c.off, c.len);
            }
            ctl.event(TPLC_EV_DBG_WATCH,
                      1u << (TPLC_EV_DBG_WATCH & 0xFF),
                      w.data(), w.size());
        }
    };

    while (!g_stop) {
        /* a deploy upload whose client went away (ws drop, crash,
           test timeout) would otherwise wedge DEPLOY_BEGIN forever —
           drop it after 30 s without a chunk                        */
        if (up.active && mono_ns() - up.last_ns > 30ull * 1000000000ull)
            up.drop();
        uint64_t now = mono_ns();
        if (sim_mode && prog) {
            uint64_t sn = tplc_image_sim_now(&img);
            prog->services().setSimNow(sn);
            now = sn;
        }

        /* master-loss policy surface (doc 03 §6.3): we keep cycling on
           held inputs — the latch returns last-good data; status goes
           degraded-announced via plc heartbeat continuing to tick     */
        uint32_t mst = tplc_image_master_status(&img);
        if (prog_state == PS_RUNNING &&
            (mst == TPLC_IMG_MASTER_RUN ||
             mst == TPLC_IMG_MASTER_DEGRADED ||
             mst == TPLC_IMG_MASTER_INIT)) {
            size_t ran = sched.tick(now, hooks);
#ifdef TPLC_ENABLE_ECMASTER
            /* scan-aligned pump pacing: wake the EC thread once per
               iteration that actually ran work, so outputs committed
               this scan leave on the wire before the next release —
               exactly one exchange per PLC iteration              */
            if (ran > 0) {
                std::lock_guard lk(ec_mtx);
                for (auto& pe : ec_pumps) pe.pump->scanIterationDone();
            }
#endif
            /* re-assert overrides at the boundary: internals and
               shadows hold the forced value for observers too      */
            if (!forces.empty()) stamp_forces(0);
            /* flight recorder: one frame per scan that ran work —
               post-force state; bounded 64B copy; sampled before
               break/capture eval so the triggering scan is kept   */
            if (ran > 0 && !trace_ch.empty() && !trace_frozen &&
                prog) {
                TraceFrame f;
                f.seq = trace_wr;
                f.ts = now;
                uint8_t* dp = f.data;
                for (auto& c : trace_ch) {
                    memcpy(dp, prog->blob() + c.off, c.len);
                    dp += c.len;
                }
                if (trace_ring.size() < TRACE_CAP)
                    trace_ring.push_back(f);
                else
                    trace_ring[trace_wr % TRACE_CAP] = f;
                trace_wr++;
            }
            /* watch streams sample the same boundary image        */
            if (ran > 0) eval_watches(now);
            /* breaks see post-force state — the effective value    */
            if (!breaks.empty()) eval_breaks();
            /* shadow run (doc 19 §2.4): after the active commit,
               on the slack left until the next active release —
               the shadows can never delay the scan. Each candidate
               ticks at most once per scan instant against the same
               latched %I; a faster-period candidate ticks between
               active releases too (consistent though stale %I).   */
            if (!shadows.empty()) {
                bool phase_due = false;
                for (auto& sp : shadows)
                    if (sp->prog) {
                        uint64_t d = sp->sched.nextDueNs();
                        if (d != UINT64_MAX && d <= now) {
                            phase_due = true;
                            break;
                        }
                    }
                if (phase_due) {
                    uint64_t due = sched.nextDueNs();
                    int64_t slack =
                        due == UINT64_MAX ? INT64_MAX
                      : due <= now        ? 0
                      : (int64_t)std::min<uint64_t>(
                            due - now, (uint64_t)INT64_MAX);
                    /* the slack check gates entry into the shadow
                       phase once per scan instant — per-candidate
                       re-checks would need a fresh clock, which sim
                       mode does not have                                  */
                    bool slack_ok =
                        slack >= (int64_t)shadow_budget_ns;
                    for (size_t si = 0; si < shadows.size();) {
                        Shadow& sh = *shadows[si];
                        if (!sh.prog) { si++; continue; }
                        uint64_t sdue = sh.sched.nextDueNs();
                        bool sh_due = sdue != UINT64_MAX && sdue <= now;
                        if (!sh_due ||
                            (sh.cycles == 0 && ran == 0)) {
                            /* join boundary: a candidate's first
                               cycle waits for an active scan so its
                               latch copies this scan's %I, never
                               stale pre-load inputs                 */
                            si++;
                            continue;
                        }
                        if (slack_ok && now != sh.last_now) {
                            /* one shadow cycle per scan instant per
                               candidate: the main loop spins while
                               sim time is frozen, and a catch-up
                               tick would consume the same latched
                               %I twice and desynchronise the
                               candidate from the active            */
                            sh.last_now = now;
                            size_t sran = sh.sched.tick(now, shooks);
                            if (sh.faulted) {
                                sh.faulted = false;
                                drop_shadow_at(si, "task fault");
                                continue;   /* vector shifted */
                            }
                            if (sran > 0) {
                                sh.cycles += sran;
                                /* compare shadow %Q vs active %Q in
                                   image-offset space — run-length
                                   diffs ≤32B                          */
                                uint64_t nb = std::min(
                                    (uint64_t)prog->desc()
                                        .image_out_bytes,
                                    (uint64_t)sh.prog->desc()
                                        .image_out_bytes);
                                const uint8_t* a = prog->imageOut();
                                const uint8_t* s = sh.prog->imageOut();
                                for (uint64_t off = 0; off < nb;) {
                                    if (a[off] == s[off]) {
                                        off++; continue;
                                    }
                                    uint64_t e = off + 1;
                                    while (e < nb && a[e] != s[e] &&
                                           e - off < 32) e++;
                                    ShadowDiff df{};
                                    df.cycle = sh.cycles;
                                    df.img_off = off;
                                    df.len = (uint32_t)(e - off);
                                    memcpy(df.active_bytes, a + off,
                                           e - off);
                                    memcpy(df.shadow_bytes, s + off,
                                           e - off);
                                    if (sh.diffs.size() <
                                        SHADOW_DIFF_CAP)
                                        sh.diffs.push_back(df);
                                    else
                                        sh.diffs[sh.diff_wr %
                                                 SHADOW_DIFF_CAP] = df;
                                    sh.diff_wr++;
                                    sh.diff_count++;
                                    sh.last_diff_cycle = sh.cycles;
                                    off = e;
                                }
                            }
                        } else {
                            sh.missed++;
                        }
                        si++;
                    }
                }
            }
            progress.fetch_add(1);
            /* quarantine window: N scans after commit the old module
               is released — doc 08 §7 (drop order: Program first)  */
            if (quar.cycles_left > 0 && --quar.cycles_left == 0) {
                quar.prog.reset();
                quar.mod.reset();
                quar.layd.clear();
                fprintf(stderr, "tether-plc: quarantine released\n");
            }
        }

        /* serve-managed bus config is synced by the dedicated ec
           manager thread — never here on the scan thread: bring-up
           takes seconds and the stall watchdog would kill the PLC  */

        /* retain: module dirty hints mark the store; staging happens
           here — between ticks, i.e. at task boundaries (doc 04 §5) */
        if (retain && retain->attached() && prog) {
            if (!prog->services().retainDirtyRanges().empty()) {
                prog->services().clearRetainDirty();
                retain->noteDirty();
            }
            if (retain->dirty() ||
                now - last_flush_ns >= retain_flush_ms * 1000000ull) {
                retain->stage(prog->retainRegion());
                retain->flush();
                last_flush_ns = now;
                retain_last_flush_ns = realtime_ns();
            }
        }

        /* deferred monitor-thread fault event (doc 16 §4)          */
        if (stall_fault_ev.exchange(false))
            emit_transition((uint8_t)PS_RUNNING, (uint8_t)PS_FAULT, 1);

#ifdef TPLC_ENABLE_ECMASTER
        /* With the pump in-process, the runtime itself is the image
           master.  Pump threads write master heartbeats after exchange
           attempts return; here only aggregate their wire verdicts.
           A wedged pump therefore goes heartbeat-stale instead of being
           masked by the scan thread.  Per-bus detail is on RT_STATUS. */
        {
            std::lock_guard lk(ec_mtx);
            bool anyActive = false;
            bool degraded = false;
            const uint64_t nowMs = realtime_ns() / 1000000ull;
            for (const auto& pe : ec_pumps) {
                const auto& pump = pe.pump;
                const uint64_t lastMs = pump->lastCycleUnixMs();
                if (!pump->running() || lastMs == 0)
                    continue;
                anyActive = true;
                /* free-wheeling keeps exchanges at ~20 ms even when no
                   scan runs; 2 s of silence means the pump is wedged */
                if (!pump->link() || lastMs + 2000ull < nowMs)
                    degraded = true;
            }
            if (anyActive)
                tplc_image_set_master_status(&img,
                    degraded ? TPLC_IMG_MASTER_DEGRADED : TPLC_IMG_MASTER_RUN);
        }
#endif
        tplc_image_plc_heartbeat(&img, now);

        /* wait: min(next task due, poll cap); a task already due
           must not sleep past its release */
        uint64_t nd = sched.nextDueNs();
        uint64_t wait_ns = poll_ns;
        if (nd != UINT64_MAX)
            wait_ns = (nd <= now) ? 0
                      : ((nd - now) < poll_ns ? (nd - now) : poll_ns);
        /* an epoll ms timeout can overshoot the due instant by a
           scheduler tick, landing every release ~1 ms late; inside
           IMMINENT the poll only peeks and the tail below carries
           the wait with ns precision instead */
        const uint64_t IMMINENT = 3000000ull;   /* 3 ms */
        static uint64_t spin_margin = 600000;   /* ns, adapts below */
        if (nd != UINT64_MAX && nd > now && nd - now < IMMINENT)
            wait_ns = 0;
        ctl.poll((int)(wait_ns / 1000000ull));
        if (nd != UINT64_MAX && (now = mono_ns()) < nd &&
            nd - now < IMMINENT) {
            uint64_t rem = nd - now;
            /* coarse-sleep to spin_margin out then spin the rest;
               the margin adapts to measured sleep overshoot so a
               loaded box widens it and an idle one narrows it,
               bounded [200 us, 2 ms]                           */
            if (rem > spin_margin) {
                struct timespec ts{0, (long)(rem - spin_margin)};
                nanosleep(&ts, nullptr);
                now = mono_ns();
                int64_t over = (int64_t)now - (int64_t)(nd - spin_margin);
                if (over > 0 && spin_margin < 2000000ull)
                    spin_margin += (uint64_t)over / 4 + 1;
                else if (over < -(int64_t)(spin_margin / 2) &&
                         spin_margin > 200000ull)
                    spin_margin -= spin_margin / 8;
            }
            while (nd > now) now = mono_ns();
        }
    }

    fprintf(stderr, "tether-plc: stopping\n");
    mon_running = false;
    if (monitor.joinable()) monitor.join();
#ifdef TPLC_ENABLE_ECMASTER
    /* stop the bus-config manager before tearing anything down; it may
       be mid-bring-up (seconds), but scan pacing has already ceased.
       ec_pumps destruction then joins the pump threads themselves.  */
    ec_mgr_stop.store(true, std::memory_order_release);
    if (ec_mgr.joinable()) ec_mgr.join();
    {
        std::lock_guard lk(ec_mtx);
        ec_pumps.clear();
    }
#endif
    /* process-restart handoff: a clean shutdown leaves the final
       state behind for a successor process — same content as a ctl
       freeze, produced without needing one. Deliberately before the
       PS_STOPPED overwrite so the flag records the live state.    */
    if (!freeze_path.empty() && prog) {
        std::string ferr;
        if (freeze_write(freeze_path, *prog, prog_state == PS_RUNNING,
                         prog->ctx().cycle_no, &ferr))
            fprintf(stderr, "tether-plc: shutdown freeze → %s\n",
                    freeze_path.c_str());
        else
            fprintf(stderr, "tether-plc: shutdown freeze failed: %s\n",
                    ferr.c_str());
    }
    /* final runbook state: a program that faulted stays "error" —
       auto-resume restores ERROR not RUNNING (doc 04 §7)           */
    const char* final_state = prog_state == PS_FAULT ? "error"
                          : prog_state == PS_EMPTY  ? "unloaded"
                          : "stopped";
    prog_state = PS_STOPPED;
    tplc_image_set_plc_status(&img, TPLC_IMG_PLC_STOPPED);
    tplc_image_plc_heartbeat(&img, mono_ns());
    runbook_write(runbook_dir, instance_name,
                  package_path.empty() ? module_path.c_str()
                                       : package_path.c_str(),
                  d.program_uuid, final_state);
    if (retain && retain->attached() && prog) {
        retain->stage(prog->retainRegion());
        retain->flush();              /* final persist on shutdown */
    }
    if (prog) prog->stop();
    /* Destroy every service owner before stopping engines: closing
       the scan-side engine fds is the engines' shutdown signal, and
       generations hold dup()ed copies — the quarantined predecessor
       and live shadow candidates keep the pipes open just the same,
       so they must go first or the engine join never returns. The
       scheduler is never driven again after this point. */
    prog.reset();
    mod.reset();
    shadows.clear();
    quar = Quarantine{};
    protocol_engines.stop();
    image_map_pump.stop();
    ctl.close();
    tplc_image_close(&img);
    return 0;
}
