/**
 * @file ecmaster.hpp
 * @brief In-process EtherCAT master for tether-plc — thin adapter over
 *        Tether's LogicalBusMaster.
 *
 * No Tether types leak through this interface: tether-plc only deals in
 * byte spans and endpoint keys.  The adapter owns the Master, the
 * logical bus, and the endpoint-key resolution (compatible with the
 * fleet-file/pump key scheme: `<lowername>.c<coupler>[.<occurrence>]`).
 *
 * Threading contract: exactly one caller thread drives the instance —
 * the dedicated EC pump thread inside tether-plc.  configure()+start()
 * once at startup, then cyclic:
 *
 *   1. caller copies the scan's %Q snapshot into outImage()
 *      (piecewise, at the offsets deployBindings() reports)
 *   2. exchange()                     — one whole-bus LRW round trip
 *   3. caller copies inputPieces()    — the post-exchange %I bytes
 *
 * The wire side is atomic (single logical frame); the host side is
 * synchronized by the caller copying whole blocks under the image
 * seqlock — together this gives scan-consistent, tear-free I/O.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tplc::ec {

class EcMaster {
public:
    EcMaster();
    ~EcMaster();

    EcMaster(const EcMaster&) = delete;
    EcMaster& operator=(const EcMaster&) = delete;

    /**One endpoint binding resolved against the scanned bus. */
    struct Binding {
        std::string key;        /**< endpoint key, e.g. "el2004.c1"      */
        bool        is_input;   /**< true = TxPDO (%I), false = RxPDO (%Q) */
        uint32_t    offset;     /**< byte offset in the flat image        */
        uint32_t    length;     /**< byte length                          */
        uint16_t    slave;      /**< bus position                         */
    };

    /**
     * @brief Open iface, scan deeply, resolve SII layouts, build the
     *        shared logical map, program FMMUs and take the bus to OP.
     * @param iface    host NIC, e.g. "eth0"
     * @param timeout_ms  per-stage budget
     * @return true on success; error() has details otherwise.
     */
    bool open(const std::string& iface, int timeout_ms = 4000);

    /**
     * @brief Open a UDP-emulated EtherCAT link, scan deeply, resolve SII
     *        layouts, build the shared logical map, program FMMUs and take
     *        the bus to OP.  One UDP datagram carries one Ethernet frame;
     *        this is the privilege-free transport used by the Beckhoff
     *        slave-chain emulator.
     * @param peer      emulator address (IPv4 literal, e.g. "127.0.0.1")
     * @param port      emulator UDP port
     * @param timeout_ms  per-stage budget
     * @return true on success; error() has details otherwise.
     */
    bool openUdp(const std::string& peer, uint16_t port, int timeout_ms = 4000);

    /**All endpoints on the bus, in bus order.  Keys match the pump's
       fleet scheme so existing deploy maps bind unchanged. */
    const std::vector<Binding>& endpoints() const;

    /**Writable flat output image — caller scatters the %Q snapshot
       pieces at Binding::offset before exchange(). */
    uint8_t* outImage();
    /**Read-only flat input image — valid after exchange(). */
    const uint8_t* inImage() const;

    /**One whole-bus exchange round trip — externally paced. */
    bool exchange();

    const std::string& error() const;
    uint64_t cycles() const;
    uint64_t errors() const;

    /**Exchange-health counters — stall events, wire drains, gaps. */
    struct Stats {
        uint64_t stall_events{0};
        uint64_t drained_frames{0};
        uint64_t stall_gap_ns_last{0};
        uint64_t stall_gap_ns_max{0};
        uint32_t consecutive_timeouts{0};
        uint32_t timeout_errors{0};
        uint32_t wkc_errors{0};
        uint32_t rtt_ns_max{0};
    };
    Stats stats() const;
    size_t slaveCount() const;
    /**"name [state]" per slave, bus order — for health surfacing. */
    std::string describeSlaves() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tplc::ec
