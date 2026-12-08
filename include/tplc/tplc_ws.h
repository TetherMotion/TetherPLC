/* tplc_ws.h — C ABI for the tplc-ws websocket client host service.
 * Generic RFC6455 client transport: the in-process shim forwards to
 * the out-of-sandbox tplc-netd helper (curl connect-only + wire
 * codec there), so scan code never touches a network socket.  TLS
 * (wss) terminates inside the helper; verification is always on.
 *
 * Message-oriented, nonblocking: connect is asynchronous, inbound
 * messages are queued and popped scan-paced.  All calls are bounded.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_WS_H
#define TPLC_WS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_WS_ABI_VERSION 1u

/* connection states */
#define TPLC_WS_ST_CONNECTING 0
#define TPLC_WS_ST_READY      1   /* upgrade complete — traffic flows */
#define TPLC_WS_ST_CLOSED     2   /* clean or peer close              */
#define TPLC_WS_ST_ERROR      3   /* transport/handshake failure      */

/* opcodes (RFC6455) */
#define TPLC_WS_OP_TEXT 1u
#define TPLC_WS_OP_BIN  2u

#define TPLC_WS_OK       0
#define TPLC_WS_E_PARAM -1
#define TPLC_WS_E_STATE -3
#define TPLC_WS_E_FULL  -5   /* outbound queue cap — backpressure    */
#define TPLC_WS_E_NONE   1   /* recv: no message available           */

typedef uint32_t TplcWsHandle;

typedef struct TplcWsInfo {
    int32_t  state;         /* TPLC_WS_ST_*                         */
    int32_t  error;         /* helper reason code when ERROR        */
    uint32_t rx_pending;    /* complete messages queued inbound     */
    uint32_t tx_pending;    /* bytes queued outbound (approx)       */
    uint32_t reserved[4];
} TplcWsInfo;               /* 32 bytes */

typedef struct TplcWsService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;

    /* start a websocket connection.  url is ws:// or wss:// including
       path; hdrs is a CRLF-separated header blob (e.g. auth) or NULL.
       Returns a live handle or a negative error. */
    int32_t (*ws_connect)(void* svc, const char* url, const char* hdrs,
                          uint32_t timeout_ms, TplcWsHandle* out);
    /* poll state/queue levels */
    int32_t (*ws_info)(void* svc, TplcWsHandle h, TplcWsInfo* out);
    /* queue one outbound message; TPLC_WS_E_FULL when the outbound
       buffer cap is reached (caller retries next scan) */
    int32_t (*ws_send)(void* svc, TplcWsHandle h, uint32_t opcode,
                       const uint8_t* payload, uint32_t len);
    /* pop the next complete inbound message.  Returns TPLC_WS_OK and
       fills opcode/lenout (payload truncated to cap, lenout carries
       the FULL message length) or TPLC_WS_E_NONE when empty. */
    int32_t (*ws_recv)(void* svc, TplcWsHandle h, uint32_t* opcode,
                       uint8_t* buf, uint32_t cap, uint32_t* lenout);
    /* graceful close; the connection reports CLOSED afterwards */
    int32_t (*ws_close)(void* svc, TplcWsHandle h);
    /* drop state regardless of state (idempotent) */
    int32_t (*ws_abort)(void* svc, TplcWsHandle h);
} TplcWsService;

#ifdef __cplusplus
}
#endif
#endif /* TPLC_WS_H */
