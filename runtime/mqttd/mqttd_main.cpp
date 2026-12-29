/* tplc-mqttd — out-of-sandbox MQTT helper.  Speaks mqttd_proto
 * over the inherited control socketpair and drives the same
 * MqttService implementation the legacy in-process registration
 * used, so broker-facing behavior is identical — only the process
 * boundary moved.  Single-threaded poll loop; ops are bounded
 * synchronous calls, so requests are answered inline.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "mqttd_proto.h"

#include <tplc/host/MqttService.hpp>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

/* ---- little-endian field cursor over a frame payload ---- */
struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool u32(uint32_t& v) {
        if (end - p < 4) return false;
        memcpy(&v, p, 4); p += 4; return true;
    }
    bool str(std::string& s) {
        uint32_t n;
        if (!u32(n) || end - p < (ptrdiff_t)n) return false;
        s.assign((const char*)p, n); p += n; return true;
    }
};

/* ---- response assembly ---- */
struct Tx {
    std::vector<uint8_t> q;
    void raw(const void* d, size_t n) {
        const uint8_t* b = (const uint8_t*)d;
        q.insert(q.end(), b, b + n);
    }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void str(const void* d, uint32_t n) { u32(n); if (n) raw(d, n); }
    void strz(const char* s) { str(s, s ? (uint32_t)strlen(s) : 0); }
    void begin(uint16_t type, uint32_t id) {
        u32p = q.size();
        uint16_t t = type, fl = 0;
        uint32_t i = id, l = 0;
        raw(&t, 2); raw(&fl, 2); raw(&i, 4); raw(&l, 4);
    }
    void finish() {
        uint32_t l = (uint32_t)(q.size() - u32p - MQTTD_HDR_LEN);
        memcpy(q.data() + u32p + 8, &l, 4);
    }
private:
    size_t u32p = 0;
};

/* send helper for writing into a Tx at arbitrary positions */
static void put_u32(std::vector<uint8_t>& q, size_t at, uint32_t v) {
    memcpy(q.data() + at, &v, 4);
}

bool flush(int fd, std::vector<uint8_t>& q) {
    size_t off = 0;
    while (off < q.size()) {
        ssize_t n = write(fd, q.data() + off, q.size() - off);
        if (n < 0) {
            if (errno == EAGAIN) return true; /* keep remainder */
            return false;
        }
        off += (size_t)n;
    }
    if (off) q.erase(q.begin(), q.begin() + (ptrdiff_t)off);
    return true;
}

/* dispatch one request frame; response appended to tx */
void serve(tplc::MqttService& svc, uint16_t type, uint32_t id,
           const uint8_t* p, uint32_t len, Tx& tx) {
    const TplcMqttService& t = svc.table();
    Rd rd{p, p + len};
    tx.begin(MQTTD_RESP, id);
    auto rc_only = [&](int32_t rc) { tx.i32(rc); tx.finish(); };

    switch (type) {
    case MQTTD_HELLO: {
        /* answered before dispatch normally; handle anyway */
        tx.i32(0);
        tx.finish();
        return;
    }
    case MQTTD_CONNECT: {
        uint32_t port, clean, ka, ver, cto, wqos, wret, utls, itls,
            sexp, rmax, tamax, rri, rpi, transport;
        if (!rd.u32(port) || !rd.u32(clean) || !rd.u32(ka) ||
            !rd.u32(ver) || !rd.u32(cto) || !rd.u32(wqos) ||
            !rd.u32(wret) || !rd.u32(utls) || !rd.u32(itls) ||
            !rd.u32(sexp) || !rd.u32(rmax) || !rd.u32(tamax) ||
            !rd.u32(rri) || !rd.u32(rpi) || !rd.u32(transport)) {
            rc_only(-1);
            return;
        }
        std::string host, user, pass, cid, willt, ca, cert, key;
        std::string willp;
        if (!rd.str(host) || !rd.str(user) || !rd.str(pass) ||
            !rd.str(cid) || !rd.str(willt) || !rd.str(ca) ||
            !rd.str(cert) || !rd.str(key) || !rd.str(willp)) {
            rc_only(-1);
            return;
        }
        TplcMqttConnectCfg cfg{};
        cfg.clean_session = (int32_t)clean;
        cfg.keepalive_s = ka;
        cfg.version = ver;
        cfg.connect_timeout_ms = cto;
        cfg.username = user.empty() ? nullptr : user.c_str();
        cfg.password = pass.empty() ? nullptr : pass.c_str();
        cfg.client_id = cid.empty() ? nullptr : cid.c_str();
        cfg.will_topic = willt.empty() ? nullptr : willt.c_str();
        cfg.will_payload = willp.empty() ? nullptr : (const uint8_t*)willp.data();
        cfg.will_payload_len = (uint32_t)willp.size();
        cfg.will_qos = wqos;
        cfg.will_retain = wret;
        cfg.use_tls = utls;
        cfg.tls_insecure = itls;
        cfg.tls_ca_file = ca.empty() ? nullptr : ca.c_str();
        cfg.tls_cert_file = cert.empty() ? nullptr : cert.c_str();
        cfg.tls_key_file = key.empty() ? nullptr : key.c_str();
        cfg.session_expiry_s = sexp;
        cfg.receive_max = rmax;
        cfg.topic_alias_max = tamax;
        cfg.req_resp_info = rri;
        cfg.req_prob_info = rpi;
        cfg.transport = transport;
        uint32_t handle = 0;
        int32_t rc = t.mqtt_connect((void*)&t, host.c_str(), port, &cfg, &handle);
        tx.i32(rc);
        tx.u32(handle);
        tx.finish();
        return;
    }
    case MQTTD_DISCONNECT:
    case MQTTD_ABORT: {
        uint32_t h;
        if (!rd.u32(h)) { rc_only(-1); return; }
        int32_t rc = type == MQTTD_DISCONNECT
            ? t.mqtt_disconnect((void*)&t, h)
            : t.mqtt_abort((void*)&t, h);
        rc_only(rc);
        return;
    }
    case MQTTD_STATUS: {
        uint32_t h;
        if (!rd.u32(h)) { rc_only(-1); return; }
        TplcMqttStatus st{};
        int32_t rc = t.mqtt_status((void*)&t, h, &st);
        tx.i32(rc);
        tx.raw(&st, sizeof(st));
        tx.finish();
        return;
    }
    case MQTTD_PUBLISH:
    case MQTTD_PUBLISH5: {
        uint32_t h, qos, retain;
        std::string topic, payload;
        if (!rd.u32(h) || !rd.u32(qos) || !rd.u32(retain) ||
            !rd.str(topic) || !rd.str(payload)) {
            rc_only(-1);
            return;
        }
        int32_t rc;
        if (type == MQTTD_PUBLISH5) {
            uint32_t pf, mes;
            std::string ctype, rtopic, corr, uprops;
            if (!rd.u32(pf) || !rd.u32(mes) || !rd.str(ctype) ||
                !rd.str(rtopic) || !rd.str(corr) || !rd.str(uprops)) {
                rc_only(-1);
                return;
            }
            TplcMqtt5PubProps props{};
            props.payload_format = pf;
            props.message_expiry_s = mes;
            props.content_type = ctype.empty() ? nullptr : ctype.c_str();
            props.response_topic = rtopic.empty() ? nullptr : rtopic.c_str();
            props.correlation_data = corr.empty() ? nullptr : (const uint8_t*)corr.data();
            props.correlation_len = (uint32_t)corr.size();
            props.user_properties = uprops.empty() ? nullptr : uprops.c_str();
            rc = t.mqtt_publish5((void*)&t, h, topic.c_str(),
                                 (const uint8_t*)payload.data(),
                                 (uint32_t)payload.size(), qos, retain, &props);
        } else {
            rc = t.mqtt_publish((void*)&t, h, topic.c_str(),
                                (const uint8_t*)payload.data(),
                                (uint32_t)payload.size(), qos, retain);
        }
        rc_only(rc);
        return;
    }
    case MQTTD_SUBSCRIBE:
    case MQTTD_SUBSCRIBE5: {
        uint32_t h, qos;
        std::string filter;
        if (!rd.u32(h) || !rd.u32(qos) || !rd.str(filter)) {
            rc_only(-1);
            return;
        }
        int32_t rc;
        if (type == MQTTD_SUBSCRIBE5) {
            uint32_t nl, rap, rh, sid;
            std::string uprops;
            if (!rd.u32(nl) || !rd.u32(rap) || !rd.u32(rh) ||
                !rd.u32(sid) || !rd.str(uprops)) {
                rc_only(-1);
                return;
            }
            TplcMqtt5SubProps props{};
            props.no_local = nl;
            props.retain_as_published = rap;
            props.retain_handling = rh;
            props.subscription_id = sid;
            props.user_properties = uprops.empty() ? nullptr : uprops.c_str();
            rc = t.mqtt_subscribe5((void*)&t, h, filter.c_str(), qos, &props);
        } else {
            rc = t.mqtt_subscribe((void*)&t, h, filter.c_str(), qos);
        }
        rc_only(rc);
        return;
    }
    case MQTTD_UNSUBSCRIBE: {
        uint32_t h;
        std::string filter;
        if (!rd.u32(h) || !rd.str(filter)) { rc_only(-1); return; }
        rc_only(t.mqtt_unsubscribe((void*)&t, h, filter.c_str()));
        return;
    }
    case MQTTD_RECEIVE:
    case MQTTD_RECEIVE5: {
        uint32_t h, tcap, pcap;
        if (!rd.u32(h) || !rd.u32(tcap) || !rd.u32(pcap)) {
            rc_only(-1);
            return;
        }
        std::vector<char> tbuf(tcap ? tcap : 1);
        std::vector<uint8_t> pbuf(pcap ? pcap : 1);
        if (type == MQTTD_RECEIVE) {
            TplcMqttRx rx{};
            rx.topic_cap = tcap;
            rx.payload_cap = pcap;
            rx.topic = tbuf.data();
            rx.payload = pbuf.data();
            int32_t rc = t.mqtt_receive((void*)&t, h, &rx);
            tx.i32(rc);
            if (rc == 0) {
                tx.u32(rx.qos);
                tx.u32(rx.message_id);
                tx.u32(rx.retained);
                tx.str(tbuf.data(), rx.topic_len);
                tx.str(pbuf.data(), rx.payload_len);
            }
            tx.finish();
        } else {
            TplcMqttRx5 rx{};
            rx.base.topic_cap = tcap;
            rx.base.payload_cap = pcap;
            rx.base.topic = tbuf.data();
            rx.base.payload = pbuf.data();
            int32_t rc = t.mqtt_receive5((void*)&t, h, &rx);
            tx.i32(rc);
            if (rc == 0) {
                tx.u32(rx.base.qos);
                tx.u32(rx.base.message_id);
                tx.u32(rx.base.retained);
                tx.str(tbuf.data(), rx.base.topic_len);
                tx.str(pbuf.data(), rx.base.payload_len);
                tx.u32(rx.payload_format);
                tx.u32(rx.message_expiry_s);
                tx.u32(rx.subscription_id);
                tx.strz(rx.content_type);
                tx.strz(rx.response_topic);
                tx.strz(rx.user_properties);
                tx.str(rx.correlation_data, rx.correlation_len);
            }
            tx.finish();
        }
        return;
    }
    case MQTTD_IS_CONNECTED: {
        uint32_t h;
        if (!rd.u32(h)) { rc_only(-1); return; }
        rc_only(t.mqtt_is_connected((void*)&t, h));
        return;
    }
    case MQTTD_BACKOFF: {
        uint32_t h, mn, mx, en;
        if (!rd.u32(h) || !rd.u32(mn) || !rd.u32(mx) || !rd.u32(en)) {
            rc_only(-1);
            return;
        }
        rc_only(t.mqtt_backoff((void*)&t, h, mn, mx, en));
        return;
    }
    case MQTTD_JOURNAL: {
        uint32_t h, idx;
        if (!rd.u32(h) || !rd.u32(idx)) { rc_only(-1); return; }
        TplcMqttJournalEntry e{};
        int32_t rc = t.mqtt_journal((void*)&t, h, idx, &e);
        tx.i32(rc);
        /* mqtt_journal returns the retained count, not an OK code —
           the entry is only valid when idx < count */
        if (rc > 0 && idx < uint32_t(rc)) tx.raw(&e, sizeof(e));
        tx.finish();
        return;
    }
    case MQTTD_INFO: {
        uint32_t h;
        if (!rd.u32(h)) { rc_only(-1); return; }
        TplcMqttConnInfo ci{};
        int32_t rc = t.mqtt_info((void*)&t, h, &ci);
        tx.i32(rc);
        if (rc == 0) tx.raw(&ci, sizeof(ci));
        tx.finish();
        return;
    }
    default:
        rc_only(-97);
        return;
    }
}

} // namespace

int tplcMqttdEngineMain(int control_fd) {
    int fd = control_fd;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

    tplc::MqttService svc;
    if (!svc.active()) {
        fprintf(stderr, "tplc-mqttd: built without libpaho — inert\n");
        return 3;
    }

    /* greet */
    {
        Tx hi;
        hi.begin(MQTTD_HELLO_ACK, 0);
        hi.u32(MQTTD_PROTO_VERSION);
        hi.finish();
        if (!flush(fd, hi.q)) return 4;
    }

    std::vector<uint8_t> rxb;
    std::vector<uint8_t> txpending;
    for (;;) {
        struct pollfd pfd{fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (pfd.revents & POLLIN) {
            uint8_t buf[16384];
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n == 0) break; /* parent gone */
            if (n < 0 && errno != EAGAIN) break;
            if (n > 0) rxb.insert(rxb.end(), buf, buf + n);
        }
        /* process complete frames */
        size_t off = 0;
        Tx tx;
        while (rxb.size() - off >= MQTTD_HDR_LEN) {
            uint16_t type;
            uint32_t id, len;
            memcpy(&type, rxb.data() + off, 2);
            memcpy(&id, rxb.data() + off + 4, 4);
            memcpy(&len, rxb.data() + off + 8, 4);
            if (len > MQTTD_MAX_FRAME) {
                fprintf(stderr, "tplc-mqttd: oversize frame — exit\n");
                return 5;
            }
            if (rxb.size() - off < MQTTD_HDR_LEN + len) break;
            serve(svc, type, id, rxb.data() + off + MQTTD_HDR_LEN, len, tx);
            off += MQTTD_HDR_LEN + len;
        }
        if (off) rxb.erase(rxb.begin(), rxb.begin() + off);
        if (!tx.q.empty()) {
            txpending.insert(txpending.end(), tx.q.begin(), tx.q.end());
        }
        if (!txpending.empty() && !flush(fd, txpending)) break;
    }
    return 0;
}

#ifndef TPLC_MQTTD_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: tplc-mqttd <control-fd>\n");
        return 2;
    }
    return tplcMqttdEngineMain(atoi(argv[1]));
}
#endif
