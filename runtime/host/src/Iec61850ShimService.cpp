/* Iec61850ShimService.cpp — scan-facing shim over tplc-mmsd.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/Iec61850ShimService.hpp>

#include "../../mmsd/mmsd_proto.h"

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
};

int32_t copy_text(const uint8_t* src, uint32_t n, char* out, uint32_t cap) {
    if (!out || cap == 0) return TPLC_61850_E_PARAM;
    uint32_t c = n < cap - 1 ? n : cap - 1;
    if (c) memcpy(out, src, c);
    out[c] = 0;
    return 0;
}

} // namespace

static Iec61850ShimService* self(void* p) {
    return static_cast<Iec61850ShimService*>(p);
}

Iec61850ShimService::Iec61850ShimService(int fd) : fd_(fd) {
    svc_.struct_size = sizeof(TplcIec61850Service);
    svc_.abi_version = TPLC_IEC61850_ABI_VERSION;
    svc_.host = this;
    svc_.iec61850_connect = [](void* s, const char* h, uint32_t p,
                               uint32_t* o) {
        return self(s)->connect(h, p, o);
    };
    svc_.iec61850_close = [](void* s, uint32_t h) {
        return self(s)->close(h);
    };
    svc_.iec61850_status = [](void* s, uint32_t h, TplcIec61850Status* o) {
        return self(s)->status(h, o);
    };
    svc_.iec61850_read = [](void* s, uint32_t h, const char* d,
                            const char* i, uint8_t* b, uint32_t c) {
        return self(s)->read(h, d, i, b, c);
    };
    svc_.iec61850_write = [](void* s, uint32_t h, const char* d,
                             const char* i, const uint8_t* b, uint32_t n) {
        return self(s)->write(h, d, i, b, n);
    };
    svc_.iec61850_getnamelist = [](void* s, uint32_t h, const char* d,
                                   char* o, uint32_t c) {
        return self(s)->namelist(h, d, o, c);
    };
    svc_.iec61850_rcb_get = [](void* s, uint32_t h, const char* r,
                               TplcIec61850Rcb* o) {
        return self(s)->rcbGet(h, r, o);
    };
    svc_.iec61850_rcb_set = [](void* s, uint32_t h, const char* r,
                               uint32_t f) {
        return self(s)->rcbSet(h, r, f);
    };
    svc_.iec61850_report_poll = [](void* s, uint32_t h, char* o,
                                   uint32_t c) {
        return self(s)->reportPoll(h, o, c);
    };
    svc_.iec61850_control = [](void* s, uint32_t h, const char* r,
                               uint32_t a, const char* v, char* o,
                               uint32_t c) {
        return self(s)->control(h, r, a, v, o, c);
    };
    svc_.iec61850_control_poll = [](void* s, uint32_t h,
                                    TplcIec61850Ctl* o) {
        return self(s)->controlPoll(h, o);
    };
    svc_.iec61850_ds_read = [](void* s, uint32_t h, const char* d,
                               char* o, uint32_t c) {
        return self(s)->dsRead(h, d, o, c);
    };
    svc_.iec61850_ds_directory = [](void* s, uint32_t h, const char* d,
                                    char* o, uint32_t c) {
        return self(s)->dsDirectory(h, d, o, c);
    };
    svc_.iec61850_ds_write = [](void* s, uint32_t h, const char* d,
                                const char* v, uint32_t n) {
        return self(s)->dsWrite(h, d, v, n);
    };
    svc_.iec61850_ds_create = [](void* s, uint32_t h, const char* d,
                                 const char* e, uint32_t n) {
        return self(s)->dsCreate(h, d, e, n);
    };
    svc_.iec61850_ds_delete = [](void* s, uint32_t h, const char* d) {
        return self(s)->dsDelete(h, d);
    };
}

Iec61850ShimService::~Iec61850ShimService() {
    if (fd_ >= 0) close(fd_);
}

std::vector<uint8_t> Iec61850ShimService::rpc(
    uint16_t type, uint32_t id, const std::vector<uint8_t>& payload) {
    std::lock_guard lk(mu_);
    if (dead_ || fd_ < 0) return {};
    uint8_t hdr[MMSD_HDR_LEN];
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
    uint8_t rh[MMSD_HDR_LEN];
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
    if (rlen > MMSD_MAX_FRAME || rid != id ||
        (rtype != MMSD_RESP && rtype != MMSD_HELLO_ACK)) {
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

int32_t Iec61850ShimService::connect(const char* host, uint32_t port,
                                     uint32_t* handle) {
    if (!host || !handle) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_str(p, host);
    put_u32(p, port);
    auto r = rpc(MMSD_CONNECT, next_id_++, p);
    if (r.size() < 8) return TPLC_61850_E_CONN;
    int32_t rc;
    uint32_t h;
    memcpy(&rc, r.data(), 4);
    memcpy(&h, r.data() + 4, 4);
    *handle = h;
    return rc;
}

int32_t Iec61850ShimService::close(uint32_t h) {
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(MMSD_CLOSE, h, p);
    if (r.size() < 4) return TPLC_61850_E_HANDLE;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t Iec61850ShimService::status(uint32_t h, TplcIec61850Status* out) {
    if (!out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(MMSD_STATUS, h, p);
    if (r.size() < 4 + sizeof(*out)) return TPLC_61850_E_HANDLE;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(out, r.data() + 4, sizeof(*out));
    return rc;
}

int32_t Iec61850ShimService::read(uint32_t h, const char* domain,
                                  const char* item, uint8_t* buf,
                                  uint32_t cap) {
    if (!item || (cap && !buf)) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, domain ? domain : "");
    put_str(p, item);
    put_u32(p, cap);
    auto r = rpc(MMSD_READ, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0 && n) {
        uint32_t c = n < cap ? n : cap;
        memcpy(buf, d, c);
    }
    return rc;
}

int32_t Iec61850ShimService::write(uint32_t h, const char* domain,
                                   const char* item, const uint8_t* buf,
                                   uint32_t len) {
    if (!item || (len && !buf)) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, domain ? domain : "");
    put_str(p, item);
    put_blob(p, buf, len);
    auto r = rpc(MMSD_WRITE, h, p);
    if (r.size() < 4) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t Iec61850ShimService::namelist(uint32_t h, const char* domain,
                                      char* out, uint32_t cap) {
    if (!out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, domain ? domain : "");
    put_u32(p, cap);
    auto r = rpc(MMSD_NAMELIST, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0) copy_text(d, n, out, cap);
    return rc;
}

int32_t Iec61850ShimService::rcbGet(uint32_t h, const char* ref,
                                    TplcIec61850Rcb* out) {
    if (!ref || !out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ref);
    auto r = rpc(MMSD_RCB_GET, h, p);
    if (r.size() < 4 + sizeof(*out)) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(out, r.data() + 4, sizeof(*out));
    return rc;
}

int32_t Iec61850ShimService::rcbSet(uint32_t h, const char* ref,
                                    uint32_t flags) {
    if (!ref) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ref);
    put_u32(p, flags);
    auto r = rpc(MMSD_RCB_SET, h, p);
    if (r.size() < 4) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t Iec61850ShimService::reportPoll(uint32_t h, char* out,
                                        uint32_t cap) {
    if (!out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_u32(p, cap);
    auto r = rpc(MMSD_REPORT_POLL, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0) copy_text(d, n, out, cap);
    return rc;
}

int32_t Iec61850ShimService::control(uint32_t h, const char* obj,
                                     uint32_t action, const char* ctl,
                                     char* out, uint32_t cap) {
    if (!obj || !out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, obj);
    put_u32(p, action);
    put_str(p, ctl ? ctl : "");
    put_u32(p, cap);
    auto r = rpc(MMSD_CONTROL, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0) copy_text(d, n, out, cap);
    return rc;
}

int32_t Iec61850ShimService::controlPoll(uint32_t h,
                                         TplcIec61850Ctl* out) {
    if (!out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    auto r = rpc(MMSD_CONTROL_POLL, h, p);
    if (r.size() < 4 + sizeof(*out)) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    memcpy(out, r.data() + 4, sizeof(*out));
    return rc;
}

int32_t Iec61850ShimService::dsRead(uint32_t h, const char* ds,
                                    char* out, uint32_t cap) {
    if (!ds || !out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ds);
    put_u32(p, cap);
    auto r = rpc(MMSD_DS_READ, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0) copy_text(d, n, out, cap);
    return rc;
}

int32_t Iec61850ShimService::dsDirectory(uint32_t h, const char* ds,
                                         char* out, uint32_t cap) {
    if (!ds || !out) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ds);
    put_u32(p, cap);
    auto r = rpc(MMSD_DS_DIRECTORY, h, p);
    if (r.size() < 8) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    Rd rd{r.data() + 4, r.data() + r.size()};
    const uint8_t* d = nullptr;
    uint32_t n = 0;
    if (!rd.blob(d, n)) return TPLC_61850_E_IO;
    if (rc >= 0) copy_text(d, n, out, cap);
    return rc;
}

int32_t Iec61850ShimService::dsWrite(uint32_t h, const char* ds,
                                     const char* values, uint32_t len) {
    if (!ds || (len && !values)) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ds);
    put_blob(p, values, len);
    auto r = rpc(MMSD_DS_WRITE, h, p);
    if (r.size() < 4) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t Iec61850ShimService::dsCreate(uint32_t h, const char* ds,
                                      const char* elements, uint32_t len) {
    if (!ds || (len && !elements)) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ds);
    put_blob(p, elements, len);
    auto r = rpc(MMSD_DS_CREATE, h, p);
    if (r.size() < 4) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

int32_t Iec61850ShimService::dsDelete(uint32_t h, const char* ds) {
    if (!ds) return TPLC_61850_E_PARAM;
    std::vector<uint8_t> p;
    put_u32(p, h);
    put_str(p, ds);
    auto r = rpc(MMSD_DS_DELETE, h, p);
    if (r.size() < 4) return TPLC_61850_E_IO;
    int32_t rc;
    memcpy(&rc, r.data(), 4);
    return rc;
}

} /* namespace tplc */
