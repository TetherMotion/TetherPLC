/* tplc_http.h — TplcHttpService: generic nonblocking HTTP(S)
 * client. The actual request handling (TCP, TLS, chunked
 * encoding, redirects) runs OUTSIDE the PLC process sandbox in
 * the tplc-netd helper linked against libcurl; this service is
 * the in-process shim over the framed netd ABI. Network access
 * stays possible when the scan process is seccomp-confined to
 * AF_UNIX, and a vulnerability in the TLS/HTTP stack cannot
 * corrupt the scan.
 *
 * Model: http_begin starts one request (method + URL + headers +
 * streaming body). The caller feeds the request body with
 * http_feed/http_feed_finish (mirroring tplc-smtp); the response
 * metadata (status line, headers) and the response body stream
 * out through repeated http_poll calls — each poll copies
 * response headers once they arrive and drains up to val_cap
 * body bytes (info.chunk). One transaction per handle; handles
 * are independent and may run concurrently.
 *
 * Redirects are NOT followed automatically: a 3xx surfaces as a
 * normal terminal status with the Location header in the header
 * capture — the PLC program decides. TLS verification is on by
 * default for https:// URLs; tls_flags relax it for test rigs.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HTTP_H
#define TPLC_HTTP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TPLC_HTTP_ABI_VERSION 1u
#define TPLC_HTTP_SVC_NAME "tplc-http"
#define TPLC_HTTP_MAX_URL 256u
#define TPLC_HTTP_MAX_HDR 1024u  /* request/response header blob cap */
#define TPLC_HTTP_MAX_METHOD 8u

typedef uint32_t TplcHttpHandle;

/* txn status (http_poll info->status) */
#define TPLC_HTTP_ST_PENDING 0
#define TPLC_HTTP_ST_OK      1   /* terminal: response complete     */
#define TPLC_HTTP_ST_FAIL    2   /* terminal: server error 4xx/5xx  */
#define TPLC_HTTP_ST_TIMEOUT 3
#define TPLC_HTTP_ST_ERROR   4   /* transport/TLS failure           */
#define TPLC_HTTP_ST_MORE    5   /* response body still streaming   */

/* service return codes */
#define TPLC_HTTP_OK       0
#define TPLC_HTTP_E_PARAM  -1
#define TPLC_HTTP_E_IO     -2
#define TPLC_HTTP_E_STATE  -3
#define TPLC_HTTP_E_BUSY   -4
#define TPLC_HTTP_E_RANGE  -5

/* tls_flags bits */
#define TPLC_HTTP_TLSF_SKIP_PEER_VERIFY 1u
#define TPLC_HTTP_TLSF_SKIP_HOST_VERIFY 2u

/* request body mode */
#define TPLC_HTTP_BODY_NONE   0u   /* no body (GET/DELETE/HEAD)     */
#define TPLC_HTTP_BODY_STREAM 1u   /* feed chunks then finish       */

typedef struct TplcHttpReq {
    char     method[TPLC_HTTP_MAX_METHOD]; /* GET/POST/PUT/DELETE/… */
    char     url[TPLC_HTTP_MAX_URL];   /* http:// or https://       */
    char     headers[TPLC_HTTP_MAX_HDR];   /* CRLF-separated, no
                                              terminating empty line  */
    uint32_t body_mode;     /* TPLC_HTTP_BODY_*                      */
    uint32_t timeout_ms;    /* 0 = 30000                             */
    uint32_t tls_flags;     /* TPLC_HTTP_TLSF_*                      */
    uint32_t reserved[9];
} TplcHttpReq;               /* 1400 bytes                          */

typedef struct TplcHttpInfo {
    int32_t  status;        /* TPLC_HTTP_ST_*                      */
    int32_t  err;           /* transport error code                */
    uint32_t http_code;     /* HTTP response status (200/404/…)    */
    uint32_t hdr_len;       /* response header bytes in hdrbuf     */
    uint64_t total;         /* response body bytes so far          */
    uint32_t chunk;         /* body bytes copied this poll         */
    uint32_t reserved[9];
} TplcHttpInfo;             /* 64 bytes                           */

typedef struct TplcHttpService {
    uint32_t struct_size;
    uint32_t abi_version;
    void*    host;
    /* start one request; returns TPLC_HTTP_OK and a live handle */
    int32_t (*http_begin)(void* svc, const TplcHttpReq* req,
                          TplcHttpHandle* out);
    /* drive the transaction. hdrbuf receives the response headers
       (CRLF-separated, NUL-terminated, once — hdr_len>0 until
       consumed; repeated polls return hdr_len 0 after the first
       copy). val receives up to val_cap response body bytes
       (info.chunk). status MORE while the body streams,
       OK/FAIL/TIMEOUT/ERROR terminal. */
    int32_t (*http_poll)(void* svc, TplcHttpHandle h,
                         TplcHttpInfo* info,
                         char* hdrbuf, uint32_t hdr_cap,
                         uint8_t* val, uint32_t val_cap);
    /* queue request-body bytes; returns bytes accepted */
    int32_t (*http_feed)(void* svc, TplcHttpHandle h,
                         const uint8_t* buf, uint32_t len);
    /* signal end of the request body */
    int32_t (*http_feed_finish)(void* svc, TplcHttpHandle h);
    int32_t (*http_abort)(void* svc, TplcHttpHandle h);
} TplcHttpService;

#ifdef __cplusplus
}
#endif

#endif /* TPLC_HTTP_H */
