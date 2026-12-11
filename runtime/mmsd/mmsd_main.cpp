/* tplc-mmsd — out-of-sandbox IEC 61850 MMS helper.
 *
 * Links the same Iec61850Service/libiec61850 implementation the
 * legacy in-process registration used; frames are a pure RPC mirror
 * of TplcIec61850Service.  The scan process never parses MMS/ASN.1
 * or owns the TCP association.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "mmsd_proto.h"

#include <tplc/host/Iec61850Service.hpp>
#include <tplc/tplc_iec61850.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool u32(uint32_t& v) {
        if (end - p < 4) return false;
        memcpy(&v, p, 4);
        p += 4;
        return true;
    }
    bool str(std::string& out) {
        uint32_t n = 0;
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        out.assign((const char*)p, n);
        p += n;
        return true;
    }
    bool blob(std::vector<uint8_t>& out) {
        uint32_t n = 0;
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        out.assign(p, p + n);
        p += n;
        return true;
    }
    bool raw(void* out, size_t n) {
        if (end - p < (ptrdiff_t)n) return false;
        memcpy(out, p, n);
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
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void blob(const uint8_t* p, uint32_t n) {
        u32(n);
        if (n) raw(p, n);
    }
    void begin(uint16_t type, uint32_t id) {
        hdr = q.size();
        uint16_t t = type, fl = 0;
        uint32_t i = id, l = 0;
        raw(&l, 4); raw(&t, 2); raw(&fl, 2); raw(&i, 4);
    }
    void finish() {
        uint32_t l = (uint32_t)(q.size() - hdr - MMSD_HDR_LEN);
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

uint32_t text_len(const std::vector<uint8_t>& buf) {
    if (buf.empty()) return 0;
    size_t n = strnlen((const char*)buf.data(), buf.size());
    return (uint32_t)n;
}

void serve(tplc::Iec61850Service& svc, uint16_t type, uint32_t id,
           const uint8_t* p, uint32_t len, Tx& tx) {
    const TplcIec61850Service& t = svc.table();
    Rd rd{p, p + len};
    tx.begin(MMSD_RESP, id);
    auto rc_only = [&](int32_t rc) { tx.i32(rc); tx.finish(); };
    auto cap_of = [](uint32_t cap) -> uint32_t {
        return cap > MMSD_MAX_FRAME - 64 ? MMSD_MAX_FRAME - 64 : cap;
    };

    switch (type) {
    case MMSD_HELLO:
        rc_only(0);
        return;
    case MMSD_CONNECT: {
        std::string host;
        uint32_t port = 0, h = 0;
        if (!rd.str(host) || !rd.u32(port)) { rc_only(TPLC_61850_E_PARAM); return; }
        int32_t rc = t.iec61850_connect((void*)&t, host.c_str(), port, &h);
        tx.i32(rc);
        tx.u32(h);
        tx.finish();
        return;
    }
    case MMSD_CLOSE: {
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_61850_E_PARAM); return; }
        rc_only(t.iec61850_close((void*)&t, h));
        return;
    }
    case MMSD_STATUS: {
        uint32_t h = 0;
        TplcIec61850Status st{};
        if (!rd.u32(h)) { rc_only(TPLC_61850_E_PARAM); return; }
        int32_t rc = t.iec61850_status((void*)&t, h, &st);
        tx.i32(rc);
        tx.raw(&st, sizeof(st));
        tx.finish();
        return;
    }
    case MMSD_READ: {
        uint32_t h = 0, cap = 0;
        std::string domain, item;
        if (!rd.u32(h) || !rd.str(domain) || !rd.str(item) || !rd.u32(cap)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        std::vector<uint8_t> buf(cap_of(cap));
        int32_t rc = t.iec61850_read((void*)&t, h,
                                     domain.empty() ? nullptr : domain.c_str(),
                                     item.c_str(), buf.data(),
                                     (uint32_t)buf.size());
        tx.i32(rc);
        tx.blob(buf.data(), rc > 0 ? (uint32_t)rc : 0);
        tx.finish();
        return;
    }
    case MMSD_WRITE: {
        uint32_t h = 0;
        std::string domain, item;
        std::vector<uint8_t> val;
        if (!rd.u32(h) || !rd.str(domain) || !rd.str(item) || !rd.blob(val)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        rc_only(t.iec61850_write((void*)&t, h,
                                 domain.empty() ? nullptr : domain.c_str(),
                                 item.c_str(), val.data(),
                                 (uint32_t)val.size()));
        return;
    }
    case MMSD_NAMELIST: {
        uint32_t h = 0, cap = 0;
        std::string domain;
        if (!rd.u32(h) || !rd.str(domain) || !rd.u32(cap)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        std::vector<uint8_t> buf(cap_of(cap));
        int32_t rc = t.iec61850_getnamelist((void*)&t, h,
                                            domain.empty() ? nullptr : domain.c_str(),
                                            (char*)buf.data(),
                                            (uint32_t)buf.size());
        tx.i32(rc);
        tx.blob(buf.data(), rc >= 0 ? text_len(buf) : 0);
        tx.finish();
        return;
    }
    case MMSD_RCB_GET: {
        uint32_t h = 0;
        std::string ref;
        TplcIec61850Rcb rcb{};
        if (!rd.u32(h) || !rd.str(ref)) { rc_only(TPLC_61850_E_PARAM); return; }
        int32_t rc = t.iec61850_rcb_get((void*)&t, h, ref.c_str(), &rcb);
        tx.i32(rc);
        tx.raw(&rcb, sizeof(rcb));
        tx.finish();
        return;
    }
    case MMSD_RCB_SET: {
        uint32_t h = 0, flags = 0;
        std::string ref;
        if (!rd.u32(h) || !rd.str(ref) || !rd.u32(flags)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        rc_only(t.iec61850_rcb_set((void*)&t, h, ref.c_str(), flags));
        return;
    }
    case MMSD_REPORT_POLL: {
        uint32_t h = 0, cap = 0;
        if (!rd.u32(h) || !rd.u32(cap)) { rc_only(TPLC_61850_E_PARAM); return; }
        std::vector<uint8_t> buf(cap_of(cap));
        int32_t rc = t.iec61850_report_poll((void*)&t, h,
                                            (char*)buf.data(),
                                            (uint32_t)buf.size());
        tx.i32(rc);
        tx.blob(buf.data(), rc > 0 ? (uint32_t)rc : 0);
        tx.finish();
        return;
    }
    case MMSD_CONTROL: {
        uint32_t h = 0, action = 0, cap = 0;
        std::string obj, ctl;
        if (!rd.u32(h) || !rd.str(obj) || !rd.u32(action) ||
            !rd.str(ctl) || !rd.u32(cap)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        std::vector<uint8_t> buf(cap_of(cap));
        int32_t rc = t.iec61850_control((void*)&t, h, obj.c_str(), action,
                                        ctl.empty() ? nullptr : ctl.c_str(),
                                        (char*)buf.data(),
                                        (uint32_t)buf.size());
        tx.i32(rc);
        tx.blob(buf.data(), rc >= 0 ? text_len(buf) : 0);
        tx.finish();
        return;
    }
    case MMSD_CONTROL_POLL: {
        uint32_t h = 0;
        TplcIec61850Ctl ctl{};
        if (!rd.u32(h)) { rc_only(TPLC_61850_E_PARAM); return; }
        int32_t rc = t.iec61850_control_poll((void*)&t, h, &ctl);
        tx.i32(rc);
        tx.raw(&ctl, sizeof(ctl));
        tx.finish();
        return;
    }
    case MMSD_DS_READ:
    case MMSD_DS_DIRECTORY: {
        uint32_t h = 0, cap = 0;
        std::string ds;
        if (!rd.u32(h) || !rd.str(ds) || !rd.u32(cap)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        std::vector<uint8_t> buf(cap_of(cap));
        int32_t rc = type == MMSD_DS_READ
            ? t.iec61850_ds_read((void*)&t, h, ds.c_str(),
                                 (char*)buf.data(), (uint32_t)buf.size())
            : t.iec61850_ds_directory((void*)&t, h, ds.c_str(),
                                      (char*)buf.data(), (uint32_t)buf.size());
        tx.i32(rc);
        tx.blob(buf.data(), rc >= 0 ? text_len(buf) : 0);
        tx.finish();
        return;
    }
    case MMSD_DS_WRITE:
    case MMSD_DS_CREATE: {
        uint32_t h = 0;
        std::string ds;
        std::vector<uint8_t> val;
        if (!rd.u32(h) || !rd.str(ds) || !rd.blob(val)) {
            rc_only(TPLC_61850_E_PARAM);
            return;
        }
        const char* text = (const char*)val.data();
        int32_t rc = type == MMSD_DS_WRITE
            ? t.iec61850_ds_write((void*)&t, h, ds.c_str(), text,
                                  (uint32_t)val.size())
            : t.iec61850_ds_create((void*)&t, h, ds.c_str(), text,
                                   (uint32_t)val.size());
        rc_only(rc);
        return;
    }
    case MMSD_DS_DELETE: {
        uint32_t h = 0;
        std::string ds;
        if (!rd.u32(h) || !rd.str(ds)) { rc_only(TPLC_61850_E_PARAM); return; }
        rc_only(t.iec61850_ds_delete((void*)&t, h, ds.c_str()));
        return;
    }
    default:
        rc_only(TPLC_61850_E_PARAM);
        return;
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: tplc-mmsd <control-fd>\n");
        return 2;
    }
    int fd = atoi(argv[1]);
    if (fd < 0) return 2;

    tplc::Iec61850Service svc;
    std::vector<uint8_t> in;
    while (true) {
        uint8_t hdr[MMSD_HDR_LEN];
        if (!read_all(fd, hdr, sizeof(hdr))) break;
        uint32_t len;
        uint16_t type, flags;
        uint32_t id;
        memcpy(&len, hdr, 4);
        memcpy(&type, hdr + 4, 2);
        memcpy(&flags, hdr + 6, 2);
        memcpy(&id, hdr + 8, 4);
        (void)flags;
        if (len > MMSD_MAX_FRAME) break;
        in.resize(len);
        if (len && !read_all(fd, in.data(), len)) break;

        Tx tx;
        if (type == MMSD_HELLO) {
            tx.begin(MMSD_HELLO_ACK, id);
            tx.u32(MMSD_PROTO_VERSION);
            tx.finish();
        } else {
            serve(svc, type, id, in.data(), len, tx);
        }
        if (!tx.q.empty() && !write_all(fd, tx.q.data(), tx.q.size()))
            break;
    }
    return 0;
}
