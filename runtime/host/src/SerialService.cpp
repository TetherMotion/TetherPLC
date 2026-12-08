/* SerialService.cpp — POSIX termios serial service.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/SerialService.hpp>
#include <tether/automation/PosixSerial.hpp>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

namespace tplc {

static SerialService* self(void* p) { return static_cast<SerialService*>(p); }

SerialService::SerialService() {
    svc_.struct_size   = sizeof(TplcSerialService);
    svc_.abi_version   = TPLC_SERIAL_ABI_VERSION;
    svc_.host          = this;
    svc_.serial_open   = [](void* s, const char* d, uint32_t b, uint8_t db,
                            uint8_t pa, uint8_t sb, uint32_t f,
                            TplcSerialHandle* o) {
        return self(s)->serialOpen(s, d, b, db, pa, sb, f, o);
    };
    svc_.serial_write  = [](void* s, TplcSerialHandle h, const void* b,
                            uint32_t l, uint32_t* d) {
        return self(s)->serialWrite(s, h, b, l, d);
    };
    svc_.serial_read   = [](void* s, TplcSerialHandle h, void* b,
                            uint32_t c, uint32_t* d) {
        return self(s)->serialRead(s, h, b, c, d);
    };
    svc_.serial_flush  = [](void* s, TplcSerialHandle h, uint8_t p) {
        return self(s)->serialFlush(s, h, p);
    };
    svc_.serial_rs485  = [](void* s, TplcSerialHandle h, uint8_t e) {
        return self(s)->serialRs485(s, h, e);
    };
    svc_.serial_close  = [](void* s, TplcSerialHandle h) {
        return self(s)->serialClose(s, h);
    };
}

int* SerialService::find(TplcSerialHandle h) {
    auto it = fds_.find(h);
    return it == fds_.end() ? nullptr : &it->second;
}

void SerialService::drop(TplcSerialHandle h) {
    auto it = fds_.find(h);
    if (it != fds_.end()) {
        ::close(it->second);
        fds_.erase(it);
    }
}

int32_t SerialService::mapErr(int e) {
    switch (e) {
    case EAGAIN:         return TPLC_SERIAL_E_AGAIN;
    case EBADF:
    case ENXIO:       return TPLC_SERIAL_E_CLOSED;
    case EINVAL:      return TPLC_SERIAL_E_PARAM;
    default:          return TPLC_SERIAL_E_IO;
    }
}

int32_t SerialService::serialOpen(void* s, const char* device_path,
                                  uint32_t baud, uint8_t databits,
                                  uint8_t parity, uint8_t stopbits,
                                  uint32_t flags, TplcSerialHandle* out) {
    (void)s;
    if (!out || !device_path || !*device_path || databits < 5 ||
        databits > 8 || parity > 2 || (stopbits != 1 && stopbits != 2))
        return TPLC_SERIAL_E_PARAM;
    tether::automation::PosixSerialConfig cfg;
    cfg.baud = baud;
    cfg.data_bits = databits;
    cfg.parity = parity == TPLC_SERIAL_PARITY_EVEN
                     ? tether::automation::SerialParity::Even
               : parity == TPLC_SERIAL_PARITY_ODD
                     ? tether::automation::SerialParity::Odd
                     : tether::automation::SerialParity::None;
    cfg.stop_bits = stopbits == 2 ? tether::automation::SerialStopBits::Two
                                  : tether::automation::SerialStopBits::One;
    cfg.rs485 = (flags & TPLC_SERIAL_F_RS485) != 0;
    /* USB serial adapters commonly reject kernel RS485 mode; opening the
       byte stream must not fail merely because direction control is
       unavailable.  serial_rs485 remains the explicit dynamic control op. */
    const int fd = tether::automation::openPosixSerial(device_path, cfg, nullptr);
    if (fd < 0) {
        /* Retry without driver RS485 rather than making the whole port
           unavailable on adapters without TIOCSRS485 support. */
        if (cfg.rs485) {
            cfg.rs485 = false;
        } else {
            return TPLC_SERIAL_E_OPEN;
        }
    }
    int final_fd = fd;
    if (final_fd < 0)
        final_fd = tether::automation::openPosixSerial(device_path, cfg, nullptr);
    if (final_fd < 0) return TPLC_SERIAL_E_OPEN;
    TplcSerialHandle h = next_handle_++;
    if (h == TPLC_SERIAL_HANDLE_INVALID) h = next_handle_++;
    fds_[h] = final_fd;
    *out = h;
    return TPLC_SERIAL_OK;
}

int32_t SerialService::serialWrite(void* s, TplcSerialHandle h,
                                   const void* buf, uint32_t len,
                                   uint32_t* done) {
    (void)s;
    int* fd = find(h);
    if (!fd || !buf || !done) return TPLC_SERIAL_E_STATE;
    if (len == 0) { *done = 0; return TPLC_SERIAL_OK; }
    ssize_t n = ::write(*fd, buf, len);
    if (n < 0) return mapErr(errno);
    *done = (uint32_t)n;
    return TPLC_SERIAL_OK;
}

int32_t SerialService::serialRead(void* s, TplcSerialHandle h,
                                  void* buf, uint32_t cap,
                                  uint32_t* done) {
    (void)s;
    int* fd = find(h);
    if (!fd || !buf || !done) return TPLC_SERIAL_E_STATE;
    if (cap == 0) { *done = 0; return TPLC_SERIAL_OK; }
    ssize_t n = ::read(*fd, buf, cap);
    if (n < 0) return mapErr(errno);
    *done = (uint32_t)n;
    return TPLC_SERIAL_OK;
}

int32_t SerialService::serialFlush(void* s, TplcSerialHandle h,
                                   uint8_t purge) {
    (void)s;
    int* fd = find(h);
    if (!fd) return TPLC_SERIAL_E_STATE;
    int w = 0;
    if (purge & 1) w |= TCIFLUSH;
    if (purge & 2) w |= TCOFLUSH;
    if (w == 0) w = TCIOFLUSH;
    if (tcflush(*fd, w) < 0) return mapErr(errno);
    return TPLC_SERIAL_OK;
}

int32_t SerialService::serialRs485(void* s, TplcSerialHandle h,
                                   uint8_t enable) {
    (void)s;
    int* fd = find(h);
    if (!fd) return TPLC_SERIAL_E_STATE;
    /* Best effort like the legacy service: generic USB-serial adapters and
       ptys often have no kernel RS485 direction control, but the byte stream
       remains usable and this ABI historically treated the operation as a
       driver-dependent no-op rather than a hard failure. */
    tether::automation::PosixSerialConfig cfg;
    (void)tether::automation::configurePosixRs485(*fd, enable != 0, cfg, nullptr);
    return TPLC_SERIAL_OK;
}

int32_t SerialService::serialClose(void* s, TplcSerialHandle h) {
    (void)s;
    drop(h);
    return TPLC_SERIAL_OK;
}

} /* namespace tplc */
