/* SmtpService.hpp — SMTP client service over libcurl.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_SMTP_SERVICE_HPP
#define TPLC_HOST_SMTP_SERVICE_HPP

#include <tplc/tplc_smtp.h>

#include <cstdint>
#include <string>
#include <unordered_map>

typedef void CURL;
typedef void CURLM;
struct curl_slist;

namespace tplc {

class SmtpService {
public:
    using ClockFn = uint64_t (*)(void*);

    explicit SmtpService(ClockFn clock = nullptr, void* clock_ctx = nullptr);
    ~SmtpService();

    const TplcSmtpService& table() const { return svc_; }

    /* false when built without libcurl: getService("tplc-smtp")
       then returns nullptr (same pattern as tplc-mqtt). */
    bool active() const;

private:
    struct Txn {
        CURL* easy = nullptr;
        struct curl_slist* rcpt = nullptr;
        bool finished = false;
        bool feed_done = false;
        TplcSmtpInfo info{};
        /* message stream: header block then the bounded body feed
           buffer, drained by the curl read callback */
        std::string headers;
        size_t hdr_off = 0;
        uint8_t body[4096]{};
        size_t body_len = 0;
        bool read_paused = false;
        uint64_t body_total = 0;
        uint64_t deadline_ns = 0;
        int result = 0;          /* CURLcode once completed       */
        bool result_ready = false;
    };

    static SmtpService* self(void* p);

    int32_t begin(void*, const TplcSmtpReq*, TplcSmtpHandle*);
    int32_t poll(void*, TplcSmtpHandle, TplcSmtpInfo*);
    int32_t feed(void*, TplcSmtpHandle, const uint8_t*, uint32_t);
    int32_t feedFinish(void*, TplcSmtpHandle);
    int32_t abort(void*, TplcSmtpHandle);

    static size_t readCb(char* buf, size_t size, size_t nitems, void* ud);
    void dropTxn(Txn& t);
    void pump();                 /* nonblocking curl_multi drive */
    void unpause(Txn& t);

    /* svc_ must stay the first data member: the service-table
       pointer handed to the vtable lambdas is &svc_, and self()
       recovers the SmtpService* by treating it as `this`. */
    TplcSmtpService svc_{};
    ClockFn clock_;
    void* clock_ctx_;
    CURLM* multi_ = nullptr;
    std::unordered_map<uint32_t, Txn> txns_;
    uint32_t next_ = 1;
};

} /* namespace tplc */

#endif /* TPLC_HOST_SMTP_SERVICE_HPP */
