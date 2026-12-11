/* modbusd_proto.h — framed RPC between the in-process tplc-modbus
 * shim and the out-of-sandbox tplc-modbusd helper.
 *
 * The helper owns every Modbus transport (TCP/UDP/RTU).  RTU rides
 * Tether's modbus stack (SerialPortLink + RtuChannel + BusExecutor);
 * TCP/UDP reuse the proven ModbusService state machine.  Frames are
 * a pure RPC mirror of TplcModbusService, so the scan-facing vtable
 * and FB behavior do not change — only the process boundary moves.
 *
 * Header: u32 len, u16 type, u16 flags, u32 id.  Little-endian.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MODBUSD_PROTO_H
#define TPLC_MODBUSD_PROTO_H

#include <stdint.h>

#define MODBUSD_HDR_LEN   12u
#define MODBUSD_MAX_FRAME (64u * 1024u)
#define MODBUSD_PROTO_VERSION 1u

/* requests (shim -> helper) */
#define MODBUSD_HELLO  0x01u
#define MODBUSD_BEGIN  0x10u
#define MODBUSD_POLL   0x11u
#define MODBUSD_ABORT  0x12u

/* responses (helper -> shim) */
#define MODBUSD_HELLO_ACK 0x81u
#define MODBUSD_RESP      0x82u

/* BEGIN payload:
     u8  kind        0=tcp, 1=udp, 2=rtu
     TCP/UDP: u32 port, u32 timeout_ms, u8 unit, u8 func,
              u32 host_len + host bytes,
              u32 req_len + req PDU bytes
     RTU:     u32 baud, u32 timeout_ms, u8 unit, u8 func,
              u8 parity (0 none/1 even/2 odd), u8 databits,
              u8 stopbits,
              u32 dev_len + dev bytes,
              u32 req_len + req PDU bytes
   RESP for BEGIN: i32 rc, u32 handle
   POLL: u32 handle -> RESP i32 rc, u16 len, u8 status, u8 exc,
         then len response-PDU bytes (only when rc == TPLC_MB_OK)
   ABORT: u32 handle -> RESP i32 rc */

#endif /* TPLC_MODBUSD_PROTO_H */
