/* AoeService.hpp — tplc-ec-aoe backend over the Tether IO protocol.
 * Drives the ec.aoe.* params (slave selector, ADS service cmd,
 * request/reply bodies, op/result/code/ams/invoke/xfer, res/info)
 * that tplc-ec-pump exposes against a real EtherCAT master.  Endpoint:
 * TPLC_EC_IO, else TPLC_MOTION_IO.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_AOE_SERVICE_HPP
#define TPLC_HOST_AOE_SERVICE_HPP

#include <tplc/tplc_aoe.h>

#include <cstdint>
#include <memory>

namespace tplc {

class AoeService {
public:
    AoeService();
    ~AoeService();
    AoeService(const AoeService&) = delete;
    AoeService& operator=(const AoeService&) = delete;

    bool active() const { return active_; }
    const TplcEcAoeService& table() const { return svc_; }

private:
    int32_t service(void*, uint32_t slave, uint16_t cmd,
                    const uint8_t* req, uint32_t req_len,
                    uint8_t* res, uint32_t res_cap,
                    uint32_t* res_len, uint32_t* ams_err,
                    uint32_t* invoke);

    TplcEcAoeService svc_{};
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool active_ = false;
};

} // namespace tplc
#endif
