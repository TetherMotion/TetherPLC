/* SiiProcessTerminal — generic EtherCAT process-data terminal bring-up.
 *
 * Unlike the fleet-catalog path, this driver does not interpret a device-
 * specific channel layout.  It trusts the slave's SII description: process
 * input/output sync-manager regions are resolved with Tether's TerminalBase
 * machinery, programmed into the ESC, and registered as position-addressed
 * raw byte images.  That is sufficient for the pump, whose contract is to
 * preserve the exact process-image bytes for the bridge/PLC; interpretation
 * is a topology/deploy-map concern.
 *
 * The class deliberately uses TerminalBase rather than duplicating mailbox,
 * PRE-OP, SM, SAFE-OP and OP sequencing.
 *
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#pragma once

#include "tether/Beckhoff/TerminalBase.hpp"
#include "tether/ethercat/Master.hpp"
#include "tether/ethercat/SlaveDiscoveryManager.hpp"

namespace tplc::ecpump {

class SiiProcessTerminal : public EtherCAT::Beckhoff::TerminalBase {
public:
    SiiProcessTerminal(EtherCAT::Master& master,
                       const EtherCAT::DiscoveredSlave& slave)
        : TerminalBase(master, slave,
              EtherCAT::Beckhoff::DeviceIdentity{
                  slave.vendor_id.value_or(0),
                  slave.product_code.value_or(0), 0, nullptr}) {}

    /** Configure mailbox + process-data SMs and register raw PDO images. */
    EtherCAT::Beckhoff::Result<> preparePosition() {
        if (prepared_) return {};
        if (slave_index_ >= EtherCAT::PDO::kMaxPDOSlaves)
            return std::unexpected(EtherCAT::Beckhoff::Error::SlaveIndexOutOfRange);

        fetchDiscovery();
        if (!verifyIdentity())
            return std::unexpected(EtherCAT::Beckhoff::Error::WrongDevice);
        resolveSyncManagers();
        stageSyncManagers();
        configureMailboxOrDeclare();
        flushSyncManagers();
        if (auto r = enterPreOp(); !r) return r;
        return registerProcessData(EtherCAT::PDO::PDOAddressMode::Position);
    }

    EtherCAT::Beckhoff::Result<> enterSafeOp() {
        return TerminalBase::enterSafeOp();
    }

    EtherCAT::Beckhoff::Result<> requestOp(int timeout_ms) {
        return TerminalBase::requestOp(timeout_ms);
    }

    uint16_t txSize() const { return sm_in_.enabled ? sm_in_.length : 0; }
    uint16_t rxSize() const { return sm_out_.enabled ? sm_out_.length : 0; }
    bool hasProcessData() const { return txSize() || rxSize(); }
};

} // namespace tplc::ecpump
