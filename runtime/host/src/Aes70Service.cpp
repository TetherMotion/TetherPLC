/* Aes70Service.cpp — tplc-aes70 OCA client: OSCP+OCP codec over
 * TCP.  Wire format is real OCP.1 (Tether
 * tether/automation/aes70/Ocp.hpp): 10-byte sync frame
 * (0x3B + ver + pduSize + pduType + msgCount) carrying OCA
 * messages — command = msgSize+handle+targetONo+level+index+
 * paramCount+params, response = msgSize+handle+status+
 * paramCount+params.  All socket IO nonblocking + poll-bounded
 * under the watchdog.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/Aes70Service.hpp>
#include "tether/automation/aes70/Ocp.hpp"

namespace a7c = tether::automation::aes70;

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace tplc {

namespace {

constexpr int kPollMs = 1500;

bool waitFd(int fd, short ev, int ms) {
    pollfd p{fd, ev, 0};
    return poll(&p, 1, ms) > 0 && (p.revents & (ev | POLLERR | POLLHUP));
}

bool sendAll(int fd, const uint8_t* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, MSG_NOSIGNAL);
        if (w > 0) { off += size_t(w); continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!waitFd(fd, POLLOUT, kPollMs)) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool recvN(int fd, uint8_t* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = recv(fd, p + off, n - off, 0);
        if (r > 0) { off += size_t(r); continue; }
        if (r == 0) return false;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (!waitFd(fd, POLLIN, kPollMs)) return false;
            continue;
        }
        return false;
    }
    return true;
}

using a7c::PDU_KA;
using a7c::PDU_NTF;
using a7c::PDU_RSP;
/* OCP.1 command parameter section = u8 paramCount + raw params.
   The ABI hands us one opaque parameter blob, so it goes out as
   a single parameter (count 1, or 0 when empty). */
inline std::vector<uint8_t> paramSection(const uint8_t* params,
                                         uint32_t plen) {
    std::vector<uint8_t> s;
    s.reserve(plen + 1);
    s.push_back(plen ? 1 : 0);
    if (plen) s.insert(s.end(), params, params + plen);
    return s;
}
inline std::vector<uint8_t> buildCmd(uint32_t handle, uint32_t target_ono,
                                     uint32_t method_id,
                                     const std::vector<uint8_t>& psec) {
    return a7c::buildCmdFrame(handle, target_ono, method_id,
                              psec.data(), psec.size());
}
inline std::vector<uint8_t> buildKeepalive() {
    return a7c::buildKeepaliveFrame();
}

} // namespace

struct Aes70Service::Impl {
    struct Conn {
        int fd = -1;
        int32_t state = 0;
        uint32_t rx_total = 0, tx_total = 0;
        int32_t last_error = 0;
        uint32_t next_handle = 1;
    };
    Conn conns[TPLC_AES70_HDL_MAX]{};
};

Aes70Service::Aes70Service() {
    impl_ = std::make_unique<Impl>();
    svc_.struct_size = sizeof(TplcAes70Service);
    svc_.abi_version = TPLC_AES70_ABI_VERSION;
    svc_.host = this;
    svc_.aes70_connect = [](void* s, const char* h, uint32_t p, uint32_t* o)
        { return self(s)->connect(s, h, p, o); };
    svc_.aes70_disconnect = [](void* s, uint32_t h)
        { return self(s)->disconnect(s, h); };
    svc_.aes70_status = [](void* s, uint32_t h, TplcAes70Status* o)
        { return self(s)->status(s, h, o); };
    svc_.aes70_call = [](void* s, uint32_t h, uint32_t t, uint32_t m,
                         const uint8_t* p, uint32_t n, uint32_t* o2)
        { return self(s)->call(s, h, t, m, p, n, o2); };
    svc_.aes70_keepalive = [](void* s, uint32_t h)
        { return self(s)->keepalive(s, h); };
    svc_.aes70_receive = [](void* s, uint32_t h, uint32_t* o2,
                            uint32_t* sc, uint8_t* pl, uint32_t cap)
        { return self(s)->receive(s, h, o2, sc, pl, cap); };
}

Aes70Service::~Aes70Service() {
    for (auto& c : impl_->conns)
        if (c.fd >= 0) close(c.fd);
}

int32_t Aes70Service::connect(void*, const char* host, uint32_t port,
                              uint32_t* out_handle) {
    if (!host || !*host || !out_handle) return TPLC_AES70_E_PARAM;
    for (uint32_t i = 0; i < TPLC_AES70_HDL_MAX; ++i) {
        if (impl_->conns[i].fd < 0) {
            int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
            if (fd < 0) return TPLC_AES70_E_CONN;
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(uint16_t(port ? port : 65000));
            if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
                hostent* he = gethostbyname(host);
                if (!he) { close(fd); return TPLC_AES70_E_CONN; }
                memcpy(&a.sin_addr, he->h_addr, 4);
            }
            if (::connect(fd, (sockaddr*)&a, sizeof(a)) < 0 &&
                errno != EINPROGRESS) { close(fd); return TPLC_AES70_E_CONN; }
            if (!waitFd(fd, POLLOUT, kPollMs)) { close(fd); return TPLC_AES70_E_CONN; }
            int err = 0; socklen_t l = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
            if (err) { close(fd); return TPLC_AES70_E_CONN; }
            auto& c = impl_->conns[i];
            c.fd = fd; c.state = 1; c.next_handle = 1;
            *out_handle = i + 1;
            return TPLC_AES70_OK;
        }
    }
    return TPLC_AES70_E_HANDLE;
}

int32_t Aes70Service::disconnect(void*, uint32_t h) {
    if (h == 0 || h > TPLC_AES70_HDL_MAX || impl_->conns[h - 1].fd < 0)
        return TPLC_AES70_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    close(c.fd); c.fd = -1; c.state = 0;
    return TPLC_AES70_OK;
}

int32_t Aes70Service::status(void*, uint32_t h, TplcAes70Status* out) {
    if (!out) return TPLC_AES70_E_PARAM;
    std::memset(out, 0, sizeof(*out));
    if (h == 0 || h > TPLC_AES70_HDL_MAX || impl_->conns[h - 1].fd < 0) {
        out->state = 0;
        return TPLC_AES70_OK;
    }
    const auto& c = impl_->conns[h - 1];
    out->state = c.state;
    out->rx_total = c.rx_total;
    out->tx_total = c.tx_total;
    out->last_error = c.last_error;
    return TPLC_AES70_OK;
}

int32_t Aes70Service::call(void*, uint32_t h, uint32_t target_ono,
                           uint32_t method_id, const uint8_t* params,
                           uint32_t plen, uint32_t* out_handle2) {
    if (h == 0 || h > TPLC_AES70_HDL_MAX || impl_->conns[h - 1].fd < 0)
        return TPLC_AES70_E_HANDLE;
    if (!params && plen) return TPLC_AES70_E_PARAM;
    auto& c = impl_->conns[h - 1];
    uint32_t handle = c.next_handle++;
    auto psec = paramSection(params, plen);
    auto frame = buildCmd(handle, target_ono, method_id, psec);
    if (!sendAll(c.fd, frame.data(), frame.size())) {
        c.last_error = errno; return TPLC_AES70_E_PROTO;
    }
    c.tx_total++;
    if (out_handle2) *out_handle2 = handle;
    return TPLC_AES70_OK;
}

int32_t Aes70Service::keepalive(void*, uint32_t h) {
    if (h == 0 || h > TPLC_AES70_HDL_MAX || impl_->conns[h - 1].fd < 0)
        return TPLC_AES70_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    auto f = buildKeepalive();
    if (!sendAll(c.fd, f.data(), f.size())) {
        c.last_error = errno; return TPLC_AES70_E_PROTO;
    }
    c.tx_total++;
    return TPLC_AES70_OK;
}

int32_t Aes70Service::receive(void*, uint32_t h, uint32_t* out_handle2,
                              uint32_t* out_status, uint8_t* payload,
                              uint32_t cap) {
    if (h == 0 || h > TPLC_AES70_HDL_MAX || impl_->conns[h - 1].fd < 0)
        return TPLC_AES70_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    if (!waitFd(c.fd, POLLIN, 0)) return TPLC_AES70_E_NOMSG;
    /* OCP.1 sync header: 0x3B + ver(2) + pduSize(4) + pduType(1) +
       msgCount(2) = 10 bytes */
    uint8_t hdr[a7c::OCP1_HDR_LEN];
    if (!recvN(c.fd, hdr, sizeof(hdr))) {
        c.last_error = errno; return TPLC_AES70_E_PROTO;
    }
    a7c::Ocp1Header fh;
    if (!a7c::parseOcp1Header(hdr, fh)) {
        c.last_error = -1; return TPLC_AES70_E_PROTO;
    }
    c.rx_total++;
    if (fh.pduSize > (1u << 20)) return TPLC_AES70_E_PROTO;
    std::vector<uint8_t> body(fh.pduSize);
    if (fh.pduSize && !recvN(c.fd, body.data(), fh.pduSize)) {
        c.last_error = errno; return TPLC_AES70_E_PROTO;
    }
    if (fh.pduType == PDU_KA || fh.pduSize == 0) {
        return TPLC_AES70_E_NOMSG;
    }
    /* walk the frame's messages; each starts with a u32 msgSize
       (inclusive).  Surface the first response/notification. */
    const bool want = fh.pduType == PDU_RSP || fh.pduType == PDU_NTF;
    size_t off = 0;
    while (off + 4 <= body.size()) {
        uint32_t msize = a7c::rd32be(body.data() + off);
        if (msize < 4 || off + msize > body.size()) break;
        if (want) {
            a7c::OcaMessage msg;
            if (a7c::parseOcaMessage(fh.pduType, body.data() + off,
                                     msize, msg)) {
                if (out_handle2) *out_handle2 = msg.handle;
                if (out_status) *out_status = msg.status;
                uint32_t n = msg.paramsLen < cap ? msg.paramsLen : cap;
                if (payload && n) std::memcpy(payload, msg.params, n);
                return int32_t(n);
            }
        }
        off += msize;
    }
    return TPLC_AES70_E_NOMSG;
}

} // namespace tplc
