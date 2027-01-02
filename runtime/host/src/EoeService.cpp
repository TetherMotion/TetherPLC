/* EoeService.cpp — tplc-ec-eoe: EtherCAT EoE mailbox service over
 * the ec.eoe.* params on the Tether IO protocol.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#include <tplc/host/EoeService.hpp>

#if defined(TPLC_HAVE_TETHER_IO)

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "tether/io/TetherIOClient.hpp"
#include "tether/io/TcpTransport.hpp"
#include "tether/io/SlipTransport.hpp"

namespace tplc {

using namespace tether::io;

namespace {

EoeService* self(void* s) { return static_cast<EoeService*>(s); }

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
uint32_t rd32(const std::vector<uint8_t>& v, size_t off) {
    if (off + 4 > v.size()) return 0;
    return uint32_t(v[off]) | (uint32_t(v[off+1]) << 8) |
           (uint32_t(v[off+2]) << 16) | (uint32_t(v[off+3]) << 24);
}
void wr16(uint8_t* d, uint16_t v) {
    d[0] = uint8_t(v); d[1] = uint8_t(v >> 8);
}

} // namespace

struct EoeService::Impl {
    std::unique_ptr<TetherIOClient> client;
    uint64_t idSlave = 0, idCmd = 0, idPort = 0, idReq = 0, idFrame = 0;
    uint64_t idOp = 0, idResult = 0, idCode = 0, idXfer = 0, idSres = 0;
    uint64_t idRes = 0;
    uint64_t idRxcount = 0, idRxlen = 0, idRxfail = 0, idRxframe = 0;
};

EoeService::EoeService() {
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
        if      (e.name == "ec.eoe.slave")   impl_->idSlave   = e.id;
        else if (e.name == "ec.eoe.cmd")     impl_->idCmd     = e.id;
        else if (e.name == "ec.eoe.port")    impl_->idPort    = e.id;
        else if (e.name == "ec.eoe.req")     impl_->idReq     = e.id;
        else if (e.name == "ec.eoe.frame")   impl_->idFrame   = e.id;
        else if (e.name == "ec.eoe.op")      impl_->idOp      = e.id;
        else if (e.name == "ec.eoe.result")  impl_->idResult  = e.id;
        else if (e.name == "ec.eoe.code")    impl_->idCode    = e.id;
        else if (e.name == "ec.eoe.xfer")    impl_->idXfer    = e.id;
        else if (e.name == "ec.eoe.sres")    impl_->idSres    = e.id;
        else if (e.name == "ec.eoe.res")     impl_->idRes     = e.id;
        else if (e.name == "ec.eoe.rxcount") impl_->idRxcount = e.id;
        else if (e.name == "ec.eoe.rxlen")   impl_->idRxlen   = e.id;
        else if (e.name == "ec.eoe.rxfail")  impl_->idRxfail  = e.id;
        else if (e.name == "ec.eoe.rxframe") impl_->idRxframe = e.id;
    }
    if (!impl_->idSlave || !impl_->idCmd || !impl_->idPort ||
        !impl_->idReq || !impl_->idFrame || !impl_->idOp ||
        !impl_->idResult || !impl_->idCode || !impl_->idXfer ||
        !impl_->idSres || !impl_->idRes || !impl_->idRxcount ||
        !impl_->idRxlen || !impl_->idRxfail || !impl_->idRxframe) {
        impl_.reset();
        return;
    }
    active_ = true;

    svc_.struct_size = sizeof(TplcEcEoeService);
    svc_.abi_version = TPLC_EOE_ABI_VERSION;
    svc_.host = this;
    svc_.eoe_service = [](void* s, uint32_t slave, uint8_t cmd,
                          uint8_t port,
                          const uint8_t* req, uint32_t req_len,
                          uint8_t* res, uint32_t res_cap,
                          uint32_t* res_len, uint16_t* sres) {
        return self(s)->service(s, slave, cmd, port, req, req_len,
                                res, res_cap, res_len, sres);
    };
    svc_.eoe_tx = [](void* s, uint32_t slave,
                     const uint8_t* frame, uint32_t frame_len,
                     uint32_t* frags) {
        return self(s)->transmit(s, slave, frame, frame_len, frags);
    };
    svc_.eoe_rx = [](void* s, uint32_t slave,
                     uint8_t* frame, uint32_t frame_cap,
                     uint32_t* frame_len, uint32_t timeout_ms) {
        return self(s)->receive(s, slave, frame, frame_cap,
                                frame_len, timeout_ms);
    };
}

EoeService::~EoeService() = default;

/* Shared staging: slave + one op trigger, then result/code read. */
static bool stageSlave(TetherIOClient& c, uint64_t idSlave,
                       uint32_t slave) {
    uint8_t sv[2];
    wr16(sv, uint16_t(slave));
    return c.setParam(idSlave, sv, 2).has_value();
}
static bool trigger(TetherIOClient& c, uint64_t idOp, uint8_t op) {
    return c.setParam(idOp, &op, 1).has_value();
}
static bool opResult(TetherIOClient& c, uint64_t idResult,
                     uint64_t idCode,
                     uint8_t& result, uint32_t& code) {
    auto r = c.getParam(idResult);
    auto cd = c.getParam(idCode);
    if (!r || r->empty() || !cd || cd->empty()) return false;
    result = rd8(*r, 0);
    code = rd32(*cd, 0);
    return true;
}

int32_t EoeService::service(void*, uint32_t slave, uint8_t cmd,
                            uint8_t port,
                            const uint8_t* req, uint32_t req_len,
                            uint8_t* res, uint32_t res_cap,
                            uint32_t* res_len, uint16_t* sres) {
    if (!res_len) return TPLC_EOE_E_PARAM;
    *res_len = 0;
    if (req_len > TPLC_EOE_MAX_PAYLOAD ||
        (res_cap && !res) || (!res_cap && res))
        return TPLC_EOE_E_PARAM;
    if (!active_ || !impl_ || !impl_->client)
        return TPLC_EOE_E_NOEP;
    auto& c = *impl_->client;
    auto& im = *impl_;

    if (!stageSlave(c, im.idSlave, slave)) return TPLC_EOE_E_IO;
    if (!c.setParam(im.idCmd, &cmd, 1)) return TPLC_EOE_E_IO;
    if (!c.setParam(im.idPort, &port, 1)) return TPLC_EOE_E_IO;
    static const uint8_t kEmpty = 0;
    auto w = c.setParamVar(im.idReq,
                           req_len ? req : &kEmpty, req_len);
    if (!w) return TPLC_EOE_E_IO;
    if (!trigger(c, im.idOp, 1)) return TPLC_EOE_E_IO;

    uint8_t result = 0; uint32_t code = 0;
    if (!opResult(c, im.idResult, im.idCode, result, code)) return TPLC_EOE_E_IO;
    if (result != 1) return TPLC_EOE_E_FAIL;
    auto sr = c.getParam(im.idSres);
    if (sr && sr->size() >= 2 && sres)
        *sres = uint16_t((*sr)[0]) | (uint16_t((*sr)[1]) << 8);
    auto blob = c.getParam(im.idRes);
    if (!blob) return TPLC_EOE_E_IO;
    const size_t n = blob->size();
    *res_len = uint32_t(n > 0xFFFFFFFFull ? 0xFFFFFFFFull : n);
    if (res && res_cap) {
        const size_t cp = n < res_cap ? n : res_cap;
        if (cp) std::memcpy(res, blob->data(), cp);
    }
    return TPLC_EOE_OK;
}

int32_t EoeService::transmit(void*, uint32_t slave,
                             const uint8_t* frame, uint32_t frame_len,
                             uint32_t* frags) {
    if (frame_len > TPLC_EOE_MAX_FRAME || (frame_len && !frame))
        return TPLC_EOE_E_PARAM;
    if (!active_ || !impl_ || !impl_->client)
        return TPLC_EOE_E_NOEP;
    auto& c = *impl_->client;
    auto& im = *impl_;

    if (!stageSlave(c, im.idSlave, slave)) return TPLC_EOE_E_IO;
    static const uint8_t kEmpty = 0;
    auto w = c.setParamVar(im.idFrame,
                           frame_len ? frame : &kEmpty, frame_len);
    if (!w) return TPLC_EOE_E_IO;
    if (!trigger(c, im.idOp, 2)) return TPLC_EOE_E_IO;

    uint8_t result = 0; uint32_t code = 0;
    if (!opResult(c, im.idResult, im.idCode, result, code)) return TPLC_EOE_E_IO;
    if (result != 1) return TPLC_EOE_E_FAIL;
    if (frags) {
        auto x = c.getParam(im.idXfer);
        *frags = x && x->size() >= 4 ? rd32(*x, 0) : 0;
    }
    return TPLC_EOE_OK;
}

int32_t EoeService::receive(void*, uint32_t slave,
                            uint8_t* frame, uint32_t frame_cap,
                            uint32_t* frame_len, uint32_t timeout_ms) {
    if (!frame_len || (frame_cap && !frame) || (!frame_cap && frame))
        return TPLC_EOE_E_PARAM;
    *frame_len = 0;
    if (!active_ || !impl_ || !impl_->client)
        return TPLC_EOE_E_NOEP;
    auto& c = *impl_->client;
    auto& im = *impl_;

    /* baseline rxcount so we only accept a frame completed during
       this call */
    auto base = c.getParam(im.idRxcount);
    const uint32_t baseCount = base ? rd32(*base, 0) : 0;
    if (!stageSlave(c, im.idSlave, slave)) return TPLC_EOE_E_IO;

    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms ? timeout_ms : 2000);
    for (;;) {
        if (!trigger(c, im.idOp, 3)) return TPLC_EOE_E_IO;
        uint8_t result = 0; uint32_t code = 0;
        if (!opResult(c, im.idResult, im.idCode, result, code))
            return TPLC_EOE_E_IO;
        if (result == 2) return TPLC_EOE_E_FAIL;
        auto cnt = c.getParam(im.idRxcount);
        const uint32_t n = cnt ? rd32(*cnt, 0) : 0;
        if (n != baseCount) {
            auto blob = c.getParam(im.idRxframe);
            if (!blob) return TPLC_EOE_E_IO;
            const size_t flen = blob->size();
            *frame_len = uint32_t(flen > 0xFFFFFFFFull
                                      ? 0xFFFFFFFFull : flen);
            if (frame && frame_cap) {
                const size_t cp = flen < frame_cap ? flen : frame_cap;
                if (cp) std::memcpy(frame, blob->data(), cp);
            }
            return TPLC_EOE_OK;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return TPLC_EOE_E_TIMEOUT;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

} // namespace tplc

#else /* !TPLC_HAVE_TETHER_IO */

namespace tplc {

struct EoeService::Impl {};

EoeService::EoeService() {}
EoeService::~EoeService() = default;

int32_t EoeService::service(void*, uint32_t, uint8_t, uint8_t,
                            const uint8_t*, uint32_t,
                            uint8_t*, uint32_t, uint32_t*, uint16_t*) {
    return TPLC_EOE_E_NOEP;
}
int32_t EoeService::transmit(void*, uint32_t, const uint8_t*,
                             uint32_t, uint32_t*) {
    return TPLC_EOE_E_NOEP;
}
int32_t EoeService::receive(void*, uint32_t, uint8_t*, uint32_t,
                            uint32_t*, uint32_t) {
    return TPLC_EOE_E_NOEP;
}

} // namespace tplc

#endif /* TPLC_HAVE_TETHER_IO */
