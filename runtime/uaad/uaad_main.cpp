/* tplc-uaad — out-of-sandbox OPC UA helper.
 *
 * Links the same OpcUaService/open62541 implementation the legacy
 * in-process registration used; frames are a pure RPC mirror of
 * TplcOpcUaService.  The scan process never parses UA binary/TLS.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "uaad_proto.h"

#include <tplc/host/OpcUaService.hpp>
#include <tplc/tplc_opcua.h>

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
    void str(const std::string& s) {
        u32((uint32_t)s.size());
        if (!s.empty()) raw(s.data(), s.size());
    }
    void begin(uint16_t type, uint32_t id) {
        hdr = q.size();
        uint16_t t = type, fl = 0;
        uint32_t i = id, l = 0;
        raw(&l, 4); raw(&t, 2); raw(&fl, 2); raw(&i, 4);
    }
    void finish() {
        uint32_t l = (uint32_t)(q.size() - hdr - UAAD_HDR_LEN);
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

void serve(tplc::OpcUaService& svc, uint16_t type, uint32_t id,
           const uint8_t* p, uint32_t len, Tx& tx) {
    const TplcOpcUaService& t = svc.table();
    Rd rd{p, p + len};
    tx.begin(UAAD_RESP, id);
    auto rc_only = [&](int32_t rc) { tx.i32(rc); tx.finish(); };

    switch (type) {
    case UAAD_HELLO:
        rc_only(0);
        return;
    case UAAD_CONNECT: {
        std::string url;
        if (!rd.str(url)) { rc_only(TPLC_UA_E_PARAM); return; }
        uint32_t h = 0;
        int32_t rc = t.ua_connect((void*)&t, url.c_str(), &h);
        tx.i32(rc);
        tx.u32(h);
        tx.finish();
        return;
    }
    case UAAD_DISCONNECT: {
        uint32_t h = 0;
        if (!rd.u32(h)) { rc_only(TPLC_UA_E_PARAM); return; }
        rc_only(t.ua_disconnect((void*)&t, h));
        return;
    }
    case UAAD_STATUS: {
        uint32_t h = 0;
        int32_t st = TPLC_UA_CONN_CLOSED;
        if (!rd.u32(h)) { rc_only(TPLC_UA_E_PARAM); return; }
        int32_t rc = t.ua_status((void*)&t, h, &st);
        tx.i32(rc);
        tx.i32(st);
        tx.finish();
        return;
    }
    case UAAD_READ: {
        uint32_t h = 0;
        std::string node;
        if (!rd.u32(h) || !rd.str(node)) { rc_only(TPLC_UA_E_PARAM); return; }
        TplcOpcUaValue v{};
        int32_t rc = t.ua_read((void*)&t, h, node.c_str(), &v);
        tx.i32(rc);
        tx.raw(&v, sizeof(v));
        tx.finish();
        return;
    }
    case UAAD_WRITE: {
        uint32_t h = 0;
        std::string node;
        TplcOpcUaValue v{};
        if (!rd.u32(h) || !rd.str(node) || !rd.raw(&v, sizeof(v))) {
            rc_only(TPLC_UA_E_PARAM);
            return;
        }
        rc_only(t.ua_write((void*)&t, h, node.c_str(), &v));
        return;
    }
    case UAAD_NS_INDEX: {
        uint32_t h = 0, idx = 0;
        std::string uri;
        if (!rd.u32(h) || !rd.str(uri)) { rc_only(TPLC_UA_E_PARAM); return; }
        int32_t rc = t.ua_ns_index((void*)&t, h, uri.c_str(), &idx);
        tx.i32(rc);
        tx.u32(idx);
        tx.finish();
        return;
    }
    default:
        rc_only(TPLC_UA_E_PARAM);
        return;
    }
}

} // namespace

int tplcUaadEngineMain(int control_fd) {
    int fd = control_fd;
    if (fd < 0) return 2;

    tplc::OpcUaService svc;
    if (!svc.active()) {
        fprintf(stderr, "tplc-uaad: built without open62541\n");
        return 3;
    }
    std::vector<uint8_t> in;
    while (true) {
        uint8_t hdr[UAAD_HDR_LEN];
        if (!read_all(fd, hdr, sizeof(hdr))) break;
        uint32_t len;
        uint16_t type, flags;
        uint32_t id;
        memcpy(&len, hdr, 4);
        memcpy(&type, hdr + 4, 2);
        memcpy(&flags, hdr + 6, 2);
        memcpy(&id, hdr + 8, 4);
        (void)flags;
        if (len > UAAD_MAX_FRAME) break;
        in.resize(len);
        if (len && !read_all(fd, in.data(), len)) break;

        Tx tx;
        if (type == UAAD_HELLO) {
            tx.begin(UAAD_HELLO_ACK, id);
            tx.u32(UAAD_PROTO_VERSION);
            tx.finish();
        } else {
            serve(svc, type, id, in.data(), len, tx);
        }
        if (!tx.q.empty() && !write_all(fd, tx.q.data(), tx.q.size()))
            break;
    }
    return 0;
}

#ifndef TPLC_UAAD_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-uaad <control-fd>\n");
        return 2;
    }
    return tplcUaadEngineMain(atoi(argv[1]));
}
#endif
