/* mqttd_proto.h — framed control/data protocol between the
 * in-process tplc-mqtt shim and the out-of-sandbox tplc-mqttd
 * helper.  The helper links the same MqttService implementation
 * the legacy in-process registration used; frames are a pure RPC
 * mirror of the vtable (one request -> one response, pipelined by
 * the 32-bit id).  Length-prefixed strings/blobs, little-endian
 * fixed fields.  SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MQTTD_PROTO_H
#define TPLC_MQTTD_PROTO_H

#include <stdint.h>

/* frame header: type u16, flags u16, id u32, len u32 (payload) */
#define MQTTD_HDR_LEN 12u
#define MQTTD_MAX_FRAME (256u * 1024u)

/* ---------------- requests (shim -> helper) ---------------- */
#define MQTTD_HELLO        0x01u  /* no payload -> HELLO_ACK */
#define MQTTD_CONNECT      0x10u  /* connect spec -> RESP (rc,handle) */
#define MQTTD_DISCONNECT   0x11u  /* conn u32 */
#define MQTTD_STATUS       0x12u  /* conn u32 -> RESP rc+TplcMqttStatus */
#define MQTTD_PUBLISH      0x13u  /* conn,qos,retain + topic/payload */
#define MQTTD_SUBSCRIBE    0x14u  /* conn,qos + filter */
#define MQTTD_UNSUBSCRIBE  0x15u  /* conn + filter */
#define MQTTD_RECEIVE      0x16u  /* conn + topic_cap/payload_cap */
#define MQTTD_IS_CONNECTED 0x17u  /* conn u32 */
#define MQTTD_ABORT        0x18u  /* conn u32 */
#define MQTTD_BACKOFF      0x19u  /* conn,min,max,enable */
#define MQTTD_PUBLISH5     0x1au  /* publish + v5 props */
#define MQTTD_SUBSCRIBE5   0x1bu  /* subscribe + v5 props */
#define MQTTD_RECEIVE5     0x1cu  /* conn + caps */
#define MQTTD_JOURNAL      0x1du  /* conn,idx -> RESP rc+entry */
#define MQTTD_INFO         0x1eu  /* conn -> RESP rc+TplcMqttConnInfo */

/* ---------------- responses (helper -> shim) ---------------- */
#define MQTTD_HELLO_ACK    0x81u  /* proto version u32 */
#define MQTTD_RESP         0x82u  /* rc i32 + op-shaped payload */

#define MQTTD_PROTO_VERSION 1u

/* ---- wire shapes (all packed little-endian, strings as
   u32 len + bytes, no NUL) ----
   CONNECT payload:
     u32 port, u32 clean, u32 keepalive_s, u32 version,
     u32 connect_timeout_ms, u32 will_qos, u32 will_retain,
     u32 use_tls, u32 tls_insecure, u32 session_expiry_s,
     u32 receive_max, u32 topic_alias_max, u32 req_resp_info,
     u32 req_prob_info, u32 transport  (60 bytes fixed)
     then 9 strings in order: host, username, password, client_id,
     will_topic, tls_ca_file, tls_cert_file, tls_key_file,
     then blob will_payload (u32 len + bytes)
   RESP for CONNECT: i32 rc, u32 handle
   PUBLISH payload: u32 conn, u32 qos, u32 retain, str topic,
     blob payload
   SUBSCRIBE payload: u32 conn, u32 qos, str filter
   UNSUBSCRIBE: u32 conn, str filter
   RECEIVE payload: u32 conn, u32 topic_cap, u32 payload_cap
   RESP for RECEIVE: i32 rc (0 = message, 1 = none); when 0:
     u32 qos, u32 message_id, u32 retained, str topic, blob payload
   PUBLISH5 payload: PUBLISH fields then u32 payload_format,
     u32 message_expiry_s, str content_type, str response_topic,
     blob correlation_data, str user_properties
   SUBSCRIBE5 payload: SUBSCRIBE fields then u32 no_local,
     u32 retain_as_published, u32 retain_handling,
     u32 subscription_id, str user_properties
   RESP for RECEIVE5: like RECEIVE plus u32 payload_format,
     u32 message_expiry_s, u32 subscription_id, str content_type,
     str response_topic, str user_properties, blob correlation_data
   RESP for STATUS: i32 rc + 48-byte TplcMqttStatus
   RESP for JOURNAL: i32 rc + sizeof(TplcMqttJournalEntry) bytes
   RESP for INFO: i32 rc + sizeof(TplcMqttConnInfo) bytes
   RESP otherwise: i32 rc only
   BACKOFF: u32 conn, u32 min_ms, u32 max_ms, u32 enable */

#endif /* TPLC_MQTTD_PROTO_H */
