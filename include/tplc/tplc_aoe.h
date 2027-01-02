/* tplc_aoe.h — C ABI for the tplc-ec-aoe EtherCAT AoE
 * (Automation over EtherCAT / ADS-over-mailbox) host service.
 * Bridges the ec.aoe.* params exposed by a Tether IO endpoint
 * (tplc-ec-pump against a real EtherCAT master; the emulated fleet
 * slaves answer AMS datagrams via their AoEHandler, and
 * fleet.aoe<N>.{in,out} params give the ST side a direct symbol
 * read/write surface).  Endpoint from TPLC_EC_IO, falling back to
 * TPLC_MOTION_IO.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_AOE_H
#define TPLC_AOE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_AOE_ABI_VERSION 1u

/* One AMS datagram is 32-byte header + ADS body.  Mailbox SMs are
   128 B by convention (6 MbxHeader + 32 AMS => <=90 B body), but
   larger-mailbox slaves allow more; the pump caps ec.aoe.req at 88
   B and ec.aoe.res at 160 B. */
#define TPLC_AOE_MAX_REQ  88u
#define TPLC_AOE_MAX_RES  160u

/* ADS service ids carried as the AMS command id: */
#define TPLC_AOE_SVC_READ_DEVICE_INFO 0x0001u
#define TPLC_AOE_SVC_READ             0x0002u
#define TPLC_AOE_SVC_WRITE            0x0003u
#define TPLC_AOE_SVC_READ_STATE       0x0004u
#define TPLC_AOE_SVC_WRITE_CONTROL    0x0005u
#define TPLC_AOE_SVC_READ_WRITE       0x0009u

/* indexGroup values used by the emulated fleet symbols
   (fleet.aoe<N>.{in,out}); SYM_VAL_* are the standard ADS groups. */
#define TPLC_AOE_GRP_AOE_IN   0x0100u
#define TPLC_AOE_GRP_AOE_OUT  0x0101u
#define TPLC_AOE_GRP_SYM_BYNAME  0xF004u
#define TPLC_AOE_GRP_SYM_BYHANDLE 0xF005u
#define TPLC_AOE_GRP_SYM_ADDR    0x40u

/* ---- service vtable ---- */
typedef struct TplcEcAoeService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;

    /* One AMS/ADS service transact (ec.aoe.op=1).
       slave    — chain index or station address (ec.aoe.slave)
       cmd      — ADS service id (TPLC_AOE_SVC_*)
       req/req_len — ADS command body after the 32-byte AMS header
       res/res_cap/res_len — reply body after the AMS header
       ams_err  — receives the AMS header errorCode (0=ok)
       invoke   — receives the invokeId used (may be NULL)
       Returns TPLC_AOE_OK on a well-formed reply. */
    int32_t (*aoe_service)(void*, uint32_t slave, uint16_t cmd,
                           const uint8_t* req, uint32_t req_len,
                           uint8_t* res, uint32_t res_cap,
                           uint32_t* res_len, uint32_t* ams_err,
                           uint32_t* invoke);

    void* reserved[5];
} TplcEcAoeService;

/* status codes */
#define TPLC_AOE_OK         0
#define TPLC_AOE_E_PARAM   -1
#define TPLC_AOE_E_NOEP    -2   /* no endpoint configured/reachable */
#define TPLC_AOE_E_IO      -3
#define TPLC_AOE_E_FAIL    -4   /* exchange ran but slave/pump failed */

#ifdef __cplusplus
}
#endif
#endif /* TPLC_AOE_H */
