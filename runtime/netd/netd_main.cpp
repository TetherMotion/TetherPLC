/* netd_main.cpp — tplc-netd: the out-of-sandbox network helper.
 *
 * Spawned by tether-plc/-sim BEFORE installSandbox over a
 * SOCK_STREAM socketpair; speaks the framed ABI of netd_proto.h
 * and executes HTTP(S) jobs with libcurl. Deliberately small and
 * fixed: no dynamic loading, no config files, no scripting —
 * the whole network/TLS attack surface of the PLC runtime is
 * confined to this process.
 *
 * Single-threaded: poll() on the control socket with a timeout
 * clamped from curl_multi_timeout; curl_multi_perform is never
 * starved and control frames are handled within milliseconds.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "netd_proto.h"
#include "netd_engine.hpp"

#include <curl/curl.h>

#include <tether/automation/ocpp/WsFrame.hpp>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <map>
#include <atomic>
#include <unordered_map>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr size_t SPILL_CAP = 256 * 1024;
constexpr size_t TXQ_CAP = 512 * 1024;

/* ---------------- framed control IO ---------------- */

int ctrl_fd = -1;
std::vector<uint8_t> txq;       /* pending output bytes            */
size_t txq_off = 0;
uint8_t rxb[NETD_MAX_FRAME];
size_t rx_len = 0;

void queue_frame(uint16_t type, uint32_t id, const void* payload,
                 uint32_t len) {
    if (txq.size() - txq_off + len + sizeof(netd_frame_hdr) > TXQ_CAP)
        return;   /* helper overload: drop — the job will time out */
    netd_frame_hdr h{len, type, 0, id};
    const uint8_t* hp = reinterpret_cast<const uint8_t*>(&h);
    txq.insert(txq.end(), hp, hp + sizeof(h));
    if (payload && len) {
        const uint8_t* pp = static_cast<const uint8_t*>(payload);
        txq.insert(txq.end(), pp, pp + len);
    }
}

/* returns bytes written or -1; never blocks */
ssize_t flush_txq() {
    while (txq_off < txq.size()) {
        ssize_t n = write(ctrl_fd, txq.data() + txq_off,
                          txq.size() - txq_off);
        if (n > 0) { txq_off += size_t(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return -1;
    }
    if (txq_off == txq.size()) { txq.clear(); txq_off = 0; }
    else if (txq_off > 4096) {
        txq.erase(txq.begin(), txq.begin() + long(txq_off));
        txq_off = 0;
    }
    return 0;
}

/* ---------------- jobs ---------------- */

/* ---- minimal SHA1 (RFC 3174) for the RFC6455 accept digest ---- */
struct Sha1 {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t len = 0;
    uint8_t buf[64]{};
    size_t n = 0;
    static uint32_t rol(uint32_t v, int b) { return (v << b) | (v >> (32 - b)); }
    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = uint32_t(p[i*4]) << 24 | uint32_t(p[i*4+1]) << 16 |
                   uint32_t(p[i*4+2]) << 8 | p[i*4+3];
        for (int i = 16; i < 80; i++)
            w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void add(const uint8_t* p, size_t nbytes) {
        len += nbytes;
        while (nbytes) {
            size_t take = 64 - n < nbytes ? 64 - n : nbytes;
            memcpy(buf + n, p, take);
            n += take; p += take; nbytes -= take;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    void finish(uint8_t out[20]) {
        uint64_t bits = len * 8;
        uint8_t one = 0x80;
        add(&one, 1);
        uint8_t zero = 0;
        while (n != 56) add(&zero, 1);
        uint8_t lb[8];
        for (int i = 0; i < 8; i++) lb[i] = uint8_t(bits >> (56 - i * 8));
        add(lb, 8);
        for (int i = 0; i < 5; i++) {
            out[i*4]   = uint8_t(h[i] >> 24);
            out[i*4+1] = uint8_t(h[i] >> 16);
            out[i*4+2] = uint8_t(h[i] >> 8);
            out[i*4+3] = uint8_t(h[i]);
        }
    }
};

std::string b64encode(const uint8_t* d, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = uint32_t(d[i]) << 16;
        if (i + 1 < n) v |= uint32_t(d[i+1]) << 8;
        if (i + 2 < n) v |= d[i+2];
        out += T[(v >> 18) & 63];
        out += T[(v >> 12) & 63];
        out += i + 1 < n ? T[(v >> 6) & 63] : '=';
        out += i + 2 < n ? T[v & 63] : '=';
    }
    return out;
}

std::string ws_accept_key(const std::string& key) {
    Sha1 s;
    std::string cat = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    s.add(reinterpret_cast<const uint8_t*>(cat.data()), cat.size());
    uint8_t dig[20];
    s.finish(dig);
    return b64encode(dig, 20);
}

/* websocket job states */
enum WsState {
    WS_CONNECTING = 1,   /* curl connect-only in flight        */
    WS_HS_SEND    = 2,   /* writing the upgrade request        */
    WS_HS_RECV    = 3,   /* reading the 101 response           */
    WS_STREAM     = 4,   /* framed websocket traffic           */
    WS_DRAIN      = 5,   /* close handshake — flush then die   */
};

struct Job {
    CURL* easy = nullptr;
    curl_slist* hdrs = nullptr;
    /* response header capture (reset per status line) */
    std::string hdr_cap;
    bool hdr_done = false;
    bool meta_sent = false;
    uint32_t http_code = 0;
    /* download: spill ring + credit */
    std::vector<uint8_t> spill;
    uint32_t credit = 0;
    bool write_paused = false;
    bool finishing = false;
    bool done_sent = false;
    int result = 0;
    /* upload: feed ring */
    std::vector<uint8_t> up;
    bool feed_end = false;
    bool read_paused = false;
    bool streaming_body = false;

    /* websocket extension — kind 1 jobs live here after the
       connect-only curl phase completes */
    int kind = 0;              /* 0 = http transfer, 1 = websocket */
    int ws_state = 0;
    curl_socket_t ws_sock = CURL_SOCKET_BAD;
    std::string ws_outq;       /* outbound bytes (handshake, frames) */
    std::vector<uint8_t> ws_inbuf;   /* unparsed inbound bytes  */
    std::vector<uint8_t> ws_msgbuf;  /* fragmentation reassembly */
    uint8_t ws_msg_opcode = 0;
    std::string ws_hsbuf;      /* upgrade response capture      */
    std::string ws_key;        /* Sec-WebSocket-Key we sent     */
    uint64_t ws_deadline_ms = 0;
    bool ws_ready_sent = false;
    curl_slist* smtp_noexp = nullptr;   /* Expect: suppression list  */
};

/* connect-only worker state — the single-interface connect runs in
   a thread so a slow/dead target never stalls the netd poll loop;
   bounded by the connect timeout.  Lives outside Job because atomics
   and threads are not assignable. */
struct ConnWork {
    std::thread thr;
    std::atomic<int> rc{-1};   /* -1 in flight, else CURLcode     */
    CURL* easy = nullptr;
    bool abandoned = false;    /* job died while connecting       */
};
static std::unordered_map<uint32_t, ConnWork> ws_connecting;

/* CA bundle override — libcurl itself ignores SSL_CERT_FILE (the
   curl CLI implements that convention in the tool, not the library);
   netd adopts it so operators can point at an internal/home CA for
   both https and wss verification. */
static std::string g_cainfo;
static void apply_tls_env(CURL* e) {
    if (!g_cainfo.empty())
        curl_easy_setopt(e, CURLOPT_CAINFO, g_cainfo.c_str());
}

std::unordered_map<uint32_t, Job> jobs;
CURLM* multi = nullptr;

size_t write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t len = size * nmemb;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
    if (j->spill.size() + len > SPILL_CAP) {
        j->write_paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    j->spill.insert(j->spill.end(), p, p + len);
    return len;
}

size_t read_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t cap = size * nmemb;
    if (cap == 0) return 0;
    if (!j->up.empty()) {
        const size_t n = j->up.size() < cap ? j->up.size() : cap;
        memcpy(ptr, j->up.data(), n);
        j->up.erase(j->up.begin(), j->up.begin() + long(n));
        return n;
    }
    if (j->feed_end) return 0;
    j->read_paused = true;
    return CURL_READFUNC_PAUSE;
}

size_t header_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    Job* j = static_cast<Job*>(ud);
    const size_t len = size * nmemb;
    if (len >= 5 && memcmp(ptr, "HTTP/", 5) == 0) {
        j->hdr_cap.clear();   /* new response block — keep the last */
        j->hdr_done = false;
    } else if (len == 2 && memcmp(ptr, "\r\n", 2) == 0) {
        j->hdr_done = true;
    }
    if (j->hdr_cap.size() + len < 8192)
        j->hdr_cap.append(ptr, len);
    return len;
}

/* drain spill -> DATA frames within credit */
void drain_job(Job& j, uint32_t id) {
    while (!j.spill.empty() && j.credit > 0) {
        size_t n = j.spill.size() < size_t(j.credit)
                       ? j.spill.size() : size_t(j.credit);
        if (n > 61440) n = 61440;   /* stay well under frame cap */
        queue_frame(NETD_MSG_DATA, id, j.spill.data(), uint32_t(n));
        j.credit -= uint32_t(n);
        j.spill.erase(j.spill.begin(), j.spill.begin() + long(n));
    }
    if (!j.spill.empty() && j.credit == 0 && j.write_paused) {
        /* wait for credit — already paused */
    } else if (j.write_paused && j.spill.size() < SPILL_CAP / 2) {
        j.write_paused = false;
        curl_easy_pause(j.easy, CURLPAUSE_RECV_CONT);
    }
    (void)id;
    /* completion: only report DONE once the spill is drained so no
       tail bytes are lost */
    if (j.finishing && j.spill.empty() && !j.done_sent) {
        struct {
            int32_t result;
            int32_t err;
            uint32_t code;
        } d{ j.result == CURLE_OK ? 0 : 1,
             j.result == CURLE_OK ? 0 : j.result, j.http_code };
        queue_frame(NETD_MSG_DONE, id, &d, sizeof(d));
        j.done_sent = true;
    }
}

void emit_meta(Job& j, uint32_t id) {
    if (j.meta_sent) return;
    long code = 0;
    curl_easy_getinfo(j.easy, CURLINFO_RESPONSE_CODE, &code);
    j.http_code = uint32_t(code);
    if (code == 0 || !j.hdr_done) return;   /* headers not complete */
    /* a bare response (HEAD/204/304) may complete without the empty
       line — finishing jobs emit META regardless */
    (void)0;
    /* headers blob: strip the status line for the client? keep it —
       full capture is more useful for diagnostics */
    uint32_t hlen = uint32_t(j.hdr_cap.size());
    std::vector<uint8_t> pl(8 + hlen);
    memcpy(pl.data(), &code, 4);
    memcpy(pl.data() + 4, &hlen, 4);
    memcpy(pl.data() + 8, j.hdr_cap.data(), hlen);
    queue_frame(NETD_MSG_META, id, pl.data(), uint32_t(pl.size()));
    j.meta_sent = true;
}

void drop_job(uint32_t id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    Job& j = it->second;
    if (j.easy) {
        curl_multi_remove_handle(multi, j.easy);
        curl_easy_cleanup(j.easy);
    }
    if (j.hdrs) curl_slist_free_all(j.hdrs);
    if (j.smtp_noexp) curl_slist_free_all(j.smtp_noexp);
    jobs.erase(it);
}

/* ---------------- SUBMIT parsing ---------------- */

struct SubmitSpec {
    uint32_t timeout_ms = 30000;
    uint32_t tls_flags = 0;
    uint32_t body_mode = 0;
    uint32_t dl_credit = 16384;
    std::string method, url, hdrs, body;
    bool ok = false;
};

SubmitSpec parse_submit(const uint8_t* p, uint32_t len) {
    SubmitSpec s;
    if (len < 16) return s;
    memcpy(&s.timeout_ms, p, 4);
    memcpy(&s.tls_flags, p + 4, 4);
    memcpy(&s.body_mode, p + 8, 4);
    memcpy(&s.dl_credit, p + 12, 4);
    const uint8_t* end = p + len;
    p += 16;
    auto take = [&](uint32_t width) -> std::string {
        if (p + width > end) throw 0;
        uint32_t n = 0;
        memcpy(&n, p, width == 2 ? 2 : 4);
        if (width == 2) n &= 0xffff;
        p += width;
        if (p + n > end) throw 0;
        std::string out(reinterpret_cast<const char*>(p), n);
        p += n;
        return out;
    };
    try {
        s.method = take(2);
        s.url = take(4);
        s.hdrs = take(4);
        s.body = take(4);
        s.ok = !s.method.empty() && !s.url.empty();
    } catch (...) {
        s.ok = false;
    }
    return s;
}

void reject(uint32_t id, int32_t reason) {
    queue_frame(NETD_MSG_REJECT, id, &reason, sizeof(reason));
}

std::string ftp_url_escape(const char* path) {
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

/* ---------------- FTP connections and transactions ---------------- */

struct FtpConn {
    CURL* easy = nullptr;          /* owned; bound to the control session */
    std::string base_url;          /* ftp://host[:port]                    */
    std::string user, pass;
    uint32_t timeout_ms = 10000;
    int state = 0;                 /* 0 connecting, 1 ready, 2 error       */
    uint32_t active_txn = 0;       /* at most one txn at a time            */
    std::string connect_capture;   /* reply capture of the connect probe   */
    bool probe_finishing = false;
    int probe_result = -1;
};

struct FtpTxn {
    uint32_t conn = 0;
    int kind = -1;                 /* 0 retr, 1 stor, 2 list, 3 cmd        */
    Job io{};                      /* generic streaming state — easy is    */
                                   /* borrowed from the conn, never owned  */
    std::string capture;           /* control reply capture                */
    bool finishing = false;
    int result = -1;
    bool done_sent = false;
    uint64_t total = 0;
};

std::map<uint32_t, FtpConn> ftp_conns;  /* NOLINT */
std::map<uint32_t, FtpTxn> ftp_txns;

int ftp_debug_cb(CURL*, curl_infotype type, char* data, size_t size, void* ud) {
    if (type != CURLINFO_HEADER_IN) return 0;
    auto* cap = static_cast<std::string*>(ud);
    if (cap) cap->append(data, size);
    return 0;
}

/* final reply line: digits followed by space — last one wins */
void ftp_parse_reply(const std::string& cap, uint32_t* code,
                     char* text, size_t text_cap) {
    *code = 0;
    if (text_cap) text[0] = 0;
    size_t pos = 0;
    while (pos < cap.size()) {
        size_t nl = cap.find('\n', pos);
        if (nl == std::string::npos) break;
        size_t len = nl - pos;
        if (len > 0 && cap[pos + len - 1] == '\r') len--;
        if (len >= 4 && len < 300) {
            const char* l = cap.data() + pos;
            if (l[0] >= '0' && l[0] <= '9' && l[1] >= '0' && l[1] <= '9' &&
                l[2] >= '0' && l[2] <= '9' && l[3] == ' ') {
                *code = uint32_t((l[0]-'0')*100 + (l[1]-'0')*10 + (l[2]-'0'));
                if (text_cap) {
                    size_t tn = len - 4 < text_cap - 1 ? len - 4 : text_cap - 1;
                    memcpy(text, l + 4, tn);
                    text[tn] = 0;
                }
            }
        }
        pos = nl + 1;
    }
}

uint32_t take_u32(const uint8_t*& p, const uint8_t* end) {
    if (p + 4 > end) throw 0;
    uint32_t v;
    memcpy(&v, p, 4);
    p += 4;
    return v;
}
uint16_t take_u16(const uint8_t*& p, const uint8_t* end) {
    if (p + 2 > end) throw 0;
    uint16_t v;
    memcpy(&v, p, 2);
    p += 2;
    return v;
}
std::string take_str16(const uint8_t*& p, const uint8_t* end) {
    uint16_t n = take_u16(p, end);
    if (p + n > end) throw 0;
    std::string out(reinterpret_cast<const char*>(p), n);
    p += n;
    return out;
}

void ftp_conn_report(uint32_t id, FtpConn& c) {
    struct { int32_t status; int32_t err; uint32_t code; } r{};
    uint32_t code = 0;
    char text[256];
    ftp_parse_reply(c.connect_capture, &code, text, sizeof(text));
    r.status = c.state == 1 ? 1 : 2;
    r.err = c.probe_result;
    r.code = code;
    queue_frame(NETD_MSG_FTP_CONN, id, &r, sizeof(r));
}

void handle_ftp_open(uint32_t id, const uint8_t* p, uint32_t len) {
    if (ftp_conns.count(id) || jobs.count(id)) { reject(id, -3); return; }
    const uint8_t* end = p + len;
    FtpConn c;
    try {
        c.timeout_ms = take_u32(p, end);
        uint16_t port = take_u16(p, end);
        take_u16(p, end);   /* reserved */
        std::string host = take_str16(p, end);
        c.user = take_str16(p, end);
        c.pass = take_str16(p, end);
        if (host.empty()) throw 0;
        c.base_url = "ftp://" + host;
        if (port) c.base_url += ":" + std::to_string(port);
    } catch (...) { reject(id, -1); return; }
    if (!c.timeout_ms || c.timeout_ms > 300000) c.timeout_ms = 10000;

    c.easy = curl_easy_init();
    if (!c.easy) { reject(id, -2); return; }
    apply_tls_env(c.easy);
    curl_easy_setopt(c.easy, CURLOPT_URL, c.base_url.c_str());
    if (!c.user.empty()) {
        curl_easy_setopt(c.easy, CURLOPT_USERNAME, c.user.c_str());
        curl_easy_setopt(c.easy, CURLOPT_PASSWORD, c.pass.c_str());
    }
    curl_easy_setopt(c.easy, CURLOPT_TIMEOUT_MS, long(c.timeout_ms));
    curl_easy_setopt(c.easy, CURLOPT_CONNECTTIMEOUT_MS, long(c.timeout_ms));
    curl_easy_setopt(c.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c.easy, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(c.easy, CURLOPT_DEBUGFUNCTION, ftp_debug_cb);
    curl_easy_setopt(c.easy, CURLOPT_DEBUGDATA, &c.connect_capture);
    curl_easy_setopt(c.easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(c.easy, CURLOPT_NOBODY, 1L);   /* probe: session only */
    /* WRITEDATA/READDATA get patched per txn; the probe discards */

    uint32_t key = id;
    auto res = ftp_conns.emplace(key, std::move(c));
    FtpConn& stored = res.first->second;
    /* the debug capture pointer must reference the stored object */
    curl_easy_setopt(stored.easy, CURLOPT_DEBUGDATA, &stored.connect_capture);
    curl_easy_setopt(stored.easy, CURLOPT_PRIVATE,
                     reinterpret_cast<void*>(uintptr_t(key)));
    if (curl_multi_add_handle(multi, stored.easy) != CURLM_OK) {
        curl_easy_cleanup(stored.easy);
        ftp_conns.erase(res.first);
        reject(id, -2);
        return;
    }
}

/* configure the conn easy handle for one transaction */
void ftp_arm_txn(FtpConn& c, FtpTxn& t, curl_slist* quote,
                 const std::string& url, bool upload, uint32_t tmo) {
    CURL* e = c.easy;
    curl_easy_reset(e);
    apply_tls_env(e);
    curl_easy_setopt(e, CURLOPT_URL, url.c_str());
    if (!c.user.empty()) {
        curl_easy_setopt(e, CURLOPT_USERNAME, c.user.c_str());
        curl_easy_setopt(e, CURLOPT_PASSWORD, c.pass.c_str());
    }
    curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, long(tmo));
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, long(tmo));
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(e, CURLOPT_DEBUGFUNCTION, ftp_debug_cb);
    curl_easy_setopt(e, CURLOPT_DEBUGDATA, &t.capture);
    if (quote) curl_easy_setopt(e, CURLOPT_POSTQUOTE, quote);
    if (upload) {
        curl_easy_setopt(e, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(e, CURLOPT_READFUNCTION, read_cb);
        curl_easy_setopt(e, CURLOPT_READDATA, &t.io);
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &t.io);
    } else {
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &t.io);
    }
}

void ftp_done_frame(uint32_t id, FtpTxn& t) {
    uint32_t code = 0;
    char text[256];
    ftp_parse_reply(t.capture, &code, text, sizeof(text));
    std::vector<uint8_t> pl(14);
    int32_t result = t.result == CURLE_OK ? 0 : 1;
    memcpy(pl.data(), &result, 4);
    int32_t err = t.result == CURLE_OK ? 0 : t.result;
    memcpy(pl.data() + 4, &err, 4);
    memcpy(pl.data() + 8, &code, 4);
    uint16_t tl = uint16_t(strlen(text));
    memcpy(pl.data() + 12, &tl, 2);
    pl.insert(pl.end(), text, text + tl);
    queue_frame(NETD_MSG_FTP_DONE, id, pl.data(), uint32_t(pl.size()));
    t.done_sent = true;
}

void handle_ftp_cmd(uint32_t id, const uint8_t* p, uint32_t len) {
    if (ftp_txns.count(id) || jobs.count(id)) { reject(id, -3); return; }
    const uint8_t* end = p + len;
    uint32_t conn_id, tmo;
    std::string cmd;
    try {
        conn_id = take_u32(p, end);
        tmo = take_u32(p, end);
        cmd = take_str16(p, end);
        if (cmd.empty()) throw 0;
    } catch (...) { reject(id, -1); return; }
    auto ci = ftp_conns.find(conn_id);
    if (ci == ftp_conns.end() || ci->second.state != 1 ||
        ci->second.active_txn) { reject(id, -4); return; }
    if (!tmo || tmo > 300000) tmo = 10000;

    /* emplace first: the debug-capture and streaming callbacks carry
       pointers into the txn, so it must not move after arming */
    auto res = ftp_txns.emplace(id, FtpTxn{});
    FtpTxn& t = res.first->second;
    t.conn = conn_id;
    t.kind = 3;
    curl_slist* quote = nullptr;
    quote = curl_slist_append(quote, cmd.c_str());
    t.io.hdrs = quote;            /* cleanup slot reuse — curl does not
                                     copy the slist, it must outlive the
                                     transfer */
    ftp_arm_txn(ci->second, t, quote, ci->second.base_url + "/",
                false, tmo);
    curl_easy_setopt(ci->second.easy, CURLOPT_NOBODY, 1L);

    ci->second.active_txn = id;
    if (curl_multi_add_handle(multi, ci->second.easy) != CURLM_OK) {
        ci->second.active_txn = 0;
        curl_slist_free_all(t.io.hdrs);
        ftp_txns.erase(res.first);
        reject(id, -2);
    }
}

void handle_ftp_xfer(uint32_t id, const uint8_t* p, uint32_t len) {
    if (ftp_txns.count(id) || jobs.count(id)) { reject(id, -3); return; }
    const uint8_t* end = p + len;
    uint32_t conn_id, tmo;
    uint8_t kind;
    std::string path;
    try {
        conn_id = take_u32(p, end);
        if (p + 1 > end) throw 0;
        kind = *p++;
        p += 3;                   /* pad */
        tmo = take_u32(p, end);
        path = take_str16(p, end);
    } catch (...) { reject(id, -1); return; }
    auto ci = ftp_conns.find(conn_id);
    if (ci == ftp_conns.end() || ci->second.state != 1 ||
        ci->second.active_txn) { reject(id, -4); return; }
    if (!tmo || tmo > 300000) tmo = 10000;

    /* url construction matches the legacy service exactly: strip the
       base trailing slash, append the escaped path; LIST paths get a
       trailing slash so curl treats them as directories, not files */
    std::string url = ci->second.base_url;
    if (!url.empty() && url.back() == '/') url.pop_back();
    if (kind != 2 && path.empty()) { reject(id, -1); return; }
    std::string esc = ftp_url_escape(path.c_str());
    if (kind == 2 && (esc.empty() || esc.back() != '/')) esc += '/';
    url += esc;
    const bool upload = kind == 1;

    /* emplace first — see handle_ftp_cmd */
    auto res = ftp_txns.emplace(id, FtpTxn{});
    FtpTxn& t = res.first->second;
    t.conn = conn_id;
    t.kind = kind;
    ftp_arm_txn(ci->second, t, nullptr, url, upload, tmo);
    t.io.streaming_body = upload;
    /* downloads bootstrap the credit window — the shim replenishes as
       the scan drains, but without an initial window the spill never
       starts flowing (chicken-and-egg) */
    if (!upload) t.io.credit = 65536;

    ci->second.active_txn = id;
    if (curl_multi_add_handle(multi, ci->second.easy) != CURLM_OK) {
        ci->second.active_txn = 0;
        ftp_txns.erase(res.first);
        reject(id, -2);
    }
}

void handle_ftp_close(uint32_t id) {
    auto ci = ftp_conns.find(id);
    if (ci == ftp_conns.end()) return;
    if (ci->second.active_txn) {
        ftp_txns.erase(ci->second.active_txn);
    }
    curl_multi_remove_handle(multi, ci->second.easy);
    curl_easy_cleanup(ci->second.easy);
    ftp_conns.erase(ci);
}

/* completion integration: returns true if the finished easy belonged
   to an ftp object (conn probe or txn) */
bool ftp_completion(CURL* easy, int result) {
    /* txn? the conn's active txn is the only running ftp txn per easy */
    for (auto& kv : ftp_conns) {
        if (kv.second.easy != easy) continue;
        FtpConn& c = kv.second;
        if (c.active_txn) {
            auto ti = ftp_txns.find(c.active_txn);
            if (ti != ftp_txns.end()) {
                ti->second.finishing = true;
                ti->second.result = result;
            }
        } else {
            c.probe_finishing = true;
            c.probe_result = result;
        }
        curl_multi_remove_handle(multi, easy);
        return true;
    }
    return false;
}

/* pump ftp completions after the transfer loop — emits frames,
   releases easy handles back to their connections */
void ftp_pump_done() {
    for (auto ci = ftp_conns.begin(); ci != ftp_conns.end();) {
        FtpConn& c = ci->second;
        if (c.probe_finishing) {
            c.probe_finishing = false;
            if (c.probe_result == CURLE_OK) {
                c.state = 1;
            } else {
                c.state = 2;
            }
            ftp_conn_report(ci->first, c);
            if (c.state == 2) {
                /* broken session — drop it entirely */
                curl_easy_cleanup(c.easy);
                ci = ftp_conns.erase(ci);
                continue;
            }
        }
        ++ci;
    }
    for (auto ti = ftp_txns.begin(); ti != ftp_txns.end();) {
        FtpTxn& t = ti->second;
        auto ci = ftp_conns.find(t.conn);
        /* drain download spill whenever credit allows — mid-transfer
           as well as post-completion, unpausing curl via the conn's
           easy handle */
        if (t.kind != 1 && !t.io.spill.empty() && t.io.credit > 0) {
            size_t n = t.io.spill.size() < size_t(t.io.credit)
                ? t.io.spill.size() : size_t(t.io.credit);
            if (n > 61440) n = 61440;
            queue_frame(NETD_MSG_DATA, ti->first, t.io.spill.data(), uint32_t(n));
            t.io.credit -= uint32_t(n);
            t.total += n;
            t.io.spill.erase(t.io.spill.begin(), t.io.spill.begin() + long(n));
        }
        if (t.kind != 1 && t.io.write_paused &&
            t.io.spill.size() < SPILL_CAP / 2 && ci != ftp_conns.end()) {
            t.io.write_paused = false;
            curl_easy_pause(ci->second.easy, CURLPAUSE_RECV_CONT);
        }
        if (!t.finishing) { ++ti; continue; }
        if (!t.io.spill.empty() && t.kind != 1) { ++ti; continue; }
        if (!t.done_sent) ftp_done_frame(ti->first, t);
        if (ci != ftp_conns.end()) ci->second.active_txn = 0;
        if (t.io.hdrs) curl_slist_free_all(t.io.hdrs);
        ti = ftp_txns.erase(ti);
    }
}

/* ---------------- SMTP submit ---------------- */

struct SmtpSpec {
    uint32_t timeout_ms = 30000;
    uint16_t tls_mode = 0;
    uint16_t port = 0;
    uint32_t tls_flags = 0;
    std::string host, user, pass, from, to, subject;
    bool ok = false;
};

SmtpSpec parse_smtp_submit(const uint8_t* p, uint32_t len) {
    SmtpSpec s;
    if (len < 12) return s;
    memcpy(&s.timeout_ms, p, 4);
    memcpy(&s.tls_mode, p + 4, 2);
    memcpy(&s.port, p + 6, 2);
    memcpy(&s.tls_flags, p + 8, 4);
    const uint8_t* end = p + len;
    p += 12;
    auto take = [&]() -> std::string {
        if (p + 2 > end) throw 0;
        uint16_t n = 0;
        memcpy(&n, p, 2);
        p += 2;
        if (p + n > end) throw 0;
        std::string out(reinterpret_cast<const char*>(p), n);
        p += n;
        return out;
    };
    try {
        s.host = take();
        s.user = take();
        s.pass = take();
        s.from = take();
        s.to = take();
        s.subject = take();
        s.ok = !s.host.empty() && !s.from.empty() && !s.to.empty();
    } catch (...) {
        s.ok = false;
    }
    return s;
}

void handle_smtp_submit(uint32_t id, const uint8_t* p, uint32_t len) {
    if (jobs.count(id)) { reject(id, -3); return; }
    SmtpSpec s = parse_smtp_submit(p, len);
    if (!s.ok) { reject(id, -1); return; }
    if (s.timeout_ms == 0 || s.timeout_ms > 300000) s.timeout_ms = 30000;

    Job j;
    j.easy = curl_easy_init();
    apply_tls_env(j.easy);
    if (!j.easy) { reject(id, -2); return; }

    const bool implicit = s.tls_mode == 2;
    std::string url = std::string(implicit ? "smtps://" : "smtp://") + s.host;
    if (s.port) url += ":" + std::to_string(s.port);
    curl_easy_setopt(j.easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(j.easy, CURLOPT_MAIL_FROM, s.from.c_str());
    curl_slist* rcpt = nullptr;
    rcpt = curl_slist_append(rcpt, s.to.c_str());
    curl_easy_setopt(j.easy, CURLOPT_MAIL_RCPT, rcpt);
    j.hdrs = rcpt;   /* reuse the cleanup slot for the rcpt list */
    if (!s.user.empty()) {
        curl_easy_setopt(j.easy, CURLOPT_USERNAME, s.user.c_str());
        curl_easy_setopt(j.easy, CURLOPT_PASSWORD, s.pass.c_str());
    }
    if (s.tls_mode == 1)
        curl_easy_setopt(j.easy, CURLOPT_USE_SSL, CURLUSESSL_ALL);
    else if (s.tls_mode == 3)
        curl_easy_setopt(j.easy, CURLOPT_USE_SSL, CURLUSESSL_TRY);
    if (s.tls_flags & 1u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYPEER, 0L);
    if (s.tls_flags & 2u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(j.easy, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(j.easy, CURLOPT_TIMEOUT_MS, long(s.timeout_ms));
    curl_easy_setopt(j.easy, CURLOPT_CONNECTTIMEOUT_MS,
                     long(s.timeout_ms < 10000 ? s.timeout_ms : 10000));
    curl_easy_setopt(j.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(j.easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(j.easy, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(j.easy, CURLOPT_READFUNCTION, read_cb);
    curl_easy_setopt(j.easy, CURLOPT_READDATA, nullptr);  /* patched below */
    curl_easy_setopt(j.easy, CURLOPT_WRITEDATA, nullptr);
    curl_easy_setopt(j.easy, CURLOPT_HEADERDATA, nullptr);
    /* chunked-style upload without a known size: suppress the expect
       header exactly like http streamed uploads */
    curl_slist* noexp = nullptr;
    noexp = curl_slist_append(noexp, "Expect:");
    /* noexp rides along with rcpt for cleanup — append to same list
       would break RCPT semantics, so free it locally after setopt */
    curl_easy_setopt(j.easy, CURLOPT_HTTPHEADER, noexp);

    /* compose the RFC822 header block ahead of the fed body bytes */
    char hdr[1024];
    int hn = snprintf(hdr, sizeof(hdr),
                      "From: <%s>\r\n"
                      "To: <%s>\r\n"
                      "Subject: %s\r\n"
                      "MIME-Version: 1.0\r\n"
                      "Content-Type: text/plain; charset=us-ascii\r\n"
                      "\r\n",
                      s.from.c_str(), s.to.c_str(), s.subject.c_str());
    size_t use = hn > 0 && size_t(hn) < sizeof(hdr) ? size_t(hn) : sizeof(hdr) - 1;
    j.up.assign(hdr, hdr + use);
    j.streaming_body = true;

    uint32_t key = id;
    auto res = jobs.emplace(key, std::move(j));
    Job& stored = res.first->second;
    curl_easy_setopt(stored.easy, CURLOPT_READDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_WRITEDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_HEADERDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_PRIVATE,
                     reinterpret_cast<void*>(uintptr_t(key)));
    if (curl_multi_add_handle(multi, stored.easy) != CURLM_OK) {
        if (noexp) curl_slist_free_all(noexp);
        if (stored.hdrs) curl_slist_free_all(stored.hdrs);
        curl_easy_cleanup(stored.easy);
        jobs.erase(res.first);
        reject(id, -2);
        return;
    }
    /* noexp must stay alive for the transfer's lifetime — curl does
       not copy slists.  stash it by chaining onto hdrs' ownership:
       simplest correct approach: keep it in the job. */
    stored.smtp_noexp = noexp;
}

void handle_submit(uint32_t id, const uint8_t* p, uint32_t len) {
    if (jobs.count(id)) { reject(id, -3); return; }
    SubmitSpec s = parse_submit(p, len);
    if (!s.ok) { reject(id, -1); return; }
    if (s.timeout_ms == 0 || s.timeout_ms > 300000) s.timeout_ms = 30000;

    Job j;
    j.easy = curl_easy_init();
    apply_tls_env(j.easy);
    if (!j.easy) { reject(id, -2); return; }
    j.credit = s.dl_credit;
    j.streaming_body = s.body_mode == 1;
    if (!s.body.empty())
        j.up.assign(s.body.begin(), s.body.end());

    curl_easy_setopt(j.easy, CURLOPT_URL, s.url.c_str());
    curl_easy_setopt(j.easy, CURLOPT_CUSTOMREQUEST, s.method.c_str());
    curl_easy_setopt(j.easy, CURLOPT_TIMEOUT_MS, long(s.timeout_ms));
    curl_easy_setopt(j.easy, CURLOPT_CONNECTTIMEOUT_MS,
                     long(s.timeout_ms < 10000 ? s.timeout_ms : 10000));
    curl_easy_setopt(j.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(j.easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(j.easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(j.easy, CURLOPT_HEADERFUNCTION, header_cb);
    if (s.tls_flags & 1u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYPEER, 0L);
    if (s.tls_flags & 2u) curl_easy_setopt(j.easy, CURLOPT_SSL_VERIFYHOST, 0L);

    /* request headers */
    if (!s.hdrs.empty()) {
        std::string cur;
        for (char c : s.hdrs) {
            if (c == '\n') {
                while (!cur.empty() && cur.back() == '\r') cur.pop_back();
                if (!cur.empty())
                    j.hdrs = curl_slist_append(j.hdrs, cur.c_str());
                cur.clear();
            } else {
                cur += c;
            }
        }
        while (!cur.empty() && cur.back() == '\r') cur.pop_back();
        if (!cur.empty())
            j.hdrs = curl_slist_append(j.hdrs, cur.c_str());
        if (j.hdrs) curl_easy_setopt(j.easy, CURLOPT_HTTPHEADER, j.hdrs);
    }

    if (s.body_mode == 1) {
        /* streamed request body: chunked transfer encoding. suppress
           Expect: 100-continue — scan-fed bodies are small and the
           one-second continue wait dominates transaction latency */
        j.hdrs = curl_slist_append(j.hdrs, "Expect:");
        curl_easy_setopt(j.easy, CURLOPT_HTTPHEADER, j.hdrs);
        curl_easy_setopt(j.easy, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(j.easy, CURLOPT_READFUNCTION, read_cb);
        curl_easy_setopt(j.easy, CURLOPT_HTTP_VERSION,
                         long(CURL_HTTP_VERSION_1_1));
    }

    auto res = jobs.emplace(id, std::move(j));
    Job& stored = res.first->second;
    curl_easy_setopt(stored.easy, CURLOPT_WRITEDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_HEADERDATA, &stored);
    curl_easy_setopt(stored.easy, CURLOPT_READDATA, &stored);
    if (curl_multi_add_handle(multi, stored.easy) != CURLM_OK) {
        drop_job(id);
        reject(id, -2);
    }
}

void handle_ws_connect(uint32_t id, const uint8_t* p, uint32_t len);
void handle_ws_send(uint32_t id, const uint8_t* p, uint32_t len);
void handle_ws_close(uint32_t id);

void handle_frame(uint16_t type, uint32_t id, const uint8_t* p,
                  uint32_t len) {
    switch (type) {
    case NETD_MSG_SUBMIT:
        handle_submit(id, p, len);
        break;
    case NETD_MSG_FEED: {
        auto it = jobs.find(id);
        if (it != jobs.end()) {
            it->second.up.insert(it->second.up.end(), p, p + len);
            if (it->second.read_paused) {
                it->second.read_paused = false;
                curl_easy_pause(it->second.easy, CURLPAUSE_CONT);
            }
            break;
        }
        auto ft = ftp_txns.find(id);
        if (ft == ftp_txns.end()) break;
        ft->second.io.up.insert(ft->second.io.up.end(), p, p + len);
        if (ft->second.io.read_paused) {
            auto ci = ftp_conns.find(ft->second.conn);
            if (ci != ftp_conns.end()) {
                ft->second.io.read_paused = false;
                curl_easy_pause(ci->second.easy, CURLPAUSE_CONT);
            }
        }
        break;
    }
    case NETD_MSG_FEED_END: {
        auto it = jobs.find(id);
        if (it != jobs.end()) {
            it->second.feed_end = true;
            if (it->second.read_paused) {
                it->second.read_paused = false;
                curl_easy_pause(it->second.easy, CURLPAUSE_CONT);
            }
            break;
        }
        auto ft = ftp_txns.find(id);
        if (ft == ftp_txns.end()) break;
        ft->second.io.feed_end = true;
        if (ft->second.io.read_paused) {
            auto ci = ftp_conns.find(ft->second.conn);
            if (ci != ftp_conns.end()) {
                ft->second.io.read_paused = false;
                curl_easy_pause(ci->second.easy, CURLPAUSE_CONT);
            }
        }
        break;
    }
    case NETD_MSG_SMTP_SUBMIT:
        handle_smtp_submit(id, p, len);
        break;
    case NETD_MSG_FTP_OPEN:
        handle_ftp_open(id, p, len);
        break;
    case NETD_MSG_FTP_CMD:
        handle_ftp_cmd(id, p, len);
        break;
    case NETD_MSG_FTP_XFER:
        handle_ftp_xfer(id, p, len);
        break;
    case NETD_MSG_FTP_CLOSE:
        handle_ftp_close(id);
        break;
    case NETD_MSG_WS_CONNECT:
        handle_ws_connect(id, p, len);
        break;
    case NETD_MSG_WS_SEND:
        handle_ws_send(id, p, len);
        break;
    case NETD_MSG_WS_CLOSE:
        handle_ws_close(id);
        break;
    case NETD_MSG_ABORT:
        drop_job(id);
        break;
    case NETD_MSG_CREDIT: {
        if (len < 4) break;
        uint32_t add = 0;
        memcpy(&add, p, 4);
        auto it = jobs.find(id);
        if (it != jobs.end()) {
            it->second.credit += add;
            drain_job(it->second, id);
            break;
        }
        auto ft = ftp_txns.find(id);
        if (ft == ftp_txns.end()) break;
        ft->second.io.credit += add;
        break;
    }
    default:
        break;
    }
}

/* pull complete frames out of rxb */
void process_rx() {
    for (;;) {
        if (rx_len < sizeof(netd_frame_hdr)) return;
        netd_frame_hdr h;
        memcpy(&h, rxb, sizeof(h));
        if (h.len > NETD_MAX_FRAME) {
            fprintf(stderr, "tplc-netd: oversize frame %u — exit\n", h.len);
            exit(2);
        }
        if (rx_len < sizeof(h) + h.len) return;
        handle_frame(h.type, h.id, rxb + sizeof(h), h.len);
        rx_len -= sizeof(h) + h.len;
        memmove(rxb, rxb + sizeof(h) + h.len, rx_len);
    }
}

/* ---------------------------------------------------------------- */
/* websocket machinery                                               */
/* ---------------------------------------------------------------- */

uint64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000;
}

void ws_close_job(Job& j, uint32_t id, int32_t reason) {
    /* still connecting? the worker owns the easy handle — detach so
       adoption cleans up instead of touching it here */
    auto cw = ws_connecting.find(id);
    if (cw != ws_connecting.end()) {
        cw->second.abandoned = true;
        j.easy = nullptr;
    }
    /* curl owns the socket — the retire path cleans the easy handle,
       which closes it; just stop polling it here */
    j.ws_sock = CURL_SOCKET_BAD;
    int32_t r = reason;
    queue_frame(NETD_MSG_WS_CLOSED, id, &r, sizeof(r));
    j.done_sent = true;  /* reuse the retirement path */
    j.ws_state = 0;
}

/* reassemble/parse inbound frames; emit WS_DATA per complete
   message; answer pings; handle close. */
void ws_parse(Job& j, uint32_t id) {
    namespace ws = tether::automation::ws;
    for (;;) {
        if (j.ws_inbuf.size() > 256 * 1024) {
            ws_close_job(j, id, -3);   /* buffer cap overflow */
            return;
        }
        ws::FrameHeader h;
        if (!ws::parseFrameHeader(j.ws_inbuf.data(), j.ws_inbuf.size(), h))
            return;   /* incomplete header */
        if (j.ws_inbuf.size() < h.headerLen + h.payloadLen)
            return;   /* incomplete payload */
        const uint8_t* pl = j.ws_inbuf.data() + h.headerLen;
        std::vector<uint8_t> payload(pl, pl + h.payloadLen);
        /* extract mask key if present (server frames must not be
           masked, but tolerate) */
        if (h.masked) {
            uint8_t mk[4];
            memcpy(mk, j.ws_inbuf.data() + h.headerLen - 4, 4);
            ws::applyMask(payload.data(), payload.size(), mk);
        }
        j.ws_inbuf.erase(j.ws_inbuf.begin(),
                         j.ws_inbuf.begin() + ptrdiff_t(h.headerLen + h.payloadLen));

        switch (h.opcode) {
        case ws::OP_PING: {
            uint8_t mk[4];
            int ur = open("/dev/urandom", 0);
            if (ur >= 0) { read(ur, mk, 4); close(ur); }
            auto pong = ws::encodeFrame(ws::OP_PONG, payload.data(),
                                        payload.size(), mk);
            j.ws_outq.append((const char*)pong.data(), pong.size());
            break;
        }
        case ws::OP_PONG:
            break;
        case ws::OP_CLOSE: {
            /* echo the close and tear down */
            uint8_t mk[4] = {0x42, 0x42, 0x42, 0x42};
            auto cc = ws::encodeFrame(ws::OP_CLOSE, payload.data(),
                                      payload.size(), mk);
            j.ws_outq.append((const char*)cc.data(), cc.size());
            ws_close_job(j, id, 0);
            return;
        }
        case ws::OP_TEXT:
        case ws::OP_BIN:
        case ws::OP_CONT: {
            if (h.opcode != ws::OP_CONT) {
                j.ws_msg_opcode = h.opcode;
                j.ws_msgbuf.clear();
            }
            j.ws_msgbuf.insert(j.ws_msgbuf.end(), payload.begin(), payload.end());
            if (j.ws_msgbuf.size() > 64 * 1024) {
                ws_close_job(j, id, -3);
                return;
            }
            if (h.fin) {
                /* complete message: u8 opcode + payload */
                std::vector<uint8_t> out;
                out.push_back(j.ws_msg_opcode);
                out.insert(out.end(), j.ws_msgbuf.begin(), j.ws_msgbuf.end());
                queue_frame(NETD_MSG_WS_DATA, id, out.data(), (uint32_t)out.size());
                j.ws_msgbuf.clear();
            }
            break;
        }
        default:
            break;
        }
    }
}

/* drive one ws job's socket io — called every loop iteration */
void ws_pump(Job& j, uint32_t id) {
    /* the io path may only run once the worker-thread connect has
       been adopted: during WS_CONNECTING the easy handle is inside
       curl_easy_perform on the worker and touching it here races —
       the failure then abandons the job outright */
    if (!j.easy || j.ws_state == 0 || j.ws_state == WS_CONNECTING) return;
    /* handshake/write path: flush outq nonblocking through curl —
       transparently encrypted for wss */
    while (!j.ws_outq.empty()) {
        size_t sent = 0;
        CURLcode rc = curl_easy_send(j.easy, j.ws_outq.data(),
                                     j.ws_outq.size(), &sent);
        if (rc == CURLE_AGAIN) break;
        if (rc != CURLE_OK) {
            ws_close_job(j, id, -4);
            return;
        }
        if (sent == 0) break;
        j.ws_outq.erase(0, sent);
    }
    /* read path */
    uint8_t buf[8192];
    for (int it = 0; it < 8; it++) {
        size_t got = 0;
        CURLcode rc = curl_easy_recv(j.easy, buf, sizeof(buf), &got);
        if (rc == CURLE_AGAIN) break;
        if (rc != CURLE_OK) {
            ws_close_job(j, id, -4);
            return;
        }
        if (got == 0) {
            ws_close_job(j, id, -5);   /* peer EOF */
            return;
        }
        size_t n = got;
        if (j.ws_state == WS_HS_RECV) {
            j.ws_hsbuf.append((const char*)buf, size_t(n));
            if (j.ws_hsbuf.size() > 16384) {
                ws_close_job(j, id, -6);
                return;
            }
            auto eoh = j.ws_hsbuf.find("\r\n\r\n");
            if (eoh != std::string::npos) {
                /* validate 101 + accept digest */
                bool ok = j.ws_hsbuf.rfind("HTTP/1.1 101", 0) == 0 ||
                          j.ws_hsbuf.find(" 101") != std::string::npos;
                std::string expect = ws_accept_key(j.ws_key);
                bool accept_ok = j.ws_hsbuf.find(expect) != std::string::npos;
                if (!ok || !accept_ok) {
                    ws_close_job(j, id, -7);
                    return;
                }
                /* WS_READY: rc 0 + header blob */
                std::vector<uint8_t> out(4);
                int32_t rc = 0;
                memcpy(out.data(), &rc, 4);
                uint32_t hl = uint32_t(eoh + 4);
                uint8_t lenb[4];
                memcpy(lenb, &hl, 4);
                out.insert(out.end(), lenb, lenb + 4);
                out.insert(out.end(), j.ws_hsbuf.begin(),
                           j.ws_hsbuf.begin() + ptrdiff_t(eoh + 4));
                queue_frame(NETD_MSG_WS_READY, id, out.data(), (uint32_t)out.size());
                j.ws_ready_sent = true;
                j.ws_state = WS_STREAM;
                /* leftover bytes after the upgrade response are
                   already frame data */
                j.ws_inbuf.insert(j.ws_inbuf.end(),
                                  j.ws_hsbuf.begin() + ptrdiff_t(eoh + 4),
                                  j.ws_hsbuf.end());
                j.ws_hsbuf.clear();
                ws_parse(j, id);
            }
        } else if (j.ws_state == WS_STREAM) {
            j.ws_inbuf.insert(j.ws_inbuf.end(), buf, buf + n);
            ws_parse(j, id);
        }
    }
    /* handshake timeout */
    if (j.ws_state == WS_HS_RECV && j.ws_deadline_ms && now_ms() > j.ws_deadline_ms) {
        ws_close_job(j, id, -8);
    }
}

/* handle WS_CONNECT: start a connect-only curl transfer */
void handle_ws_connect(uint32_t id, const uint8_t* p, uint32_t len) {
    Job& j = jobs[id];
    j = Job{};
    j.kind = 1;
    if (len < 6) {
        int32_t r = -1;
        queue_frame(NETD_MSG_WS_READY, id, &r, sizeof(r));
        j.done_sent = true;
        return;
    }
    uint32_t timeout_ms;
    memcpy(&timeout_ms, p, 4);
    uint16_t ulen;
    memcpy(&ulen, p + 4, 2);
    if (size_t(len) < 6 + ulen + 4) {
        int32_t r = -1;
        queue_frame(NETD_MSG_WS_READY, id, &r, sizeof(r));
        j.done_sent = true;
        return;
    }
    std::string url((const char*)p + 6, ulen);
    uint32_t hlen;
    memcpy(&hlen, p + 6 + ulen, 4);
    std::string hdrs;
    if (size_t(len) >= 6 + ulen + 4 + hlen)
        hdrs.assign((const char*)p + 6 + ulen + 4, hlen);

    /* rewrite scheme for the connect-only transfer */
    std::string curl_url = url;
    if (curl_url.rfind("ws://", 0) == 0) curl_url = "http://" + curl_url.substr(5);
    else if (curl_url.rfind("wss://", 0) == 0) curl_url = "https://" + curl_url.substr(6);

    /* parse host/path for the upgrade request */
    std::string rest = url;
    auto scheme = rest.find("://");
    if (scheme != std::string::npos) rest = rest.substr(scheme + 3);
    std::string hostport = rest;
    std::string path = "/";
    auto slash = rest.find('/');
    if (slash != std::string::npos) {
        hostport = rest.substr(0, slash);
        path = rest.substr(slash);
    }

    /* random client key */
    uint8_t keyb[16];
    int ur = open("/dev/urandom", 0);
    if (ur >= 0) { read(ur, keyb, 16); close(ur); }
    j.ws_key = b64encode(keyb, 16);

    /* compose the upgrade request */
    std::string hs = "GET " + path + " HTTP/1.1\r\nHost: " + hostport +
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
        j.ws_key + "\r\nSec-WebSocket-Version: 13\r\n";
    if (!hdrs.empty()) {
        hs += hdrs;
        if (hs.back() != '\n') hs += "\r\n";
    }
    hs += "\r\n";
    j.ws_outq = hs;
    j.ws_state = WS_CONNECTING;
    j.ws_deadline_ms = now_ms() + (timeout_ms ? timeout_ms : 10000);

    j.easy = curl_easy_init();
    curl_easy_setopt(j.easy, CURLOPT_URL, curl_url.c_str());
    curl_easy_setopt(j.easy, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(j.easy, CURLOPT_CONNECTTIMEOUT_MS,
                     long(timeout_ms ? timeout_ms : 10000));
    curl_easy_setopt(j.easy, CURLOPT_NOSIGNAL, 1L);
    apply_tls_env(j.easy);
    curl_easy_setopt(j.easy, CURLOPT_TIMEOUT_MS,
                     long(timeout_ms ? timeout_ms + 5000 : 15000));

    /* hand the connect to a worker — rc flips to the curl result
       when curl_easy_perform returns; the main loop adopts the
       handle below */
    ConnWork& w = ws_connecting[id];
    w.easy = j.easy;
    w.thr = std::thread([easy = j.easy, &w]() {
        CURLcode rc = curl_easy_perform(easy);
        w.rc.store(int(rc));
    });
}

/* handle WS_SEND: u8 opcode + payload — mask and enqueue */
void handle_ws_send(uint32_t id, const uint8_t* p, uint32_t len) {
    auto it = jobs.find(id);
    if (it == jobs.end() || it->second.ws_state != WS_STREAM || len < 1) return;
    Job& j = it->second;
    uint8_t mk[4];
    int ur = open("/dev/urandom", 0);
    if (ur >= 0) { read(ur, mk, 4); close(ur); }
    namespace ws = tether::automation::ws;
    auto f = ws::encodeFrame(p[0], p + 1, len - 1, mk);
    j.ws_outq.append((const char*)f.data(), f.size());
}

void handle_ws_close(uint32_t id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    Job& j = it->second;
    namespace ws = tether::automation::ws;
    uint8_t mk[4] = {0x11, 0x22, 0x33, 0x44};
    auto f = ws::encodeFrame(ws::OP_CLOSE, nullptr, 0, mk);
    j.ws_outq.append((const char*)f.data(), f.size());
    /* flush happens in pump; close after send — mark draining via
       immediate close since our outq is small */
    ws_close_job(j, id, 0);
}

} /* namespace */

int tplcNetdEngineMain(int control_fd) {
    ctrl_fd = control_fd;
    if (ctrl_fd <= 0) return 2;

    curl_global_init(CURL_GLOBAL_DEFAULT);
    {
        const char* cb = getenv("CURL_CA_BUNDLE");
        if (!cb || !*cb) cb = getenv("SSL_CERT_FILE");
        if (cb && *cb) g_cainfo = cb;
    }
    multi = curl_multi_init();
    if (!multi) return 2;

    uint32_t ver = NETD_ABI_VERSION;
    queue_frame(NETD_MSG_HELLO_ACK, 0, &ver, sizeof(ver));
    flush_txq();

    for (;;) {
        /* with live jobs poll tightly: a paused upload resumed by a
           feed has no socket event to wake us, and a 100ms floor
           multiplies into seconds of scan-visible latency */
        int timeout_ms = jobs.empty() ? 100 : 2;
        for (auto& kv : jobs)
            if (kv.second.kind == 1 && !kv.second.ws_outq.empty()) timeout_ms = 0;
        long ct = 0;
        if (curl_multi_timeout(multi, &ct) == CURLM_OK && ct >= 0) {
            int cap = jobs.empty() ? 100 : 2;
            timeout_ms = ct > cap ? cap : int(ct) + 1;
        }
        if (!txq.empty()) timeout_ms = 0;

        /* poll the control fd AND curl's transfer sockets — without
           the curl fds every network round trip would stall until
           the poll timeout expired */
        struct pollfd pfds[64];
        nfds_t np = 0;
        pfds[np++] = { ctrl_fd, POLLIN, 0 };
        fd_set cr, cw, ce;
        FD_ZERO(&cr); FD_ZERO(&cw); FD_ZERO(&ce);
        int maxfd = -1;
        curl_multi_fdset(multi, &cr, &cw, &ce, &maxfd);
        for (int f = 0; f <= maxfd && np < 64; f++) {
            short ev = 0;
            if (FD_ISSET(f, &cr)) ev |= POLLIN;
            if (FD_ISSET(f, &cw)) ev |= POLLOUT;
            if (ev) pfds[np++] = { f, ev, 0 };
        }
        for (auto& kv : jobs) {
            if (kv.second.kind == 1 && kv.second.ws_sock != CURL_SOCKET_BAD && np < 64) {
                short ev = POLLIN;
                if (!kv.second.ws_outq.empty()) ev |= POLLOUT;
                pfds[np++] = { int(kv.second.ws_sock), ev, 0 };
            }
        }
        int pr = poll(pfds, np, timeout_ms);
        if (pr < 0 && errno != EINTR) break;
        struct pollfd pfd = pfds[0];

        if (pfd.revents & POLLIN) {
            if (rx_len + 4096 > sizeof(rxb)) {
                fprintf(stderr, "tplc-netd: rx overflow — exit\n");
                return 2;
            }
            ssize_t n = read(ctrl_fd, rxb + rx_len, 4096);
            if (n == 0) break;          /* parent gone — exit      */
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
            if (n > 0) { rx_len += size_t(n); process_rx(); }
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

        int running = 0;
        curl_multi_perform(multi, &running);
        for (;;) {
            int left = 0;
            CURLMsg* msg = curl_multi_info_read(multi, &left);
            if (!msg) break;
            if (msg->msg != CURLMSG_DONE) continue;
            bool claimed = ftp_completion(msg->easy_handle,
                                          int(msg->data.result));
            for (auto& kv : jobs) {
                if (kv.second.easy != msg->easy_handle) continue;
                if (kv.second.kind == 1) {
                    /* ws connects no longer travel through the multi —
                       adoption happens from ws_connecting above */
                    continue;
                }
                kv.second.finishing = true;
                kv.second.result = int(msg->data.result);
                curl_multi_remove_handle(multi, kv.second.easy);
                /* keep the easy handle for getinfo; re-pump drain */
            }
            (void)claimed;
        }
        /* adopt completed ws connects */
        static int spin = 0;
        if (!ws_connecting.empty() && (++spin % 200) == 0)
        for (auto it = ws_connecting.begin(); it != ws_connecting.end();) {
            if (it->second.rc.load() == -1) { ++it; continue; }
            if (it->second.thr.joinable()) it->second.thr.join();
            const int rc = it->second.rc.load();
            CURL* easy = it->second.easy;
            const uint32_t id = it->first;
            const bool abandoned = it->second.abandoned;
            ws_connecting.erase(it++);
            auto jt = jobs.find(id);
            if (abandoned || jt == jobs.end()) {
                if (easy) curl_easy_cleanup(easy);
                if (jt != jobs.end()) {
                    jt->second.easy = nullptr;
                    jt->second.done_sent = true;
                    jt->second.ws_state = 0;
                }
                continue;
            }
            Job& j = jt->second;
            if (rc != 0) {
                int32_t r = -rc;
                queue_frame(NETD_MSG_WS_READY, id, &r, sizeof(r));
                j.done_sent = true;
                j.ws_state = 0;
                curl_easy_cleanup(easy);
                j.easy = nullptr;
                continue;
            }
            curl_socket_t sk = CURL_SOCKET_BAD;
            curl_easy_getinfo(easy, CURLINFO_ACTIVESOCKET, &sk);
            j.ws_sock = sk;              /* poll-only — curl owns it */
            j.ws_state = WS_HS_RECV;     /* outq flush is in pump    */
            j.ws_deadline_ms = now_ms() + 10000;
        }
        for (auto& kv : jobs) {
            if (kv.second.kind == 1) {
                ws_pump(kv.second, kv.first);
                continue;
            }
            emit_meta(kv.second, kv.first);
            drain_job(kv.second, kv.first);
        }
        ftp_pump_done();
        /* retire jobs once DONE is queued */
        for (auto it = jobs.begin(); it != jobs.end();) {
            if (it->second.done_sent) {
                uint32_t id = it->first;
                (void)id;
                it->second.ws_sock = CURL_SOCKET_BAD;  /* owned by curl */
                if (it->second.easy) {
                    curl_easy_cleanup(it->second.easy);
                    it->second.easy = nullptr;
                }
                if (it->second.hdrs) {
                    curl_slist_free_all(it->second.hdrs);
                    it->second.hdrs = nullptr;
                }
                it = jobs.erase(it);
            } else {
                ++it;
            }
        }
        if (flush_txq() < 0) break;
    }
    return 0;
}

#ifndef TPLC_NETD_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-netd <control-fd>\n");
        return 2;
    }
    return tplcNetdEngineMain(atoi(argv[1]));
}
#endif
