/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 The AoLoA Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "AHAL_SmartPa"

#include <fcntl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <android-base/logging.h>
#include <tinyxml2.h>

#include "alsa/SmartPa.h"

namespace aidl::android::hardware::audio::core::alsa {

namespace {

// 四颗芯片在 /dev/i2c-3 上，地址 0x34 至 0x37，与无线充电的 MT5727（0x2b）
// 共一条总线。总线号与 LoA 的 loaf-smartpa.py 一致：两边是同一份设备树，
// i2c-dev 的编号相同。
constexpr int kBusNumber = 3;
constexpr size_t kChipCount = 4;
constexpr uint16_t kFirstAddress = 0x34;

constexpr char kConfigDir[] = "/vendor/etc/audio/nxp";

// 每颗芯片要三段场景：初始化、上电、下电，名字与 XML 里的 SCENCE 一致。
constexpr size_t kSceneCount = 3;
constexpr char kSceneNames[kSceneCount][12] = {"INIT_CHIP", "POWER_ON_L", "POWER_OFF_L"};
// 0x03 是版本寄存器，读回 0x0c74 说明这颗芯片已经能应答。
constexpr uint8_t kRegDeviceId = 0x03;
constexpr uint16_t kDeviceId = 0x0c74;

// 0x00 的 bit3 是 AMPE（功放使能后的标志位）。TDM 时钟中断后，芯片自行退出
// 上电状态并清掉这一位，因此播放期间要持续检查该位，清零时重新上电。
constexpr uint8_t kRegStatus = 0x00;
constexpr uint16_t kAmpeMask = 0x0008;

// 0x26 的低 3 位是扬声器槽位（TFA9874_BF_TDMSPKS），bit4 至 bit6 是 DCDC
// 槽位（TFA9874_BF_TDMDCS）。两个字段取同一个槽时报 TDMLUTER 并停掉扬声器
// 输出，因此改写槽位时要同时给出一个不同的 DCDC 槽位。
constexpr uint8_t kRegTdmSlots = 0x26;
constexpr uint16_t kSlotMask = 0x0077;

// 0x53 至 0xc4 一带的模拟与校准寄存器受 KEY1 保护。配置里把解锁行写成固定值
// 0x005a，该值直接写入无效：芯片要求 KEY1 = 读回 0xfb ^ 0x5a（NXP 驱动
// tfa9874_specific() 的做法）。0x0f 写 0x5a6b 之后 0xa0 与 0xa1 可写，
// KEY2 取固定值 0x5a。
constexpr uint8_t kRegKey1 = 0xa0;
constexpr uint8_t kRegKey1Source = 0xfb;
constexpr uint16_t kKey1Xor = 0x005a;
constexpr uint8_t kRegKey2 = 0xa1;
constexpr uint16_t kKey2Value = 0x005a;

// 这几位按芯片状态给出回读值，与写入值不同属于正常：0x00 的 PWDN 在无时钟时
// 保持置位，0x10 与 0x44 是读清除的锁存状态。
bool writeVerifySkipped(uint8_t reg) {
    return reg == 0x00 || reg == 0x10 || reg == 0x44;
}

// 停声之后保持上电的时长：短的间歇（按键音、通知音之间）保持上电即可。
constexpr auto kPowerOffDelay = std::chrono::milliseconds(500);
// 工作线程的轮询间隔，也是槽位改写与 AMPE 检查的响应上限。
constexpr auto kPollInterval = std::chrono::milliseconds(100);
constexpr auto kAmpeCheckInterval = std::chrono::milliseconds(500);

// 槽位表：每个 PCM 声道占的 TDM 槽位，slot0 至 slot3 依次是内容坐标里的
// FL、FR、RL、RR。索引是功放编号，按设备竖屏坐标固定为 amp0 左上、
// amp1 左下、amp2 右上、amp3 右下。
//
// 四张表按「内容上方在竖屏坐标系里指向哪一边」命名。取值来自 LoA：
// right 是实机听感校准过的，另三张由同一套几何关系推导得出（内容左方为左，
// 四个声道依次对应各自的物理角落）。实机上用四路回采逐面向核对。
constexpr int kSlotsUp[kChipCount] = {0, 2, 1, 3};
constexpr int kSlotsRight[kChipCount] = {2, 3, 0, 1};
constexpr int kSlotsLeft[kChipCount] = {1, 0, 3, 2};
constexpr int kSlotsDown[kChipCount] = {3, 1, 2, 0};

// IModule::ScreenRotation 到上表的对应关系。DEG_0 是设备自然朝向，本机自然
// 朝向是横屏（面板原生扫描方向是竖屏，ro.surface_flinger.
// primary_display_orientation=ORIENTATION_90），DEG_0 时内容上方指向竖屏坐标
// 的右方。此后每转 90 度，内容上方在竖屏坐标系里逆时针移动一格。
constexpr const int* kSlotsByRotation[] = {kSlotsRight, kSlotsUp, kSlotsLeft, kSlotsDown};

int dcdcSlotFor(int slot) {
    return slot == 3 ? 2 : 3;
}

// XML 的 VALUE 属性里带有 # 注释，而 XML 规范会把属性值中的换行折成空格，
// 直接解析时一条注释会连同其后整段寄存器表一起丢失。先按行把 # 至行尾的
// 内容去掉，再交给 tinyxml2。
std::string stripHashComments(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool inComment = false;
    for (char c : text) {
        if (inComment) {
            if (c == '\n') {
                inComment = false;
                out.push_back(c);
            }
            continue;
        }
        if (c == '#') {
            inComment = true;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

const tinyxml2::XMLElement* findScene(const tinyxml2::XMLNode* parent, const char* name) {
    for (const tinyxml2::XMLElement* element = parent->FirstChildElement(); element != nullptr;
         element = element->NextSiblingElement()) {
        if (const char* sceneName = element->Attribute("NAME");
            sceneName != nullptr && strcmp(sceneName, name) == 0) {
            return element;
        }
        if (const tinyxml2::XMLElement* found = findScene(element, name); found != nullptr) {
            return found;
        }
    }
    return nullptr;
}

// VALUE 属性是「address mask value delay reserve」五列一组、逗号分隔的表。
bool parseScene(const char* value, std::vector<std::array<uint32_t, 5>>* rows) {
    std::string text(value);
    for (char& c : text) {
        if (c == '{' || c == '}' || c == '\n' || c == '\r') c = ',';
    }
    std::vector<uint32_t> cells;
    size_t begin = 0;
    while (begin < text.size()) {
        size_t end = text.find(',', begin);
        if (end == std::string::npos) end = text.size();
        std::string cell = text.substr(begin, end - begin);
        begin = end + 1;
        const auto first = cell.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        cell = cell.substr(first, cell.find_last_not_of(" \t") - first + 1);
        char* tail = nullptr;
        const unsigned long parsed = strtoul(cell.c_str(), &tail, 16);
        if (tail == nullptr || *tail != '\0') return false;
        cells.push_back(static_cast<uint32_t>(parsed));
    }
    if (cells.empty() || cells.size() % 5 != 0) return false;
    for (size_t i = 0; i < cells.size(); i += 5) {
        rows->push_back({cells[i], cells[i + 1], cells[i + 2], cells[i + 3], cells[i + 4]});
    }
    return true;
}

}  // namespace

SmartPa& SmartPa::instance() {
    static SmartPa instance;
    return instance;
}

SmartPa::SmartPa() {
    prepare();
    mWorker = std::thread(&SmartPa::workerLoop, this);
}

SmartPa::~SmartPa() {
    mStop = true;
    mWake.notify_all();
    if (mWorker.joinable()) mWorker.join();
    // 进程退出时工作线程已经终止，这里直接下电，不再经过工作线程。
    std::lock_guard lock(mMutex);
    if (mPowered) powerOff();
    if (mFd >= 0) close(mFd);
}

void SmartPa::prepare() {
    for (size_t chip = 0; chip < kChipCount; ++chip) {
        const std::string path = std::string(kConfigDir) + "/tfa9874_" + std::to_string(chip) +
                                 "_configs.xml";
        FILE* file = fopen(path.c_str(), "re");
        if (file == nullptr) {
            LOG(ERROR) << "读不到功放配置 " << path << "（errno " << errno << "），功放不启用";
            return;
        }
        std::string text;
        char buffer[4096];
        size_t got = 0;
        while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, got);
        fclose(file);

        tinyxml2::XMLDocument doc;
        const std::string stripped = stripHashComments(text);
        if (doc.Parse(stripped.c_str()) != tinyxml2::XML_SUCCESS) {
            LOG(ERROR) << "解析 " << path << " 失败：" << doc.ErrorStr();
            return;
        }
        for (size_t scene = 0; scene < kSceneCount; ++scene) {
            const tinyxml2::XMLElement* element = findScene(&doc, kSceneNames[scene]);
            if (element == nullptr || element->Attribute("VALUE") == nullptr) {
                LOG(ERROR) << path << " 缺少场景 " << kSceneNames[scene];
                return;
            }
            std::vector<std::array<uint32_t, 5>> rows;
            if (!parseScene(element->Attribute("VALUE"), &rows)) {
                LOG(ERROR) << path << " 的 " << kSceneNames[scene] << " 寄存器表解析失败";
                return;
            }
            for (const auto& row : rows) {
                mScenes[chip][scene].push_back(Row{static_cast<uint8_t>(row[0] & 0xff),
                                                   static_cast<uint16_t>(row[1] & 0xffff),
                                                   static_cast<uint16_t>(row[2] & 0xffff),
                                                   static_cast<unsigned>(row[3])});
            }
        }
    }

    const std::string bus = "/dev/i2c-" + std::to_string(kBusNumber);
    mFd = open(bus.c_str(), O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        LOG(ERROR) << "打不开 " << bus << "（errno " << errno << "），功放不启用";
        return;
    }
    for (size_t chip = 0; chip < kChipCount; ++chip) {
        const uint16_t id = read16(chip, kRegDeviceId);
        LOG_IF(WARNING, id != kDeviceId)
                << "功放 " << chip << "（0x" << std::hex << (kFirstAddress + chip) << std::dec
                << "）的版本寄存器读回 0x" << std::hex << id << std::dec << "，期望 0x" << std::hex
                << kDeviceId << std::dec;
    }
    mEnabled = true;
    LOG(INFO) << "功放就绪，" << bus << " 上的 " << kChipCount << " 颗 TFA9874";
}

void SmartPa::notifyPlaybackRunning() {
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    const int64_t previous = mLastRunningNs.exchange(now);
    // 只在「从静音转为出声」的那一次唤醒工作线程，让它立即上电；播放中的
    // 每个周期只更新时间戳。
    if (previous == 0 || now - previous >
                                 std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         kPowerOffDelay)
                                         .count()) {
        mWake.notify_one();
    }
}

void SmartPa::notifyRotation(int degrees) {
    if (degrees < 0 || degrees > 270 || degrees % 90 != 0) {
        LOG(WARNING) << __func__ << ": 忽略无效的角度 " << degrees;
        return;
    }
    mRotation = degrees;
    mWake.notify_one();
}

void SmartPa::workerLoop() {
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "smartpa");
#endif
    std::unique_lock lock(mMutex);
    auto lastAmpeCheck = std::chrono::steady_clock::now();
    while (!mStop) {
        const auto now = std::chrono::steady_clock::now();
        const int64_t lastRunningNs = mLastRunningNs;
        const bool running = lastRunningNs != 0 && (now.time_since_epoch().count() - lastRunningNs) <
                                                           std::chrono::duration_cast<
                                                                   std::chrono::nanoseconds>(
                                                                   kPowerOffDelay)
                                                                   .count();
        if (running && mEnabled) {
            if (!mPowered) {
                powerOn();
                lastAmpeCheck = now;
            } else {
                if (mAppliedRotation != mRotation) applySlots(mRotation);
                if (now - lastAmpeCheck >= kAmpeCheckInterval) {
                    lastAmpeCheck = now;
                    if (ampeLost()) {
                        LOG(WARNING) << "AMPE 被清掉（TDM 时钟中断过），重新上电";
                        powerOn();
                    }
                }
            }
        } else if (mPowered) {
            powerOff();
        }
        mWake.wait_for(lock, kPollInterval);
    }
}

void SmartPa::powerOn() {
    if (!mInitialized) {
        for (size_t chip = 0; chip < kChipCount; ++chip) applyScene(chip, mScenes[chip][kSceneIni]);
        mInitialized = true;
    }
    for (size_t chip = 0; chip < kChipCount; ++chip) applyScene(chip, mScenes[chip][kSceneOn]);
    // 2 号的 POWER_ON_L 自己也写 0x26，槽位修正要排在它之后。
    applySlots(mRotation);
    mPowered = true;
    LOG(INFO) << "功放已上电，屏幕朝向 " << mRotation << " 度";
}

void SmartPa::powerOff() {
    for (size_t chip = 0; chip < kChipCount; ++chip) applyScene(chip, mScenes[chip][kSceneOff]);
    mPowered = false;
    LOG(INFO) << "功放已下电";
}

void SmartPa::applySlots(int degrees) {
    const int* slots = kSlotsByRotation[degrees / 90];
    for (size_t chip = 0; chip < kChipCount; ++chip) {
        const int slot = slots[chip];
        const uint16_t current = read16(chip, kRegTdmSlots);
        const uint16_t value = static_cast<uint16_t>((current & ~kSlotMask) |
                                                     (dcdcSlotFor(slot) << 4) | (slot & 0x7));
        write16(chip, kRegTdmSlots, value);
    }
    mAppliedRotation = degrees;
    LOG(INFO) << "槽位按 " << degrees << " 度排定："
              << int(slots[0]) << "/" << int(slots[1]) << "/" << int(slots[2]) << "/"
              << int(slots[3]);
}

void SmartPa::applyScene(size_t chip, const Scene& scene) {
    for (const Row& row : scene) {
        // mask 为 0 的行只带延时。
        if (row.mask == 0) {
            if (row.delayMs) std::this_thread::sleep_for(std::chrono::milliseconds(row.delayMs));
            continue;
        }
        if (row.reg == kRegKey1) {
            // 配置里的 0xa0 行写的是固定值，芯片要求按 0xfb 读回值现场计算。
            write16(chip, kRegKey1, static_cast<uint16_t>(read16(chip, kRegKey1Source) ^ kKey1Xor));
            write16(chip, kRegKey2, kKey2Value);
        } else {
            uint16_t value = row.value;
            if (row.mask != 0xffff) {
                value = static_cast<uint16_t>((read16(chip, row.reg) & ~row.mask) |
                                              (row.value & row.mask));
            }
            write16(chip, row.reg, value);
            if (!writeVerifySkipped(row.reg) && read16(chip, row.reg) != value) {
                LOG(WARNING) << "功放 " << chip << " 的 0x" << std::hex << int(row.reg) << std::dec
                             << " 写入未生效";
            }
        }
        if (row.delayMs) std::this_thread::sleep_for(std::chrono::milliseconds(row.delayMs));
    }
}

bool SmartPa::ampeLost() {
    for (size_t chip = 0; chip < kChipCount; ++chip) {
        if ((read16(chip, kRegStatus) & kAmpeMask) == 0) return true;
    }
    return false;
}

uint16_t SmartPa::read16(size_t chip, uint8_t reg) {
    uint8_t buffer[2] = {0, 0};
    struct i2c_msg msgs[2] = {};
    msgs[0].addr = static_cast<uint16_t>(kFirstAddress + chip);
    msgs[0].flags = 0;
    msgs[0].len = 1;
    msgs[0].buf = &reg;
    msgs[1].addr = msgs[0].addr;
    msgs[1].flags = I2C_M_RD;
    msgs[1].len = 2;
    msgs[1].buf = buffer;
    struct i2c_rdwr_ioctl_data data = {msgs, 2};
    if (ioctl(mFd, I2C_RDWR, &data) != 2) {
        LOG(ERROR) << __func__ << ": 0x" << std::hex << msgs[0].addr << std::dec
                   << " 读 0x" << std::hex << int(reg) << std::dec << " 失败，errno " << errno;
        return 0;
    }
    return static_cast<uint16_t>((buffer[0] << 8) | buffer[1]);
}

void SmartPa::write16(size_t chip, uint8_t reg, uint16_t value) {
    uint8_t buffer[3] = {reg, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value & 0xff)};
    struct i2c_msg msg = {};
    msg.addr = static_cast<uint16_t>(kFirstAddress + chip);
    msg.flags = 0;
    msg.len = static_cast<uint16_t>(sizeof(buffer));
    msg.buf = buffer;
    struct i2c_rdwr_ioctl_data data = {&msg, 1};
    if (ioctl(mFd, I2C_RDWR, &data) != 1) {
        LOG(ERROR) << __func__ << ": 0x" << std::hex << msg.addr << std::dec << " 写 0x"
                   << std::hex << int(reg) << std::dec << " 失败，errno " << errno;
    }
}

}  // namespace aidl::android::hardware::audio::core::alsa
