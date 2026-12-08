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
#include "tether/ethercat/HostSetup.hpp"


namespace tplc::ec {


struct EcMaster::Impl {
    std::unique_ptr<EtherCAT::HostEtherNetSession> session;
    std::unique_ptr<EtherCAT::Master>           master;
    std::unique_ptr<EtherCAT::LogicalBusMaster> bus;
    std::vector<Binding>                        bindings;
    std::string                                 error;
};

EcMaster::EcMaster() : impl_(std::make_unique<Impl>()) {}
EcMaster::~EcMaster() = default;

bool EcMaster::open(const std::string& iface, int timeout_ms) {
    impl_->error.clear();

    impl_->master = std::make_unique<EtherCAT::Master>();
    impl_->session = std::make_unique<EtherCAT::HostEtherNetSession>();
    if (!EtherCAT::bringUpHost(*impl_->session, *impl_->master, iface,
                               EtherCAT::EncapsulationConfig{},
                               "tplc-ecmaster")) {
        impl_->error = "cannot open EtherCAT interface '" + iface + "'";
        impl_->master.reset();
        impl_->session.reset();
        return false;
    }

    impl_->bus = std::make_unique<EtherCAT::LogicalBusMaster>(*impl_->master);
    if (!impl_->bus->configure()) {
        impl_->error = impl_->bus->error();
        return false;
    }
    if (!impl_->bus->start(timeout_ms)) {
        impl_->error = impl_->bus->error();
        return false;
    }

    impl_->bindings.clear();
    for (const auto& b : tether::ethercat::logicalBusEndpointBindings(
             impl_->bus->slaves(), impl_->bus->discovered()))
        impl_->bindings.push_back(
            {b.key, b.is_input, b.offset, b.length, b.slave});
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
