/* OpcUaShimService.cpp — scan-facing shim over tplc-uaad.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/OpcUaShimService.hpp>

#include "../../uaad/uaad_proto.h"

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

void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i)));
}
void put_str(std::vector<uint8_t>& v, const char* s) {
    uint32_t n = s ? (uint32_t)strlen(s) : 0;
    put_u32(v, n);
    if (n) v.insert(v.end(), s, s + n);
}

} // namespace

static OpcUaShimService* self(void* p) {
    return static_cast<OpcUaShimService*>(p);
}

OpcUaShimService::OpcUaShimService(int fd) : fd_(fd) {
    svc_.struct_size = sizeof(TplcOpcUaService);
    svc_.abi_version = TPLC_OPCUA_ABI_VERSION;
    svc_.host = this;
    svc_.ua_connect = [](void* s, const char* u, uint32_t* h) {
        return self(s)->connect(u, h);
    };
    svc_.ua_disconnect = [](void* s, uint32_t h) {
        return self(s)->disconnect(h);
    };
    svc_.ua_status = [](void* s, uint32_t h, int32_t* st) {
        return self(s)->status(h, st);
    };
    svc_.ua_read = [](void* s, uint32_t h, const char* n,
                      TplcOpcUaValue* v) {
        return self(s)->read(h, n, v);
    };
    svc_.ua_write = [](void* s, uint32_t h, const char* n,
                       const TplcOpcUaValue* v) {
        return self(s)->write(h, n, v);
    };
    svc_.ua_ns_index = [](void* s, uint32_t h, const char* u,
                          uint32_t* i) {
        return self(s)->nsIndex(h, u, i);
    };
}

OpcUaShimService::~OpcUaShimService() {
    if (fd_ >= 0) close(fd_);
}

std::vector<uint8_t> OpcUaShimService::rpc(
    uint16_t type, uint32_t id, const std::vector<uint8_t>& payload) {
    std::lock_guard lk(mu_);
    if (dead_ || fd_ < 0) return {};
    uint8_t hdr[UAAD_HDR_LEN];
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
    uint8_t rh[UAAD_HDR_LEN];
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
    if (rlen > UAAD_MAX_FRAME || rid != id ||
        (rtype != UAAD_RESP && rtype != UAAD_HELLO_ACK)) {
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

int32_t OpcUaShimService::connect(const char* url, uint32_t* handle) {
    if (!url || !handle) return TPLC_UA_E_PARAM;
    std::vector<uint8_t> p;
    put_str(p, url);
    auto r = rpc(UAAD_CONNECT, next_id_++, p);
    if (r.size() < 8) return TPLC_UA_E_CONN;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *handle = h;
    return rc;
}

int32_t OpcUaShimService::disconnect(uint32_t h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(UAAD_DISCONNECT, h, p);
    if (r.size() < 4) return TPLC_UA_E_HANDLE;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t OpcUaShimService::status(uint32_t h, int32_t* state) {
    if (!state) return TPLC_UA_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(UAAD_STATUS, h, p);
    if (r.size() < 8) return TPLC_UA_E_HANDLE;
    int32_t rc, st;
    memcpy(&rc, r.data(), 4);
    memcpy(&st, r.data() + 4, 4);
    *state = st;
    return rc;
}

int32_t OpcUaShimService::read(uint32_t h, const char* node,
                               TplcOpcUaValue* out) {
    if (!out || !node) return TPLC_UA_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, node);
    auto r = rpc(UAAD_READ, h, p);
    if (r.size() < 4 + sizeof(TplcOpcUaValue)) return TPLC_UA_E_NODE;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(out, r.data() + 4, sizeof(*out));
    return rc;
}

int32_t OpcUaShimService::write(uint32_t h, const char* node,
                                const TplcOpcUaValue* in) {
    if (!node || !in) return TPLC_UA_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, node);
    const uint8_t* b = (const uint8_t*)in;
    p.insert(p.end(), b, b + sizeof(*in));
    auto r = rpc(UAAD_WRITE, h, p);
    if (r.size() < 4) return TPLC_UA_E_NODE;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t OpcUaShimService::nsIndex(uint32_t h, const char* uri,
                                  uint32_t* index) {
    if (!uri || !index) return TPLC_UA_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, uri);
    auto r = rpc(UAAD_NS_INDEX, h, p);
    if (r.size() < 8) return TPLC_UA_E_NODE;
    int32_t rc;
    uint32_t idx;
    memcpy(&rc, r.data(), 4);
    memcpy(&idx, r.data() + 4, 4);
    *index = idx;
    return rc;
}

} /* namespace tplc */
