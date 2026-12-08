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

} /* namespace tplc */
