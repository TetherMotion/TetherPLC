/* Iec61850ShimService.hpp — in-process TplcIec61850Service vtable
 * that forwards every op to the out-of-sandbox tplc-mmsd helper.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_IEC61850_SHIM_SERVICE_HPP
#define TPLC_HOST_IEC61850_SHIM_SERVICE_HPP

#include <tplc/tplc_iec61850.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tplc {

class Iec61850ShimService {
public:
    explicit Iec61850ShimService(int fd);
    ~Iec61850ShimService();

    const TplcIec61850Service& table() const { return svc_; }

private:
    int32_t connect(const char* host, uint32_t port, uint32_t* handle);
    int32_t close(uint32_t h);
    int32_t status(uint32_t h, TplcIec61850Status* out);
    int32_t read(uint32_t h, const char* domain, const char* item,
                 uint8_t* buf, uint32_t cap);
    int32_t write(uint32_t h, const char* domain, const char* item,
                  const uint8_t* buf, uint32_t len);
    int32_t namelist(uint32_t h, const char* domain, char* out,
                     uint32_t cap);
    int32_t rcbGet(uint32_t h, const char* ref, TplcIec61850Rcb* out);
    int32_t rcbSet(uint32_t h, const char* ref, uint32_t flags);
    int32_t reportPoll(uint32_t h, char* out, uint32_t cap);
    int32_t control(uint32_t h, const char* obj, uint32_t action,
                    const char* ctl, char* out, uint32_t cap);
    int32_t controlPoll(uint32_t h, TplcIec61850Ctl* out);
    int32_t dsRead(uint32_t h, const char* ds, char* out, uint32_t cap);
    int32_t dsDirectory(uint32_t h, const char* ds, char* out,
                        uint32_t cap);
    int32_t dsWrite(uint32_t h, const char* ds, const char* values,
                    uint32_t len);
    int32_t dsCreate(uint32_t h, const char* ds, const char* elements,
                     uint32_t len);
    int32_t dsDelete(uint32_t h, const char* ds);

    std::vector<uint8_t> rpc(uint16_t type, uint32_t id,
                             const std::vector<uint8_t>& payload);

    /* svc_ MUST stay first: callbacks recover `this` by static_cast. */
    TplcIec61850Service svc_{};
    int fd_ = -1;
    bool dead_ = false;
    std::atomic<uint32_t> next_id_{1};
    std::mutex mu_;
};

} /* namespace tplc */
#endif /* TPLC_HOST_IEC61850_SHIM_SERVICE_HPP */
