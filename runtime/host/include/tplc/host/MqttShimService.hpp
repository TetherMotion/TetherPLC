/* MqttShimService.hpp — see MqttShimService.cpp.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_MQTT_SHIM_SERVICE_HPP
#define TPLC_MQTT_SHIM_SERVICE_HPP

#include <tplc/tplc_mqtt.h>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

namespace tplc {

struct MqttShimEnc {
    std::vector<uint8_t> q;
    void raw(const void* d, size_t n);
    void u32(uint32_t v);
    void str(const char* s);
    void blob(const uint8_t* d, uint32_t n);
    void begin(uint16_t type, uint32_t id);
    void seal();
};

class MqttShimService {
public:
    explicit MqttShimService(int ctl_fd);
    ~MqttShimService();
    MqttShimService(const MqttShimService&) = delete;
    MqttShimService& operator=(const MqttShimService&) = delete;

    const TplcMqttService& table() const { return svc_; }

private:
    static MqttShimService* self(void* s) {
        return static_cast<MqttShimService*>(
            reinterpret_cast<TplcMqttService*>(s)->host);
    }
    struct Impl;
    std::vector<uint8_t> rpc(MqttShimEnc& w, int32_t& rc);

    int32_t connect(const char*, uint32_t, const TplcMqttConnectCfg*, uint32_t*);
    int32_t disconnect(uint32_t);
    int32_t status(uint32_t, TplcMqttStatus*);
    int32_t publish(uint32_t, const char*, const uint8_t*, uint32_t, uint32_t, uint32_t);
    int32_t subscribe(uint32_t, const char*, uint32_t);
    int32_t unsubscribe(uint32_t, const char*);
    int32_t receive(uint32_t, TplcMqttRx*);
    int32_t isConnected(uint32_t);
    int32_t abortConn(uint32_t);
    int32_t backoff(uint32_t, uint32_t, uint32_t, uint32_t);
    int32_t publish5(uint32_t, const char*, const uint8_t*, uint32_t, uint32_t, uint32_t, const TplcMqtt5PubProps*);
    int32_t subscribe5(uint32_t, const char*, uint32_t, const TplcMqtt5SubProps*);
    int32_t receive5(uint32_t, TplcMqttRx5*);
    int32_t journal(uint32_t, uint32_t, TplcMqttJournalEntry*);
    int32_t info(uint32_t, TplcMqttConnInfo*);

    std::unique_ptr<Impl> impl_;
    TplcMqttService svc_{};
};

} // namespace tplc
#endif
