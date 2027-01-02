/* BacnetService.hpp — BACnet/IP (ASHRAE 135) client service.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_BACNET_SERVICE_HPP
#define TPLC_HOST_BACNET_SERVICE_HPP

#include <tplc/tplc_bacnet.h>

#include <netinet/in.h>

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

namespace tplc {

class BacnetService {
public:
    using ClockFn = uint64_t (*)(void*);

    explicit BacnetService(ClockFn clock = nullptr, void* clock_ctx = nullptr);

    const TplcBacnetService& table() const { return svc_; }

private:
    struct Txn {
        int fd = -1;
        TplcBacnetReq req{};
        uint8_t pkt[2048]{};
        uint32_t pkt_len = 0;
        uint32_t invoke_id = 0;
        uint64_t deadline_ns = 0;
        bool sent = false;
        bool finished = false;
        TplcBacnetRespInfo info{};
        /* accumulated response payloads (copied out by poll) */
        uint8_t val[TPLC_BACNET_MAX_VAL]{};
        uint32_t val_total = 0;
        uint32_t dev_id[TPLC_BACNET_MAX_RESPONDERS]{};
        uint8_t dev_ip[TPLC_BACNET_MAX_RESPONDERS][4]{};
        uint32_t dev_total = 0;
        /* segmented Complex-ACK reassembly state (ASHRAE 135
           20.1.3): seg_buf holds the concatenated service
           parameters; the invoke/svc header is rebuilt on the
           final segment */
        uint8_t seg_buf[2048]{};
        uint32_t seg_len = 0;
        uint8_t seg_next = 0;      /* next expected sequence number */
        uint8_t seg_win = 0;       /* negotiated window size */
        uint8_t seg_svc = 0;
        uint8_t seg_count = 0;
        bool seg_active = false;
        struct sockaddr_in seg_from{};
        /* ReadPropertyMultiple (ABI v3): result accumulation for
           svc-14 Complex-ACKs */
        bool rpm = false;
        TplcBacnetRpmResult rpm_res[TPLC_BACNET_RPM_MAX_RESULTS]{};
        uint32_t rpm_nres = 0;
        /* event/alarm query services (ABI v4): summary
           accumulation for svc-3/29 Complex-ACKs */
        bool evt = false;
        uint32_t evt_svc = 0;
        TplcBacnetEvtSummary evt_res[TPLC_BACNET_EVT_MAX_SUMMARIES]{};
        uint32_t evt_nres = 0;
        uint32_t evt_more = 0;
    };

    static BacnetService* self(void* p);

    int32_t begin(void*, const TplcBacnetReq*, TplcBacnetHandle*);
    int32_t poll(void*, TplcBacnetHandle, TplcBacnetRespInfo*,
                 uint8_t*, uint32_t, uint32_t*, uint8_t*, uint32_t);
    int32_t abort(void*, TplcBacnetHandle);
    int32_t rpmBegin(void*, const TplcBacnetRpmReq*,
                     TplcBacnetHandle*);
    int32_t rpmPoll(void*, TplcBacnetHandle, TplcBacnetRpmMsg*);
    int32_t evtBegin(void*, const TplcBacnetEvtReq*,
                     TplcBacnetHandle*);
    int32_t evtPoll(void*, TplcBacnetHandle, TplcBacnetEvtMsg*);

    /* ABI v2 listener surface */
    struct CovVal {
        uint32_t prop_id = 0, prop_idx = 0, val_type = 0;
        uint16_t val_len = 0;
        uint8_t val[TPLC_BACNET_COV_VAL_CAP]{};
    };
    struct CovMsg {
        uint32_t kind = 0, process_id = 0, initiator = 0,
                 monitored = 0, time_remaining = 0, peer_ip = 0;
        CovVal vals[TPLC_BACNET_COV_MAX_VALS];
        uint32_t nvals = 0;
        char name[64]{};
        uint32_t name_len = 0;
    };
    /* ABI v5: decoded EventNotificationParameters; eventValues is
       captured as the raw encoded choice element */
    struct EventMsg {
        uint32_t kind = 0, peer_ip = 0, process_id = 0,
                 initiator = 0, event_obj = 0, timestamp = 0,
                 ts_kind = 3, notify_class = 0, priority = 0,
                 event_type = 0, notify_type = 0,
                 from_state = 0xFFFFFFFFu, to_state = 0,
                 flags = 0, msg_text_len = 0;
        char msg_text[64]{};
        uint32_t values_tag = 0xFFFFFFFFu, values_len = 0;
        uint8_t values[TPLC_BACNET_EVENT_VAL_CAP]{};
    };
    /* one queue slot: kind selects which member is valid */
    struct ListenerMsg {
        uint32_t kind = 0;
        CovMsg cov;
        EventMsg evt;
    };
    /* ABI v6: Foreign-Device registration state (BBMD client).
       All times are on the injected clock (ns) so the deterministic
       sim drives refresh/retry exactly like wall-clock would */
    struct FdReg {
        bool active = false;        /* register() called, not dereg */
        bool pending_ack = false;   /* Register-FD awaiting Result  */
        uint32_t state = TPLC_BACNET_FD_NONE;
        struct in_addr bbmd{};      /* configured BBMD address       */
        uint16_t bbmd_port = 0;
        uint32_t ttl_sec = 0;
        uint32_t last_code = 0;     /* last BVLL Result code         */
        uint32_t ack_ip = 0;        /* BBMD addr the ACK came from   */
        uint16_t ack_port = 0;
        uint64_t next_send_ns = 0;  /* resend throttle (5 s)         */
        uint64_t next_renew_ns = 0; /* refresh at 75% TTL            */
        uint64_t last_ack_ns = 0;   /* last successful registration  */
    };
    /* ABI v7: BBMD role state.  FDT entries key on the 6-octet
       B/IP address (IPv4 + port) exactly like the wire format;
       expire_ns carries the spec grace period (TTL + 30 s) on the
       injected clock */
    struct FdEntry {
        uint32_t ip = 0;            /* network byte order           */
        uint16_t port = 0;          /* host byte order              */
        uint32_t ttl = 0;
        uint64_t expire_ns = 0;
    };
    struct BdtEntry {
        uint32_t ip = 0;
        uint16_t port = 0;
        uint32_t netmask = 0;       /* host order, echoed verbatim  */
    };
    struct Bbmd {
        bool enabled = false;
        std::vector<FdEntry> fdt;
        std::vector<BdtEntry> bdt;
        uint32_t n_fwd = 0;         /* Forwarded-NPDU sent          */
        uint32_t n_reg = 0;         /* Register-FD accepted         */
        uint32_t last_code = 0;     /* last Result code emitted     */
    };
    struct Sub {
        uint8_t invoke = 0;
        uint64_t deadline_ns = 0;
        bool finished = false;
        bool sent = false;
        TplcBacnetRespInfo info{};
    };
    struct Listener {
        int fd = -1;
        uint8_t next_invoke = 1;
        uint32_t next_sub = 1;
        std::deque<ListenerMsg> msgs;
        std::unordered_map<uint32_t, Sub> subs;
        FdReg fdreg;
        Bbmd bbmd;
    };

    int32_t listen(void*, uint16_t, uint32_t*);
    int32_t unlisten(void*, uint32_t);
    int32_t covSubscribe(void*, uint32_t, const TplcBacnetReq*,
                         uint32_t, uint32_t*);
    int32_t covSubPoll(void*, uint32_t, uint32_t,
                       TplcBacnetRespInfo*);
    int32_t covPoll(void*, uint32_t, TplcBacnetCovMsg*);
    int32_t eventPoll(void*, uint32_t, TplcBacnetEventMsg*);
    int32_t fdRegister(void*, uint32_t, const TplcBacnetPeer*,
                       uint32_t);
    int32_t fdPoll(void*, uint32_t, TplcBacnetFdMsg*);
    int32_t bbmdEnable(void*, uint32_t, uint32_t);
    int32_t bbmdPoll(void*, uint32_t, TplcBacnetBbmdMsg*);
    void fdTick(Listener& l);
    void fdResult(Listener& l, const uint8_t* d, size_t n,
                  const struct sockaddr_in& from);
    void bbmdSweep(Listener& l);
    void bbmdResult(Listener& l, const struct sockaddr_in& to,
                    uint16_t code);
    void bbmdFwdNpdu(Listener& l, const uint8_t* src6,
                     const uint8_t* npdu, size_t nn,
                     uint32_t skip_ip, uint16_t skip_port,
                     bool to_bdt);
    void handleForwarded(Listener& l, const uint8_t* d, size_t n,
                         const struct sockaddr_in& from);
    void handleBbmd(Listener& l, const uint8_t* d, size_t n,
                    uint8_t func, const struct sockaddr_in& from);
    void handleApdu(Listener& l, const uint8_t* d, size_t n,
                    size_t off, uint32_t peer_ip,
                    const struct sockaddr_in& reply_to);
    int32_t whoHas(void*, uint32_t, const TplcBacnetPeer*,
                   const uint8_t*, uint32_t, uint32_t, uint32_t);

    bool encode(Txn& t);
    void handleDatagram(Txn& t, const uint8_t* d, size_t n,
                        const struct sockaddr_in& from);
    void decodeComplexAck(Txn& t, const uint8_t* p, size_t n);
    void decodeRpmAck(Txn& t, const uint8_t* p, size_t n);
    void decodeEvtAck(Txn& t, const uint8_t* p, size_t n);
    bool encodeRpm(Txn& t, const TplcBacnetRpmReq& req);
    bool encodeEvt(Txn& t, const TplcBacnetEvtReq& req);
    void handleSegment(Txn& t, uint8_t b0, const uint8_t* p,
                       size_t n, const struct sockaddr_in& from);
    void drain(Txn& t);
    void drive(Txn& t);
    void finish(Txn& t, int32_t status);

    /* listener helpers */
    Listener* findListener(uint32_t lh);
    void drainListener(Listener& l);
    void handleListenerDatagram(Listener& l, const uint8_t* d,
                                size_t n, const struct sockaddr_in& from);
    bool decodeCovNotify(Listener& l, const uint8_t* p, size_t n,
                         uint32_t peer_ip, uint32_t msg_kind);
    bool decodeEventNotify(Listener& l, const uint8_t* p, size_t n,
                           uint32_t peer_ip, uint32_t msg_kind);
    void decodeIHave(Listener& l, const uint8_t* p, size_t n,
                     uint32_t peer_ip);
    void queueMsg(Listener& l, const CovMsg& m);
    void queueMsg(Listener& l, const EventMsg& m);
    bool sendRegisterFd(Listener& l);
    bool sendApdu(Listener& l, const TplcBacnetPeer& peer,
                  const uint8_t* apdu, size_t n);

    /* svc_ must stay the first data member: the service-table
       pointer handed to the vtable lambdas is &svc_, and self()
       recovers the BacnetService* by treating it as `this`. */
    TplcBacnetService svc_{};
    ClockFn clock_;
    void* clock_ctx_;
    std::unordered_map<uint32_t, Txn> txns_;
    std::unordered_map<uint32_t, Listener> listeners_;
    uint32_t next_handle_ = 1;
    uint32_t next_invoke_ = 1;
    uint32_t next_listener_ = 0x10000;
};

} /* namespace tplc */

#endif /* TPLC_HOST_BACNET_SERVICE_HPP */
