/* mqttd_spawn.cpp — see mqttd_spawn.hpp.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "mqttd_spawn.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace tplc {

int spawnMqttd() {
    const char* env = getenv("TPLC_MQTTD");
    std::string path;
    if (env && env[0]) {
        path = env;
    } else {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n <= 0) return -1;
        exe[n] = 0;
        std::string full(exe);
        const size_t slash = full.find_last_of('/');
        path = (slash == std::string::npos ? "." : full.substr(0, slash))
               + "/tplc-mqttd";
    }
    if (access(path.c_str(), X_OK) != 0) return -1;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        /* child: the control fd must survive exec — clear CLOEXEC */
        close(sv[0]);
        int fl = fcntl(sv[1], F_GETFD, 0);
        fcntl(sv[1], F_SETFD, fl & ~FD_CLOEXEC);
        char fdstr[16];
        snprintf(fdstr, sizeof(fdstr), "%d", sv[1]);
        execl(path.c_str(), path.c_str(), fdstr, nullptr);
        _exit(127);
    }
    close(sv[1]);
    return sv[0];
}

} /* namespace tplc */
