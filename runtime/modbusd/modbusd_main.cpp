/* tplc-modbusd — out-of-sandbox Modbus helper.
 *
 * TCP/UDP use the existing ModbusService nonblocking transaction
 * machine.  RTU uses Tether's modbus stack (SerialPortLink +
 * RtuChannel + BusExecutor + ModbusClient) on a worker thread so the
 * helper's control loop never blocks.  The in-process shim sees the
 * same TplcModbusService begin/poll/abort contract either way.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "modbusd_proto.h"

#include <tplc/host/ModbusService.hpp>
#include <tplc/tplc_modbus.h>

#include <tether/modbus/client/BusExecutor.hpp>
#include <tether/modbus/client/ModbusClient.hpp>
#include <tether/modbus/link/Channel.hpp>
#include <tether/modbus/link/SerialConfig.hpp>
#include <tether/modbus/link/SerialPortLink.hpp>
#include <tether/modbus/protocol/FunctionCode.hpp>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace mb = tether::modbus;

namespace {

struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool u8(uint8_t& v) {
        if (end - p < 1) return false;
        v = *p++;
        return true;
    }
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
    void u8(uint8_t v) { raw(&v, 1); }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void begin(uint16_t type, uint32_t id) {
        hdr = q.size();
        uint16_t t = type, fl = 0;
        uint32_t i = id, l = 0;
        raw(&l, 4); raw(&t, 2); raw(&fl, 2); raw(&i, 4);
    }
    void finish() {
        uint32_t l = (uint32_t)(q.size() - hdr - MODBUSD_HDR_LEN);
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

/* ---- RTU job: one Tether modbus transaction on a worker thread ---- */
struct RtuJob {
    std::atomic<bool> done{false};
    int32_t rc = TPLC_MB_E_IO;
    uint8_t status = 0;
    uint8_t exc = 0;
    std::vector<uint8_t> data;
};

int32_t map_tether_error(const mb::ModbusError& e) {
    if (e.isException()) return TPLC_MB_OK;      /* status/exc filled */
    if (e.isTimeout()) return TPLC_MB_E_TIMEOUT;
    if (e.isCorrupt() || e.isCodec()) return TPLC_MB_E_PROTO;
    if (e.isConfig()) return TPLC_MB_E_PARAM;
    if (e.isCancelled()) return TPLC_MB_E_CLOSED;
    return TPLC_MB_E_IO;
}

class ModbusdService {
public:
    explicit ModbusdService()
        : legacy_([](void*) -> uint64_t {
              struct timespec ts {};
              clock_gettime(CLOCK_MONOTONIC, &ts);
              return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
          }, nullptr) {}

    int32_t begin(uint8_t kind, const uint8_t* p, uint32_t len,
                  uint32_t* out) {
        if (!out) return TPLC_MB_E_PARAM;
        if (kind == 2) return begin_rtu(p, len, out);
        return begin_net(kind, p, len, out);
    }

    int32_t poll(uint32_t h, TplcModbusResp* resp) {
        {
            std::lock_guard lk(mu_);
            auto it = rtu_.find(h);
            if (it != rtu_.end()) {
                auto job = it->second;
                if (!job->done.load(std::memory_order_acquire))
                    return TPLC_MB_BUSY;
                rtu_.erase(it);
                if (job->rc != TPLC_MB_OK) return job->rc;
                return fill_resp(job->data.data(), job->data.size(),
                                 job->status, job->exc, resp);
            }
        }
        return legacy_.table().mb_poll((void*)&legacy_.table(), h, resp);
    }

    int32_t abort(uint32_t h) {
        {
            std::lock_guard lk(mu_);
            auto it = rtu_.find(h);
            if (it != rtu_.end()) {
                /* The worker owns its own shared_ptr; detaching the map
                   entry only makes the result unreachable.  Tether's
                   serial transaction cannot be interrupted safely. */
                rtu_.erase(it);
                return TPLC_MB_OK;
            }
        }
        return legacy_.table().mb_abort((void*)&legacy_.table(), h);
    }

private:
    int32_t begin_net(uint8_t kind, const uint8_t* p, uint32_t len,
                      uint32_t* out) {
        Rd rd{p, p + len};
        uint32_t port = 0, timeout = 0;
        uint8_t unit = 0, func = 0;
        std::string host;
        std::vector<uint8_t> req;
        if (!rd.u32(port) || !rd.u32(timeout) || !rd.u8(unit) ||
            !rd.u8(func) || !rd.str(host) || !rd.blob(req))
            return TPLC_MB_E_PARAM;
        if (host.size() >= sizeof(TplcModbusReq::host))
            return TPLC_MB_E_PARAM;
        TplcModbusReq r{};
        std::memcpy(r.host, host.c_str(), host.size() + 1);
        r.port = uint16_t(port);
        r.timeout_ms = uint16_t(timeout > 65535 ? 65535 : timeout);
        r.unit_id = unit;
        r.func = func;
        r.req_len = uint16_t(req.size());
        r.req = req.empty() ? nullptr : req.data();
        return kind == 1
            ? legacy_.table().mb_begin_udp((void*)&legacy_.table(), &r, out)
            : legacy_.table().mb_begin((void*)&legacy_.table(), &r, out);
    }

    int32_t begin_rtu(const uint8_t* p, uint32_t len, uint32_t* out) {
        Rd rd{p, p + len};
        uint32_t baud = 0, timeout = 0;
        uint8_t unit = 0, func = 0, parity = 0, databits = 0, stopbits = 0;
        std::string dev;
        std::vector<uint8_t> req;
        if (!rd.u32(baud) || !rd.u32(timeout) || !rd.u8(unit) ||
            !rd.u8(func) || !rd.u8(parity) || !rd.u8(databits) ||
            !rd.u8(stopbits) || !rd.str(dev) || !rd.blob(req))
            return TPLC_MB_E_PARAM;
        if (dev.empty() || baud == 0 || databits < 5 || databits > 8 ||
            stopbits < 1 || stopbits > 2 || parity > 2 ||
            req.size() > TPLC_MODBUS_MAX_PDU || func == 0 || func > 0x7f)
            return TPLC_MB_E_PARAM;
        auto fc = mb::fcFromByte(func);
        if (!fc) return TPLC_MB_E_PARAM;

        mb::SerialConfig cfg;
        cfg.device = dev;
        cfg.baud = baud;
        cfg.dataBits = databits;
        cfg.parity = parity == 1 ? mb::Parity::Even
                   : parity == 2 ? mb::Parity::Odd
                                 : mb::Parity::None;
        cfg.stopBits = stopbits == 2 ? mb::StopBits::Two
                                     : mb::StopBits::One;
        auto job = std::make_shared<RtuJob>();
        uint32_t h;
        {
            std::lock_guard lk(mu_);
            h = next_++;
            if (h == 0) h = next_++;
            rtu_[h] = job;
        }
        *out = h;
        const int tmo = timeout == 0 ? 30000 : int(timeout > 600000 ? 600000 : timeout);
        std::thread([job, cfg, unit, fc, req = std::move(req), tmo]() mutable {
            mb::OpenOpts oo;
            oo.exclusive = false;   /* per-transaction reopen */
            auto link = std::make_unique<mb::SerialPortLink>(cfg, oo);
            mb::RtuChannel ch(std::move(link), mb::RtuTiming::forSerial(cfg));
            if (auto o = ch.open(); !o) {
                job->rc = map_tether_error(o.error());
                job->done.store(true, std::memory_order_release);
                return;
            }
            mb::BusExecutor ex(ch);
            mb::ModbusClient cli(ex, unit);
            mb::TransactionOptions opt;
            opt.timeoutMs = tmo;
            opt.retries = 0;
            auto r = cli.invoke(*fc, std::span<const uint8_t>(req), opt);
            if (!r) {
                job->rc = map_tether_error(r.error());
                if (r.error().isException()) {
                    job->status = 1;
                    job->exc = uint8_t(r.error().code() & 0xff);
                }
            } else {
                auto body = r->body();
                job->data.assign(body.begin(), body.end());
                job->rc = TPLC_MB_OK;
            }
            ch.close();
            job->done.store(true, std::memory_order_release);
        }).detach();
        return TPLC_MB_OK;
    }

    static int32_t fill_resp(const uint8_t* data, size_t n, uint8_t status,
                             uint8_t exc, TplcModbusResp* resp) {
        if (!resp) return TPLC_MB_E_PARAM;
        if (n > resp->cap) return TPLC_MB_E_RANGE;
        if (n && !resp->data) return TPLC_MB_E_PARAM;
        if (n) std::memcpy(resp->data, data, n);
        resp->len = uint16_t(n);
        resp->status = status;
        resp->exc = exc;
        return TPLC_MB_OK;
    }

    tplc::ModbusService legacy_;
    std::mutex mu_;
    std::unordered_map<uint32_t, std::shared_ptr<RtuJob>> rtu_;
    uint32_t next_ = 1;
};

void serve(ModbusdService& svc, uint16_t type, uint32_t id,
           const uint8_t* p, uint32_t len, Tx& tx) {
    tx.begin(MODBUSD_RESP, id);
    auto rc_only = [&](int32_t rc) { tx.i32(rc); tx.finish(); };

    switch (type) {
    case MODBUSD_HELLO:
        rc_only(0);
        return;
    case MODBUSD_BEGIN: {
        Rd rd{p, p + len};
        uint8_t kind = 0;
        if (!rd.u8(kind)) { rc_only(TPLC_MB_E_PARAM); return; }
        uint32_t h = 0;
        int32_t rc = svc.begin(kind, rd.p, uint32_t(rd.end - rd.p), &h);
        tx.i32(rc);
        tx.u32(h);
        tx.finish();
        return;
    }
    case MODBUSD_POLL: {
        Rd rd{p, p + len};
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_MB_E_PARAM); return; }
        TplcModbusResp r{};
        std::vector<uint8_t> buf(TPLC_MODBUS_MAX_PDU + 1);
        r.data = buf.data();
        r.cap = uint16_t(buf.size());
        int32_t rc = svc.poll(h, &r);
        tx.i32(rc);
        tx.u16(rc == TPLC_MB_OK ? r.len : 0);
        tx.u8(rc == TPLC_MB_OK ? r.status : 0);
        tx.u8(rc == TPLC_MB_OK ? r.exc : 0);
        if (rc == TPLC_MB_OK && r.len)
            tx.raw(buf.data(), r.len);
        tx.finish();
        return;
    }
    case MODBUSD_ABORT: {
        Rd rd{p, p + len};
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_MB_E_PARAM); return; }
        rc_only(svc.abort(h));
        return;
    }
    default:
        rc_only(TPLC_MB_E_PARAM);
        return;
    }
}

} // namespace

int tplcModbusdEngineMain(int control_fd) {
    int fd = control_fd;
    if (fd < 0) return 2;

    ModbusdService svc;
    std::vector<uint8_t> in;
    while (true) {
        uint8_t hdr[MODBUSD_HDR_LEN];
        if (!read_all(fd, hdr, sizeof(hdr))) break;
        uint32_t len;
        uint16_t type, flags;
        uint32_t id;
        memcpy(&len, hdr, 4);
        memcpy(&type, hdr + 4, 2);
        memcpy(&flags, hdr + 6, 2);
        memcpy(&id, hdr + 8, 4);
        (void)flags;
        if (len > MODBUSD_MAX_FRAME) break;
        in.resize(len);
        if (len && !read_all(fd, in.data(), len)) break;

        Tx tx;
        if (type == MODBUSD_HELLO) {
            tx.begin(MODBUSD_HELLO_ACK, id);
            tx.u32(MODBUSD_PROTO_VERSION);
            tx.finish();
        } else {
            serve(svc, type, id, in.data(), len, tx);
        }
        if (!tx.q.empty() && !write_all(fd, tx.q.data(), tx.q.size()))
            break;
    }
    return 0;
}

#ifndef TPLC_MODBUSD_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-modbusd <control-fd>\n");
        return 2;
    }
    return tplcModbusdEngineMain(atoi(argv[1]));
}
#endif
