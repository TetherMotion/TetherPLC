/* BacnetService.cpp — BACnet/IP (ASHRAE 135) client service.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/BacnetService.hpp>
#include "tether/automation/bacnet/BacnetIp.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tplc {

namespace {
namespace bac = tether::automation::bacnet;
using bac::BVLL_TYPE;
using bac::BVLL_UCAST;
using bac::BVLL_BCAST;
using bac::NPDU_VER;
using bac::NPDU_CTRL_REPLY;
using bac::APDU_CONF_REQ;
using bac::APDU_UNCONF_REQ;
using bac::SVC_I_AM;
using bac::SVC_I_HAVE;
using bac::SVC_COV_NOTIFY;
using bac::SVC_COV_NOTIFY_CONF;
using bac::SVC_SUBSCRIBE_COV;
using bac::SVC_WHO_IS;
using bac::SVC_WHO_HAS;
using bac::SVC_READ_PROP;
using bac::SVC_WRITE_PROP;
using bac::TAG_NULL;
using bac::TAG_BOOL;
using bac::TAG_UNSIGNED;
using bac::TAG_INTEGER;
using bac::TAG_REAL;
using bac::TAG_DOUBLE;
using bac::TAG_OCTET;
using bac::TAG_CHAR;
using bac::TAG_ENUM;
using bac::TAG_OBJID;
using bac::rd16;
using bac::rd32;
constexpr uint32_t OBJ_DEV_MAX = bac::OBJ_INST_MAX;
constexpr uint64_t NS_PER_MS = 1000000ull;
constexpr size_t RX_CAP = 4096;
/* Confirmed-Request octet 2: max-segments-accepted=8 (enc 3),
   max-APDU-length-accepted=1476 (enc 5) — advertises that we
   accept segmented Complex-ACK responses */
constexpr uint8_t APDU_MAXSEG_MAXRESP = 0x35;
/* segmentation receive parameters (ASHRAE 135 20.1.3) */
constexpr uint8_t SEG_WIN_OURS = 8;   /* proposed window size */
constexpr uint32_t SEG_MAX_COUNT = 8; /* = advertised max-segments */
/* confirmed service choices not (yet) in BacnetIp.hpp */
constexpr uint8_t SVC_READ_MULTIPLE = 14;
constexpr uint8_t SVC_ACK_ALARM = 0;
constexpr uint8_t SVC_GET_ALARM_SUMMARY = 3;
constexpr uint8_t SVC_GET_EVENT_INFO = 29;
/* listener-side event notifications: unconfirmed svc 3 /
   confirmed svc 2 (separate numbering space per APDU type) */
constexpr uint8_t SVC_EVENT_NOTIFY = 3;
constexpr uint8_t SVC_EVENT_NOTIFY_CONF = 2;
/* BVLL function codes beyond UCAST/BCAST (ASHRAE 135 J.4):
   Result acknowledges BBMD table ops; Forwarded-NPDU carries an
   NPDU from a foreign device via its BBMD; Register-FD is the
   foreign-device registration itself */
constexpr uint8_t BVLL_RESULT = 0x00;
constexpr uint8_t BVLL_FWD_NPDU = 0x04;
constexpr uint8_t BVLL_REG_FD = 0x05;
constexpr uint8_t BVLL_READ_FDT = 0x06;
constexpr uint8_t BVLL_FDT_ACK = 0x07;
constexpr uint8_t BVLL_DEL_FDT = 0x08;
constexpr uint8_t BVLL_DIST_BCAST = 0x09;
constexpr uint8_t BVLL_WRITE_BDT = 0x01;
constexpr uint8_t BVLL_READ_BDT = 0x02;
constexpr uint8_t BVLL_BDT_ACK = 0x03;
/* BVLC-Result codes (ASHRAE 135 J.2.1.1): 0x0000 = successful
   completion; the rest are per-function NAKs — 0x0030 is the
   Register-Foreign-Device NAK, NOT an acknowledgment */
constexpr uint16_t BVLL_RES_OK = 0x0000;
constexpr uint16_t BVLL_RES_FD_NAK = 0x0030;
constexpr uint16_t BVLL_RES_DEL_NAK = 0x0050;
constexpr uint16_t BVLL_RES_DBTN_NAK = 0x0060;
constexpr uint16_t BVLL_RES_WBDT_NAK = 0x0010;
constexpr uint64_t NS_PER_SEC = 1000000000ull;
constexpr uint32_t BBMD_MAX_FD = 16;
constexpr uint32_t BBMD_MAX_BDT = 16;
constexpr uint64_t BBMD_FD_GRACE_NS = 30ull * NS_PER_SEC;
constexpr uint64_t FD_RETRY_NS = 5ull * NS_PER_SEC;   /* resends   */
using Cur = bac::TagCursor;
inline size_t put_tag(uint8_t* b, bool ctx, uint32_t num, const uint8_t* d, size_t len) {
    return bac::putTag(b, ctx, num, d, len);
}
inline size_t put_ctag_u32(uint8_t* b, uint32_t num, uint32_t v) {
    return bac::putCtagU32(b, num, v);
}
inline uint32_t u32_from_min_be(const uint8_t* d, uint32_t len) {
    return bac::u32FromMinBe(d, len);
}
inline uint32_t objid_bytes(uint32_t type, uint32_t inst) {
    return bac::objidBytes(type, inst);
}

/* Segment-ACK (APDU type 4): positive [0x40] or negative/NAK
   [0x42] acknowledgement of a segmented APDU; seq = last
   in-order sequence number received, win = our window size */
static void sendSegAck(int fd, const struct sockaddr_in& to,
                       uint8_t invoke, uint8_t seq, uint8_t win,
                       bool nak) {
    uint8_t pkt[32];
    size_t m = 0;
    pkt[m++] = BVLL_TYPE;
    pkt[m++] = BVLL_UCAST;
    size_t loff = m;
    m += 2;
    pkt[m++] = NPDU_VER;
    pkt[m++] = 0x00;
    pkt[m++] = uint8_t(nak ? 0x42 : 0x40);
    pkt[m++] = invoke;
    pkt[m++] = seq;
    pkt[m++] = win;
    uint16_t L = uint16_t(m);
    pkt[loff] = uint8_t(L >> 8);
    pkt[loff + 1] = uint8_t(L);
    sendto(fd, pkt, m, MSG_DONTWAIT,
           reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

/* dotted-quad -> in_addr; "" and "broadcast"/"255.255.255.255"
   all map to the limited-broadcast address */
static bool parse_v4(const char* host, struct in_addr* out) {
    if (!host || !*host || strcmp(host, "broadcast") == 0 ||
        strcmp(host, "255.255.255.255") == 0) {
        out->s_addr = htonl(INADDR_BROADCAST);
        return true;
    }
    unsigned a, b, c, d;
    char tail;
    if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 ||
        a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    uint32_t v = (a << 24) | (b << 16) | (c << 8) | d;
    out->s_addr = htonl(v);
    return true;
}
} /* namespace */

BacnetService* BacnetService::self(void* p) {
    return static_cast<BacnetService*>(p);
}

BacnetService::BacnetService(ClockFn clock, void* clock_ctx)
    : clock_(clock), clock_ctx_(clock_ctx) {
    svc_.struct_size = sizeof(TplcBacnetService);
    svc_.abi_version = TPLC_BACNET_ABI_VERSION;
    svc_.host = this;
    svc_.bac_begin = [](void* s, const TplcBacnetReq* r,
                        TplcBacnetHandle* o) {
        return self(s)->begin(s, r, o);
    };
    svc_.bac_poll = [](void* s, TplcBacnetHandle h,
                       TplcBacnetRespInfo* i, uint8_t* v,
                       uint32_t vc, uint32_t* ids, uint8_t* ips,
                       uint32_t dc) {
        return self(s)->poll(s, h, i, v, vc, ids, ips, dc);
    };
    svc_.bac_abort = [](void* s, TplcBacnetHandle h) {
        return self(s)->abort(s, h);
    };
    svc_.bac_listen = [](void* s, uint16_t p, uint32_t* o) {
        return self(s)->listen(s, p, o);
    };
    svc_.bac_unlisten = [](void* s, uint32_t lh) {
        return self(s)->unlisten(s, lh);
    };
    svc_.bac_cov_subscribe = [](void* s, uint32_t lh,
                                const TplcBacnetReq* r, uint32_t t,
                                uint32_t* o) {
        return self(s)->covSubscribe(s, lh, r, t, o);
    };
    svc_.bac_cov_sub_poll = [](void* s, uint32_t lh, uint32_t sub,
                               TplcBacnetRespInfo* i) {
        return self(s)->covSubPoll(s, lh, sub, i);
    };
    svc_.bac_cov_poll = [](void* s, uint32_t lh,
                           TplcBacnetCovMsg* m) {
        return self(s)->covPoll(s, lh, m);
    };
    svc_.bac_who_has = [](void* s, uint32_t lh,
                          const TplcBacnetPeer* p, const uint8_t* n,
                          uint32_t nl, uint32_t lo, uint32_t hi) {
        return self(s)->whoHas(s, lh, p, n, nl, lo, hi);
    };
    svc_.bac_rpm_begin = [](void* s, const TplcBacnetRpmReq* r,
                            TplcBacnetHandle* o) {
        return self(s)->rpmBegin(s, r, o);
    };
    svc_.bac_rpm_poll = [](void* s, TplcBacnetHandle h,
                           TplcBacnetRpmMsg* m) {
        return self(s)->rpmPoll(s, h, m);
    };
    svc_.bac_evt_begin = [](void* s, const TplcBacnetEvtReq* r,
                            TplcBacnetHandle* o) {
        return self(s)->evtBegin(s, r, o);
    };
    svc_.bac_evt_poll = [](void* s, TplcBacnetHandle h,
                           TplcBacnetEvtMsg* m) {
        return self(s)->evtPoll(s, h, m);
    };
    svc_.bac_event_poll = [](void* s, uint32_t lh,
                             TplcBacnetEventMsg* m) {
        return self(s)->eventPoll(s, lh, m);
    };
    svc_.bac_fd_register = [](void* s, uint32_t lh,
                              const TplcBacnetPeer* bbmd,
                              uint32_t ttl) {
        return self(s)->fdRegister(s, lh, bbmd, ttl);
    };
    svc_.bac_fd_poll = [](void* s, uint32_t lh,
                          TplcBacnetFdMsg* m) {
        return self(s)->fdPoll(s, lh, m);
    };
    svc_.bac_bbmd_enable = [](void* s, uint32_t lh, uint32_t en) {
        return self(s)->bbmdEnable(s, lh, en);
    };
    svc_.bac_bbmd_poll = [](void* s, uint32_t lh,
                            TplcBacnetBbmdMsg* m) {
        return self(s)->bbmdPoll(s, lh, m);
    };
}

/* ---- request encoding ---- */

bool BacnetService::encode(Txn& t) {
    const TplcBacnetReq& r = t.req;
    uint8_t* b = t.pkt;
    size_t cap = sizeof(t.pkt);
    size_t n = 0;

    /* BVLC header (patched length at the end) */
    if (n + 4 > cap) return false;
    b[n++] = BVLL_TYPE;
    struct in_addr da{};
    if (!parse_v4(r.peer.host, &da)) return false;
    const bool bcast = da.s_addr == htonl(INADDR_BROADCAST);
    b[n++] = bcast ? BVLL_BCAST : BVLL_UCAST;
    size_t len_off = n;
    n += 2;

    /* NPDU: version 1, control = expecting-reply for confirmed */
    const bool confirmed = r.func != TPLC_BACNET_F_WHO_IS;
    if (n + 2 > cap) return false;
    b[n++] = NPDU_VER;
    b[n++] = confirmed ? NPDU_CTRL_REPLY : 0x00;

    /* APDU */
    if (r.func == TPLC_BACNET_F_WHO_IS) {
        /* unconfirmed request: type 1, service 8, optional range */
        if (n + 2 > cap) return false;
        b[n++] = APDU_UNCONF_REQ;
        b[n++] = SVC_WHO_IS;
        if (r.flags & TPLC_BACNET_F_HAS_RANGE) {
            n += put_ctag_u32(b + n, 0, r.aux0);
            n += put_ctag_u32(b + n, 1, r.aux1);
        }
    } else {
        uint8_t svc =
            r.func == TPLC_BACNET_F_READ_PROP ? SVC_READ_PROP
                                              : SVC_WRITE_PROP;
        /* confirmed request: type 0, maxSeg=8/maxResp=1476,
           invoke id, service, context-tagged params */
        if (n + 4 > cap) return false;
        b[n++] = APDU_CONF_REQ;
        b[n++] = APDU_MAXSEG_MAXRESP;
        b[n++] = uint8_t(t.invoke_id & 0xFF);
        b[n++] = svc;
        /* ctx0 objectIdentifier: 4-byte (type<<22)|instance */
        uint32_t oid = objid_bytes(r.obj_type, r.obj_inst);
        uint8_t ob[4] = {uint8_t(oid >> 24), uint8_t(oid >> 16),
                         uint8_t(oid >> 8), uint8_t(oid)};
        n += put_tag(b + n, true, 0, ob, 4);
        /* ctx1 propertyIdentifier: minimal unsigned */
        n += put_ctag_u32(b + n, 1, r.prop_id);
        /* ctx2 propertyArrayIndex (optional) */
        if (r.flags & TPLC_BACNET_F_HAS_IDX)
            n += put_ctag_u32(b + n, 2, r.prop_idx);
        if (r.func == TPLC_BACNET_F_WRITE_PROP) {
            /* ctx3 Any: application-tagged value, payload verbatim */
            if (r.val_type > TAG_OBJID || r.val_type == 8 ||
                r.val_type == 10 || r.val_type == 11 ||
                r.val_type == 13 || r.val_type == 14 ||
                r.val_type == 15)
                return false;
            n += put_tag(b + n, false, r.val_type, r.val, r.val_len);
            /* ctx4 priority (optional integer, minimal BE) */
            if (r.flags & TPLC_BACNET_F_HAS_PRIO)
                n += put_ctag_u32(b + n, 4, r.aux0);
        }
    }

    if (n > cap) return false;
    t.pkt_len = uint32_t(n);
    /* patch BVLC length (includes the 4-byte header) */
    uint16_t L = uint16_t(n);
    t.pkt[len_off] = uint8_t(L >> 8);
    t.pkt[len_off + 1] = uint8_t(L);
    return true;
}

/* ReadPropertyMultiple request (confirmed svc 14): the params are
   the concatenated ReadAccessSpecification blocks — per spec
   ctx0 objectIdentifier, ctx1 open listOfPropertyReferences {
   ctx0 propertyIdentifier, [ctx1 arrayIndex] } ctx1 close.
   Verified against bacpypes3 apdu/basetypes encodings. */
bool BacnetService::encodeRpm(Txn& t, const TplcBacnetRpmReq& req) {
    uint8_t* b = t.pkt;
    size_t cap = sizeof(t.pkt);
    size_t n = 0;

    if (n + 4 > cap) return false;
    b[n++] = BVLL_TYPE;
    struct in_addr da{};
    if (!parse_v4(req.peer.host, &da)) return false;
    const bool bcast = da.s_addr == htonl(INADDR_BROADCAST);
    b[n++] = bcast ? BVLL_BCAST : BVLL_UCAST;
    size_t len_off = n;
    n += 2;
    b[n++] = NPDU_VER;
    b[n++] = NPDU_CTRL_REPLY;

    if (n + 4 > cap) return false;
    b[n++] = APDU_CONF_REQ;
    b[n++] = APDU_MAXSEG_MAXRESP;
    b[n++] = uint8_t(t.invoke_id & 0xFF);
    b[n++] = SVC_READ_MULTIPLE;
    for (uint32_t s = 0; s < req.n_specs &&
                    s < TPLC_BACNET_RPM_MAX_SPECS; s++) {
        const TplcBacnetRpmSpec& sp = req.specs[s];
        uint32_t oid = objid_bytes(sp.obj_type, sp.obj_inst);
        uint8_t ob[4] = {uint8_t(oid >> 24), uint8_t(oid >> 16),
                         uint8_t(oid >> 8), uint8_t(oid)};
        n += put_tag(b + n, true, 0, ob, 4);
        if (n + 2 > cap) return false;
        b[n++] = 0x1E;              /* ctx1 open: prop refs list */
        n += put_ctag_u32(b + n, 0, sp.prop_id);
        if (sp.flags & TPLC_BACNET_RPM_F_HAS_IDX)
            n += put_ctag_u32(b + n, 1, sp.prop_idx);
        if (n + 1 > cap) return false;
        b[n++] = 0x1F;              /* ctx1 close */
    }
    if (n > cap) return false;
    t.pkt_len = uint32_t(n);
    uint16_t L = uint16_t(n);
    t.pkt[len_off] = uint8_t(L >> 8);
    t.pkt[len_off + 1] = uint8_t(L);
    return true;
}

/* event/alarm query request (confirmed svc 0/3/29).  Param layouts
   verified against bacpypes3 apdu/basetypes:
     GetAlarmSummary (3): no parameters;
     GetEventInformation (29): optional ctx0
       lastReceivedObjectIdentifier;
     AcknowledgeAlarm (0): ctx0 acknowledgingProcessIdentifier,
       ctx1 eventObjectIdentifier, ctx2 eventStateAcknowledged,
       ctx3 timestamp (TimeStamp choice 'time' = open ctx3 {
       ctx0 Time } close), ctx4 acknowledgmentSource
       characterString, ctx5 timeOfAcknowledgment (same TimeStamp
       shape). */
bool BacnetService::encodeEvt(Txn& t, const TplcBacnetEvtReq& req) {
    uint8_t* b = t.pkt;
    size_t cap = sizeof(t.pkt);
    size_t n = 0;

    if (n + 4 > cap) return false;
    b[n++] = BVLL_TYPE;
    struct in_addr da{};
    if (!parse_v4(req.peer.host, &da)) return false;
    const bool bcast = da.s_addr == htonl(INADDR_BROADCAST);
    b[n++] = bcast ? BVLL_BCAST : BVLL_UCAST;
    size_t len_off = n;
    n += 2;
    b[n++] = NPDU_VER;
    b[n++] = NPDU_CTRL_REPLY;

    uint8_t svc =
        req.service == TPLC_BACNET_EVT_GET_ALARM_SUMMARY
            ? SVC_GET_ALARM_SUMMARY
        : req.service == TPLC_BACNET_EVT_GET_EVENT_INFO
            ? SVC_GET_EVENT_INFO
        : req.service == TPLC_BACNET_EVT_ACK_ALARM
            ? SVC_ACK_ALARM
            : 0xFF;
    if (svc == 0xFF || n + 4 > cap) return false;
    b[n++] = APDU_CONF_REQ;
    b[n++] = APDU_MAXSEG_MAXRESP;
    b[n++] = uint8_t(t.invoke_id & 0xFF);
    b[n++] = svc;

    if (req.service == TPLC_BACNET_EVT_GET_EVENT_INFO &&
        (req.flags & TPLC_BACNET_EVT_F_HAS_CURSOR)) {
        uint32_t oid = objid_bytes(req.cur_type, req.cur_inst);
        uint8_t ob[4] = {uint8_t(oid >> 24), uint8_t(oid >> 16),
                         uint8_t(oid >> 8), uint8_t(oid)};
        n += put_tag(b + n, true, 0, ob, 4);
    } else if (req.service == TPLC_BACNET_EVT_ACK_ALARM) {
        n += put_ctag_u32(b + n, 0, req.proc_id);
        uint32_t oid = objid_bytes(req.obj_type, req.obj_inst);
        uint8_t ob[4] = {uint8_t(oid >> 24), uint8_t(oid >> 16),
                         uint8_t(oid >> 8), uint8_t(oid)};
        n += put_tag(b + n, true, 1, ob, 4);
        n += put_ctag_u32(b + n, 2, req.event_state);
        /* ctx3/ctx5 TimeStamp 'time' choice: open ctx, ctx0 Time
           (hh mm ss centiseconds), close ctx */
        uint8_t tb[4] = {uint8_t(req.tod >> 24),
                         uint8_t(req.tod >> 16),
                         uint8_t(req.tod >> 8),
                         uint8_t(req.tod)};
        if (n + 8 > cap) return false;
        b[n++] = 0x3E;                  /* ctx3 open */
        n += put_tag(b + n, true, 0, tb, 4);
        b[n++] = 0x3F;                  /* ctx3 close */
        uint32_t sl = req.src_len > 31 ? 31 : req.src_len;
        uint8_t cs[33];
        cs[0] = 0;                      /* ANSI characterString */
        memcpy(cs + 1, req.source, sl);
        n += put_tag(b + n, true, 4, cs, sl + 1);
        if (n + 8 > cap) return false;
        b[n++] = 0x5E;                  /* ctx5 open */
        n += put_tag(b + n, true, 0, tb, 4);
        b[n++] = 0x5F;                  /* ctx5 close */
    }
    if (n > cap) return false;
    t.pkt_len = uint32_t(n);
    uint16_t L = uint16_t(n);
    t.pkt[len_off] = uint8_t(L >> 8);
    t.pkt[len_off + 1] = uint8_t(L);
    return true;
}

int32_t BacnetService::begin(void*, const TplcBacnetReq* req,
                             TplcBacnetHandle* out) {
    if (!req || !out) return TPLC_BACNET_E_PARAM;
    if (req->func < TPLC_BACNET_F_WHO_IS ||
        req->func > TPLC_BACNET_F_WRITE_PROP)
        return TPLC_BACNET_E_PARAM;
    if (req->func != TPLC_BACNET_F_WHO_IS) {
        if (req->obj_inst > OBJ_DEV_MAX || req->obj_type > 1023)
            return TPLC_BACNET_E_RANGE;
    }
    if (req->func == TPLC_BACNET_F_WRITE_PROP) {
        if (req->val_len > TPLC_BACNET_MAX_VAL ||
            req->val_type > TAG_OBJID)
            return TPLC_BACNET_E_RANGE;
        if (req->val_len == 0 && req->val_type != TAG_NULL)
            return TPLC_BACNET_E_PARAM;
    }
    if (req->func == TPLC_BACNET_F_WHO_IS &&
        !(req->flags & TPLC_BACNET_F_HAS_RANGE)) {
        /* bare Who-Is: no object fields needed */
    }

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return TPLC_BACNET_E_IO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    sockaddr_in la{};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = 0;
    if (bind(fd, reinterpret_cast<sockaddr*>(&la), sizeof(la)) < 0) {
        close(fd);
        return TPLC_BACNET_E_IO;
    }

    uint32_t h = next_handle_++;
    if (h == 0) h = next_handle_++;
    Txn t;
    t.fd = fd;
    t.req = *req;
    t.invoke_id = next_invoke_ = (next_invoke_ + 1) & 0xFF;
    if (t.invoke_id == 0) t.invoke_id = next_invoke_++;
    uint32_t to = req->timeout_ms ? req->timeout_ms : 1000;
    if (to > 60000) to = 60000;
    t.deadline_ns = clock_(clock_ctx_) + uint64_t(to) * NS_PER_MS;
    t.info.status = TPLC_BACNET_ST_PENDING;
    if (!encode(t)) {
        close(fd);
        txns_.erase(h);
        return TPLC_BACNET_E_PARAM;
    }
    txns_.emplace(h, std::move(t));
    Txn& tt = txns_[h];
    /* send immediately; nonblocking UDP rarely fails */
    struct in_addr da{};
    if (!parse_v4(req->peer.host, &da)) {
        txns_.erase(h);
        close(fd);
        return TPLC_BACNET_E_PARAM;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = da;
    dst.sin_port = htons(req->peer.port ? req->peer.port
                                        : TPLC_BACNET_PORT);
    ssize_t w = sendto(tt.fd, tt.pkt, tt.pkt_len, 0,
                       reinterpret_cast<sockaddr*>(&dst),
                       sizeof(dst));
    tt.sent = w == ssize_t(tt.pkt_len);
    /* a nonblocking sendto can still hit EAGAIN; poll retries once */
    *out = h;
    return TPLC_BACNET_OK;
}

/* ---- response decoding ---- */

void BacnetService::handleDatagram(Txn& t, const uint8_t* d,
                                   size_t n,
                                   const struct sockaddr_in& from) {
    TplcBacnetRespInfo& r = t.info;
    if (n < 4 || d[0] != BVLL_TYPE) return;
    uint8_t func = d[1];
    if (func != BVLL_UCAST && func != BVLL_BCAST) return;
    uint32_t blen = rd16(d + 2);
    if (blen < 4 || blen > n) return;

    /* NPDU at offset 4 */
    size_t i = 4;
    if (i + 2 > n) return;
    if (d[i] != NPDU_VER) return;
    uint8_t ctrl = d[i + 1];
    i += 2;
    if (ctrl & 0x20) { /* DNET/DLEN/DADR + hop */
        if (i + 2 > n) return;
        uint16_t dnet = rd16(d + i);
        (void)dnet;
        i += 2;
        if (i >= n) return;
        uint8_t dlen = d[i++];
        i += dlen;
        if (i >= n) return;
        i++; /* hop count */
    }
    if (ctrl & 0x08) { /* SNET/SLEN/SADR */
        if (i + 2 > n) return;
        i += 2;
        if (i >= n) return;
        uint8_t slen = d[i++];
        i += slen;
    }
    if (i >= n) return;

    /* APDU */
    uint8_t b0 = d[i++];
    uint8_t atype = b0 >> 4;
    r.apdu_type = atype;
    Cur c{d + i, n - i, 0};

    if (t.req.func == TPLC_BACNET_F_WHO_IS) {
        /* collect I-Am unconfirmed responses until deadline */
        if (atype != 1 || c.i >= c.n) return;
        if (c.p[c.i] != SVC_I_AM) return;
        c.i++;
        /* app-tagged params: objid, maxapdu, seg, vendor */
        uint32_t oid = 0, apdu = 0, seg = 0, vendor = 0;
        bool ctx;
        uint32_t num;
        const uint8_t* pd;
        uint32_t pl;
        int seen = 0;
        while (c.tag(&ctx, &num, &pd, &pl) && !ctx) {
            if (num == TAG_OBJID && pl == 4) {
                oid = rd32(pd);
            } else if (num == TAG_UNSIGNED) {
                uint32_t v = u32_from_min_be(pd, pl);
                if (seen == 1) apdu = v;
                else if (seen == 2) seg = v;
                else if (seen == 3) vendor = v;
            }
            seen++;
        }
        if (oid == 0 && seen == 0) return;
        if (t.dev_total < TPLC_BACNET_MAX_RESPONDERS) {
            uint32_t k = t.dev_total++;
            t.dev_id[k] = oid;
            memcpy(t.dev_ip[k], &from.sin_addr.s_addr, 4);
        }
        r.dev_count = t.dev_total;
        r.dev_vendor = vendor;
        r.dev_max_apdu = apdu;
        r.dev_seg = seg;
        r.service = SVC_I_AM;
        return;
    }

    /* confirmed services: match invoke id */
    /* APDU type is the high nibble of the first octet (0..15) */
    if (atype == 3 && (b0 & 0x08)) {
        /* segmented Complex-ACK: reassemble, then decode */
        handleSegment(t, b0, c.p, c.n, from);
        return;
    }
    if (atype == 2) { /* SimpleACK */
        if (c.i + 2 > c.n) return;
        uint8_t iid = c.p[c.i++];
        if (iid != t.invoke_id) return;
        r.service = c.p[c.i];
        r.val_type = 0;
        r.val_len = 0;
        finish(t, TPLC_BACNET_ST_OK);
        return;
    }
    if (atype == 3) { /* ComplexACK */
        if (t.rpm) decodeRpmAck(t, c.p, c.n);
        else if (t.evt) decodeEvtAck(t, c.p, c.n);
        else decodeComplexAck(t, c.p, c.n);
        return;
    }
    if (atype == 5 || atype == 6 || atype == 7) { /* Error/Reject/Abort */
        if (c.i >= c.n) return;
        uint8_t iid = c.p[c.i++];
        if (iid != t.invoke_id) return;
        r.service = c.i < c.n ? c.p[c.i] : 0;
        finish(t, TPLC_BACNET_ST_ERROR);
        return;
    }
    if (atype == 4) return;   /* Segment-ACK: we never segment requests */
    /* other APDU types — malformed or unrelated datagram */
    r.status = TPLC_BACNET_ST_BADRESP;
}

/* unsegmented Complex-ACK body: p = [invoke][service][params] */
void BacnetService::decodeComplexAck(Txn& t, const uint8_t* p,
                                     size_t n) {
    TplcBacnetRespInfo& r = t.info;
    Cur c{p, n, 0};
    if (c.i + 2 > c.n) return;
    uint8_t iid = c.p[c.i++];
    if (iid != t.invoke_id) return;
    r.service = c.p[c.i++];
    /* parse context params: 0=oid,1=propid,2=idx?,3=Any */
    bool ctx;
    uint32_t num;
    const uint8_t* pd;
    uint32_t pl;
    bool got_val = false;
    while (c.tag(&ctx, &num, &pd, &pl)) {
        if (!ctx) {
            /* Any value: first application tag is the value */
            if (!got_val) {
                r.val_type = num;
                t.val_total = pl;
                r.val_len = pl;
                uint32_t cp = pl > TPLC_BACNET_MAX_VAL
                                  ? TPLC_BACNET_MAX_VAL
                                  : pl;
                memcpy(t.val, pd, cp);
                got_val = true;
            }
            continue;
        }
        switch (num) {
        case 0:
            if (pl == 4) {
                uint32_t oid = rd32(pd);
                r.obj_type = oid >> 22;
                r.obj_inst = oid & OBJ_DEV_MAX;
            }
            break;
        case 1:
            r.prop_id = u32_from_min_be(pd, pl);
            break;
        case 2:
            break; /* array index echo */
        default:
            break;
        }
    }
    if (got_val || t.req.func == TPLC_BACNET_F_READ_PROP) {
        /* ReadProperty always carries a value; WriteProperty
           acks are Simple-ACK, so a complex ack here is a
           read-style response — accept it */
        finish(t, TPLC_BACNET_ST_OK);
    }
}

/* ReadPropertyMultiple Complex-ACK body: p = [invoke][service]
   [params].  Params are concatenated ReadAccessResult blocks —
   ctx0 objectIdentifier, ctx1 open listOfResults { per element:
   ctx2 propertyIdentifier, [ctx3 arrayIndex], then ctx4 open
   propertyValue | ctx5 open propertyAccessError } ctx1 close.
   Verified against bacpypes3 basetypes/apdu encodings. */
void BacnetService::decodeRpmAck(Txn& t, const uint8_t* p,
                                 size_t n) {
    TplcBacnetRespInfo& r = t.info;
    Cur c{p, n, 0};
    if (c.i + 2 > c.n) return;
    uint8_t iid = c.p[c.i++];
    if (iid != t.invoke_id) return;
    r.service = c.p[c.i++];

    TplcBacnetRpmResult cur{};
    bool have_cur = false;
    uint32_t cur_obj_type = 0, cur_obj_inst = 0;
    /* sec: 0 between result-objects, 1 in listOfResults,
       2 in propertyValue, 3 in propertyAccessError */
    uint8_t sec = 0;
    auto flush = [&]() {
        if (!have_cur) return;
        t.rpm_nres++;
        if (t.rpm_nres <= TPLC_BACNET_RPM_MAX_RESULTS)
            t.rpm_res[t.rpm_nres - 1] = cur;
        have_cur = false;
    };
    bool ctx;
    uint32_t num;
    const uint8_t* pd;
    uint32_t pl;
    uint8_t kind;
    while (c.tagx(&ctx, &num, &pd, &pl, &kind)) {
        if (kind == Cur::TAG_OPEN) {
            if (!ctx) continue;      /* constructed app value: skip */
            if (sec == 0 && num == 1) sec = 1;
            else if (sec == 1 && num == 4) sec = 2;
            else if (sec == 1 && num == 5) sec = 3;
            continue;
        }
        if (kind == Cur::TAG_CLOSE) {
            if (ctx && num == 4 && sec == 2) sec = 1;
            else if (ctx && num == 5 && sec == 3) {
                sec = 1;
                flush();
            } else if (ctx && num == 1 && sec == 1) sec = 0;
            continue;
        }
        if (!ctx) {
            /* application tag: the Any value inside ctx4, or the
               errorClass/errorCode enums inside ctx5 */
            if (sec == 2 && have_cur && cur.val_len == 0) {
                cur.val_type = num;
                uint32_t cp = pl > TPLC_BACNET_RPM_VAL_CAP
                                  ? TPLC_BACNET_RPM_VAL_CAP : pl;
                memcpy(cur.val, pd, cp);
                cur.val_len = cp;
            } else if (sec == 3 && have_cur) {
                uint32_t v = u32_from_min_be(pd, pl);
                if (cur.err_class == 0) cur.err_class = v;
                else cur.err_code = v;
            }
            continue;
        }
        /* context primitive tags */
        if (sec == 0 && num == 0 && pl == 4) {
            uint32_t oid = rd32(pd);
            cur_obj_type = oid >> 22;
            cur_obj_inst = oid & OBJ_DEV_MAX;
            continue;
        }
        if (sec == 1 && num == 2) {
            /* propertyIdentifier: start a new result element */
            flush();
            cur = TplcBacnetRpmResult{};
            cur.obj_type = cur_obj_type;
            cur.obj_inst = cur_obj_inst;
            cur.prop_id = u32_from_min_be(pd, pl);
            cur.prop_idx = 0xFFFFFFFFu;
            have_cur = true;
            continue;
        }
        if (sec == 1 && num == 3 && have_cur) {
            cur.prop_idx = u32_from_min_be(pd, pl);
        }
    }
    flush();
    finish(t, TPLC_BACNET_ST_OK);
}

/* pack a BACnet bitstring payload ([unused-count][data octets])
   into a u32, first data octet most significant; capped at 4
   octets (these fields are 3-bit transition masks) */
static uint32_t bitstr_pack(const uint8_t* d, uint32_t len) {
    if (len < 2) return 0;
    uint32_t nb = len - 1;
    if (nb > 4) nb = 4;
    uint32_t v = 0;
    for (uint32_t i = 0; i < nb; i++) v = (v << 8) | d[1 + i];
    return v;
}

/* event/alarm Complex-ACK bodies: p = [invoke][service][params].
   svc 3 (GetAlarmSummary): listOfAlarmSummaries is a bare
   SequenceOf — elements are flat application tags
   {app12 objectIdentifier, app9 alarmState, app8
   acknowledgedTransitions}, element boundary = app12.
   svc 29 (GetEventInformation): ctx0-open listOfEventSummaries of
   flat context-tagged summaries {ctx0 objid, ctx1 eventState,
   ctx2 acknowledgedTransitions, ctx3 eventTimestamps,
   ctx4 notifyType, ctx5 eventEnable, ctx6 eventPriorities},
   then ctx1 moreEvents.  Element boundary = ctx0 objectIdentifier.
   svc 0 (AcknowledgeAlarm) is answered by Simple-ACK, handled in
   handleDatagram — never reaches here. */
void BacnetService::decodeEvtAck(Txn& t, const uint8_t* p,
                                 size_t n) {
    TplcBacnetRespInfo& r = t.info;
    Cur c{p, n, 0};
    if (c.i + 2 > c.n) return;
    uint8_t iid = c.p[c.i++];
    if (iid != t.invoke_id) return;
    r.service = c.p[c.i++];

    TplcBacnetEvtSummary cur{};
    bool have_cur = false;
    auto fresh = [&]() {
        cur = TplcBacnetEvtSummary{};
        cur.notify_type = 0xFFFFFFFFu;
        cur.event_enable = 0xFFFFFFFFu;
        cur.timestamp = 0;
    };
    fresh();
    auto flush = [&]() {
        if (!have_cur) return;
        t.evt_nres++;
        if (t.evt_nres <= TPLC_BACNET_EVT_MAX_SUMMARIES)
            t.evt_res[t.evt_nres - 1] = cur;
        have_cur = false;
    };

    if (t.evt_svc == TPLC_BACNET_EVT_GET_ALARM_SUMMARY) {
        bool ctx;
        uint32_t num;
        const uint8_t* pd;
        uint32_t pl;
        while (c.tag(&ctx, &num, &pd, &pl)) {
            if (ctx) continue;
            if (num == TAG_OBJID && pl == 4) {
                flush();
                fresh();
                have_cur = true;
                uint32_t oid = rd32(pd);
                cur.obj_type = oid >> 22;
                cur.obj_inst = oid & OBJ_DEV_MAX;
            } else if (have_cur && num == TAG_ENUM) {
                cur.event_state = u32_from_min_be(pd, pl);
            } else if (have_cur && num == 8) {
                cur.acked = bitstr_pack(pd, pl);
            }
        }
        flush();
        finish(t, TPLC_BACNET_ST_OK);
        return;
    }

    /* svc 29: sec 0 = outside the list (moreEvents), 1 = inside
       listOfEventSummaries, 2 = inside eventTimestamps, 3 =
       inside eventPriorities; depth counts nested constructed
       tags (e.g. a 'datetime' TimeStamp choice) */
    uint8_t sec = 0;
    uint8_t depth = 0;
    bool ctx;
    uint32_t num;
    const uint8_t* pd;
    uint32_t pl;
    uint8_t kind;
    while (c.tagx(&ctx, &num, &pd, &pl, &kind)) {
        if (kind == Cur::TAG_OPEN) {
            if (sec == 0 && ctx && num == 0) sec = 1;
            else if (sec == 1 && ctx && num == 3) sec = 2;
            else if (sec == 1 && ctx && num == 6) sec = 3;
            else depth++;
            continue;
        }
        if (kind == Cur::TAG_CLOSE) {
            if (depth) { depth--; continue; }
            if (ctx && num == 6 && sec == 3) sec = 1;
            else if (ctx && num == 3 && sec == 2) sec = 1;
            else if (ctx && num == 0 && sec == 1) sec = 0;
            continue;
        }
        if (sec == 0) {
            if (ctx && num == 1 && pl >= 1)
                t.evt_more = pd[0] != 0 ? 1 : 0;
            continue;
        }
        if (sec == 2) {
            /* TimeStamp choice: ctx0 'time' (4-octet Time),
               ctx1 'sequenceNumber' (unsigned); 'datetime' is a
               constructed ctx2 skipped via depth */
            if (ctx && num == 0 && pl == 4) {
                cur.n_timestamps++;
                if (cur.n_timestamps == 1)
                    cur.timestamp = (uint32_t(pd[0]) << 24) |
                                    (uint32_t(pd[1]) << 16) |
                                    (uint32_t(pd[2]) << 8) |
                                    uint32_t(pd[3]);
            } else if (ctx && num == 1) {
                cur.n_timestamps++;
                if (cur.n_timestamps == 1)
                    cur.timestamp = u32_from_min_be(pd, pl);
            }
            continue;
        }
        if (sec == 3) {
            if (!ctx && num == TAG_UNSIGNED) {
                cur.n_priorities++;
                if (cur.n_priorities == 1)
                    cur.priority = u32_from_min_be(pd, pl);
            }
            continue;
        }
        /* sec == 1: flat context-tagged summary fields */
        if (!ctx) continue;      /* stray app tag: ignore */
        if (num == 0 && pl == 4) {
            flush();
            fresh();
            have_cur = true;
            uint32_t oid = rd32(pd);
            cur.obj_type = oid >> 22;
            cur.obj_inst = oid & OBJ_DEV_MAX;
        } else if (have_cur && num == 1) {
            cur.event_state = u32_from_min_be(pd, pl);
        } else if (have_cur && num == 2) {
            cur.acked = bitstr_pack(pd, pl);
        } else if (have_cur && num == 4) {
            cur.notify_type = u32_from_min_be(pd, pl);
        } else if (have_cur && num == 5) {
            cur.event_enable = bitstr_pack(pd, pl);
        }
    }
    flush();
    finish(t, TPLC_BACNET_ST_OK);
}

/* one segment of a segmented Complex-ACK:
   p = [invoke][seq][win][service][param chunk] */
void BacnetService::handleSegment(Txn& t, uint8_t b0,
                                  const uint8_t* p, size_t n,
                                  const struct sockaddr_in& from) {
    if (n < 4) return;
    uint8_t iid = p[0], seq = p[1], win = p[2], svc = p[3];
    if (iid != t.invoke_id) return;
    const bool mor = (b0 & 0x04) != 0;
    const uint8_t* chunk = p + 4;
    size_t clen = n - 4;

    if (!t.seg_active) {
        /* first segment must carry sequence 0 and a nonzero
           proposed window */
        if (seq != 0) return;
        if (win == 0) {
            finish(t, TPLC_BACNET_ST_BADRESP);
            return;
        }
        t.seg_active = true;
        t.seg_from = from;
        t.seg_len = 0;
        t.seg_next = 1;
        t.seg_count = 1;
        t.seg_svc = svc;
        t.seg_win = win < SEG_WIN_OURS ? win : SEG_WIN_OURS;
    } else {
        if (t.seg_from.sin_addr.s_addr != from.sin_addr.s_addr)
            return;
        if (seq == t.seg_next) {
            t.seg_next = uint8_t(t.seg_next + 1);
            t.seg_count++;
        } else if (seq == uint8_t(t.seg_next - 1)) {
            /* duplicate of the last in-order segment: re-ack */
            sendSegAck(t.fd, t.seg_from, iid, seq, t.seg_win,
                       false);
            return;
        } else {
            /* out of order: negative ack, keep waiting for the
               missing segment (the txn deadline bounds the wait) */
            sendSegAck(t.fd, t.seg_from, iid,
                       uint8_t(t.seg_next - 1), t.seg_win, true);
            return;
        }
    }
    if (t.seg_len + clen > sizeof(t.seg_buf) ||
        t.seg_count > SEG_MAX_COUNT) {
        t.seg_active = false;
        finish(t, TPLC_BACNET_ST_BADRESP);
        return;
    }
    memcpy(t.seg_buf + t.seg_len, chunk, clen);
    t.seg_len += uint32_t(clen);
    sendSegAck(t.fd, t.seg_from, iid, seq, t.seg_win, false);
    if (!mor) {
        /* final segment: rebuild [invoke][svc][params] and run
           the normal Complex-ACK decode */
        uint8_t apdu[2 + sizeof(t.seg_buf)];
        apdu[0] = iid;
        apdu[1] = t.seg_svc;
        memcpy(apdu + 2, t.seg_buf, t.seg_len);
        t.seg_active = false;
        if (t.rpm) decodeRpmAck(t, apdu, 2 + t.seg_len);
        else if (t.evt) decodeEvtAck(t, apdu, 2 + t.seg_len);
        else decodeComplexAck(t, apdu, 2 + t.seg_len);
    }
}

void BacnetService::drain(Txn& t) {
    uint8_t buf[RX_CAP];
    for (int k = 0; k < 32 && !t.finished; k++) {
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(t.fd, buf, sizeof(buf), MSG_DONTWAIT,
                             reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) break;
        handleDatagram(t, buf, size_t(n), from);
    }
}

/* shared per-poll transaction drive: retry a failed send once,
   drain datagrams, enforce the deadline */
void BacnetService::drive(Txn& t) {
    /* retry the send once if the first attempt hit EAGAIN */
    if (!t.sent) {
        struct in_addr da{};
        if (parse_v4(t.req.peer.host, &da)) {
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_addr = da;
            dst.sin_port = htons(t.req.peer.port
                                     ? t.req.peer.port
                                     : TPLC_BACNET_PORT);
            ssize_t w = sendto(t.fd, t.pkt, t.pkt_len,
                               MSG_DONTWAIT,
                               reinterpret_cast<sockaddr*>(&dst),
                               sizeof(dst));
            if (w == ssize_t(t.pkt_len)) t.sent = true;
        }
    }
    drain(t);
    if (t.finished) return;
    uint64_t now = clock_(clock_ctx_);
    if (now >= t.deadline_ns) {
        if (t.req.func == TPLC_BACNET_F_WHO_IS) {
            /* discovery window elapsed: report what we saw */
            t.info.status = t.dev_total
                                ? TPLC_BACNET_ST_OK
                                : TPLC_BACNET_ST_TIMEOUT;
        } else {
            t.info.status = TPLC_BACNET_ST_TIMEOUT;
        }
        t.finished = true;
    } else {
        t.info.status = TPLC_BACNET_ST_PENDING;
    }
}

void BacnetService::finish(Txn& t, int32_t status) {
    t.info.status = status;
    t.seg_active = false;
    t.finished = true;
}

int32_t BacnetService::poll(void*, TplcBacnetHandle h,
                            TplcBacnetRespInfo* info, uint8_t* val,
                            uint32_t val_cap, uint32_t* dev_ids,
                            uint8_t* dev_ips, uint32_t dev_cap) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_BACNET_E_STATE;
    Txn& t = it->second;
    if (!t.finished) drive(t);
    if (info) *info = t.info;
    if (val && val_cap) {
        uint32_t cp = t.val_total < val_cap ? t.val_total : val_cap;
        memcpy(val, t.val, cp);
    }
    if (dev_ids && dev_ips && dev_cap) {
        uint32_t cp = t.dev_total < dev_cap ? t.dev_total : dev_cap;
        for (uint32_t i = 0; i < cp; i++) {
            dev_ids[i] = t.dev_id[i];
            memcpy(dev_ips + i * 4, t.dev_ip[i], 4);
        }
    }
    if (t.finished) {
        /* terminal result delivered: release the transaction and
           its socket, matching the modbus poll-drop model */
        if (t.fd >= 0) close(t.fd);
        txns_.erase(it);
    }
    return TPLC_BACNET_OK;
}

int32_t BacnetService::abort(void*, TplcBacnetHandle h) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_BACNET_E_STATE;
    if (it->second.fd >= 0) close(it->second.fd);
    txns_.erase(it);
    return TPLC_BACNET_OK;
}

int32_t BacnetService::rpmBegin(void*, const TplcBacnetRpmReq* req,
                                TplcBacnetHandle* out) {
    if (!req || !out) return TPLC_BACNET_E_PARAM;
    if (req->n_specs == 0 || req->n_specs > TPLC_BACNET_RPM_MAX_SPECS)
        return TPLC_BACNET_E_RANGE;
    for (uint32_t s = 0; s < req->n_specs; s++) {
        const TplcBacnetRpmSpec& sp = req->specs[s];
        if (sp.obj_inst > OBJ_DEV_MAX || sp.obj_type > 1023)
            return TPLC_BACNET_E_RANGE;
    }

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return TPLC_BACNET_E_IO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    sockaddr_in la{};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = 0;
    if (bind(fd, reinterpret_cast<sockaddr*>(&la), sizeof(la)) < 0) {
        close(fd);
        return TPLC_BACNET_E_IO;
    }

    uint32_t h = next_handle_++;
    if (h == 0) h = next_handle_++;
    Txn t;
    t.fd = fd;
    t.rpm = true;
    t.req.peer = req->peer;
    t.req.func = TPLC_BACNET_F_READ_PROP; /* non-WHO_IS for drive() */
    t.invoke_id = next_invoke_ = (next_invoke_ + 1) & 0xFF;
    if (t.invoke_id == 0) t.invoke_id = next_invoke_++;
    uint32_t to = req->timeout_ms ? req->timeout_ms : 1000;
    if (to > 60000) to = 60000;
    t.deadline_ns = clock_(clock_ctx_) + uint64_t(to) * NS_PER_MS;
    t.info.status = TPLC_BACNET_ST_PENDING;
    if (!encodeRpm(t, *req)) {
        close(fd);
        txns_.erase(h);
        return TPLC_BACNET_E_PARAM;
    }
    txns_.emplace(h, std::move(t));
    Txn& tt = txns_[h];
    struct in_addr da{};
    if (!parse_v4(req->peer.host, &da)) {
        txns_.erase(h);
        close(fd);
        return TPLC_BACNET_E_PARAM;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = da;
    dst.sin_port = htons(req->peer.port ? req->peer.port
                                        : TPLC_BACNET_PORT);
    ssize_t w = sendto(tt.fd, tt.pkt, tt.pkt_len, 0,
                       reinterpret_cast<sockaddr*>(&dst),
                       sizeof(dst));
    tt.sent = w == ssize_t(tt.pkt_len);
    *out = h;
    return TPLC_BACNET_OK;
}

int32_t BacnetService::rpmPoll(void*, TplcBacnetHandle h,
                               TplcBacnetRpmMsg* msg) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_BACNET_E_STATE;
    Txn& t = it->second;
    if (!t.finished) drive(t);
    if (msg) {
        uint32_t ss = msg->struct_size;
        auto put32 = [&](size_t off, uint32_t v) {
            if (ss >= off + 4)
                memcpy(reinterpret_cast<uint8_t*>(msg) + off,
                       &v, 4);
        };
        put32(0, ss);                        /* echo struct_size */
        put32(4, uint32_t(t.info.status));
        put32(8, t.info.service);
        put32(12, t.info.apdu_type);
        put32(16, t.rpm_nres);
        /* results[] at offset 20, each 96 bytes; cap by
           struct_size like bac_cov_poll */
        uint32_t rc = ss >= 20 + TPLC_BACNET_RPM_MAX_RESULTS * 96
                          ? TPLC_BACNET_RPM_MAX_RESULTS
                          : (ss > 20 ? (ss - 20) / 96 : 0);
        uint32_t cp = t.rpm_nres < rc ? t.rpm_nres : rc;
        for (uint32_t i = 0; i < cp; i++) {
            memcpy(reinterpret_cast<uint8_t*>(msg) + 20 + i * 96,
                   &t.rpm_res[i], 96);
        }
    }
    if (t.finished) {
        if (t.fd >= 0) close(t.fd);
        txns_.erase(it);
    }
    return TPLC_BACNET_OK;
}

int32_t BacnetService::evtBegin(void*, const TplcBacnetEvtReq* req,
                                TplcBacnetHandle* out) {
    if (!req || !out) return TPLC_BACNET_E_PARAM;
    if (req->service != TPLC_BACNET_EVT_GET_ALARM_SUMMARY &&
        req->service != TPLC_BACNET_EVT_GET_EVENT_INFO &&
        req->service != TPLC_BACNET_EVT_ACK_ALARM)
        return TPLC_BACNET_E_PARAM;
    if (req->service == TPLC_BACNET_EVT_ACK_ALARM &&
        (req->obj_inst > OBJ_DEV_MAX || req->obj_type > 1023))
        return TPLC_BACNET_E_RANGE;
    if (req->service == TPLC_BACNET_EVT_GET_EVENT_INFO &&
        (req->flags & TPLC_BACNET_EVT_F_HAS_CURSOR) &&
        (req->cur_inst > OBJ_DEV_MAX || req->cur_type > 1023))
        return TPLC_BACNET_E_RANGE;

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return TPLC_BACNET_E_IO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    sockaddr_in la{};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = 0;
    if (bind(fd, reinterpret_cast<sockaddr*>(&la), sizeof(la)) < 0) {
        close(fd);
        return TPLC_BACNET_E_IO;
    }

    uint32_t h = next_handle_++;
    if (h == 0) h = next_handle_++;
    Txn t;
    t.fd = fd;
    t.evt = true;
    t.evt_svc = req->service;
    t.req.peer = req->peer;
    t.req.func = TPLC_BACNET_F_READ_PROP; /* non-WHO_IS for drive() */
    t.invoke_id = next_invoke_ = (next_invoke_ + 1) & 0xFF;
    if (t.invoke_id == 0) t.invoke_id = next_invoke_++;
    uint32_t to = req->timeout_ms ? req->timeout_ms : 1000;
    if (to > 60000) to = 60000;
    t.deadline_ns = clock_(clock_ctx_) + uint64_t(to) * NS_PER_MS;
    t.info.status = TPLC_BACNET_ST_PENDING;
    if (!encodeEvt(t, *req)) {
        close(fd);
        txns_.erase(h);
        return TPLC_BACNET_E_PARAM;
    }
    txns_.emplace(h, std::move(t));
    Txn& tt = txns_[h];
    struct in_addr da{};
    if (!parse_v4(req->peer.host, &da)) {
        txns_.erase(h);
        close(fd);
        return TPLC_BACNET_E_PARAM;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = da;
    dst.sin_port = htons(req->peer.port ? req->peer.port
                                        : TPLC_BACNET_PORT);
    ssize_t w = sendto(tt.fd, tt.pkt, tt.pkt_len, 0,
                       reinterpret_cast<sockaddr*>(&dst),
                       sizeof(dst));
    tt.sent = w == ssize_t(tt.pkt_len);
    *out = h;
    return TPLC_BACNET_OK;
}

int32_t BacnetService::evtPoll(void*, TplcBacnetHandle h,
                               TplcBacnetEvtMsg* msg) {
    auto it = txns_.find(h);
    if (it == txns_.end()) return TPLC_BACNET_E_STATE;
    Txn& t = it->second;
    if (!t.finished) drive(t);
    if (msg) {
        uint32_t ss = msg->struct_size;
        auto put32 = [&](size_t off, uint32_t v) {
            if (ss >= off + 4)
                memcpy(reinterpret_cast<uint8_t*>(msg) + off,
                       &v, 4);
        };
        put32(0, ss);                        /* echo struct_size */
        put32(4, uint32_t(t.info.status));
        put32(8, t.info.service);
        put32(12, t.info.apdu_type);
        put32(16, t.evt_nres);
        put32(20, t.evt_more);
        /* summaries[] at offset 24, each 40 bytes; cap by
           struct_size like bac_rpm_poll */
        uint32_t sc = ss >= 24 + TPLC_BACNET_EVT_MAX_SUMMARIES * 40
                          ? TPLC_BACNET_EVT_MAX_SUMMARIES
                          : (ss > 24 ? (ss - 24) / 40 : 0);
        uint32_t cp = t.evt_nres < sc ? t.evt_nres : sc;
        for (uint32_t i = 0; i < cp; i++) {
            memcpy(reinterpret_cast<uint8_t*>(msg) + 24 + i * 40,
                   &t.evt_res[i], 40);
        }
    }
    if (t.finished) {
        if (t.fd >= 0) close(t.fd);
        txns_.erase(it);
    }
    return TPLC_BACNET_OK;
}

/* ------------------------------------------------------------------ */
/* ABI v2: persistent listener — SubscribeCOV, COV notifications,      */
/* Who-Has/I-Have                                                     */
/* ------------------------------------------------------------------ */

BacnetService::Listener* BacnetService::findListener(uint32_t lh) {
    auto it = listeners_.find(lh);
    return it == listeners_.end() ? nullptr : &it->second;
}

int32_t BacnetService::listen(void*, uint16_t port, uint32_t* out) {
    if (!out) return TPLC_BACNET_E_PARAM;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return TPLC_BACNET_E_IO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    sockaddr_in la{};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr*>(&la), sizeof(la)) < 0) {
        close(fd);
        return TPLC_BACNET_E_IO;
    }
    uint32_t lh = next_listener_++;
    if (lh == 0) lh = next_listener_++;
    Listener l;
    l.fd = fd;
    listeners_.emplace(lh, std::move(l));
    *out = lh;
    return TPLC_BACNET_OK;
}

int32_t BacnetService::unlisten(void*, uint32_t lh) {
    auto it = listeners_.find(lh);
    if (it == listeners_.end()) return TPLC_BACNET_E_STATE;
    if (it->second.fd >= 0) close(it->second.fd);
    listeners_.erase(it);
    return TPLC_BACNET_OK;
}

/* shared NPDU skip — d points at the NPDU version octet; returns
   the offset of the APDU first octet relative to d, or 0 on
   malformed input */
static size_t npduApduOffset(const uint8_t* d, size_t n) {
    if (n < 2 || d[0] != NPDU_VER) return 0;
    uint8_t ctrl = d[1];
    size_t i = 2;
    if (ctrl & 0x20) {
        if (i + 2 > n) return 0;
        i += 2;
        if (i >= n) return 0;
        uint8_t dlen = d[i++];
        i += dlen;
        if (i >= n) return 0;
        i++;
    }
    if (ctrl & 0x08) {
        if (i + 2 > n) return 0;
        i += 2;
        if (i >= n) return 0;
        uint8_t slen = d[i++];
        i += slen;
    }
    return i < n ? i : 0;
}

/* shared BVLC/NPDU skip — returns offset of the APDU first octet,
   or 0 on malformed input */
static size_t apduOffset(const uint8_t* d, size_t n) {
    if (n < 4 || d[0] != BVLL_TYPE) return 0;
    uint8_t func = d[1];
    if (func != BVLL_UCAST && func != BVLL_BCAST) return 0;
    uint32_t blen = rd16(d + 2);
    if (blen < 4 || blen > n) return 0;
    size_t r = npduApduOffset(d + 4, n - 4);
    return r ? 4 + r : 0;
}

void BacnetService::queueMsg(Listener& l, const CovMsg& m) {
    if (l.msgs.size() >= 16) l.msgs.pop_front();
    ListenerMsg lm;
    lm.kind = m.kind;
    lm.cov = m;
    l.msgs.push_back(lm);
}

void BacnetService::queueMsg(Listener& l, const EventMsg& m) {
    if (l.msgs.size() >= 16) l.msgs.pop_front();
    ListenerMsg lm;
    lm.kind = m.kind;
    lm.evt = m;
    l.msgs.push_back(lm);
}

bool BacnetService::decodeCovNotify(Listener& l, const uint8_t* p,
                                    size_t n, uint32_t peer_ip,
                                    uint32_t msg_kind) {
    /* p = APDU payload after the service octet; Confirmed and
       Unconfirmed COV-Notification share the parameter list, only
       the queued kind differs */
    Cur c{p, n, 0};
    CovMsg m;
    m.kind = msg_kind;
    m.peer_ip = peer_ip;
    bool ctx;
    uint32_t num;
    const uint8_t* pd;
    uint32_t pl;
    uint8_t kind;
    /* scalar fields then the constructed list */
    int field = 0;              /* 0 proc,1 init,2 mon,3 trem,4 list */
    bool in_list = false, in_val = false;
    CovVal cur;
    bool have_prop = false, have_val = false;
    uint32_t nvals = 0;
    auto flush = [&]() {
        if (have_prop && have_val) {
            if (m.nvals < TPLC_BACNET_COV_MAX_VALS) {
                m.vals[m.nvals] = cur;
            }
            m.nvals++;
            nvals++;
        }
        cur = CovVal{};
        have_prop = have_val = false;
    };
    while (c.tagx(&ctx, &num, &pd, &pl, &kind)) {
        if (!in_list) {
            if (kind == Cur::TAG_OPEN && ctx && num == 4) {
                in_list = true;
                continue;
            }
            if (ctx && kind == Cur::TAG_NORMAL) {
                uint32_t v = u32_from_min_be(pd, pl);
                switch (field) {
                case 0: m.process_id = v; break;
                case 1:
                    if (pl == 4) m.initiator = rd32(pd);
                    break;
                case 2:
                    if (pl == 4) m.monitored = rd32(pd);
                    break;
                case 3: m.time_remaining = v; break;
                default: break;
                }
                field++;
                continue;
            }
            /* first non-matching tag ends scalar section */
            if (field >= 4) break;
            continue;
        }
        /* inside listOfValues */
        if (kind == Cur::TAG_CLOSE && ctx && num == 4) break;
        if (ctx && kind == Cur::TAG_NORMAL) {
            if (num == 0) {           /* new property value */
                flush();
                cur.prop_id = u32_from_min_be(pd, pl);
                cur.prop_idx = 0xFFFFFFFFu;
                have_prop = true;
            } else if (num == 1 && have_prop) {
                cur.prop_idx = u32_from_min_be(pd, pl);
            } else if (num == 3) {
                /* priority — ignored */
            }
            continue;
        }
        if (ctx && kind == Cur::TAG_OPEN && num == 2 && have_prop) {
            /* value wrapper: first leaf app tag inside is the value */
            in_val = true;
            continue;
        }
        if (in_val) {
            if (kind == Cur::TAG_CLOSE && ctx && num == 2) {
                in_val = false;
                continue;
            }
            if (!ctx && kind == Cur::TAG_NORMAL && !have_val) {
                cur.val_type = num;
                uint32_t cp = pl > TPLC_BACNET_COV_VAL_CAP
                                  ? TPLC_BACNET_COV_VAL_CAP : pl;
                memcpy(cur.val, pd, cp);
                cur.val_len = uint16_t(cp);
                have_val = true;
            }
            continue;
        }
    }
    flush();
    if (m.nvals == 0 && field < 4) return false;  /* not a cov notify */
    queueMsg(l, m);
    return true;
}

void BacnetService::decodeIHave(Listener& l, const uint8_t* p,
                                size_t n, uint32_t peer_ip) {
    /* I-Have: three application tags — device objid, object
       objid, characterString name (encoding octet + chars) */
    Cur c{p, n, 0};
    CovMsg m;
    m.kind = TPLC_BACNET_COV_IHAVE;
    m.peer_ip = peer_ip;
    bool ctx;
    uint32_t num;
    const uint8_t* pd;
    uint32_t pl;
    uint8_t kind;
    int seen = 0;
    while (c.tagx(&ctx, &num, &pd, &pl, &kind) && seen < 3) {
        if (ctx || kind != Cur::TAG_NORMAL) return;
        if (seen == 0 && num == TAG_OBJID && pl == 4) {
            m.initiator = rd32(pd);          /* deviceIdentifier */
        } else if (seen == 1 && num == TAG_OBJID && pl == 4) {
            m.monitored = rd32(pd);          /* objectIdentifier */
        } else if (seen == 2 && num == TAG_CHAR && pl > 0) {
            /* first payload byte is the string encoding (0=ANSI) */
            uint32_t off = pd[0] == 0 || pd[0] == 1 ? 1 : 0;
            uint32_t cn = pl - off;
            if (cn > 63) cn = 63;
            memcpy(m.name, pd + off, cn);
            m.name_len = cn;
        } else {
            return;
        }
        seen++;
    }
    if (seen < 3) return;
    queueMsg(l, m);
}

bool BacnetService::decodeEventNotify(Listener& l, const uint8_t* p,
                                      size_t n, uint32_t peer_ip,
                                      uint32_t msg_kind) {
    /* p = APDU payload after the service octet:
       EventNotificationParameters — context-tagged sequence:
       ctx0 processIdentifier, ctx1 initiatingDeviceIdentifier,
       ctx2 eventObjectIdentifier, ctx3 timestamp (constructed
       TimeStamp choice), ctx4 notificationClass, ctx5 priority,
       ctx6 eventType, ctx7 messageText?, ctx8 notifyType,
       ctx9 ackRequired?, ctx10 fromState?, ctx11 toState,
       ctx12 eventValues? (constructed NotificationParameters
       choice wrapper).  eventValues is captured as the raw encoded
       choice element; everything else decodes to scalars. */
    Cur c{p, n, 0};
    EventMsg m;
    m.kind = msg_kind;
    m.peer_ip = peer_ip;
    bool have_eobj = false;
    /* constructed-block state: 0 = top level, 1 = inside ctx3
       timestamp, 2 = inside ctx12 eventValues */
    uint8_t block = 0;
    uint32_t depth = 0;
    bool ts_alt = false, vals_tag_seen = false, have_vals = false;
    size_t vals_start = 0, vals_end = 0;
    while (c.i < c.n) {
        size_t mark = c.i;
        bool ctx;
        uint32_t num;
        const uint8_t* pd;
        uint32_t pl;
        uint8_t kind;
        if (!c.tagx(&ctx, &num, &pd, &pl, &kind)) break;
        if (block == 1) {                    /* inside timestamp */
            if (!ts_alt) {
                ts_alt = true;
                if (ctx && kind == Cur::TAG_NORMAL) {
                    if (num == 0 && pl == 4) {       /* time */
                        m.ts_kind = 0;
                        m.timestamp = (uint32_t(pd[0]) << 24) |
                                      (uint32_t(pd[1]) << 16) |
                                      (uint32_t(pd[2]) << 8) |
                                      uint32_t(pd[3]);
                    } else if (num == 1) {          /* sequence */
                        m.ts_kind = 1;
                        m.timestamp = u32_from_min_be(pd, pl);
                    }
                } else if (ctx && kind == Cur::TAG_OPEN &&
                           num == 2) {
                    m.ts_kind = 2;                 /* datetime */
                }
            }
            if (kind == Cur::TAG_OPEN) {
                depth++;
            } else if (kind == Cur::TAG_CLOSE && depth &&
                       --depth == 0) {
                block = 0;
            }
            continue;
        }
        if (block == 2) {                    /* inside eventValues */
            if (!vals_tag_seen) {
                vals_tag_seen = true;
                if (ctx) m.values_tag = num;
            }
            if (kind == Cur::TAG_OPEN) {
                depth++;
            } else if (kind == Cur::TAG_CLOSE && depth &&
                       --depth == 0) {
                vals_end = mark;
                have_vals = true;
                block = 0;
            }
            continue;
        }
        /* top level */
        if (ctx && kind == Cur::TAG_NORMAL) {
            uint32_t v = u32_from_min_be(pd, pl);
            switch (num) {
            case 0: m.process_id = v; break;
            case 1:
                if (pl == 4) m.initiator = rd32(pd);
                break;
            case 2:
                if (pl == 4) {
                    m.event_obj = rd32(pd);
                    have_eobj = true;
                }
                break;
            case 4: m.notify_class = v; break;
            case 5: m.priority = v; break;
            case 6: m.event_type = v; break;
            case 7: {                        /* messageText */
                uint32_t off = pl && (pd[0] == 0 || pd[0] == 1)
                                   ? 1 : 0;
                uint32_t cn = pl - off;
                if (cn > 63) cn = 63;
                memcpy(m.msg_text, pd + off, cn);
                m.msg_text_len = cn;
                m.flags |= TPLC_BACNET_EVENT_F_MSG_TEXT;
                break;
            }
            case 8: m.notify_type = v; break;
            case 9:
                if (pl && pd[0]) {
                    m.flags |= TPLC_BACNET_EVENT_F_ACK_REQ;
                }
                break;
            case 10:
                m.from_state = v;
                m.flags |= TPLC_BACNET_EVENT_F_FROM_STATE;
                break;
            case 11: m.to_state = v; break;
            default: break;
            }
            continue;
        }
        if (ctx && kind == Cur::TAG_OPEN && num == 3) {
            block = 1;
            depth = 1;
            ts_alt = false;
            continue;
        }
        if (ctx && kind == Cur::TAG_OPEN && num == 12) {
            block = 2;
            depth = 1;
            vals_tag_seen = false;
            vals_start = c.i;   /* just past the open marker */
            continue;
        }
    }
    if (!have_eobj) return false;
    if (have_vals && vals_end > vals_start) {
        uint32_t vl = uint32_t(vals_end - vals_start);
        if (vl > TPLC_BACNET_EVENT_VAL_CAP)
            vl = TPLC_BACNET_EVENT_VAL_CAP;
        memcpy(m.values, p + vals_start, vl);
        m.values_len = vl;
        m.flags |= TPLC_BACNET_EVENT_F_VALUES;
    }
    queueMsg(l, m);
    return true;
}

/* reply to a confirmed request on the listener socket: Simple-ACK
   (0x20 invoke svc) on success, Reject-PDU (0x60 invoke reason)
   with inconsistentParameters when the parameters do not decode */
static void sendConfirmAck(int fd, const struct sockaddr_in& to,
                           uint8_t invoke, uint8_t svc, bool ok) {
    uint8_t pkt[32];
    size_t m = 0;
    pkt[m++] = BVLL_TYPE;
    pkt[m++] = BVLL_UCAST;
    size_t loff = m;
    m += 2;
    pkt[m++] = NPDU_VER;
    pkt[m++] = 0x00;
    pkt[m++] = ok ? 0x20 : 0x60;            /* Simple-ACK / Reject */
    pkt[m++] = invoke;
    if (ok) {
        pkt[m++] = svc;
    } else {
        pkt[m++] = 0x02;                    /* inconsistentParameters */
    }
    uint16_t L = uint16_t(m);
    pkt[loff] = uint8_t(L >> 8);
    pkt[loff + 1] = uint8_t(L);
    sendto(fd, pkt, m, MSG_DONTWAIT,
           reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

void BacnetService::handleListenerDatagram(Listener& l,
                                           const uint8_t* d, size_t n,
                                           const struct sockaddr_in& from) {
    if (n < 4 || d[0] != BVLL_TYPE) return;
    uint8_t func = d[1];
    /* BBMD/FD traffic has no NPDU — dispatch on the BVLL function */
    if (func == BVLL_RESULT) {
        fdResult(l, d, n, from);
        return;
    }
    if (func == BVLL_FWD_NPDU) {
        handleForwarded(l, d, n, from);
        return;
    }
    if (l.bbmd.enabled) {
        bbmdSweep(l);
        switch (func) {
        case BVLL_WRITE_BDT:
        case BVLL_READ_BDT:
        case BVLL_REG_FD:
        case BVLL_READ_FDT:
        case BVLL_DEL_FDT:
        case BVLL_DIST_BCAST:
            handleBbmd(l, d, n, func, from);
            return;
        default:
            break;
        }
        /* Original-Broadcast-NPDU (0x0B) falls through: the inner
           NPDU is delivered locally below AND fanned out to the
           FDT/BDT as Forwarded-NPDU copies */
        if (func == BVLL_BCAST) {
            uint32_t blen = rd16(d + 2);
            if (blen >= 4 && blen <= n) {
                uint8_t src6[6];
                memcpy(src6, &from.sin_addr, 4);
                memcpy(src6 + 4, &from.sin_port, 2);
                bbmdFwdNpdu(l, src6, d + 4, size_t(blen) - 4,
                            0, 0, true);
            }
        }
    }
    size_t off = apduOffset(d, n);
    if (!off) return;
    handleApdu(l, d, n, off, from.sin_addr.s_addr, from);
}

/* BVLL func 4: Forwarded-NPDU — accepted only while registered
   with a BBMD and only from the address the registration ACK
   came from (authoritative across NAT).  The 6-octet
   bvlciAddress is the original sender (IPv4 + port BE); the
   inner NPDU is demuxed through the normal APDU path with the
   embedded address as peer/reply target */
void BacnetService::handleForwarded(Listener& l, const uint8_t* d,
                                    size_t n,
                                    const struct sockaddr_in& from) {
    FdReg& f = l.fdreg;
    uint32_t blen = rd16(d + 2);
    if (blen < 10 || blen > n) return;
    sockaddr_in emb{};
    emb.sin_family = AF_INET;
    memcpy(&emb.sin_addr, d + 4, 4);
    uint32_t ep = (uint32_t(d[8]) << 8) | uint32_t(d[9]);
    emb.sin_port = htons(ep ? uint16_t(ep)
                            : uint16_t(TPLC_BACNET_PORT));
    uint32_t peer_ip;
    memcpy(&peer_ip, d + 4, 4);
    size_t inner = size_t(blen) - 10;
    if (inner > n - 10) inner = n - 10;
    size_t r = npduApduOffset(d + 10, inner);
    if (!r) return;
    /* two accept paths: as FD-client traffic only from the BBMD
       whose registration ACK we accepted; as BBMD-peer traffic
       only from a BDT entry (J.4.5) */
    bool fd_path = f.active && f.state == TPLC_BACNET_FD_OK &&
                   from.sin_addr.s_addr == f.ack_ip;
    bool peer_path = false;
    if (l.bbmd.enabled) {
        for (const BdtEntry& e : l.bbmd.bdt) {
            if (e.ip == from.sin_addr.s_addr &&
                e.port == ntohs(from.sin_port)) {
                peer_path = true;
                break;
            }
        }
    }
    if (!fd_path && !peer_path) return;
    if (peer_path) {
        /* re-fan to our FDs preserving the end-to-end source —
           bacpypes3 does NOT loop peer forwards back to BDT */
        bbmdFwdNpdu(l, d + 4, d + 10, inner, 0, 0, false);
    }
    handleApdu(l, d, n, 10 + r, peer_ip, emb);
}

void BacnetService::handleApdu(Listener& l, const uint8_t* d,
                               size_t n, size_t off, uint32_t peer_ip,
                               const struct sockaddr_in& reply_to) {
    uint8_t b0 = d[off++];
    uint8_t atype = b0 >> 4;
    if (atype == 1) {                       /* unconfirmed request */
        if (off >= n) return;
        uint8_t svc = d[off];
        Cur body{d + off + 1, n - off - 1, 0};
        if (svc == SVC_COV_NOTIFY) {
            decodeCovNotify(l, body.p, body.n, peer_ip,
                            TPLC_BACNET_COV_NOTIFY);
        } else if (svc == SVC_I_HAVE) {
            decodeIHave(l, body.p, body.n, peer_ip);
        } else if (svc == SVC_EVENT_NOTIFY) {
            decodeEventNotify(l, body.p, body.n, peer_ip,
                              TPLC_BACNET_EVENT_NOTIFY);
        }
        return;
    }
    if (atype == 0) {            /* confirmed request: notification? */
        /* unsegmented only: [maxseg/maxresp][invoke][svc][params];
           segmented confirmed requests wait for the segmentation
           tranche */
        if ((b0 & 0x08) || off + 2 >= n) return;
        uint8_t invoke = d[off + 1];
        uint8_t svc = d[off + 2];
        if (svc == SVC_COV_NOTIFY_CONF) {
            Cur body{d + off + 3, n - off - 3, 0};
            bool ok = decodeCovNotify(l, body.p, body.n, peer_ip,
                                      TPLC_BACNET_COV_NOTIFY_CONF);
            sendConfirmAck(l.fd, reply_to, invoke, svc, ok);
        } else if (svc == SVC_EVENT_NOTIFY_CONF) {
            Cur body{d + off + 3, n - off - 3, 0};
            bool ok = decodeEventNotify(l, body.p, body.n, peer_ip,
                                        TPLC_BACNET_EVENT_NOTIFY_CONF);
            sendConfirmAck(l.fd, reply_to, invoke, svc, ok);
        }
        return;                 /* other confirmed services: not ours */
    }
    /* confirmed response APDUs: [type][invoke][service]... —
       match pending subscriptions by invoke id.  Segmented
       Complex-ACKs carry seq/win where svc would sit, so they
       cannot be matched here (SubscribeCOV acks are Simple-ACKs
       anyway) */
    if (atype < 2 || atype > 7 || (b0 & 0x08) || off + 1 >= n)
        return;
    uint8_t iid = d[off];
    uint8_t svc = d[off + 1];
    for (auto& kv : l.subs) {
        Sub& s = kv.second;
        if (s.finished || s.invoke != iid) continue;
        if (atype == 2 || atype == 3) {     /* Simple/Complex ACK */
            s.info.status = TPLC_BACNET_ST_OK;
            s.info.service = svc;
            s.info.apdu_type = atype;
            s.finished = true;
        } else if (atype == 5 || atype == 6 || atype == 7) {
            s.info.status = TPLC_BACNET_ST_ERROR;
            s.info.service = svc;
            s.info.apdu_type = atype;
            s.finished = true;
        }
        break;
    }
}

void BacnetService::drainListener(Listener& l) {
    uint8_t buf[RX_CAP];
    for (int k = 0; k < 32; k++) {
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(l.fd, buf, sizeof(buf), MSG_DONTWAIT,
                             reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) break;
        handleListenerDatagram(l, buf, size_t(n), from);
    }
}

/* encode + send a SubscribeCOV or Who-Has APDU from the listener
   socket; shared tail for both.  Broadcast destinations additionally
   fan out as Forwarded-NPDU copies to every registered FD when the
   BBMD role is enabled (ASHRAE 135 J.5) */
bool BacnetService::sendApdu(Listener& l, const TplcBacnetPeer& peer,
                             const uint8_t* apdu, size_t n) {
    struct in_addr da{};
    if (!parse_v4(peer.host, &da)) return false;
    /* BVLC + NPDU wrapper */
    uint8_t pkt[1600];
    size_t m = 0;
    pkt[m++] = BVLL_TYPE;
    const bool bcast = da.s_addr == htonl(INADDR_BROADCAST);
    pkt[m++] = bcast ? BVLL_BCAST : BVLL_UCAST;
    size_t loff = m;
    m += 2;
    pkt[m++] = NPDU_VER;
    pkt[m++] = 0x00;                        /* no expecting-reply */
    if (n > sizeof(pkt) - m) return false;
    memcpy(pkt + m, apdu, n);
    m += n;
    uint16_t L = uint16_t(m);
    pkt[loff] = uint8_t(L >> 8);
    pkt[loff + 1] = uint8_t(L);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = da;
    dst.sin_port = htons(peer.port ? peer.port : TPLC_BACNET_PORT);
    bool ok = sendto(l.fd, pkt, m, MSG_DONTWAIT,
                     reinterpret_cast<sockaddr*>(&dst),
                     sizeof(dst)) == ssize_t(m);
    if (ok && bcast && l.bbmd.enabled && !l.bbmd.fdt.empty()) {
        /* the NPDU is pkt+4..m; our own 6-octet B/IP address is
           the bvlciAddress foreign devices reply to */
        sockaddr_in self{};
        socklen_t sl = sizeof(self);
        uint8_t src6[6];
        if (getsockname(l.fd, reinterpret_cast<sockaddr*>(&self),
                        &sl) == 0) {
            memcpy(src6, &self.sin_addr, 4);
            memcpy(src6 + 4, &self.sin_port, 2);  /* already BE */
            bbmdFwdNpdu(l, src6, pkt + 4, m - 4, 0, 0, true);
        }
    }
    return ok;
}

int32_t BacnetService::covSubscribe(void*, uint32_t lh,
                                    const TplcBacnetReq* req,
                                    uint32_t timeout_ms,
                                    uint32_t* out_sub) {
    Listener* l = findListener(lh);
    if (!l || l->fd < 0 || !req || !out_sub)
        return TPLC_BACNET_E_STATE;
    if (req->func != TPLC_BACNET_F_COV_SUB)
        return TPLC_BACNET_E_PARAM;
    if (req->obj_inst > OBJ_DEV_MAX || req->obj_type > 1023)
        return TPLC_BACNET_E_RANGE;
    uint32_t lifetime = req->aux0;
    uint8_t invoke = l->next_invoke = (l->next_invoke + 1) & 0xFF;
    if (invoke == 0) invoke = l->next_invoke++;

    /* APDU: confirmed request, maxSeg=8/maxResp=1476, invoke,
       svc 5, ctx0 processId, ctx1 monitoredObject,
       [ctx2 issueConf, ctx3 lifetime] unless cancelling
       (lifetime == 0) */
    uint8_t apdu[256];
    size_t n = 0;
    apdu[n++] = APDU_CONF_REQ;
    apdu[n++] = APDU_MAXSEG_MAXRESP;
    apdu[n++] = invoke;
    apdu[n++] = SVC_SUBSCRIBE_COV;
    uint32_t proc = (lh & 0xFFFF) + 1;      /* process id echo */
    n += put_ctag_u32(apdu + n, 0, proc);
    uint32_t oid = objid_bytes(req->obj_type, req->obj_inst);
    uint8_t ob[4] = {uint8_t(oid >> 24), uint8_t(oid >> 16),
                     uint8_t(oid >> 8), uint8_t(oid)};
    n += put_tag(apdu + n, true, 1, ob, 4);
    if (lifetime) {
        uint8_t bv = (req->flags & TPLC_BACNET_F_ISSUE_CONF) ? 0xFF : 0;
        n += put_tag(apdu + n, true, 2, &bv, 1);
        n += put_ctag_u32(apdu + n, 3, lifetime);
    }
    if (!sendApdu(*l, req->peer, apdu, n))
        return TPLC_BACNET_E_IO;

    uint32_t sub = l->next_sub++;
    if (sub == 0) sub = l->next_sub++;
    Sub s;
    s.invoke = invoke;
    s.sent = true;
    uint32_t to = timeout_ms ? timeout_ms : 1000;
    if (to > 60000) to = 60000;
    s.deadline_ns = clock_(clock_ctx_) + uint64_t(to) * NS_PER_MS;
    s.info.status = TPLC_BACNET_ST_PENDING;
    l->subs.emplace(sub, std::move(s));
    *out_sub = sub;
    return TPLC_BACNET_OK;
}

int32_t BacnetService::covSubPoll(void*, uint32_t lh, uint32_t sub,
                                  TplcBacnetRespInfo* info) {
    Listener* l = findListener(lh);
    if (!l) return TPLC_BACNET_E_STATE;
    drainListener(*l);
    auto it = l->subs.find(sub);
    if (it == l->subs.end()) return TPLC_BACNET_E_STATE;
    Sub& s = it->second;
    if (!s.finished) {
        uint64_t now = clock_(clock_ctx_);
        if (now >= s.deadline_ns) {
            s.info.status = TPLC_BACNET_ST_TIMEOUT;
            s.finished = true;
        } else {
            s.info.status = TPLC_BACNET_ST_PENDING;
        }
    }
    if (info) *info = s.info;
    if (s.finished) l->subs.erase(it);
    return TPLC_BACNET_OK;
}

int32_t BacnetService::covPoll(void*, uint32_t lh,
                               TplcBacnetCovMsg* msg) {
    Listener* l = findListener(lh);
    if (!l) return TPLC_BACNET_E_STATE;
    if (!msg) return TPLC_BACNET_E_PARAM;
    drainListener(*l);
    /* the queue is shared with event notifications (ABI v5):
       cov_poll pops the first COV-family message only */
    auto it = l->msgs.end();
    for (auto i = l->msgs.begin(); i != l->msgs.end(); ++i) {
        if (i->kind == TPLC_BACNET_COV_NOTIFY ||
            i->kind == TPLC_BACNET_COV_IHAVE ||
            i->kind == TPLC_BACNET_COV_NOTIFY_CONF) {
            it = i;
            break;
        }
    }
    if (it == l->msgs.end()) return TPLC_BACNET_E_NOMSG;
    const CovMsg& m = it->cov;
    uint32_t ss = msg->struct_size;
    auto put32 = [&](size_t off, uint32_t v) {
        if (ss >= off + 4)
            memcpy(reinterpret_cast<uint8_t*>(msg) + off,
                   &v, 4);
    };
    /* field offsets within TplcBacnetCovMsg (all u32 until name) */
    put32(0, ss);                    /* echo struct_size back */
    put32(4, m.kind);
    put32(8, m.process_id);
    put32(12, m.initiator);
    put32(16, m.monitored);
    put32(20, m.time_remaining);
    put32(24, m.peer_ip);
    put32(28, m.nvals);
    put32(32, m.name_len);
    if (ss >= 36 + 64) {
        memcpy(reinterpret_cast<uint8_t*>(msg) + 36, m.name,
               m.name_len < 64 ? m.name_len : 64);
    }
    /* vals[] at offset 100, each 80 bytes; cap by struct_size */
    uint32_t vc = ss >= 100 + TPLC_BACNET_COV_MAX_VALS * 80
                      ? TPLC_BACNET_COV_MAX_VALS
                      : (ss > 100 ? (ss - 100) / 80 : 0);
    uint32_t cp = m.nvals < vc ? m.nvals : vc;
    for (uint32_t i = 0; i < cp; i++) {
        const CovVal& v = m.vals[i];
        uint8_t* dst = reinterpret_cast<uint8_t*>(msg) + 100 + i * 80;
        uint32_t pid = v.prop_id, pidx = v.prop_idx, vt = v.val_type;
        uint16_t vl = v.val_len;
        memcpy(dst, &pid, 4);
        memcpy(dst + 4, &pidx, 4);
        memcpy(dst + 8, &vt, 4);
        memcpy(dst + 12, &vl, 2);
        memset(dst + 14, 0, 2);
        memcpy(dst + 16, v.val, vl > TPLC_BACNET_COV_VAL_CAP
                                  ? TPLC_BACNET_COV_VAL_CAP : vl);
    }
    l->msgs.erase(it);
    return TPLC_BACNET_OK;
}

int32_t BacnetService::eventPoll(void*, uint32_t lh,
                                 TplcBacnetEventMsg* msg) {
    Listener* l = findListener(lh);
    if (!l) return TPLC_BACNET_E_STATE;
    if (!msg) return TPLC_BACNET_E_PARAM;
    drainListener(*l);
    /* twin of covPoll for the event-kind messages (ABI v5) */
    auto it = l->msgs.end();
    for (auto i = l->msgs.begin(); i != l->msgs.end(); ++i) {
        if (i->kind == TPLC_BACNET_EVENT_NOTIFY ||
            i->kind == TPLC_BACNET_EVENT_NOTIFY_CONF) {
            it = i;
            break;
        }
    }
    if (it == l->msgs.end()) return TPLC_BACNET_E_NOMSG;
    const EventMsg& m = it->evt;
    uint32_t ss = msg->struct_size;
    auto put32 = [&](size_t off, uint32_t v) {
        if (ss >= off + 4)
            memcpy(reinterpret_cast<uint8_t*>(msg) + off,
                   &v, 4);
    };
    /* field offsets within TplcBacnetEventMsg (all u32 until
       msg_text): size0 kind4 peer8 proc12 init16 eobj20
       tstamp24 tskind28 nclass32 prio36 etype40 ntype44
       fstate48 tostate52 flags56 mtlen60 mtext64 vtag128
       vlen132 values136 */
    put32(0, ss);                    /* echo struct_size back */
    put32(4, m.kind);
    put32(8, m.peer_ip);
    put32(12, m.process_id);
    put32(16, m.initiator);
    put32(20, m.event_obj);
    put32(24, m.timestamp);
    put32(28, m.ts_kind);
    put32(32, m.notify_class);
    put32(36, m.priority);
    put32(40, m.event_type);
    put32(44, m.notify_type);
    put32(48, m.from_state);
    put32(52, m.to_state);
    put32(56, m.flags);
    put32(60, m.msg_text_len);
    if (ss >= 64 + 64) {
        uint32_t cn = m.msg_text_len < 64 ? m.msg_text_len : 64;
        memcpy(reinterpret_cast<uint8_t*>(msg) + 64, m.msg_text,
               cn);
    }
    put32(128, m.values_tag);
    put32(132, m.values_len);
    if (ss > 136) {
        uint32_t room = ss - 136;
        uint32_t cp = m.values_len;
        if (cp > TPLC_BACNET_EVENT_VAL_CAP)
            cp = TPLC_BACNET_EVENT_VAL_CAP;
        if (cp > room) cp = room;
        memcpy(reinterpret_cast<uint8_t*>(msg) + 136, m.values,
               cp);
    }
    l->msgs.erase(it);
    return TPLC_BACNET_OK;
}

int32_t BacnetService::whoHas(void*, uint32_t lh,
                              const TplcBacnetPeer* peer,
                              const uint8_t* name, uint32_t name_len,
                              uint32_t lo, uint32_t hi) {
    Listener* l = findListener(lh);
    if (!l || l->fd < 0 || !peer) return TPLC_BACNET_E_STATE;
    if (name_len > 255) return TPLC_BACNET_E_PARAM;
    /* APDU: unconfirmed request, svc 7 Who-Has; optional ctx0/1
       device range, then ctx3 characterString objectName
       (encoding octet 0 = ANSI + chars).  name_len 0 sends the
       bare form which spec-wise still needs a CHOICE — we emit an
       empty objectName so devices answer with every object. */
    uint8_t apdu[320];
    size_t n = 0;
    apdu[n++] = APDU_UNCONF_REQ;
    apdu[n++] = SVC_WHO_HAS;
    bool have_range = lo <= hi && lo != 0xFFFFFFFFu;
    if (have_range) {
        n += put_ctag_u32(apdu + n, 0, lo);
        n += put_ctag_u32(apdu + n, 1, hi);
    }
    /* ctx3 characterString: encoding byte + name */
    uint8_t nm[256];
    nm[0] = 0;                          /* ANSI/ISO-8859-1 */
    if (name && name_len) memcpy(nm + 1, name, name_len);
    n += put_tag(apdu + n, true, 3, nm, name_len ? name_len + 1 : 1);
    if (!sendApdu(*l, *peer, apdu, n)) return TPLC_BACNET_E_IO;
    return TPLC_BACNET_OK;
}

/* ------------------------------------------------------------------ */
/* ABI v6: Foreign-Device registration (BBMD client)                   */
/* ------------------------------------------------------------------ */

/* Register-FD is a fixed 6-octet BVLL PDU: [0x81, func 5, len 6,
   ttl u16 BE] — no NPDU */
bool BacnetService::sendRegisterFd(Listener& l) {
    FdReg& f = l.fdreg;
    uint8_t pkt[6] = {BVLL_TYPE, BVLL_REG_FD, 0x00, 0x06,
                      uint8_t(f.ttl_sec >> 8), uint8_t(f.ttl_sec)};
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = f.bbmd;
    dst.sin_port = htons(f.bbmd_port ? f.bbmd_port
                                     : TPLC_BACNET_PORT);
    return sendto(l.fd, pkt, sizeof(pkt), MSG_DONTWAIT,
                  reinterpret_cast<sockaddr*>(&dst),
                  sizeof(dst)) == ssize_t(sizeof(pkt));
}

int32_t BacnetService::fdRegister(void*, uint32_t lh,
                                  const TplcBacnetPeer* bbmd,
                                  uint32_t ttl_sec) {
    Listener* l = findListener(lh);
    if (!l || l->fd < 0 || !bbmd) return TPLC_BACNET_E_STATE;
    struct in_addr da{};
    if (!parse_v4(bbmd->host, &da)) return TPLC_BACNET_E_PARAM;
    FdReg& f = l->fdreg;
    f.bbmd = da;
    f.bbmd_port = bbmd->port;
    f.ttl_sec = ttl_sec > 65535 ? 65535 : ttl_sec;
    f.last_code = 0;
    f.ack_ip = 0;
    f.ack_port = 0;
    f.pending_ack = true;
    f.state = f.ttl_sec ? TPLC_BACNET_FD_PENDING
                        : TPLC_BACNET_FD_NONE;
    f.next_send_ns = 0;
    f.next_renew_ns = 0;
    f.last_ack_ns = 0;
    /* ttl 0 is the unregister form: fire once, nothing to track */
    sendRegisterFd(*l);
    if (!f.ttl_sec) {
        f.active = false;
        f.pending_ack = false;
        return TPLC_BACNET_OK;
    }
    f.active = true;
    f.next_send_ns = clock_(clock_ctx_) + FD_RETRY_NS;
    return TPLC_BACNET_OK;
}

/* BVLL func 0 Result — the BBMD's answer to Register-FD is
   result code 0x0030; anything else is a rejection.  Only the
   configured BBMD's datagrams count (broadcast-configured BBMDs
   accept any source) */
void BacnetService::fdResult(Listener& l, const uint8_t* d,
                             size_t n, const struct sockaddr_in& from) {
    FdReg& f = l.fdreg;
    if (!f.active || n < 6) return;
    uint32_t blen = rd16(d + 2);
    if (blen < 6 || blen > n) return;
    if (f.bbmd.s_addr != htonl(INADDR_BROADCAST) &&
        from.sin_addr.s_addr != f.bbmd.s_addr)
        return;
    uint16_t code = uint16_t(rd16(d + 4));
    f.last_code = code;
    if (code == BVLL_RES_OK) {
        uint64_t now = clock_(clock_ctx_);
        f.state = TPLC_BACNET_FD_OK;
        f.pending_ack = false;
        f.last_ack_ns = now;
        /* the ACK's source address/port is the effective BBMD —
           it may differ from the configured one (NAT) */
        f.ack_ip = from.sin_addr.s_addr;
        f.ack_port = ntohs(from.sin_port);
        /* refresh at 75% of the TTL, comfortably before lapse */
        f.next_renew_ns =
            now + uint64_t(f.ttl_sec) * NS_PER_SEC * 3 / 4;
    } else if (f.state != TPLC_BACNET_FD_NONE) {
        f.state = TPLC_BACNET_FD_ERR;
    }
}

/* resend/refresh driver — all timing on the injected clock so the
   deterministic sim exercises it exactly */
void BacnetService::fdTick(Listener& l) {
    FdReg& f = l.fdreg;
    if (!f.active) return;
    uint64_t now = clock_(clock_ctx_);
    /* registered but silent for a whole TTL: the entry has lapsed
       — drop to ERR and keep retrying until an ACK lands */
    if (f.state == TPLC_BACNET_FD_OK &&
        now >= f.last_ack_ns + uint64_t(f.ttl_sec) * NS_PER_SEC) {
        f.state = TPLC_BACNET_FD_ERR;
        f.pending_ack = true;
    }
    bool want;
    if (f.state == TPLC_BACNET_FD_PENDING ||
        f.state == TPLC_BACNET_FD_ERR) {
        want = now >= f.next_send_ns;
    } else if (f.state == TPLC_BACNET_FD_OK) {
        /* refresh when due; while a refresh ACK is outstanding
           the resend throttle applies so a lost ACK retries at
           5 s instead of stacking requests every scan */
        want = now >= f.next_renew_ns &&
               (!f.pending_ack || now >= f.next_send_ns);
    } else {
        want = false;
    }
    if (want && sendRegisterFd(l)) {
        f.pending_ack = true;
        f.next_send_ns = now + FD_RETRY_NS;
    }
}

int32_t BacnetService::fdPoll(void*, uint32_t lh,
                              TplcBacnetFdMsg* msg) {
    Listener* l = findListener(lh);
    if (!l) return TPLC_BACNET_E_STATE;
    if (!msg) return TPLC_BACNET_E_PARAM;
    drainListener(*l);
    fdTick(*l);
    FdReg& f = l->fdreg;
    uint32_t ss = msg->struct_size;
    auto put32 = [&](size_t off, uint32_t v) {
        if (ss >= off + 4)
            memcpy(reinterpret_cast<uint8_t*>(msg) + off,
                   &v, 4);
    };
    /* TplcBacnetFdMsg: size@0 state@4 bbmd_ip@8 bbmd_port@12
       ttl@16 renew_ms@20 last_code@24 */
    put32(0, ss);
    put32(4, f.active ? f.state : TPLC_BACNET_FD_NONE);
    put32(8, f.bbmd.s_addr);
    put32(12, f.bbmd_port ? f.bbmd_port : TPLC_BACNET_PORT);
    put32(16, f.ttl_sec);
    uint64_t now = clock_(clock_ctx_);
    uint32_t renew = 0;
    if (f.state == TPLC_BACNET_FD_OK && f.next_renew_ns > now)
        renew = uint32_t((f.next_renew_ns - now) / NS_PER_MS);
    put32(20, renew);
    put32(24, f.last_code);
    return TPLC_BACNET_OK;
}

/* ------------------------------------------------------------------ */
/* ABI v7: BBMD role (Broadcast Management Device, ASHRAE 135 J)      */
/* ------------------------------------------------------------------ */

int32_t BacnetService::bbmdEnable(void*, uint32_t lh, uint32_t en) {
    Listener* l = findListener(lh);
    if (!l || l->fd < 0) return TPLC_BACNET_E_STATE;
    l->bbmd.enabled = en != 0;
    return TPLC_BACNET_OK;
}

void BacnetService::bbmdSweep(Listener& l) {
    Bbmd& b = l.bbmd;
    if (b.fdt.empty()) return;
    uint64_t now = clock_(clock_ctx_);
    size_t w = 0;
    for (size_t i = 0; i < b.fdt.size(); i++) {
        if (now < b.fdt[i].expire_ns) b.fdt[w++] = b.fdt[i];
    }
    b.fdt.resize(w);
}

int32_t BacnetService::bbmdPoll(void*, uint32_t lh,
                                TplcBacnetBbmdMsg* msg) {
    Listener* l = findListener(lh);
    if (!l) return TPLC_BACNET_E_STATE;
    if (!msg) return TPLC_BACNET_E_PARAM;
    drainListener(*l);
    if (l->bbmd.enabled) bbmdSweep(*l);
    Bbmd& b = l->bbmd;
    uint32_t ss = msg->struct_size;
    auto put32 = [&](size_t off, uint32_t v) {
        if (ss >= off + 4)
            memcpy(reinterpret_cast<uint8_t*>(msg) + off, &v, 4);
    };
    /* TplcBacnetBbmdMsg: size@0 enabled@4 n_fd@8 n_bdt@12
       n_fwd@16 n_reg@20 last_code@24 */
    put32(0, ss);
    put32(4, b.enabled ? 1 : 0);
    put32(8, uint32_t(b.fdt.size()));
    put32(12, uint32_t(b.bdt.size()));
    put32(16, b.n_fwd);
    put32(20, b.n_reg);
    put32(24, b.last_code);
    return TPLC_BACNET_OK;
}

/* BVLC-Result is a bare 6-octet BVLL PDU — no NPDU */
void BacnetService::bbmdResult(Listener& l,
                               const struct sockaddr_in& to,
                               uint16_t code) {
    uint8_t pkt[6] = {BVLL_TYPE, BVLL_RESULT, 0x00, 0x06,
                      uint8_t(code >> 8), uint8_t(code)};
    l.bbmd.last_code = code;
    sendto(l.fd, pkt, sizeof(pkt), MSG_DONTWAIT,
           reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

/* emit one Forwarded-NPDU per FDT entry (minus skip_ip/skip_port)
   and, when to_bdt, per BDT peer — the 6-octet src6 is copied
   verbatim as the end-to-end bvlciAddress */
void BacnetService::bbmdFwdNpdu(Listener& l, const uint8_t* src6,
                                const uint8_t* npdu, size_t nn,
                                uint32_t skip_ip, uint16_t skip_port,
                                bool to_bdt) {
    Bbmd& b = l.bbmd;
    if (!b.enabled || nn > 1400) return;
    uint8_t pkt[1450];
    uint64_t now = clock_(clock_ctx_);
    sockaddr_in self{};
    socklen_t sl = sizeof(self);
    bool have_self =
        getsockname(l.fd, reinterpret_cast<sockaddr*>(&self),
                    &sl) == 0;
    auto send_one = [&](uint32_t ip, uint16_t port) {
        size_t m = 0;
        pkt[m++] = BVLL_TYPE;
        pkt[m++] = BVLL_FWD_NPDU;
        size_t lo = m;
        m += 2;
        memcpy(pkt + m, src6, 6);
        m += 6;
        memcpy(pkt + m, npdu, nn);
        m += nn;
        uint16_t L = uint16_t(m);
        pkt[lo] = uint8_t(L >> 8);
        pkt[lo + 1] = uint8_t(L);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = ip;
        dst.sin_port = htons(port);
        if (sendto(l.fd, pkt, m, MSG_DONTWAIT,
                   reinterpret_cast<sockaddr*>(&dst),
                   sizeof(dst)) == ssize_t(m)) {
            b.n_fwd++;
        }
    };
    for (const FdEntry& e : b.fdt) {
        if (now >= e.expire_ns) continue;    /* swept lazily too */
        if (skip_ip == e.ip && skip_port == e.port) continue;
        send_one(e.ip, e.port);
    }
    if (to_bdt) {
        for (const BdtEntry& e : b.bdt) {
            /* never forward back to ourselves */
            if (have_self && e.ip == self.sin_addr.s_addr &&
                e.port == ntohs(self.sin_port))
                continue;
            send_one(e.ip, e.port);
        }
    }
}

/* table-management BVLL functions (no NPDU): Write/Read-BDT,
   Register-FD, Read-FDT, Delete-FDT-Entry, Distribute-Broadcast */
void BacnetService::handleBbmd(Listener& l, const uint8_t* d,
                               size_t n, uint8_t func,
                               const struct sockaddr_in& from) {
    Bbmd& b = l.bbmd;
    uint32_t blen = rd16(d + 2);
    if (blen < 4 || blen > n) return;
    const uint8_t* body = d + 4;
    size_t bn = size_t(blen) - 4;
    uint64_t now = clock_(clock_ctx_);
    uint32_t from_ip = from.sin_addr.s_addr;
    uint16_t from_port = ntohs(from.sin_port);

    switch (func) {
    case BVLL_WRITE_BDT: {
        /* entries are 10 octets: IPv4(4) port-BE(2) netmask-BE(4) */
        if (bn % 10 || bn / 10 > BBMD_MAX_BDT) {
            bbmdResult(l, from, BVLL_RES_WBDT_NAK);
            return;
        }
        b.bdt.clear();
        for (size_t i = 0; i + 10 <= bn; i += 10) {
            BdtEntry e;
            memcpy(&e.ip, body + i, 4);
            e.port = uint16_t((uint32_t(body[i + 4]) << 8) |
                              uint32_t(body[i + 5]));
            e.netmask = (uint32_t(body[i + 6]) << 24) |
                        (uint32_t(body[i + 7]) << 16) |
                        (uint32_t(body[i + 8]) << 8) |
                        uint32_t(body[i + 9]);
            b.bdt.push_back(e);
        }
        bbmdResult(l, from, BVLL_RES_OK);
        return;
    }
    case BVLL_READ_BDT:
    case BVLL_READ_FDT: {
        /* acks carry the same 10-octet rows; FDT adds remain */
        bool is_fdt = func == BVLL_READ_FDT;
        size_t cnt = is_fdt ? b.fdt.size() : b.bdt.size();
        uint8_t out[4 + 10 * BBMD_MAX_BDT];
        size_t m = 0;
        out[m++] = BVLL_TYPE;
        out[m++] = is_fdt ? BVLL_FDT_ACK : BVLL_BDT_ACK;
        size_t lo = m;
        m += 2;
        for (size_t i = 0; i < cnt; i++) {
            if (is_fdt) {
                const FdEntry& e = b.fdt[i];
                memcpy(out + m, &e.ip, 4);
                m += 4;
                uint16_t p = htons(e.port);
                memcpy(out + m, &p, 2);
                m += 2;
                uint16_t tv = htons(uint16_t(e.ttl));
                memcpy(out + m, &tv, 2);
                m += 2;
                uint64_t left = e.expire_ns > now
                                    ? (e.expire_ns - now) / NS_PER_SEC
                                    : 0;
                uint16_t rv = htons(uint16_t(left > 65535
                                                 ? 65535 : left));
                memcpy(out + m, &rv, 2);
                m += 2;
            } else {
                const BdtEntry& e = b.bdt[i];
                memcpy(out + m, &e.ip, 4);
                m += 4;
                uint16_t p = htons(e.port);
                memcpy(out + m, &p, 2);
                m += 2;
                uint32_t mask = htonl(e.netmask);
                memcpy(out + m, &mask, 4);
                m += 4;
            }
        }
        uint16_t L = uint16_t(m);
        out[lo] = uint8_t(L >> 8);
        out[lo + 1] = uint8_t(L);
        sendto(l.fd, out, m, MSG_DONTWAIT,
               reinterpret_cast<const sockaddr*>(&from), sizeof(from));
        return;
    }
    case BVLL_REG_FD: {
        if (bn < 2) return;
        uint16_t ttl = uint16_t((uint32_t(body[0]) << 8) |
                                uint32_t(body[1]));
        /* locate or insert the FDT row keyed on ip+port */
        size_t idx = b.fdt.size();
        for (size_t i = 0; i < b.fdt.size(); i++) {
            if (b.fdt[i].ip == from_ip && b.fdt[i].port == from_port) {
                idx = i;
                break;
            }
        }
        if (ttl == 0) {                     /* unregister */
            if (idx == b.fdt.size()) {
                bbmdResult(l, from, BVLL_RES_DEL_NAK);
            } else {
                b.fdt.erase(b.fdt.begin() + long(idx));
                bbmdResult(l, from, BVLL_RES_OK);
            }
            return;
        }
        if (idx == b.fdt.size()) {
            if (b.fdt.size() >= BBMD_MAX_FD) {
                bbmdResult(l, from, BVLL_RES_FD_NAK);
                return;
            }
            FdEntry e;
            e.ip = from_ip;
            e.port = from_port;
            e.ttl = ttl;
            b.fdt.push_back(e);
            b.n_reg++;
        }
        /* (re)arm: TTL + 30 s spec grace period, restarted on
           every Register-FD from the same device */
        b.fdt[idx].ttl = ttl;
        b.fdt[idx].expire_ns =
            now + uint64_t(ttl) * NS_PER_SEC + BBMD_FD_GRACE_NS;
        bbmdResult(l, from, BVLL_RES_OK);
        return;
    }
    case BVLL_DEL_FDT: {
        if (bn < 6) return;
        uint32_t ip;
        memcpy(&ip, body, 4);
        uint16_t port = uint16_t((uint32_t(body[4]) << 8) |
                                 uint32_t(body[5]));
        bool found = false;
        for (size_t i = 0; i < b.fdt.size(); i++) {
            if (b.fdt[i].ip == ip && b.fdt[i].port == port) {
                b.fdt.erase(b.fdt.begin() + long(i));
                found = true;
                break;
            }
        }
        bbmdResult(l, from,
                   found ? BVLL_RES_OK : BVLL_RES_DEL_NAK);
        return;
    }
    case BVLL_DIST_BCAST: {
        /* FD-originated broadcast: only registered FDs may use
           it (J.4.5); body is the NPDU to distribute */
        if (bn < 2) return;
        bool reg = false;
        for (const FdEntry& e : b.fdt) {
            if (e.ip == from_ip && e.port == from_port &&
                now < e.expire_ns) {
                reg = true;
                break;
            }
        }
        if (!reg) {
            bbmdResult(l, from, BVLL_RES_DBTN_NAK);
            return;
        }
        /* local delivery of the inner NPDU */
        size_t r = npduApduOffset(body, bn);
        if (r) {
            handleApdu(l, d, n, 4 + r, from_ip, from);
        }
        /* fan out to the other FDs and the BDT peers, preserving
           the FD as end-to-end source */
        uint8_t src6[6];
        memcpy(src6, &from.sin_addr, 4);
        memcpy(src6 + 4, &from.sin_port, 2);
        bbmdFwdNpdu(l, src6, body, bn, from_ip, from_port, true);
        return;
    }
    default:
        return;
    }
}

} /* namespace tplc */
