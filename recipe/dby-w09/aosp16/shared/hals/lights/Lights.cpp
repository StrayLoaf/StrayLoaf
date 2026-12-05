// SPDX-License-Identifier: GPL-3.0-or-later
#include "Lights.h"

#include <android-base/logging.h>

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace aidl::android::hardware::light {
namespace {

// sysfs 属性都在一行内，256 字节够用；读不到时返回空串。
std::string readAttr(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256];
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    std::string value(buf, static_cast<size_t>(n));
    // sysfs 的属性行尾带换行，去掉后再做字符串比较。
    while (!value.empty() && (value.back() == '\n' || value.back() == ' ')) {
        value.pop_back();
    }
    return value;
}

// 三个颜色分量全为零表示这一路熄灭。高字节是 alpha，框架有时给 0，不能参与判定。
bool isOff(const HwLightState& state) {
    return (state.color & 0x00ffffff) == 0;
}

}  // namespace

Lights::Lights(std::string led_dir, int max_brightness)
    : mLedDir(std::move(led_dir)), mMaxBrightness(max_brightness) {}

std::shared_ptr<Lights> Lights::create() {
    // 按 multi_index 找红绿两路都在的多色灯：蓝通道未贴装，设备树里也没有它，
    // 这里不要求。目录与属性都在 /sys/class/leds 下，genfscon 把这棵子树标成
    // sysfs_leds，平台策略已经授给 hal_light。
    DIR* dir = opendir("/sys/class/leds");
    if (dir == nullptr) {
        LOG(ERROR) << "打不开 /sys/class/leds：" << std::strerror(errno);
        return nullptr;
    }

    std::string best_dir;
    std::string best_max;
    int best_rank = -1;
    while (const dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        const std::string base = std::string("/sys/class/leds/") + entry->d_name;
        const std::string index = readAttr(base + "/multi_index");
        if (index.find("red") == std::string::npos ||
            index.find("green") == std::string::npos) {
            continue;
        }
        // leds-qcom-lpg 注册的名称来自 color 属性。设备树现在写
        // LED_COLOR_ID_MULTI，7.3.4 与打了 0022 的 6.18 都注册成
        // multicolor:status；把 rgb:status 也认下，设备树换成
        // LED_COLOR_ID_RGB 时不用改 HAL。
        const std::string name = entry->d_name;
        const int rank = name == "multicolor:status" ? 2
                         : name == "rgb:status"        ? 1
                                                       : 0;
        if (rank <= best_rank) continue;
        best_rank = rank;
        best_dir = base;
        best_max = readAttr(base + "/max_brightness");
    }
    closedir(dir);

    if (best_dir.empty()) {
        LOG(ERROR) << "在 /sys/class/leds 下找不到含 red 与 green 的多色灯";
        return nullptr;
    }

    const int max_brightness = std::atoi(best_max.c_str());
    if (max_brightness <= 0) {
        LOG(ERROR) << best_dir << " 的 max_brightness 不是正数：" << best_max;
        return nullptr;
    }

    LOG(INFO) << "多色灯 " << best_dir << "，max_brightness " << max_brightness;
    // SharedRefBase 把 operator new 设成私有，只能用它的 make<>() 建对象。
    return ndk::SharedRefBase::make<Lights>(best_dir, max_brightness);
}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* _aidl_return) {
    // 三盏逻辑灯共用同一颗物理灯。ordinal 只用于同类灯的排序，这里与 id 同值。
    // 字段顺序是 id、ordinal、type，用聚合初始化。
    *_aidl_return = {
            HwLight{0, 0, LightType::BATTERY},
            HwLight{1, 1, LightType::NOTIFICATIONS},
            HwLight{2, 2, LightType::ATTENTION},
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Lights::setLightState(int32_t id, const HwLightState& state) {
    if (id < 0 || id >= kLightCount) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    LOG(VERBOSE) << "id " << id << " color " << std::hex << state.color << std::dec
                 << " flashMode " << static_cast<int>(state.flashMode) << " on "
                 << state.flashOnMs << " off " << state.flashOffMs;

    std::lock_guard lock(mMutex);
    mStates[id] = state;
    applyLocked();
    return ndk::ScopedAStatus::ok();
}

void Lights::applyLocked() {
    // 优先级：通知 > 注意 > 电池。三盏逻辑灯只有一颗物理灯，同时有请求时高优先级的
    // 那个独占；请求全部熄灭时写 brightness = 0。
    const int kPriority[kLightCount] = {1, 2, 0};
    const HwLightState* winner = nullptr;
    for (int id : kPriority) {
        if (!isOff(mStates[id])) {
            winner = &mStates[id];
            break;
        }
    }

    if (winner == nullptr) {
        // 关灯时把 trigger 复位，否则 timer 会在亮度归零后继续改写亮度。
        writeAttr("trigger", "none");
        writeAttr("brightness", "0");
        return;
    }

    const int red = static_cast<int>((winner->color >> 16) & 0xff) * mMaxBrightness / 255;
    const int green = static_cast<int>((winner->color >> 8) & 0xff) * mMaxBrightness / 255;

    // 硬件只有红绿两路，蓝通道忽略：白色因此落在暖白，黄色落在红加绿。
    const bool timed = winner->flashMode == FlashMode::TIMED &&
                       winner->flashOnMs > 0 && winner->flashOffMs > 0;
    if (timed) {
        // 先写两个延时再切 trigger，timer 启动时就带着正确的占空比。
        writeAttr("delay_on", std::to_string(winner->flashOnMs));
        writeAttr("delay_off", std::to_string(winner->flashOffMs));
        writeAttr("trigger", "timer");
    } else {
        writeAttr("trigger", "none");
    }
    // multi_intensity 只在 brightness 大于零时生效，因此亮度先写。
    writeAttr("brightness", std::to_string(mMaxBrightness));
    writeAttr("multi_intensity", std::to_string(red) + " " + std::to_string(green));
}

void Lights::writeAttr(const char* name, const std::string& value) const {
    const std::string path = mLedDir + "/" + name;
    const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        LOG(ERROR) << "打开 " << path << " 失败：" << std::strerror(errno);
        return;
    }
    const ssize_t written = write(fd, value.c_str(), value.size());
    if (written != static_cast<ssize_t>(value.size())) {
        LOG(ERROR) << "写 " << path << " = " << value << " 失败：" << std::strerror(errno);
    }
    close(fd);
}

}  // namespace aidl::android::hardware::light
