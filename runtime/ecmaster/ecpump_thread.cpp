/**
 * @file ecpump_thread.cpp
 * @brief Scan-aligned EtherCAT pump thread implementation.
 */

#include "ecpump_thread.hpp"
#include "ecmaster.hpp"

#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <time.h>
#include <vector>

namespace tplc::ec {

namespace {

/**One deploy-map piece bound to this bus. */
struct Piece {
    bool     is_input;   /**< true = in line (%I), false = out line (%Q) */
    uint64_t img_off;    /**< byte offset in the %I/%Q region            */
    uint32_t size;       /**< byte length                                */
    uint32_t ec_off;     /**< byte offset in the flat logical image      */
    uint16_t slave;
    std::string key;
};

/**Parse deploy-map lines of the form:
     out off=<n> size=<n> pdo=<bus>/<endpoint> ...
     in  off=<n> size=<n> pdo=<bus>/<endpoint> ...
   Extra key=value tokens are ignored.  Returns the pieces whose bus
   prefix matches (root bus: endpoints without any '/' inside the pdo
   target after stripping).  `pdo=<endpoint>` without a bus prefix
   belongs to the root bus. */
std::vector<Piece> parseMap(const std::string& path,
                            const std::string& bus,
                            const std::vector<EcMaster::Binding>& endpoints) {
    std::vector<Piece> out;
    std::ifstream f(path);
    if (!f) return out;
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ls(line);
        std::string dir, tok;
        if (!(ls >> dir)) continue;
        if (dir != "in" && dir != "out") continue;
        const bool is_input = (dir == "in");
        uint64_t off = UINT64_MAX;
        uint32_t size = 0;
        std::string pdo;
        while (ls >> tok) {
            const auto eq = tok.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = tok.substr(0, eq);
            const std::string v = tok.substr(eq + 1);
            if (k == "off")       off  = std::stoull(v);
            else if (k == "size") size = static_cast<uint32_t>(std::stoul(v));
            else if (k == "pdo")  pdo  = v;
        }
        if (off == UINT64_MAX || pdo.empty()) continue;

        /* split pdo target into bus prefix + endpoint key */
        std::string epbus, key = pdo;
        if (const auto sl = pdo.find('/'); sl != std::string::npos) {
            epbus = pdo.substr(0, sl);
            key   = pdo.substr(sl + 1);
        }
        if (epbus != bus) continue;
        /* a nested '/' in the key means a deeper path — not an endpoint */
        if (key.find('/') != std::string::npos) continue;

        for (const auto& b : endpoints) {
            if (b.key == key && b.is_input == is_input) {
                Piece p;
                p.is_input = is_input;
                p.img_off  = off;
                p.size     = size == 0 ? b.length : (size < b.length ? size : b.length);
                p.ec_off   = b.offset;
                p.slave    = b.slave;
                p.key      = key;
                out.push_back(p);
                break;
            }
        }
    }
    return out;
}

uint64_t monoNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

} // namespace

struct EcPumpThread::Impl {
    std::unique_ptr<EcMaster> ec;
    std::vector<Piece> pieces;
    std::thread thread;
    std::atomic<bool> quit{false};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> scanSeq{0};
    std::atomic<bool> link{false};
    std::atomic<uint64_t> statCycles{0};
    std::atomic<uint64_t> statErrors{0};
    /* exchange-health counters, refreshed once per exchange */
    std::atomic<uint64_t> statStallEvents{0};
    std::atomic<uint64_t> statDrained{0};
    std::atomic<uint64_t> statStallGapLast{0};
    std::atomic<uint64_t> statStallGapMax{0};
    std::atomic<uint32_t> statConsecTimeouts{0};
    std::atomic<uint32_t> statTimeoutErrs{0};
    std::atomic<uint32_t> statWkcErrs{0};
    std::atomic<uint32_t> statRttMax{0};
    std::atomic<uint64_t> lastCycleUnixMs{0};
    std::atomic<uint32_t> endpointCount{0};
    std::atomic<uint32_t> slaveCount{0};
    std::mutex mtx;
    std::condition_variable cv;
    std::string error;
};

EcPumpThread::EcPumpThread() : impl_(std::make_unique<Impl>()) {}

EcPumpThread::~EcPumpThread() { stop(); }

bool EcPumpThread::start(const std::string& iface,
                         const std::string& map_path,
                         const std::string& bus,
                         TplcImage* img,
                         const std::string& state_path) {
    impl_->ec = std::make_unique<EcMaster>();
    if (!impl_->ec->open(iface)) {
        impl_->error = impl_->ec->error();
        impl_->ec.reset();
        return false;
    }
    impl_->pieces = parseMap(map_path, bus, impl_->ec->endpoints());
    impl_->endpointCount.store((uint32_t)impl_->pieces.size());
    impl_->slaveCount.store((uint32_t)impl_->ec->slaveCount());
    return startOpened(img, state_path);
}

bool EcPumpThread::startUdp(const std::string& peer, uint16_t port,
                            const std::string& map_path,
                            const std::string& bus,
                            TplcImage* img,
                            const std::string& state_path) {
    impl_->ec = std::make_unique<EcMaster>();
    if (!impl_->ec->openUdp(peer, port)) {
        impl_->error = impl_->ec->error();
        impl_->ec.reset();
        return false;
    }
    impl_->pieces = parseMap(map_path, bus, impl_->ec->endpoints());
    impl_->endpointCount.store((uint32_t)impl_->pieces.size());
    impl_->slaveCount.store((uint32_t)impl_->ec->slaveCount());
    return startOpened(img, state_path);
}

bool EcPumpThread::startOpened(TplcImage* img, const std::string& state_path) {
    /* Publish the .bus endpoint catalog next to the .state artifact —
       same v1 schema the standalone pump's discovery writes.  The
       bridge validates pdo= channels against it, serve/WebUI read it
       for bus health, and the runtime resolves compiler-omitted pdo
       sizes from it: without this file a scan-free cold start has no
       catalog anywhere in the in-process architecture.  The catalog
       covers EVERY endpoint on the bus (not only the ones this map
       binds). */
    if (!state_path.empty()) {
        const auto slash = state_path.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : state_path.substr(0, slash);
        std::string cat = "# tplc-ec-pump bus catalog v1\n";
        for (const auto& b : impl_->ec->endpoints()) {
            cat += std::string(b.is_input ? "tx " : "rx ") + b.key + " " +
                   std::to_string(b.length) + "\n";
        }
        const std::string bp = dir + "/.bus";
        const std::string tmp = bp + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (f) {
                f << cat;
                f.close();
                std::rename(tmp.c_str(), bp.c_str());
            }
        }
    }

    /* pre-render the static endpoint list for the .state artifact —
       same v1 schema tplc-ec-pump writes so tplc bus / serve / WebUI
       treat in-process and standalone pumps identically */
    std::string endpointsJson;
    {
        bool first = true;
        for (const auto& p : impl_->pieces) {
            if (!first) endpointsJson += ',';
            first = false;
            endpointsJson += std::string("{\"key\":\"") + p.key +
                "\",\"dir\":\"" + (p.is_input ? "tx" : "rx") +
                "\",\"bytes\":" + std::to_string(p.size) + "}";
        }
    }

    impl_->quit.store(false);
    impl_->thread = std::thread([this, img, state_path, endpointsJson]() mutable {
        /* in-process master: no bridge exists, so the pump IS the IO
           master — the role guard on read_outputs/write_inputs would
           otherwise reject every call with TPLC_E_IMG_STATE and the
           wire would see nothing but zeros (the failure mode observed
           during bring-up).  Copy the public handle and assert the
           master role on the copy — same shm, same seqlocks.       */
        TplcImage mimg = *img;
        mimg.is_creator = 1;
        img = &mimg;
        impl_->running.store(true);
        const uint64_t in_size  = tplc_image_in_size(img);
        const uint64_t out_size = tplc_image_out_size(img);
        std::vector<uint8_t> obuf(out_size);
        uint64_t lastSeq = 0;

        while (!impl_->quit.load(std::memory_order_relaxed)) {
            /* scan-aligned pacing: wake on iteration completion, but
               free-wheel at 20 ms when the scan stalls so slaves keep
               their OP state and inputs stay live */
            {
                std::unique_lock lk(impl_->mtx);
                impl_->cv.wait_for(lk, std::chrono::milliseconds(20), [&] {
                    return impl_->scanSeq.load(std::memory_order_relaxed) != lastSeq
                        || impl_->quit.load(std::memory_order_relaxed);
                });
            }
            if (impl_->quit.load(std::memory_order_relaxed)) break;
            lastSeq = impl_->scanSeq.load(std::memory_order_relaxed);

            /* 1. whole %Q region — one seqlock-bracketed block copy */
            if (out_size &&
                tplc_image_read_outputs(img, obuf.data(), 0, out_size) == 0) {
                uint8_t* out = impl_->ec->outImage();
                if (out) {
                    for (const auto& p : impl_->pieces) {
                        if (p.is_input) continue;
                        if (p.img_off + p.size <= out_size)
                            memcpy(out + p.ec_off, obuf.data() + p.img_off, p.size);
                    }
                }
            }

            /* 2. one whole-bus exchange — a single logical frame */
            const bool xok = impl_->ec->exchange();
            impl_->link.store(xok, std::memory_order_relaxed);
            impl_->statCycles.store(impl_->ec->cycles(), std::memory_order_relaxed);
            impl_->statErrors.store(impl_->ec->errors(), std::memory_order_relaxed);
            {
                const auto es = impl_->ec->stats();
                impl_->statStallEvents.store(es.stall_events, std::memory_order_relaxed);
                impl_->statDrained.store(es.drained_frames, std::memory_order_relaxed);
                impl_->statStallGapLast.store(es.stall_gap_ns_last, std::memory_order_relaxed);
                impl_->statStallGapMax.store(es.stall_gap_ns_max, std::memory_order_relaxed);
                impl_->statConsecTimeouts.store(es.consecutive_timeouts, std::memory_order_relaxed);
                impl_->statTimeoutErrs.store(es.timeout_errors, std::memory_order_relaxed);
                impl_->statWkcErrs.store(es.wkc_errors, std::memory_order_relaxed);
                impl_->statRttMax.store(es.rtt_ns_max, std::memory_order_relaxed);
            }
            impl_->lastCycleUnixMs.store((uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count(),
                std::memory_order_relaxed);
            /* the pump itself is the image master — heartbeat only
               after an exchange attempt returns, so a wedged exchange
               goes stale instead of being masked by the scan thread */
            tplc_image_master_heartbeat(img, monoNs());

            /* 3. gather this bus's input fragments and write them under
                  ONE seqlock bracket.  Scatter writing is essential in the
                  monolithic runtime: file-transport channels may own other
                  bytes of the same %I region, so a full-region write would
                  clobber them with stale data (and the role-checked latch
                  is PLC-only anyway). */
            if (in_size) {
                const uint8_t* in = impl_->ec->inImage();
                std::vector<TplcImageSlice> slices;
                std::vector<uint8_t> payload;
                slices.reserve(impl_->pieces.size());
                for (const auto& p : impl_->pieces) {
                    if (!p.is_input) continue;
                    if (p.img_off + p.size > in_size) continue;
                    const size_t at = payload.size();
                    payload.resize(at + p.size);
                    memcpy(payload.data() + at, in + p.ec_off, p.size);
                    slices.push_back(TplcImageSlice{p.img_off, p.size});
                }
                if (!slices.empty())
                    tplc_image_write_inputs_scatter(img, payload.data(),
                                                    slices.data(), slices.size());
            }

            /* wire-health heartbeat — once per wall-clock second.
               A stale artifact means a dead wire: cycles frozen or the
               whole PLC process gone.  link reflects the LAST exchange
               verdict — errors climbing means slaves not answering. */
            if (!state_path.empty()) {
                static thread_local auto lastWr = std::chrono::steady_clock::time_point{};
                const auto now = std::chrono::steady_clock::now();
                if (now - lastWr >= std::chrono::seconds(1)) {
                    lastWr = now;
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                    const std::string json =
                        std::string("{\"v\":1,\"ts\":") + std::to_string(ms) +
                        ",\"cycles\":" + std::to_string(impl_->ec->cycles()) +
                        ",\"errors\":" + std::to_string(impl_->ec->errors()) +
                        ",\"hz\":0" /* scan-paced, not fixed-rate */ +
                        ",\"inprocess\":true" +
                        ",\"link\":" + std::string(xok ? "true" : "false") +
                        ",\"stall_events\":" + std::to_string(impl_->statStallEvents.load()) +
                        ",\"drained_frames\":" + std::to_string(impl_->statDrained.load()) +
                        ",\"stall_gap_ns_last\":" + std::to_string(impl_->statStallGapLast.load()) +
                        ",\"stall_gap_ns_max\":" + std::to_string(impl_->statStallGapMax.load()) +
                        ",\"consecutive_timeouts\":" + std::to_string(impl_->statConsecTimeouts.load()) +
                        ",\"timeout_errors\":" + std::to_string(impl_->statTimeoutErrs.load()) +
                        ",\"wkc_errors\":" + std::to_string(impl_->statWkcErrs.load()) +
                        ",\"rtt_ns_max\":" + std::to_string(impl_->statRttMax.load()) +
                        ",\"endpoints\":[" + endpointsJson + "]}\n";
                    const std::string tmp = state_path + ".tmp";
                    if (std::ofstream f{tmp, std::ios::binary | std::ios::trunc}) {
                        f << json;
                        f.close();
                        std::rename(tmp.c_str(), state_path.c_str());
                    }
                }
            }
        }
        impl_->running.store(false);
    });
    return true;
}

void EcPumpThread::stop() {
    if (!impl_) return;
    impl_->quit.store(true);
    impl_->cv.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

void EcPumpThread::scanIterationDone() {
    impl_->scanSeq.fetch_add(1, std::memory_order_relaxed);
    impl_->cv.notify_one();
}

bool EcPumpThread::running() const { return impl_->running.load(); }
uint64_t EcPumpThread::cycles() const { return impl_->statCycles.load(); }
uint64_t EcPumpThread::errors() const { return impl_->statErrors.load(); }
bool EcPumpThread::link() const { return impl_->link.load(); }
EcMaster::Stats EcPumpThread::stats() const {
    EcMaster::Stats s;
    s.stall_events         = impl_->statStallEvents.load(std::memory_order_relaxed);
    s.drained_frames       = impl_->statDrained.load(std::memory_order_relaxed);
    s.stall_gap_ns_last    = impl_->statStallGapLast.load(std::memory_order_relaxed);
    s.stall_gap_ns_max     = impl_->statStallGapMax.load(std::memory_order_relaxed);
    s.consecutive_timeouts = impl_->statConsecTimeouts.load(std::memory_order_relaxed);
    s.timeout_errors       = impl_->statTimeoutErrs.load(std::memory_order_relaxed);
    s.wkc_errors           = impl_->statWkcErrs.load(std::memory_order_relaxed);
    s.rtt_ns_max           = impl_->statRttMax.load(std::memory_order_relaxed);
    return s;
}
uint32_t EcPumpThread::endpointCount() const { return impl_->endpointCount.load(); }
uint32_t EcPumpThread::slaveCount() const { return impl_->slaveCount.load(); }
uint64_t EcPumpThread::lastCycleUnixMs() const { return impl_->lastCycleUnixMs.load(); }
std::string EcPumpThread::describe() const {
    return impl_->ec ? impl_->ec->describeSlaves() : std::string();
}
std::string EcPumpThread::error() const { return impl_->error; }

} // namespace tplc::ec
