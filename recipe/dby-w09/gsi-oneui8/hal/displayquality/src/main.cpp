// SPDX-License-Identifier: GPL-3.0-or-later
#include <android-base/logging.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_process.h>

namespace {

constexpr char kDescriptor[] = "vendor.samsung.hardware.displayquality.ISehDisplayQuality";
constexpr char kInstanceName[] =
        "vendor.samsung.hardware.displayquality.ISehDisplayQuality/default";

constexpr transaction_code_t kSetOutdoorVisibilityEnhancerEnabled = 1;
constexpr transaction_code_t kGetInterfaceHash = 16777214;
constexpr transaction_code_t kGetInterfaceVersion = 16777215;

constexpr int32_t kResultNoSupport = 3;
constexpr int32_t kInterfaceVersion = 1;
constexpr int32_t kNoException = 0;

void* onCreate(void*) {
    return nullptr;
}

void onDestroy(void*) {}

binder_status_t replyInt32(AParcel* out, int32_t value) {
    binder_status_t status = AParcel_writeInt32(out, kNoException);
    if (status != STATUS_OK) return status;
    return AParcel_writeInt32(out, value);
}

binder_status_t onTransact(AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        case kSetOutdoorVisibilityEnhancerEnabled: {
            bool enable = false;
            binder_status_t status = AParcel_readBool(in, &enable);
            if (status != STATUS_OK) return status;
            LOG(INFO) << "displayquality: setOutdoorVisibilityEnhancerEnabled(" << enable
                      << ")，本机不支持，回 3";
            return replyInt32(out, kResultNoSupport);
        }
        case kGetInterfaceVersion:
            return replyInt32(out, kInterfaceVersion);
        case kGetInterfaceHash: {
            binder_status_t status = AParcel_writeInt32(out, kNoException);
            if (status != STATUS_OK) return status;
            return AParcel_writeString(out, "", 0);
        }
        default:
            LOG(WARNING) << "displayquality: 未知事务 " << code;
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

AIBinder_Class* sehClass() {
    static AIBinder_Class* clazz =
            AIBinder_Class_define(kDescriptor, onCreate, onDestroy, onTransact);
    CHECK(clazz != nullptr) << "AIBinder_Class_define 失败";
    return clazz;
}

}

int main() {
#ifdef __ANDROID_RECOVERY__
    android::base::InitLogging(nullptr, android::base::KernelLogger);
#endif

    ABinderProcess_setThreadPoolMaxThreadCount(2);

    ndk::SpAIBinder binder(AIBinder_new(sehClass(), nullptr));
    CHECK(binder != nullptr) << "创建 binder 失败";

    binder_status_t status = AServiceManager_addService(binder.get(), kInstanceName);
    CHECK_EQ(status, STATUS_OK) << "注册 " << kInstanceName << " 失败：" << status;
    LOG(INFO) << "displayquality: 已注册 " << kInstanceName;

    ABinderProcess_joinThreadPool();
    return 0;
}
