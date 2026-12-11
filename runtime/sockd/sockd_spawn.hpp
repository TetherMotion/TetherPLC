/* sockd_spawn.hpp — spawn the tplc-sockd helper process.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_SOCKD_SPAWN_HPP
#define TPLC_SOCKD_SPAWN_HPP

namespace tplc {

/* Spawn tplc-sockd connected to a fresh AF_UNIX socketpair and
   return the parent-end control fd, or -1 when the helper is
   unavailable.  Must run before installSandbox: fork/exec are not
   whitelisted afterwards, while the socketpair is exactly what the
   seccomp profile still permits.

   Helper resolution: $TPLC_SOCKD, else tplc-sockd next to
   /proc/self/exe. */
int spawnSockd();

} /* namespace tplc */
#endif /* TPLC_SOCKD_SPAWN_HPP */
