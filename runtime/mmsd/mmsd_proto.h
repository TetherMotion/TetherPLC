/* mmsd_proto.h — framed RPC between the in-process tplc-iec61850
 * shim and the out-of-sandbox tplc-mmsd helper.
 *
 * Header: u32 len, u16 type, u16 flags, u32 id.  Little-endian.
 * Fixed structs (status/RCB/control event) cross as their native
 * TplcIec61850* bytes (same build).  SPDX-License-Identifier:
 * Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MMSD_PROTO_H
#define TPLC_MMSD_PROTO_H

#include <stdint.h>

#define MMSD_HDR_LEN   12u
#define MMSD_MAX_FRAME (256u * 1024u)
#define MMSD_PROTO_VERSION 1u

#define MMSD_HELLO         0x01u
#define MMSD_CONNECT       0x10u /* str host, u32 port -> rc, u32 handle */
#define MMSD_CLOSE         0x11u /* u32 handle -> rc */
#define MMSD_STATUS        0x12u /* u32 handle -> rc, raw status */
#define MMSD_READ          0x13u /* u32 h, str domain, str item, u32 cap -> rc, blob */
#define MMSD_WRITE         0x14u /* u32 h, str domain, str item, blob -> rc */
#define MMSD_NAMELIST      0x15u /* u32 h, str domain, u32 cap -> rc, blob */
#define MMSD_RCB_GET       0x16u /* u32 h, str ref -> rc, raw rcb */
#define MMSD_RCB_SET       0x17u /* u32 h, str ref, u32 flags -> rc */
#define MMSD_REPORT_POLL   0x18u /* u32 h, u32 cap -> rc, blob */
#define MMSD_CONTROL       0x19u /* u32 h, str obj, u32 action, str ctl, u32 cap -> rc, blob */
#define MMSD_CONTROL_POLL  0x1Au /* u32 h -> rc, raw ctl */
#define MMSD_DS_READ       0x1Bu /* u32 h, str ds, u32 cap -> rc, blob */
#define MMSD_DS_DIRECTORY  0x1Cu /* u32 h, str ds, u32 cap -> rc, blob */
#define MMSD_DS_WRITE      0x1Du /* u32 h, str ds, blob -> rc */
#define MMSD_DS_CREATE     0x1Eu /* u32 h, str ds, blob -> rc */
#define MMSD_DS_DELETE     0x1Fu /* u32 h, str ds -> rc */

#define MMSD_HELLO_ACK 0x81u
#define MMSD_RESP      0x82u

#endif /* TPLC_MMSD_PROTO_H */
