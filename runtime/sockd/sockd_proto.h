/* sockd_proto.h — framed RPC between the in-process tplc-net shim
 * and the out-of-sandbox tplc-sockd helper.
 *
 * The helper owns every AF_INET socket (FB_Socket TCP/UDP and ADS's
 * transport).  Frames mirror TplcNetService one op at a time; the
 * scan-facing nonblocking begin/poll contract is unchanged.
 *
 * Header: u32 len, u16 type, u16 flags, u32 id.  Little-endian.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_SOCKD_PROTO_H
#define TPLC_SOCKD_PROTO_H

#include <stdint.h>

#define SOCKD_HDR_LEN   12u
#define SOCKD_MAX_FRAME (64u * 1024u)
#define SOCKD_PROTO_VERSION 1u

/* requests (shim -> helper) */
#define SOCKD_HELLO            0x01u
#define SOCKD_TCP_CONNECT      0x10u /* str host, u16 port -> rc, u32 handle */
#define SOCKD_TCP_CONNECT_POLL 0x11u /* u32 handle -> rc */
#define SOCKD_TCP_LISTEN       0x12u /* str host, u16 port -> rc, u32 handle */
#define SOCKD_TCP_ACCEPT       0x13u /* u32 listener -> rc, u32 handle */
#define SOCKD_TCP_SEND         0x14u /* u32 handle, blob -> rc, u32 done */
#define SOCKD_TCP_RECV         0x15u /* u32 handle, u32 cap -> rc, u32 done, blob */
#define SOCKD_TCP_CLOSE        0x16u /* u32 handle -> rc */
#define SOCKD_UDP_BIND         0x17u /* str host, u16 port -> rc, u32 handle */
#define SOCKD_UDP_SENDTO       0x18u /* u32 handle, str host, u16 port, blob -> rc, u32 done */
#define SOCKD_UDP_RECVFROM     0x19u /* u32 handle, u32 cap -> rc, u32 done, str from, u16 port, blob */
#define SOCKD_UDP_CLOSE        0x1Au /* u32 handle -> rc */

/* responses (helper -> shim) */
#define SOCKD_HELLO_ACK 0x81u
#define SOCKD_RESP      0x82u

#endif /* TPLC_SOCKD_PROTO_H */
