/**
 * @file ecpump_thread.hpp
 * @brief Scan-aligned EtherCAT pump thread for tether-plc.
 *
 * One instance per bus.  The thread is externally paced by the scan
 * engine: the main loop calls scanIterationDone() once per PLC
 * iteration; the pump wakes, copies the WHOLE %Q region in one
 * seqlock-bracketed read, scatters the pieces the deploy map binds to
 * this bus into the logical image, runs one whole-bus LRW exchange,
 * gathers the inputs and writes the WHOLE %I region in one seqlock-
 * bracketed write.  Both the wire side (single frame) and the host
 * side (whole-block seqlock copies) are tear-free.
 *
 * When no scan runs (program stopped) the pump free-wheels at a low
 * rate so input liveness and OP-state housekeeping survive.
 */
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "ecmaster.hpp"
#include "tplc/tplc_image.h"

namespace tplc::ec {

class EcPumpThread {
public:
    EcPumpThread();
    ~EcPumpThread();

    /**
     * @param iface      host NIC for this bus (e.g. "eth0")
     * @param map_path   deploy-map file; only lines whose pdo target is
     *                   `<bus>/<endpoint>` are consumed here
     * @param bus        bus name prefix ("" = root bus, unqualified endpoints)
     * @param img        process image (must outlive the thread)
     * @param state_path .state artifact path (empty = no artifact);
     *                   v1-schema compatible with tplc-ec-pump so
     *                   tplc bus / serve / WebUI treat both alike
     */
    bool start(const std::string& iface, const std::string& map_path,
               const std::string& bus, TplcImage* img,
               const std::string& state_path = {});

    /**Start on a UDP-emulated EtherCAT link (slave-chain emulator).
       The wire protocol is identical to the raw transport: complete
       Ethernet frames, one per UDP datagram. */
    bool startUdp(const std::string& peer, uint16_t port,
                  const std::string& map_path, const std::string& bus,
                  TplcImage* img, const std::string& state_path = {});
    void stop();

    /**Called by the scan engine once per PLC iteration. */
    void scanIterationDone();

    bool running() const;
    uint64_t cycles() const;
    uint64_t errors() const;
    EcMaster::Stats stats() const;  /**< exchange-health counters */
    bool link() const;              /**< last exchange verdict */
    uint32_t endpointCount() const;
    uint32_t slaveCount() const;
    uint64_t lastCycleUnixMs() const;
    std::string describe() const;   /**< slave summary for ctl/bus surfacing */
    std::string error() const;

private:
    bool startOpened(TplcImage* img, const std::string& state_path);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tplc::ec
