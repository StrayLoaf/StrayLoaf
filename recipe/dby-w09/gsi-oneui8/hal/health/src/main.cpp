// SPDX-License-Identifier: GPL-3.0-or-later
#include <aidl/android/hardware/health/HealthInfo.h>
#include <android-base/logging.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/binder_interface_utils.h>
#include <android/binder_parcel.h>
#include <android/binder_parcel_utils.h>
#include <health-impl/Health.h>
#include <health/utils.h>

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#ifndef CHARGER_FORCE_NO_UI
#define CHARGER_FORCE_NO_UI 0
#endif

#if !CHARGER_FORCE_NO_UI
#include <health-impl/ChargerUtils.h>
#endif

using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::HealthInfo;

#if !CHARGER_FORCE_NO_UI
using aidl::android::hardware::health::charger::ChargerCallback;
using aidl::android::hardware::health::charger::ChargerModeMain;
#endif

namespace {

constexpr char kSehDescriptor[] = "vendor.samsung.hardware.health.ISehHealth";
constexpr char kSehCallbackDescriptor[] =
        "vendor.samsung.hardware.health.ISehHealthInfoCallback";
constexpr transaction_code_t kSehRegisterCallback = 1;
constexpr transaction_code_t kSehUnregisterCallback = 2;
constexpr transaction_code_t kSehUpdate = 3;
constexpr transaction_code_t kSehWriteEnableToParam = 4;
constexpr transaction_code_t kSehCallbackUpdate = 1;

constexpr int32_t kSehReplyNoException = 0;
constexpr int32_t kSehTypedObjectPresent = 1;

std::mutex gSehMutex;
ndk::SpAIBinder gSehCallback;
std::shared_ptr<Health> gSehHealth;

void writeKmsg(android::base::LogSeverity severity, const char* fmt, ...)
        __attribute__((format(printf, 2, 3))) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    android::base::KernelLogger(android::base::MAIN, severity, "health-seh", __FILE__, __LINE__,
                                buf);
}

void logStateChange(const char* subject, const void* incoming, const void* current,
                    const HealthInfo* info) {
    if (info != nullptr) {
        writeKmsg(android::base::INFO, "state subject=%s level=%d status=%d usb_online=%d",
                  subject, info->batteryLevel, static_cast<int>(info->batteryStatus),
                  info->chargerUsbOnline ? 1 : 0);
        return;
    }
    writeKmsg(android::base::INFO, "state subject=%s incoming=%p current=%p", subject, incoming,
              current);
}

void logTransactionResult(const char* subject, binder_status_t status, const HealthInfo* info) {
    const android::base::LogSeverity severity =
            status == STATUS_OK ? android::base::INFO : android::base::ERROR;
    if (info != nullptr) {
        writeKmsg(severity, "txn subject=%s status=%d level=%d usb_online=%d current_ua=%d",
                  subject, status, info->batteryLevel, info->chargerUsbOnline ? 1 : 0,
                  info->batteryCurrentMicroamps);
        return;
    }
    writeKmsg(severity, "txn subject=%s status=%d", subject, status);
}

const char* transactionName(transaction_code_t code) {
    switch (code) {
        case kSehRegisterCallback:
            return "registerCallback";
        case kSehUnregisterCallback:
            return "unregisterCallback";
        case kSehUpdate:
            return "update";
        case kSehWriteEnableToParam:
            return "sehWriteEnableToParam";
        default:
            return "unknown";
    }
}

void* onCreate(void*) {
    return nullptr;
}

void onDestroy(void*) {}

binder_status_t onCallbackTransact(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

AIBinder_Class* sehCallbackClass() {
    static AIBinder_Class* clazz =
            AIBinder_Class_define(kSehCallbackDescriptor, onCreate, onDestroy,
                                  onCallbackTransact);
    CHECK(clazz != nullptr) << "回调接口的 AIBinder_Class_define 失败";
    return clazz;
}

binder_status_t readSehCallback(const AParcel* in, ndk::SpAIBinder* out) {
    AIBinder* raw = nullptr;
    binder_status_t status = AParcel_readStrongBinder(in, &raw);
    if (status != STATUS_OK) return status;
    ndk::SpAIBinder callback(raw);
    if (callback != nullptr && !AIBinder_associateClass(callback.get(), sehCallbackClass())) {
        LOG(ERROR) << "ISehHealth: 回调 binder 关联类失败";
        return STATUS_BAD_VALUE;
    }
    *out = callback;
    return STATUS_OK;
}

void pushSehHealthInfo(const HealthInfo& info) {
    ndk::SpAIBinder callback;
    {
        std::lock_guard<std::mutex> lock(gSehMutex);
        callback = gSehCallback;
    }
    if (callback == nullptr) return;

    ndk::ScopedAParcel in;
    binder_status_t status = AIBinder_prepareTransaction(callback.get(), in.getR());
    if (status != STATUS_OK) {
        LOG(ERROR) << "ISehHealth: 准备回调事务失败 " << status;
        logTransactionResult("callback.update", status, nullptr);
        return;
    }

    AParcel_writeInt32(in.get(), kSehTypedObjectPresent);
    int32_t seh_start = AParcel_getDataPosition(in.get());
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeInt32(in.get(), kSehTypedObjectPresent);
    status = info.writeToParcel(in.get());
    if (status != STATUS_OK) {
        LOG(ERROR) << "ISehHealth: 写 HealthInfo 失败 " << status;
        return;
    }
    const bool any_charger_online = info.chargerAcOnline || info.chargerUsbOnline ||
                                    info.chargerWirelessOnline || info.chargerDockOnline;
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeInt32(in.get(), any_charger_online ? 1 : 0);
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeBool(in.get(), false);
    AParcel_writeBool(in.get(), false);
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeInt32(in.get(), 0);
    AParcel_writeBool(in.get(), false);
    AParcel_writeInt32(in.get(), 0);

    int32_t seh_end = AParcel_getDataPosition(in.get());
    AParcel_setDataPosition(in.get(), seh_start);
    AParcel_writeInt32(in.get(), seh_end - seh_start);
    AParcel_setDataPosition(in.get(), seh_end);

    ndk::ScopedAParcel out;
    status = AIBinder_transact(callback.get(), kSehCallbackUpdate, in.getR(), out.getR(), 0);
    if (status != STATUS_OK) LOG(ERROR) << "ISehHealth: 上传 SehHealthInfo 失败 " << status;
    logTransactionResult("callback.update", status, &info);
}

void pushCurrentHealthInfo() {
    if (gSehHealth == nullptr) {
        LOG(WARNING) << "ISehHealth: Health 实例尚未建立，本次不上报";
        return;
    }
    HealthInfo info;
    ndk::ScopedAStatus status = gSehHealth->getHealthInfo(&info);
    if (!status.isOk()) {
        LOG(ERROR) << "ISehHealth: 拿 HealthInfo 失败 " << status.getDescription();
        return;
    }
    pushSehHealthInfo(info);
}

binder_status_t onTransact(AIBinder*, transaction_code_t code, const AParcel* in,
                           AParcel* out) {
    switch (code) {
        case kSehRegisterCallback:
        case kSehUnregisterCallback: {
            ndk::SpAIBinder callback;
            binder_status_t status = readSehCallback(in, &callback);
            if (status != STATUS_OK) {
                LOG(ERROR) << "ISehHealth: 读回调 binder 失败 " << status;
                return status;
            }
            void* callback_ptr = nullptr;
            void* previous_ptr = nullptr;
            void* current_ptr = nullptr;
            {
                std::lock_guard<std::mutex> lock(gSehMutex);
                callback_ptr = callback.get();
                previous_ptr = gSehCallback.get();
                if (code == kSehRegisterCallback) {
                    gSehCallback = callback;
                } else if (gSehCallback.get() == callback.get()) {
                    gSehCallback = nullptr;
                }
                current_ptr = gSehCallback.get();
            }
            LOG(INFO) << "ISehHealth: 事务 " << code << " 处理完毕，回调现在是 "
                      << callback.get();
            if (previous_ptr != current_ptr) {
                logStateChange("callback", callback_ptr, current_ptr, nullptr);
            }
            if (code == kSehRegisterCallback) pushCurrentHealthInfo();
            break;
        }
        case kSehUpdate:
            pushCurrentHealthInfo();
            break;
        case kSehWriteEnableToParam:
            break;
        default:
            LOG(WARNING) << "ISehHealth: 未知事务 " << code;
            logTransactionResult("unknown", STATUS_UNKNOWN_TRANSACTION, nullptr);
            return STATUS_UNKNOWN_TRANSACTION;
    }
    binder_status_t status = AParcel_writeInt32(out, kSehReplyNoException);
    if (status != STATUS_OK) LOG(ERROR) << "ISehHealth: 写回包失败 " << status;
    logTransactionResult(transactionName(code), status, nullptr);
    return status;
}

AIBinder_Class* sehClass() {
    static AIBinder_Class* clazz = [] {
        AIBinder_Class* c = AIBinder_Class_define(kSehDescriptor, onCreate, onDestroy, onTransact);
        CHECK(c != nullptr) << "AIBinder_Class_define 失败";
        return c;
    }();
    return clazz;
}

ndk::SpAIBinder gSehBinder;
ndk::SpAIBinder gHealthBinder;

constexpr const char* gInstanceName = "default";
constexpr std::string_view gChargerArg{"--charger"};

class SehHealth : public Health {
  public:
    using Health::Health;

    void OnHealthInfoChanged(const HealthInfo& info) override {
        Health::OnHealthInfoChanged(info);
        logStateChange("health", nullptr, nullptr, &info);
        pushSehHealthInfo(info);
    }
};

}

int main(int argc, char** argv) {
#ifdef __ANDROID_RECOVERY__
    android::base::InitLogging(argv, android::base::KernelLogger);
#endif

    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    auto binder = ndk::SharedRefBase::make<SehHealth>(gInstanceName, std::move(config));
    gSehHealth = binder;

    gHealthBinder = binder->asBinder();
    gSehBinder = ndk::SpAIBinder(AIBinder_new(sehClass(), nullptr));
    binder_status_t ext_status = AIBinder_setExtension(gHealthBinder.get(), gSehBinder.get());
    LOG(INFO) << "ISehHealth 扩展挂到 IHealth/default 的结果：" << ext_status
              << "（0 为成功）";

    if (argc >= 2 && argv[1] == gChargerArg) {
#if !CHARGER_FORCE_NO_UI
        return ChargerModeMain(binder, std::make_shared<ChargerCallback>(binder));
#endif

        LOG(INFO) << "Starting charger mode without UI.";
    } else {
        LOG(INFO) << "Starting health HAL.";
    }

    auto hal_health_loop = std::make_shared<HalHealthLoop>(binder, binder);
    return hal_health_loop->StartLoop();
}
