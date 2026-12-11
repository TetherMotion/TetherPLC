/* uaad_proto.h — framed RPC between the in-process tplc-opcua shim
 * and the out-of-sandbox tplc-uaad helper.
 *
 * Header: u32 len, u16 type, u16 flags, u32 id.  Little-endian.
 * Values cross as the native TplcOpcUaValue struct (same build).
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_UAAD_PROTO_H
#define TPLC_UAAD_PROTO_H

#include <stdint.h>

#define UAAD_HDR_LEN   12u
#define UAAD_MAX_FRAME (64u * 1024u)
#define UAAD_PROTO_VERSION 1u

#define UAAD_HELLO      0x01u
#define UAAD_CONNECT    0x10u /* str url -> rc, u32 handle */
#define UAAD_DISCONNECT 0x11u /* u32 handle -> rc */
#define UAAD_STATUS     0x12u /* u32 handle -> rc, i32 state */
#define UAAD_READ       0x13u /* u32 handle, str node -> rc, TplcOpcUaValue */
#define UAAD_WRITE      0x14u /* u32 handle, str node, TplcOpcUaValue -> rc */
#define UAAD_NS_INDEX   0x15u /* u32 handle, str uri -> rc, u32 index */

#define UAAD_HELLO_ACK 0x81u
#define UAAD_RESP      0x82u

#endif /* TPLC_UAAD_PROTO_H */
