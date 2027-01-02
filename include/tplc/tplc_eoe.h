/* tplc_eoe.h — C ABI for the tplc-ec-eoe EtherCAT EoE (Ethernet over
 * EtherCAT) host service.  Bridges the ec.eoe.* params exposed by a
 * Tether IO endpoint (tplc-ec-pump against a real EtherCAT master;
 * the emulated fleet slaves reassemble slave->master frames and
 * accept master->slave frame injection via fleet.eoe<N>.*).  Endpoint
 * from TPLC_EC_IO, falling back to TPLC_MOTION_IO.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_EOE_H
#define TPLC_EOE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_EOE_ABI_VERSION 1u

/* service payload after the 4-byte EoE frameinfo header must fit the
   mailbox SM (128 B convention: 6 MbxHeader + 4 EoE hdr => 118, but
   larger-mailbox slaves allow more; the pump caps ec.eoe.req at 240). */
#define TPLC_EOE_MAX_PAYLOAD 240u
/* Ethernet frame without FCS. */
#define TPLC_EOE_MAX_FRAME   1518u

/* EoE frame types (ETG.1000.6 frameinfo1 low nibble).  The service
   requests accepted by eoe_service(): */
#define TPLC_EOE_CMD_SET_IP     0x02u  /* + response 0x03 */
#define TPLC_EOE_CMD_SET_FILTER 0x04u  /* + response 0x05 */
#define TPLC_EOE_CMD_GET_IP     0x06u  /* + response 0x07 */
#define TPLC_EOE_CMD_GET_FILTER 0x08u  /* + response 0x09 */

/* ---- service vtable ---- */
typedef struct TplcEcEoeService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;

    /* EoE service transact (op=1).
       slave    — chain index or station address (ec.eoe.slave)
       cmd      — request type (TPLC_EOE_CMD_*); port — port nibble
       req/req_len — service params after the 4-byte EoE header
       res/res_cap/res_len — reply params after the 4-byte EoE header
       sres     — receives the u16 EoE result code (0=success)
       Returns TPLC_EOE_OK on a well-formed reply. */
    int32_t (*eoe_service)(void*, uint32_t slave, uint8_t cmd,
                           uint8_t port,
                           const uint8_t* req, uint32_t req_len,
                           uint8_t* res, uint32_t res_cap,
                           uint32_t* res_len, uint16_t* sres);

    /* Master->slave Ethernet frame TX (op=2): fragments `frame`
       into FRAGMENT_DATA PDUs on SM0 (fire-and-forget — no reply
       is expected).  frags may be NULL. */
    int32_t (*eoe_tx)(void*, uint32_t slave,
                      const uint8_t* frame, uint32_t frame_len,
                      uint32_t* frags);

    /* Slave->master Ethernet frame RX: polls SM1 until a complete
       reassembled frame arrives or timeout_ms elapses.
       Returns TPLC_EOE_OK with frame_len set, or TPLC_EOE_E_TIMEOUT
       when nothing completed in time. */
    int32_t (*eoe_rx)(void*, uint32_t slave,
                      uint8_t* frame, uint32_t frame_cap,
                      uint32_t* frame_len, uint32_t timeout_ms);

    void* reserved[5];
} TplcEcEoeService;

/* status codes */
#define TPLC_EOE_OK         0
#define TPLC_EOE_E_PARAM   -1
#define TPLC_EOE_E_NOEP    -2   /* no endpoint configured/reachable */
#define TPLC_EOE_E_IO      -3
#define TPLC_EOE_E_FAIL    -4   /* exchange ran but slave/pump failed */
#define TPLC_EOE_E_TIMEOUT -5

#ifdef __cplusplus
}
#endif
#endif /* TPLC_EOE_H */
