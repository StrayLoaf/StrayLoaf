// SPDX-License-Identifier: GPL-3.0-or-later
// 多色通知灯的 lights HAL 实现。接口约定与硬件通路见 Lights.h。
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

// 本文件处在 aidl::android 里面，不加限定的 android::base 会先解析到 aidl::android，
// 因此所有 libbase 的调用都加全局限定 ::android::base。

// 框架有时把 alpha 字节写成 0，判定熄灭只看三个颜色分量。
constexpr int32_t kColorMask = 0x00ffffff;
// 同时有请求时的独占顺序：通知 > 注意 > 电池。三盏逻辑灯只有一颗物理灯。
constexpr std::array<size_t, 3> kPriority = {1, 2, 0};

// 读取一项属性并去掉行尾换行，读取失败时返回空串。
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

}  // namespace

void LedDevice::write(std::string_view name, std::string_view value) const {
    const std::string path = dir + "/" + std::string(name);
    if (!::android::base::WriteStringToFile(std::string(value), path)) {
        PLOG(ERROR) << "写 " << path << " = " << value << " 失败";
    }
}

std::optional<LedDevice> findMulticolorLed() {
    // 目录与属性都在 /sys/class/leds 下，genfscon 把这棵子树标成 sysfs_leds，
    // 平台策略已经授给 hal_light。
    DIR* dir = opendir("/sys/class/leds");
    if (dir == nullptr) {
        PLOG(ERROR) << "打不开 /sys/class/leds";
        return std::nullopt;
    }

    // 驱动按 color 属性给灯命名。7.3.4 与打了 0022 的 6.18 都注册成 multicolor:status，
    // 设备树换成 LED_COLOR_ID_RGB 时是 rgb:status；两个名字都识别，前者优先。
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
        // 只有红绿两路的多色灯能合成框架需要的颜色，蓝通道未贴装。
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
    // 三盏逻辑灯共用同一颗物理灯。ordinal 只用于同类灯的排序，这里与 id 同值。
    // 字段顺序是 id、ordinal、type。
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
        // 关灯时把 trigger 复位，否则 timer 会在亮度归零后继续改写亮度。
        mDevice.write("trigger", "none");
        mDevice.write("brightness", "0");
        return;
    }

    const int red = static_cast<int>((winner->color >> 16) & 0xff) * mDevice.maxBrightness / 255;
    const int green =
            static_cast<int>((winner->color >> 8) & 0xff) * mDevice.maxBrightness / 255;

    // 硬件只有红绿两路，蓝通道忽略：白色因此落在暖白，黄色落在红绿叠加。
    const bool timed = winner->flashMode == FlashMode::TIMED &&
                       winner->flashOnMs > 0 && winner->flashOffMs > 0;
    if (timed) {
        // 先写入两个延时再切换 trigger，timer 启动时就带着正确的占空比。
        mDevice.write("delay_on", std::to_string(winner->flashOnMs));
        mDevice.write("delay_off", std::to_string(winner->flashOffMs));
        mDevice.write("trigger", "timer");
    } else {
        mDevice.write("trigger", "none");
    }
    // multi_intensity 只在 brightness 大于零时生效，因此先写入亮度。
    mDevice.write("brightness", std::to_string(mDevice.maxBrightness));
    mDevice.write("multi_intensity",
                  std::to_string(red) + " " + std::to_string(green));
}

}  // namespace aidl::android::hardware::light
