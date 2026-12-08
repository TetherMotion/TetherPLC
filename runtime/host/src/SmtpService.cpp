/* SmtpService.cpp — SMTP client service over libcurl.
 *
 * The wire protocol (EHLO, AUTH, MAIL/RCPT/DATA, dot-stuffing,
 * TLS/STARTTLS) is entirely libcurl's; this service is the
 * scan-bounded adapter: curl_multi is pumped nonblocking from
 * smtp_poll (and from feed paths after an unpause), so no socket
 * operation ever stalls the PLC scan.  The streaming ABI maps
 * onto CURLOPT_READFUNCTION with CURL_READFUNC_PAUSE flow control:
 * feed() fills a bounded buffer, the callback drains it and pauses
 * when the caller has not fed enough yet.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/SmtpService.hpp>

#include <cstring>
#include <cstdio>

#ifdef TPLC_SMTP_CURL
#include <curl/curl.h>
#endif

namespace tplc {

namespace {
constexpr uint64_t NS_PER_MS = 1000000ull;
constexpr size_t BODY_CAP = 4096;

/* copy a request string field into a NUL-terminated buffer,
   stripping CR/LF (header/command injection guard) */
void clean_str(const char* src, char* dst, size_t cap) {
    size_t n = 0;
    if (src) {
        for (const char* p = src; *p && n + 1 < cap; p++) {
            if (*p == '\r' || *p == '\n') continue;
            dst[n++] = *p;
        }
    }
    dst[n] = 0;
}
} /* namespace */

SmtpService* SmtpService::self(void* p) { return static_cast<SmtpService*>(p); }

#ifdef TPLC_SMTP_CURL

size_t SmtpService::readCb(char* buf, size_t size, size_t nitems, void* ud) {
    Txn* t = static_cast<Txn*>(ud);
    size_t cap = size * nitems;
    if (cap == 0) return 0;
    size_t n = 0;
    /* 1. header block */
    if (t->hdr_off < t->headers.size()) {
        size_t take = t->headers.size() - t->hdr_off;
        if (take > cap) take = cap;
        memcpy(buf, t->headers.data() + t->hdr_off, take);
        t->hdr_off += take;
        n += take;
        if (n == cap) return n;
    }
    /* 2. body feed buffer */
    if (t->body_len > 0 && n < cap) {
        size_t take = t->body_len < cap - n ? t->body_len : cap - n;
        memcpy(buf + n, t->body, take);
        n += take;
        t->body_len -= take;
        if (t->body_len > 0)
            memmove(t->body, t->body + take, t->body_len);
    }
    if (n > 0) return n;
    /* 3. drained: EOF only once the caller finished feeding */
    if (t->feed_done && t->hdr_off >= t->headers.size() &&
        t->body_len == 0)
        return 0;
    t->read_paused = true;
    return CURL_READFUNC_PAUSE;
}
#endif

SmtpService::SmtpService(ClockFn clock, void* clock_ctx)
    : clock_(clock), clock_ctx_(clock_ctx) {
    svc_.struct_size = sizeof(TplcSmtpService);
    svc_.abi_version = TPLC_SMTP_ABI_VERSION;
    svc_.host = this;
    svc_.smtp_begin = [](void* s, const TplcSmtpReq* r,
                         TplcSmtpHandle* o) {
        return self(s)->begin(s, r, o);
    };
    svc_.smtp_poll = [](void* s, TplcSmtpHandle h, TplcSmtpInfo* i) {
        return self(s)->poll(s, h, i);
    };
    svc_.smtp_feed = [](void* s, TplcSmtpHandle h, const uint8_t* b,
                        uint32_t l) {
        return self(s)->feed(s, h, b, l);
    };
    svc_.smtp_feed_finish = [](void* s, TplcSmtpHandle h) {
        return self(s)->feedFinish(s, h);
    };
    svc_.smtp_abort = [](void* s, TplcSmtpHandle h) {
        return self(s)->abort(s, h);
    };
#ifdef TPLC_SMTP_CURL
    multi_ = curl_multi_init();
#endif
}

SmtpService::~SmtpService() {
#ifdef TPLC_SMTP_CURL
    for (auto& kv : txns_) dropTxn(kv.second);
    if (multi_) curl_multi_cleanup(multi_);
#endif
}

bool SmtpService::active() const {
#ifdef TPLC_SMTP_CURL
    return multi_ != nullptr;
#else
    return false;
#endif
}

void SmtpService::dropTxn(Txn& t) {
#ifdef TPLC_SMTP_CURL
    if (t.easy) {
        if (multi_) curl_multi_remove_handle(multi_, t.easy);
        curl_easy_cleanup(t.easy);
        t.easy = nullptr;
    }
    if (t.rcpt) {
        curl_slist_free_all(t.rcpt);
        t.rcpt = nullptr;
    }
#else
    (void)t;
#endif
}

void SmtpService::pump() {
#ifdef TPLC_SMTP_CURL
    if (!multi_) return;
    int running = 0;
    curl_multi_perform(multi_, &running);
    /* harvest completions */
    for (;;) {
        int left = 0;
        CURLMsg* msg = curl_multi_info_read(multi_, &left);
        if (!msg) break;
        if (msg->msg != CURLMSG_DONE) continue;
        for (auto& kv : txns_) {
            if (kv.second.easy == msg->easy_handle &&
                !kv.second.result_ready) {
                kv.second.result = int(msg->data.result);
                kv.second.result_ready = true;
            }
        }
    }
#endif
}

void SmtpService::unpause(Txn& t) {
#ifdef TPLC_SMTP_CURL
    if (t.read_paused && t.easy) {
        t.read_paused = false;
        curl_easy_pause(t.easy, CURLPAUSE_CONT);
    }
#else
    (void)t;
#endif
}

int32_t SmtpService::begin(void*, const TplcSmtpReq* req,
                           TplcSmtpHandle* out) {
#ifdef TPLC_SMTP_CURL
    if (!multi_) return TPLC_SMTP_E_STATE;
    if (!req || !out) return TPLC_SMTP_E_PARAM;
    if (!req->from[0] || !req->to[0]) return TPLC_SMTP_E_PARAM;
    /* dotted-quad sanity (same as the legacy implementation) */
    {
        unsigned a, b, c, d;
        char tail;
        if (!req->host[0] ||
            sscanf(req->host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 ||
            a > 255 || b > 255 || c > 255 || d > 255)
            return TPLC_SMTP_E_PARAM;
    }

    char host[TPLC_SMTP_MAX_HOST], user[TPLC_SMTP_MAX_STR],
         pass[TPLC_SMTP_MAX_STR], from[TPLC_SMTP_MAX_STR],
         to[TPLC_SMTP_MAX_STR], subject[TPLC_SMTP_MAX_STR];
    clean_str(req->host, host, sizeof(host));
    clean_str(req->user, user, sizeof(user));
    clean_str(req->pass, pass, sizeof(pass));
    clean_str(req->from, from, sizeof(from));
    clean_str(req->to, to, sizeof(to));
    clean_str(req->subject, subject, sizeof(subject));

    uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : 30000;
    if (timeout_ms > 300000) timeout_ms = 300000;

    Txn t;
    t.easy = curl_easy_init();
    if (!t.easy) return TPLC_SMTP_E_IO;

    /* tls_mode: plaintext / required or opportunistic STARTTLS /
       implicit TLS; tls_flags relax certificate verification */
    char url[128];
    const uint16_t port = req->port ? req->port
                          : req->tls_mode == TPLC_SMTP_TLS_IMPLICIT
                              ? 465 : TPLC_SMTP_PORT;
    snprintf(url, sizeof(url), "%s://%s:%u",
             req->tls_mode == TPLC_SMTP_TLS_IMPLICIT ? "smtps" : "smtp",
             host, port);
    curl_easy_setopt(t.easy, CURLOPT_URL, url);
    curl_easy_setopt(t.easy, CURLOPT_MAIL_FROM, from);
    t.rcpt = curl_slist_append(nullptr, to);
    curl_easy_setopt(t.easy, CURLOPT_MAIL_RCPT, t.rcpt);
    if (user[0]) {
        curl_easy_setopt(t.easy, CURLOPT_USERNAME, user);
        curl_easy_setopt(t.easy, CURLOPT_PASSWORD, pass);
    }
    if (req->tls_mode == TPLC_SMTP_TLS_STARTTLS)
        curl_easy_setopt(t.easy, CURLOPT_USE_SSL, CURLUSESSL_ALL);
    else if (req->tls_mode == TPLC_SMTP_TLS_TRY)
        curl_easy_setopt(t.easy, CURLOPT_USE_SSL, CURLUSESSL_TRY);
    if (req->tls_flags & TPLC_SMTP_TLSF_SKIP_PEER_VERIFY)
        curl_easy_setopt(t.easy, CURLOPT_SSL_VERIFYPEER, 0L);
    if (req->tls_flags & TPLC_SMTP_TLSF_SKIP_HOST_VERIFY)
        curl_easy_setopt(t.easy, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(t.easy, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(t.easy, CURLOPT_TIMEOUT_MS, long(timeout_ms));
    curl_easy_setopt(t.easy, CURLOPT_CONNECTTIMEOUT_MS, long(timeout_ms));

    /* message stream: header block + caller-fed body */
    char hdr[1024];
    int hn = snprintf(hdr, sizeof(hdr),
                      "From: <%s>\r\n"
                      "To: <%s>\r\n"
                      "Subject: %s\r\n"
                      "MIME-Version: 1.0\r\n"
                      "Content-Type: text/plain; charset=us-ascii\r\n"
                      "\r\n",
                      from, to, subject);
    t.headers.assign(hdr, hn > 0 && size_t(hn) < sizeof(hdr)
                            ? size_t(hn) : sizeof(hdr) - 1);
    curl_easy_setopt(t.easy, CURLOPT_READFUNCTION, readCb);
    Txn* slot_probe = &t;   /* readdata is fixed after emplace */
    (void)slot_probe;

    uint32_t h = next_++;
    if (h == 0) h = next_++;
    uint64_t to_ns = uint64_t(timeout_ms) * NS_PER_MS;
    t.deadline_ns = clock_ ? clock_(clock_ctx_) + to_ns : 0;
    t.info.status = TPLC_SMTP_ST_PENDING;

    auto res = txns_.emplace(h, std::move(t));
    Txn& stored = res.first->second;
    curl_easy_setopt(stored.easy, CURLOPT_READDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_PRIVATE, reinterpret_cast<void*>(uintptr_t(h)));
    if (curl_multi_add_handle(multi_, stored.easy) != CURLM_OK) {
        dropTxn(stored);
        txns_.erase(res.first);
        return TPLC_SMTP_E_IO;
    }
    *out = h;
    pump();   /* get the transfer moving immediately */
    return TPLC_SMTP_OK;
#else
    (void)req; (void)out;
    return TPLC_SMTP_E_STATE;
#endif
}

int32_t SmtpService::poll(void*, TplcSmtpHandle h, TplcSmtpInfo* info) {
#ifdef TPLC_SMTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_SMTP_E_STATE;
    Txn& t = it->second;

    if (!t.finished) {
        pump();
        if (t.result_ready) {
            long resp = 0;
            curl_easy_getinfo(t.easy, CURLINFO_RESPONSE_CODE, &resp);
            if (resp > 0) t.info.resp_code = uint32_t(resp);
            switch (t.result) {
            case CURLE_OK:
                t.info.status = TPLC_SMTP_ST_OK;
                break;
            case CURLE_OPERATION_TIMEDOUT:
                t.info.status = TPLC_SMTP_ST_TIMEOUT;
                break;
            default:
                /* an SMTP error reply (4xx/5xx) is a protocol-level
                   failure; everything else is a transport error */
                if (resp >= 400) {
                    t.info.status = TPLC_SMTP_ST_FAIL;
                } else {
                    t.info.status = TPLC_SMTP_ST_ERROR;
                    t.info.err = t.result;
                }
                break;
            }
            t.finished = true;
        } else if (t.deadline_ns && clock_ &&
                   clock_(clock_ctx_) >= t.deadline_ns) {
            t.info.status = TPLC_SMTP_ST_TIMEOUT;
            t.finished = true;
        } else {
            /* streaming status: body bytes are still expected */
            t.info.status = t.feed_done ? TPLC_SMTP_ST_PENDING
                                        : TPLC_SMTP_ST_MORE;
        }
    }

    t.info.body_total = t.body_total;
    if (info) *info = t.info;
    if (t.finished) {
        dropTxn(t);
        txns_.erase(it);
    }
    return TPLC_SMTP_OK;
#else
    (void)h; (void)info;
    return TPLC_SMTP_E_STATE;
#endif
}

int32_t SmtpService::feed(void*, TplcSmtpHandle h, const uint8_t* buf,
                          uint32_t len) {
#ifdef TPLC_SMTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_SMTP_E_STATE;
    Txn& t = it->second;
    if (t.finished || t.feed_done) return TPLC_SMTP_E_STATE;
    if (!buf || len == 0) return 0;
    const size_t space = BODY_CAP - t.body_len;
    const size_t n = len < space ? len : space;
    if (n == 0) return 0;
    memcpy(t.body + t.body_len, buf, n);
    t.body_len += n;
    t.body_total += n;
    unpause(t);
    pump();
    return int32_t(n);
#else
    (void)h; (void)buf; (void)len;
    return TPLC_SMTP_E_STATE;
#endif
}

int32_t SmtpService::feedFinish(void*, TplcSmtpHandle h) {
#ifdef TPLC_SMTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_SMTP_E_STATE;
    Txn& t = it->second;
    t.feed_done = true;
    unpause(t);
    pump();
    return TPLC_SMTP_OK;
#else
    (void)h;
    return TPLC_SMTP_E_STATE;
#endif
}

int32_t SmtpService::abort(void*, TplcSmtpHandle h) {
#ifdef TPLC_SMTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_SMTP_E_STATE;
    dropTxn(it->second);
    txns_.erase(it);
    return TPLC_SMTP_OK;
#else
    (void)h;
    return TPLC_SMTP_E_STATE;
#endif
}

} /* namespace tplc */
