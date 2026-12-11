/* ModbusShimService.cpp — scan-facing shim over tplc-modbusd.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/ModbusShimService.hpp>

#include "../../modbusd/modbusd_proto.h"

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

void put_u8(std::vector<uint8_t>& v, uint8_t x) { v.push_back(x); }
void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i)));
}
void put_blob(std::vector<uint8_t>& v, const uint8_t* p, uint32_t n) {
    put_u32(v, n);
    if (n && p) v.insert(v.end(), p, p + n);
}

} // namespace

static ModbusShimService* self(void* p) {
    return static_cast<ModbusShimService*>(p);
}

ModbusShimService::ModbusShimService(int fd) : fd_(fd) {
    svc_.struct_size = sizeof(TplcModbusService);
    svc_.abi_version = TPLC_MODBUS_ABI_VERSION;
    svc_.host = this;
    svc_.mb_begin = [](void* s, const TplcModbusReq* r,
                       TplcModbusHandle* o) {
        return self(s)->begin(r, o);
    };
    svc_.mb_poll = [](void* s, TplcModbusHandle h, TplcModbusResp* r) {
        return self(s)->poll(h, r);
    };
    svc_.mb_abort = [](void* s, TplcModbusHandle h) {
        return self(s)->abort(h);
    };
    svc_.mb_begin_udp = [](void* s, const TplcModbusReq* r,
                           TplcModbusHandle* o) {
        return self(s)->beginUdp(r, o);
    };
    svc_.mb_begin_rtu = [](void* s, const TplcModbusRtuReq* r,
                           TplcModbusHandle* o) {
        return self(s)->beginRtu(r, o);
    };
}

ModbusShimService::~ModbusShimService() {
    if (fd_ >= 0) close(fd_);
}

std::vector<uint8_t> ModbusShimService::rpc(
    uint16_t type, uint32_t id, const std::vector<uint8_t>& payload) {
    std::lock_guard lk(mu_);
    if (dead_ || fd_ < 0) return {};
    uint8_t hdr[MODBUSD_HDR_LEN];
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
    uint8_t rh[MODBUSD_HDR_LEN];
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
    if (rlen > MODBUSD_MAX_FRAME || rid != id ||
        (rtype != MODBUSD_RESP && rtype != MODBUSD_HELLO_ACK)) {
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

int32_t ModbusShimService::begin(const TplcModbusReq* req,
                                 TplcModbusHandle* out) {
    if (!req || !out) return TPLC_MB_E_PARAM;
    std::vector<uint8_t> p;
    put_u8(p, 0);
    put_u32(p, req->port);
    put_u32(p, req->timeout_ms);
    put_u8(p, req->unit_id);
    put_u8(p, req->func);
    put_blob(p, (const uint8_t*)req->host,
             (uint32_t)strnlen(req->host, sizeof(req->host)));
    put_blob(p, req->req, req->req_len);
    auto r = rpc(MODBUSD_BEGIN, next_id_++, p);
    if (r.size() < 8) return TPLC_MB_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t ModbusShimService::beginUdp(const TplcModbusReq* req,
                                    TplcModbusHandle* out) {
    if (!req || !out) return TPLC_MB_E_PARAM;
    std::vector<uint8_t> p;
    put_u8(p, 1);
    put_u32(p, req->port);
    put_u32(p, req->timeout_ms);
    put_u8(p, req->unit_id);
    put_u8(p, req->func);
    put_blob(p, (const uint8_t*)req->host,
             (uint32_t)strnlen(req->host, sizeof(req->host)));
    put_blob(p, req->req, req->req_len);
    auto r = rpc(MODBUSD_BEGIN, next_id_++, p);
    if (r.size() < 8) return TPLC_MB_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t ModbusShimService::beginRtu(const TplcModbusRtuReq* req,
                                    TplcModbusHandle* out) {
    if (!req || !out) return TPLC_MB_E_PARAM;
    std::vector<uint8_t> p;
    put_u8(p, 2);
    put_u32(p, req->baud);
    put_u32(p, req->timeout_ms);
    put_u8(p, req->unit_id);
    put_u8(p, req->func);
    put_u8(p, req->parity);
    put_u8(p, req->databits);
    put_u8(p, req->stopbits);
    put_blob(p, (const uint8_t*)req->dev,
             (uint32_t)strnlen(req->dev, sizeof(req->dev)));
    put_blob(p, req->req, req->req_len);
    auto r = rpc(MODBUSD_BEGIN, next_id_++, p);
    if (r.size() < 8) return TPLC_MB_E_CLOSED;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *out = h;
    return rc;
}

int32_t ModbusShimService::poll(TplcModbusHandle h, TplcModbusResp* resp) {
    if (!resp) return TPLC_MB_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(MODBUSD_POLL, h, p);
    if (r.size() < 8) return TPLC_MB_E_CLOSED;
    int32_t rc;
    uint16_t len;
    uint8_t status, exc;
    memcpy(&rc, r.data(), 4);
    memcpy(&len, r.data() + 4, 2);
    status = r[6];
    exc = r[7];
    if (rc != TPLC_MB_OK) return rc;
    if (len > resp->cap) return TPLC_MB_E_RANGE;
    if (len && !resp->data) return TPLC_MB_E_PARAM;
    if (len) memcpy(resp->data, r.data() + 8, len);
    resp->len = len;
    resp->status = status;
    resp->exc = exc;
    return TPLC_MB_OK;
}

int32_t ModbusShimService::abort(TplcModbusHandle h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(MODBUSD_ABORT, h, p);
    if (r.size() < 4) return TPLC_MB_E_CLOSED;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

} /* namespace tplc */
