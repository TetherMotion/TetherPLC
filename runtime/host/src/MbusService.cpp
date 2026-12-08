/* MbusService.cpp — tplc-mbus wired M-Bus master: opt-in serial
 * port + real M-Bus framing (short 10 C A CS 16, long 68 L L 68 C A
 * CI data CS 16, ack E5) at 2400 8E1.  The serial port is only
 * opened when the surface is used.  All IO is bounded so a cyclic
 * scan can't stall the watchdog.  SPDX-License-Identifier:
 * Apache-2.0 OR MPL-2.0 */

#include <tplc/host/MbusService.hpp>
#include <tether/automation/PosixSerial.hpp>
#include <tether/automation/protocols/Mbus.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <unistd.h>
#include <vector>

namespace tplc {

namespace {

constexpr int kPollMs = 1500;

} // namespace

struct MbusService::Impl {
    struct Port {
        int fd = -1;
        int32_t state = 0;
        uint32_t tx = 0, rx = 0;
        int32_t last_error = 0;
        /* rx accumulation — a burst may split a 68.. frame */
        uint8_t rxbuf[260];
        size_t   rxlen = 0;
    };
    Port ports[TPLC_MBUS_HDL_MAX]{};
};

MbusService::MbusService() {
    impl_ = std::make_unique<Impl>();
    svc_.struct_size = sizeof(TplcMbusService);
    svc_.abi_version = TPLC_MBUS_ABI_VERSION;
    svc_.host = this;
    svc_.mbus_open = [](void* s, const char* p, uint32_t* o)
        { return self(s)->open(s, p, o); };
    svc_.mbus_close = [](void* s, uint32_t h)
        { return self(s)->close(s, h); };
    svc_.mbus_status = [](void* s, uint32_t h, TplcMbusStatus* o)
        { return self(s)->status(s, h, o); };
    svc_.mbus_short = [](void* s, uint32_t h, uint32_t c, uint32_t a)
        { return self(s)->shortFrame(s, h, c, a); };
    svc_.mbus_long = [](void* s, uint32_t h, uint32_t c, uint32_t a,
                        uint32_t ci, const uint8_t* d, uint32_t n)
        { return self(s)->longFrame(s, h, c, a, ci, d, n); };
    svc_.mbus_receive = [](void* s, uint32_t h, uint32_t* k,
                           uint8_t* pl, uint32_t cap)
        { return self(s)->receive(s, h, k, pl, cap); };
}

MbusService::~MbusService() {
    for (auto& p : impl_->ports)
        if (p.fd >= 0) ::close(p.fd);
}

int32_t MbusService::open(void*, const char* path, uint32_t* out_handle) {
    if (!path || !*path || !out_handle) return TPLC_MBUS_E_PARAM;
    for (uint32_t i = 0; i < TPLC_MBUS_HDL_MAX; ++i) {
        if (impl_->ports[i].fd < 0) {
            /* opt-in: only now is the port touched */
            tether::automation::PosixSerialConfig cfg;
            cfg.baud = 2400;
            cfg.data_bits = 8;
            cfg.parity = tether::automation::SerialParity::Even;
            cfg.stop_bits = tether::automation::SerialStopBits::One;
            const int fd = tether::automation::openPosixSerial(path, cfg, nullptr);
            if (fd < 0) return TPLC_MBUS_E_NOSERIAL;
            auto& p = impl_->ports[i];
            p.fd = fd; p.state = 1; p.tx = 0; p.rx = 0; p.last_error = 0;
            *out_handle = i + 1;
            return TPLC_MBUS_OK;
        }
    }
    return TPLC_MBUS_E_HANDLE;
}

int32_t MbusService::close(void*, uint32_t h) {
    if (h == 0 || h > TPLC_MBUS_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_MBUS_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    ::close(p.fd); p.fd = -1; p.state = 0;
    return TPLC_MBUS_OK;
}

int32_t MbusService::status(void*, uint32_t h, TplcMbusStatus* out) {
    if (!out) return TPLC_MBUS_E_PARAM;
    std::memset(out, 0, sizeof(*out));
    if (h == 0 || h > TPLC_MBUS_HDL_MAX || impl_->ports[h - 1].fd < 0) {
        out->state = 0;
        return TPLC_MBUS_OK;
    }
    const auto& p = impl_->ports[h - 1];
    out->state = p.state;
    out->tx_total = p.tx;
    out->rx_total = p.rx;
    out->last_error = p.last_error;
    return TPLC_MBUS_OK;
}

int32_t MbusService::shortFrame(void*, uint32_t h, uint32_t control,
                                uint32_t address) {
    if (h == 0 || h > TPLC_MBUS_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_MBUS_E_HANDLE;
    if (control > 0xFF || address > 0xFF) return TPLC_MBUS_E_PARAM;
    auto& p = impl_->ports[h - 1];
    const auto f = tether::automation::mbus::encodeShortFrame(
        uint8_t(control), uint8_t(address));
    int ioerr = 0;
    if (!tether::automation::posixWriteAll(p.fd, f.data(), f.size(), kPollMs, &ioerr)) {
        p.last_error = ioerr;
        return TPLC_MBUS_E_IO;
    }
    p.tx++;
    return TPLC_MBUS_OK;
}

int32_t MbusService::longFrame(void*, uint32_t h, uint32_t control,
                               uint32_t address, uint32_t ci,
                               const uint8_t* data, uint32_t len) {
    if (h == 0 || h > TPLC_MBUS_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_MBUS_E_HANDLE;
    if (control > 0xFF || address > 0xFF || ci > 0xFF || len > 252 ||
        (!data && len))
        return TPLC_MBUS_E_PARAM;
    auto& p = impl_->ports[h - 1];
    const auto f = tether::automation::mbus::encodeLongFrame(
        uint8_t(control), uint8_t(address), uint8_t(ci),
        std::span<const uint8_t>(data, len));
    if (!f) return TPLC_MBUS_E_PARAM;
    int ioerr = 0;
    if (!tether::automation::posixWriteAll(p.fd, f->data(), f->size(), kPollMs, &ioerr)) {
        p.last_error = ioerr;
        return TPLC_MBUS_E_IO;
    }
    p.tx++;
    return TPLC_MBUS_OK;
}

int32_t MbusService::receive(void*, uint32_t h, uint32_t* out_kind,
                             uint8_t* payload, uint32_t cap) {
    if (h == 0 || h > TPLC_MBUS_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_MBUS_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    /* accumulate a burst — an M-Bus response is an E5 ack or a
       68 L L 68 ... CS 16 long frame; a burst may split it */
    uint8_t tmp[256];
    ssize_t r = read(p.fd, tmp, sizeof(tmp));
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        p.last_error = errno;
        return TPLC_MBUS_E_IO;
    }
    if (r > 0) {
        if (p.rxlen + size_t(r) > sizeof(p.rxbuf)) p.rxlen = 0;
        std::memcpy(p.rxbuf + p.rxlen, tmp, size_t(r));
        p.rxlen += size_t(r);
    }
    const auto frame = tether::automation::mbus::decodeBuffered(
        std::span<const uint8_t>(p.rxbuf, p.rxlen));
    if (!frame) return TPLC_MBUS_E_NOMSG;
    if (frame->kind == tether::automation::mbus::Frame::Kind::Ack) {
        if (out_kind) *out_kind = 0xE5;
    } else {
        if (out_kind) *out_kind = 0x68;
    }
    const uint32_t n = frame->body.size() < cap
        ? uint32_t(frame->body.size()) : cap;
    if (payload && n) std::memcpy(payload, frame->body.data(), n);
    std::memmove(p.rxbuf, p.rxbuf + frame->consumed, p.rxlen - frame->consumed);
    p.rxlen -= frame->consumed;
    p.rx++;
    return frame->kind == tether::automation::mbus::Frame::Kind::Ack
        ? TPLC_MBUS_OK : int32_t(n);
}

} // namespace tplc
