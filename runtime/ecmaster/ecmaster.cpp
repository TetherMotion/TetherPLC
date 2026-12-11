/**
 * @file ecmaster.cpp
 * @brief In-process EtherCAT master — Tether-facing implementation.
 *
 * This is the ONLY tether-plc translation unit that includes Tether
 * headers — the heavy template/magic_enum cost is paid once here and
 * never when iterating on scan/compiler code.
 */

#include "ecmaster.hpp"

#include "tether/ethercat/LogicalBusMaster.hpp"
#include "tether/ethercat/LogicalBusEndpoints.hpp"
#include "tether/ethercat/Master.hpp"
#include "tether/ethercat/LogicalAddressManager.hpp"
#include "tether/ethercat/HostSetup.hpp"
#include "common/UdpEthercatLink.hpp"

#include <atomic>
#include <chrono>
#include <thread>


namespace tplc::ec {


struct EcMaster::Impl {
    std::unique_ptr<EtherCAT::HostEtherNetSession> session;
    std::unique_ptr<EtherCAT::Master>           master;
    std::unique_ptr<EtherCAT::LogicalBusMaster> bus;
    std::unique_ptr<tether::examples::UdpEthercatLink> udp;
    std::vector<Binding>                        bindings;
    std::string                                 error;
    std::atomic<bool>                           rxRun{false};
    std::thread                                 rxThread;

    void close() {
        rxRun.store(false, std::memory_order_relaxed);
        if (rxThread.joinable()) rxThread.join();
        bus.reset();
        if (master && master->isRunning()) master->stop();
        master.reset();
        session.reset();
        udp.reset();
        bindings.clear();
    }

    bool configureLogicalBus(int timeout_ms) {
        /* LogicalBusMaster is externally paced here.  A 10 ms PLC scan is
           a perfectly normal exchange cadence, not a host stall; keep the
           wire-backlog self-heal for genuine stalls without flooding the
           runtime log once per scan. */
        master->logicalAddressManagerForSlave(0).setStallDetectionGapUs(25000);
        /* The pump surfaces stall counters through .state/RT_STATUS —
           the per-event log line would only spam the runtime log. */
        master->logicalAddressManagerForSlave(0).setStallWarning(false);
        bus = std::make_unique<EtherCAT::LogicalBusMaster>(*master);
        if (!bus->configure()) {
            error = bus->error();
            return false;
        }
        if (!bus->start(timeout_ms)) {
            error = bus->error();
            return false;
        }

        bindings.clear();
        for (const auto& b : tether::ethercat::logicalBusEndpointBindings(
                 bus->slaves(), bus->discovered()))
            bindings.push_back(
                {b.key, b.is_input, b.offset, b.length, b.slave});
        return true;
    }
};

EcMaster::EcMaster() : impl_(std::make_unique<Impl>()) {}
EcMaster::~EcMaster() { impl_->close(); }

bool EcMaster::open(const std::string& iface, int timeout_ms) {
    impl_->close();
    impl_->error.clear();

    impl_->master = std::make_unique<EtherCAT::Master>();
    impl_->session = std::make_unique<EtherCAT::HostEtherNetSession>();
    if (!EtherCAT::bringUpHost(*impl_->session, *impl_->master, iface,
                               EtherCAT::EncapsulationConfig{},
                               "tplc-ecmaster")) {
        impl_->error = "cannot open EtherCAT interface '" + iface + "'";
        impl_->close();
        return false;
    }

    if (!impl_->configureLogicalBus(timeout_ms)) {
        impl_->close();
        return false;
    }
    return true;
}

bool EcMaster::openUdp(const std::string& peer, uint16_t port, int timeout_ms) {
    impl_->close();
    impl_->error.clear();

    impl_->udp = std::make_unique<tether::examples::UdpEthercatLink>();
    if (!impl_->udp->open(peer, port)) {
        impl_->error = "cannot open UDP EtherCAT link to " + peer + ":" +
                       std::to_string(port);
        impl_->close();
        return false;
    }

    impl_->master = std::make_unique<EtherCAT::Master>();
    static const uint8_t kSrcMac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    auto link = impl_->udp->interface();
    impl_->master->start(link, kSrcMac);
    if (!impl_->master->isRunning()) {
        impl_->error = "EtherCAT master did not start on UDP link to " + peer +
                       ":" + std::to_string(port);
        impl_->close();
        return false;
    }

    /* Unlike bringUpHost(), a UDP link has no kernel-owned poll thread.
       Drain replies continuously so discovery/mailbox transactions and
       cyclic exchanges see the same wire behavior as the raw transport. */
    impl_->rxRun.store(true, std::memory_order_relaxed);
    auto* master = impl_->master.get();
    impl_->rxThread = std::thread([this, master]() {
        while (impl_->rxRun.load(std::memory_order_relaxed)) {
            master->drainWire(64);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        master->drainWire(256);
    });

    if (!impl_->configureLogicalBus(timeout_ms)) {
        impl_->close();
        return false;
    }
    return true;
}

const std::vector<EcMaster::Binding>& EcMaster::endpoints() const {
    return impl_->bindings;
}

uint8_t* EcMaster::outImage() {
    auto img = impl_->bus->outputImage();
    return img.empty() ? nullptr : img.data();
}
const uint8_t* EcMaster::inImage() const {
    return impl_->bus->inputImage().data();
}

bool EcMaster::exchange() { return impl_->bus && impl_->bus->exchange(); }

const std::string& EcMaster::error() const { return impl_->error; }
uint64_t EcMaster::cycles() const {
    return impl_->bus ? impl_->bus->exchangeCycles() : 0;
}
uint64_t EcMaster::errors() const {
    return impl_->bus ? impl_->bus->exchangeErrors() : 0;
}
EcMaster::Stats EcMaster::stats() const {
    Stats s;
    if (!impl_->bus) return s;
    const auto t = impl_->bus->exchangeStats();
    s.stall_events          = t.stall_events;
    s.drained_frames        = t.drained_frames;
    s.stall_gap_ns_last     = t.stall_gap_ns_last;
    s.stall_gap_ns_max      = t.stall_gap_ns_max;
    s.consecutive_timeouts  = t.consecutive_timeouts;
    s.timeout_errors        = t.timeout_errors;
    s.wkc_errors            = t.wkc_errors;
    s.rtt_ns_max            = t.rtt_ns_max;
    return s;
}
size_t EcMaster::slaveCount() const {
    return impl_->bus ? impl_->bus->slaves().size() : 0;
}

std::string EcMaster::describeSlaves() const {
    if (!impl_->bus) return {};
    std::string r;
    for (const auto& w : impl_->bus->slaves()) {
        if (!r.empty()) r += ", ";
        r += w.name.empty() ? ("slave" + std::to_string(w.slave_index)) : w.name;
        r += w.operational ? " [OP]" : " [not-op]";
        if (w.rx_length) r += " rx=" + std::to_string(w.rx_length) + "B";
        if (w.tx_length) r += " tx=" + std::to_string(w.tx_length) + "B";
    }
    return r;
}

} // namespace tplc::ec
