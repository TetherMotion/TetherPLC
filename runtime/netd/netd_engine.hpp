/* netd_engine.hpp — in-process embedding surface for the netd curl
 * engine. The framed control protocol is unchanged; only the process
 * boundary is removed in monolithic runtime builds.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_NETD_ENGINE_HPP
#define TPLC_NETD_ENGINE_HPP

/* Runs the netd event loop on an already connected SOCK_STREAM control
 * fd. Returns when the peer closes the fd or a fatal framing error
 * occurs. At most one instance may run in a process: the inherited
 * engine implementation uses process-local curl/job state. */
int tplcNetdEngineMain(int control_fd);

#endif /* TPLC_NETD_ENGINE_HPP */
