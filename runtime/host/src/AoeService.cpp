/* AoeService.cpp — tplc-ec-aoe: EtherCAT AoE (ADS-over-mailbox)
 * service over the ec.aoe.* params on the Tether IO protocol.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#include <tplc/host/AoeService.hpp>

#if defined(TPLC_HAVE_TETHER_IO)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "tether/io/TetherIOClient.hpp"
#include "tether/io/TcpTransport.hpp"
#include "tether/io/SlipTransport.hpp"

namespace tplc {

using namespace tether::io;

namespace {

AoeService* self(void* s) { return static_cast<AoeService*>(s); }

bool parseEndpoint(const std::string& ep, std::string& host,
                   uint16_t& port) {
    std::string s = ep;
    if (s.rfind("unix:", 0) == 0) { host = s; port = 0; return true; }
    const std::string p = "tcp://";
    if (s.rfind(p, 0) == 0) s = s.substr(p.size());
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos) return false;
    host = s.substr(0, colon);
    port = uint16_t(std::stoi(s.substr(colon + 1)));
    return !host.empty();
}

uint8_t rd8(const std::vector<uint8_t>& v, size_t off) {
    return off < v.size() ? v[off] : 0;
}
uint16_t rd16(const std::vector<uint8_t>& v, size_t off) {
    if (off + 2 > v.size()) return 0;
    return uint16_t(v[off]) | (uint16_t(v[off + 1]) << 8);
}
uint32_t rd32(const std::vector<uint8_t>& v, size_t off) {
    if (off + 4 > v.size()) return 0;
    return uint32_t(v[off]) | (uint32_t(v[off+1]) << 8) |
           (uint32_t(v[off+2]) << 16) | (uint32_t(v[off+3]) << 24);
}
void wr16(uint8_t* d, uint16_t v) {
    d[0] = uint8_t(v); d[1] = uint8_t(v >> 8);
}

} // namespace

struct AoeService::Impl {
    std::unique_ptr<TetherIOClient> client;
    uint64_t idSlave = 0, idCmd = 0, idReq = 0;
    uint64_t idOp = 0, idResult = 0, idCode = 0, idAms = 0,
            idInvoke = 0, idXfer = 0;
    uint64_t idRes = 0;
};

AoeService::AoeService() {
    const char* ep = std::getenv("TPLC_EC_IO");
    if (!ep || !*ep) ep = std::getenv("TPLC_MOTION_IO");
    if (!ep || !*ep) return;

    std::string host;
    uint16_t port = 0;
    if (!parseEndpoint(ep, host, port)) return;
    auto tcp = host.rfind("unix:", 0) == 0
        ? unixConnect(host.c_str() + 5, 2000)
        : tcpConnect(host.c_str(), port, 2000);
    if (!tcp) return;
    impl_ = std::make_unique<Impl>();
    impl_->client = std::make_unique<TetherIOClient>(
        std::make_unique<SlipFramedTransport>(std::move(tcp)), 2000);
    if (!impl_->client->isConnected()) { impl_.reset(); return; }

    auto params = impl_->client->listParams(0, 4096);
    if (!params) { impl_.reset(); return; }
    for (const auto& e : *params) {
        if      (e.name == "ec.aoe.slave")   impl_->idSlave  = e.id;
        else if (e.name == "ec.aoe.cmd")     impl_->idCmd    = e.id;
        else if (e.name == "ec.aoe.req")     impl_->idReq    = e.id;
        else if (e.name == "ec.aoe.op")      impl_->idOp     = e.id;
        else if (e.name == "ec.aoe.result")  impl_->idResult = e.id;
        else if (e.name == "ec.aoe.code")    impl_->idCode   = e.id;
        else if (e.name == "ec.aoe.ams")     impl_->idAms    = e.id;
        else if (e.name == "ec.aoe.invoke")  impl_->idInvoke = e.id;
        else if (e.name == "ec.aoe.xfer")    impl_->idXfer   = e.id;
        else if (e.name == "ec.aoe.res")     impl_->idRes    = e.id;
    }
    if (!impl_->idSlave || !impl_->idCmd || !impl_->idReq ||
        !impl_->idOp || !impl_->idResult || !impl_->idCode ||
        !impl_->idAms || !impl_->idInvoke || !impl_->idXfer ||
        !impl_->idRes) {
        impl_.reset();
        return;
    }
    active_ = true;

    svc_.struct_size = sizeof(TplcEcAoeService);
    svc_.abi_version = TPLC_AOE_ABI_VERSION;
    svc_.host = this;
    svc_.aoe_service = [](void* s, uint32_t slave, uint16_t cmd,
                         const uint8_t* req, uint32_t req_len,
                         uint8_t* res, uint32_t res_cap,
                         uint32_t* res_len, uint32_t* ams_err,
                         uint32_t* invoke) {
        return self(s)->service(s, slave, cmd, req, req_len,
                                res, res_cap, res_len, ams_err,
                                invoke);
    };
}

AoeService::~AoeService() = default;

int32_t AoeService::service(void*, uint32_t slave, uint16_t cmd,
                            const uint8_t* req, uint32_t req_len,
                            uint8_t* res, uint32_t res_cap,
                            uint32_t* res_len, uint32_t* ams_err,
                            uint32_t* invoke) {
    if (!res_len) return TPLC_AOE_E_PARAM;
    *res_len = 0;
    if (req_len > TPLC_AOE_MAX_REQ ||
        (res_cap && !res) || (!res_cap && res))
        return TPLC_AOE_E_PARAM;
    if (!active_ || !impl_ || !impl_->client)
        return TPLC_AOE_E_NOEP;
    auto& c = *impl_->client;
    auto& im = *impl_;

    uint8_t sv[2]; wr16(sv, uint16_t(slave));
    if (!c.setParam(im.idSlave, sv, 2)) return TPLC_AOE_E_IO;
    uint8_t cb[2]; wr16(cb, cmd);
    if (!c.setParam(im.idCmd, cb, 2)) return TPLC_AOE_E_IO;
    static const uint8_t kEmpty = 0;
    auto w = c.setParamVar(im.idReq,
                           req_len ? req : &kEmpty, req_len);
    if (!w) return TPLC_AOE_E_IO;
    const uint8_t op = 1;
    if (!c.setParam(im.idOp, &op, 1)) return TPLC_AOE_E_IO;

    auto r  = c.getParam(im.idResult);
    auto cd = c.getParam(im.idCode);
    if (!r || r->empty() || !cd || cd->empty()) return TPLC_AOE_E_IO;
    const uint8_t result = rd8(*r, 0);
    if (result != 1) return TPLC_AOE_E_FAIL;

    if (ams_err) {
        auto a = c.getParam(im.idAms);
        *ams_err = a && a->size() >= 4 ? rd32(*a, 0) : 0;
    }
    if (invoke) {
        auto iv = c.getParam(im.idInvoke);
        *invoke = iv && iv->size() >= 4 ? rd32(*iv, 0) : 0;
    }
    auto blob = c.getParam(im.idRes);
    if (!blob) return TPLC_AOE_E_IO;
    const size_t n = blob->size();
    *res_len = uint32_t(n > 0xFFFFFFFFull ? 0xFFFFFFFFull : n);
    if (res && res_cap) {
        const size_t cp = n < res_cap ? n : res_cap;
        if (cp) std::memcpy(res, blob->data(), cp);
    }
    return TPLC_AOE_OK;
}

} // namespace tplc

#else /* !TPLC_HAVE_TETHER_IO */

namespace tplc {

struct AoeService::Impl {};

AoeService::AoeService() {}
AoeService::~AoeService() = default;

int32_t AoeService::service(void*, uint32_t, uint16_t,
                            const uint8_t*, uint32_t,
                            uint8_t*, uint32_t, uint32_t*,
                            uint32_t*, uint32_t*) {
    return TPLC_AOE_E_NOEP;
}

} // namespace tplc

#endif /* TPLC_HAVE_TETHER_IO */
