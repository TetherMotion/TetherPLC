/* FtpService.hpp — FTP client service over libcurl.
 *
 * The wire protocol (login, PASV/EPSV data connections, TYPE,
 * transfer sequencing) is entirely libcurl's; this service is the
 * scan-bounded adapter.  curl_multi is pumped nonblocking so no
 * socket operation ever stalls the PLC scan.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_FTP_SERVICE_HPP
#define TPLC_HOST_FTP_SERVICE_HPP

#include <tplc/tplc_ftp.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace tplc {

class FtpService {
public:
    using ClockFn = uint64_t (*)(void*);

    explicit FtpService(ClockFn clock = nullptr, void* clock_ctx = nullptr);
    ~FtpService();

    const TplcFtpService& table() const { return svc_; }
    bool active() const;

private:
    struct Txn;

    struct Conn {
        void* easy = nullptr;      /* CURL* (opaque without curl) */
        bool ready = false;        /* login probe completed ok    */
        bool failed = false;
        bool probe_done = false;
        int probe_result = 0;
        int err = 0;
        uint32_t resp_code = 0;
        uint64_t deadline_ns = 0;
        uint32_t active_txn = 0;
        std::string base_url;      /* ftp://host:port             */
    };

    struct Txn {
        TplcFtpConnHandle conn = 0;
        bool is_xfer = false;
        uint64_t deadline_ns = 0;
        bool finished = false;
        bool result_ready = false;
        int result = 0;
        TplcFtpTxnInfo info{};
        char text[TPLC_FTP_MAX_TEXT]{};
        /* control-reply capture (debug callback, HEADER_IN) */
        std::string reply;
        /* RETR/LIST download ring (write callback fills, the
           scan drains through xfer_poll) */
        uint8_t dl[16384]{};
        size_t dl_len = 0;
        bool write_paused = false;
        /* STOR upload ring (xfer_feed fills, read callback
           drains) */
        uint8_t up[16384]{};
        size_t up_len = 0;
        bool feed_done = false;
        bool read_paused = false;
        void* quote = nullptr;     /* curl_slist*                 */
    };

    static FtpService* self(void* p);

    int32_t open(void*, const TplcFtpOpenReq*, TplcFtpConnHandle*);
    int32_t connPoll(void*, TplcFtpConnHandle, TplcFtpConnInfo*);
    int32_t cmd(void*, TplcFtpConnHandle, const TplcFtpCmdReq*,
                TplcFtpTxnHandle*);
    int32_t txnPoll(void*, TplcFtpTxnHandle, TplcFtpTxnInfo*,
                    char*, uint32_t);
    int32_t xferBegin(void*, TplcFtpConnHandle, const TplcFtpXferReq*,
                      TplcFtpTxnHandle*);
    int32_t xferPoll(void*, TplcFtpTxnHandle, TplcFtpTxnInfo*,
                     uint8_t*, uint32_t);
    int32_t xferFeed(void*, TplcFtpTxnHandle, const uint8_t*, uint32_t);
    int32_t xferFinish(void*, TplcFtpTxnHandle);
    int32_t abort(void*, TplcFtpTxnHandle);
    int32_t connClose(void*, TplcFtpConnHandle);

    void pump();
    static size_t writeCb(char*, size_t, size_t, void*);
    static size_t readCb(char*, size_t, size_t, void*);
    void dropConn(Conn& c);
    void dropTxn(Txn& t);
    void unpauseRead(Txn& t, Conn& c);
    void unpauseWrite(Txn& t, Conn& c);
    void finishTxn(Txn& t);
    int32_t beginTxn(Conn& c, uint32_t ch, Txn t, TplcFtpTxnHandle* out);

    /* svc_ must stay the first data member: the service-table
       pointer handed to the vtable lambdas is &svc_, and self()
       recovers the FtpService* by treating it as `this`. */
    TplcFtpService svc_{};
    ClockFn clock_;
    void* clock_ctx_;
    void* multi_ = nullptr;        /* CURLM* (opaque)             */
    std::unordered_map<uint32_t, Conn> conns_;
    std::unordered_map<uint32_t, Txn> txns_;
    uint32_t next_conn_ = 1;
    uint32_t next_txn_ = 1;
};

} /* namespace tplc */

#endif /* TPLC_HOST_FTP_SERVICE_HPP */
