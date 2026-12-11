/* uaad_spawn.hpp — spawn the tplc-uaad helper process.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_UAAD_SPAWN_HPP
#define TPLC_UAAD_SPAWN_HPP

namespace tplc {

/* Spawn tplc-uaad connected to a fresh AF_UNIX socketpair and
   return the parent-end control fd, or -1 when the helper is
   unavailable.  Must run before installSandbox: fork/exec are not
   whitelisted afterwards, while the socketpair is exactly what the
   seccomp profile still permits.

   Helper resolution: $TPLC_UAAD, else tplc-uaad next to
   /proc/self/exe. */
int spawnUaad();

} /* namespace tplc */
#endif /* TPLC_UAAD_SPAWN_HPP */
