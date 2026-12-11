/* tplc-sockd — out-of-sandbox AF_INET socket helper.
 *
 * Links the same NetService implementation the legacy in-process
 * registration used; frames are a pure RPC mirror of TplcNetService.
 * The sandboxed scan process reaches it over the inherited AF_UNIX
 * socketpair, so FB_Socket and ADS keep their nonblocking contract.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "sockd_proto.h"

#include <tplc/host/NetService.hpp>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool u16(uint16_t& v) {
        if (end - p < 2) return false;
        memcpy(&v, p, 2);
        p += 2;
        return true;
    }
    bool u32(uint32_t& v) {
        if (end - p < 4) return false;
        memcpy(&v, p, 4);
        p += 4;
        return true;
    }
    bool blob(std::vector<uint8_t>& out) {
        uint32_t n = 0;
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        out.assign(p, p + n);
        p += n;
        return true;
    }
    bool str(std::string& out) {
        uint32_t n = 0;
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        out.assign((const char*)p, n);
        p += n;
        return true;
    }
};

struct Tx {
    std::vector<uint8_t> q;
    size_t hdr = 0;
    void raw(const void* d, size_t n) {
        const uint8_t* b = (const uint8_t*)d;
        q.insert(q.end(), b, b + n);
    }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void str(const std::string& s) {
        u32((uint32_t)s.size());
        if (!s.empty()) raw(s.data(), s.size());
    }
    void blob(const uint8_t* p, uint32_t n) {
        u32(n);
        if (n) raw(p, n);
    }
    void begin(uint16_t type, uint32_t id) {
        hdr = q.size();
        uint16_t t = type, fl = 0;
        uint32_t i = id, l = 0;
        raw(&l, 4); raw(&t, 2); raw(&fl, 2); raw(&i, 4);
    }
    void finish() {
        uint32_t l = (uint32_t)(q.size() - hdr - SOCKD_HDR_LEN);
        memcpy(q.data() + hdr, &l, 4);
    }
};

bool write_all(int fd, const uint8_t* p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return true;
}

bool read_all(int fd, uint8_t* p, size_t n) {
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += (size_t)r;
        n -= (size_t)r;
    }
    return true;
}

void serve(tplc::NetService& svc, uint16_t type, uint32_t id,
           const uint8_t* p, uint32_t len, Tx& tx) {
    const TplcNetService& t = svc.table();
    Rd rd{p, p + len};
    tx.begin(SOCKD_RESP, id);
    auto rc_only = [&](int32_t rc) { tx.i32(rc); tx.finish(); };

    switch (type) {
    case SOCKD_HELLO:
        rc_only(0);
        return;
    case SOCKD_TCP_CONNECT:
    case SOCKD_TCP_LISTEN:
    case SOCKD_UDP_BIND: {
        std::string host;
        uint16_t port = 0;
        if (!rd.str(host) || !rd.u16(port)) { rc_only(TPLC_NET_E_PARAM); return; }
        TplcNetHandle h = 0;
        int32_t rc = type == SOCKD_TCP_CONNECT
            ? t.tcp_connect((void*)&t, host.c_str(), port, &h)
            : type == SOCKD_TCP_LISTEN
                ? t.tcp_listen((void*)&t, host.c_str(), port, &h)
                : t.udp_bind((void*)&t, host.c_str(), port, &h);
        tx.i32(rc);
        tx.u32(h);
        tx.finish();
        return;
    }
    case SOCKD_TCP_CONNECT_POLL: {
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_NET_E_PARAM); return; }
        rc_only(t.tcp_connect_poll((void*)&t, h));
        return;
    }
    case SOCKD_TCP_ACCEPT: {
        uint32_t l = 0;
        if (!rd.u32(l)) { rc_only(TPLC_NET_E_PARAM); return; }
        TplcNetHandle h = 0;
        int32_t rc = t.tcp_accept((void*)&t, l, &h);
        tx.i32(rc);
        tx.u32(h);
        tx.finish();
        return;
    }
    case SOCKD_TCP_SEND: {
        uint32_t h = 0, done = 0;
        std::vector<uint8_t> data;
        if (!rd.u32(h) || !rd.blob(data)) { rc_only(TPLC_NET_E_PARAM); return; }
        int32_t rc = t.tcp_send((void*)&t, h, data.data(),
                                (uint32_t)data.size(), &done);
        tx.i32(rc);
        tx.u32(done);
        tx.finish();
        return;
    }
    case SOCKD_TCP_RECV: {
        uint32_t h = 0, cap = 0, done = 0;
        if (!rd.u32(h) || !rd.u32(cap)) { rc_only(TPLC_NET_E_PARAM); return; }
        if (cap > SOCKD_MAX_FRAME) cap = SOCKD_MAX_FRAME;
        std::vector<uint8_t> buf(cap);
        int32_t rc = t.tcp_recv((void*)&t, h, buf.data(), cap, &done);
        tx.i32(rc);
        tx.u32(done);
        tx.blob(buf.data(), rc == TPLC_NET_OK ? done : 0);
        tx.finish();
        return;
    }
    case SOCKD_TCP_CLOSE:
    case SOCKD_UDP_CLOSE: {
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_NET_E_PARAM); return; }
        rc_only(type == SOCKD_TCP_CLOSE
                    ? t.tcp_close((void*)&t, h)
                    : t.udp_close((void*)&t, h));
        return;
    }
    case SOCKD_UDP_SENDTO: {
        uint32_t h = 0, done = 0;
        std::string host;
        uint16_t port = 0;
        std::vector<uint8_t> data;
        if (!rd.u32(h) || !rd.str(host) || !rd.u16(port) || !rd.blob(data)) {
            rc_only(TPLC_NET_E_PARAM);
            return;
        }
        int32_t rc = t.udp_sendto((void*)&t, h, host.c_str(), port,
                                  data.data(), (uint32_t)data.size(), &done);
        tx.i32(rc);
        tx.u32(done);
        tx.finish();
        return;
    }
    case SOCKD_UDP_RECVFROM: {
        uint32_t h = 0, cap = 0, done = 0;
        if (!rd.u32(h) || !rd.u32(cap)) { rc_only(TPLC_NET_E_PARAM); return; }
        if (cap > SOCKD_MAX_FRAME) cap = SOCKD_MAX_FRAME;
        std::vector<uint8_t> buf(cap);
        char from[64] = {};
        uint16_t fport = 0;
        int32_t rc = t.udp_recvfrom((void*)&t, h, buf.data(), cap,
                                    from, &fport, &done);
        tx.i32(rc);
        tx.u32(done);
        tx.str(rc == TPLC_NET_OK ? std::string(from) : std::string());
        tx.u16(rc == TPLC_NET_OK ? fport : 0);
        tx.blob(buf.data(), rc == TPLC_NET_OK ? done : 0);
        tx.finish();
        return;
    }
    default:
        rc_only(TPLC_NET_E_STATE);
        return;
    }
}

} // namespace

int tplcSockdEngineMain(int control_fd) {
    int fd = control_fd;
    if (fd < 0) return 2;

    tplc::NetService svc;
    std::vector<uint8_t> in;
    while (true) {
        uint8_t hdr[SOCKD_HDR_LEN];
        if (!read_all(fd, hdr, sizeof(hdr))) break;
        uint32_t len;
        uint16_t type, flags;
        uint32_t id;
        memcpy(&len, hdr, 4);
        memcpy(&type, hdr + 4, 2);
        memcpy(&flags, hdr + 6, 2);
        memcpy(&id, hdr + 8, 4);
        (void)flags;
        if (len > SOCKD_MAX_FRAME) break;
        in.resize(len);
        if (len && !read_all(fd, in.data(), len)) break;

        Tx tx;
        if (type == SOCKD_HELLO) {
            tx.begin(SOCKD_HELLO_ACK, id);
            tx.u32(SOCKD_PROTO_VERSION);
            tx.finish();
        } else {
            serve(svc, type, id, in.data(), len, tx);
        }
        if (!tx.q.empty() && !write_all(fd, tx.q.data(), tx.q.size()))
            break;
    }
    return 0;
}

#ifndef TPLC_SOCKD_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-sockd <control-fd>\n");
        return 2;
    }
    return tplcSockdEngineMain(atoi(argv[1]));
}
#endif
