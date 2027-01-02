/* VoeService.cpp — tplc-ecvoe: EtherCAT VoE vendor-specific mailbox
 * transact over the ec.voe.* params on the Tether IO protocol.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#include <tplc/host/VoeService.hpp>

#if defined(TPLC_HAVE_TETHER_IO)

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "tether/io/TetherIOClient.hpp"
#include "tether/io/TcpTransport.hpp"
#include "tether/io/SlipTransport.hpp"

namespace tplc {

using namespace tether::io;

namespace {

VoeService* self(void* s) { return static_cast<VoeService*>(s); }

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

} // namespace

struct VoeService::Impl {
    std::unique_ptr<TetherIOClient> client;
    uint64_t idSlave = 0, idVtype = 0, idReq = 0, idOp = 0;
    uint64_t idResult = 0, idCode = 0, idXfer = 0, idRes = 0;
};

VoeService::VoeService() {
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
        if      (e.name == "ec.voe.slave")  impl_->idSlave  = e.id;
        else if (e.name == "ec.voe.vtype")  impl_->idVtype  = e.id;
        else if (e.name == "ec.voe.req")    impl_->idReq    = e.id;
        else if (e.name == "ec.voe.op")     impl_->idOp     = e.id;
        else if (e.name == "ec.voe.result") impl_->idResult = e.id;
        else if (e.name == "ec.voe.code")   impl_->idCode   = e.id;
        else if (e.name == "ec.voe.xfer")   impl_->idXfer   = e.id;
        else if (e.name == "ec.voe.res")    impl_->idRes    = e.id;
    }
    if (!impl_->idSlave || !impl_->idVtype || !impl_->idReq ||
        !impl_->idOp || !impl_->idResult || !impl_->idCode ||
        !impl_->idXfer || !impl_->idRes) {
        impl_.reset();
        return;
    }
    active_ = true;

    svc_.struct_size = sizeof(TplcEcVoeService);
    svc_.abi_version = TPLC_ECVOE_ABI_VERSION;
    svc_.host = this;
    svc_.voe_transact = [](void* s, uint32_t slave, uint16_t vtype,
                           const uint8_t* req, uint32_t req_len,
                           uint8_t* res, uint32_t res_cap,
                           uint32_t* res_len) {
        return self(s)->transact(s, slave, vtype, req, req_len,
                                 res, res_cap, res_len);
    };
}

VoeService::~VoeService() = default;

int32_t VoeService::transact(void*, uint32_t slave, uint16_t vtype,
                             const uint8_t* req, uint32_t req_len,
                             uint8_t* res, uint32_t res_cap,
                             uint32_t* res_len) {
    if (!res_len) return TPLC_ECVOE_E_PARAM;
    *res_len = 0;
    if (req_len > TPLC_ECVOE_MAX_PAYLOAD ||
        (res_cap && !res) || (!res_cap && res))
        return TPLC_ECVOE_E_PARAM;
    if (!active_ || !impl_ || !impl_->client)
        return TPLC_ECVOE_E_NOEP;
    auto& c = *impl_->client;

    /* stage slave/vtype/request, then trigger the blocking exchange */
    uint8_t sv[2] = {uint8_t(slave), uint8_t(slave >> 8)};
    uint8_t vt[2] = {uint8_t(vtype), uint8_t(vtype >> 8)};
    if (!c.setParam(impl_->idSlave, sv, 2)) return TPLC_ECVOE_E_IO;
    if (!c.setParam(impl_->idVtype, vt, 2)) return TPLC_ECVOE_E_IO;
    /* stage the request payload (empty clears a previous stage) */
    static const uint8_t kEmpty = 0;
    auto w = c.setParamVar(impl_->idReq,
                           req_len ? req : &kEmpty, req_len);
    if (!w) return TPLC_ECVOE_E_IO;
    uint8_t one = 1;
    if (!c.setParam(impl_->idOp, &one, 1)) return TPLC_ECVOE_E_IO;

    auto result = c.getParam(impl_->idResult);
    if (!result || result->empty()) return TPLC_ECVOE_E_IO;
    if (rd8(*result, 0) != 1) {
        /* exchange ran but the slave/pump reported failure */
        return TPLC_ECVOE_E_FAIL;
    }
    auto blob = c.getParam(impl_->idRes);
    if (!blob) return TPLC_ECVOE_E_IO;
    const size_t n = blob->size();
    *res_len = uint32_t(n > 0xFFFFFFFFull ? 0xFFFFFFFFull : n);
    if (res && res_cap) {
        const size_t cp = n < res_cap ? n : res_cap;
        if (cp) std::memcpy(res, blob->data(), cp);
    }
    return TPLC_ECVOE_OK;
}

} // namespace tplc

#else /* !TPLC_HAVE_TETHER_IO */

namespace tplc {

struct VoeService::Impl {};

VoeService::VoeService() {}
VoeService::~VoeService() = default;

int32_t VoeService::transact(void*, uint32_t, uint16_t,
                             const uint8_t*, uint32_t,
                             uint8_t*, uint32_t, uint32_t* res_len) {
    if (res_len) *res_len = 0;
    return TPLC_ECVOE_E_NOEP;
}

} // namespace tplc

#endif /* TPLC_HAVE_TETHER_IO */
