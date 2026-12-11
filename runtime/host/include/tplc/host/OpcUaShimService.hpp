/* OpcUaShimService.hpp — in-process TplcOpcUaService vtable that
 * forwards every op to the out-of-sandbox tplc-uaad helper.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_OPCUA_SHIM_SERVICE_HPP
#define TPLC_HOST_OPCUA_SHIM_SERVICE_HPP

#include <tplc/tplc_opcua.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tplc {

class OpcUaShimService {
public:
    explicit OpcUaShimService(int fd);
    ~OpcUaShimService();

    const TplcOpcUaService& table() const { return svc_; }

private:
    int32_t connect(const char* url, uint32_t* handle);
    int32_t disconnect(uint32_t h);
    int32_t status(uint32_t h, int32_t* state);
    int32_t read(uint32_t h, const char* node, TplcOpcUaValue* out);
    int32_t write(uint32_t h, const char* node, const TplcOpcUaValue* in);
    int32_t nsIndex(uint32_t h, const char* uri, uint32_t* index);

    std::vector<uint8_t> rpc(uint16_t type, uint32_t id,
                             const std::vector<uint8_t>& payload);

    /* svc_ MUST stay first: callbacks recover `this` by static_cast. */
    TplcOpcUaService svc_{};
    int fd_ = -1;
    bool dead_ = false;
    std::atomic<uint32_t> next_id_{1};
    std::mutex mu_;
};

} /* namespace tplc */
#endif /* TPLC_HOST_OPCUA_SHIM_SERVICE_HPP */
