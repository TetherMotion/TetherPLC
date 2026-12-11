/* ModbusShimService.hpp — in-process TplcModbusService vtable that
 * forwards every begin/poll/abort to the out-of-sandbox tplc-modbusd
 * helper over a framed AF_UNIX control socket.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_MODBUS_SHIM_SERVICE_HPP
#define TPLC_HOST_MODBUS_SHIM_SERVICE_HPP

#include <tplc/tplc_modbus.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tplc {

class ModbusShimService {
public:
    explicit ModbusShimService(int fd);
    ~ModbusShimService();

    const TplcModbusService& table() const { return svc_; }

private:
    int32_t begin(const TplcModbusReq* req, TplcModbusHandle* out);
    int32_t beginUdp(const TplcModbusReq* req, TplcModbusHandle* out);
    int32_t beginRtu(const TplcModbusRtuReq* req, TplcModbusHandle* out);
    int32_t poll(TplcModbusHandle h, TplcModbusResp* resp);
    int32_t abort(TplcModbusHandle h);

    std::vector<uint8_t> rpc(uint16_t type, uint32_t id,
                             const std::vector<uint8_t>& payload);

    /* svc_ MUST stay first: callbacks recover `this` by static_cast. */
    TplcModbusService svc_{};
    int fd_ = -1;
    bool dead_ = false;
    std::atomic<uint32_t> next_id_{1};
    std::mutex mu_;
};

} /* namespace tplc */
#endif /* TPLC_HOST_MODBUS_SHIM_SERVICE_HPP */
