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

// [AoLoA] q6 的路由控件。
//
// DBY-W09 的播放与采集通路都是 q6 的 DAI 链路，PCM 打开之后还要把 ADM 的
// 前端接到具体后端：播放经由 PRIMARY_TDM_RX_0 的四槽 TDM，采集经由
// TX_CODEC_DMA_TX_3 的四路模拟麦。AOSP 的 ALSA 后端只处理 PCM，这一层由
// 各厂商的 HAL 自行完成；本文件按 LoA 的 UCM（alsa-ucm-conf 的
// Qualcomm/sm8250/DBY-W09/HiFi.conf）写出同样的控件序列。
//
// 控件名与取值都经过 LoA 的 UCM 与 mixer_paths_qrd.xml 核对，改内核的
// 路由表时要同步这里。

#pragma once

namespace aidl::android::hardware::audio::core::alsa {

// 播放：把 MultiMedia1 接到 PRIMARY_TDM_RX_0。start 之前调用，
// stop 之后调用对应的 clear。
void applyPlaybackRoute(int card);
void clearPlaybackRoute(int card);

// 采集：四路模拟麦经 ADC1..4 与 DEC0..3 进入 TX_CODEC_DMA_TX_3。
void applyCaptureRoute(int card);
void clearCaptureRoute(int card);

}  // namespace aidl::android::hardware::audio::core::alsa
