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
#include "tether/ethercat/Master.hpp"
#include "tether/ethercat/HostSetup.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>

namespace tplc::ec {

namespace {

std::string lowerPart(const std::string& s) {
    std::string r;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c)))
            r += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return r;
}

bool isCouplerName(const std::string& upper) {
    return upper.size() >= 3 && upper[0] == 'E' && upper[1] == 'K' &&
           std::isdigit(static_cast<unsigned char>(upper[2]));
}

} // namespace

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

    /* endpoint key generation — matches the pump/fleet-file scheme:
       couplers count segments (.c<n>), each terminal key is the
       lowercased device name plus its coupler segment; repeated types
       on the same segment get a numeric occurrence suffix. */
    impl_->bindings.clear();
    const auto& slaves   = impl_->bus->discovered();
    const auto& windows  = impl_->bus->slaves();
    int coupler = 0;
    std::map<std::string, int> seen;
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto& w = windows[i];
        std::string upper = w.name;
        for (char& c : upper)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        /* strip trailing parenthesised decoration some SII names carry */
        if (const auto sp = upper.find(' '); sp != std::string::npos)
            upper = upper.substr(0, sp);

        if (isCouplerName(upper)) {
            ++coupler;
            continue;
        }
        if (coupler == 0) coupler = 1;
        if (w.rx_length == 0 && w.tx_length == 0) continue;

        const std::string base =
            lowerPart(upper) + ".c" + std::to_string(coupler);
        const int occ = ++seen[base];
        const std::string key =
            occ == 1 ? base : base + "." + std::to_string(occ);

        if (w.rx_length)
            impl_->bindings.push_back(
                {key, false, w.rx_offset, w.rx_length, w.slave_index});
        if (w.tx_length)
            impl_->bindings.push_back(
                {key, true, w.tx_offset, w.tx_length, w.slave_index});
        (void)slaves;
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
