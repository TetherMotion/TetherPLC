/* FtpService.cpp — FTP client service over libcurl.
 *
 * The wire protocol (USER/PASS login, PASV/EPSV data connection
 * management, TYPE sequencing, transfer state machine) is entirely
 * libcurl's; this service is the scan-bounded adapter, same pattern
 * as SmtpService: curl_multi is pumped nonblocking from the poll
 * paths, so no socket operation ever stalls the PLC scan.
 *
 * ABI mapping:
 *  - ftp_open runs a NOBODY probe transfer that forces TCP connect
 *    + login; ftp_conn_poll reports PENDING until it completes.
 *  - ftp_cmd runs the raw command as a POSTQUOTE under CURLOPT_NOBODY
 *    (libcurl sends it verbatim; the final reply code/text surface
 *    through CURLINFO_RESPONSE_CODE + the debug capture).
 *  - ftp_xfer_begin RETR/LIST streams through CURLOPT_WRITEFUNCTION
 *    into a bounded ring drained by ftp_xfer_poll (CURL_WRITEFUNC_PAUSE
 *    backpressure); STOR streams out of a ring fed by ftp_xfer_feed
 *    through CURLOPT_READFUNCTION (CURL_READFUNC_PAUSE).
 *  - one easy handle per connection, so libcurl reuses the control
 *    connection across commands/transfers exactly like the legacy
 *    hand-rolled implementation.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/FtpService.hpp>

#include <cstring>
#include <cstdio>

#ifdef TPLC_FTP_CURL
#include <curl/curl.h>
#include <tether/automation/ftp/Ftp.hpp>
#endif

namespace tplc {

namespace {
constexpr uint64_t NS_PER_MS = 1000000ull;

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

/* minimal URL-path escaping: space, %, #, ? and control bytes */
std::string url_escape(const char* path) {
    std::string out;
    for (const char* p = path; *p; p++) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == ' ' || c == '%' || c == '#' || c == '?' || c < 0x20) {
            char esc[4];
            snprintf(esc, sizeof(esc), "%%%02X", c);
            out += esc;
        } else {
            out += char(c);
        }
    }
    return out;
}
} /* namespace */

FtpService* FtpService::self(void* p) { return static_cast<FtpService*>(p); }

#ifdef TPLC_FTP_CURL

namespace {

/* debug capture: control replies arrive as CURLINFO_HEADER_IN.
   The easy handle is per-connection; the conn's active txn owns
   the capture. */
int debugCb(CURL*, curl_infotype type, char* data, size_t size, void* ud) {
    if (type != CURLINFO_HEADER_IN) return 0;
    auto* cap = static_cast<std::string*>(ud);
    if (cap) cap->append(data, size);
    return 0;
}

/* extract the last complete reply line (final digit-digit-digit-space
   line) from the captured control text */
void parse_reply(const std::string& cap, uint32_t* code,
                 char* text, size_t text_cap) {
    namespace ftpc = tether::automation::ftp;
    *code = 0;
    text[0] = 0;
    size_t pos = 0;
    while (pos < cap.size()) {
        size_t nl = cap.find('\n', pos);
        if (nl == std::string::npos) break;
        size_t len = nl - pos;
        if (len > 0 && cap[pos + len - 1] == '\r') len--;
        char line[300];
        if (len < sizeof(line)) {
            memcpy(line, cap.data() + pos, len);
            line[len] = 0;
            if (ftpc::replyFinal(line)) {
                *code = ftpc::replyCode(line);
                ftpc::replyText(line, text, text_cap);
            }
        }
        pos = nl + 1;
    }
}

} /* namespace */

size_t FtpService::writeCb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Txn* t = static_cast<Txn*>(ud);
    const size_t len = size * nmemb;
    const size_t space = sizeof(t->dl) - t->dl_len;
    if (len <= space) {
        memcpy(t->dl + t->dl_len, ptr, len);
        t->dl_len += len;
        t->info.total += len;
        return len;
    }
    /* ring full: pause the transfer until the scan drains it */
    t->write_paused = true;
    return CURL_WRITEFUNC_PAUSE;
}

size_t FtpService::readCb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Txn* t = static_cast<Txn*>(ud);
    const size_t cap = size * nmemb;
    if (cap == 0) return 0;
    if (t->up_len > 0) {
        const size_t n = t->up_len < cap ? t->up_len : cap;
        memcpy(ptr, t->up, n);
        t->up_len -= n;
        if (t->up_len > 0) memmove(t->up, t->up + n, t->up_len);
        t->info.total += n;
        return n;
    }
    if (t->feed_done) return 0;   /* EOF */
    t->read_paused = true;
    return CURL_READFUNC_PAUSE;
}

#endif

FtpService::FtpService(ClockFn clock, void* clock_ctx)
    : clock_(clock), clock_ctx_(clock_ctx) {
    svc_.struct_size = sizeof(TplcFtpService);
    svc_.abi_version = TPLC_FTP_ABI_VERSION;
    svc_.host = this;
    svc_.ftp_open = [](void* s, const TplcFtpOpenReq* r,
                       TplcFtpConnHandle* o) {
        return self(s)->open(s, r, o);
    };
    svc_.ftp_conn_poll = [](void* s, TplcFtpConnHandle ch,
                            TplcFtpConnInfo* i) {
        return self(s)->connPoll(s, ch, i);
    };
    svc_.ftp_cmd = [](void* s, TplcFtpConnHandle ch,
                      const TplcFtpCmdReq* r, TplcFtpTxnHandle* o) {
        return self(s)->cmd(s, ch, r, o);
    };
    svc_.ftp_txn_poll = [](void* s, TplcFtpTxnHandle h,
                           TplcFtpTxnInfo* i, char* t, uint32_t tc) {
        return self(s)->txnPoll(s, h, i, t, tc);
    };
    svc_.ftp_xfer_begin = [](void* s, TplcFtpConnHandle ch,
                             const TplcFtpXferReq* r,
                             TplcFtpTxnHandle* o) {
        return self(s)->xferBegin(s, ch, r, o);
    };
    svc_.ftp_xfer_poll = [](void* s, TplcFtpTxnHandle h,
                            TplcFtpTxnInfo* i, uint8_t* v, uint32_t vc) {
        return self(s)->xferPoll(s, h, i, v, vc);
    };
    svc_.ftp_xfer_feed = [](void* s, TplcFtpTxnHandle h,
                            const uint8_t* b, uint32_t l) {
        return self(s)->xferFeed(s, h, b, l);
    };
    svc_.ftp_xfer_finish = [](void* s, TplcFtpTxnHandle h) {
        return self(s)->xferFinish(s, h);
    };
    svc_.ftp_abort = [](void* s, TplcFtpTxnHandle h) {
        return self(s)->abort(s, h);
    };
    svc_.ftp_close = [](void* s, TplcFtpConnHandle ch) {
        return self(s)->connClose(s, ch);
    };
#ifdef TPLC_FTP_CURL
    multi_ = curl_multi_init();
#endif
}

FtpService::~FtpService() {
#ifdef TPLC_FTP_CURL
    for (auto& kv : conns_) dropConn(kv.second);
    if (multi_) curl_multi_cleanup(static_cast<CURLM*>(multi_));
#endif
}

bool FtpService::active() const {
#ifdef TPLC_FTP_CURL
    return multi_ != nullptr;
#else
    return false;
#endif
}

void FtpService::dropConn(Conn& c) {
#ifdef TPLC_FTP_CURL
    if (c.easy) {
        if (multi_)
            curl_multi_remove_handle(static_cast<CURLM*>(multi_),
                                     static_cast<CURL*>(c.easy));
        curl_easy_cleanup(static_cast<CURL*>(c.easy));
        c.easy = nullptr;
    }
#else
    (void)c;
#endif
}

void FtpService::dropTxn(Txn& t) {
#ifdef TPLC_FTP_CURL
    if (t.quote) {
        curl_slist_free_all(static_cast<curl_slist*>(t.quote));
        t.quote = nullptr;
    }
#else
    (void)t;
#endif
}

void FtpService::pump() {
#ifdef TPLC_FTP_CURL
    if (!multi_) return;
    CURLM* multi = static_cast<CURLM*>(multi_);
    int running = 0;
    curl_multi_perform(multi, &running);
    for (;;) {
        int left = 0;
        CURLMsg* msg = curl_multi_info_read(multi, &left);
        if (!msg) break;
        if (msg->msg != CURLMSG_DONE) continue;
        for (auto& kv : conns_) {
            Conn& c = kv.second;
            if (c.easy != msg->easy_handle) continue;
            /* a completed easy handle stays attached until removed;
               detach now so the next txn can re-add it */
            curl_multi_remove_handle(multi, static_cast<CURL*>(c.easy));
            if (!c.probe_done) {
                c.probe_done = true;
                c.probe_result = int(msg->data.result);
                long resp = 0;
                curl_easy_getinfo(static_cast<CURL*>(c.easy),
                                  CURLINFO_RESPONSE_CODE, &resp);
                c.resp_code = uint32_t(resp);
                if (msg->data.result == CURLE_OK) {
                    c.ready = true;
                } else {
                    c.failed = true;
                    c.err = int(msg->data.result);
                }
            } else if (c.active_txn != 0) {
                auto tit = txns_.find(c.active_txn);
                if (tit != txns_.end() && !tit->second.result_ready) {
                    tit->second.result = int(msg->data.result);
                    tit->second.result_ready = true;
                }
            }
        }
    }
#endif
}

void FtpService::unpauseRead(Txn& t, Conn& c) {
#ifdef TPLC_FTP_CURL
    if (t.read_paused && c.easy) {
        t.read_paused = false;
        curl_easy_pause(static_cast<CURL*>(c.easy), CURLPAUSE_CONT);
    }
#else
    (void)t; (void)c;
#endif
}

void FtpService::unpauseWrite(Txn& t, Conn& c) {
#ifdef TPLC_FTP_CURL
    if (t.write_paused && c.easy) {
        t.write_paused = false;
        curl_easy_pause(static_cast<CURL*>(c.easy), CURLPAUSE_RECV_CONT);
    }
#else
    (void)t; (void)c;
#endif
}

int32_t FtpService::open(void*, const TplcFtpOpenReq* req,
                         TplcFtpConnHandle* out) {
#ifdef TPLC_FTP_CURL
    if (!multi_) return TPLC_FTP_E_STATE;
    if (!req || !out) return TPLC_FTP_E_PARAM;
    {
        unsigned a, b, c, d;
        char tail;
        if (!req->host[0] ||
            sscanf(req->host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 ||
            a > 255 || b > 255 || c > 255 || d > 255)
            return TPLC_FTP_E_PARAM;
    }
    char host[TPLC_FTP_MAX_HOST], user[TPLC_FTP_MAX_STR],
         pass[TPLC_FTP_MAX_STR];
    clean_str(req->host, host, sizeof(host));
    clean_str(req->user, user, sizeof(user));
    clean_str(req->pass, pass, sizeof(pass));
    const uint16_t port = req->port ? req->port : TPLC_FTP_PORT;
    const uint32_t timeout_ms =
        req->timeout_ms ? req->timeout_ms : 10000;

    Conn c;
    c.easy = curl_easy_init();
    if (!c.easy) return TPLC_FTP_E_IO;
    CURL* easy = static_cast<CURL*>(c.easy);

    char url[64];
    snprintf(url, sizeof(url), "ftp://%s:%u/", host, port);
    c.base_url = url;
    curl_easy_setopt(easy, CURLOPT_URL, url);
    if (user[0]) {
        curl_easy_setopt(easy, CURLOPT_USERNAME, user);
        curl_easy_setopt(easy, CURLOPT_PASSWORD, pass);
    }
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, long(timeout_ms));
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, long(timeout_ms));
    curl_easy_setopt(easy, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(easy, CURLOPT_DEBUGFUNCTION, debugCb);
    /* login probe: NOBODY on the root forces connect+login+PWD */
    curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    uint64_t to_ns = uint64_t(timeout_ms) * NS_PER_MS;
    c.deadline_ns = clock_ ? clock_(clock_ctx_) + to_ns : 0;

    uint32_t h = next_conn_++;
    if (h == 0) h = next_conn_++;
    auto res = conns_.emplace(h, std::move(c));
    Conn& stored = res.first->second;
    /* the debug capture slot is rewired per txn; during the probe
       it points nowhere (nullptr target) */
    curl_easy_setopt(static_cast<CURL*>(stored.easy), CURLOPT_DEBUGDATA,
                     nullptr);
    if (curl_multi_add_handle(static_cast<CURLM*>(multi_),
                              static_cast<CURL*>(stored.easy)) != CURLM_OK) {
        dropConn(stored);
        conns_.erase(res.first);
        return TPLC_FTP_E_IO;
    }
    *out = h;
    pump();
    return TPLC_FTP_OK;
#else
    (void)req; (void)out;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::connPoll(void*, TplcFtpConnHandle ch,
                             TplcFtpConnInfo* info) {
#ifdef TPLC_FTP_CURL
    auto it = conns_.find(ch);
    if (it == conns_.end()) return TPLC_FTP_E_STATE;
    Conn& c = it->second;
    pump();

    TplcFtpConnInfo out{};
    if (!c.probe_done) {
        if (c.deadline_ns && clock_ && clock_(clock_ctx_) >= c.deadline_ns) {
            c.probe_done = true;
            c.failed = true;
            c.err = CURLE_OPERATION_TIMEDOUT;
            out.status = TPLC_FTP_CONN_ERROR;
            out.err = c.err;
        } else {
            out.status = TPLC_FTP_CONN_PENDING;
        }
    } else if (c.ready) {
        out.status = TPLC_FTP_CONN_READY;
    } else {
        out.status = TPLC_FTP_CONN_ERROR;
        out.err = c.err;
    }
    out.resp_code = c.resp_code;
    if (info) *info = out;
    return TPLC_FTP_OK;
#else
    (void)ch; (void)info;
    return TPLC_FTP_E_STATE;
#endif
}

/* shared transfer-launch helper: the easy handle is per-conn and
   reconfigured per transaction; exactly one txn per conn at a time */
int32_t FtpService::beginTxn(Conn& c, uint32_t ch, Txn t,
                             TplcFtpTxnHandle* out) {
#ifdef TPLC_FTP_CURL
    (void)ch;
    uint32_t h = next_txn_++;
    if (h == 0) h = next_txn_++;
    t.conn = ch;
    t.info.status = TPLC_FTP_ST_PENDING;
    auto res = txns_.emplace(h, std::move(t));
    Txn& stored = res.first->second;
    CURL* easy = static_cast<CURL*>(c.easy);

    curl_easy_setopt(easy, CURLOPT_DEBUGDATA, &stored.reply);
    /* both streaming callbacks bind to the stable map node before
       the handle enters the multi; the wrong-direction callback
       never fires */
    if (stored.is_xfer) {
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, writeCb);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, &stored);
        curl_easy_setopt(easy, CURLOPT_READDATA, &stored);
    } else {
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, nullptr);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, nullptr);
    }

    if (curl_multi_add_handle(static_cast<CURLM*>(multi_), easy) != CURLM_OK) {
        dropTxn(stored);
        txns_.erase(res.first);
        return TPLC_FTP_E_IO;
    }
    c.active_txn = h;
    *out = h;
    pump();
    return TPLC_FTP_OK;
#else
    (void)c; (void)ch; (void)out;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::cmd(void*, TplcFtpConnHandle ch,
                        const TplcFtpCmdReq* req, TplcFtpTxnHandle* out) {
#ifdef TPLC_FTP_CURL
    if (!multi_) return TPLC_FTP_E_STATE;
    if (!req || !out || !req->cmd[0]) return TPLC_FTP_E_PARAM;
    auto it = conns_.find(ch);
    if (it == conns_.end()) return TPLC_FTP_E_STATE;
    Conn& c = it->second;
    if (!c.ready) return TPLC_FTP_E_STATE;
    if (c.active_txn != 0) return TPLC_FTP_E_BUSY;

    char raw[TPLC_FTP_MAX_STR];
    clean_str(req->cmd, raw, sizeof(raw));
    if (!raw[0]) return TPLC_FTP_E_PARAM;
    const uint32_t timeout_ms =
        req->timeout_ms ? req->timeout_ms : 10000;

    Txn t;
    t.quote = curl_slist_append(nullptr, raw);
    if (!t.quote) return TPLC_FTP_E_IO;
    uint64_t to_ns = uint64_t(timeout_ms) * NS_PER_MS;
    t.deadline_ns = clock_ ? clock_(clock_ctx_) + to_ns : 0;

    CURL* easy = static_cast<CURL*>(c.easy);
    /* root URL + NOBODY: no data transfer; the command rides as a
       post-transfer quote which libcurl sends verbatim */
    curl_easy_setopt(easy, CURLOPT_URL, c.base_url.c_str());
    curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(easy, CURLOPT_UPLOAD, 0L);
    curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, nullptr);
    curl_easy_setopt(easy, CURLOPT_POSTQUOTE,
                     static_cast<curl_slist*>(t.quote));
    curl_easy_setopt(easy, CURLOPT_READFUNCTION, nullptr);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, long(timeout_ms));
    return beginTxn(c, ch, std::move(t), out);
#else
    (void)ch; (void)req; (void)out;
    return TPLC_FTP_E_STATE;
#endif
}

void FtpService::finishTxn(Txn& t) {
#ifdef TPLC_FTP_CURL
    parse_reply(t.reply, &t.info.resp_code, t.text, sizeof(t.text));
    switch (t.result) {
    case CURLE_OK:
        t.info.status = t.info.resp_code >= 400 ? TPLC_FTP_ST_FAIL
                                                : TPLC_FTP_ST_OK;
        break;
    case CURLE_OPERATION_TIMEDOUT:
        t.info.status = TPLC_FTP_ST_TIMEOUT;
        break;
    case CURLE_QUOTE_ERROR:
        /* the server rejected the command with 4xx/5xx — that is a
           protocol-level failure, not a transport error */
        if (t.info.resp_code >= 400) {
            t.info.status = TPLC_FTP_ST_FAIL;
        } else {
            t.info.status = TPLC_FTP_ST_ERROR;
            t.info.err = t.result;
        }
        break;
    default:
        /* transfer-level FTP rejections surface the reply code */
        if (t.info.resp_code >= 400) {
            t.info.status = TPLC_FTP_ST_FAIL;
        } else {
            t.info.status = TPLC_FTP_ST_ERROR;
            t.info.err = t.result;
        }
        break;
    }
#else
    (void)t;
#endif
}

int32_t FtpService::txnPoll(void*, TplcFtpTxnHandle h,
                            TplcFtpTxnInfo* info,
                            char* textbuf, uint32_t text_cap) {
#ifdef TPLC_FTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_FTP_E_STATE;
    Txn& t = it->second;

    if (!t.finished) {
        pump();
        if (t.result_ready) {
            finishTxn(t);
            t.finished = true;
        } else if (t.deadline_ns && clock_ &&
                   clock_(clock_ctx_) >= t.deadline_ns) {
            t.info.status = TPLC_FTP_ST_TIMEOUT;
            t.finished = true;
        }
    }

    if (info) *info = t.info;
    if (textbuf && text_cap > 0) {
        const size_t n = strlen(t.text) < size_t(text_cap - 1)
                             ? strlen(t.text) : size_t(text_cap - 1);
        memcpy(textbuf, t.text, n);
        textbuf[n] = 0;
    }
    if (t.finished) {
        auto cit = conns_.find(t.conn);
        if (cit != conns_.end()) cit->second.active_txn = 0;
        dropTxn(t);
        txns_.erase(it);
    }
    return TPLC_FTP_OK;
#else
    (void)h; (void)info; (void)textbuf; (void)text_cap;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::xferBegin(void*, TplcFtpConnHandle ch,
                              const TplcFtpXferReq* req,
                              TplcFtpTxnHandle* out) {
#ifdef TPLC_FTP_CURL
    if (!multi_) return TPLC_FTP_E_STATE;
    if (!req || !out || !req->path[0]) return TPLC_FTP_E_PARAM;
    if (req->op > TPLC_FTP_XFER_LIST) return TPLC_FTP_E_PARAM;
    auto it = conns_.find(ch);
    if (it == conns_.end()) return TPLC_FTP_E_STATE;
    Conn& c = it->second;
    if (!c.ready) return TPLC_FTP_E_STATE;
    if (c.active_txn != 0) return TPLC_FTP_E_BUSY;

    char path[TPLC_FTP_MAX_STR];
    clean_str(req->path, path, sizeof(path));
    if (!path[0]) return TPLC_FTP_E_PARAM;
    const uint32_t timeout_ms =
        req->timeout_ms ? req->timeout_ms : 30000;

    Txn t;
    t.is_xfer = true;
    uint64_t to_ns = uint64_t(timeout_ms) * NS_PER_MS;
    t.deadline_ns = clock_ ? clock_(clock_ctx_) + to_ns : 0;

    CURL* easy = static_cast<CURL*>(c.easy);
    std::string url = c.base_url;
    /* strip trailing slash from base, append escaped path */
    if (!url.empty() && url.back() == '/') url.pop_back();
    std::string esc = url_escape(path);
    if (req->op == TPLC_FTP_XFER_LIST) {
        if (esc.empty() || esc.back() != '/') esc += '/';
        url += esc;
    } else {
        url += esc;
    }
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_POSTQUOTE, nullptr);
    curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, nullptr);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, long(timeout_ms));
    if (req->op == TPLC_FTP_XFER_STOR) {
        curl_easy_setopt(easy, CURLOPT_NOBODY, 0L);
        curl_easy_setopt(easy, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(easy, CURLOPT_READFUNCTION, readCb);
    } else {
        curl_easy_setopt(easy, CURLOPT_NOBODY, 0L);
        curl_easy_setopt(easy, CURLOPT_UPLOAD, 0L);
        curl_easy_setopt(easy, CURLOPT_READFUNCTION, nullptr);
    }
    return beginTxn(c, ch, std::move(t), out);
#else
    (void)ch; (void)req; (void)out;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::xferPoll(void*, TplcFtpTxnHandle h,
                             TplcFtpTxnInfo* info,
                             uint8_t* val, uint32_t val_cap) {
#ifdef TPLC_FTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_FTP_E_STATE;
    Txn& t = it->second;
    auto cit = conns_.find(t.conn);
    if (cit == conns_.end()) return TPLC_FTP_E_STATE;
    Conn& c = cit->second;

    if (!t.finished) {
        pump();
        if (t.result_ready) {
            finishTxn(t);
            /* a download that ended in error still drains whatever
               arrived, but the terminal status stands */
            t.finished = true;
        } else if (t.deadline_ns && clock_ &&
                   clock_(clock_ctx_) >= t.deadline_ns) {
            t.info.status = TPLC_FTP_ST_TIMEOUT;
            t.finished = true;
        } else {
            t.info.status = TPLC_FTP_ST_MORE;
        }
    }

    /* drain the download ring */
    uint32_t chunk = 0;
    if (val && val_cap > 0 && t.dl_len > 0) {
        const size_t n = t.dl_len < size_t(val_cap) ? t.dl_len
                                                    : size_t(val_cap);
        memcpy(val, t.dl, n);
        t.dl_len -= n;
        if (t.dl_len > 0) memmove(t.dl, t.dl + n, t.dl_len);
        chunk = uint32_t(n);
        unpauseWrite(t, c);
    }
    t.info.chunk = chunk;
    if (!t.finished) pump();

    if (info) *info = t.info;
    if (t.finished && t.dl_len == 0) {
        /* fully drained: retire the txn */
        c.active_txn = 0;
        dropTxn(t);
        txns_.erase(it);
    } else if (t.finished) {
        /* keep the txn until the remaining bytes are drained, but
           present the terminal status */
    }
    return TPLC_FTP_OK;
#else
    (void)h; (void)info; (void)val; (void)val_cap;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::xferFeed(void*, TplcFtpTxnHandle h,
                             const uint8_t* buf, uint32_t len) {
#ifdef TPLC_FTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_FTP_E_STATE;
    Txn& t = it->second;
    if (t.finished || t.feed_done) return TPLC_FTP_E_STATE;
    if (!buf || len == 0) return 0;
    const size_t space = sizeof(t.up) - t.up_len;
    const size_t n = len < space ? len : space;
    if (n == 0) return 0;
    memcpy(t.up + t.up_len, buf, n);
    t.up_len += n;
    auto cit = conns_.find(t.conn);
    if (cit != conns_.end()) unpauseRead(t, cit->second);
    pump();
    return int32_t(n);
#else
    (void)h; (void)buf; (void)len;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::xferFinish(void*, TplcFtpTxnHandle h) {
#ifdef TPLC_FTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_FTP_E_STATE;
    Txn& t = it->second;
    t.feed_done = true;
    auto cit = conns_.find(t.conn);
    if (cit != conns_.end()) unpauseRead(t, cit->second);
    pump();
    return TPLC_FTP_OK;
#else
    (void)h;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::abort(void*, TplcFtpTxnHandle h) {
#ifdef TPLC_FTP_CURL
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_FTP_E_STATE;
    Txn& t = it->second;
    auto cit = conns_.find(t.conn);
    if (cit != conns_.end()) {
        Conn& c = cit->second;
        if (c.easy)
            curl_multi_remove_handle(static_cast<CURLM*>(multi_),
                                     static_cast<CURL*>(c.easy));
        c.active_txn = 0;
    }
    dropTxn(t);
    txns_.erase(it);
    return TPLC_FTP_OK;
#else
    (void)h;
    return TPLC_FTP_E_STATE;
#endif
}

int32_t FtpService::connClose(void*, TplcFtpConnHandle ch) {
#ifdef TPLC_FTP_CURL
    auto it = conns_.find(ch);
    if (it == conns_.end()) return TPLC_FTP_E_STATE;
    /* abort any outstanding txn on this connection */
    if (it->second.active_txn != 0) {
        auto tit = txns_.find(it->second.active_txn);
        if (tit != txns_.end()) {
            dropTxn(tit->second);
            txns_.erase(tit);
        }
    }
    dropConn(it->second);
    conns_.erase(it);
    return TPLC_FTP_OK;
#else
    (void)ch;
    return TPLC_FTP_E_STATE;
#endif
}

} /* namespace tplc */
