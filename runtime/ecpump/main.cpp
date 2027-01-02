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
#include <functional>
#include <memory>
#include <mutex>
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

/* ---- VoE mailbox transport ---------------------------------------------- */

/* PumpVoeTransport — vendor-specific mailbox (VoE, MbxHeader type
   nibble 0x0F) over the master's register R/W.  Mailbox frames are
   APWR/APRD to the SM data areas with a 6-byte MbxHeader {u16 len,
   u16 addr, u8 prio, u8 type|cnt}; the VoE PDU payload is
   {u32 vendorId, u16 vendorType, u8 flags, u8 reserved} + opaque
   vendor data.  SM0 status @0x0805 gates writes (mailbox-out not
   full), SM1 @0x080D gates reads (mailbox-in full); an AL_STATUS
   read nudges the slave's PDI like SDOMailboxIO does. */
class PumpVoeTransport {
public:
    explicit PumpVoeTransport(EtherCAT::Master& m) : m_(m) {}

    /* One VoE request/response round-trip.  req/res are the opaque
       payloads AFTER the 8-byte VoE header — this transport builds
       and strips the header itself.  Returns 0 on a well-formed reply
       whose vendorType echoes the request, else a stage code:
       1=no mailbox SMs, 2=frame too big, 3=SM0 busy, 4=write failed,
       5=SM1 timeout, 6=bad reply. */
    uint32_t transact(uint16_t slavePos, uint32_t vendorId, uint16_t vtype,
                      const uint8_t* req, size_t reqLen,
                      uint8_t* res, size_t resCap, size_t* resLen,
                      uint32_t timeoutMs = 2000, size_t smBytes = 128) {
        EtherCAT::SlaveAddress addr(slavePos);
        /* SM0/SM1 physical addresses come from the ESC sync-manager
           registers — the bring-up path programs them from SII, so
           hardcoding 0x1000/0x1080 would break on slaves with other
           layouts.  The SM length field is not reliable on all ESC
           images, so the caller passes the SII mailbox size as the
           capacity hint instead. */
        uint8_t sm0[2] = {}, sm1[2] = {};
        if (!m_.readRegister(addr, 0x0800, sm0, sizeof sm0, 200) ||
            !m_.readRegister(addr, 0x0808, sm1, sizeof sm1, 200))
            return 6;
        const uint16_t wrAddr = uint16_t(sm0[0]) | (uint16_t(sm0[1]) << 8);
        const uint16_t rdAddr = uint16_t(sm1[0]) | (uint16_t(sm1[1]) << 8);
        if (wrAddr == 0 || rdAddr == 0) return 1;   /* no mailbox SMs */
        if (smBytes < 32) return 1;
        /* MbxHeader(6) + VoE header(8) leave smBytes-14 for vendor data;
           the staged params cap at kMaxPayload anyway. */
        if (reqLen + 14 > smBytes || reqLen > kMaxPayload) return 2;
        if (!waitSm(addr, 0x0805, false, timeoutMs)) return 3;
        const uint8_t c = uint8_t(mbxCnt_++ & 7);
        uint8_t buf[288];
        const uint16_t pduLen = uint16_t(8 + reqLen);
        const uint16_t ml = pduLen;   /* MbxHeader len = PDU length */
        buf[0] = uint8_t(ml); buf[1] = uint8_t(ml >> 8);
        buf[2] = 0x00; buf[3] = 0x10; /* addr 0x1000 */
        buf[4] = 0;
        buf[5] = uint8_t(((c & 7) << 4) | 0x0F);
        /* VoE header (LE, matches slave-side memcpy layout) */
        buf[6]  = uint8_t(vendorId);
        buf[7]  = uint8_t(vendorId >> 8);
        buf[8]  = uint8_t(vendorId >> 16);
        buf[9]  = uint8_t(vendorId >> 24);
        buf[10] = uint8_t(vtype);
        buf[11] = uint8_t(vtype >> 8);
        buf[12] = 0;                  /* flags */
        buf[13] = 0;                  /* reserved */
        if (reqLen) std::memcpy(buf + 14, req, reqLen);
        if (!m_.writeRegister(addr, wrAddr, buf,
                              uint16_t(6 + pduLen), 500))
            return 4;
        /* SM1 read: poll for mailbox-in full, then read the full SM
           (the slave clears SM1-full only for reads fully contained
           in the SM range). */
        if (!waitSm(addr, 0x080D, true, timeoutMs)) return 5;
        uint8_t rb[288];
        const uint16_t rdLen = uint16_t(std::min<size_t>(smBytes, sizeof rb));
        if (!m_.readRegister(addr, rdAddr, rb, rdLen,
                             timeoutMs ? timeoutMs : 1000))
            return 6;
        if ((rb[5] & 0x0F) != 0x0F) return 6;
        const size_t pay = std::min<size_t>(
            size_t(uint16_t(rb[0]) | (uint16_t(rb[1]) << 8)),
            size_t(rdLen) - 6);
        if (pay < 8) return 6;        /* need at least the VoE header */
        const uint8_t* p = rb + 6;
        /* VoE header: vendorId u32 @0, vendorType u16 @4, flags @6,
           reserved @7 — payload follows at +8 */
        if ((uint16_t(p[4]) | (uint16_t(p[5]) << 8)) != vtype)
            return 6;                 /* vendorType echo mismatch */
        const size_t n = std::min(pay - 8, resCap);
        if (n) std::memcpy(res, p + 8, n);
        *resLen = n;
        return 0;
    }

    static constexpr size_t kMaxPayload = 114; /* 128 - 6 - 8 */

private:
    /* poll an SM status register until the mailbox-full bit reaches
       the wanted state; wantFull=true waits for SM1 full (read side),
       false waits for SM0 drained (write side). */
    bool waitSm(EtherCAT::SlaveAddress addr, uint16_t smStatusAddr,
                bool wantFull, uint32_t timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMs);
        for (;;) {
            uint16_t al = 0;
            m_.readRegister(addr, 0x0130, al, 100);   /* PDI nudge */
            uint8_t st = 0;
            if (m_.readRegister(addr, smStatusAddr, st, 100) &&
                ((st & 0x08) != 0) == wantFull)
                return true;
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(
                std::chrono::milliseconds(5));
        }
    }

    EtherCAT::Master& m_;
    uint8_t mbxCnt_ = 0;
};

/* ec.voe.slave accepts the chain index (0..N-1) or a real station
   address (Slave::adp()) — same contract as ec.coediag.slave. */
uint32_t voeChainIndex(EtherCAT::Master& m, uint16_t sel) {
    const uint16_t n = m.getDiscoveredSlaveCount();
    if (sel < n) return sel;
    for (uint16_t i = 0; i < n; ++i)
        if (m.slave(i).adp() == sel) return i;
    return n;   /* out of range — callers treat as no slave */
}

/* ---- EoE mailbox transport ---------------------------------------------- */

/* Poll an SM status register until the mailbox-full bit reaches the
   wanted state; wantFull=true waits for SM1 full (read side), false
   waits for SM0 drained (write side). */
static bool eoeWaitSm(EtherCAT::Master& m, EtherCAT::SlaveAddress addr,
                      uint16_t smStatusAddr, bool wantFull,
                      uint32_t timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeoutMs);
    for (;;) {
        uint16_t al = 0;
        m.readRegister(addr, 0x0130, al, 100);   /* PDI nudge */
        uint8_t st = 0;
        if (m.readRegister(addr, smStatusAddr, st, 100) &&
            ((st & 0x08) != 0) == wantFull)
            return true;
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }
}

/* PumpEoeTransport — Ethernet-over-EtherCAT (MbxHeader type nibble
   0x02) over the master's register R/W.  Wire format follows
   ETG.1000.6/SOEM: a 4-byte EoE header (frameinfo1 u16 =
   type[3:0]|port[7:4]|lastFrag bit8|timeAppend bit9|timeRequest
   bit10; frameinfo2 u16 = fragNo[5:0]|offset32[11:6]|frameNo[15:12])
   followed by service params or Ethernet-frame fragment data.
   Service types (SET_IP=2/3, SET_FILTER=4/5, GET_IP=6/7,
   GET_FILTER=8/9) are request/response; FRAGMENT_DATA=0 is
   fire-and-forget in both directions. */
class PumpEoeTransport {
public:
    explicit PumpEoeTransport(EtherCAT::Master& m) : m_(m) {}

    static constexpr uint8_t kMbxType = 0x02;
    static constexpr uint8_t kFragData = 0x00;
    /* service request types this tranche exposes */
    static constexpr uint8_t kSetIpReq   = 0x02;
    static constexpr uint8_t kSetFiltReq = 0x04;
    static constexpr uint8_t kGetIpReq   = 0x06;
    static constexpr uint8_t kGetFiltReq = 0x08;
    static constexpr size_t kMaxFrame = 1518;

    /* SM0/SM1 physical addresses from the ESC sync-manager registers;
       returns false (stage 1) when the slave has no mailbox SMs. */
    bool smGeometry(EtherCAT::SlaveAddress addr, uint16_t& wrAddr,
                    uint16_t& rdAddr, uint32_t timeoutMs) {
        uint8_t sm0[2] = {}, sm1[2] = {};
        if (!m_.readRegister(addr, 0x0800, sm0, sizeof sm0, timeoutMs) ||
            !m_.readRegister(addr, 0x0808, sm1, sizeof sm1, timeoutMs))
            return false;
        wrAddr = uint16_t(sm0[0]) | (uint16_t(sm0[1]) << 8);
        rdAddr = uint16_t(sm1[0]) | (uint16_t(sm1[1]) << 8);
        return wrAddr != 0 && rdAddr != 0;
    }

    /* Write one MbxHeader+payload frame to SM0, waiting for SM0 to
       drain first.  Returns stage code (0 ok). */
    uint32_t writeSm0(EtherCAT::SlaveAddress addr, uint16_t wrAddr,
                      const uint8_t* frame, uint16_t frameLen,
                      uint32_t timeoutMs) {
        if (!eoeWaitSm(m_, addr, 0x0805, false, timeoutMs)) return 3;
        if (!m_.writeRegister(addr, wrAddr, frame, frameLen, 500))
            return 4;
        return 0;
    }

    /* Read one SM1 frame when full; returns false on timeout/bus
       error.  `out` receives the raw SM contents; caller parses the
       MbxHeader. */
    bool readSm1(EtherCAT::SlaveAddress addr, uint16_t rdAddr,
                 size_t smBytes, uint32_t timeoutMs,
                 std::vector<uint8_t>& out) {
        if (!eoeWaitSm(m_, addr, 0x080D, true, timeoutMs)) return false;
        out.assign(smBytes, 0);
        if (!m_.readRegister(addr, rdAddr, out.data(),
                             uint16_t(smBytes),
                             timeoutMs ? timeoutMs : 1000))
            return false;
        return true;
    }

    /* Service transact: cmd is a request type (2/4/6/8); `payload`
       follows the 4-byte EoE header in the request.  On success
       `res` receives the response bytes AFTER the 4-byte EoE header
       (i.e. starting at the u16 result / param flags), `sres`
       receives the u16 result code, and the reply's frameinfo1 type
       is sanity-checked against cmd+1. */
    uint32_t transact(uint16_t slavePos, uint8_t cmd, uint8_t port,
                      const uint8_t* payload, size_t payloadLen,
                      uint8_t* res, size_t resCap, size_t* resLen,
                      uint16_t* sres, uint32_t timeoutMs = 800,
                      size_t smBytes = 128) {
        EtherCAT::SlaveAddress addr(slavePos);
        uint16_t wrAddr = 0, rdAddr = 0;
        if (!smGeometry(addr, wrAddr, rdAddr, 200)) return 1;
        if (smBytes < 32) return 1;
        /* MbxHeader(6) + EoE header(4) + payload must fit SM0 */
        if (payloadLen + 10 > smBytes || payloadLen > 240) return 2;

        const uint8_t c = uint8_t(mbxCnt_++ & 7);
        std::vector<uint8_t> frame(6 + 4 + payloadLen);
        const uint16_t pduLen = uint16_t(4 + payloadLen);
        frame[0] = uint8_t(pduLen); frame[1] = uint8_t(pduLen >> 8);
        frame[2] = 0x00; frame[3] = 0x10; /* addr 0x1000 */
        frame[4] = 0;
        frame[5] = uint8_t(((c & 7) << 4) | kMbxType);
        eoeHeader(frame.data() + 6, cmd, port, true, 0, 0, 0);
        if (payloadLen)
            std::memcpy(frame.data() + 10, payload, payloadLen);

        uint32_t st = writeSm0(addr, wrAddr, frame.data(),
                               uint16_t(frame.size()), timeoutMs);
        if (st) return st;

        std::vector<uint8_t> rb;
        if (!readSm1(addr, rdAddr, smBytes, timeoutMs, rb)) return 5;
        if (rb.size() < 12) return 6;
        if ((rb[5] & 0x0F) != kMbxType) return 6;
        const size_t pdu = std::min<size_t>(
            size_t(uint16_t(rb[0]) | (uint16_t(rb[1]) << 8)),
            rb.size() - 6);
        if (pdu < 4) return 6;
        const uint8_t* p = rb.data() + 6;
        const uint16_t fi1 = uint16_t(p[0]) | (uint16_t(p[1]) << 8);
        const uint8_t rtype = uint8_t(fi1 & 0x0F);
        if (rtype != uint8_t(cmd + 1)) return 6;   /* response type */
        if (sres) *sres = uint16_t(p[2]) | (uint16_t(p[3]) << 8);
        const size_t n = std::min(pdu - 4, resCap);
        if (n) std::memcpy(res, p + 4, n);
        *resLen = n;
        return 0;
    }

    /* Master→slave frame TX: fragment `frame` into FRAGMENT_DATA
       PDUs (SOEM convention — non-final payloads are multiples of
       32, frag0's offset field carries the total-size hint) and
       write each to SM0.  Fire-and-forget: no SM1 reply is read.
       Returns stage code; `frags` receives the fragment count. */
    uint32_t sendFrame(uint16_t slavePos, const uint8_t* frame,
                       size_t frameLen, uint8_t port,
                       uint32_t* frags, uint32_t timeoutMs = 800,
                       size_t smBytes = 128) {
        EtherCAT::SlaveAddress addr(slavePos);
        uint16_t wrAddr = 0, rdAddr = 0;
        if (!smGeometry(addr, wrAddr, rdAddr, 200)) return 1;
        if (frameLen == 0 || frameLen > kMaxFrame) return 2;
        /* MbxHeader(6) + EoE header(4) leave smBytes-10 for payload */
        if (smBytes < 42) return 1;
        const size_t maxData = smBytes - 10;

        size_t off = 0;
        uint8_t fragNo = 0;
        uint32_t count = 0;
        for (;;) {
            const size_t remain = frameLen - off;
            const bool last = remain <= maxData;
            size_t pay;
            if (last) {
                pay = remain;
            } else {
                pay = (maxData >> 5) << 5;   /* 32-byte quantum */
            }
            const uint16_t total32 =
                uint16_t((frameLen + 31) >> 5);
            const uint16_t off32 =
                fragNo == 0 ? total32 : uint16_t(off >> 5);

            const uint8_t c = uint8_t(mbxCnt_++ & 7);
            std::vector<uint8_t> f(10 + pay);
            const uint16_t pduLen = uint16_t(4 + pay);
            f[0] = uint8_t(pduLen); f[1] = uint8_t(pduLen >> 8);
            f[2] = 0x00; f[3] = 0x10;
            f[4] = 0;
            f[5] = uint8_t(((c & 7) << 4) | kMbxType);
            eoeHeader(f.data() + 6, kFragData, port, last,
                      fragNo, off32, uint8_t(txFrameNo_ & 0x0F));
            std::memcpy(f.data() + 10, frame + off, pay);

            uint32_t st = writeSm0(addr, wrAddr, f.data(),
                                   uint16_t(f.size()), timeoutMs);
            if (st) return st;
            ++count;
            off += pay;
            ++fragNo;
            if (last) break;
        }
        if (frags) *frags = count;
        txFrameNo_ = uint8_t((txFrameNo_ + 1) & 0x0F);
        return 0;
    }

    /* Single-shot SM1 poll for unsolicited slave→master fragments.
       Returns 1 when a fragment was consumed into `frag` (raw EoE
       PDU, header included), 0 when SM1 was empty, <0 stage code. */
    int pollFragment(uint16_t slavePos, uint32_t timeoutMs,
                     size_t smBytes, std::vector<uint8_t>& frag) {
        EtherCAT::SlaveAddress addr(slavePos);
        uint16_t wrAddr = 0, rdAddr = 0;
        if (!smGeometry(addr, wrAddr, rdAddr, 200)) return -1;
        std::vector<uint8_t> rb;
        /* short poll — unsolicited data may not be there yet */
        if (!eoeWaitSm(m_, addr, 0x080D, true,
                       timeoutMs ? timeoutMs : 50))
            return 0;
        rb.assign(smBytes, 0);
        if (!m_.readRegister(addr, rdAddr, rb.data(),
                             uint16_t(smBytes), 500))
            return -6;
        if (rb.size() < 10) return -6;
        if ((rb[5] & 0x0F) != kMbxType) return -6;
        const size_t pdu = std::min<size_t>(
            size_t(uint16_t(rb[0]) | (uint16_t(rb[1]) << 8)),
            rb.size() - 6);
        if (pdu < 4 || pdu > rb.size() - 6) return -6;
        frag.assign(rb.begin() + 6, rb.begin() + 6 + pdu);
        return 1;
    }

private:
    /* frameinfo1/frameinfo2 LE header (ETG.1000.6). */
    static void eoeHeader(uint8_t* p, uint8_t type, uint8_t port,
                          bool lastFragment, uint8_t fragNo,
                          uint16_t frameOffset32, uint8_t frameNo) {
        const uint16_t fi1 = uint16_t(type & 0x0F) |
            (uint16_t((port & 0x0F) << 4)) |
            (lastFragment ? 0x0100 : 0);
        const uint16_t fi2 = uint16_t(fragNo & 0x3F) |
            (uint16_t((frameOffset32 & 0x3F) << 6)) |
            (uint16_t((frameNo & 0x0F) << 12));
        p[0] = uint8_t(fi1);       p[1] = uint8_t(fi1 >> 8);
        p[2] = uint8_t(fi2);       p[3] = uint8_t(fi2 >> 8);
    }

    EtherCAT::Master& m_;
    uint8_t mbxCnt_ = 0;
    uint8_t txFrameNo_ = 0;
};

/* ---- AoE mailbox transport ---------------------------------------------- */

/* PumpAoeTransport — AoE (ADS commands inside AMS headers, mailbox
   MbxHeader type nibble 0x01) over the master's register R/W.  The
   mailbox variant of AoE is connectionless: every AMS datagram is
   an independent request/response, so "connect/read/write/
   disconnect" maps to ordinary ADS service commands
   (READ_DEVICE_INFO=1, READ=2, WRITE=3, READ_STATE=4,
   WRITE_CONTROL=5, READ_WRITE=9) rather than a session handshake.
   The 32-byte AMS header is little-endian packed:
   target netId[6]+port u16, source netId[6]+port u16, cmdId u16,
   stateFlags u16, cbData u32, errorCode u32, invokeId u32. */
class PumpAoeTransport {
public:
    explicit PumpAoeTransport(EtherCAT::Master& m) : m_(m) {}

    static constexpr uint8_t kMbxType = 0x01;
    /* ADS service command ids (carried in AMS cmdId) */
    static constexpr uint16_t kReadDeviceInfo = 0x0001;
    static constexpr uint16_t kRead            = 0x0002;
    static constexpr uint16_t kWrite           = 0x0003;
    static constexpr uint16_t kReadState       = 0x0004;
    static constexpr uint16_t kWriteControl    = 0x0005;
    static constexpr uint16_t kReadWrite       = 0x0009;
    static constexpr size_t   kMaxPayload = 88; /* 128 - 6 - 32 - margin */

    /* One AMS request/response exchange.  `req`/`reqLen` is the ADS
       command body (follows the 32-byte AMS header); on success
       `res` receives the response body (after the AMS header),
       `amsErr` the AMS header errorCode, `invoke` the invokeId used.
       Stage codes: 0 ok, 1=no mailbox SMs/oversize, 2=SM0 busy,
       3=write failed, 4=SM1 timeout, 5=bad reply, 6=AMS error. */
    uint32_t transact(uint16_t slavePos, uint16_t cmd,
                      const uint8_t* req, size_t reqLen,
                      uint8_t* res, size_t resCap, size_t* resLen,
                      uint32_t* amsErr, uint32_t* invoke,
                      uint32_t timeoutMs = 800, size_t smBytes = 128) {
        EtherCAT::SlaveAddress addr(slavePos);
        uint8_t sm0[2] = {}, sm1[2] = {};
        if (!m_.readRegister(addr, 0x0800, sm0, sizeof sm0, 200) ||
            !m_.readRegister(addr, 0x0808, sm1, sizeof sm1, 200))
            return 5;
        const uint16_t wrAddr = uint16_t(sm0[0]) | (uint16_t(sm0[1]) << 8);
        const uint16_t rdAddr = uint16_t(sm1[0]) | (uint16_t(sm1[1]) << 8);
        if (wrAddr == 0 || rdAddr == 0) return 1;
        if (smBytes < 64 || reqLen + 38 > smBytes ||
            reqLen > kMaxPayload) return 1;
        if (!waitSm(addr, 0x0805, false, timeoutMs)) return 2;

        const uint8_t c = uint8_t(mbxCnt_++ & 7);
        const uint32_t inv = ++invokeId_;
        std::vector<uint8_t> f(6 + 32 + reqLen);
        const uint16_t pduLen = uint16_t(32 + reqLen);
        f[0] = uint8_t(pduLen); f[1] = uint8_t(pduLen >> 8);
        f[2] = 0x00; f[3] = 0x10;              /* addr 0x1000 */
        f[4] = 0;
        f[5] = uint8_t(((c & 7) << 4) | kMbxType);
        uint8_t* a = f.data() + 6;
        /* target: any netId, port 851 (TwinCAT AMS port; the slave
           accepts port 0 or its configured port) */
        std::memset(a, 0, 6);
        a[6] = 0x53; a[7] = 0x03;              /* port 851 LE */
        /* source: pump identity {192,168,1,200,1,1} port 851 */
        a[8] = 192; a[9] = 168; a[10] = 1; a[11] = 200; a[12] = 1; a[13] = 1;
        a[14] = 0x53; a[15] = 0x03;
        a[16] = uint8_t(cmd); a[17] = uint8_t(cmd >> 8);
        a[18] = 0; a[19] = 0;                  /* stateFlags */
        const uint32_t cb = uint32_t(reqLen);
        a[20] = uint8_t(cb); a[21] = uint8_t(cb >> 8);
        a[22] = uint8_t(cb >> 16); a[23] = uint8_t(cb >> 24);
        std::memset(a + 24, 0, 8);             /* errorCode + invokeId */
        a[28] = uint8_t(inv); a[29] = uint8_t(inv >> 8);
        a[30] = uint8_t(inv >> 16); a[31] = uint8_t(inv >> 24);
        if (reqLen) std::memcpy(a + 32, req, reqLen);

        if (!m_.writeRegister(addr, wrAddr, f.data(),
                              uint16_t(f.size()), 500))
            return 3;
        if (!waitSm(addr, 0x080D, true, timeoutMs)) return 4;

        std::vector<uint8_t> rb(smBytes, 0);
        if (!m_.readRegister(addr, rdAddr, rb.data(),
                             uint16_t(smBytes), 500))
            return 5;
        if (rb.size() < 38) return 5;
        if ((rb[5] & 0x0F) != kMbxType) return 5;
        const size_t pdu = std::min<size_t>(
            size_t(uint16_t(rb[0]) | (uint16_t(rb[1]) << 8)),
            rb.size() - 6);
        if (pdu < 32) return 5;
        const uint8_t* p = rb.data() + 6;
        /* response: cmdId echo + AMS errorCode @24 */
        const uint16_t rcmd = uint16_t(p[16]) | (uint16_t(p[17]) << 8);
        if (rcmd != cmd) return 5;
        uint32_t ae = uint32_t(p[24]) | (uint32_t(p[25]) << 8) |
                      (uint32_t(p[26]) << 16) | (uint32_t(p[27]) << 24);
        if (amsErr) *amsErr = ae;
        if (invoke) *invoke = inv;
        const size_t n = std::min(pdu - 32, resCap);
        if (n) std::memcpy(res, p + 32, n);
        *resLen = n;
        return ae ? 6 : 0;
    }

private:
    bool waitSm(EtherCAT::SlaveAddress addr, uint16_t smStatusAddr,
                bool wantFull, uint32_t timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMs);
        for (;;) {
            uint16_t al = 0;
            m_.readRegister(addr, 0x0130, al, 100);
            uint8_t st = 0;
            if (m_.readRegister(addr, smStatusAddr, st, 100) &&
                ((st & 0x08) != 0) == wantFull)
                return true;
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(
                std::chrono::milliseconds(5));
        }
    }

    EtherCAT::Master& m_;
    uint8_t mbxCnt_ = 0;
    uint32_t invokeId_ = 0;
};

/* ec.aoe.slave accepts the chain index (0..N-1) or a real station
   address — same contract as ec.voe.slave. */
uint32_t aoeChainIndex(EtherCAT::Master& m, uint16_t sel) {
    return voeChainIndex(m, sel);
}

/* ec.eoe.slave accepts the chain index (0..N-1) or a real station
   address — same contract as ec.voe.slave. */
uint32_t eoeChainIndex(EtherCAT::Master& m, uint16_t sel) {
    return voeChainIndex(m, sel);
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

struct PendingParam {
    ParamEntry param;
    SchemaRef  ref;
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

    /* ---- ec.voe.* — vendor-specific mailbox transact ---------------
       One blocking request/response per ec.voe.op write: the pump
       wraps the staged payload in the 8-byte VoE header (vendorId
       from the discovered slave, vendorType from ec.voe.vtype),
       sends it as a MbxHeader type-0x0F frame to SM0, and reads the
       SM1 reply.  ec.voe.res returns the response payload after the
       VoE header.  The exchange runs on the IO session thread —
       mailbox round-trips are register R/W, not cyclic FMMU traffic. */
    struct VoeSt {
        std::mutex mu;
        uint16_t   slave = 0;
        uint16_t   vtype = 0;
        std::vector<uint8_t> up;              /* staged request   */
        std::vector<uint8_t> down;            /* last response    */
        uint8_t    op = 0, result = 0;
        uint32_t   code = 0, xfer = 0;
        char       info[64] = {};
    };
    VoeSt voeSt;
    std::unique_ptr<PumpVoeTransport> voeTransport;
    /* the op writeFn is stored in the param table and invoked on the
       IO session thread long after this scope exits — the exchange
       callable must live at function scope too (a block-local lambda
       would dangle). */
    std::function<bool(std::vector<uint8_t>&, uint32_t&)> voeExchange;
    std::vector<PendingParam> pendingParams;
    uint8_t voeParamIdx = 0;
    auto addEcParam = [&](const char* name, const char* group,
                          const char* desc, ValueType vt,
                          ReadFn rd, WriteFn wr,
                          VarReadFn vr = nullptr,
                          uint16_t maxSz = 0,
                          VarWriteFn vw = nullptr) {
        PendingParam e;
        e.param.id = nextId++;
        e.param.name = name;
        e.param.description = desc;
        e.param.group = group;
        e.param.valueType = vt;
        e.param.readFn = rd;
        e.param.writeFn = wr;
        e.param.varReadFn = vr;
        e.param.varWriteFn = vw;
        e.param.maxValueSize = maxSz;
        /* variable-length Binary params carry no schema — an empty
           SchemaRef key makes the session skip catalog validation. */
        if (vt != ValueType::Binary)
            e.ref = ioSchemas.addScalar(0xFE, 5, voeParamIdx, vt, name);
        ++voeParamIdx;
        pendingParams.push_back(std::move(e));
    };

    if (ioPort != 0) {
        voeTransport = std::make_unique<PumpVoeTransport>(fm.master());

        /* runs the blocking mailbox round-trip; caller must NOT hold
           voeSt.mu (the exchange can take seconds on a dead slave) */
        voeExchange = [&](std::vector<uint8_t>& resp,
                          uint32_t& errCode) -> bool {
            uint16_t sel = 0, vtype = 0;
            std::vector<uint8_t> req;
            {
                std::lock_guard<std::mutex> lk(voeSt.mu);
                sel = voeSt.slave; vtype = voeSt.vtype;
                req = voeSt.up;
            }
            errCode = 0;
            const uint32_t idx = voeChainIndex(fm.master(), sel);
            if (idx >= fm.master().getDiscoveredSlaveCount() ||
                !voeTransport) {
                errCode = 0xFF01;
                return false;
            }
            if (req.size() > PumpVoeTransport::kMaxPayload) {
                errCode = 0x100E;   /* too big */
                return false;
            }
            /* vendorId: the slave's discovered vendor, 0 = wildcard
               (the slave-side VoEHandler accepts either). */
            uint32_t vendorId = 0;
            if (idx < discovered.size() && discovered[idx].vendor_id)
                vendorId = *discovered[idx].vendor_id;
            uint8_t buf[PumpVoeTransport::kMaxPayload];
            size_t rlen = 0;
            /* mailbox capacity from the slave's SII config (std_rx is
               the M->S SM0, std_tx the S->M SM1); 128 is the common
               Beckhoff default when SII data is absent. */
            size_t smBytes = 128;
            if (idx < discovered.size() && discovered[idx].mailbox_config) {
                const auto& mc = *discovered[idx].mailbox_config;
                const size_t rx = mc.std_rx_size, tx = mc.std_tx_size;
                if (rx && tx) smBytes = std::min(rx, tx);
            }
            /* keep the whole exchange well under the IO client's
               2 s request timeout (two waitSm phases + register R/W);
               transact's stage code becomes ec.voe.code on failure */
            const uint32_t stage = voeTransport->transact(
                uint16_t(idx), vendorId, vtype,
                req.data(), req.size(),
                buf, sizeof buf, &rlen, 800, smBytes);
            if (stage != 0) {
                errCode = stage;
                return false;
            }
            resp.assign(buf, buf + rlen);
            return true;
        };

        addEcParam("ec.voe.slave", "ec.voe",
                   "VoE target slave (chain index or station address)",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.slave, 2);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(&voeSt.slave, src, 2);
                   });
        addEcParam("ec.voe.vtype", "ec.voe",
                   "VoE vendorType sub-code (e.g. 0x0001 echo, "
                   "0x0002 device info on the emulated fleet)",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.vtype, 2);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(&voeSt.vtype, src, 2);
                   });
        addEcParam("ec.voe.req", "ec.voe",
                   "VoE request payload after the 8-byte VoE header "
                   "(max 114 bytes)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       /* echo the staged request back for diagnostics */
                       const size_t n = voeSt.up.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, voeSt.up.data(), n);
                       return n;
                   }, PumpVoeTransport::kMaxPayload,
                   [&](const void* src, size_t len) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       const size_t n =
                           len > PumpVoeTransport::kMaxPayload
                               ? PumpVoeTransport::kMaxPayload : len;
                       voeSt.up.assign(
                           static_cast<const uint8_t*>(src),
                           static_cast<const uint8_t*>(src) + n);
                   });
        addEcParam("ec.voe.op", "ec.voe",
                   "Trigger VoE exchange: write 1 to run one "
                   "request/response (blocking)",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.op, 1);
                   },
                   [&](const void* src) {
                       uint8_t op = 0;
                       std::memcpy(&op, src, 1);
                       if (op != 1) return;
                       std::vector<uint8_t> resp;
                       uint32_t errCode = 0;
                       const bool ok = voeExchange(resp, errCode);
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       voeSt.op = op;
                       voeSt.result = ok ? 1 : 2;
                       voeSt.code = errCode;
                       voeSt.xfer = ok ? uint32_t(resp.size()) : 0;
                       if (ok) voeSt.down = std::move(resp);
                       std::memset(voeSt.info, 0,
                                   sizeof voeSt.info);
                       if (!ok)
                           std::snprintf(voeSt.info,
                               sizeof voeSt.info,
                               "VoE exchange failed (code %u)",
                               unsigned(errCode));
                   });
        addEcParam("ec.voe.result", "ec.voe",
                   "VoE result: 0=idle 1=ok 2=fail",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.result, 1);
                   }, nullptr);
        addEcParam("ec.voe.code", "ec.voe",
                   "VoE error code of the last exchange",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.code, 4);
                   }, nullptr);
        addEcParam("ec.voe.xfer", "ec.voe",
                   "Response payload bytes of the last exchange",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       std::memcpy(dst, &voeSt.xfer, 4);
                   }, nullptr);
        addEcParam("ec.voe.res", "ec.voe",
                   "VoE response payload after the 8-byte VoE header "
                   "(max 114 bytes)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       const size_t n = voeSt.down.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, voeSt.down.data(), n);
                       return n;
                   }, PumpVoeTransport::kMaxPayload, nullptr);
        addEcParam("ec.voe.info", "ec.voe",
                   "VoE error text (NUL-terminated)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(voeSt.mu);
                       const size_t n = strnlen(voeSt.info,
                                                sizeof voeSt.info);
                       if (n > maxLen) return 0;
                       std::memcpy(dst, voeSt.info, n);
                       return n;
                   }, 64, nullptr);
    }

    /* ---- ec.eoe.* — Ethernet-over-EtherCAT --------------------------
       Three ops on ec.eoe.op:
         1 = service transact — EoE header (type=ec.eoe.cmd, port=
             ec.eoe.port, LAST_FRAGMENT) + ec.eoe.req payload to SM0,
             SM1 reply parsed; ec.eoe.res = reply bytes after the
             4-byte EoE header, ec.eoe.sres = u16 result code.
         2 = TX frame — ec.eoe.frame fragmented into FRAGMENT_DATA
             PDUs (SOEM 32-byte-quantum convention) written to SM0,
             fire-and-forget.
         3 = RX poll — one-shot SM1 drain; unsolicited slave→master
             fragments are reassembled by frame number into
             ec.eoe.rxframe (ec.eoe.rxcount/rxlen/rxfail status).
       Same exchange-thread/blocking model as ec.voe.*. */
    struct EoeSt {
        std::mutex mu;
        uint16_t   slave = 0;
        uint8_t    cmd = 0, port = 0;
        std::vector<uint8_t> up;     /* service request payload  */
        std::vector<uint8_t> frame;  /* staged TX Ethernet frame */
        std::vector<uint8_t> down;   /* last service reply body  */
        uint8_t    op = 0, result = 0;
        uint32_t   code = 0, xfer = 0;
        uint16_t   sres = 0;
        char       info[64] = {};
        /* RX reassembly state (guarded by mu) */
        uint32_t   rxcount = 0, rxfail = 0, rxlen = 0;
        std::vector<uint8_t> rxframe;
        struct RxFrag { uint16_t off; std::vector<uint8_t> data; };
        std::map<uint16_t, std::vector<RxFrag>> rxfrags;
        uint16_t   rxSlave = 0xFFFF;
    };
    EoeSt eoeSt;
    std::unique_ptr<PumpEoeTransport> eoeTransport;
    std::function<bool(uint8_t, std::vector<uint8_t>&, uint32_t&)> eoeExchange;
    std::function<bool(std::vector<uint8_t>&, uint32_t&)> eoeTxFrame;
    std::function<uint8_t(std::vector<uint8_t>&, uint16_t&, uint32_t&)> eoeRxPoll;

    /* These helpers MUST live at function scope: the param writeFns
       and std::functions below capture them by reference and are
       invoked long after the `if (ioPort != 0)` block exits — a
       block-local lambda would dangle (same bug class as the VoE
       exchange lambda). */
    auto eoeSmBytes = [&](uint32_t idx) -> size_t {
        if (idx < discovered.size() && discovered[idx].mailbox_config) {
            const auto& mc = *discovered[idx].mailbox_config;
            const size_t rx = mc.std_rx_size, tx = mc.std_tx_size;
            if (rx && tx) return std::min(rx, tx);
        }
        return 128;
    };
    auto eoeIdx = [&](uint16_t& sel, uint32_t& err) -> int32_t {
        const uint32_t idx = eoeChainIndex(fm.master(), sel);
        if (idx >= fm.master().getDiscoveredSlaveCount() ||
            !eoeTransport) {
            err = 0xFF01;
            return -1;
        }
        return int32_t(idx);
    };
    /* Reassemble one fragment PDU into eoeSt.rxframe.  Caller holds
       eoeSt.mu. */
    auto eoeAbsorb = [&](const std::vector<uint8_t>& pdu,
                         uint16_t slavePos) {
        if (pdu.size() < 8) { ++eoeSt.rxfail; return; }
        const uint16_t fi1 = uint16_t(pdu[0]) | (uint16_t(pdu[1]) << 8);
        const uint16_t fi2 = uint16_t(pdu[2]) | (uint16_t(pdu[3]) << 8);
        if ((fi1 & 0x0F) != PumpEoeTransport::kFragData) {
            ++eoeSt.rxfail; return;
        }
        const bool last = (fi1 & 0x0100) != 0;
        const uint8_t fragNo = uint8_t(fi2 & 0x3F);
        const uint16_t frameNo = uint16_t((fi2 >> 12) & 0x0F);
        /* frag0's offset field is the total-size hint; its real
           offset is 0. */
        const uint16_t off32 = fragNo == 0 ? 0
            : uint16_t((fi2 >> 6) & 0x3F);
        const size_t off = size_t(off32) * 32;
        if (off + (pdu.size() - 4) > 2048) { ++eoeSt.rxfail; return; }
        if (eoeSt.rxSlave != slavePos) {
            eoeSt.rxfrags.clear();
            eoeSt.rxSlave = slavePos;
        }
        auto& slot = eoeSt.rxfrags[frameNo];
        if (slot.size() >= 64) { ++eoeSt.rxfail; return; }
        EoeSt::RxFrag rf;
        rf.off = uint16_t(off);
        rf.data.assign(pdu.begin() + 4, pdu.end());
        slot.push_back(std::move(rf));
        if (!last) return;
        /* last fragment: move the fragment list out BEFORE erasing
           the map slot — a reference into the map would dangle. */
        auto it = eoeSt.rxfrags.find(frameNo);
        std::vector<EoeSt::RxFrag> frags = std::move(it->second);
        eoeSt.rxfrags.erase(it);
        /* sort by offset and check contiguity */
        std::sort(frags.begin(), frags.end(),
                  [](const EoeSt::RxFrag& a, const EoeSt::RxFrag& b) {
                      return a.off < b.off;
                  });
        size_t expect = 0;
        bool gap = false;
        for (const auto& f : frags) {
            if (f.off != expect) { gap = true; break; }
            expect += f.data.size();
        }
        if (gap || expect == 0 || expect > PumpEoeTransport::kMaxFrame) {
            ++eoeSt.rxfail;
            return;
        }
        eoeSt.rxframe.clear();
        eoeSt.rxframe.reserve(expect);
        for (const auto& f : frags)
            eoeSt.rxframe.insert(eoeSt.rxframe.end(),
                                 f.data.begin(), f.data.end());
        eoeSt.rxlen = uint32_t(expect);
        ++eoeSt.rxcount;
    };

    /* ---- AoE (ADS-over-mailbox) staged state ------------------------ */
    struct AoeSt {
        std::mutex mu;
        uint16_t   slave = 0;
        uint16_t   cmd = 0;
        std::vector<uint8_t> up;     /* ADS command body request  */
        std::vector<uint8_t> down;   /* last response body        */
        uint8_t    op = 0, result = 0;
        uint32_t   code = 0, ams = 0, xfer = 0, invoke = 0;
        char       info[64] = {};
    };
    AoeSt aoeSt;
    std::unique_ptr<PumpAoeTransport> aoeTransport;
    /* Function-scope for the same dangling-capture reason as the
       eoe helpers above. */
    auto aoeIdx = [&](uint16_t& sel, uint32_t& err) -> int32_t {
        const uint32_t idx = aoeChainIndex(fm.master(), sel);
        if (idx >= fm.master().getDiscoveredSlaveCount() ||
            !aoeTransport) {
            err = 0xFF01;
            return -1;
        }
        return int32_t(idx);
    };

    if (ioPort != 0) {
        eoeTransport = std::make_unique<PumpEoeTransport>(fm.master());
        aoeTransport = std::make_unique<PumpAoeTransport>(fm.master());

        /* op=1: service transact (caller must NOT hold eoeSt.mu) */
        eoeExchange = [&](uint8_t cmd, std::vector<uint8_t>& resp,
                          uint32_t& errCode) -> bool {
            uint16_t sel = 0; uint8_t port = 0;
            std::vector<uint8_t> req;
            {
                std::lock_guard<std::mutex> lk(eoeSt.mu);
                sel = eoeSt.slave; port = eoeSt.port;
                req = eoeSt.up;
            }
            errCode = 0;
            uint16_t sres = 0;
            uint8_t buf[256];
            size_t rlen = 0;
            const int32_t idx = eoeIdx(sel, errCode);
            if (idx < 0) return false;
            const uint32_t stage = eoeTransport->transact(
                uint16_t(idx), cmd, port,
                req.data(), req.size(),
                buf, sizeof buf, &rlen, &sres, 800, eoeSmBytes(idx));
            if (stage != 0) { errCode = stage; return false; }
            resp.assign(buf, buf + rlen);
            std::lock_guard<std::mutex> lk(eoeSt.mu);
            eoeSt.sres = sres;
            return true;
        };

        /* op=2: fragment + write the staged Ethernet frame */
        eoeTxFrame = [&](std::vector<uint8_t>& frame,
                         uint32_t& errCode) -> bool {
            uint16_t sel = 0;
            {
                std::lock_guard<std::mutex> lk(eoeSt.mu);
                sel = eoeSt.slave; frame = eoeSt.frame;
            }
            errCode = 0;
            const int32_t idx = eoeIdx(sel, errCode);
            if (idx < 0) return false;
            uint32_t frags = 0;
            const uint32_t stage = eoeTransport->sendFrame(
                uint16_t(idx), frame.data(), frame.size(), 0,
                &frags, 800, eoeSmBytes(idx));
            if (stage != 0) { errCode = stage; return false; }
            std::lock_guard<std::mutex> lk(eoeSt.mu);
            eoeSt.xfer = frags;
            return true;
        };

        /* op=3: one SM1 poll + fragment reassembly.  Returns
           1=fragment consumed (frame may have completed),
           0=SM1 empty, 2=error. */
        eoeRxPoll = [&](std::vector<uint8_t>& fragOut, uint16_t& posOut,
                        uint32_t& errCode) -> uint8_t {
            uint16_t sel = 0;
            {
                std::lock_guard<std::mutex> lk(eoeSt.mu);
                sel = eoeSt.slave;
            }
            errCode = 0;
            const int32_t idx = eoeIdx(sel, errCode);
            if (idx < 0) return 2;
            const uint16_t slavePos = uint16_t(idx);
            std::vector<uint8_t> frag;
            const int pr = eoeTransport->pollFragment(
                slavePos, 60, eoeSmBytes(idx), frag);
            if (pr == 0) return 0;
            if (pr < 0) { errCode = uint32_t(-pr) * 0x100; return 2; }
            fragOut = std::move(frag);
            posOut = slavePos;
            return 1;
        };


        addEcParam("ec.eoe.slave", "ec.eoe",
                   "EoE target slave (chain index or station address)",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.slave, 2);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(&eoeSt.slave, src, 2);
                   });
        addEcParam("ec.eoe.cmd", "ec.eoe",
                   "EoE service type for op=1: 2=SET_IP 4=SET_FILTER "
                   "6=GET_IP 8=GET_FILTER",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.cmd, 1);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(&eoeSt.cmd, src, 1);
                   });
        addEcParam("ec.eoe.port", "ec.eoe",
                   "EoE port nibble for frame types",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.port, 1);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(&eoeSt.port, src, 1);
                   });
        addEcParam("ec.eoe.req", "ec.eoe",
                   "EoE service payload after the 4-byte EoE header "
                   "(e.g. SET_IP: u8 flags + fields)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = eoeSt.up.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, eoeSt.up.data(), n);
                       return n;
                   }, 240,
                   [&](const void* src, size_t len) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = len > 240 ? 240 : len;
                       eoeSt.up.assign(
                           static_cast<const uint8_t*>(src),
                           static_cast<const uint8_t*>(src) + n);
                   });
        addEcParam("ec.eoe.frame", "ec.eoe",
                   "Ethernet frame (no FCS, max 1518) for op=2 TX",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = eoeSt.frame.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, eoeSt.frame.data(), n);
                       return n;
                   }, PumpEoeTransport::kMaxFrame,
                   [&](const void* src, size_t len) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n =
                           len > PumpEoeTransport::kMaxFrame
                               ? PumpEoeTransport::kMaxFrame : len;
                       eoeSt.frame.assign(
                           static_cast<const uint8_t*>(src),
                           static_cast<const uint8_t*>(src) + n);
                   });
        addEcParam("ec.eoe.op", "ec.eoe",
                   "Trigger: 1=service transact, 2=TX frame, "
                   "3=RX poll (one SM1 fragment)",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.op, 1);
                   },
                   [&](const void* src) {
                       uint8_t op = 0;
                       std::memcpy(&op, src, 1);
                       std::vector<uint8_t> resp, frag;
                       uint32_t errCode = 0;
                       bool ok = false;
                       uint8_t consumed = 0;
                       switch (op) {
                       case 1: {
                           uint8_t cmd = 0;
                           { std::lock_guard<std::mutex> lk(eoeSt.mu);
                             cmd = eoeSt.cmd; }
                           if (cmd != PumpEoeTransport::kSetIpReq &&
                               cmd != PumpEoeTransport::kSetFiltReq &&
                               cmd != PumpEoeTransport::kGetIpReq &&
                               cmd != PumpEoeTransport::kGetFiltReq) {
                               errCode = 0x2001;   /* bad cmd */
                               break;
                           }
                           ok = eoeExchange(cmd, resp, errCode);
                           break;
                       }
                       case 2:
                           ok = eoeTxFrame(frag, errCode);
                           break;
                       case 3: {
                           uint16_t rpos = 0;
                           consumed = eoeRxPoll(frag, rpos, errCode);
                           ok = (consumed == 1);
                           if (consumed == 1) {
                               std::lock_guard<std::mutex> lk(eoeSt.mu);
                               eoeAbsorb(frag, rpos);
                           }
                           break;
                       }
                       default:
                           return;
                       }
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       eoeSt.op = op;
                       /* op=3 reports 0 when SM1 was simply empty;
                          ops 1/2 report 2 on any failure */
                       eoeSt.result = ok ? 1
                           : (op == 3 && consumed == 0 ? 0 : 2);
                       eoeSt.code = errCode;
                       if (op == 1) {
                           eoeSt.xfer = ok ? uint32_t(resp.size()) : 0;
                           if (ok) eoeSt.down = std::move(resp);
                       } else if (op == 3) {
                           eoeSt.xfer = consumed == 1
                               ? uint32_t(frag.size() - 4) : 0;
                       }
                       std::memset(eoeSt.info, 0, sizeof eoeSt.info);
                       if (!ok && consumed != 0)
                           std::snprintf(eoeSt.info, sizeof eoeSt.info,
                               "EoE op %u failed (code %u)",
                               unsigned(op), unsigned(errCode));
                   });
        addEcParam("ec.eoe.result", "ec.eoe",
                   "EoE result: 0=idle/empty 1=ok 2=fail",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.result, 1);
                   }, nullptr);
        addEcParam("ec.eoe.code", "ec.eoe",
                   "EoE error/stage code of the last op",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.code, 4);
                   }, nullptr);
        addEcParam("ec.eoe.xfer", "ec.eoe",
                   "op=1 reply bytes / op=2 fragment count / "
                   "op=3 fragment payload bytes",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.xfer, 4);
                   }, nullptr);
        addEcParam("ec.eoe.sres", "ec.eoe",
                   "EoE result code from the slave reply (op=1)",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.sres, 2);
                   }, nullptr);
        addEcParam("ec.eoe.res", "ec.eoe",
                   "EoE reply body after the 4-byte EoE header "
                   "(max 240 bytes)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = eoeSt.down.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, eoeSt.down.data(), n);
                       return n;
                   }, 240, nullptr);
        addEcParam("ec.eoe.info", "ec.eoe",
                   "EoE error text (NUL-terminated)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = strnlen(eoeSt.info,
                                                sizeof eoeSt.info);
                       if (n > maxLen) return 0;
                       std::memcpy(dst, eoeSt.info, n);
                       return n;
                   }, 64, nullptr);
        addEcParam("ec.eoe.rxcount", "ec.eoe",
                   "Completed slave->master Ethernet frames",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.rxcount, 4);
                   }, nullptr);
        addEcParam("ec.eoe.rxlen", "ec.eoe",
                   "Length of the last completed RX frame",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.rxlen, 4);
                   }, nullptr);
        addEcParam("ec.eoe.rxfail", "ec.eoe",
                   "RX reassembly errors",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       std::memcpy(dst, &eoeSt.rxfail, 4);
                   }, nullptr);
        addEcParam("ec.eoe.rxframe", "ec.eoe",
                   "Last completed slave->master Ethernet frame "
                   "(no FCS, max 1518)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(eoeSt.mu);
                       const size_t n = eoeSt.rxframe.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, eoeSt.rxframe.data(), n);
                       return n;
                   }, PumpEoeTransport::kMaxFrame, nullptr);

        /* ---- ec.aoe.* — AoE/ADS-over-mailbox -----------------------
           op=1: one AMS request/response transact.  cmd is the ADS
           service id (1=READ_DEVICE_INFO 2=READ 3=WRITE 4=READ_STATE
           5=WRITE_CONTROL 9=READ_WRITE); req is the ADS command body
           (e.g. READ/WRITE: indexGroup/indexOffset/cbLength [+data]
           [+NUL name] for SYM_VAL_BYNAME).  res returns the response
           body after the 32-byte AMS header; ec.aoe.ams is the AMS
           errorCode (0=ok), and the ADS-level errorCode sits at
           res[0..4] on READ/WRITE-family replies. */
        addEcParam("ec.aoe.slave", "ec.aoe",
                   "AoE target slave (chain index or station address)",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.slave, 2);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(&aoeSt.slave, src, 2);
                   });
        addEcParam("ec.aoe.cmd", "ec.aoe",
                   "ADS service id: 1=DEVINFO 2=READ 3=WRITE "
                   "4=READ_STATE 5=WRITE_CONTROL 9=READ_WRITE",
                   ValueType::U16,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.cmd, 2);
                   },
                   [&](const void* src) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(&aoeSt.cmd, src, 2);
                   });
        addEcParam("ec.aoe.req", "ec.aoe",
                   "ADS command body after the 32-byte AMS header "
                   "(READ/WRITE: indexGroup u32, indexOffset u32, "
                   "cbLength u32, [data], [NUL symbol name])",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       const size_t n = aoeSt.up.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, aoeSt.up.data(), n);
                       return n;
                   }, PumpAoeTransport::kMaxPayload,
                   [&](const void* src, size_t len) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       const size_t n =
                           len > PumpAoeTransport::kMaxPayload
                               ? PumpAoeTransport::kMaxPayload : len;
                       aoeSt.up.assign(
                           static_cast<const uint8_t*>(src),
                           static_cast<const uint8_t*>(src) + n);
                   });
        addEcParam("ec.aoe.op", "ec.aoe",
                   "Trigger: 1=AMS service transact",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.op, 1);
                   },
                   [&](const void* src) {
                       uint8_t op = 0;
                       std::memcpy(&op, src, 1);
                       std::vector<uint8_t> resp;
                       uint32_t errCode = 0, amsErr = 0, inv = 0;
                       bool ok = false;
                       if (op == 1) {
                           uint16_t sel = 0; uint16_t cmd = 0;
                           std::vector<uint8_t> req;
                           {
                               std::lock_guard<std::mutex> lk(aoeSt.mu);
                               sel = aoeSt.slave; cmd = aoeSt.cmd;
                               req = aoeSt.up;
                           }
                           errCode = 0;
                           const int32_t idx = aoeIdx(sel, errCode);
                           if (idx >= 0) {
                               uint8_t buf[160];
                               size_t rlen = 0;
                               const uint32_t stage =
                                   aoeTransport->transact(
                                       uint16_t(idx), cmd,
                                       req.data(), req.size(),
                                       buf, sizeof buf, &rlen,
                                       &amsErr, &inv, 800,
                                       eoeSmBytes(uint32_t(idx)));
                               if (stage == 0 || stage == 6) {
                                   ok = true;
                                   resp.assign(buf, buf + rlen);
                               } else {
                                   errCode = stage;
                               }
                           }
                       } else {
                           return;
                       }
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       aoeSt.op = op;
                       aoeSt.result = ok ? 1 : 2;
                       aoeSt.code = errCode;
                       aoeSt.ams = amsErr;
                       aoeSt.invoke = inv;
                       if (ok) {
                           aoeSt.xfer = uint32_t(resp.size());
                           aoeSt.down = std::move(resp);
                       } else {
                           aoeSt.xfer = 0;
                       }
                       std::memset(aoeSt.info, 0, sizeof aoeSt.info);
                       if (!ok)
                           std::snprintf(aoeSt.info,
                               sizeof aoeSt.info,
                               "AoE op %u failed (code %u)",
                               unsigned(op), unsigned(errCode));
                   });
        addEcParam("ec.aoe.result", "ec.aoe",
                   "AoE result: 0=idle 1=ok 2=fail",
                   ValueType::U8,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.result, 1);
                   }, nullptr);
        addEcParam("ec.aoe.code", "ec.aoe",
                   "AoE failure stage code (0=ok, 0xFF01=bad slave, "
                   "else transport stage)",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.code, 4);
                   }, nullptr);
        addEcParam("ec.aoe.ams", "ec.aoe",
                   "AMS header errorCode of the last reply (0=ok)",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.ams, 4);
                   }, nullptr);
        addEcParam("ec.aoe.invoke", "ec.aoe",
                   "invokeId of the last request",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.invoke, 4);
                   }, nullptr);
        addEcParam("ec.aoe.xfer", "ec.aoe",
                   "Response body length of the last transact",
                   ValueType::U32,
                   [&](void* dst) {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       std::memcpy(dst, &aoeSt.xfer, 4);
                   }, nullptr);
        addEcParam("ec.aoe.res", "ec.aoe",
                   "Last response body after the 32-byte AMS header "
                   "(READ/WRITE replies start with the ADS errorCode "
                   "u32 then cbLength u32 then data)",
                   ValueType::Binary, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       const size_t n = aoeSt.down.size();
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, aoeSt.down.data(), n);
                       return n;
                   }, 160, nullptr);
        addEcParam("ec.aoe.info", "ec.aoe",
                   "AoE diagnostic string",
                   ValueType::String, nullptr, nullptr,
                   [&](void* dst, size_t maxLen) -> size_t {
                       std::lock_guard<std::mutex> lk(aoeSt.mu);
                       const size_t n =
                           strnlen(aoeSt.info, sizeof aoeSt.info);
                       if (n > maxLen) return 0;
                       if (n) std::memcpy(dst, aoeSt.info, n);
                       return n;
                   }, sizeof aoeSt.info - 1, nullptr);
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
        for (auto& e : pendingParams) {
            if (e.ref.key != SchemaKey{}) {
                const auto slot = catalog.slotFor(e.ref);
                if (!slot) {
                    TETHER_LOGE(TAG,
                        "IO slot resolve failed for an ec.* param — "
                        "pump-internal inconsistency, please report");
                    return 1;
                }
                e.param.schema = e.ref;
                e.param.schemaSlot = *slot;
            }
            if (!registry.addParam(e.param)) {
                TETHER_LOGE(TAG,
                    "IO param registration failed — pump-internal "
                    "inconsistency, please report");
                return 1;
            }
        }
        ServerConfig ioCfg;
        ioCfg.framing = Framing::Slip;
        ioCfg.timestampFn = nowUs;
        ioCfg.logFn = pumpLog;
        ioCfg.schemaCatalog = &catalog;
        /* each TPLC_EC_IO host service holds its own connection
           (ecsync/ecdiag/voe/…), so leave headroom */
        ioCfg.maxClients = 16;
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
