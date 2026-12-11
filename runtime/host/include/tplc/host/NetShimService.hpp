/* NetShimService.hpp — in-process TplcNetService vtable that forwards
 * every socket op to the out-of-sandbox tplc-sockd helper.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_NET_SHIM_SERVICE_HPP
#define TPLC_HOST_NET_SHIM_SERVICE_HPP

#include <tplc/tplc_net.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tplc {

class NetShimService {
public:
    explicit NetShimService(int fd);
    ~NetShimService();

    const TplcNetService& table() const { return svc_; }

private:
    int32_t tcpConnect(const char* host, uint16_t port, TplcNetHandle* out);
    int32_t tcpConnectPoll(TplcNetHandle h);
    int32_t tcpListen(const char* host, uint16_t port, TplcNetHandle* out);
    int32_t tcpAccept(TplcNetHandle listener, TplcNetHandle* out);
    int32_t tcpSend(TplcNetHandle h, const void* buf, uint32_t len,
                    uint32_t* done);
    int32_t tcpRecv(TplcNetHandle h, void* buf, uint32_t cap,
                    uint32_t* done);
    int32_t tcpClose(TplcNetHandle h);
    int32_t udpBind(const char* host, uint16_t port, TplcNetHandle* out);
    int32_t udpSendTo(TplcNetHandle h, const char* host, uint16_t port,
                      const void* buf, uint32_t len, uint32_t* done);
    int32_t udpRecvFrom(TplcNetHandle h, void* buf, uint32_t cap,
                        char* from_host, uint16_t* from_port,
                        uint32_t* done);
    int32_t udpClose(TplcNetHandle h);

    std::vector<uint8_t> rpc(uint16_t type, uint32_t id,
                             const std::vector<uint8_t>& payload);

    /* svc_ MUST stay first: callbacks recover `this` by static_cast. */
    TplcNetService svc_{};
    int fd_ = -1;
    bool dead_ = false;
    std::atomic<uint32_t> next_id_{1};
    std::mutex mu_;
};

} /* namespace tplc */
#endif /* TPLC_HOST_NET_SHIM_SERVICE_HPP */
