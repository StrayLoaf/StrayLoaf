// SPDX-License-Identifier: GPL-3.0-or-later
#include "Lights.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <dirent.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

namespace aidl::android::hardware::light {
namespace {


constexpr int32_t kColorMask = 0x00ffffff;
constexpr std::array<size_t, 3> kPriority = {1, 2, 0};

std::string readAttr(const std::string& path) {
    std::string value;
    if (!::android::base::ReadFileToString(path, &value)) {
        PLOG(ERROR) << "读 " << path << " 失败";
        return {};
    }
    return ::android::base::Trim(value);
}

bool isOff(const HwLightState& state) {
    return (state.color & kColorMask) == 0;
}

}

void LedDevice::write(std::string_view name, std::string_view value) const {
    const std::string path = dir + "/" + std::string(name);
    if (!::android::base::WriteStringToFile(std::string(value), path)) {
        PLOG(ERROR) << "写 " << path << " = " << value << " 失败";
    }
}

std::optional<LedDevice> findMulticolorLed() {
    DIR* dir = opendir("/sys/class/leds");
    if (dir == nullptr) {
        PLOG(ERROR) << "打不开 /sys/class/leds";
        return std::nullopt;
    }

    constexpr std::pair<std::string_view, int> kNames[] = {
            {"multicolor:status", 2},
            {"rgb:status", 1},
    };

    std::optional<LedDevice> found;
    int bestRank = 0;
    while (const dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;

        int rank = 0;
        for (const auto& [name, value] : kNames) {
            if (entry->d_name == name) rank = std::max(rank, value);
        }
        if (rank == 0 || rank <= bestRank) continue;

        const std::string base = std::string("/sys/class/leds/") + entry->d_name;
        const std::string index = readAttr(base + "/multi_index");
        if (index.find("red") == std::string::npos ||
            index.find("green") == std::string::npos) {
            continue;
        }

        LedDevice device;
        device.dir = base;
        const std::string max = readAttr(base + "/max_brightness");
        if (!::android::base::ParseInt(max, &device.maxBrightness) || device.maxBrightness <= 0) {
            LOG(ERROR) << base << " 的 max_brightness 不是正数：" << max;
            continue;
        }
        bestRank = rank;
        found = std::move(device);
    }
    closedir(dir);

    if (!found) {
        LOG(ERROR) << "在 /sys/class/leds 下找不到含 red 与 green 的多色灯";
        return std::nullopt;
    }
    LOG(INFO) << "多色灯 " << found->dir << "，max_brightness " << found->maxBrightness;
    return found;
}

Lights::Lights(LedDevice device, std::array<HwLightState, kLightCount> initial)
    : mDevice(std::move(device)), mStates(initial) {}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* out) {
    *out = {
            HwLight{0, 0, LightType::BATTERY},
            HwLight{1, 1, LightType::NOTIFICATIONS},
            HwLight{2, 2, LightType::ATTENTION},
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Lights::setLightState(int32_t id, const HwLightState& state) {
    if (id < 0 || static_cast<size_t>(id) >= kLightCount) {
        LOG(ERROR) << "未知的灯 id " << id;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    std::lock_guard lock(mMutex);
    mStates[static_cast<size_t>(id)] = state;
    applyLocked();
    return ndk::ScopedAStatus::ok();
}

void Lights::applyLocked() {
    const HwLightState* winner = nullptr;
    for (size_t id : kPriority) {
        if (!isOff(mStates[id])) {
            winner = &mStates[id];
            break;
        }
    }

    if (winner == nullptr) {
        mDevice.write("trigger", "none");
        mDevice.write("brightness", "0");
        return;
    }

    const int red = static_cast<int>((winner->color >> 16) & 0xff) * mDevice.maxBrightness / 255;
    const int green =
            static_cast<int>((winner->color >> 8) & 0xff) * mDevice.maxBrightness / 255;

    const bool timed = winner->flashMode == FlashMode::TIMED &&
                       winner->flashOnMs > 0 && winner->flashOffMs > 0;
    if (timed) {
        mDevice.write("delay_on", std::to_string(winner->flashOnMs));
        mDevice.write("delay_off", std::to_string(winner->flashOffMs));
        mDevice.write("trigger", "timer");
    } else {
        mDevice.write("trigger", "none");
    }
    mDevice.write("brightness", std::to_string(mDevice.maxBrightness));
    mDevice.write("multi_intensity",
                  std::to_string(red) + " " + std::to_string(green));
}

}
