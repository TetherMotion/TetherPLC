/* netd_spawn.hpp — spawn the tplc-netd network helper process.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_NETD_SPAWN_HPP
#define TPLC_NETD_SPAWN_HPP

namespace tplc {

/* Spawn tplc-netd connected to a fresh SOCK_STREAM socketpair and
   return the parent-end control fd, or -1 when the helper is
   unavailable. MUST be called before installSandbox — fork/exec
   are not whitelisted, and the socketpair is exactly what the
   seccomp profile still permits (AF_UNIX). The child is reaped
   automatically (SIGCHLD default); when the parent exits the
   helper detects the closed control socket and exits too.

   Helper resolution: $TPLC_NETD, else tplc-netd next to
   /proc/self/exe. */
int spawnNetd();

} /* namespace tplc */

#endif /* TPLC_NETD_SPAWN_HPP */
