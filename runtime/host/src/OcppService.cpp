/* OcppService.cpp — tplc-ocpp OCPP-J client.
 *
 * WebSocket transport and TLS now live in tplc-netd; this service is
 * the OCPP JSON-RPC framing layer over the in-process TplcWsService
 * shim.  The PLC remains the charge-point client.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/OcppService.hpp>

#include "tether/automation/ocpp/OcppJ.hpp"

namespace oc = tether::automation::ocpp;

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tplc {

namespace {

std::string frameCall(const char* id, const char* action,
                      const uint8_t* payload, uint32_t len) {
    return oc::frameCall(id, action, payload, len);
}
std::string frameResult(const char* id, const uint8_t* payload, uint32_t len) {
    return oc::frameResult(id, payload, len);
}
std::string frameCallErr(const char* id, const char* code,
                         const char* desc, const uint8_t* details,
                         uint32_t len) {
    return oc::frameCallError(id, code, desc, details, len);
}

int32_t mapWs(int32_t rc) {
    switch (rc) {
    case TPLC_WS_OK:      return TPLC_OCPP_OK;
    case TPLC_WS_E_NONE:  return TPLC_OCPP_E_NOMSG;
    case TPLC_WS_E_PARAM: return TPLC_OCPP_E_PARAM;
    case TPLC_WS_E_STATE: return TPLC_OCPP_E_CONN;
    case TPLC_WS_E_FULL:  return TPLC_OCPP_E_NOBUF;
    default:              return TPLC_OCPP_E_PROTO;
    }
}

} // namespace

struct OcppService::Impl {
    struct Conn {
        TplcWsHandle wh = 0;
        int32_t state = 0;
        uint32_t rx_total = 0, tx_total = 0;
        int32_t last_error = 0;
    };
    Conn conns[TPLC_OCPP_HDL_MAX]{};
};

OcppService::OcppService(const TplcWsService* ws) : ws_(ws) {
    impl_ = std::make_unique<Impl>();
    svc_.struct_size = sizeof(TplcOcppService);
    svc_.abi_version = TPLC_OCPP_ABI_VERSION;
    svc_.host = this;
    svc_.ocpp_connect = [](void* s, const char* h, uint32_t p,
                           const char* pa, const char* oid, uint32_t* o)
        { return self(s)->connect(s, h, p, pa, oid, o); };
    svc_.ocpp_disconnect = [](void* s, uint32_t h)
        { return self(s)->disconnect(s, h); };
    svc_.ocpp_status = [](void* s, uint32_t h, TplcOcppStatus* o)
        { return self(s)->status(s, h, o); };
    svc_.ocpp_call = [](void* s, uint32_t h, const char* id,
                        const char* a, const uint8_t* p, uint32_t n)
        { return self(s)->call(s, h, id, a, p, n); };
    svc_.ocpp_result = [](void* s, uint32_t h, const char* id,
                          const uint8_t* p, uint32_t n)
        { return self(s)->result(s, h, id, p, n); };
    svc_.ocpp_callerror = [](void* s, uint32_t h, const char* id,
                             const char* c, const char* d,
                             const uint8_t* det, uint32_t n)
        { return self(s)->callerror(s, h, id, c, d, det, n); };
    svc_.ocpp_receive = [](void* s, uint32_t h, TplcOcppRx* rx)
        { return self(s)->receive(s, h, rx); };
}

OcppService::~OcppService() {
    if (!ws_) return;
    for (auto& c : impl_->conns)
        if (c.wh) ws_->ws_abort((void*)ws_, c.wh);
}

int32_t OcppService::connect(void*, const char* host, uint32_t port,
                             const char* path, const char* ocpp_id,
                             uint32_t* out_handle) {
    if (!ws_ || !host || !*host || !out_handle) return TPLC_OCPP_E_PARAM;
    (void)ocpp_id;
    for (uint32_t i = 0; i < TPLC_OCPP_HDL_MAX; ++i) {
        if (impl_->conns[i].wh) continue;
        std::string url = "ws://";
        url += host;
        url += ":";
        url += std::to_string(port ? port : 80);
        if (path && *path) {
            if (*path != '/') url += "/";
            url += path;
        } else {
            url += "/ocpp";
        }
        TplcWsHandle wh = 0;
        int32_t rc = ws_->ws_connect((void*)ws_, url.c_str(),
                                     "Sec-WebSocket-Protocol: ocpp1.6\r\n",
                                     5000, &wh);
        if (rc != TPLC_WS_OK) return TPLC_OCPP_E_CONN;
        auto& c = impl_->conns[i];
        c.wh = wh;
        c.state = 1;
        c.rx_total = c.tx_total = 0;
        c.last_error = 0;
        *out_handle = i + 1;
        return TPLC_OCPP_OK;
    }
    return TPLC_OCPP_E_HANDLE;
}

int32_t OcppService::disconnect(void*, uint32_t h) {
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh)
        return TPLC_OCPP_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    if (ws_) {
        int32_t rc = ws_->ws_close((void*)ws_, c.wh);
        if (rc != TPLC_WS_OK) ws_->ws_abort((void*)ws_, c.wh);
    }
    c.wh = 0;
    c.state = 0;
    return TPLC_OCPP_OK;
}

int32_t OcppService::status(void*, uint32_t h, TplcOcppStatus* out) {
    if (!out) return TPLC_OCPP_E_PARAM;
    std::memset(out, 0, sizeof(*out));
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh) {
        out->state = 0;
        return TPLC_OCPP_OK;
    }
    auto& c = impl_->conns[h - 1];
    if (ws_) {
        TplcWsInfo info{};
        int32_t rc = ws_->ws_info((void*)ws_, c.wh, &info);
        if (rc == TPLC_WS_OK) {
            if (info.state == TPLC_WS_ST_READY) c.state = 2;
            else if (info.state == TPLC_WS_ST_CONNECTING) c.state = 1;
            else { c.state = 0; c.last_error = info.error; }
        }
    }
    out->state = c.state;
    out->rx_total = c.rx_total;
    out->tx_total = c.tx_total;
    out->last_error = c.last_error;
    return TPLC_OCPP_OK;
}

int32_t OcppService::call(void*, uint32_t h, const char* msg_id,
                          const char* action, const uint8_t* payload,
                          uint32_t len) {
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh)
        return TPLC_OCPP_E_HANDLE;
    if (!msg_id || !action || !*action) return TPLC_OCPP_E_PARAM;
    auto& c = impl_->conns[h - 1];
    const std::string frame = frameCall(msg_id, action, payload, len);
    int32_t rc = ws_->ws_send((void*)ws_, c.wh, TPLC_WS_OP_TEXT,
                              (const uint8_t*)frame.data(),
                              (uint32_t)frame.size());
    if (rc != TPLC_WS_OK) { c.last_error = rc; return mapWs(rc); }
    c.tx_total++;
    return TPLC_OCPP_OK;
}

int32_t OcppService::result(void*, uint32_t h, const char* msg_id,
                            const uint8_t* payload, uint32_t len) {
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh)
        return TPLC_OCPP_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    const std::string frame = frameResult(msg_id, payload, len);
    int32_t rc = ws_->ws_send((void*)ws_, c.wh, TPLC_WS_OP_TEXT,
                              (const uint8_t*)frame.data(),
                              (uint32_t)frame.size());
    if (rc != TPLC_WS_OK) { c.last_error = rc; return mapWs(rc); }
    c.tx_total++;
    return TPLC_OCPP_OK;
}

int32_t OcppService::callerror(void*, uint32_t h, const char* msg_id,
                               const char* code, const char* desc,
                               const uint8_t* details, uint32_t len) {
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh)
        return TPLC_OCPP_E_HANDLE;
    auto& c = impl_->conns[h - 1];
    const std::string frame = frameCallErr(msg_id, code, desc, details, len);
    int32_t rc = ws_->ws_send((void*)ws_, c.wh, TPLC_WS_OP_TEXT,
                              (const uint8_t*)frame.data(),
                              (uint32_t)frame.size());
    if (rc != TPLC_WS_OK) { c.last_error = rc; return mapWs(rc); }
    c.tx_total++;
    return TPLC_OCPP_OK;
}

int32_t OcppService::receive(void*, uint32_t h, TplcOcppRx* rx) {
    if (h == 0 || h > TPLC_OCPP_HDL_MAX || !impl_->conns[h - 1].wh)
        return TPLC_OCPP_E_HANDLE;
    if (!rx || !rx->action || !rx->payload) return TPLC_OCPP_E_PARAM;
    auto& c = impl_->conns[h - 1];
    std::vector<uint8_t> buf((size_t)rx->action_cap + rx->payload_cap + 256);
    uint32_t opcode = 0, lenout = 0;
    int32_t rc = ws_->ws_recv((void*)ws_, c.wh, &opcode, buf.data(),
                              (uint32_t)buf.size(), &lenout);
    if (rc == TPLC_WS_E_NONE) return TPLC_OCPP_E_NOMSG;
    if (rc != TPLC_WS_OK) { c.last_error = rc; return mapWs(rc); }
    if (opcode != TPLC_WS_OP_TEXT) return TPLC_OCPP_E_NOMSG;
    c.rx_total++;
    std::string frame((const char*)buf.data(),
                      lenout < buf.size() ? lenout : buf.size());
    const char* p = frame.data();
    while (*p && (*p == '[' || *p == ' ')) ++p;
    rx->msg_type = uint32_t(*p - '0');
    const char* a = std::strchr(p, '"');
    if (!a) return TPLC_OCPP_E_PROTO;
    ++a;
    const char* aend = std::strchr(a, '"');
    if (!aend) return TPLC_OCPP_E_PROTO;
    uint32_t alen = uint32_t(aend - a);
    if (alen >= rx->action_cap) alen = rx->action_cap - 1;
    std::memcpy(rx->action, a, alen);
    rx->action[alen] = 0;
    rx->action_len = alen;
    const char* pend = std::strchr(aend + 1, ',');
    const char* pl = pend ? pend + 1 : aend + 1;
    const char* end = std::strrchr(frame.data(), ']');
    uint32_t plen = end && end > pl ? uint32_t(end - pl) : 0;
    if (plen > rx->payload_cap) plen = rx->payload_cap;
    std::memcpy(rx->payload, pl, plen);
    rx->payload_len = plen;
    return TPLC_OCPP_OK;
}

} /* namespace tplc */
