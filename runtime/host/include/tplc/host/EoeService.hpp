/* EoeService.hpp — tplc-ec-eoe backend over the Tether IO protocol.
 * Drives the ec.eoe.* params (slave selector, service cmd/port,
 * request/reply payloads, TX frame, op/result/code/xfer/sres, RX
 * reassembly status) that tplc-ec-pump exposes against a real
 * EtherCAT master.  Endpoint: TPLC_EC_IO, else TPLC_MOTION_IO.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_EOE_SERVICE_HPP
#define TPLC_HOST_EOE_SERVICE_HPP

#include <tplc/tplc_eoe.h>

#include <cstdint>
#include <memory>

namespace tplc {

class EoeService {
public:
    EoeService();
    ~EoeService();
    EoeService(const EoeService&) = delete;
    EoeService& operator=(const EoeService&) = delete;

    bool active() const { return active_; }
    const TplcEcEoeService& table() const { return svc_; }

private:
    int32_t service(void*, uint32_t slave, uint8_t cmd, uint8_t port,
                    const uint8_t* req, uint32_t req_len,
                    uint8_t* res, uint32_t res_cap, uint32_t* res_len,
                    uint16_t* sres);
    int32_t transmit(void*, uint32_t slave,
                     const uint8_t* frame, uint32_t frame_len,
                     uint32_t* frags);
    int32_t receive(void*, uint32_t slave,
                    uint8_t* frame, uint32_t frame_cap,
                    uint32_t* frame_len, uint32_t timeout_ms);

    TplcEcEoeService svc_{};
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool active_ = false;
};

} // namespace tplc
#endif
