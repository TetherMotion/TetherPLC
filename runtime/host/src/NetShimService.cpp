/* NetShimService.cpp — scan-facing shim over tplc-sockd.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/NetShimService.hpp>

#include "../../sockd/sockd_proto.h"

#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace tplc {

namespace {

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

void put_u16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}
void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i)));
}
void put_str(std::vector<uint8_t>& v, const char* s) {
    uint32_t n = s ? (uint32_t)strlen(s) : 0;
    put_u32(v, n);
    if (n) v.insert(v.end(), s, s + n);
}
void put_blob(std::vector<uint8_t>& v, const void* p, uint32_t n) {
    put_u32(v, n);
    if (n && p) {
        const uint8_t* b = (const uint8_t*)p;
        v.insert(v.end(), b, b + n);
    }
}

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
    bool blob(const uint8_t*& out, uint32_t& n) {
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        out = p;
        p += n;
        return true;
    }
    bool str(char* out, size_t cap, uint32_t& n) {
        if (!u32(n) || end - p < (ptrdiff_t)n || n >= cap) return false;
        memcpy(out, p, n);
        out[n] = 0;
        p += n;
        return true;
    }
};

} // namespace

static NetShimService* self(void* p) {
    return static_cast<NetShimService*>(p);
}

NetShimService::NetShimService(int fd) : fd_(fd) {
    svc_.struct_size = sizeof(TplcNetService);
    svc_.abi_version = TPLC_NET_ABI_VERSION;
    svc_.host = this;
    svc_.tcp_connect = [](void* s, const char* h, uint16_t p,
                          TplcNetHandle* o) {
        return self(s)->tcpConnect(h, p, o);
    };
    svc_.tcp_connect_poll = [](void* s, TplcNetHandle h) {
        return self(s)->tcpConnectPoll(h);
    };
    svc_.tcp_listen = [](void* s, const char* h, uint16_t p,
                         TplcNetHandle* o) {
        return self(s)->tcpListen(h, p, o);
    };
    svc_.tcp_accept = [](void* s, TplcNetHandle l, TplcNetHandle* o) {
        return self(s)->tcpAccept(l, o);
    };
    svc_.tcp_send = [](void* s, TplcNetHandle h, const void* b, uint32_t n,
                       uint32_t* d) {
        return self(s)->tcpSend(h, b, n, d);
    };
    svc_.tcp_recv = [](void* s, TplcNetHandle h, void* b, uint32_t c,
                       uint32_t* d) {
        return self(s)->tcpRecv(h, b, c, d);
    };
    svc_.tcp_close = [](void* s, TplcNetHandle h) {
        return self(s)->tcpClose(h);
    };
    svc_.udp_bind = [](void* s, const char* h, uint16_t p,
                       TplcNetHandle* o) {
        return self(s)->udpBind(h, p, o);
    };
    svc_.udp_sendto = [](void* s, TplcNetHandle h, const char* rh,
                         uint16_t rp, const void* b, uint32_t n,
                         uint32_t* d) {
        return self(s)->udpSendTo(h, rh, rp, b, n, d);
    };
    svc_.udp_recvfrom = [](void* s, TplcNetHandle h, void* b, uint32_t c,
                           char* fh, uint16_t* fp, uint32_t* d) {
        return self(s)->udpRecvFrom(h, b, c, fh, fp, d);
    };
    svc_.udp_close = [](void* s, TplcNetHandle h) {
        return self(s)->udpClose(h);
    };
}

NetShimService::~NetShimService() {
    if (fd_ >= 0) close(fd_);
}

std::vector<uint8_t> NetShimService::rpc(
    uint16_t type, uint32_t id, const std::vector<uint8_t>& payload) {
    std::lock_guard lk(mu_);
    if (dead_ || fd_ < 0) return {};
    uint8_t hdr[SOCKD_HDR_LEN];
    uint32_t len = (uint32_t)payload.size();
    uint16_t flags = 0;
    memcpy(hdr, &len, 4);
    memcpy(hdr + 4, &type, 2);
    memcpy(hdr + 6, &flags, 2);
    memcpy(hdr + 8, &id, 4);
    if (!write_all(fd_, hdr, sizeof(hdr)) ||
        (len && !write_all(fd_, payload.data(), len))) {
        dead_ = true;
        return {};
    }
    uint8_t rh[SOCKD_HDR_LEN];
    if (!read_all(fd_, rh, sizeof(rh))) {
        dead_ = true;
        return {};
    }
    uint32_t rlen;
    uint16_t rtype, rflags;
    uint32_t rid;
    memcpy(&rlen, rh, 4);
    memcpy(&rtype, rh + 4, 2);
    memcpy(&rflags, rh + 6, 2);
    memcpy(&rid, rh + 8, 4);
    (void)rflags;
    if (rlen > SOCKD_MAX_FRAME || rid != id ||
        (rtype != SOCKD_RESP && rtype != SOCKD_HELLO_ACK)) {
        dead_ = true;
        return {};
    }
    std::vector<uint8_t> out(rlen);
    if (rlen && !read_all(fd_, out.data(), rlen)) {
        dead_ = true;
        return {};
    }
    return out;
}

int32_t NetShimService::tcpConnect(const char* host, uint16_t port,
                                   TplcNetHandle* out) {
    if (!host || !out) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_str(p, host);
    put_u16(p, port);
    auto r = rpc(SOCKD_TCP_CONNECT, next_id_++, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t NetShimService::tcpConnectPoll(TplcNetHandle h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(SOCKD_TCP_CONNECT_POLL, h, p);
    if (r.size() < 4) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t NetShimService::tcpListen(const char* host, uint16_t port,
                                  TplcNetHandle* out) {
    if (!out) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_str(p, host ? host : "");
    put_u16(p, port);
    auto r = rpc(SOCKD_TCP_LISTEN, next_id_++, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t NetShimService::tcpAccept(TplcNetHandle listener,
                                  TplcNetHandle* out) {
    if (!out) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, listener);
    auto r = rpc(SOCKD_TCP_ACCEPT, listener, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t NetShimService::tcpSend(TplcNetHandle h, const void* buf,
                                uint32_t len, uint32_t* done) {
    if (!done || (len && !buf)) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_blob(p, buf, len);
    auto r = rpc(SOCKD_TCP_SEND, h, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(done, r.data() + 4, 4);
    return rc;
}

int32_t NetShimService::tcpRecv(TplcNetHandle h, void* buf, uint32_t cap,
                                uint32_t* done) {
    if (!done || (cap && !buf)) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_u32(p, cap);
    auto r = rpc(SOCKD_TCP_RECV, h, p);
    if (r.size() < 12) return TPLC_NET_E_CLOSED;
    int32_t rc;
    uint32_t n = 0;
    memcpy(&rc, r.data(), 4);
    memcpy(done, r.data() + 4, 4);
    Rd rd{r.data() + 8, r.data() + r.size()};
    const uint8_t* data = nullptr;
    uint32_t dlen = 0;
    if (!rd.blob(data, dlen)) return TPLC_NET_E_CLOSED;
    if (rc == TPLC_NET_OK) {
        if (dlen > cap) return TPLC_NET_E_STATE;
        if (dlen) memcpy(buf, data, dlen);
        *done = dlen;
        n = dlen;
    }
    (void)n;
    return rc;
}

int32_t NetShimService::tcpClose(TplcNetHandle h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(SOCKD_TCP_CLOSE, h, p);
    if (r.size() < 4) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t NetShimService::udpBind(const char* host, uint16_t port,
                                TplcNetHandle* out) {
    if (!out) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_str(p, host ? host : "");
    put_u16(p, port);
    auto r = rpc(SOCKD_UDP_BIND, next_id_++, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t NetShimService::udpSendTo(TplcNetHandle h, const char* host,
                                  uint16_t port, const void* buf,
                                  uint32_t len, uint32_t* done) {
    if (!host || !done || (len && !buf)) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, host);
    put_u16(p, port);
    put_blob(p, buf, len);
    auto r = rpc(SOCKD_UDP_SENDTO, h, p);
    if (r.size() < 8) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(done, r.data() + 4, 4);
    return rc;
}

int32_t NetShimService::udpRecvFrom(TplcNetHandle h, void* buf,
                                    uint32_t cap, char* from_host,
                                    uint16_t* from_port, uint32_t* done) {
    if (!done || (cap && !buf)) return TPLC_NET_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_u32(p, cap);
    auto r = rpc(SOCKD_UDP_RECVFROM, h, p);
    if (r.size() < 12) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(done, r.data() + 4, 4);
    Rd rd{r.data() + 8, r.data() + r.size()};
    uint32_t slen = 0;
    char host[64] = {};
    uint16_t port = 0;
    const uint8_t* data = nullptr;
    uint32_t dlen = 0;
    if (!rd.str(host, sizeof(host), slen) || !rd.u16(port) ||
        !rd.blob(data, dlen))
        return TPLC_NET_E_CLOSED;
    if (rc == TPLC_NET_OK) {
        if (dlen > cap) return TPLC_NET_E_STATE;
        if (dlen) memcpy(buf, data, dlen);
        if (from_host) {
            strncpy(from_host, host, 63);
            from_host[63] = 0;
        }
        if (from_port) *from_port = port;
        *done = dlen;
    }
    return rc;
}

int32_t NetShimService::udpClose(TplcNetHandle h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(SOCKD_UDP_CLOSE, h, p);
    if (r.size() < 4) return TPLC_NET_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

} /* namespace tplc */
