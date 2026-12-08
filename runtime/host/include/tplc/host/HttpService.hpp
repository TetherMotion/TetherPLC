/* HttpService.hpp — generic HTTP(S) client service shim. The real
 * request handling runs in the tplc-netd helper process (libcurl,
 * outside the PLC sandbox); this class is the scan-bounded
 * nonblocking frame endpoint of the netd ABI.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_HTTP_SERVICE_HPP
#define TPLC_HOST_HTTP_SERVICE_HPP

#include <tplc/tplc_http.h>
#include <tplc/tplc_ws.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace tplc {

class HttpService {
public:
    using ClockFn = uint64_t (*)(void*);

    /* fd is the tether-plc end of the netd control socketpair
       (-1 when no helper is available — the service is inert). */
    explicit HttpService(int fd = -1, ClockFn clock = nullptr,
                         void* clock_ctx = nullptr);
    ~HttpService();

    const TplcHttpService& table() const { return svc_; }
    /* the same netd link also carries websocket jobs — one control
       channel, one frame pump, disjoint id allocation */
    const TplcWsService& wsTable() const { return ws_svc_; }
    bool active() const { return fd_ >= 0; }

private:
    struct Txn {
        uint64_t deadline_ns = 0;
        bool finished = false;
        bool meta_seen = false;
        bool hdr_copied = false;
        TplcHttpInfo info{};
        std::string hdrs;             /* response header blob      */
        /* download ring drained by http_poll */
        uint8_t dl[16384]{};
        size_t dl_len = 0;
    };

    static HttpService* self(void* p);
    /* ws callbacks pass &ws_svc_ — recover this by member offset */
    static HttpService* wsSelf(void* p);

    int32_t begin(void*, const TplcHttpReq*, TplcHttpHandle*);
    int32_t poll(void*, TplcHttpHandle, TplcHttpInfo*,
                 char*, uint32_t, uint8_t*, uint32_t);
    int32_t feed(void*, TplcHttpHandle, const uint8_t*, uint32_t);
    int32_t feedFinish(void*, TplcHttpHandle);
    int32_t abort(void*, TplcHttpHandle);

    void pump();
    void queueFrame(uint16_t type, uint32_t id, const void* payload,
                    uint32_t len);
    void handleFrame(uint16_t type, uint32_t id, const uint8_t* p,
                     uint32_t len);
    void flushTx();
    void retire(Txn& t, uint32_t h);

    /* websocket client connections */
    struct WsConn {
        int32_t state = 0;         /* TPLC_WS_ST_* */
        int32_t error = 0;
        /* complete inbound messages: opcode + payload */
        std::vector<std::pair<uint32_t, std::vector<uint8_t>>> rxq;
        uint32_t tx_pending = 0;
    };

    int32_t wsConnect(void*, const char*, const char*, uint32_t,
                      TplcWsHandle*);
    int32_t wsInfo(void*, TplcWsHandle, TplcWsInfo*);
    int32_t wsSend(void*, TplcWsHandle, uint32_t, const uint8_t*,
                   uint32_t);
    int32_t wsRecv(void*, TplcWsHandle, uint32_t*, uint8_t*, uint32_t,
                   uint32_t*);
    int32_t wsClose(void*, TplcWsHandle);
    int32_t wsAbort(void*, TplcWsHandle);

    /* svc_ must stay the first data member (see FtpService). */
    TplcHttpService svc_{};
    TplcWsService ws_svc_{};
    std::unordered_map<uint32_t, WsConn> ws_conns_;
    ClockFn clock_;
    void* clock_ctx_;
    int fd_ = -1;
    bool dead_ = false;
    std::vector<uint8_t> txq_;
    size_t txq_off_ = 0;
    std::vector<uint8_t> rxb_;
    std::unordered_map<uint32_t, Txn> txns_;
    uint32_t next_ = 1;
};

} /* namespace tplc */

#endif /* TPLC_HOST_HTTP_SERVICE_HPP */
