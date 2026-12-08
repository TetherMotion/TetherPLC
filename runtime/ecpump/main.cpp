/* tplc-ec-pump — EtherCAT master pump for the emulated Beckhoff fleet.
 *
 * Connects to beckhoff_slave_chain over a virtual link as an
 * EtherCAT master (Tether examples/common FleetMaster bring-up) — UDP
 * by default, or raw L2 frames on a kernel interface via --iface —
 * then bridges the fleet's PDO entries to files so the
 * tether-plc-bridge simdir transport can carry them into the PLC
 * process image:
 *
 *   <key>.tx   TxPDO image (slave inputs; pump writes, bridge reads)
 *   <key>.rx   RxPDO image (slave outputs; bridge writes, pump reads)
 *
 * The master-side PDO views are also exposed over Tether IO so tests
 * can observe what the master received/sent without touching files:
 *   signals master.<key>.di<g> / .ai<c>   (TxPDO, slave -> master)
 *   signals master.<key>.do<g> / .ao<c>   (RxPDO, master -> slave)
 *   signals master.link / .cycles / .errors
 *
 * Autodiscovery:
 *   --scan            discovery only: print the bus table (vendor,
 *                     product, revision, resolved part) and emit the
 *                     equivalent fleet description on stdout
 *                     (--fleet-out FILE also writes it).  Exit 1 when
 *                     any slave is not in the Beckhoff catalog.
 *   --fleet auto      resolve the fleet from the bus itself — no
 *                     fleet file needed.  The resolved description is
 *                     written to <simdir>/.fleet and the per-slave
 *                     topology (part/key/PDO sizes) to <simdir>/.topology.
 *
 * usage: tplc-ec-pump (--peer HOST --port PORT | --iface NAME)
 *                    --simdir DIR
 *                    [--fleet FILE|auto] [--scan] [--fleet-out FILE]
 *                    [--io-port N] [--io-bind ADDR] [--hz N] [--time S]
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "common/BeckhoffFleet.hpp"
#include "common/EthercatFleetMaster.hpp"
#include "tether/ethercat/SiiProcessTopology.hpp"
#include "tether/ethercat/SiiProcessTerminal.hpp"

#include "tether/io/Registry.hpp"
#include "tether/io/SchemaCatalog.hpp"
#include "tether/io/SchemaDigest.hpp"
#include "tether/io/Server.hpp"
#include "tether/io/TcpTransport.hpp"
#include "logging/Logger.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace tether::examples;
using namespace tether::io;

namespace {

static const char* TAG = "tplc-ec-pump";

std::atomic<bool> g_stop{false};
std::atomic<bool> g_link{false};
std::atomic<uint64_t> g_cycles{0};
std::atomic<uint64_t> g_errors{0};
void onSigint(int) { g_stop = true; }

uint64_t nowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

void pumpLog(const char* level, const char* msg, ...) {
    va_list ap;
    va_start(ap, msg);
    char buf[1024];
    std::vsnprintf(buf, sizeof buf, msg, ap);
    va_end(ap);
    /* the io server already classifies the level — keep its text and
       let the framework render tag/timestamp uniformly with the rest
       of the pump's output                                        */
    if (std::strcmp(level, "error") == 0)
        TETHER_LOGE("ec-pump-io", "{}", buf);
    else if (std::strcmp(level, "warn") == 0)
        TETHER_LOGW("ec-pump-io", "{}", buf);
    else
        TETHER_LOGI("ec-pump-io", "{}", buf);
}

/* ---- PDO<->file pump ---------------------------------------------------- */

struct PdoSegment {
    int      entry = -1;       /* PDOManager entry index                  */
    uint16_t image_offset = 0; /* byte offset in concatenated endpoint    */
    uint16_t size = 0;         /* SM-region payload bytes                 */
};

struct PdoLink {
    std::string key;        /* fleet key, e.g. "el1004.c1"             */
    bool        txpdo;      /* true: TxPDO (.tx file), false: RxPDO    */
    uint16_t    chainIndex = 0;
    uint16_t    size;       /* concatenated PDO payload bytes          */
    std::vector<PdoSegment> segments; /* one per process-data SM region  */
    std::vector<uint8_t> scratch;     /* endpoint-sized staging image    */
};

bool writeFileAtomic(const std::filesystem::path& path,
                     const uint8_t* data, size_t len) {
    const auto tmp = path.string() + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, len, f) == len;
    std::fclose(f);
    if (!ok) { std::remove(tmp.c_str()); return false; }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool readFile(const std::filesystem::path& path,
              uint8_t* dst, size_t len) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    const size_t n = std::fread(dst, 1, len, f);
    std::fclose(f);
    return n == len;
}

/* ---- live pump-state artifact (.state) --------------------------------------
   The whole point: a pump that only outputs (no TxPDO endpoints) otherwise
   leaves NO observable trace of its health anywhere — a dead pump and a
   cycling pump look identical from the .rx files the bridge keeps rewriting.
   This heartbeat JSON is rewritten once per second: tooling (tplc bus,
   serve bus_list, the WebUI) treats a stale heartbeat as a dead wire. */
struct PumpStateWriter {
    std::filesystem::path path;
    std::string endpointsJson;   /* pre-rendered — topology is static */
    std::chrono::steady_clock::time_point lastWrite{};
    uint64_t hz = 1;

    PumpStateWriter(const std::filesystem::path& simdir,
                    const std::vector<PdoLink>& links, uint64_t hzArg)
        : path(simdir / ".state"), hz(hzArg ? hzArg : 1) {
        bool first = true;
        for (const auto& l : links) {
            if (!first) endpointsJson += ',';
            first = false;
            endpointsJson += std::string("{\"key\":\"") + l.key +
                "\",\"dir\":\"" + (l.txpdo ? "tx" : "rx") +
                "\",\"bytes\":" + std::to_string(l.size) + "}";
        }
    }

    /* write at most once per wall-clock second — cycle-count cadence
       would stall exactly when it matters (exchange failing, cycles
       frozen) */
    void tick(uint64_t cycles, uint64_t errors, bool link) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastWrite < std::chrono::seconds(1)) return;
        lastWrite = now;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        /* link/cycles/errors are the wire-health truth: exchange() checks
           working counters, so errors climbing means slaves not answering */
        const std::string json =
            std::string("{\"v\":1,\"ts\":") + std::to_string(ms) +
            ",\"cycles\":" + std::to_string(cycles) +
            ",\"errors\":" + std::to_string(errors) +
            ",\"hz\":" + std::to_string(hz) +
            ",\"link\":" + (link ? "true" : "false") +
            ",\"endpoints\":[" + endpointsJson + "]}\n";
        writeFileAtomic(path,
            reinterpret_cast<const uint8_t*>(json.data()), json.size());
    }
};

/* ---- Tether IO surface (master-side PDO views) --------------------------- */

struct IoSchemas {
    SchemaGraph graph;
    std::vector<SchemaManifestEntry> manifest;

    SchemaRef addScalar(uint8_t nodeIdx, uint8_t kind, uint8_t channel,
                        ValueType type, const std::string& name) {
        SchemaNode n;
        n.key = {};
        n.key[0] = 0xB3;                    // tplc ec-pump namespace
        n.key[1] = nodeIdx;
        n.key[2] = kind;
        n.key[3] = channel;
        n.kind = SchemaKind::Scalar;
        n.scalarType = type;
        n.name = name;
        SchemaRef ref{n.key, computeSchemaDigest(n)};
        manifest.push_back({ref, 1});
        graph.nodes.push_back(std::move(n));
        return ref;
    }
};

struct PendingSignal {
    SignalEntry signal;
    SchemaRef    ref;
};

/* ---- discovery artifacts (.topology v2 + .bus) ------------------------- */

/* One slave in the .topology v2 JSON — the resolved view tooling and
   the IDE's bus tree consume.  Channel counts (di/do/ai/ao) come from
   Tether's fleetModuleCatalog; identity (rev/serial/name) from the SII
   scan.  supported=false rows are non-catalog slaves — visible, never
   silently dropped.                                                        */
struct TopoSlave {
    int          i = -1;
    bool         coupler = false;
    int          coupler_idx = 0;
    std::string  part, key, name;
    uint32_t     vendor = 0, product = 0, rev = 0, serial = 0;
    unsigned     di = 0, dout = 0, ai = 0, ao = 0;
    unsigned     tx = 0, rx = 0;
    bool         supported = true;
    bool         sii_layout = false;
    std::vector<tether::ethercat::topology::PdoEntryMeta> entries;
};

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else {
                out += c;
            }
        }
    }
    return out;
}

/* Merge catalog-resolved infos (supported chain nodes, in order) with
   the SII identity scan (every discovered node, in order).  Nodes the
   catalog can't resolve contribute supported=false rows.             */
std::vector<TopoSlave> topoSlaves(
    const std::vector<tether::ethercat::topology::SiiProcessSlaveInfo>& infos,
    const std::vector<EtherCAT::DiscoveredSlave>& found) {
    namespace d = tether::ethercat::beckhoff::detail;
    std::vector<TopoSlave> out;
    out.reserve(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        const auto& s = found[i];
        const uint32_t product = s.product_code.value_or(0);
        const auto* inf = i < infos.size() ? &infos[i] : nullptr;
        const bool cataloged =
            d::fleetIsCouplerProduct(product) ||
            d::fleetModuleForProduct(product) != nullptr;

        TopoSlave t;
        t.i        = static_cast<int>(i);
        t.vendor   = s.vendor_id.value_or(0);
        t.product  = product;
        t.rev      = s.revision_number.value_or(0);
        t.serial   = s.serial_number.value_or(0);
        t.name     = s.device_name.value_or("");
        t.supported = inf && (cataloged || inf->siiLayout);
        if (inf) {
            t.coupler     = inf->isCoupler;
            t.coupler_idx = inf->coupler;
            t.key         = inf->key;
            t.tx          = inf->txSize;
            t.rx          = inf->rxSize;
            t.sii_layout  = inf->siiLayout;
            t.entries     = inf->entries;
            t.part        = inf->part.empty()
                ? (inf->siiLayout ? tether::ethercat::topology::partForSlave(s)
                                  : inf->isCoupler ? "EK1100"
                                    : inf->name.substr(0, inf->name.find(" (")))
                : inf->part;
            if (const auto* m = d::fleetModuleType(t.part)) {
                t.di = m->di;  t.dout = m->dout;
                t.ai = m->ai;  t.ao   = m->ao;
            }
        }
        out.push_back(std::move(t));
    }
    return out;
}

void writeTopologyArtifact(const std::filesystem::path& simdir,
                           const std::vector<TopoSlave>& slaves) {
    std::string topo = "{\"v\":3,\"slaves\":[";
    for (size_t i = 0; i < slaves.size(); ++i) {
        const auto& s = slaves[i];
        if (i) topo += ',';
        topo += "{\"i\":" + std::to_string(s.i) +
            ",\"part\":\"" + jsonEscape(s.part) + "\"" +
            ",\"key\":\"" + jsonEscape(s.key) + "\"" +
            ",\"coupler\":" + (s.coupler ? "true" : "false") +
            ",\"coupler_idx\":" + std::to_string(s.coupler_idx) +
            ",\"name\":\"" + jsonEscape(s.name) + "\"" +
            ",\"vendor\":" + std::to_string(s.vendor) +
            ",\"product\":" + std::to_string(s.product) +
            ",\"rev\":" + std::to_string(s.rev) +
            ",\"serial\":" + std::to_string(s.serial) +
            ",\"di\":" + std::to_string(s.di) +
            ",\"do\":" + std::to_string(s.dout) +
            ",\"ai\":" + std::to_string(s.ai) +
            ",\"ao\":" + std::to_string(s.ao) +
            ",\"tx\":" + std::to_string(s.tx) +
            ",\"rx\":" + std::to_string(s.rx) +
            ",\"supported\":" + (s.supported ? "true" : "false") +
            ",\"sii\":" + (s.sii_layout ? "true" : "false");
        if (!s.entries.empty()) {
            topo += ",\"entries\":[";
            for (size_t k = 0; k < s.entries.size(); ++k) {
                const auto& e = s.entries[k];
                if (k) topo += ',';
                topo += "{\"dir\":\"" + std::string(e.tx ? "tx" : "rx") + "\"" +
                    ",\"pdo\":" + std::to_string(e.pdo_index) +
                    ",\"index\":" + std::to_string(e.index) +
                    ",\"sub\":" + std::to_string(e.subindex) +
                    ",\"type\":" + std::to_string(e.data_type) +
                    ",\"bits\":" + std::to_string(e.bit_length) +
                    ",\"bitoff\":" + std::to_string(e.bit_offset) + "}";
            }
            topo += "]";
        }
        topo += "}";
    }
    topo += "]}";
    const auto tp = std::filesystem::path(simdir) / ".topology";
    writeFileAtomic(tp, reinterpret_cast<const uint8_t*>(topo.data()),
                    topo.size());
}

/* .bus — pdo= endpoint catalog the bridge validates against.  Built
   from resolved infos so a scan alone can publish it (no bring-up).  */
void writeBusCatalogArtifact(
    const std::filesystem::path& simdir,
    const std::vector<tether::ethercat::topology::SiiProcessSlaveInfo>& infos) {
    std::string cat = "# tplc-ec-pump bus catalog v1\n";
    for (const auto& inf : infos) {
        if (inf.isCoupler) continue;
        if (inf.txSize)
            cat += "tx " + inf.key + " " + std::to_string(inf.txSize) + "\n";
        if (inf.rxSize)
            cat += "rx " + inf.key + " " + std::to_string(inf.rxSize) + "\n";
    }
    const auto bp = std::filesystem::path(simdir) / ".bus";
    writeFileAtomic(bp, reinterpret_cast<const uint8_t*>(cat.data()),
                    cat.size());
}

EtherCAT::DiscoveryOptions deepDiscoveryOptions() {
    return {
        EtherCAT::DiscoveryOption::VendorId,
        EtherCAT::DiscoveryOption::ProductCode,
        EtherCAT::DiscoveryOption::RevisionNumber,
        EtherCAT::DiscoveryOption::SerialNumber,
        EtherCAT::DiscoveryOption::DeviceNames,
        EtherCAT::DiscoveryOption::SyncManagers,
        EtherCAT::DiscoveryOption::TxPDOs,
        EtherCAT::DiscoveryOption::RxPDOs,
        EtherCAT::DiscoveryOption::MailboxConfig};
}

} // namespace

int main(int argc, char** argv) {
    /* line-buffered stdout: the pump is routinely spawned through
       runec/setsid with stdout redirected into pump.log — fully
       block-buffered there, which means a pump that ran for hours
       leaves an EMPTY log and every bring-up detail (which layout
       path, which addresses, which slave states) is invisible.
       Line buffering costs nothing at this log volume.           */
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    std::string peer = "127.0.0.1", simdir, ioBind = "127.0.0.1", iface;
    std::string fleetPath, fleetOut;
    uint16_t port = 47820, ioPort = 0;
    uint32_t hz = 500;
    uint32_t scanTimeoutMs = 2000;  /* BRD scan budget — see setDiscoveryTimeoutMs */
    double runSecs = 0;
    bool scanOnly = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if      (a == "--peer")    peer    = need("--peer");
        else if (a == "--port")    port    = (uint16_t)std::stoul(need("--port"));
        else if (a == "--iface")   iface   = need("--iface");
        else if (a == "--simdir")  simdir  = need("--simdir");
        else if (a == "--fleet")   fleetPath = need("--fleet");
        else if (a == "--fleet-out") fleetOut = need("--fleet-out");
        else if (a == "--scan")    scanOnly = true;
        else if (a == "--io-port") ioPort  = (uint16_t)std::stoul(need("--io-port"));
        else if (a == "--io-bind") ioBind  = need("--io-bind");
        else if (a == "--hz")      hz      = (uint32_t)std::stoul(need("--hz"));
        else if (a == "--time")    runSecs = std::stod(need("--time"));
        else if (a == "--scan-timeout") scanTimeoutMs =
            (uint32_t)std::stoul(need("--scan-timeout"));
        else if (a == "--help" || a == "-h") {
            std::fprintf(stderr,
                "usage: %s (--peer HOST --port PORT | --iface NAME) "
                "--simdir DIR [--fleet FILE|auto] [--scan] "
                "[--fleet-out FILE] "
                "[--io-port N] [--io-bind ADDR] [--hz N] [--time S]\n"
                "               [--scan-timeout MS]   BRD scan budget "
                "(default 2000; raise for slow-booting chains)\n",
                argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unknown arg %s\n", a.c_str());
            return 2;
        }
    }
    if (simdir.empty() || hz == 0) {
        std::fprintf(stderr, "--simdir required, --hz must be > 0\n");
        return 2;
    }
    /* the pump owns the directory it publishes into — the bridge only
       mkdirs lazily at MapRunner construction, which is too late for
       the one-shot .bus catalog write below                      */
    std::error_code ec;
    std::filesystem::create_directories(simdir, ec);
    if (ec) {
        TETHER_LOGE(TAG,
            "cannot create simdir '{}': {} — the pump publishes PDO "
            "images (.tx/.rx files), the fleet topology and the .bus "
            "endpoint catalog into this directory; without it there is "
            "nowhere to pump process data into",
            simdir, ec.message());
        return 1;
    }

    signal(SIGINT, onSigint);
    signal(SIGTERM, onSigint);

    FleetMaster fm;
    /* iface mode goes through the host Ethernet session (real MAC,
       promiscuous socket, cBPF filter, poll thread) — the same path the
       Tether examples use.  The naive PacketEthercatLink sent with a
       hard-coded src MAC whose replies a real NIC drops.            */
    const bool linkOk = iface.empty() ? fm.open(peer, port)
                                      : fm.openHost(iface);
    if (!linkOk) {
        if (iface.empty()) {
            TETHER_LOGE(TAG,
                "cannot open the UDP link socket for peer {}:{} — "
                "this is local socket setup failing, not the peer "
                "answering or not; check for a conflicting bind or an "
                "invalid address",
                peer, port);
        } else {
            /* Tether's host bring-up logs the specifics (interface
               not found + available list, link down, permission
               denied) through the same framework just above this. */
            TETHER_LOGE(TAG,
                "cannot open raw EtherCAT link on '{}' — typical "
                "causes: the interface does not exist or is down "
                "(check 'ip link'), or CAP_NET_RAW is missing (sudo "
                "setcap cap_net_raw+ep on this binary, or run via "
                "runec)",
                iface);
        }
        return 1;
    }

    /* scan budget: present slaves answer within ms, so this only
       bounds dead-link probing (default 2 s; --scan-timeout raises
       it for slow-booting chains after power-on)                 */
    fm.master().setDiscoveryTimeoutMs(scanTimeoutMs);

    /* Topology resolution.  The preferred model is SII-derived: deep
       discovery reads each slave's sync-manager and PDO categories and the
       pump maps exactly those byte regions.  The legacy fleet catalog stays
       as a compatibility fallback for the existing emulator, whose SII does
       not carry category data. */
    namespace d = tether::ethercat::beckhoff::detail;
    std::vector<tether::ethercat::beckhoff::FleetSlaveInfo> legacyInfos;
    std::vector<tether::ethercat::topology::SiiProcessSlaveInfo> infos;
    std::vector<EtherCAT::DiscoveredSlave> discovered;
    std::vector<std::unique_ptr<tether::ethercat::SiiProcessTerminal>> terminals;
    bool useSiiLayout = false;
    int n = 0;

    auto scanDeep = [&]() {
        return fm.master().discovery().discover(deepDiscoveryOptions());
    };
    auto scanFailed = [&]() {
        if (iface.empty())
            TETHER_LOGE(TAG,
                "no slaves discovered — discovery broadcasts to {}:{} "
                "went unanswered for the whole {} ms budget. Check that "
                "the slave chain (or emulator) is running there",
                peer, port, scanTimeoutMs);
        else
            TETHER_LOGE(TAG,
                "no slaves discovered on '{}' — nothing answered the "
                "discovery broadcast within {} ms: check wiring, slave "
                "power, and interface selection",
                iface, scanTimeoutMs);
    };

    if (scanOnly || fleetPath == "auto") {
        TETHER_LOGI(TAG,
            "scanning the bus{} with deep SII discovery (identity, "
            "sync managers, TxPDO/RxPDO entries, mailbox)",
            scanOnly ? " (--scan)" : " (--fleet auto)");
        auto found = scanDeep();
        if (found.empty()) {
            scanFailed();
            fm.close();
            return 1;
        }

        /* Keep the legacy scan reduction for fleet-file compatibility and
           for the old emulator fallback. */
        std::vector<d::FleetScanSlave> ss;
        ss.reserve(found.size());
        for (const auto& s : found) {
            d::FleetScanSlave e;
            e.vendor  = s.vendor_id.value_or(0);
            e.product = s.product_code.value_or(0);
            e.name    = s.device_name.value_or("");
            ss.push_back(std::move(e));
        }
        const auto sr = d::fleetTextFromScan(ss);
        const bool deep = tether::ethercat::topology::deepSiiUsable(found);

        std::string fleetText;
        if (deep) {
            infos = tether::ethercat::topology::processTopologyFromSii(found);
            size_t nc = 0, nm = 0;
            for (size_t i = 0; i < found.size(); ++i) {
                const std::string part = tether::ethercat::topology::partForSlave(found[i]);
                fleetText += part + "\n";
                if (infos[i].isCoupler) ++nc; else ++nm;
                TETHER_LOGI(TAG,
                    "  {:>2}  {} vendor=0x{:08X} product=0x{:08X} "
                    "rev=0x{:08X} serial={} tx={}B rx={}B entries={}",
                    i, part, ss[i].vendor, ss[i].product,
                    found[i].revision_number.value_or(0),
                    found[i].serial_number.value_or(0),
                    infos[i].txSize, infos[i].rxSize, infos[i].entries.size());
            }
            TETHER_LOGI(TAG,
                "scan result: {} slave(s) — {} coupler(s), {} module(s); "
                "all process images resolved from the slaves' own SII "
                "PDO descriptions",
                found.size(), nc, nm);
        } else {
            legacyInfos = d::fleetInfosFromText(sr.text);
            infos = tether::ethercat::topology::processTopologyFromLegacy(legacyInfos);
            fleetText = sr.text;
            TETHER_LOGW(TAG,
                "deep SII process-data categories are unavailable on at "
                "least one slave; falling back to the legacy fixed-layout "
                "catalog model");
            for (size_t i = 0; i < found.size(); ++i) {
                const auto& id = ss[i];
                const char* part = "?";
                char unk[80];
                if (d::fleetIsCouplerProduct(id.product)) part = "EK1100 (coupler)";
                else if (const auto* t = d::fleetModuleForProduct(id.product)) part = t->part;
                else {
                    std::snprintf(unk, sizeof unk,
                        "UNKNOWN vendor=0x%08X product=0x%08X", id.vendor, id.product);
                    part = unk;
                }
                TETHER_LOGI(TAG,
                    "  {:>2}  vendor=0x{:08X} product=0x{:08X} rev=0x{:08X} serial={}  {}",
                    i, id.vendor, id.product,
                    found[i].revision_number.value_or(0),
                    found[i].serial_number.value_or(0), part);
            }
        }

        if (scanOnly) {
            if (!fleetOut.empty()) {
                if (FILE* f = std::fopen(fleetOut.c_str(), "wb")) {
                    std::fwrite(fleetText.data(), 1, fleetText.size(), f);
                    std::fclose(f);
                    TETHER_LOGI(TAG,
                        "fleet description written to {} — note that the "
                        "authoritative process-image layout is in "
                        "<simdir>/.topology; use --fleet auto for SII-derived bring-up",
                        fleetOut);
                } else {
                    TETHER_LOGE(TAG,
                        "cannot write fleet description to {} — check "
                        "the path exists and is writable", fleetOut);
                }
            } else {
                std::fputs(fleetText.c_str(), stdout);
                std::fflush(stdout);
            }
            writeFileAtomic(std::filesystem::path(simdir) / ".fleet",
                reinterpret_cast<const uint8_t*>(fleetText.data()), fleetText.size());
            writeTopologyArtifact(simdir, topoSlaves(infos, found));
            if (!infos.empty()) writeBusCatalogArtifact(simdir, infos);
            if (!deep) {
                for (const auto& u : sr.unknown)
                    TETHER_LOGW(TAG,
                        "slave vendor=0x{:08X} product=0x{:08X} is not in "
                        "the legacy fallback catalog and did not expose a "
                        "usable deep SII layout",
                        u.vendor, u.product);
            }
            fm.close();
            return deep || sr.unknown.empty() ? 0 : 1;
        }

        if (!deep) {
            if (!sr.unknown.empty()) {
                for (const auto& u : sr.unknown)
                    TETHER_LOGE(TAG,
                        "--fleet auto: slave vendor=0x{:08X} product=0x{:08X} "
                        "is neither deep-SII-described nor in the legacy "
                        "fallback catalog — cannot map its process data",
                        u.vendor, u.product);
                fm.close();
                return 1;
            }
            std::string ferr;
            legacyInfos = d::fleetInfosFromText(sr.text, &ferr);
            if (legacyInfos.empty()) {
                TETHER_LOGE(TAG,
                    "the scanned legacy fleet description failed to parse: {}",
                    ferr);
                fm.close();
                return 1;
            }
            infos = tether::ethercat::topology::processTopologyFromLegacy(legacyInfos);
        } else {
            useSiiLayout = true;
            discovered = std::move(found);
        }
    } else {
        std::string ferr;
        legacyInfos = fleetPath.empty()
            ? tether::ethercat::beckhoff::fleetInfos()
            : tether::ethercat::topology::fleetInfosFromFileAny(fleetPath, &ferr);
        if (legacyInfos.empty()) {
            TETHER_LOGE(TAG,
                "cannot use fleet file '{}': {} — expected a line-based "
                "list of catalog part names in physical chain order",
                fleetPath, ferr);
            return 1;
        }

        /* Real terminals expose their actual layout in SII.  Probe for it
           even in --fleet FILE mode: the file then acts as an identity/
           ordering constraint, not as the process-image model. */
        auto probe = scanDeep();
        if (!probe.empty() && tether::ethercat::topology::deepSiiUsable(probe)) {
            int bad = 0;
            if (probe.size() != legacyInfos.size()) {
                TETHER_LOGE(TAG,
                    "fleet description has {} node(s) but the bus has {} — "
                    "topology mismatch", legacyInfos.size(), probe.size());
                return 1;
            }
            for (size_t i = 0; i < probe.size(); ++i) {
                const auto& want = legacyInfos[i];
                const auto& got = probe[i];
                const bool ok = got.vendor_id && got.product_code &&
                    *got.vendor_id == want.vendorId &&
                    (want.productCode == 0 ||
                     *got.product_code == want.productCode);
                TETHER_LOGI(TAG,
                    "  slave {}: expect {} vendor=0x{:08X} product=0x{:08X} — "
                    "found vendor=0x{:08X} product=0x{:08X}  {}",
                    i, want.name, want.vendorId, want.productCode,
                    got.vendor_id.value_or(0), got.product_code.value_or(0),
                    ok ? "OK" : "MISMATCH");
                if (!ok) ++bad;
            }
            if (bad) {
                TETHER_LOGE(TAG,
                    "{} identity check(s) failed — fix the fleet file or "
                    "use --fleet auto to adopt the bus as scanned", bad);
                return 1;
            }
            useSiiLayout = true;
            discovered = std::move(probe);
            infos = tether::ethercat::topology::processTopologyFromSii(discovered);
            TETHER_LOGI(TAG,
                "using SII-derived process images for {} slave(s); the "
                "legacy catalog layout is only a compatibility fallback",
                discovered.size());
        } else {
            bool needsSii = false;
            for (const auto& inf : legacyInfos)
                if (!inf.isCoupler && !inf.txSize && !inf.rxSize)
                    needsSii = true;
            if (needsSii) {
                TETHER_LOGE(TAG,
                    "the fleet file names terminals outside the legacy "
                    "fixed-layout catalog, but the bus did not expose deep "
                    "SII process-data categories; cannot infer their PDO "
                    "byte layout");
                return 1;
            }
            infos = tether::ethercat::topology::processTopologyFromLegacy(legacyInfos);
        }
    }

    if (!useSiiLayout) {
        n = fm.bringUp(legacyInfos, &discovered);
        if (n < 0 || static_cast<size_t>(n) != legacyInfos.size()) {
            TETHER_LOGE(TAG,
                "legacy bring-up failed: {} of {} slave(s) reached a usable "
                "state — check the fleet-master transition log above",
                n, legacyInfos.size());
            return 1;
        }
        int identityFails = 0;
        for (size_t i = 0; i < discovered.size() && i < legacyInfos.size(); ++i) {
            const auto& dd = discovered[i];
            const auto& inf = legacyInfos[i];
            const bool vOk = dd.vendor_id && *dd.vendor_id == inf.vendorId;
            const bool pOk = dd.product_code && *dd.product_code == inf.productCode;
            if (!vOk || !pOk) {
                TETHER_LOGE(TAG,
                    "slave {} identity mismatch: expected {} vendor=0x{:08X} "
                    "product=0x{:08X}, found vendor=0x{:08X} product=0x{:08X}",
                    i, inf.name, inf.vendorId, inf.productCode,
                    dd.vendor_id.value_or(0), dd.product_code.value_or(0));
                ++identityFails;
            }
        }
        if (identityFails) return 1;
    } else {
        /* Generic bring-up through Tether's TerminalBase steps: mailbox from
           SII, SM programming, PRE-OP, raw position-addressed PDO registration,
           then live exchange while SAFE-OP/OP complete. */
        terminals.reserve(discovered.size());
        for (const auto& ds : discovered) {
            auto t = std::make_unique<tether::ethercat::SiiProcessTerminal>(fm.master(), ds);
            if (auto r = t->preparePosition(); !r) {
                TETHER_LOGE(TAG,
                    "slave {} SII bring-up preparation failed: {} — the "
                    "slave's SII process-data description could not be "
                    "programmed",
                    ds.index, EtherCAT::Beckhoff::errorToString(r.error()));
                return 1;
            }
            terminals.push_back(std::move(t));
        }
        fm.startExchangeThread();
        for (auto& t : terminals) {
            if (auto r = t->enterSafeOp(); !r) {
                TETHER_LOGE(TAG,
                    "slave {} failed PRE_OP→SAFE_OP: {}",
                    t->slaveIndex(), EtherCAT::Beckhoff::errorToString(r.error()));
                return 1;
            }
        }
        for (auto& t : terminals) {
            if (auto r = t->requestOp(5000); !r) {
                TETHER_LOGE(TAG,
                    "slave {} failed SAFE_OP→OP: {} (AL status 0x{:04X})",
                    t->slaveIndex(), EtherCAT::Beckhoff::errorToString(r.error()),
                    t->lastAlStatusCode());
                return 1;
            }
        }
        n = static_cast<int>(terminals.size());
        TETHER_LOGI(TAG,
            "{} slave(s) in OP using bit-exact SII process-image layouts; "
            "publishing raw TxPDO SM images and feeding raw RxPDO SM images "
            "at {} Hz",
            n, hz);
    }

    // PDO entry map for every I/O module (couplers carry no process data).
    // SII-layout slaves can expose several process-data SM regions; the
    // endpoint file remains one concatenated image, so keep one mapping
    // segment per region.
    std::vector<PdoLink> links;
    const auto& mapping = fm.pdo().mapping();
    for (const auto& inf : infos) {
        if (inf.isCoupler) continue;
        for (bool tx : {true, false}) {
            const uint16_t size = tx ? inf.txSize : inf.rxSize;
            if (!size) continue;
            const auto& regions = tx ? inf.txRegions : inf.rxRegions;
            PdoLink link;
            link.key = inf.key;
            link.txpdo = tx;
            link.chainIndex = static_cast<uint16_t>(inf.chainIndex);
            link.size = size;
            link.scratch.resize(size);

            if (regions.empty()) {
                /* Legacy packed slaves register exactly one SM2/SM3 entry. */
                const int e = fm.findEntry(
                    static_cast<uint16_t>(inf.chainIndex), tx);
                if (e >= 0) link.segments.push_back({e, 0, size});
            } else {
                for (const auto& region : regions) {
                    int found = -1;
                    for (size_t ei = 0; ei < mapping.entry_count(); ++ei) {
                        const auto* ent = mapping.get_entry(ei);
                        if (!ent || !ent->enabled ||
                            ent->slave_index != inf.chainIndex ||
                            (ent->direction == EtherCAT::PDO::PDODirection::TxPDO) != tx ||
                            ent->sync_manager != region.channel)
                            continue;
                        if (ent->data_size == region.length)
                            found = static_cast<int>(ei);
                        break;
                    }
                    if (found >= 0)
                        link.segments.push_back(
                            {found, region.image_offset, region.length});
                }
            }

            if (link.segments.empty()) {
                TETHER_LOGE(TAG,
                    "no {} PDO entry for {} — the slave accepted "
                    "bring-up but did not expose the process-data "
                    "entry the topology says it must have; this usually "
                    "means a catalog/PDO-layout mismatch, please "
                    "report it",
                    tx ? "Tx" : "Rx", inf.key);
                return 1;
            }
            uint32_t covered = 0;
            for (const auto& seg : link.segments) covered += seg.size;
            if (covered != size) {
                TETHER_LOGE(TAG,
                    "{} {} PDO entries cover {} of {} endpoint bytes — "
                    "multi-SM layout mismatch, please report",
                    inf.key, tx ? "Tx" : "Rx", covered, size);
                return 1;
            }
            links.push_back(std::move(link));
        }
    }

    // Bus catalog for map validation (TPLC_E_MAP_PDO): the bridge's
    // pdo= channels are checked against <simdir>/.bus.  Static for the
    // life of the pump — the fleet topology does not change.
    writeBusCatalogArtifact(simdir, infos);

    /* resolved-topology artifacts for tooling and the IDE:
       .fleet     canonical EK1100/ELxxxx description (reusable as
                  --fleet FILE)
       .topology  v2 JSON per-slave — key/part/channel counts/SII
                  identity + supported flag; the IDE's bus tree and
                  pdo= endpoint checks consume it.                */
    {
        namespace d = tether::ethercat::beckhoff::detail;
        std::string ftext;
        for (const auto& inf : infos)
            ftext += (inf.part.empty() ? inf.name : inf.part) + "\n";
        const auto fp = std::filesystem::path(simdir) / ".fleet";
        writeFileAtomic(fp,
            reinterpret_cast<const uint8_t*>(ftext.data()),
            ftext.size());
        writeTopologyArtifact(simdir, topoSlaves(infos, discovered));
    }

    // --- Tether IO server: master-side PDO views ---------------------------
    IoSchemas ioSchemas;
    std::vector<PendingSignal> pending;
    uint64_t nextId = 1;
    auto addSig = [&](uint8_t nodeIdx, uint8_t kind, uint8_t channel,
                      ValueType t, const std::string& name,
                      ReadFn r) {
        PendingSignal e;
        e.ref = ioSchemas.addScalar(nodeIdx, kind, channel, t, name);
        e.signal.id = nextId++;
        e.signal.name = name;
        e.signal.group = "master";
        e.signal.description = name;
        e.signal.valueType = t;
        e.signal.readFn = std::move(r);
        pending.push_back(std::move(e));
    };

    // Endpoint lookup is resolved lazily inside each readFn so a stale
    // index can never dereference a reallocated mapping.  SII endpoints
    // can consist of several process-data SM regions; reassemble the
    // concatenated byte view here, mirroring the cyclic file pump.
    auto entryBytes = [&](uint16_t chainIndex, bool txpdo,
                          uint16_t off, void* dst, size_t len) {
        std::memset(dst, 0, len);
        for (const auto& link : links) {
            if (link.chainIndex != chainIndex || link.txpdo != txpdo) continue;
            for (const auto& seg : link.segments) {
                const auto* ent = fm.pdo().mapping().get_entry(seg.entry);
                if (!ent) continue;
                for (size_t i = 0; i < len; ++i) {
                    const uint32_t pos = off + static_cast<uint32_t>(i);
                    if (pos < seg.image_offset || pos >= seg.image_offset + seg.size)
                        continue;
                    const uint32_t inner = pos - seg.image_offset;
                    if (inner < ent->data_size)
                        static_cast<uint8_t*>(dst)[i] = ent->storage[inner];
                }
            }
            return;
        }
    };

    uint8_t nodeIdx = 0;
    for (const auto& inf : infos) {
        ++nodeIdx;
        if (inf.isCoupler) continue;
        const uint16_t ci = static_cast<uint16_t>(inf.chainIndex);
        if (inf.siiLayout) {
            std::vector<uint16_t> diBytes, aiBytes, doBytes, aoBytes;
            tether::ethercat::topology::semanticChannelOffsets(inf, true, diBytes, aiBytes);
            tether::ethercat::topology::semanticChannelOffsets(inf, false, doBytes, aoBytes);
            for (uint8_t g = 0; g < diBytes.size(); ++g) {
                const std::string nm = inf.key + ".di" + std::to_string(g);
                const uint16_t off = diBytes[g];
                addSig(nodeIdx, 1, g, ValueType::U8, nm,
                       [&, ci, off](void* dst) {
                           entryBytes(ci, true, off, dst, 1);
                       });
            }
            for (uint8_t c = 0; c < aiBytes.size(); ++c) {
                const std::string nm = inf.key + ".ai" + std::to_string(c);
                const uint16_t off = aiBytes[c];
                addSig(nodeIdx, 2, c, ValueType::I16, nm,
                       [&, ci, off](void* dst) {
                           entryBytes(ci, true, off, dst, 2);
                       });
            }
            for (uint8_t g = 0; g < doBytes.size(); ++g) {
                const std::string nm = inf.key + ".do" + std::to_string(g);
                const uint16_t off = doBytes[g];
                addSig(nodeIdx, 3, g, ValueType::U8, nm,
                       [&, ci, off](void* dst) {
                           entryBytes(ci, false, off, dst, 1);
                       });
            }
            for (uint8_t c = 0; c < aoBytes.size(); ++c) {
                const std::string nm = inf.key + ".ao" + std::to_string(c);
                const uint16_t off = aoBytes[c];
                addSig(nodeIdx, 4, c, ValueType::I16, nm,
                       [&, ci, off](void* dst) {
                           entryBytes(ci, false, off, dst, 2);
                       });
            }
            continue;
        }
        for (uint8_t g = 0; g < inf.diSize; ++g) {
            const std::string nm = inf.key + ".di" + std::to_string(g);
            addSig(nodeIdx, 1, g, ValueType::U8, nm,
                   [&, ci, g](void* dst) {
                       entryBytes(ci, true, inf.diOff + g, dst, 1);
                   });
        }
        for (uint8_t c = 0; c < inf.aiSize / 2; ++c) {
            const std::string nm = inf.key + ".ai" + std::to_string(c);
            addSig(nodeIdx, 2, c, ValueType::I16, nm,
                   [&, ci, c](void* dst) {
                       entryBytes(ci, true, inf.aiOff + c * 2, dst, 2);
                   });
        }
        for (uint8_t g = 0; g < inf.doSize; ++g) {
            const std::string nm = inf.key + ".do" + std::to_string(g);
            addSig(nodeIdx, 3, g, ValueType::U8, nm,
                   [&, ci, g](void* dst) {
                       entryBytes(ci, false, inf.doOff + g, dst, 1);
                   });
        }
        for (uint8_t c = 0; c < inf.aoSize / 2; ++c) {
            const std::string nm = inf.key + ".ao" + std::to_string(c);
            addSig(nodeIdx, 4, c, ValueType::I16, nm,
                   [&, ci, c](void* dst) {
                       entryBytes(ci, false, inf.aoOff + c * 2, dst, 2);
                   });
        }
    }
    {
        addSig(0xFF, 0, 0, ValueType::U64, "link",
               [](void* dst) {
                   const uint64_t v = g_link.load() ? 1 : 0;
                   std::memcpy(dst, &v, 8);
               });
        addSig(0xFF, 0, 1, ValueType::U64, "cycles",
               [](void* dst) {
                   const uint64_t v = g_cycles.load();
                   std::memcpy(dst, &v, 8);
               });
        addSig(0xFF, 0, 2, ValueType::U64, "errors",
               [](void* dst) {
                   const uint64_t v = g_errors.load();
                   std::memcpy(dst, &v, 8);
               });
    }

    // catalog/registry/ioSchemas must outlive the server — declare at
    // function scope like beckhoff_slave_chain does.
    SchemaCatalog catalog;
    Registry registry;
    std::unique_ptr<Server> ioServer;
    if (ioPort != 0) {
        if (!catalog.install(ioSchemas.graph, ioSchemas.manifest)) {
            TETHER_LOGE(TAG,
                "IO schema catalog install failed — the master-side "
                "PDO signals cannot be published over tether_io; "
                "report this, it is a pump-internal inconsistency");
            return 1;
        }
        for (auto& e : pending) {
            const auto slot = catalog.slotFor(e.ref);
            if (!slot) {
                TETHER_LOGE(TAG,
                    "IO slot resolve failed for a PDO signal — "
                    "pump-internal inconsistency, please report");
                return 1;
            }
            e.signal.schema = e.ref;
            e.signal.schemaSlot = *slot;
            if (!registry.addSignal(e.signal)) {
                TETHER_LOGE(TAG,
                    "IO signal registration failed — pump-internal "
                    "inconsistency, please report");
                return 1;
            }
        }
        ServerConfig ioCfg;
        ioCfg.framing = Framing::Slip;
        ioCfg.timestampFn = nowUs;
        ioCfg.logFn = pumpLog;
        ioCfg.schemaCatalog = &catalog;
        ioCfg.maxClients = 4;
        ioServer = std::make_unique<Server>(
            registry, std::make_unique<TcpTransportServer>(ioPort, ioBind),
            ioCfg);
        if (!ioServer->start()) {
            TETHER_LOGE(TAG,
                "cannot listen for tether_io clients on {}:{} — "
                "check for a conflicting bind or pick another "
                "--io-port",
                ioBind, ioPort);
            return 1;
        }
        TETHER_LOGI(TAG,
            "master-side PDO views observable over tether_io on "
            "{}:{} (signals master.<key>.di<N>/.ai<N>/.do<N>/.ao<N> "
            "plus master.link/.cycles/.errors)",
            ioBind, ioPort);
    }

    std::filesystem::create_directories(simdir);

    // Drive exchanges synchronously so file->PDO and PDO->file stay
    // ordered within each pump cycle.
    fm.stopExchangeThread();

    const auto period =
        std::chrono::nanoseconds(1'000'000'000ULL / hz);
    const auto deadline = runSecs > 0
        ? std::chrono::steady_clock::now() +
              std::chrono::duration<double>(runSecs)
        : std::chrono::steady_clock::time_point::max();

    g_link.store(true);
    uint64_t cyclesDone = 0;
    PumpStateWriter stateWriter(std::filesystem::path(simdir), links, hz);
    stateWriter.tick(0, 0, true);   /* heartbeat exists from the first moment */
    auto next = std::chrono::steady_clock::now();
    while (!g_stop && std::chrono::steady_clock::now() < deadline) {
        // RxPDO (master->slave): concatenated endpoint file -> per-SM
        // entry storage.  The staging image is mutable storage owned by
        // the link, so const traversal is fine in this single-threaded loop.
        for (const auto& l : links) {
            if (l.txpdo) continue;
            auto& scratch = const_cast<std::vector<uint8_t>&>(l.scratch);
            if (!readFile(std::filesystem::path(simdir) / (l.key + ".rx"),
                          scratch.data(), scratch.size()))
                continue;
            for (const auto& seg : l.segments) {
                auto* e = fm.pdo().mapping().get_entry_mut(seg.entry);
                if (!e || e->data_size != seg.size ||
                    seg.image_offset + seg.size > scratch.size()) continue;
                std::memcpy(e->storage, scratch.data() + seg.image_offset,
                            seg.size);
            }
        }
        if (!fm.exchange()) {
            ++g_errors;
            stateWriter.tick(cyclesDone, g_errors.load(), g_link.load());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        // TxPDO (slave->master): per-SM entry storage -> concatenated
        // endpoint file.
        for (const auto& l : links) {
            if (!l.txpdo) continue;
            auto& scratch = const_cast<std::vector<uint8_t>&>(l.scratch);
            bool ok = true;
            for (const auto& seg : l.segments) {
                const auto* e = fm.pdo().mapping().get_entry(seg.entry);
                if (!e || e->data_size != seg.size ||
                    seg.image_offset + seg.size > scratch.size()) {
                    ok = false;
                    break;
                }
                std::memcpy(scratch.data() + seg.image_offset, e->storage,
                            seg.size);
            }
            if (ok)
                writeFileAtomic(std::filesystem::path(simdir) /
                                    (l.key + ".tx"),
                                scratch.data(), scratch.size());
        }
        g_cycles.store(cyclesDone + 1);
        ++cyclesDone;
        stateWriter.tick(cyclesDone, g_errors.load(), g_link.load());
        next += period;
        const auto now = std::chrono::steady_clock::now();
        if (next > now) std::this_thread::sleep_until(next);
        else next = now + period;
    }

    g_link.store(false);
    if (ioServer) ioServer->stop();
    TETHER_LOGI(TAG,
        "pump stopped after {} cycle(s), {} exchange error(s)",
        cyclesDone, g_errors.load());
    return 0;
}
