/* VoeService.hpp — tplc-ecvoe backend over the Tether IO protocol.
 * Drives the ec.voe.* params (slave selector, vendorType, request/
 * response payloads, op/result/code/xfer) that tplc-ec-pump exposes
 * against a real EtherCAT master.  Endpoint: TPLC_EC_IO, else
 * TPLC_MOTION_IO.  SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_VOE_SERVICE_HPP
#define TPLC_HOST_VOE_SERVICE_HPP

#include <tplc/tplc_ecvoe.h>

#include <cstdint>
#include <memory>

namespace tplc {

class VoeService {
public:
    VoeService();
    ~VoeService();
    VoeService(const VoeService&) = delete;
    VoeService& operator=(const VoeService&) = delete;

    bool active() const { return active_; }
    const TplcEcVoeService& table() const { return svc_; }

private:
    int32_t transact(void*, uint32_t slave, uint16_t vtype,
                     const uint8_t* req, uint32_t req_len,
                     uint8_t* res, uint32_t res_cap, uint32_t* res_len);

    TplcEcVoeService svc_{};
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool active_ = false;
};

} // namespace tplc
#endif
