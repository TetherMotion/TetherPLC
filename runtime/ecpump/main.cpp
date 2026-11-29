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

struct PdoLink {
    std::string key;        /* fleet key, e.g. "el1004.c1"             */
    bool        txpdo;      /* true: TxPDO (.tx file), false: RxPDO    */
    int         entry;      /* PDOManager entry index                  */
    uint16_t    size;       /* PDO payload bytes                       */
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
    const std::vector<tether::ethercat::beckhoff::FleetSlaveInfo>& infos,
    const std::vector<EtherCAT::DiscoveredSlave>& found) {
    namespace d = tether::ethercat::beckhoff::detail;
    std::vector<TopoSlave> out;
    out.reserve(found.size());
    size_t j = 0;   /* infos cursor — supported nodes only */
    for (size_t i = 0; i < found.size(); ++i) {
        const auto& s = found[i];
        const uint32_t product = s.product_code.value_or(0);
        const bool supported =
            d::fleetIsCouplerProduct(product) ||
            d::fleetModuleForProduct(product) != nullptr;

        TopoSlave t;
        t.i        = static_cast<int>(i);
        t.vendor   = s.vendor_id.value_or(0);
        t.product  = product;
        t.rev      = s.revision_number.value_or(0);
        t.serial   = s.serial_number.value_or(0);
        t.name     = s.device_name.value_or("");
        t.supported = supported;
        if (supported && j < infos.size()) {
            const auto& inf = infos[j++];
            t.coupler     = inf.isCoupler;
            t.coupler_idx = inf.coupler;
            t.key         = inf.key;
            t.tx          = inf.txSize;
            t.rx          = inf.rxSize;
            t.part        = inf.isCoupler
                ? "EK1100"
                : inf.name.substr(0, inf.name.find(" ("));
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
    std::string topo = "{\"v\":2,\"slaves\":[";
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
            ",\"supported\":" + (s.supported ? "true" : "false") + "}";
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
    const std::vector<tether::ethercat::beckhoff::FleetSlaveInfo>& infos) {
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

} // namespace

int main(int argc, char** argv) {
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

    /* fleet topology: default two-coupler fleet, a line-based
       --fleet FILE, or --fleet auto / --scan resolving the chain
       from the bus itself (EK1100/ELxxxx per discovered slave).   */
    std::vector<tether::ethercat::beckhoff::FleetSlaveInfo> infos;
    if (scanOnly || fleetPath == "auto") {
        TETHER_LOGI(TAG,
            "scanning the bus{}: broadcasting a BRD (broadcast-read) "
            "frame that every slave increments as it passes through — "
            "the final working counter is the slave count — then "
            "reading each slave's SII identity block (vendor, product, "
            "revision, serial, name). Present slaves answer within "
            "milliseconds; the scan gives up after {} ms",
            scanOnly ? " (--scan)" : " (--fleet auto)", scanTimeoutMs);
        namespace d = tether::ethercat::beckhoff::detail;
        auto found = fm.master().discovery().discover({
            EtherCAT::DiscoveryOption::VendorId,
            EtherCAT::DiscoveryOption::ProductCode,
            EtherCAT::DiscoveryOption::RevisionNumber,
            EtherCAT::DiscoveryOption::SerialNumber,
            EtherCAT::DiscoveryOption::DeviceNames});
        if (found.empty()) {
            if (iface.empty())
                TETHER_LOGE(TAG,
                    "no slaves discovered — discovery broadcasts to "
                    "{}:{} went unanswered for the whole {} ms budget. "
                    "The link itself opened fine, so this means "
                    "nothing is answering at the other end: check that "
                    "the slave chain (or emulator) is actually running "
                    "there and that the host:port are correct",
                    peer, port, scanTimeoutMs);
            else
                TETHER_LOGE(TAG,
                    "no slaves discovered on '{}' — the link is up "
                    "but nothing answered the discovery broadcast "
                    "within {} ms: check wiring, slave power, and "
                    "that this NIC is really the one the chain is "
                    "attached to",
                    iface, scanTimeoutMs);
            fm.close();
            return 1;
        }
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
        if (scanOnly) {
            /* table on stderr, fleet text on stdout so
               `tplc-ec-pump --scan > fleet.txt` just works       */
            TETHER_LOGI(TAG,
                "scan result: {} slave(s) — {} coupler(s), {} "
                "module(s); each row below shows the identity the "
                "slave reported and the catalog part it resolves to",
                found.size(), sr.couplers, sr.modules);
            for (size_t i = 0; i < found.size(); ++i) {
                const auto& s = found[i];
                const auto& id = ss[i];
                const char* part = "?";
                char unk[80];
                if (d::fleetIsCouplerProduct(id.product)) {
                    part = "EK1100 (coupler)";
                } else if (const auto* t =
                           d::fleetModuleForProduct(id.product)) {
                    part = t->name;
                } else {
                    std::snprintf(unk, sizeof unk,
                        "UNKNOWN vendor=0x%08X product=0x%08X",
                        id.vendor, id.product);
                    part = unk;
                }
                TETHER_LOGI(TAG,
                    "  {:>2}  vendor=0x{:08X} product=0x{:08X} "
                    "rev=0x{:08X} serial={}  {}",
                    i, id.vendor, id.product,
                    s.revision_number.value_or(0),
                    s.serial_number.value_or(0), part);
            }
            if (!fleetOut.empty()) {
                if (FILE* f = std::fopen(fleetOut.c_str(), "wb")) {
                    std::fwrite(sr.text.data(), 1, sr.text.size(), f);
                    std::fclose(f);
                    TETHER_LOGI(TAG,
                        "fleet description written to {} — pass it to "
                        "future runs as --fleet {} to skip "
                        "rediscovery",
                        fleetOut, fleetOut);
                } else {
                    TETHER_LOGE(TAG,
                        "cannot write fleet description to {} — check "
                        "the path exists and is writable",
                        fleetOut);
                }
            } else {
                std::fputs(sr.text.c_str(), stdout);
                std::fflush(stdout);
            }
            /* publish the same artifacts the pump path does — a scan
               alone feeds the IDE's bus tree + pdo endpoint checks   */
            {
                const auto scanInfos =
                    d::fleetInfosFromText(sr.text);
                writeFileAtomic(
                    std::filesystem::path(simdir) / ".fleet",
                    reinterpret_cast<const uint8_t*>(sr.text.data()),
                    sr.text.size());
                writeTopologyArtifact(simdir,
                                      topoSlaves(scanInfos, found));
                if (!scanInfos.empty())
                    writeBusCatalogArtifact(simdir, scanInfos);
            }
            for (const auto& u : sr.unknown)
                TETHER_LOGW(TAG,
                    "slave vendor=0x{:08X} product=0x{:08X} is not in "
                    "the Beckhoff catalog — its PDO layout is unknown, "
                    "so it cannot be mapped; extend the catalog in "
                    "Tether's BeckhoffFleet or it stays unusable",
                    u.vendor, u.product);
            fm.close();
            return sr.unknown.empty() ? 0 : 1;
        }
        if (!sr.unknown.empty()) {
            for (const auto& u : sr.unknown)
                TETHER_LOGE(TAG,
                    "--fleet auto: slave vendor=0x{:08X} "
                    "product=0x{:08X} is not in the Beckhoff catalog "
                    "— without a catalog entry its PDO byte layout is "
                    "unknown and the pump cannot map its process data",
                    u.vendor, u.product);
            TETHER_LOGE(TAG,
                "refusing to pump a partially-unknown fleet: extend "
                "the catalog in Tether's BeckhoffFleet for the "
                "terminal(s) above, or write a --fleet FILE that "
                "describes only the slaves you actually need");
            fm.close();
            return 1;
        }
        std::string ferr;
        infos = d::fleetInfosFromText(sr.text, &ferr);
        if (infos.empty()) {
            TETHER_LOGE(TAG,
                "the just-scanned fleet description failed to parse "
                "back — this is a pump-internal inconsistency, please "
                "report it: {}",
                ferr);
            fm.close();
            return 1;
        }
        TETHER_LOGI(TAG,
            "autodiscovered {} slave(s) ({} coupler(s), {} module(s)) "
            "— every node resolved to a catalog part, so no fleet "
            "file is needed; the resolved description is published "
            "to <simdir>/.fleet for reuse and inspection",
            found.size(), sr.couplers, sr.modules);
    } else if (fleetPath.empty()) {
        infos = tether::ethercat::beckhoff::fleetInfos();
    } else {
        std::string ferr;
        infos = tether::ethercat::beckhoff::detail::fleetInfosFromFile(
            fleetPath, &ferr);
        if (infos.empty()) {
            TETHER_LOGE(TAG,
                "cannot use fleet file '{}': {} — the file is a "
                "line-based list of catalog part names (EK1100, "
                "EL1004, …) in physical chain order, e.g. as written "
                "by a previous scan",
                fleetPath, ferr);
            return 1;
        }
    }

    std::vector<EtherCAT::DiscoveredSlave> discovered;
    const int n = fm.bringUp(infos, &discovered);
    if (n < 0 || static_cast<size_t>(n) != infos.size()) {
        TETHER_LOGE(TAG,
            "bring-up failed: {} of {} slave(s) reached a usable "
            "state — the fleet-master log above shows which "
            "transition (mailbox config, PRE_OP, SAFEOP, OP) failed "
            "and why; most often this is a wiring/power issue on one "
            "terminal or a slave rejecting the mailbox configuration",
            n, infos.size());
        return 1;
    }
    /* Identity check: the fleet description (--fleet auto/FILE or the
       built-in default) must agree with the physical slaves on vendor
       and product, because the PDO byte layouts this pump publishes
       are per product type — a mismatch would wire process data into
       the wrong bytes.  Revision is reported but NOT enforced: real
       Beckhoff hardware ships in many revisions whose cataloged PDO
       layouts are backward compatible (the old kRevision equality
       check only ever passed for the emulated slave chain).        */
    TETHER_LOGI(TAG,
        "identity check — comparing the fleet description against "
        "what the slaves actually report, because PDO byte layouts "
        "are per product type: a wrong part at any position would "
        "wire process data into the wrong bytes");
    int identityFails = 0;
    for (size_t i = 0; i < discovered.size() && i < infos.size(); ++i) {
        const auto& d = discovered[i];
        const auto& inf = infos[i];
        const uint32_t gotV = d.vendor_id.value_or(0);
        const uint32_t gotP = d.product_code.value_or(0);
        const uint32_t gotR = d.revision_number.value_or(0);
        const bool vOk = d.vendor_id && *d.vendor_id == inf.vendorId;
        const bool pOk = d.product_code && *d.product_code == inf.productCode;
        TETHER_LOGI(TAG,
            "  slave {}: expect {} vendor=0x{:08X} product=0x{:08X} — "
            "found vendor=0x{:08X} product=0x{:08X} rev=0x{:08X}  {}",
            i, inf.name, inf.vendorId, inf.productCode,
            gotV, gotP, gotR, (vOk && pOk) ? "OK" : "MISMATCH");
        if (!vOk)
            TETHER_LOGE(TAG,
                "    vendor differs: expected 0x{:08X} ({}), the bus "
                "has 0x{:08X} — {}",
                inf.vendorId,
                inf.vendorId == beckhoff_ids::kVendor ? "Beckhoff"
                                                      : "fleet file",
                gotV,
                gotV == beckhoff_ids::kVendor
                    ? "the slave IS Beckhoff, so the fleet file lists "
                      "the wrong device at this position"
                    : "a non-Beckhoff (or unexpected) slave sits at "
                      "this position");
        if (!pOk)
            TETHER_LOGE(TAG,
                "    product differs: expected 0x{:08X} ({}), the bus "
                "has 0x{:08X} — the terminal at this position is a "
                "different type than the fleet description assumes",
                inf.productCode, inf.name, gotP);
        if (gotR != beckhoff_ids::kRevision)
            TETHER_LOGI(TAG,
                "    note: revision 0x{:08X} differs from the emulator "
                "reference 0x{:08X} — informational only, hardware "
                "revisions are backward compatible for the cataloged "
                "PDO layouts",
                gotR, beckhoff_ids::kRevision);
        if (!vOk || !pOk) ++identityFails;
    }
    if (identityFails) {
        TETHER_LOGE(TAG,
            "{} identity check(s) failed — the fleet description must "
            "match the physical slaves exactly, because PDO byte "
            "layouts are per product type and a mismatch would wire "
            "process data to the wrong bytes. "
            "fix: re-scan the bus (tplc scan or the IDE scan button) "
            "to regenerate <simdir>/.fleet from the hardware as-is, "
            "or edit the fleet file to match what is actually "
            "connected",
            identityFails);
        return 1;
    }
    TETHER_LOGI(TAG,
        "{} slave(s) in OP — the fleet is operational; publishing "
        "TxPDO images to <key>.tx files and feeding <key>.rx files "
        "to the slaves at {} Hz",
        n, hz);

    // PDO entry map for every I/O module (couplers carry no process data).
    std::vector<PdoLink> links;
    for (const auto& inf : infos) {
        if (inf.isCoupler) continue;
        for (bool tx : {true, false}) {
            const uint16_t size = tx ? inf.txSize : inf.rxSize;
            if (!size) continue;
            const int e = fm.findEntry(
                static_cast<uint16_t>(inf.chainIndex), tx);
            if (e < 0) {
                TETHER_LOGE(TAG,
                    "no {} PDO entry for {} — the slave accepted "
                    "bring-up but did not expose the process-data "
                    "entry the catalog says it must have; this usually "
                    "means a catalog/PDO-layout mismatch, please "
                    "report it",
                    tx ? "Tx" : "Rx", inf.key);
                return 1;
            }
            links.push_back({inf.key, tx, e, size});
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
        const std::string ftext = d::fleetTextFromInfos(infos);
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

    // Entry lookup is resolved lazily inside each readFn so a stale
    // index can never dereference a reallocated mapping.
    auto entryBytes = [&](uint16_t chainIndex, bool txpdo,
                          uint16_t off, void* dst, size_t len) {
        const int e = fm.findEntry(chainIndex, txpdo);
        if (e < 0) return;
        const auto* ent = fm.pdo().mapping().get_entry(e);
        if (!ent || off + len > ent->data_size) return;
        std::memcpy(dst, ent->storage + off, len);
    };

    uint8_t nodeIdx = 0;
    for (const auto& inf : infos) {
        ++nodeIdx;
        if (inf.isCoupler) continue;
        const uint16_t ci = static_cast<uint16_t>(inf.chainIndex);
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
    auto next = std::chrono::steady_clock::now();
    while (!g_stop && std::chrono::steady_clock::now() < deadline) {
        // RxPDO (master->slave): file -> entry storage.
        for (const auto& l : links) {
            if (l.txpdo) continue;
            auto* e = fm.pdo().mapping().get_entry_mut(l.entry);
            if (!e || e->data_size != l.size) continue;
            readFile(std::filesystem::path(simdir) /
                         (l.key + ".rx"),
                     e->storage, e->data_size);
        }
        if (!fm.exchange()) {
            ++g_errors;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        // TxPDO (slave->master): entry storage -> file.
        for (const auto& l : links) {
            if (!l.txpdo) continue;
            const auto* e = fm.pdo().mapping().get_entry(l.entry);
            if (!e || e->data_size != l.size) continue;
            writeFileAtomic(std::filesystem::path(simdir) /
                                (l.key + ".tx"),
                            e->storage, e->data_size);
        }
        g_cycles.store(cyclesDone + 1);
        ++cyclesDone;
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
