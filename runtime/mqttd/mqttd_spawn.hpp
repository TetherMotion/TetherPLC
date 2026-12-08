/* mqttd_spawn.hpp — spawn the out-of-sandbox tplc-mqttd helper
 * before sandbox installation; returns the control socket fd.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MQTTD_SPAWN_HPP
#define TPLC_MQTTD_SPAWN_HPP

namespace tplc {

/* returns the parent-end control fd, or -1 when the helper binary
   can not be located/exec'd.  Environment override: TPLC_MQTTD. */
int spawnMqttd();

} // namespace tplc
#endif
