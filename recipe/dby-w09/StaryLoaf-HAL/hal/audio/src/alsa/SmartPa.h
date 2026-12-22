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

    void notifyPlaybackRunning();

    void notifyRotation(int degrees);

  private:
    struct Row {
        uint8_t reg;
        uint16_t mask;
        uint16_t value;
        unsigned delayMs;
    };
    using Scene = std::vector<Row>;

    static constexpr size_t kSceneIni = 0;
    static constexpr size_t kSceneOn = 1;
    static constexpr size_t kSceneOff = 2;

    SmartPa();
    ~SmartPa();

    void prepare();
    void workerLoop();
    void powerOn();
    void powerOff();
    void applySlots(int degrees);
    void applyScene(size_t chip, const Scene& scene);
    bool ampeLost();
    uint16_t read16(size_t chip, uint8_t reg);
    void write16(size_t chip, uint8_t reg, uint16_t value);

    std::thread mWorker;
    std::mutex mMutex;
    std::condition_variable mWake;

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
