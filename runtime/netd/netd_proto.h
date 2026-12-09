/* netd_proto.h — framed ABI between tether-plc (in-process service
 * shims) and the tplc-netd network helper process. Binary frames
 * over a SOCK_STREAM socketpair (AF_UNIX — seccomp-safe). This is
 * an internal contract: versioned by NETD_ABI_VERSION, both sides
 * ship in the same package.
 *
 * Frame layout (little-endian, no padding):
 *   u32 len     payload bytes following this header
 *   u16 type    NETD_MSG_*
 *   u16 flags   0
 *   u32 id      job handle (0 for control frames)
 *   payload[len]
 *
 * Client (tether-plc) -> helper: HELLO, SUBMIT, FEED, FEED_END,
 * ABORT, CREDIT. Helper -> client: HELLO_ACK, META, DATA, DONE.
 *
 * Download flow control: SUBMIT carries an initial byte credit;
 * the helper sends at most that much DATA, the client tops up
 * with CREDIT as it drains. Upload: FEED/FEED_END stream the
 * request body.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_NETD_PROTO_H
#define TPLC_NETD_PROTO_H

#include <stdint.h>

#define NETD_ABI_VERSION 1u
#define NETD_MAX_FRAME (64u * 1024u)

enum netd_msg {
    NETD_MSG_HELLO     = 1,   /* u32 abi_version                    */
    NETD_MSG_SUBMIT    = 2,   /* http job spec (see below)          */
    NETD_MSG_FEED      = 3,   /* raw request-body bytes             */
    NETD_MSG_FEED_END  = 4,   /* no payload                         */
    NETD_MSG_ABORT     = 5,   /* no payload                         */
    NETD_MSG_CREDIT    = 6,   /* u32 additional download bytes      */

    NETD_MSG_WS_CONNECT = 7,  /* u32 timeout + u16 ulen + url + u32 hlen + hdrs */
    NETD_MSG_WS_SEND    = 8,  /* u8 opcode + payload bytes            */
    NETD_MSG_WS_CLOSE   = 9,  /* u16 code (optional)                  */
    NETD_MSG_SMTP_SUBMIT = 10, /* smtp job spec (see below)           */
    NETD_MSG_FTP_OPEN  = 11,  /* ftp connection spec (see below)      */
    NETD_MSG_FTP_CMD   = 12,  /* id=new txn: u32 conn + u32 tmo + str16 cmd */
    NETD_MSG_FTP_XFER  = 13,  /* id=new txn: u32 conn + u8 kind + u32 tmo + str16 path */
    NETD_MSG_FTP_CLOSE = 14,  /* id=conn, no payload                  */

    NETD_MSG_HELLO_ACK = 16,  /* u32 abi_version                    */
    NETD_MSG_META      = 17,  /* u32 http_code + u32 hlen + hdrs    */
    NETD_MSG_DATA      = 18,  /* raw response-body bytes            */
    NETD_MSG_DONE      = 19,  /* i32 result + i32 err + u32 code    */
    NETD_MSG_REJECT    = 20,  /* i32 reason (job never started)     */
    NETD_MSG_WS_READY  = 21,  /* i32 rc + u32 hlen + upgrade headers */
    NETD_MSG_WS_DATA   = 22,  /* u8 opcode + payload bytes          */
    NETD_MSG_WS_CLOSED = 23,  /* i32 reason: 0 peer-close, <0 error */
    NETD_MSG_FTP_CONN  = 24,  /* id=conn: i32 status + i32 err + u32 code */
    NETD_MSG_FTP_DONE  = 25,  /* id=txn: i32 result + i32 err + u32 code + u16 tlen + reply text */
};

/* Websocket jobs share the http job id space.  Lifecycle:
 * WS_CONNECT -> WS_READY(rc) -> WS_DATA both ways -> WS_CLOSED.
 * netd answers ping control frames itself, reassembles fragmented
 * messages (WS_DATA carries complete messages), masks outbound
 * client frames per RFC6455, and enforces a 64KiB per-message /
 * 256KiB per-connection inbound buffer cap (overflow closes the
 * connection with reason -3).  ws:// and wss:// both supported —
 * TLS terminates inside the helper. */

/* SUBMIT payload (all integers little-endian):
 *   u32 timeout_ms
 *   u32 tls_flags      (TPLC_HTTP_TLSF_*)
 *   u32 body_mode      (TPLC_HTTP_BODY_*)
 *   u32 dl_credit      initial download credit in bytes
 *   u16 method_len + method bytes       (e.g. "GET")
 *   u32 url_len    + url bytes          (full URL incl. scheme)
 *   u32 hdrs_len   + headers blob       (CRLF-separated)
 *   u32 body_len   + initial body bytes (may be 0)
 */

/* SMTP_SUBMIT payload (all integers little-endian):
   u32 timeout_ms
   u16 tls_mode        (0 none, 1 starttls, 2 implicit, 3 try)
   u16 port            (0 = scheme default)
   u32 tls_flags       (bit0 skip peer verify, bit1 skip host verify)
   then six u16-length-prefixed strings in order:
     host user pass from to subject
   The job streams its body via FEED/FEED_END exactly like an http
   upload; netd prepends the composed RFC822 header block
   (From/To/Subject/MIME-Version/Content-Type) ahead of the fed
   bytes.  Completion is the usual DONE frame whose code carries the
   last smtp reply code (CURLINFO_RESPONSE_CODE). */

/* FTP model: connections are persistent objects owning one curl easy
   handle bound to the ftp control session; transactions (cmd/xfer)
   borrow that easy handle, run one at a time per connection, then
   release it for reuse.  Conn ids and txn ids share the job id space
   but occupy distinct object tables in netd.

   FTP_OPEN payload: u32 timeout_ms + u16 port + u16 reserved
     + str16 host + str16 user + str16 pass
   netd probes the session (NOBODY) and reports FTP_CONN with
   status 1 ready / 2 error.

   FTP_CMD/FTP_XFER create a txn whose id is the frame id; the
   payload's conn field selects the connection.  Downloads stream
   back as DATA frames (credit flow control applies); uploads feed
   via FEED/FEED_END; both complete with FTP_DONE whose code is the
   final ftp reply code parsed from the control channel and whose
   text is the reply line.  ABORT with a txn id cancels it; FTP_CLOSE
   ends the connection and any active txn. */

struct netd_frame_hdr {
    uint32_t len;
    uint16_t type;
    uint16_t flags;
    uint32_t id;
};   /* 12 bytes */

#endif /* TPLC_NETD_PROTO_H */
