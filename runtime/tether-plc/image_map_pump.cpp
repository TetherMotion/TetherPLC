/* image_map_pump.cpp — in-process deploy-map pump.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include "image_map_pump.hpp"

#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

namespace tplc {

namespace {

uint64_t monoNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

void ensureParentDir(const std::string& path) {
    const auto pos = path.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return;
    const std::string dir = path.substr(0, pos);
    for (size_t i = 1; i <= dir.size(); i++)
        if (i == dir.size() || dir[i] == '/')
            ::mkdir(dir.substr(0, i).c_str(), 0755);
}

} /* namespace */

ImageMapPump::~ImageMapPump() {
    stop();
}

bool ImageMapPump::start(IoMap map, TplcImage* img, std::string sim_dir,
                         unsigned hz) {
    if (!img || !img->hdr || map.channels.empty()) return false;
    stop();
    map_ = std::move(map);
    img_ = *img;
    /* The runtime attached as PLC, but this pump is the image master for
       the file transport. Copy the public handle and assert master role
       on the copy — same shm and seqlocks, no double close. */
    img_.is_creator = 1;
    img_.fd = -1;
    sim_dir_ = std::move(sim_dir);
    hz_ = hz ? hz : 1;
    last_out_.clear();
    cycles_.store(0);
    quit_.store(false);
    try {
        thread_ = std::thread([this] { threadMain(); });
    } catch (...) {
        return false;
    }
    return true;
}

void ImageMapPump::stop() {
    quit_.store(true);
    if (thread_.joinable()) thread_.join();
    running_.store(false);
}

void ImageMapPump::threadMain() {
    running_.store(true);
    tplc_image_set_master_status(&img_, TPLC_IMG_MASTER_RUN);
    const uint64_t period_ns = 1000000000ull / hz_;
    uint64_t next = monoNs();
    while (!quit_.load(std::memory_order_relaxed)) {
        const uint64_t now = monoNs();
        tplc_image_master_heartbeat(&img_, now);
        /* RUN only counts while the PLC heartbeat is fresh. A future
           heartbeat is fresh (same race treatment as the bridge). */
        const uint64_t hb = tplc_image_plc_hb_ns(&img_);
        const bool fresh = hb >= now || now - hb < 500000000ull;
        const bool plc_ok = tplc_image_plc_status(&img_) == TPLC_IMG_PLC_RUN && fresh;
        cycle(plc_ok);
        next += period_ns;
        const uint64_t after = monoNs();
        if (next > after) {
            timespec ts{0, long(next - after)};
            nanosleep(&ts, nullptr);
        } else {
            next = after;
        }
    }
    running_.store(false);
}

void ImageMapPump::pumpInputs() {
    for (const auto& c : map_.channels) {
        if (!c.is_input) continue;
        const std::string p = sim_dir_ + "/" + c.key;
        uint8_t buf[256];
        if (c.size > sizeof buf) continue;
        int fd = ::open(p.c_str(), O_RDONLY);
        if (fd < 0) continue;
        const ssize_t n = ::read(fd, buf, c.size);
        ::close(fd);
        if (n == ssize_t(c.size))
            tplc_image_write_inputs(&img_, buf, c.image_off, c.size);
    }
}

void ImageMapPump::pumpOutputs(bool plc_ok) {
    const uint32_t n = map_.out_size;
    if (n == 0) return;
    if (n > last_out_.size()) last_out_.resize(n);
    std::vector<uint8_t> cur(n);
    if (tplc_image_read_outputs(&img_, cur.data(), 0, n) == 0 && plc_ok)
        last_out_ = cur;
    for (const auto& c : map_.channels) {
        if (c.is_input) continue;
        if (c.image_off + c.size > last_out_.size() || c.size > 256)
            continue;
        const std::string p = sim_dir_ + "/" + c.key;
        uint8_t buf[256];
        if (plc_ok) {
            memcpy(buf, last_out_.data() + c.image_off, c.size);
        } else switch (c.safe) {
        case SAFE_LAST:
            memcpy(buf, last_out_.data() + c.image_off, c.size);
            break;
        case SAFE_DEFINED:
            for (uint32_t i = 0; i < c.size; i++)
                buf[i] = uint8_t(c.safe_value >> (i * 8));
            break;
        default:
            memset(buf, 0, c.size);
            break;
        }
        ensureParentDir(p);
        int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) continue;
        (void)::write(fd, buf, c.size);
        ::close(fd);
    }
}

void ImageMapPump::cycle(bool plc_ok) {
    pumpInputs();
    pumpOutputs(plc_ok);
    cycles_.fetch_add(1, std::memory_order_relaxed);
}

} /* namespace tplc */
