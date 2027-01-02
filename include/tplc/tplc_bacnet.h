/* tplc_bacnet.h — TplcBacnetService: nonblocking BACnet/IP client
 * (ASHRAE 135) over UDP port 47808.
 *
 * Wire format: BVLC header (type 0x81, function 0x0A unicast /
 * 0x0B broadcast, u16 length incl. header), then NPDU (version 1,
 * control octet: bit7 net-layer msg, bit5 DNET present, bit3 SNET
 * present, bit2 expecting-reply, bits0-1 network priority), then
 * the NSDU/APDU. Confirmed services use APDU type 0 (Confirmed-
 * Request) and expect Simple-ACK (2), Complex-ACK (3), Error (5),
 * Reject (6), or Abort (7); unconfirmed services use type 1.
 *
 * Supported services: Who-Is (8) / I-Am (0) discovery and the
 * confirmed ReadProperty (12) / WriteProperty (15) pair. Values
 * cross the ABI as raw application-tag payload bytes: `val_type`
 * selects the BACnet application tag (0=null, 1=boolean, 2=
 * unsigned, 3=integer, 4=real, 5=double, 6=octetString, 7=
 * characterString, 9=enumerated, 12=objectIdentifier) and `val`
 * holds the tag payload verbatim in wire byte order (e.g. REAL is
 * 4-byte big-endian IEEE-754, OBJECT IDENTIFIER is
 * (type<<22)|instance as u32 BE, UNSIGNED is minimal big-endian).
 * The service wraps/unwraps the tag framing; it does not interpret
 * payloads.
 *
 * One transaction per handle, mirroring tplc-modbus: bac_begin
 * encodes and sends the request, bac_poll drives the nonblocking
 * receive and reports progress in resp->status. All calls are
 * nonblocking; the service clock is injected by the host so
 * --sim stays deterministic.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_BACNET_H
#define TPLC_BACNET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_BACNET_ABI_VERSION 7u
#define TPLC_BACNET_SVC_NAME "tplc-bacnet"
#define TPLC_BACNET_HANDLE_INVALID 0u
#define TPLC_BACNET_PORT 47808u
#define TPLC_BACNET_MAX_VAL 256u
#define TPLC_BACNET_MAX_RESPONDERS 8u
#define TPLC_BACNET_COV_MAX_VALS 8u
#define TPLC_BACNET_COV_VAL_CAP 64u
#define TPLC_BACNET_COV_MSG_SIZE 740u

/* ReadPropertyMultiple (ABI v3): up to 4 read specs per request,
   up to 8 decoded results reported back */
#define TPLC_BACNET_RPM_MAX_SPECS   4u
#define TPLC_BACNET_RPM_MAX_RESULTS 8u
#define TPLC_BACNET_RPM_VAL_CAP     64u
#define TPLC_BACNET_RPM_MSG_SIZE    788u
#define TPLC_BACNET_RPM_F_HAS_IDX   0x01u /* spec prop_idx = array index */

/* Event/alarm query services (ABI v4): up to 4 summary records
   reported back per query */
#define TPLC_BACNET_EVT_MAX_SUMMARIES 4u
#define TPLC_BACNET_EVT_MSG_SIZE      184u
#define TPLC_BACNET_EVT_GET_ALARM_SUMMARY 3u  /* svc 3  */
#define TPLC_BACNET_EVT_ACK_ALARM         0u  /* svc 0  */
#define TPLC_BACNET_EVT_GET_EVENT_INFO   29u  /* svc 29 */
#define TPLC_BACNET_EVT_F_HAS_CURSOR 0x01u /* cur_* = resume cursor */

/* service functions */
#define TPLC_BACNET_F_WHO_IS      1u /* unconfirmed Who-Is          */
#define TPLC_BACNET_F_READ_PROP   2u /* confirmed ReadProperty      */
#define TPLC_BACNET_F_WRITE_PROP  3u /* confirmed WriteProperty     */
#define TPLC_BACNET_F_COV_SUB     4u /* SubscribeCOV via listener   */

/* request flags */
#define TPLC_BACNET_F_HAS_IDX     0x01u /* prop_idx carries an array index */
#define TPLC_BACNET_F_HAS_PRIO    0x02u /* aux0 carries write priority    */
#define TPLC_BACNET_F_HAS_RANGE   0x04u /* aux0/aux1 = who-is range      */
#define TPLC_BACNET_F_ISSUE_CONF  0x08u /* COV: issueConfirmedNotifications */

/* listener-side message kinds (kind field of the queued listener
   messages — TplcBacnetCovMsg.kind for kinds 1-3,
   TplcBacnetEventMsg.kind for kinds 4-5) */
#define TPLC_BACNET_COV_NOTIFY    1u /* UnconfirmedCOVNotification     */
#define TPLC_BACNET_COV_IHAVE     2u /* I-Have reply to Who-Has        */
#define TPLC_BACNET_COV_NOTIFY_CONF 3u /* ConfirmedCOVNotification    */
#define TPLC_BACNET_EVENT_NOTIFY     4u /* UnconfirmedEventNotification */
#define TPLC_BACNET_EVENT_NOTIFY_CONF 5u /* ConfirmedEventNotification  */

/* EventNotification (ABI v5): eventValues passes through as raw
   ASN.1 — values_tag is the NotificationParameters alternative
   number (the tag inside the ctx12 wrapper), values[] the encoded
   element verbatim */
#define TPLC_BACNET_EVENT_MSG_SIZE  264u
#define TPLC_BACNET_EVENT_VAL_CAP   128u
#define TPLC_BACNET_EVENT_F_MSG_TEXT   0x01u /* messageText present   */
#define TPLC_BACNET_EVENT_F_ACK_REQ    0x02u /* ackRequired present   */
#define TPLC_BACNET_EVENT_F_FROM_STATE 0x04u /* fromState present     */
#define TPLC_BACNET_EVENT_F_VALUES     0x08u /* eventValues present   */

/* poll status (resp->status) */
#define TPLC_BACNET_ST_PENDING   0 /* still waiting for a response  */
#define TPLC_BACNET_ST_OK        1 /* request satisfied             */
#define TPLC_BACNET_ST_TIMEOUT   2 /* no response before timeout    */
#define TPLC_BACNET_ST_ERROR     3 /* BACnet Error/Reject/Abort APDU */
#define TPLC_BACNET_ST_BADRESP   4 /* malformed/unrelated datagram  */

/* service return codes (bac_begin/bac_poll/bac_abort) */
#define TPLC_BACNET_OK        0
#define TPLC_BACNET_E_PARAM  -1
#define TPLC_BACNET_E_IO     -2
#define TPLC_BACNET_E_STATE  -3   /* bad handle                          */
#define TPLC_BACNET_E_RANGE  -4   /* request out of range                */
#define TPLC_BACNET_E_NOMSG   1   /* cov_poll: listener queue empty      */

typedef struct TplcBacnetPeer {
    char     host[16];      /* dotted-quad IPv4 or "255.255.255.255"
                               for broadcast Who-Is; "" = broadcast */
    uint16_t port;          /* 0 = TPLC_BACNET_PORT                 */
    uint16_t reserved;
} TplcBacnetPeer;

/* one request; all fields fixed at bac_begin. For WHO_IS the
   object/property fields are unused; aux0/aux1 carry the optional
   device-instance range when F_HAS_RANGE is set (0xFFFFFFFF =
   absent bound is not needed — the flag gates both bounds).
   For WRITE_PROP val_type/val describe the propertyValue; aux0
   is the optional priority when F_HAS_PRIO is set. */
typedef struct TplcBacnetReq {
    uint32_t func;                          /* TPLC_BACNET_F_*     */
    TplcBacnetPeer peer;
    uint32_t obj_type;      /* BACnet object type, e.g. device=8,
                               analogInput=0, analogValue=2,
                               binaryValue=5                          */
    uint32_t obj_inst;      /* object instance 0..4194303            */
    uint32_t prop_id;       /* property identifier, e.g. 85 =
                               present-value, 77 = object-name        */
    uint32_t prop_idx;      /* array index when F_HAS_IDX            */
    uint32_t val_type;      /* app tag for WRITE_PROP value          */
    uint32_t flags;         /* TPLC_BACNET_F_HAS_*                   */
    uint32_t aux0;          /* write priority / who-is range low     */
    uint32_t aux1;          /* who-is range high                     */
    uint16_t val_len;       /* payload bytes in val[], <=256         */
    uint16_t timeout_ms;    /* 0 = 1000 ms default                   */
    uint8_t  val[TPLC_BACNET_MAX_VAL];
} TplcBacnetReq;

/* poll output: scalar state only (fixed 64-byte layout). The
   value payload and who-is responder table are copied into caller
   buffers by bac_poll — see its signature. For READ_PROP the
   Complex-ACK value lands in val_type/val; for WHO_IS each I-Am
   fills dev_id[i] = (type<<22)|instance and dev_ip[i*4..i*4+3]
   the responder IPv4 address. */
typedef struct TplcBacnetRespInfo {
    int32_t  status;        /* TPLC_BACNET_ST_*                      */
    uint32_t service;       /* echoed service choice / apdu detail   */
    uint32_t apdu_type;     /* last APDU type seen (0..15)           */
    uint32_t obj_type;      /* read-ack object type                  */
    uint32_t obj_inst;
    uint32_t prop_id;
    uint32_t val_type;      /* app tag number of returned value      */
    uint32_t val_len;       /* bytes available in the val buffer     */
    uint32_t dev_count;     /* who-is: responders collected          */
    uint32_t dev_vendor;    /* last responder's vendor id            */
    uint32_t dev_max_apdu;
    uint32_t dev_seg;
    uint32_t reserved[4];
} TplcBacnetRespInfo;         /* 64 bytes                            */

typedef uint32_t TplcBacnetHandle;

/* ---- listener-side messages (ABI v2) ----
   A listener handle owns a persistent nonblocking UDP socket.
   SubscribeCOV requests are sent FROM that socket so devices
   learn where to push notifications; unconfirmed traffic
   (COV-Notification, I-Have) and confirmed COV-Notification
   requests arriving on it are decoded into a queue drained by
   bac_cov_poll — confirmed notifications are acknowledged with a
   Simple-ACK (or Reject) back to the sender. */

typedef struct TplcBacnetCovVal {
    uint32_t prop_id;       /* BACnet property identifier          */
    uint32_t prop_idx;      /* array index, 0xFFFFFFFF = absent     */
    uint32_t val_type;      /* application tag number of value      */
    uint16_t val_len;       /* payload bytes in val[]               */
    uint16_t reserved;
    uint8_t  val[TPLC_BACNET_COV_VAL_CAP];
} TplcBacnetCovVal;         /* 80 bytes */

typedef struct TplcBacnetCovMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetCovMsg) on input     */
    uint32_t kind;          /* TPLC_BACNET_COV_NOTIFY / _IHAVE /
                               _COV_NOTIFY_CONF                 */
    uint32_t process_id;    /* subscriberProcessIdentifier echo      */
    uint32_t initiator;     /* packed (type<<22)|inst: device for
                               IHAVE, monitored device for NOTIFY    */
    uint32_t monitored;     /* packed object id of monitored object  */
    uint32_t time_remaining;/* seconds until subscription lapses      */
    uint32_t peer_ip;       /* sender IPv4, network byte order       */
    uint32_t nvals;         /* property values available (may exceed
                               the 8-slot copy)                       */
    uint32_t name_len;      /* I-Have object name length, else 0     */
    char     name[64];      /* I-Have object name (ANSI, no NUL req) */
    TplcBacnetCovVal vals[TPLC_BACNET_COV_MAX_VALS];
} TplcBacnetCovMsg;         /* 740 bytes */

/* ---- ReadPropertyMultiple (ABI v3) ----
   bac_rpm_begin sends a confirmed ReadPropertyMultiple (service
   14): each spec is one ReadAccessSpecification carrying a single
   propertyReference.  bac_rpm_poll drives the transaction like
   bac_poll; on ST_OK the Complex-ACK result list is copied into
   msg->results (up to the slots the caller's struct_size allows,
   n_results reports the total decoded).  bac_abort releases the
   handle mid-flight, same as bac_begin transactions. */

typedef struct TplcBacnetRpmSpec {
    uint32_t obj_type;      /* BACnet object type, e.g. device=8 */
    uint32_t obj_inst;      /* object instance 0..4194303         */
    uint32_t prop_id;       /* property identifier, e.g. 85       */
    uint32_t prop_idx;      /* array index when flags & _HAS_IDX  */
    uint32_t flags;         /* TPLC_BACNET_RPM_F_*                */
} TplcBacnetRpmSpec;        /* 20 bytes */

typedef struct TplcBacnetRpmReq {
    TplcBacnetPeer peer;    /* target device                      */
    uint32_t n_specs;       /* 1..TPLC_BACNET_RPM_MAX_SPECS       */
    uint32_t timeout_ms;    /* 0 = 1000 ms default                */
    TplcBacnetRpmSpec specs[TPLC_BACNET_RPM_MAX_SPECS];
} TplcBacnetRpmReq;         /* 108 bytes */

typedef struct TplcBacnetRpmResult {
    uint32_t obj_type;      /* echoed objectIdentifier            */
    uint32_t obj_inst;
    uint32_t prop_id;       /* echoed propertyIdentifier          */
    uint32_t prop_idx;      /* echoed index, 0xFFFFFFFF = absent  */
    uint32_t err_class;     /* nonzero = propertyAccessError;     */
    uint32_t err_code;      /*   both hold the BACnet error enums */
    uint32_t val_type;      /* app tag of the returned value      */
    uint32_t val_len;       /* bytes in val[]                     */
    uint8_t  val[TPLC_BACNET_RPM_VAL_CAP];
} TplcBacnetRpmResult;      /* 96 bytes */

typedef struct TplcBacnetRpmMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetRpmMsg) on input   */
    int32_t  status;        /* TPLC_BACNET_ST_*                   */
    uint32_t service;       /* echoed service choice (14)         */
    uint32_t apdu_type;     /* last APDU type seen                */
    uint32_t n_results;     /* results decoded (may exceed slots) */
    TplcBacnetRpmResult results[TPLC_BACNET_RPM_MAX_RESULTS];
} TplcBacnetRpmMsg;         /* 788 bytes */

/* ---- event/alarm query services (ABI v4) ----
   bac_evt_begin opens a transaction for one of three confirmed
   services selected by req->service:
     TPLC_BACNET_EVT_GET_ALARM_SUMMARY (3) — empty request,
       Complex-ACK carries listOfAlarmSummaries;
     TPLC_BACNET_EVT_GET_EVENT_INFO (29) — optional resume cursor
       (flags & TPLC_BACNET_EVT_F_HAS_CURSOR, cur_type/cur_inst =
       lastReceivedObjectIdentifier), Complex-ACK carries
       listOfEventSummaries + moreEvents;
     TPLC_BACNET_EVT_ACK_ALARM (0) — AcknowledgeAlarm write-style
       request (proc_id, obj_type/obj_inst, event_state, tod,
       source), answered by a Simple-ACK: n_summaries stays 0.
   bac_evt_poll drives the transaction like bac_rpm_poll; on
   ST_OK the decoded summary list is copied into msg->summaries
   (up to the slots the caller's struct_size allows, n_summaries
   reports the total decoded).  bac_abort releases the handle
   mid-flight. */

typedef struct TplcBacnetEvtReq {
    TplcBacnetPeer peer;    /* target device                      */
    uint32_t service;       /* TPLC_BACNET_EVT_*                 */
    uint32_t timeout_ms;    /* 0 = 1000 ms default                */
    /* AcknowledgeAlarm request fields (service == _ACK_ALARM):
       acknowledgingProcessIdentifier, eventObjectIdentifier,
       eventStateAcknowledged, timestamp/timeOfAcknowledgment as
       BACnet Time-of-day packed hh<<24|mm<<16|ss<<8|cs (the 'time'
       TimeStamp choice; 0 = midnight), acknowledgmentSource */
    uint32_t proc_id;
    uint32_t obj_type;
    uint32_t obj_inst;
    uint32_t event_state;
    uint32_t tod;
    uint32_t src_len;       /* acknowledgmentSource length <=31   */
    uint32_t flags;         /* TPLC_BACNET_EVT_F_*                */
    char     source[32];
    /* GetEventInformation resume cursor (flags & _HAS_CURSOR) */
    uint32_t cur_type;
    uint32_t cur_inst;
} TplcBacnetEvtReq;          /* 96 bytes */

typedef struct TplcBacnetEvtSummary {
    uint32_t obj_type;      /* objectIdentifier of the event obj  */
    uint32_t obj_inst;
    uint32_t event_state;   /* alarmState/eventState enumerated   */
    uint32_t acked;         /* acknowledgedTransitions bitstring:
                               payload octets packed big-endian,
                               bit0 of the first octet = the first
                               transition (to-offnormal)          */
    uint32_t notify_type;   /* GetEventInformation only;
                               0xFFFFFFFF = absent (alarm summary) */
    uint32_t event_enable;  /* same absent convention             */
    uint32_t n_timestamps;  /* eventTimestamps decoded count      */
    uint32_t timestamp;     /* first timestamp: 'time' choice as
                               hh<<24|mm<<16|ss<<8|cs, 'sequence'
                               choice as the number, datetime
                               choice reported as 0               */
    uint32_t n_priorities;  /* eventPriorities decoded count      */
    uint32_t priority;      /* first priority value               */
} TplcBacnetEvtSummary;     /* 40 bytes */

typedef struct TplcBacnetEvtMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetEvtMsg) on input   */
    int32_t  status;        /* TPLC_BACNET_ST_*                   */
    uint32_t service;       /* echoed service choice              */
    uint32_t apdu_type;     /* last APDU type seen                */
    uint32_t n_summaries;   /* summaries decoded (may exceed
                               slots)                             */
    uint32_t more_events;   /* GetEventInformation moreEvents flag;
                               0 for the other services            */
    TplcBacnetEvtSummary summaries[TPLC_BACNET_EVT_MAX_SUMMARIES];
} TplcBacnetEvtMsg;         /* 184 bytes */

/* ---- EventNotification (ABI v5) ----
   Unconfirmed (unconfirmed svc 3) and Confirmed (confirmed svc 2)
   EventNotification APDUs arriving on a listener socket are
   decoded into the same queue bac_cov_poll drains; bac_event_poll
   pops the event-kind messages (kinds 4/5).  Confirmed
   notifications are acknowledged with a Simple-ACK (or Reject)
   back to the sender.  eventValues is passed through uninterpreted:
   values_tag is the NotificationParameters alternative number and
   values[] holds the encoded choice element (open..close markers
   included for constructed alternatives). */

typedef struct TplcBacnetEventMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetEventMsg) on input  */
    uint32_t kind;          /* TPLC_BACNET_EVENT_NOTIFY / _CONF     */
    uint32_t peer_ip;       /* sender IPv4, network byte order      */
    uint32_t process_id;    /* processIdentifier                    */
    uint32_t initiator;     /* initiatingDeviceIdentifier, packed
                               (type<<22)|inst                     */
    uint32_t event_obj;     /* eventObjectIdentifier, packed        */
    uint32_t timestamp;     /* TimeStamp: 'time' choice packed
                               hh<<24|mm<<16|ss<<8|cs, 'sequence'
                               choice as the number, datetime 0     */
    uint32_t ts_kind;       /* 0=time 1=sequenceNumber 2=datetime
                               3=absent                              */
    uint32_t notify_class;  /* notificationClass                    */
    uint32_t priority;      /* priority                             */
    uint32_t event_type;    /* EventType enumerated                 */
    uint32_t notify_type;   /* NotifyType enumerated                */
    uint32_t from_state;    /* EventState, 0xFFFFFFFF = absent       */
    uint32_t to_state;      /* EventState                           */
    uint32_t flags;         /* TPLC_BACNET_EVENT_F_*                */
    uint32_t msg_text_len;  /* messageText length, else 0           */
    char     msg_text[64];  /* messageText (ANSI, no NUL required)  */
    uint32_t values_tag;    /* NotificationParameters alternative,
                               0xFFFFFFFF = absent                  */
    uint32_t values_len;    /* encoded bytes in values[]            */
    uint8_t  values[TPLC_BACNET_EVENT_VAL_CAP];
} TplcBacnetEventMsg;       /* 264 bytes */

/* ---- Foreign Device registration (ABI v6) ----
   bac_fd_register turns a listener into a BACnet/IP Foreign
   Device client of a BBMD: it sends Register-FD (BVLL func 5) with
   the given TTL, refreshes before expiry, and accepts
   Forwarded-NPDU datagrams (BVLL func 4) from the BBMD — the inner
   NPDU is demuxed through the normal listener path, so queued
   COV/EventNotification messages and confirmed-service
   Simple-ACKs work unchanged (acks go to the embedded source
   address).  ttl_sec == 0 unregisters (Register-FD TTL 0). */

#define TPLC_BACNET_FD_NONE     0u /* not registered / unregistered  */
#define TPLC_BACNET_FD_PENDING  1u /* Register-FD sent, no ACK yet   */
#define TPLC_BACNET_FD_OK       2u /* registered, ACK received       */
#define TPLC_BACNET_FD_ERR      3u /* ACK rejected or registration
                                      lapsed; retrying             */

typedef struct TplcBacnetFdMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetFdMsg) on input   */
    uint32_t state;         /* TPLC_BACNET_FD_*                  */
    uint32_t bbmd_ip;       /* configured BBMD IPv4, network
                               byte order                        */
    uint32_t bbmd_port;     /* configured BBMD port             */
    uint32_t ttl_sec;       /* configured TTL                   */
    uint32_t renew_ms;     /* ms until next refresh (state OK),
                               else 0                            */
    uint32_t last_code;     /* last BVLL Result code seen,
                               0 = none                           */
} TplcBacnetFdMsg;          /* 28 bytes */

/* ---- BBMD role (ABI v7) ----
   bac_bbmd_enable turns a listener into a Broadcast Management
   Device (ASHRAE 135 Annex J): it answers Register-FD (BVLL func
   5) into a Foreign Device Table with the spec TTL+30 s grace,
   serves Read-FDT/Delete-FDT-Entry and the BDT pair
   (Write/Read-Broadcast-Distribution-Table), accepts
   Distribute-Broadcast-To-Network from registered FDs, and fans
   every local or received broadcast NPDU out to the FDT and BDT
   peers as Forwarded-NPDU (BVLL func 4).  enable == 0 disables;
   tables persist across toggles.  bac_bbmd_poll fills msg with
   live counters — call it each scan while enabled is not
   required; state advances on inbound traffic. */

typedef struct TplcBacnetBbmdMsg {
    uint32_t struct_size;   /* sizeof(TplcBacnetBbmdMsg) on input */
    uint32_t enabled;       /* 0/1 mirror of the enable state     */
    uint32_t n_fd;          /* live FDT entries                    */
    uint32_t n_bdt;         /* BDT entries                         */
    uint32_t n_fwd;         /* Forwarded-NPDU datagrams sent       */
    uint32_t n_reg;         /* Register-FD accepted (not deletes)  */
    uint32_t last_code;     /* last BVLL Result code emitted       */
} TplcBacnetBbmdMsg;        /* 28 bytes */

typedef struct TplcBacnetService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;
    /* open a transaction: encode + queue the request datagram.
       Returns TPLC_BACNET_OK and a live handle, or a negative
       code for bad parameters. */
    int32_t (*bac_begin)(void* svc, const TplcBacnetReq* req,
                         TplcBacnetHandle* out);
    /* drain pending datagrams for the handle, match responses,
       and fill info with the latest scalar state. The value
       payload is copied into val (up to val_cap bytes; val_len in
       info reports the full length even when truncated), and the
       who-is responder table into dev_ids/dev_ips (up to
       dev_cap entries each; dev_count reports the total seen).
       Any buffer may be NULL to skip that copy. Always returns
       TPLC_BACNET_OK on a live handle; info->status reports
       PENDING/OK/TIMEOUT/ERROR. */
    int32_t (*bac_poll)(void* svc, TplcBacnetHandle h,
                        TplcBacnetRespInfo* info,
                        uint8_t* val, uint32_t val_cap,
                        uint32_t* dev_ids, uint8_t* dev_ips,
                        uint32_t dev_cap);
    int32_t (*bac_abort)(void* svc, TplcBacnetHandle h);

    /* ---- listener surface (ABI v2) ----
       bac_listen opens a persistent UDP socket (port 0 = ephemeral)
       and returns a listener handle in a separate namespace from
       transaction handles.  bac_unlisten closes it and drops all
       pending subscriptions/messages. */
    int32_t (*bac_listen)(void* svc, uint16_t port,
                          uint32_t* out_lh);
    int32_t (*bac_unlisten)(void* svc, uint32_t lh);

    /* bac_cov_subscribe sends a confirmed SubscribeCOV (service 5)
       from the listener socket.  req->func must be
       TPLC_BACNET_F_COV_SUB; peer = target device, obj_type/
       obj_inst = monitored object, aux0 = lifetime seconds
       (0 = cancel the subscription: only the mandatory params are
       sent), flags TPLC_BACNET_F_ISSUE_CONF = issueConfirmed-
       Notifications.  out_sub receives a subscription handle for
       bac_cov_sub_poll; timeout_ms bounds the Simple-ACK wait
       (0 = 1000 ms). */
    int32_t (*bac_cov_subscribe)(void* svc, uint32_t lh,
                                 const TplcBacnetReq* req,
                                 uint32_t timeout_ms,
                                 uint32_t* out_sub);
    /* bac_cov_sub_poll drives one pending subscription to its
       terminal state; info->status uses the TPLC_BACNET_ST_*
       codes.  The subscription handle is released once a terminal
       status has been reported. */
    int32_t (*bac_cov_sub_poll)(void* svc, uint32_t lh,
                                uint32_t sub,
                                TplcBacnetRespInfo* info);

    /* bac_cov_poll pops the next queued listener message into msg
       (fields beyond msg->struct_size are untouched).  Returns
       TPLC_BACNET_OK with a message, TPLC_BACNET_E_NOMSG when the
       queue is empty, or a negative error for a bad handle. */
    int32_t (*bac_cov_poll)(void* svc, uint32_t lh,
                            TplcBacnetCovMsg* msg);

    /* bac_who_has sends an unconfirmed Who-Has (service 7) from the
       listener socket: name/name_len is the objectName search
       (name_len 0 = match all objects on answering devices),
       aux range via lo/hi (lo > hi or lo == 0xFFFFFFFF = no
       device-instance bound).  I-Have replies queue for
       bac_cov_poll as TPLC_BACNET_COV_IHAVE. */
    int32_t (*bac_who_has)(void* svc, uint32_t lh,
                           const TplcBacnetPeer* peer,
                           const uint8_t* name, uint32_t name_len,
                           uint32_t lo, uint32_t hi);

    /* ---- ReadPropertyMultiple (ABI v3) ----
       bac_rpm_begin opens a transaction for a confirmed
       ReadPropertyMultiple request; returns TPLC_BACNET_OK and a
       handle in the same namespace as bac_begin (bac_abort and
       bac_poll's lifecycle apply, bac_rpm_poll for the result
       list). */
    int32_t (*bac_rpm_begin)(void* svc, const TplcBacnetRpmReq* req,
                             TplcBacnetHandle* out);
    /* bac_rpm_poll drives the transaction and fills msg with the
       latest scalar status plus, once terminal, the decoded
       result list (fields beyond msg->struct_size untouched).
       Always returns TPLC_BACNET_OK on a live handle. */
    int32_t (*bac_rpm_poll)(void* svc, TplcBacnetHandle h,
                            TplcBacnetRpmMsg* msg);

    /* ---- event/alarm query services (ABI v4) ----
       bac_evt_begin opens a transaction for GetAlarmSummary (3),
       GetEventInformation (29), or AcknowledgeAlarm (0); returns
       TPLC_BACNET_OK and a handle in the same namespace as
       bac_begin (bac_abort and the bac_*_poll lifecycle apply). */
    int32_t (*bac_evt_begin)(void* svc, const TplcBacnetEvtReq* req,
                             TplcBacnetHandle* out);
    /* bac_evt_poll drives the transaction and fills msg with the
       latest scalar status plus, once terminal, the decoded
       summary list (fields beyond msg->struct_size untouched).
       Always returns TPLC_BACNET_OK on a live handle. */
    int32_t (*bac_evt_poll)(void* svc, TplcBacnetHandle h,
                            TplcBacnetEvtMsg* msg);

    /* ---- EventNotification (ABI v5) ----
       bac_event_poll pops the next queued EventNotification
       message into msg (fields beyond msg->struct_size untouched).
       Returns TPLC_BACNET_OK with a message,
       TPLC_BACNET_E_NOMSG when the event queue is empty, or a
       negative error for a bad handle.  COV/I-Have messages stay
       on bac_cov_poll — the two polls drain independent FIFO
       streams from the same listener. */
    int32_t (*bac_event_poll)(void* svc, uint32_t lh,
                              TplcBacnetEventMsg* msg);

    /* ---- Foreign Device registration (ABI v6) ----
       bac_fd_register sends Register-FD to bbmd (peer.port 0 =
       47808) with ttl_sec; ttl_sec == 0 sends the unregister
       form.  bac_fd_poll drives the registration state machine —
       it must be called regularly (each scan) while registered so
       ACKs are collected and refreshes go out before the TTL
       lapses; it fills msg with the current state (fields beyond
       msg->struct_size untouched).  Always returns
       TPLC_BACNET_OK on a live listener handle. */
    int32_t (*bac_fd_register)(void* svc, uint32_t lh,
                               const TplcBacnetPeer* bbmd,
                               uint32_t ttl_sec);
    int32_t (*bac_fd_poll)(void* svc, uint32_t lh,
                           TplcBacnetFdMsg* msg);

    /* ---- BBMD role (ABI v7) ----
       bac_bbmd_enable(lh, enable) toggles the BBMD role on a
       listener; bac_bbmd_poll fills msg with the table sizes and
       counters (fields beyond msg->struct_size untouched).
       Always returns TPLC_BACNET_OK on a live listener handle. */
    int32_t (*bac_bbmd_enable)(void* svc, uint32_t lh,
                               uint32_t enable);
    int32_t (*bac_bbmd_poll)(void* svc, uint32_t lh,
                             TplcBacnetBbmdMsg* msg);
} TplcBacnetService;

#ifdef __cplusplus
}
#endif

#endif /* TPLC_BACNET_H */
