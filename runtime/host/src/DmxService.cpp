/* DmxService.cpp — tplc-dmx DMX512 output: opt-in serial port +
 * real DMX512 frame emission (break + MAB + start code + 512
 * channel bytes at 250 kbaud).  The service opens the UART only
 * when the surface is used — no port is touched until dmx_open.
 * All IO is bounded so a cyclic scan can't stall the watchdog.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/DmxService.hpp>
#include <tether/automation/PosixSerial.hpp>
#include <tether/automation/protocols/Dmx.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace tplc {

namespace {

constexpr int kPollMs = 1500;

} // namespace

struct DmxService::Impl {
    struct Port {
        int fd = -1;
        int32_t state = 0;
        uint32_t frames = 0;
        int32_t last_error = 0;
        tether::automation::dmx::Frame frame{};
    };
    Port ports[TPLC_DMX_HDL_MAX]{};
};

DmxService::DmxService() {
    impl_ = std::make_unique<Impl>();
    svc_.struct_size = sizeof(TplcDmxService);
    svc_.abi_version = TPLC_DMX_ABI_VERSION;
    svc_.host = this;
    svc_.dmx_open = [](void* s, const char* p, uint32_t b, uint32_t* o)
        { return self(s)->open(s, p, b, o); };
    svc_.dmx_close = [](void* s, uint32_t h)
        { return self(s)->close(s, h); };
    svc_.dmx_status = [](void* s, uint32_t h, TplcDmxStatus* o)
        { return self(s)->status(s, h, o); };
    svc_.dmx_set_channel = [](void* s, uint32_t h, uint32_t c, uint32_t v)
        { return self(s)->setChannel(s, h, c, v); };
    svc_.dmx_set_channels = [](void* s, uint32_t h, uint32_t st,
                               const uint8_t* v, uint32_t n)
        { return self(s)->setChannels(s, h, st, v, n); };
    svc_.dmx_send_frame = [](void* s, uint32_t h)
        { return self(s)->sendFrame(s, h); };
}

DmxService::~DmxService() {
    for (auto& p : impl_->ports)
        if (p.fd >= 0) ::close(p.fd);
}

int32_t DmxService::open(void*, const char* path, uint32_t baud,
                         uint32_t* out_handle) {
    if (!path || !*path || !out_handle) return TPLC_DMX_E_PARAM;
    for (uint32_t i = 0; i < TPLC_DMX_HDL_MAX; ++i) {
        if (impl_->ports[i].fd < 0) {
            /* DMX512 is 8N2 at 250 kbaud unless the caller explicitly
               selects a test/emulation rate.  Linux termios2 support in
               the shared serial core programs the real custom rate. */
            tether::automation::PosixSerialConfig cfg;
            cfg.baud = baud ? baud : 250000;
            cfg.data_bits = 8;
            cfg.parity = tether::automation::SerialParity::None;
            cfg.stop_bits = tether::automation::SerialStopBits::Two;
            const int fd = tether::automation::openPosixSerial(path, cfg, nullptr);
            if (fd < 0) return TPLC_DMX_E_NOSERIAL;
            auto& p = impl_->ports[i];
            p.fd = fd; p.state = 1; p.frames = 0; p.last_error = 0;
            p.frame = tether::automation::dmx::Frame{};  /* start code 0 */
            *out_handle = i + 1;
            return TPLC_DMX_OK;
        }
    }
    return TPLC_DMX_E_HANDLE;
}

int32_t DmxService::close(void*, uint32_t h) {
    if (h == 0 || h > TPLC_DMX_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_DMX_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    ::close(p.fd); p.fd = -1; p.state = 0;
    return TPLC_DMX_OK;
}

int32_t DmxService::status(void*, uint32_t h, TplcDmxStatus* out) {
    if (!out) return TPLC_DMX_E_PARAM;
    std::memset(out, 0, sizeof(*out));
    if (h == 0 || h > TPLC_DMX_HDL_MAX || impl_->ports[h - 1].fd < 0) {
        out->state = 0;
        return TPLC_DMX_OK;
    }
    const auto& p = impl_->ports[h - 1];
    out->state = p.state;
    out->frames_sent = p.frames;
    out->last_error = p.last_error;
    return TPLC_DMX_OK;
}

int32_t DmxService::setChannel(void*, uint32_t h, uint32_t channel,
                               uint32_t value) {
    if (h == 0 || h > TPLC_DMX_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_DMX_E_HANDLE;
    if (channel < 1 || channel > TPLC_DMX_CHANNELS || value > 255)
        return TPLC_DMX_E_PARAM;
    auto& p = impl_->ports[h - 1];
    p.frame.channels[channel - 1] = uint8_t(value);
    return TPLC_DMX_OK;
}

int32_t DmxService::setChannels(void*, uint32_t h, uint32_t start,
                                const uint8_t* values, uint32_t count) {
    if (h == 0 || h > TPLC_DMX_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_DMX_E_HANDLE;
    if (start < 1 || start > TPLC_DMX_CHANNELS || (!values && count))
        return TPLC_DMX_E_PARAM;
    auto& p = impl_->ports[h - 1];
    uint32_t end = start + count > TPLC_DMX_CHANNELS + 1
                   ? TPLC_DMX_CHANNELS + 1 : start + count;
    for (uint32_t i = start; i < end; ++i)
        p.frame.channels[i - 1] = values[i - start];
    return TPLC_DMX_OK;
}

int32_t DmxService::sendFrame(void*, uint32_t h) {
    if (h == 0 || h > TPLC_DMX_HDL_MAX || impl_->ports[h - 1].fd < 0)
        return TPLC_DMX_E_HANDLE;
    auto& p = impl_->ports[h - 1];
    /* break + MAB: pull the line low ~100us then release ~12us,
       then the start code + 512 channel bytes. */
    ioctl(p.fd, TIOCSBRK, 0);
    tcdrain(p.fd);
    usleep(120);
    ioctl(p.fd, TIOCCBRK, 0);
    usleep(12);
    const auto bytes = tether::automation::dmx::encodeFrame(p.frame);
    int ioerr = 0;
    if (!tether::automation::posixWriteAll(p.fd, bytes.data(), bytes.size(), kPollMs, &ioerr)) {
        p.last_error = ioerr;
        return TPLC_DMX_E_IO;
    }
    p.frames++;
    p.state = 2;
    return TPLC_DMX_OK;
}

} // namespace tplc
