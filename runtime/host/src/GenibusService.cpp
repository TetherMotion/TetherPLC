/* GenibusService.cpp — tplc-genibus: GENIbus telegrams over an
 * opt-in serial port (9600 8E1).  GENIbus framing:
 *   SD(0x27) LE LEr DA SA [APDU..] CRChi CRClo
 * LE counts DA+SA+APDU; LEr repeats LE.  CRC-16 (CCITT, poly
 * 0x1021, init 0xFFFF) covers LE..end-of-APDU.  Bounded and
 * nonblocking — cyclic PLC tasks must never stall on the bus.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#include <tplc/host/GenibusService.hpp>
#include <tether/automation/PosixSerial.hpp>
#include <tether/automation/protocols/Genibus.hpp>

#include <cstring>
#include <vector>
#include <cerrno>
#include <unistd.h>

namespace tplc {
namespace {

constexpr uint32_t kHdlMax = TPLC_GENIBUS_HDL_MAX;

struct Port {
    int fd = -1;
    int state = 0;
    uint32_t tx = 0, rx = 0;
    int32_t last_error = 0;
    /* rx accumulation — a telegram may split across reads, and
       one read may carry several telegrams */
    uint8_t rxbuf[512];
    size_t rxlen = 0;
};

} /* namespace */

struct GenibusService::Impl {
    Port ports[kHdlMax];
};

GenibusService::GenibusService() {
    impl_ = std::make_unique<Impl>();
    svc_.struct_size = sizeof(TplcGenibusService);
    svc_.abi_version = TPLC_GENIBUS_ABI_VERSION;
    svc_.host = this;
    svc_.genibus_open = [](void* s, const char* p, uint32_t* o)
        { return self(s)->open(s, p, o); };
    svc_.genibus_close = [](void* s, uint32_t h)
        { return self(s)->close(s, h); };
    svc_.genibus_status = [](void* s, uint32_t h, TplcGenibusStatus* o)
        { return self(s)->status(s, h, o); };
    svc_.genibus_send = [](void* s, uint32_t h, uint32_t da,
                           uint32_t sa, const uint8_t* p, uint32_t n)
        { return self(s)->send(s, h, da, sa, p, n); };
    svc_.genibus_receive = [](void* s, uint32_t h, uint32_t* da,
                            uint32_t* sa, uint8_t* p, uint32_t c)
        { return self(s)->receive(s, h, da, sa, p, c); };
}

GenibusService::~GenibusService() {
    for (auto& p : impl_->ports)
        if (p.fd >= 0) ::close(p.fd);
}

int32_t GenibusService::open(void*, const char* path,
                             uint32_t* out_handle) {
    if (!path || !*path || !out_handle) return TPLC_GENIBUS_E_PARAM;
    for (uint32_t i = 0; i < kHdlMax; ++i) {
        if (impl_->ports[i].fd < 0) {
            tether::automation::PosixSerialConfig cfg;
            cfg.baud = 9600;
            cfg.data_bits = 8;
            cfg.parity = tether::automation::SerialParity::Even;
            cfg.stop_bits = tether::automation::SerialStopBits::One;
            const int fd = tether::automation::openPosixSerial(path, cfg, nullptr);
            if (fd < 0) return TPLC_GENIBUS_E_NOSERIAL;
            auto& p = impl_->ports[i];
            p.fd = fd; p.state = 1; p.tx = 0; p.rx = 0;
            p.last_error = 0; p.rxlen = 0;
            *out_handle = i + 1;
            return TPLC_GENIBUS_OK;
        }
    }
    return TPLC_GENIBUS_E_HANDLE;
}

int32_t GenibusService::close(void*, uint32_t h) {
    if (h == 0 || h > kHdlMax || impl_->ports[h - 1].fd < 0)
        return TPLC_GENIBUS_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    ::close(p.fd); p.fd = -1; p.state = 0;
    return TPLC_GENIBUS_OK;
}

int32_t GenibusService::status(void*, uint32_t h,
                               TplcGenibusStatus* out) {
    if (!out) return TPLC_GENIBUS_E_PARAM;
    std::memset(out, 0, sizeof(*out));
    if (h == 0 || h > kHdlMax || impl_->ports[h - 1].fd < 0) {
        out->state = 0;
        return TPLC_GENIBUS_OK;
    }
    const auto& p = impl_->ports[h - 1];
    out->state = p.state;
    out->tx_total = p.tx;
    out->rx_total = p.rx;
    out->last_error = p.last_error;
    return TPLC_GENIBUS_OK;
}

int32_t GenibusService::send(void*, uint32_t h, uint32_t da,
                             uint32_t sa, const uint8_t* apdu,
                             uint32_t len) {
    if (h == 0 || h > kHdlMax || impl_->ports[h - 1].fd < 0)
        return TPLC_GENIBUS_E_HANDLE;
    if (da > 0xFF || sa > 0xFF || len > 248 || (!apdu && len))
        return TPLC_GENIBUS_E_PARAM;
    auto& p = impl_->ports[h - 1];
    const auto f = tether::automation::genibus::encodeTelegram(
        uint8_t(da), uint8_t(sa), std::span<const uint8_t>(apdu, len));
    if (!f) return TPLC_GENIBUS_E_PARAM;
    int ioerr = 0;
    if (!tether::automation::posixWriteAll(p.fd, f->data(), f->size(), 0, &ioerr)) {
        p.last_error = ioerr;
        return TPLC_GENIBUS_E_IO;
    }
    p.tx++;
    return TPLC_GENIBUS_OK;
}

int32_t GenibusService::receive(void*, uint32_t h, uint32_t* out_da,
                                uint32_t* out_sa, uint8_t* payload,
                                uint32_t cap) {
    if (h == 0 || h > kHdlMax || impl_->ports[h - 1].fd < 0)
        return TPLC_GENIBUS_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    /* accumulate, then always scan buffered bytes — one read may
       carry several telegrams */
    uint8_t tmp[256];
    ssize_t r = read(p.fd, tmp, sizeof(tmp));
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        p.last_error = errno;
        return TPLC_GENIBUS_E_IO;
    }
    /* VMIN=0/VTIME=0 raw mode: empty read returns 0, not EAGAIN */
    if (r > 0) {
        if (p.rxlen + size_t(r) > sizeof(p.rxbuf)) p.rxlen = 0;
        std::memcpy(p.rxbuf + p.rxlen, tmp, size_t(r));
        p.rxlen += size_t(r);
    }

    const auto telegram = tether::automation::genibus::decodeBuffered(
        std::span<const uint8_t>(p.rxbuf, p.rxlen));
    if (!telegram) return TPLC_GENIBUS_E_NOMSG;
    if (out_da) *out_da = telegram->da;
    if (out_sa) *out_sa = telegram->sa;
    uint32_t n = telegram->apdu.size() < cap
        ? uint32_t(telegram->apdu.size()) : cap;
    if (payload && n) std::memcpy(payload, telegram->apdu.data(), n);
    std::memmove(p.rxbuf, p.rxbuf + telegram->consumed,
                 p.rxlen - telegram->consumed);
    p.rxlen -= telegram->consumed;
    p.rx++;
    return int32_t(n);
}

} /* namespace tplc */
