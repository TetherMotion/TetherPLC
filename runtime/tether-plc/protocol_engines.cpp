/* protocol_engines.cpp — private socketpair + thread hosting for
 * in-process protocol engines. SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "protocol_engines.hpp"

#ifdef TPLC_HAVE_NETD_ENGINE
#include "../netd/netd_engine.hpp"
#endif
#ifdef TPLC_HAVE_MQTTD_ENGINE
#include "../mqttd/mqttd_engine.hpp"
#endif
#ifdef TPLC_HAVE_MODBUSD_ENGINE
#include "../modbusd/modbusd_engine.hpp"
#endif
#ifdef TPLC_HAVE_SOCKD_ENGINE
#include "../sockd/sockd_engine.hpp"
#endif
#ifdef TPLC_HAVE_UAAD_ENGINE
#include "../uaad/uaad_engine.hpp"
#endif

#include <sys/socket.h>
#include <unistd.h>

namespace tplc {

namespace {

/* socketpair + engine thread.  The scan endpoint stays blocking (the
   scan-side shims expect that); the engine does its own nonblocking
   setup where needed.  Returns the scan fd or -1. */
int spawnEngine(int (*engineMain)(int), int& ctlOut, std::thread& threadOut) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        return -1;
    const int ctl = sv[0];
    const int engine = sv[1];
    try {
        threadOut = std::thread([engineMain, engine] {
            (void)engineMain(engine);
            close(engine);
        });
    } catch (...) {
        close(ctl);
        close(engine);
        return -1;
    }
    ctlOut = ctl;
    return ctl;
}

void stopOne(int& ctl, bool, std::thread& thread) {
    /* The ctl fd is the runtime-owned ORIGINAL; program generations
       hold dup()s and never own this copy. Closing it is what EOFs
       the engine exactly once — at runtime shutdown — no matter how
       many generations came and went. */
    if (ctl >= 0) {
        close(ctl);
    }
    ctl = -1;
    if (thread.joinable()) {
        thread.join();
    }
}

} /* namespace */

ProtocolEngines::~ProtocolEngines() {
    stop();
}

int ProtocolEngines::startNetd() {
#ifdef TPLC_HAVE_NETD_ENGINE
    if (netd_ctl_ >= 0) return netd_ctl_;
    netd_ctl_owned_ = false;
    return spawnEngine(tplcNetdEngineMain, netd_ctl_, netd_thread_);
#else
    return -1;
#endif
}

int ProtocolEngines::startMqttd() {
#ifdef TPLC_HAVE_MQTTD_ENGINE
    if (mqttd_ctl_ >= 0) return mqttd_ctl_;
    mqttd_ctl_owned_ = false;
    return spawnEngine(tplcMqttdEngineMain, mqttd_ctl_, mqttd_thread_);
#else
    return -1;
#endif
}

int ProtocolEngines::startModbusd() {
#ifdef TPLC_HAVE_MODBUSD_ENGINE
    if (modbusd_ctl_ >= 0) return modbusd_ctl_;
    modbusd_ctl_owned_ = false;
    return spawnEngine(tplcModbusdEngineMain, modbusd_ctl_, modbusd_thread_);
#else
    return -1;
#endif
}

int ProtocolEngines::startSockd() {
#ifdef TPLC_HAVE_SOCKD_ENGINE
    if (sockd_ctl_ >= 0) return sockd_ctl_;
    sockd_ctl_owned_ = false;
    return spawnEngine(tplcSockdEngineMain, sockd_ctl_, sockd_thread_);
#else
    return -1;
#endif
}

int ProtocolEngines::startUaad() {
#ifdef TPLC_HAVE_UAAD_ENGINE
    if (uaad_ctl_ >= 0) return uaad_ctl_;
    uaad_ctl_owned_ = false;
    return spawnEngine(tplcUaadEngineMain, uaad_ctl_, uaad_thread_);
#else
    return -1;
#endif
}

void ProtocolEngines::stop() {
    stopOne(netd_ctl_, netd_ctl_owned_, netd_thread_);
    stopOne(mqttd_ctl_, mqttd_ctl_owned_, mqttd_thread_);
    stopOne(modbusd_ctl_, modbusd_ctl_owned_, modbusd_thread_);
    stopOne(sockd_ctl_, sockd_ctl_owned_, sockd_thread_);
    stopOne(uaad_ctl_, uaad_ctl_owned_, uaad_thread_);
}

} /* namespace tplc */
