/* tplc_ecvoe.h — C ABI for the tplc-ecvoe EtherCAT VoE (vendor-
 * specific over EtherCAT) host service.  Bridges the ec.voe.* params
 * exposed by a Tether IO endpoint (tplc-ec-pump against a real
 * EtherCAT master; the emulated fleet answers vendorType 0x0001
 * echo / 0x0002 device-info / 0x0003 debug / 0x0004 firmware /
 * 0x0005 configuration).  Endpoint from TPLC_EC_IO, falling back to
 * TPLC_MOTION_IO.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_ECVOE_H
#define TPLC_ECVOE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_ECVOE_ABI_VERSION 1u

/* mailbox SMs are 128 bytes: 6-byte MbxHeader + 8-byte VoE header
   {u32 vendorId, u16 vendorType, u8 flags, u8 reserved} leave 114
   bytes for the opaque vendor payload. */
#define TPLC_ECVOE_MAX_PAYLOAD 114u

/* ---- service vtable ---- */
typedef struct TplcEcVoeService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;

    /* One vendor-specific request/response exchange.
       slave    — chain index or station address (ec.voe.slave)
       vtype    — VoE vendorType sub-code (ec.voe.vtype)
       req/req_len — opaque payload after the VoE header (<=114)
       res/res_cap/res_len — response payload after the VoE header;
                   res may be NULL with res_cap 0 to probe length.
       Returns TPLC_ECVOE_OK on a well-formed reply. */
    int32_t (*voe_transact)(void*, uint32_t slave, uint16_t vtype,
                            const uint8_t* req, uint32_t req_len,
                            uint8_t* res, uint32_t res_cap,
                            uint32_t* res_len);

    void* reserved[7];
} TplcEcVoeService;

/* status codes */
#define TPLC_ECVOE_OK        0
#define TPLC_ECVOE_E_PARAM  -1
#define TPLC_ECVOE_E_NOEP   -2   /* no endpoint configured/reachable */
#define TPLC_ECVOE_E_IO     -3
#define TPLC_ECVOE_E_FAIL   -4   /* exchange ran but slave/pump failed */

#ifdef __cplusplus
}
#endif
#endif /* TPLC_ECVOE_H */
