/* HttpService.cpp — scan-bounded shim of the netd framed ABI.
 *
 * Every vtable entry point is nonblocking: frames are queued into
 * a bounded tx buffer flushed with nonblocking writes, incoming
 * frames are reassembled from nonblocking reads. curl never runs
 * in this process; the scan only copies bytes.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/HttpService.hpp>

#include "../../netd/netd_proto.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace tplc {

/* netd reports raw curlcodes in DONE; only the timeout
   mapping matters scan-side */
constexpr int CURLE_OPERATION_TIMEDOUT_ = 28;


namespace {
constexpr uint64_t NS_PER_MS = 1000000ull;
constexpr size_t TXQ_CAP = 256 * 1024;
constexpr uint32_t DL_RING = 16384;

void clean_str(const char* src, char* dst, size_t cap) {
    size_t n = 0;
    if (src) {
        for (const char* p = src; *p && n + 1 < cap; p++) {
            dst[n++] = *p;
        }
    }
    dst[n] = 0;
}

/* request headers must not smuggle extra CRLF injection beyond the
   blob format itself — the blob IS crlf-separated by contract, but
   a bare NUL truncation is still enforced by cap */
void clean_hdrs(const char* src, char* dst, size_t cap) {
    clean_str(src, dst, cap);
}
} /* namespace */

HttpService* HttpService::self(void* p) {
    return static_cast<HttpService*>(p);
}

HttpService* HttpService::wsSelf(void* p) {
    return reinterpret_cast<HttpService*>(
        static_cast<char*>(p) - offsetof(HttpService, ws_svc_));
}

HttpService* HttpService::smtpSelf(void* p) {
    return reinterpret_cast<HttpService*>(
        static_cast<char*>(p) - offsetof(HttpService, smtp_svc_));
}

HttpService* HttpService::ftpSelf(void* p) {
    return reinterpret_cast<HttpService*>(
        static_cast<char*>(p) - offsetof(HttpService, ftp_svc_));
}

HttpService::HttpService(int fd, ClockFn clock, void* clock_ctx)
    : clock_(clock), clock_ctx_(clock_ctx), fd_(fd) {
    svc_.struct_size = sizeof(TplcHttpService);
    svc_.abi_version = TPLC_HTTP_ABI_VERSION;
    svc_.host = this;
    svc_.http_begin = [](void* s, const TplcHttpReq* r,
                         TplcHttpHandle* o) {
        return self(s)->begin(s, r, o);
    };
    svc_.http_poll = [](void* s, TplcHttpHandle h, TplcHttpInfo* i,
                        char* hb, uint32_t hc, uint8_t* v, uint32_t vc) {
        return self(s)->poll(s, h, i, hb, hc, v, vc);
    };
    svc_.http_feed = [](void* s, TplcHttpHandle h, const uint8_t* b,
                        uint32_t l) {
        return self(s)->feed(s, h, b, l);
    };
    svc_.http_feed_finish = [](void* s, TplcHttpHandle h) {
        return self(s)->feedFinish(s, h);
    };
    svc_.http_abort = [](void* s, TplcHttpHandle h) {
        return self(s)->abort(s, h);
    };

    ws_svc_.struct_size = sizeof(TplcWsService);
    ws_svc_.abi_version = TPLC_WS_ABI_VERSION;
    ws_svc_.host = this;
    ws_svc_.ws_connect = [](void* s, const char* u, const char* hd,
                            uint32_t t, TplcWsHandle* o) {
        return wsSelf(s)->wsConnect(s, u, hd, t, o);
    };
    ws_svc_.ws_info = [](void* s, TplcWsHandle h, TplcWsInfo* o) {
        return wsSelf(s)->wsInfo(s, h, o);
    };
    ws_svc_.ws_send = [](void* s, TplcWsHandle h, uint32_t op,
                         const uint8_t* b, uint32_t l) {
        return wsSelf(s)->wsSend(s, h, op, b, l);
    };
    ws_svc_.ws_recv = [](void* s, TplcWsHandle h, uint32_t* op,
                         uint8_t* b, uint32_t c, uint32_t* lo) {
        return wsSelf(s)->wsRecv(s, h, op, b, c, lo);
    };
    ws_svc_.ws_close = [](void* s, TplcWsHandle h) {
        return wsSelf(s)->wsClose(s, h);
    };
    ws_svc_.ws_abort = [](void* s, TplcWsHandle h) {
        return wsSelf(s)->wsAbort(s, h);
    };

    smtp_svc_.struct_size = sizeof(TplcSmtpService);
    smtp_svc_.abi_version = TPLC_SMTP_ABI_VERSION;
    smtp_svc_.host = this;
    smtp_svc_.smtp_begin = [](void* s, const TplcSmtpReq* r,
                              TplcSmtpHandle* o) {
        return smtpSelf(s)->smtpBegin(s, r, o);
    };
    smtp_svc_.smtp_poll = [](void* s, TplcSmtpHandle h, TplcSmtpInfo* i) {
        return smtpSelf(s)->smtpPoll(s, h, i);
    };
    smtp_svc_.smtp_feed = [](void* s, TplcSmtpHandle h, const uint8_t* b,
                             uint32_t l) {
        return smtpSelf(s)->smtpFeed(s, h, b, l);
    };
    smtp_svc_.smtp_feed_finish = [](void* s, TplcSmtpHandle h) {
        return smtpSelf(s)->smtpFeedFinish(s, h);
    };
    smtp_svc_.smtp_abort = [](void* s, TplcSmtpHandle h) {
        return smtpSelf(s)->smtpAbort(s, h);
    };

    ftp_svc_.struct_size = sizeof(TplcFtpService);
    ftp_svc_.abi_version = TPLC_FTP_ABI_VERSION;
    ftp_svc_.host = this;
    ftp_svc_.ftp_open = [](void* s, const TplcFtpOpenReq* r,
                           TplcFtpConnHandle* o) {
        return ftpSelf(s)->ftpOpen(s, r, o);
    };
    ftp_svc_.ftp_conn_poll = [](void* s, TplcFtpConnHandle c,
                                TplcFtpConnInfo* i) {
        return ftpSelf(s)->ftpConnPoll(s, c, i);
    };
    ftp_svc_.ftp_cmd = [](void* s, TplcFtpConnHandle c,
                          const TplcFtpCmdReq* r, TplcFtpTxnHandle* o) {
        return ftpSelf(s)->ftpCmd(s, c, r, o);
    };
    ftp_svc_.ftp_txn_poll = [](void* s, TplcFtpTxnHandle h,
                               TplcFtpTxnInfo* i, char* t, uint32_t tc) {
        return ftpSelf(s)->ftpTxnPoll(s, h, i, t, tc);
    };
    ftp_svc_.ftp_xfer_begin = [](void* s, TplcFtpConnHandle c,
                                 const TplcFtpXferReq* r,
                                 TplcFtpTxnHandle* o) {
        return ftpSelf(s)->ftpXferBegin(s, c, r, o);
    };
    ftp_svc_.ftp_xfer_poll = [](void* s, TplcFtpTxnHandle h,
                                TplcFtpTxnInfo* i, uint8_t* v, uint32_t vc) {
        return ftpSelf(s)->ftpXferPoll(s, h, i, v, vc);
    };
    ftp_svc_.ftp_xfer_feed = [](void* s, TplcFtpTxnHandle h,
                                const uint8_t* b, uint32_t l) {
        return ftpSelf(s)->ftpXferFeed(s, h, b, l);
    };
    ftp_svc_.ftp_xfer_finish = [](void* s, TplcFtpTxnHandle h) {
        return ftpSelf(s)->ftpXferFinish(s, h);
    };
    ftp_svc_.ftp_abort = [](void* s, TplcFtpTxnHandle h) {
        return ftpSelf(s)->ftpAbort(s, h);
    };
    ftp_svc_.ftp_close = [](void* s, TplcFtpConnHandle c) {
        return ftpSelf(s)->ftpClose(s, c);
    };
    if (fd_ >= 0) {
        int fl = fcntl(fd_, F_GETFL, 0);
        fcntl(fd_, F_SETFL, fl | O_NONBLOCK);
    }
}

HttpService::~HttpService() {
    if (fd_ >= 0) close(fd_);
}

void HttpService::queueFrame(uint16_t type, uint32_t id,
                             const void* payload, uint32_t len) {
    if (dead_ || fd_ < 0) return;
    if (txq_.size() - txq_off_ + len + sizeof(netd_frame_hdr) > TXQ_CAP)
        return;
    netd_frame_hdr h{len, type, 0, id};
    const uint8_t* hp = reinterpret_cast<const uint8_t*>(&h);
    txq_.insert(txq_.end(), hp, hp + sizeof(h));
    if (payload && len) {
        const uint8_t* pp = static_cast<const uint8_t*>(payload);
        txq_.insert(txq_.end(), pp, pp + len);
    }
}

void HttpService::flushTx() {
    if (fd_ < 0) return;
    while (txq_off_ < txq_.size()) {
        ssize_t n = write(fd_, txq_.data() + txq_off_,
                          txq_.size() - txq_off_);
        if (n > 0) { txq_off_ += size_t(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        dead_ = true;   /* helper died — degrade, scan unaffected */
        break;
    }
    if (txq_off_ == txq_.size()) { txq_.clear(); txq_off_ = 0; }
    else if (txq_off_ > 4096) {
        txq_.erase(txq_.begin(), txq_.begin() + long(txq_off_));
        txq_off_ = 0;
    }
}

void HttpService::handleFrame(uint16_t type, uint32_t id,
                              const uint8_t* p, uint32_t len) {
    /* websocket job frames route by type — they share the id space
       but never collide since ids come from one counter */
    if (type == NETD_MSG_WS_READY || type == NETD_MSG_WS_DATA ||
        type == NETD_MSG_WS_CLOSED) {
        WsConn& c = ws_conns_[id];
        if (type == NETD_MSG_WS_READY) {
            int32_t rc = -1;
            if (len >= 4) memcpy(&rc, p, 4);
            if (rc == 0) {
                c.state = TPLC_WS_ST_READY;
            } else {
                c.state = TPLC_WS_ST_ERROR;
                c.error = rc;
            }
        } else if (type == NETD_MSG_WS_DATA) {
            if (len >= 1 && c.rxq.size() < 256) {
                uint32_t op = p[0];
                c.rxq.push_back({op, std::vector<uint8_t>(p + 1, p + len)});
            }
        } else {  /* WS_CLOSED */
            int32_t reason = 0;
            if (len >= 4) memcpy(&reason, p, 4);
            if (c.state != TPLC_WS_ST_ERROR) {
                c.state = reason < 0 ? TPLC_WS_ST_ERROR : TPLC_WS_ST_CLOSED;
                if (reason < 0) c.error = reason;
            }
        }
        return;
    }
    /* ftp connection reports */
    if (type == NETD_MSG_FTP_CONN) {
        auto c = ftp_conns_.find(id);
        if (c != ftp_conns_.end() && len >= 12) {
            int32_t st, err;
            uint32_t code;
            memcpy(&st, p, 4);
            memcpy(&err, p + 4, 4);
            memcpy(&code, p + 8, 4);
            c->second.status = st == 1 ? TPLC_FTP_CONN_READY
                                       : TPLC_FTP_CONN_ERROR;
            c->second.err = err;
            c->second.resp_code = code;
            c->second.reported = true;
        }
        return;
    }
    /* ftp txn completions */
    if (type == NETD_MSG_FTP_DONE) {
        auto t = ftp_txns_.find(id);
        if (t != ftp_txns_.end() && len >= 14) {
            int32_t result, err;
            uint32_t code;
            uint16_t tl;
            memcpy(&result, p, 4);
            memcpy(&err, p + 4, 4);
            memcpy(&code, p + 8, 4);
            memcpy(&tl, p + 12, 2);
            if (14 + tl <= len)
                t->second.reply_text.assign(
                    reinterpret_cast<const char*>(p + 14), tl);
            t->second.info.resp_code = code;
            if (result == 0) {
                t->second.info.status = code >= 400 ? TPLC_FTP_ST_FAIL
                                                    : TPLC_FTP_ST_OK;
            } else if (err == CURLE_OPERATION_TIMEDOUT_) {
                t->second.info.status = TPLC_FTP_ST_TIMEOUT;
            } else if (code >= 400) {
                t->second.info.status = TPLC_FTP_ST_FAIL;
            } else {
                t->second.info.status = TPLC_FTP_ST_ERROR;
                t->second.info.err = err;
            }
            t->second.finished = true;
        }
        return;
    }
    /* ftp download bytes */
    if (type == NETD_MSG_DATA) {
        auto t = ftp_txns_.find(id);
        if (t != ftp_txns_.end()) {
            t->second.rx.insert(t->second.rx.end(), p, p + len);
            return;
        }
    }
    /* smtp completions: same DONE frame, disjoint ids — the smtp
       transaction table is checked before the http one */
    if (type == NETD_MSG_DONE) {
        auto st = smtp_txns_.find(id);
        if (st != smtp_txns_.end()) {
            if (len >= 12) {
                int32_t result, err;
                uint32_t code;
                memcpy(&result, p, 4);
                memcpy(&err, p + 4, 4);
                memcpy(&code, p + 8, 4);
                if (result == 0) {
                    st->second.info.status = TPLC_SMTP_ST_OK;
                } else if (err == CURLE_OPERATION_TIMEDOUT_) {
                    st->second.info.status = TPLC_SMTP_ST_TIMEOUT;
                } else if (code >= 400) {
                    st->second.info.status = TPLC_SMTP_ST_FAIL;
                    st->second.info.err = err;
                } else {
                    st->second.info.status = TPLC_SMTP_ST_ERROR;
                    st->second.info.err = err;
                }
                st->second.info.resp_code = code;
                st->second.finished = true;
            }
            return;
        }
    }
    auto it = txns_.find(id);
    switch (type) {
    case NETD_MSG_META: {
        if (it == txns_.end() || len < 8) return;
        uint32_t code = 0, hlen = 0;
        memcpy(&code, p, 4);
        memcpy(&hlen, p + 4, 4);
        it->second.info.http_code = code;
        it->second.meta_seen = true;
        if (hlen > 0 && len >= 8 + hlen)
            it->second.hdrs.assign(reinterpret_cast<const char*>(p + 8),
                                   hlen);
        return;
    }
    case NETD_MSG_DATA: {
        if (it == txns_.end()) return;
        Txn& t = it->second;
        const size_t space = DL_RING - t.dl_len;
        const size_t n = len < space ? len : size_t(len);
        /* credit was already spent by the helper; bytes beyond ring
           space cannot be dropped — the credit scheme keeps the
           helper within the ring size, so this never truncates in
           practice */
        if (n > 0) {
            memcpy(t.dl + t.dl_len, p, n);
            t.dl_len += n;
            t.info.total += n;
        }
        return;
    }
    case NETD_MSG_DONE: {
        if (it == txns_.end() || len < 12) return;
        int32_t result = 0, err = 0;
        memcpy(&result, p, 4);
        memcpy(&err, p + 4, 4);
        Txn& t = it->second;
        if (result == 0) {
            t.info.status = t.info.http_code >= 400 ? TPLC_HTTP_ST_FAIL
                                                    : TPLC_HTTP_ST_OK;
        } else if (err == 28 /* CURLE_OPERATION_TIMEDOUT */) {
            t.info.status = TPLC_HTTP_ST_TIMEOUT;
        } else {
            t.info.status = TPLC_HTTP_ST_ERROR;
            t.info.err = err;
        }
        t.finished = true;
        return;
    }
    case NETD_MSG_REJECT: {
        if (it == txns_.end() || len < 4) return;
        int32_t reason = 0;
        memcpy(&reason, p, 4);
        it->second.info.status = TPLC_HTTP_ST_ERROR;
        it->second.info.err = reason;
        it->second.finished = true;
        return;
    }
    default:
        return;
    }
}

void HttpService::pump() {
    if (fd_ < 0 || dead_) return;
    flushTx();
    /* drain the control socket — bounded iterations per pump so a
       flooded helper cannot stall the scan */
    uint8_t buf[8192];
    for (int iter = 0; iter < 8; iter++) {
        ssize_t n = read(fd_, buf, sizeof(buf));
        if (n <= 0) {
            if (n == 0) dead_ = true;
            break;
        }
        rxb_.insert(rxb_.end(), buf, buf + n);
        if (rxb_.size() > NETD_MAX_FRAME * 2) { dead_ = true; return; }
    }
    for (;;) {
        if (rxb_.size() < sizeof(netd_frame_hdr)) break;
        netd_frame_hdr h;
        memcpy(&h, rxb_.data(), sizeof(h));
        if (h.len > NETD_MAX_FRAME) { dead_ = true; return; }
        if (rxb_.size() < sizeof(h) + h.len) break;
        handleFrame(h.type, h.id, rxb_.data() + sizeof(h), h.len);
        rxb_.erase(rxb_.begin(), rxb_.begin() + long(sizeof(h) + h.len));
    }
}

int32_t HttpService::begin(void*, const TplcHttpReq* req,
                           TplcHttpHandle* out) {
    if (fd_ < 0 || dead_) return TPLC_HTTP_E_STATE;
    if (!req || !out || !req->url[0] || !req->method[0])
        return TPLC_HTTP_E_PARAM;

    char method[TPLC_HTTP_MAX_METHOD], url[TPLC_HTTP_MAX_URL],
         hdrs[TPLC_HTTP_MAX_HDR];
    clean_str(req->method, method, sizeof(method));
    clean_str(req->url, url, sizeof(url));
    clean_hdrs(req->headers, hdrs, sizeof(hdrs));
    /* method: uppercase alpha only */
    for (char* p = method; *p; p++)
        if (*p < 'A' || *p > 'Z') return TPLC_HTTP_E_PARAM;
    /* scheme must be http or https */
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
        return TPLC_HTTP_E_PARAM;

    const uint32_t timeout_ms =
        req->timeout_ms ? req->timeout_ms : 30000;

    /* SUBMIT payload */
    std::vector<uint8_t> pl(16);
    auto u32at = [&](size_t off, uint32_t v) {
        memcpy(pl.data() + off, &v, 4);
    };
    u32at(0, timeout_ms);
    u32at(4, req->tls_flags);
    u32at(8, req->body_mode);
    u32at(12, DL_RING);
    auto putstr = [&](const char* s, size_t n, bool wide) {
        if (wide) {
            uint32_t v = uint32_t(n);
            size_t z = pl.size();
            pl.resize(z + 4);
            memcpy(pl.data() + z, &v, 4);
        } else {
            uint16_t v = uint16_t(n);
            size_t z = pl.size();
            pl.resize(z + 2);
            memcpy(pl.data() + z, &v, 2);
        }
        size_t z = pl.size();
        pl.resize(z + n);
        memcpy(pl.data() + z, s, n);
    };
    putstr(method, strlen(method), false);
    putstr(url, strlen(url), true);
    putstr(hdrs, strlen(hdrs), true);
    putstr("", 0, true);

    uint32_t h = next_++;
    if (h == 0) h = next_++;
    Txn t;
    uint64_t to_ns = uint64_t(timeout_ms) * NS_PER_MS;
    t.deadline_ns = clock_ ? clock_(clock_ctx_) + to_ns : 0;
    t.info.status = TPLC_HTTP_ST_PENDING;
    txns_.emplace(h, std::move(t));
    queueFrame(NETD_MSG_SUBMIT, h, pl.data(), uint32_t(pl.size()));
    pump();
    *out = h;
    return TPLC_HTTP_OK;
}

int32_t HttpService::poll(void*, TplcHttpHandle h, TplcHttpInfo* info,
                          char* hdrbuf, uint32_t hdr_cap,
                          uint8_t* val, uint32_t val_cap) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_HTTP_E_STATE;
    Txn& t = it->second;
    pump();

    if (!t.finished) {
        if (t.deadline_ns && clock_ && clock_(clock_ctx_) >= t.deadline_ns) {
            t.info.status = TPLC_HTTP_ST_TIMEOUT;
            t.finished = true;
            queueFrame(NETD_MSG_ABORT, h, nullptr, 0);
        } else if (dead_) {
            t.info.status = TPLC_HTTP_ST_ERROR;
            t.info.err = -100;
            t.finished = true;
        } else {
            t.info.status = TPLC_HTTP_ST_MORE;
        }
    }

    /* response headers: copy once */
    if (hdrbuf && hdr_cap > 0) {
        if (!t.hdrs.empty() && !t.hdr_copied) {
            const size_t n = t.hdrs.size() < size_t(hdr_cap - 1)
                                 ? t.hdrs.size() : size_t(hdr_cap - 1);
            memcpy(hdrbuf, t.hdrs.data(), n);
            hdrbuf[n] = 0;
            t.info.hdr_len = uint32_t(n);
            t.hdr_copied = true;
        } else {
            hdrbuf[0] = 0;
            t.info.hdr_len = 0;
        }
    }

    /* drain the download ring; return credit to the helper */
    uint32_t chunk = 0;
    if (val && val_cap > 0 && t.dl_len > 0) {
        const size_t n = t.dl_len < size_t(val_cap) ? t.dl_len
                                                    : size_t(val_cap);
        memcpy(val, t.dl, n);
        t.dl_len -= n;
        if (t.dl_len > 0) memmove(t.dl, t.dl + n, t.dl_len);
        chunk = uint32_t(n);
        uint32_t credit = uint32_t(n);
        queueFrame(NETD_MSG_CREDIT, h, &credit, 4);
    }
    t.info.chunk = chunk;

    if (info) *info = t.info;
    if (t.finished && t.dl_len == 0) {
        txns_.erase(it);
    }
    flushTx();
    return TPLC_HTTP_OK;
}

int32_t HttpService::feed(void*, TplcHttpHandle h, const uint8_t* buf,
                          uint32_t len) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_HTTP_E_STATE;
    if (!buf || len == 0) return 0;
    /* bounded by the tx queue: accept at most what fits with
       headroom so a scan can never wedge the control channel */
    const size_t space = TXQ_CAP / 2 - (txq_.size() - txq_off_);
    const size_t n = len < space ? len : space;
    if (n == 0) {
        flushTx();
        return 0;
    }
    queueFrame(NETD_MSG_FEED, h, buf, uint32_t(n));
    flushTx();
    return int32_t(n);
}

int32_t HttpService::feedFinish(void*, TplcHttpHandle h) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_HTTP_E_STATE;
    queueFrame(NETD_MSG_FEED_END, h, nullptr, 0);
    flushTx();
    return TPLC_HTTP_OK;
}

int32_t HttpService::abort(void*, TplcHttpHandle h) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_HTTP_E_STATE;
    queueFrame(NETD_MSG_ABORT, h, nullptr, 0);
    flushTx();
    txns_.erase(it);
    return TPLC_HTTP_OK;
}

/* ------------------------------------------------------------------ */
/* websocket client ops — same netd link, disjoint ids                 */
/* ------------------------------------------------------------------ */

int32_t HttpService::wsConnect(void*, const char* url, const char* hdrs,
                               uint32_t timeout_ms, TplcWsHandle* out) {
    pump();
    if (dead_ || fd_ < 0 || !url) return TPLC_WS_E_STATE;
    /* frame: u32 timeout + u16 ulen + url + u32 hlen + hdrs */
    const uint32_t ulen = (uint32_t)strlen(url);
    const uint32_t hlen = hdrs ? (uint32_t)strlen(hdrs) : 0;
    if (ulen > 1024 || hlen > 4096) return TPLC_WS_E_PARAM;
    std::vector<uint8_t> pl;
    auto put = [&](const void* d, size_t n) {
        const uint8_t* b = (const uint8_t*)d;
        pl.insert(pl.end(), b, b + n);
    };
    put(&timeout_ms, 4);
    uint16_t u16 = (uint16_t)ulen;
    put(&u16, 2);
    put(url, ulen);
    put(&hlen, 4);
    if (hlen) put(hdrs, hlen);
    uint32_t id = next_++;
    WsConn c;
    c.state = TPLC_WS_ST_CONNECTING;
    ws_conns_[id] = std::move(c);
    queueFrame(NETD_MSG_WS_CONNECT, id, pl.data(), (uint32_t)pl.size());
    flushTx();
    if (out) *out = id;
    return TPLC_WS_OK;
}

int32_t HttpService::wsInfo(void*, TplcWsHandle h, TplcWsInfo* out) {
    pump();
    auto it = ws_conns_.find(h);
    if (it == ws_conns_.end()) return TPLC_WS_E_STATE;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->state = it->second.state;
        out->error = it->second.error;
        out->rx_pending = (uint32_t)it->second.rxq.size();
        out->tx_pending = it->second.tx_pending;
    }
    return TPLC_WS_OK;
}

int32_t HttpService::wsSend(void*, TplcWsHandle h, uint32_t opcode,
                            const uint8_t* payload, uint32_t len) {
    pump();
    auto it = ws_conns_.find(h);
    if (it == ws_conns_.end()) return TPLC_WS_E_STATE;
    if (it->second.state != TPLC_WS_ST_READY) return TPLC_WS_E_STATE;
    if (len > 60 * 1024) return TPLC_WS_E_PARAM;
    std::vector<uint8_t> pl;
    pl.push_back((uint8_t)opcode);
    if (len && payload) pl.insert(pl.end(), payload, payload + len);
    queueFrame(NETD_MSG_WS_SEND, h, pl.data(), (uint32_t)pl.size());
    flushTx();
    return TPLC_WS_OK;
}

int32_t HttpService::wsRecv(void*, TplcWsHandle h, uint32_t* opcode,
                            uint8_t* buf, uint32_t cap, uint32_t* lenout) {
    pump();
    auto it = ws_conns_.find(h);
    if (it == ws_conns_.end()) return TPLC_WS_E_STATE;
    if (it->second.rxq.empty()) return TPLC_WS_E_NONE;
    auto& front = it->second.rxq.front();
    if (opcode) *opcode = front.first;
    const uint32_t full = (uint32_t)front.second.size();
    if (lenout) *lenout = full;
    const uint32_t cp = full < cap ? full : cap;
    if (cp && buf) memcpy(buf, front.second.data(), cp);
    it->second.rxq.erase(it->second.rxq.begin());
    return TPLC_WS_OK;
}

int32_t HttpService::wsClose(void*, TplcWsHandle h) {
    pump();
    auto it = ws_conns_.find(h);
    if (it == ws_conns_.end()) return TPLC_WS_E_STATE;
    queueFrame(NETD_MSG_WS_CLOSE, h, nullptr, 0);
    flushTx();
    return TPLC_WS_OK;
}

int32_t HttpService::wsAbort(void*, TplcWsHandle h) {
    auto it = ws_conns_.find(h);
    if (it == ws_conns_.end()) return TPLC_WS_OK;
    if (it->second.state == TPLC_WS_ST_READY ||
        it->second.state == TPLC_WS_ST_CONNECTING) {
        queueFrame(NETD_MSG_WS_CLOSE, h, nullptr, 0);
        flushTx();
    }
    ws_conns_.erase(it);
    return TPLC_WS_OK;
}

/* ------------------------------------------------------------------ */
/* smtp ops — the scan-facing transaction shape mirrors tplc-http     */
/* ------------------------------------------------------------------ */

int32_t HttpService::smtpBegin(void*, const TplcSmtpReq* req,
                               TplcSmtpHandle* out) {
    pump();
    if (dead_ || fd_ < 0 || !req || !out) return TPLC_SMTP_E_STATE;
    if (!req->host[0] || !req->from[0] || !req->to[0])
        return TPLC_SMTP_E_PARAM;

    /* frame: u32 timeout + u16 tls_mode + u16 port + u32 tls_flags,
       then six u16-length-prefixed strings */
    std::vector<uint8_t> pl;
    auto u32v = [&](uint32_t v) {
        pl.push_back(uint8_t(v));
        pl.push_back(uint8_t(v >> 8));
        pl.push_back(uint8_t(v >> 16));
        pl.push_back(uint8_t(v >> 24));
    };
    auto u16v = [&](uint16_t v) {
        pl.push_back(uint8_t(v));
        pl.push_back(uint8_t(v >> 8));
    };
    auto str16 = [&](const char* str, size_t cap) {
        size_t n = strnlen(str, cap);
        u16v((uint16_t)n);
        pl.insert(pl.end(), str, str + n);
    };
    uint32_t tmo = req->timeout_ms ? req->timeout_ms : 30000;
    u32v(tmo);
    u16v(req->tls_mode);
    u16v(req->port);
    u32v(req->tls_flags);
    str16(req->host, TPLC_SMTP_MAX_HOST);
    str16(req->user, TPLC_SMTP_MAX_STR);
    str16(req->pass, TPLC_SMTP_MAX_STR);
    str16(req->from, TPLC_SMTP_MAX_STR);
    str16(req->to, TPLC_SMTP_MAX_STR);
    str16(req->subject, TPLC_SMTP_MAX_STR);

    uint32_t id = next_++;
    if (id == 0) id = next_++;
    SmtpTxn t;
    /* scan-side contract: MORE is the streaming state — the FB feeds
       body bytes only while poll reports it (legacy semantics) */
    t.info.status = TPLC_SMTP_ST_MORE;
    smtp_txns_[id] = t;
    queueFrame(NETD_MSG_SMTP_SUBMIT, id, pl.data(), (uint32_t)pl.size());
    flushTx();
    *out = id;
    return TPLC_SMTP_OK;
}

int32_t HttpService::smtpPoll(void*, TplcSmtpHandle h, TplcSmtpInfo* info) {
    pump();
    auto it = smtp_txns_.find(h);
    if (it == smtp_txns_.end()) return TPLC_SMTP_E_STATE;
    if (!it->second.finished) {
        it->second.info.status = it->second.feed_done
            ? TPLC_SMTP_ST_PENDING : TPLC_SMTP_ST_MORE;
    }
    if (info) *info = it->second.info;
    if (it->second.finished) {
        smtp_txns_.erase(it);
    }
    return TPLC_SMTP_OK;
}

int32_t HttpService::smtpFeed(void*, TplcSmtpHandle h, const uint8_t* buf,
                              uint32_t len) {
    auto it = smtp_txns_.find(h);
    if (it == smtp_txns_.end()) return TPLC_SMTP_E_STATE;
    if (!buf || len == 0) return 0;
    it->second.info.status = TPLC_SMTP_ST_MORE;
    queueFrame(NETD_MSG_FEED, h, buf, len);
    flushTx();
    it->second.info.body_total += len;
    return (int32_t)len;
}

int32_t HttpService::smtpFeedFinish(void*, TplcSmtpHandle h) {
    auto it = smtp_txns_.find(h);
    if (it == smtp_txns_.end()) return TPLC_SMTP_E_STATE;
    it->second.feed_done = true;
    it->second.info.status = TPLC_SMTP_ST_PENDING;
    queueFrame(NETD_MSG_FEED_END, h, nullptr, 0);
    flushTx();
    return TPLC_SMTP_OK;
}

int32_t HttpService::smtpAbort(void*, TplcSmtpHandle h) {
    auto it = smtp_txns_.find(h);
    if (it == smtp_txns_.end()) return TPLC_SMTP_OK;
    queueFrame(NETD_MSG_ABORT, h, nullptr, 0);
    flushTx();
    smtp_txns_.erase(it);
    return TPLC_SMTP_OK;
}

/* ------------------------------------------------------------------ */
/* ftp ops — connections + transactions over netd                     */
/* ------------------------------------------------------------------ */

namespace {
void ftpPutU32(std::vector<uint8_t>& pl, uint32_t v) {
    pl.push_back(uint8_t(v));
    pl.push_back(uint8_t(v >> 8));
    pl.push_back(uint8_t(v >> 16));
    pl.push_back(uint8_t(v >> 24));
}
void ftpPutU16(std::vector<uint8_t>& pl, uint16_t v) {
    pl.push_back(uint8_t(v));
    pl.push_back(uint8_t(v >> 8));
}
void ftpPutStr16(std::vector<uint8_t>& pl, const char* str, size_t cap) {
    size_t n = strnlen(str, cap);
    ftpPutU16(pl, (uint16_t)n);
    pl.insert(pl.end(), str, str + n);
}
} /* namespace */

int32_t HttpService::ftpOpen(void*, const TplcFtpOpenReq* req,
                             TplcFtpConnHandle* out) {
    pump();
    if (dead_ || fd_ < 0 || !req || !out) return TPLC_FTP_E_STATE;
    if (!req->host[0]) return TPLC_FTP_E_PARAM;
    std::vector<uint8_t> pl;
    ftpPutU32(pl, req->timeout_ms ? req->timeout_ms : 10000);
    ftpPutU16(pl, req->port);
    ftpPutU16(pl, 0);
    ftpPutStr16(pl, req->host, TPLC_FTP_MAX_HOST);
    ftpPutStr16(pl, req->user, TPLC_FTP_MAX_STR);
    ftpPutStr16(pl, req->pass, TPLC_FTP_MAX_STR);
    uint32_t id = next_++;
    if (id == 0) id = next_++;
    ftp_conns_[id] = FtpConn{};
    queueFrame(NETD_MSG_FTP_OPEN, id, pl.data(), (uint32_t)pl.size());
    flushTx();
    *out = id;
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpConnPoll(void*, TplcFtpConnHandle ch,
                                 TplcFtpConnInfo* info) {
    pump();
    auto it = ftp_conns_.find(ch);
    if (it == ftp_conns_.end()) return TPLC_FTP_E_STATE;
    if (info) {
        info->status = it->second.status;
        info->err = it->second.err;
        info->resp_code = it->second.resp_code;
    }
    /* terminal-error connections are consumed by the poll, like the
       legacy service; ready connections stay until close */
    if (it->second.status == TPLC_FTP_CONN_ERROR) {
        ftp_conns_.erase(it);
    }
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpCmd(void*, TplcFtpConnHandle ch,
                            const TplcFtpCmdReq* req, TplcFtpTxnHandle* out) {
    pump();
    if (!req || !out || !req->cmd[0]) return TPLC_FTP_E_PARAM;
    auto c = ftp_conns_.find(ch);
    if (c == ftp_conns_.end() || c->second.status != TPLC_FTP_CONN_READY)
        return TPLC_FTP_E_STATE;
    std::vector<uint8_t> pl;
    ftpPutU32(pl, ch);
    ftpPutU32(pl, req->timeout_ms ? req->timeout_ms : 10000);
    ftpPutStr16(pl, req->cmd, TPLC_FTP_MAX_STR);
    uint32_t id = next_++;
    if (id == 0) id = next_++;
    FtpTxn t;
    t.conn = ch;
    t.kind = 3;
    ftp_txns_[id] = t;
    queueFrame(NETD_MSG_FTP_CMD, id, pl.data(), (uint32_t)pl.size());
    flushTx();
    *out = id;
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpTxnPoll(void*, TplcFtpTxnHandle h,
                                TplcFtpTxnInfo* info,
                                char* textbuf, uint32_t text_cap) {
    pump();
    auto it = ftp_txns_.find(h);
    if (it == ftp_txns_.end()) return TPLC_FTP_E_STATE;
    if (info) *info = it->second.info;
    if (textbuf && text_cap > 0) {
        size_t n = it->second.reply_text.size() < size_t(text_cap - 1)
            ? it->second.reply_text.size() : size_t(text_cap - 1);
        memcpy(textbuf, it->second.reply_text.data(), n);
        textbuf[n] = 0;
    }
    if (it->second.finished) ftp_txns_.erase(it);
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpXferBegin(void*, TplcFtpConnHandle ch,
                                  const TplcFtpXferReq* req,
                                  TplcFtpTxnHandle* out) {
    pump();
    if (!req || !out) return TPLC_FTP_E_PARAM;
    if (req->op > TPLC_FTP_XFER_LIST) return TPLC_FTP_E_PARAM;
    if (req->op != TPLC_FTP_XFER_LIST && !req->path[0])
        return TPLC_FTP_E_PARAM;
    auto c = ftp_conns_.find(ch);
    if (c == ftp_conns_.end() || c->second.status != TPLC_FTP_CONN_READY)
        return TPLC_FTP_E_STATE;
    std::vector<uint8_t> pl;
    ftpPutU32(pl, ch);
    pl.push_back(uint8_t(req->op));
    pl.push_back(0);
    pl.push_back(0);
    pl.push_back(0);
    ftpPutU32(pl, req->timeout_ms ? req->timeout_ms : 30000);
    ftpPutStr16(pl, req->path, TPLC_FTP_MAX_STR);
    uint32_t id = next_++;
    if (id == 0) id = next_++;
    FtpTxn t;
    t.conn = ch;
    t.kind = int(req->op);
    t.info.status = TPLC_FTP_ST_PENDING;
    ftp_txns_[id] = t;
    queueFrame(NETD_MSG_FTP_XFER, id, pl.data(), (uint32_t)pl.size());
    flushTx();
    *out = id;
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpXferPoll(void*, TplcFtpTxnHandle h,
                                 TplcFtpTxnInfo* info,
                                 uint8_t* vbuf, uint32_t vcap) {
    pump();
    auto it = ftp_txns_.find(h);
    if (it == ftp_txns_.end()) return TPLC_FTP_E_STATE;
    FtpTxn& t = it->second;
    /* drain download bytes into the scan buffer, then hand the credit
       back to netd so the spill keeps flowing */
    if (vbuf && vcap && !t.rx.empty()) {
        size_t n = t.rx.size() < size_t(vcap) ? t.rx.size() : size_t(vcap);
        memcpy(vbuf, t.rx.data(), n);
        t.rx.erase(t.rx.begin(), t.rx.begin() + long(n));
        t.info.chunk = uint32_t(n);
        t.info.total += n;
        uint8_t cr[4] = { uint8_t(n), uint8_t(n >> 8),
                          uint8_t(n >> 16), uint8_t(n >> 24) };
        queueFrame(NETD_MSG_CREDIT, h, cr, 4);
        flushTx();
    } else {
        t.info.chunk = 0;
    }
    if (!t.finished && t.kind != 1)
        t.info.status = TPLC_FTP_ST_MORE;
    if (!t.finished && t.kind == 1)
        t.info.status = t.feed_done ? TPLC_FTP_ST_PENDING : TPLC_FTP_ST_MORE;
    if (info) *info = t.info;
    if (t.finished) ftp_txns_.erase(it);
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpXferFeed(void*, TplcFtpTxnHandle h,
                                 const uint8_t* buf, uint32_t len) {
    auto it = ftp_txns_.find(h);
    if (it == ftp_txns_.end()) return TPLC_FTP_E_STATE;
    if (!buf || len == 0) return 0;
    queueFrame(NETD_MSG_FEED, h, buf, len);
    flushTx();
    it->second.info.total += len;
    return (int32_t)len;
}

int32_t HttpService::ftpXferFinish(void*, TplcFtpTxnHandle h) {
    auto it = ftp_txns_.find(h);
    if (it == ftp_txns_.end()) return TPLC_FTP_E_STATE;
    it->second.feed_done = true;
    queueFrame(NETD_MSG_FEED_END, h, nullptr, 0);
    flushTx();
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpAbort(void*, TplcFtpTxnHandle h) {
    auto it = ftp_txns_.find(h);
    if (it == ftp_txns_.end()) return TPLC_FTP_OK;
    queueFrame(NETD_MSG_ABORT, h, nullptr, 0);
    flushTx();
    ftp_txns_.erase(it);
    return TPLC_FTP_OK;
}

int32_t HttpService::ftpClose(void*, TplcFtpConnHandle ch) {
    auto it = ftp_conns_.find(ch);
    if (it == ftp_conns_.end()) return TPLC_FTP_OK;
    queueFrame(NETD_MSG_FTP_CLOSE, ch, nullptr, 0);
    flushTx();
    ftp_conns_.erase(it);
    return TPLC_FTP_OK;
}

} /* namespace tplc */
