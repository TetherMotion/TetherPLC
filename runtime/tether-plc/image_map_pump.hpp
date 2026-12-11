/* image_map_pump.hpp — in-process deploy-map file/simdir pump for
 * monolithic runtimes. SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_IMAGE_MAP_PUMP_HPP
#define TPLC_IMAGE_MAP_PUMP_HPP

#include <tplc/bridge/MapRunner.hpp>
#include <tplc/tplc_image.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace tplc {

/* Periodic file-transport pump. It intentionally reproduces the
 * bridge MapRunner exchange semantics while using the already attached
 * image handle owned by tether-plc. pdo= channels must either belong
 * to the file/UDP simulation transport or have been filtered out by
 * the caller because an in-process raw master owns them. */
class ImageMapPump {
public:
    ImageMapPump() = default;
    ImageMapPump(const ImageMapPump&) = delete;
    ImageMapPump& operator=(const ImageMapPump&) = delete;
    ~ImageMapPump();

    bool start(IoMap map, TplcImage* img, std::string sim_dir,
               unsigned hz = 500);
    void stop();
    bool running() const { return running_.load(); }
    uint64_t cycles() const { return cycles_.load(); }

private:
    void threadMain();
    void cycle(bool plc_ok);
    void pumpInputs();
    void pumpOutputs(bool plc_ok);

    IoMap map_{};
    TplcImage img_{};
    std::string sim_dir_;
    unsigned hz_ = 500;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> cycles_{0};
    std::vector<uint8_t> last_out_;
};

} /* namespace tplc */

#endif /* TPLC_IMAGE_MAP_PUMP_HPP */
