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

#define LOG_TAG "AHAL_AlsaRoute"

#include <cstddef>
#include <functional>

#include <android-base/logging.h>

#include "Route.h"

extern "C" {
#include <tinyalsa/mixer.h>
}

namespace aidl::android::hardware::audio::core::alsa {

namespace {

// 一条控件设置。name 是 mixer 控件的完整名字，value 按 kind 解释。
struct Control {
    const char* name;
    int kind;  // 0 整数，1 枚举字符串
    int value;
    const char* enumValue;
};

// 扬声器播放：MultiMedia1 是 PCM0 的前端，接到四槽 TDM 端口。
constexpr Control kPlaybackEnable[] = {
        {"PRIMARY_TDM_RX_0 Audio Mixer MultiMedia1", 0, 1, nullptr},
};
constexpr Control kPlaybackDisable[] = {
        {"PRIMARY_TDM_RX_0 Audio Mixer MultiMedia1", 0, 0, nullptr},
};

// 四路模拟麦：ADC1 用默认的 INP1，ADC2..4 的 MUX 切换到 INP3、INP4、INP5；
// DEC0..3 选择 SWR_MIC，再经 TX_AIF1_CAP Mixer 进入 TX_CODEC_DMA_TX_3。
constexpr Control kCaptureEnable[] = {
        {"ADC2 MUX", 1, 0, "INP3"},
        {"ADC3 MUX", 1, 0, "INP4"},
        {"ADC4 MUX", 1, 0, "INP5"},
        {"ADC1 Switch", 0, 1, nullptr},
        {"ADC2 Switch", 0, 1, nullptr},
        {"ADC3 Switch", 0, 1, nullptr},
        {"ADC4 Switch", 0, 1, nullptr},
        {"TX DEC0 MUX", 1, 0, "SWR_MIC"},
        {"TX DEC1 MUX", 1, 0, "SWR_MIC"},
        {"TX DEC2 MUX", 1, 0, "SWR_MIC"},
        {"TX DEC3 MUX", 1, 0, "SWR_MIC"},
        {"TX SMIC MUX0", 1, 0, "ADC0"},
        {"TX SMIC MUX1", 1, 0, "ADC1"},
        {"TX SMIC MUX2", 1, 0, "ADC2"},
        {"TX SMIC MUX3", 1, 0, "ADC3"},
        {"TX_AIF1_CAP Mixer DEC0", 0, 1, nullptr},
        {"TX_AIF1_CAP Mixer DEC1", 0, 1, nullptr},
        {"TX_AIF1_CAP Mixer DEC2", 0, 1, nullptr},
        {"TX_AIF1_CAP Mixer DEC3", 0, 1, nullptr},
        {"MultiMedia2 Mixer TX_CODEC_DMA_TX_3", 0, 1, nullptr},
};
constexpr Control kCaptureDisable[] = {
        {"MultiMedia2 Mixer TX_CODEC_DMA_TX_3", 0, 0, nullptr},
        {"TX_AIF1_CAP Mixer DEC0", 0, 0, nullptr},
        {"TX_AIF1_CAP Mixer DEC1", 0, 0, nullptr},
        {"TX_AIF1_CAP Mixer DEC2", 0, 0, nullptr},
        {"TX_AIF1_CAP Mixer DEC3", 0, 0, nullptr},
        {"TX SMIC MUX0", 1, 0, "ZERO"},
        {"TX SMIC MUX1", 1, 0, "ZERO"},
        {"TX SMIC MUX2", 1, 0, "ZERO"},
        {"TX SMIC MUX3", 1, 0, "ZERO"},
        {"TX DEC0 MUX", 1, 0, "MSM_DMIC"},
        {"TX DEC1 MUX", 1, 0, "MSM_DMIC"},
        {"TX DEC2 MUX", 1, 0, "MSM_DMIC"},
        {"TX DEC3 MUX", 1, 0, "MSM_DMIC"},
        {"ADC1 Switch", 0, 0, nullptr},
        {"ADC2 Switch", 0, 0, nullptr},
        {"ADC3 Switch", 0, 0, nullptr},
        {"ADC4 Switch", 0, 0, nullptr},
};

// 逐条设置。控件缺席时只记录告警：内核的路由表随补丁版本略有差异，缺少
// 单条控件不应终止整条流的打开，实机上按日志补齐。
bool applyControls(struct mixer* mixer, const Control* controls, size_t count) {
    bool allOk = true;
    for (size_t i = 0; i < count; ++i) {
        const Control& control = controls[i];
        struct mixer_ctl* ctl = mixer_get_ctl_by_name(mixer, control.name);
        if (ctl == nullptr) {
            LOG(WARNING) << __func__ << ": 缺少控件 \"" << control.name << "\"";
            allOk = false;
            continue;
        }
        int ret = control.kind == 1
                          ? mixer_ctl_set_enum_by_string(ctl, control.enumValue)
                          : mixer_ctl_set_value(ctl, 0, control.value);
        if (ret != 0) {
            LOG(WARNING) << __func__ << ": 设置 \"" << control.name << "\" 失败，返回值 " << ret;
            allOk = false;
        }
    }
    return allOk;
}

template <size_t N>
bool applyControls(struct mixer* mixer, const Control (&controls)[N]) {
    return applyControls(mixer, controls, N);
}

void withMixer(int card, const char* what, const std::function<void(struct mixer*)>& action) {
    if (card < 0) {
        LOG(ERROR) << what << ": 无效的卡号 " << card;
        return;
    }
    struct mixer* mixer = mixer_open(static_cast<unsigned int>(card));
    if (mixer == nullptr) {
        LOG(ERROR) << what << ": 打不开卡 " << card << " 的 mixer";
        return;
    }
    action(mixer);
    mixer_close(mixer);
}

}  // namespace

void applyPlaybackRoute(int card) {
    withMixer(card, __func__,
              [](struct mixer* mixer) { applyControls(mixer, kPlaybackEnable); });
}

void clearPlaybackRoute(int card) {
    withMixer(card, __func__,
              [](struct mixer* mixer) { applyControls(mixer, kPlaybackDisable); });
}

void applyCaptureRoute(int card) {
    withMixer(card, __func__, [](struct mixer* mixer) { applyControls(mixer, kCaptureEnable); });
}

void clearCaptureRoute(int card) {
    withMixer(card, __func__, [](struct mixer* mixer) { applyControls(mixer, kCaptureDisable); });
}

}  // namespace aidl::android::hardware::audio::core::alsa
