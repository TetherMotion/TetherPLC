/* protocol_engines.hpp — runtime-owned in-process protocol engines.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_PROTOCOL_ENGINES_HPP
#define TPLC_PROTOCOL_ENGINES_HPP

#include <thread>

namespace tplc {

/* Owns the engine threads and the engine endpoints. The scan/
 * HostServices endpoint is deliberately not owned here once handed
 * out: the scan-side service objects already have owning-close
 * semantics, matching the legacy helper fd. */
class ProtocolEngines {
public:
    ProtocolEngines() = default;
    ProtocolEngines(const ProtocolEngines&) = delete;
    ProtocolEngines& operator=(const ProtocolEngines&) = delete;
    ~ProtocolEngines();

    /* Returns the scan-side control fd, or -1 when the engine is not
       available/failed to start.  Each engine runs at most once per
       process; the framed wire protocol is identical to the external
       helper in both modes. */
    int startNetd();
    int startMqttd();
    int startModbusd();
    int startSockd();
    int startUaad();

    /* Marks a scan-side fd as owned by HostServices. stop() then only
       joins that engine; destruction of the service is what closes the
       control channel and asks the engine to exit. */
    void markNetdOwned()    { netd_ctl_owned_ = true; }
    void markMqttdOwned()   { mqttd_ctl_owned_ = true; }
    void markModbusdOwned() { modbusd_ctl_owned_ = true; }
    void markSockdOwned()   { sockd_ctl_owned_ = true; }
    void markUaadOwned()    { uaad_ctl_owned_ = true; }

    void stop();

private:
    int netd_ctl_ = -1, mqttd_ctl_ = -1, modbusd_ctl_ = -1;
    int sockd_ctl_ = -1, uaad_ctl_ = -1;
    bool netd_ctl_owned_ = false, mqttd_ctl_owned_ = false;
    bool modbusd_ctl_owned_ = false, sockd_ctl_owned_ = false;
    bool uaad_ctl_owned_ = false;
    std::thread netd_thread_, mqttd_thread_, modbusd_thread_;
    std::thread sockd_thread_, uaad_thread_;
};

} /* namespace tplc */

#endif /* TPLC_PROTOCOL_ENGINES_HPP */
