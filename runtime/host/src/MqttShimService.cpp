/* MqttShimService.cpp — in-process tplc-mqtt vtable implementation
 * that forwards every op to the out-of-sandbox tplc-mqttd helper
 * over the framed mqttd_proto RPC channel.  All ops are bounded
 * synchronous in the ABI, so a mutex-serialized write+read of one
 * response round trip is semantically identical to the legacy
 * in-process behavior — the helper is on a local socketpair and
 * answers within microseconds; the mutex is never held across the
 * scan.  SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/MqttShimService.hpp>
#include "../../mqttd/mqttd_proto.h"

#include <cerrno>
#include <cstring>
#include <mutex>
#include <vector>
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>

namespace tplc {

void MqttShimEnc::raw(const void* d, size_t n) {
    const uint8_t* b = (const uint8_t*)d;
    q.insert(q.end(), b, b + n);
}
void MqttShimEnc::u32(uint32_t v) { raw(&v, 4); }
void MqttShimEnc::str(const char* s) {
    uint32_t n = s ? (uint32_t)strlen(s) : 0;
    u32(n);
    if (n) raw(s, n);
}
void MqttShimEnc::blob(const uint8_t* d, uint32_t n) {
    u32(n);
    if (n && d) raw(d, n);
}
void MqttShimEnc::begin(uint16_t type, uint32_t id) {
    uint16_t fl = 0;
    uint32_t l = 0;
    raw(&type, 2); raw(&fl, 2); raw(&id, 4); raw(&l, 4);
}
void MqttShimEnc::seal() {
    uint32_t l = (uint32_t)(q.size() - MQTTD_HDR_LEN);
    memcpy(q.data() + 8, &l, 4);
}

struct MqttShimService::Impl {
    int fd = -1;
    std::mutex mtx;
    uint32_t nextid = 1;
    bool dead = false;
};

MqttShimService::MqttShimService(int fd) : impl_(std::make_unique<Impl>()) {
    impl_->fd = fd;
    /* bounded io: the helper is local, so seconds of patience are
       already absurdly generous — but a scan must never hang on a
       crashed helper. */
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    svc_.struct_size = sizeof(TplcMqttService);
    svc_.abi_version = TPLC_MQTT_ABI_VERSION;
    svc_.host = this;
    svc_.mqtt_connect = [](void* s, const char* h, uint32_t p,
                           const TplcMqttConnectCfg* c, uint32_t* o)
        { return self(s)->connect(h, p, c, o); };
    svc_.mqtt_disconnect = [](void* s, uint32_t h)
        { return self(s)->disconnect(h); };
    svc_.mqtt_status = [](void* s, uint32_t h, TplcMqttStatus* o)
        { return self(s)->status(h, o); };
    svc_.mqtt_publish = [](void* s, uint32_t h, const char* t,
                           const uint8_t* p, uint32_t n,
                           uint32_t q, uint32_t r)
        { return self(s)->publish(h, t, p, n, q, r); };
    svc_.mqtt_subscribe = [](void* s, uint32_t h, const char* f, uint32_t q)
        { return self(s)->subscribe(h, f, q); };
    svc_.mqtt_unsubscribe = [](void* s, uint32_t h, const char* f)
        { return self(s)->unsubscribe(h, f); };
    svc_.mqtt_receive = [](void* s, uint32_t h, TplcMqttRx* rx)
        { return self(s)->receive(h, rx); };
    svc_.mqtt_is_connected = [](void* s, uint32_t h)
        { return self(s)->isConnected(h); };
    svc_.mqtt_abort = [](void* s, uint32_t h)
        { return self(s)->abortConn(h); };
    svc_.mqtt_backoff = [](void* s, uint32_t h, uint32_t mn,
                           uint32_t mx, uint32_t en)
        { return self(s)->backoff(h, mn, mx, en); };
    svc_.mqtt_publish5 = [](void* s, uint32_t h, const char* t,
                            const uint8_t* p, uint32_t n, uint32_t q,
                            uint32_t r, const TplcMqtt5PubProps* pp)
        { return self(s)->publish5(h, t, p, n, q, r, pp); };
    svc_.mqtt_subscribe5 = [](void* s, uint32_t h, const char* f,
                              uint32_t q, const TplcMqtt5SubProps* sp)
        { return self(s)->subscribe5(h, f, q, sp); };
    svc_.mqtt_receive5 = [](void* s, uint32_t h, TplcMqttRx5* rx)
        { return self(s)->receive5(h, rx); };
    svc_.mqtt_journal = [](void* s, uint32_t h, uint32_t i,
                           TplcMqttJournalEntry* o)
        { return self(s)->journal(h, i, o); };
    svc_.mqtt_info = [](void* s, uint32_t h, TplcMqttConnInfo* o)
        { return self(s)->info(h, o); };
}

MqttShimService::~MqttShimService() {
    if (impl_->fd >= 0) close(impl_->fd);
}

/* one serialized RPC round trip.  returns payload bytes after the
   rc field; rc itself via out param.  negative rc on io failure. */
std::vector<uint8_t> MqttShimService::rpc(MqttShimEnc& w, int32_t& rc) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    rc = -2;
    if (impl_->dead) return {};
    w.seal();
    size_t off = 0;
    while (off < w.q.size()) {
        ssize_t n = write(impl_->fd, w.q.data() + off, w.q.size() - off);
        if (n <= 0) { impl_->dead = true; return {}; }
        off += (size_t)n;
    }
    /* read frames until our RESP (ids are unique per request) */
    uint32_t wantid;
    memcpy(&wantid, w.q.data() + 4, 4);
    std::vector<uint8_t> rxb;
    for (;;) {
        uint8_t buf[16384];
        ssize_t n = read(impl_->fd, buf, sizeof(buf));
        if (n <= 0) { impl_->dead = true; return {}; }
        rxb.insert(rxb.end(), buf, buf + n);
        size_t p = 0;
        while (rxb.size() - p >= MQTTD_HDR_LEN) {
            uint16_t type;
            uint32_t id, len;
            memcpy(&type, rxb.data() + p, 2);
            memcpy(&id, rxb.data() + p + 4, 4);
            memcpy(&len, rxb.data() + p + 8, 4);
            if (len > MQTTD_MAX_FRAME) { impl_->dead = true; return {}; }
            if (rxb.size() - p < MQTTD_HDR_LEN + len) break;
            if (type == MQTTD_RESP && id == wantid) {
                if (len < 4) { impl_->dead = true; return {}; }
                memcpy(&rc, rxb.data() + p + MQTTD_HDR_LEN, 4);
                return std::vector<uint8_t>(
                    rxb.begin() + p + MQTTD_HDR_LEN + 4,
                    rxb.begin() + p + MQTTD_HDR_LEN + len);
            }
            /* skip foreign/HELLO frames — with the mutex held there
               can be none interleaved, but be robust */
            p += MQTTD_HDR_LEN + len;
        }
        if (rxb.size() > MQTTD_MAX_FRAME) { impl_->dead = true; return {}; }
    }
}

namespace {
struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool u32(uint32_t& v) {
        if (end - p < 4) return false;
        memcpy(&v, p, 4); p += 4; return true;
    }
    /* copy a len-prefixed string/blob into caller buffers */
    bool into(char* dst, uint32_t cap, uint32_t& lenout) {
        uint32_t n;
        if (!u32(n)) return false;
        if (end - p < (ptrdiff_t)n) return false;
        lenout = n;
        uint32_t cp = n < cap ? n : cap;
        if (cp) memcpy(dst, p, cp);
        p += n;
        return true;
    }
    bool blobinto(uint8_t* dst, uint32_t cap, uint32_t& lenout) {
        return into((char*)dst, cap, lenout);
    }
};
} // namespace

int32_t MqttShimService::connect(const char* host, uint32_t port,
                                 const TplcMqttConnectCfg* cfg,
                                 uint32_t* out_handle) {
    if (!cfg) return -1;
    MqttShimEnc w;
    w.begin(MQTTD_CONNECT, impl_->nextid++);
    w.u32(port);
    w.u32((uint32_t)cfg->clean_session);
    w.u32(cfg->keepalive_s);
    w.u32(cfg->version);
    w.u32(cfg->connect_timeout_ms);
    w.u32(cfg->will_qos);
    w.u32(cfg->will_retain);
    w.u32(cfg->use_tls);
    w.u32(cfg->tls_insecure);
    w.u32(cfg->session_expiry_s);
    w.u32(cfg->receive_max);
    w.u32(cfg->topic_alias_max);
    w.u32(cfg->req_resp_info);
    w.u32(cfg->req_prob_info);
    w.u32(cfg->transport);
    w.str(host);
    w.str(cfg->username);
    w.str(cfg->password);
    w.str(cfg->client_id);
    w.str(cfg->will_topic);
    w.str(cfg->tls_ca_file);
    w.str(cfg->tls_cert_file);
    w.str(cfg->tls_key_file);
    w.blob(cfg->will_payload, cfg->will_payload_len);
    int32_t rc;
    auto r = rpc(w, rc);
    if (rc == 0 && r.size() >= 4 && out_handle)
        memcpy(out_handle, r.data(), 4);
    return rc;
}

int32_t MqttShimService::disconnect(uint32_t h) {
    MqttShimEnc w;
    w.begin(MQTTD_DISCONNECT, impl_->nextid++);
    w.u32(h);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::status(uint32_t h, TplcMqttStatus* out) {
    MqttShimEnc w;
    w.begin(MQTTD_STATUS, impl_->nextid++);
    w.u32(h);
    int32_t rc;
    auto r = rpc(w, rc);
    if (rc == 0 && r.size() >= sizeof(TplcMqttStatus) && out)
        memcpy(out, r.data(), sizeof(TplcMqttStatus));
    return rc;
}

int32_t MqttShimService::publish(uint32_t h, const char* topic,
                                 const uint8_t* payload, uint32_t len,
                                 uint32_t qos, uint32_t retain) {
    MqttShimEnc w;
    w.begin(MQTTD_PUBLISH, impl_->nextid++);
    w.u32(h);
    w.u32(qos);
    w.u32(retain);
    w.str(topic);
    w.blob(payload, len);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::subscribe(uint32_t h, const char* filter, uint32_t qos) {
    MqttShimEnc w;
    w.begin(MQTTD_SUBSCRIBE, impl_->nextid++);
    w.u32(h);
    w.u32(qos);
    w.str(filter);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::unsubscribe(uint32_t h, const char* filter) {
    MqttShimEnc w;
    w.begin(MQTTD_UNSUBSCRIBE, impl_->nextid++);
    w.u32(h);
    w.str(filter);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::receive(uint32_t h, TplcMqttRx* rx) {
    MqttShimEnc w;
    w.begin(MQTTD_RECEIVE, impl_->nextid++);
    w.u32(h);
    w.u32(rx->topic_cap);
    w.u32(rx->payload_cap);
    int32_t rc;
    auto r = rpc(w, rc);
    if (rc != 0) return rc;
    Rd rd{r.data(), r.data() + r.size()};
    uint32_t qos, mid, ret, tl, pl;
    if (!rd.u32(qos) || !rd.u32(mid) || !rd.u32(ret)) return -2;
    if (!rd.into(rx->topic, rx->topic_cap, tl)) return -2;
    if (!rd.blobinto(rx->payload, rx->payload_cap, pl)) return -2;
    rx->qos = qos;
    rx->message_id = mid;
    rx->retained = ret;
    rx->topic_len = tl;
    rx->payload_len = pl;
    return 0;
}

int32_t MqttShimService::isConnected(uint32_t h) {
    MqttShimEnc w;
    w.begin(MQTTD_IS_CONNECTED, impl_->nextid++);
    w.u32(h);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::abortConn(uint32_t h) {
    MqttShimEnc w;
    w.begin(MQTTD_ABORT, impl_->nextid++);
    w.u32(h);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::backoff(uint32_t h, uint32_t mn, uint32_t mx, uint32_t en) {
    MqttShimEnc w;
    w.begin(MQTTD_BACKOFF, impl_->nextid++);
    w.u32(h);
    w.u32(mn);
    w.u32(mx);
    w.u32(en);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::publish5(uint32_t h, const char* topic,
                                  const uint8_t* payload, uint32_t len,
                                  uint32_t qos, uint32_t retain,
                                  const TplcMqtt5PubProps* pp) {
    MqttShimEnc w;
    w.begin(MQTTD_PUBLISH5, impl_->nextid++);
    w.u32(h);
    w.u32(qos);
    w.u32(retain);
    w.str(topic);
    w.blob(payload, len);
    w.u32(pp ? pp->payload_format : 0);
    w.u32(pp ? pp->message_expiry_s : 0);
    w.str(pp ? pp->content_type : nullptr);
    w.str(pp ? pp->response_topic : nullptr);
    w.blob(pp ? pp->correlation_data : nullptr, pp ? pp->correlation_len : 0);
    w.str(pp ? pp->user_properties : nullptr);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::subscribe5(uint32_t h, const char* filter,
                                    uint32_t qos, const TplcMqtt5SubProps* sp) {
    MqttShimEnc w;
    w.begin(MQTTD_SUBSCRIBE5, impl_->nextid++);
    w.u32(h);
    w.u32(qos);
    w.str(filter);
    w.u32(sp ? sp->no_local : 0);
    w.u32(sp ? sp->retain_as_published : 0);
    w.u32(sp ? sp->retain_handling : 0);
    w.u32(sp ? sp->subscription_id : 0);
    w.str(sp ? sp->user_properties : nullptr);
    int32_t rc;
    rpc(w, rc);
    return rc;
}

int32_t MqttShimService::receive5(uint32_t h, TplcMqttRx5* rx) {
    MqttShimEnc w;
    w.begin(MQTTD_RECEIVE5, impl_->nextid++);
    w.u32(h);
    w.u32(rx->base.topic_cap);
    w.u32(rx->base.payload_cap);
    int32_t rc;
    auto r = rpc(w, rc);
    if (rc != 0) return rc;
    Rd rd{r.data(), r.data() + r.size()};
    uint32_t qos, mid, ret, tl, pl, pf, mes, sid, cl;
    if (!rd.u32(qos) || !rd.u32(mid) || !rd.u32(ret)) return -2;
    if (!rd.into(rx->base.topic, rx->base.topic_cap, tl)) return -2;
    if (!rd.blobinto(rx->base.payload, rx->base.payload_cap, pl)) return -2;
    if (!rd.u32(pf) || !rd.u32(mes) || !rd.u32(sid)) return -2;
    uint32_t ign;
    if (!rd.into(rx->content_type, sizeof(rx->content_type) - 1, ign)) return -2;
    rx->content_type[ign < sizeof(rx->content_type) ? ign : 0] = 0;
    if (!rd.into(rx->response_topic, sizeof(rx->response_topic) - 1, ign)) return -2;
    rx->response_topic[ign < sizeof(rx->response_topic) ? ign : 0] = 0;
    if (!rd.into(rx->user_properties, sizeof(rx->user_properties) - 1, ign)) return -2;
    rx->user_properties[ign < sizeof(rx->user_properties) ? ign : 0] = 0;
    if (!rd.blobinto(rx->correlation_data, sizeof(rx->correlation_data), cl)) return -2;
    rx->base.qos = qos;
    rx->base.message_id = mid;
    rx->base.retained = ret;
    rx->base.topic_len = tl;
    rx->base.payload_len = pl;
    rx->payload_format = pf;
    rx->message_expiry_s = mes;
    rx->subscription_id = sid;
    rx->correlation_len = cl;
    return 0;
}

int32_t MqttShimService::journal(uint32_t h, uint32_t idx, TplcMqttJournalEntry* out) {
    MqttShimEnc w;
    w.begin(MQTTD_JOURNAL, impl_->nextid++);
    w.u32(h);
    w.u32(idx);
    int32_t rc;
    auto r = rpc(w, rc);
    /* rc is the retained count; entry bytes follow iff idx < count */
    if (r.size() >= sizeof(TplcMqttJournalEntry) && out)
        memcpy(out, r.data(), sizeof(TplcMqttJournalEntry));
    return rc;
}

int32_t MqttShimService::info(uint32_t h, TplcMqttConnInfo* out) {
    MqttShimEnc w;
    w.begin(MQTTD_INFO, impl_->nextid++);
    w.u32(h);
    int32_t rc;
    auto r = rpc(w, rc);
    if (rc == 0 && r.size() >= sizeof(TplcMqttConnInfo) && out)
        memcpy(out, r.data(), sizeof(TplcMqttConnInfo));
    return rc;
}

} // namespace tplc
