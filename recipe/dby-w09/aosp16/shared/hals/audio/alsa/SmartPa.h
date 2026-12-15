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

// [AoLoA] 四颗 TFA9874 扬声器功放的上电与槽位。
//
// 功放不在 ALSA 与 AIDL 的流模型里：芯片要在 TDM 时钟运行之后才保持上电
// （AMPE 位），播放停止后要断电，槽位要随屏幕朝向改写 0x26。LoA 用
// loaf-smartpa.py 执行这三项操作，此处移入 HAL，判据与寄存器语义完全一致：
//
// - 上电时机：播放流送出第一帧之后（PCM 进入 RUNNING，TDM 时钟已在运行）。
//   在此之前写 POWER_ON_L，芯片在下一次读取时就会清掉 AMPE。
// - 停机：最后一帧之后等待半秒再断电，短的间歇保持上电。
// - 槽位：0x26 的 TDMSPKS 与 TDMDCS 两个字段，按内容朝向改写，其余位保留。
//   两个字段取同一个槽时会报 TDMLUTER 并停掉扬声器输出。
//
// 寄存器序列来自 /vendor/etc/audio/nxp/tfa9874_0..3_configs.xml（原厂
// 配置，随 just blobs 取回）。

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace aidl::android::hardware::audio::core::alsa {

class SmartPa {
  public:
    static SmartPa& instance();

    // 播放流送出第一帧后调用，只记录时间戳：上电、监控与断电都在工作线程内
    // 完成，音频线程不执行 I2C 访问。
    void notifyPlaybackRunning();

    // IModule::updateScreenRotation 的度数，取值 0、90、180、270。
    void notifyRotation(int degrees);

  private:
    // 配置里的一行：mask 为 0 的行只带延时，跳过寄存器写入。
    struct Row {
        uint8_t reg;
        uint16_t mask;
        uint16_t value;
        unsigned delayMs;
    };
    using Scene = std::vector<Row>;

    // 每颗芯片使用的三段场景，顺序与 kSceneNames 一致。
    static constexpr size_t kSceneIni = 0;
    static constexpr size_t kSceneOn = 1;
    static constexpr size_t kSceneOff = 2;

    SmartPa();
    ~SmartPa();

    void prepare();  // 读取配置、打开总线，失败时只记录告警并停用功放
    void workerLoop();
    void powerOn();
    void powerOff();
    void applySlots(int degrees);
    void applyScene(size_t chip, const Scene& scene);
    bool ampeLost();
    uint16_t read16(size_t chip, uint8_t reg);
    void write16(size_t chip, uint8_t reg, uint16_t value);

    std::thread mWorker;
    std::mutex mMutex;  // 保护 I2C 访问与以下状态
    std::condition_variable mWake;

    // 最后一次成功写出音频的时刻，steady_clock 的纳秒计数；0 表示尚未出声。
    std::atomic<int64_t> mLastRunningNs{0};
    std::atomic<bool> mStop{false};

    bool mEnabled = false;
    bool mPowered = false;
    bool mInitialized = false;
    int mFd = -1;
    std::atomic<int> mRotation{0};
    int mAppliedRotation = -1;
    std::array<std::array<Scene, 3>, 4> mScenes;
};

}  // namespace aidl::android::hardware::audio::core::alsa
