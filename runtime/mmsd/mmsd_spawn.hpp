/* mmsd_spawn.hpp — spawn the tplc-mmsd helper process.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MMSD_SPAWN_HPP
#define TPLC_MMSD_SPAWN_HPP

namespace tplc {

/* Spawn tplc-mmsd connected to a fresh AF_UNIX socketpair and
   return the parent-end control fd, or -1 when the helper is
   unavailable.  Must run before installSandbox: fork/exec are not
   whitelisted afterwards, while the socketpair is exactly what the
   seccomp profile still permits.

   Helper resolution: $TPLC_MMSD, else tplc-mmsd next to
   /proc/self/exe. */
int spawnMmsd();

} /* namespace tplc */
#endif /* TPLC_MMSD_SPAWN_HPP */
