// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * [OEM:OneUI] OneUI（Samsung 的 system）要求的 display quality HAL 桩。
 *
 * Samsung 的 framework 在 ActivityManagerService.systemReady() 里构造
 * com.samsung.android.displayquality.SemDisplayQualityManagerService，它的构造函数
 * 直通 SemDisplayQuality 与 SemDisplayQualityAidlClient，后者在 system_server 的
 * main 线程上调用 ServiceManager.waitForService() 获取这个服务：
 *
 *   vendor.samsung.hardware.displayquality.ISehDisplayQuality/default
 *
 * waitForService() 没有超时，服务缺席时 main 线程阻塞在这里，Watchdog 在 68 秒后
 * 以「Blocked in handler on main thread (main)」杀掉 system_server，随后 zygote
 * 重启、重复这一轮（2026-11-29 实测，OneUI 16 的 X710 GSI）。ANR 里的栈：
 *
 *   at android.os.ServiceManager.waitForServiceNative(Native method)
 *   at android.os.ServiceManager.waitForService(ServiceManager.java:397)
 *   at com.samsung.android.displayquality.SemDisplayQualityAidlClient.<init>(:15)
 *   at com.samsung.android.displayquality.SemDisplayQuality.<init>(:34)
 *   at com.samsung.android.displayquality.SemDisplayQualityManagerService.<init>(:60)
 *   at com.android.server.am.ActivityManagerService.systemReady(:791)
 *
 * 这条路径没有可用的开关：SemDisplayQualityFeature 的 HAL_SUPPORT 与 LTM_SUPPORT 是
 * R8 折叠进 framework.jar 的常量（PLATFORM 为 "QCT"、DQ_SVC_FEATURE 为
 * "QCT,ltm,hal"），不读取属性也不读取特性，只要构造函数执行就一定会获取服务。
 *
 * 接口只有一次有意义的调用，语义来自 services.jar 里 ISehDisplayQuality$Stub$Proxy
 * 与 SemDisplayQualityAidlClient 的反编译结果：
 *
 *   1        setOutdoorVisibilityEnhancerEnabled(boolean) -> int
 *            0 关闭、1 开启、2 失败、3 不支持
 *   16777215 getInterfaceVersion() -> int（AIDL 的版本查询）
 *   16777214 getInterfaceHash() -> String（AIDL 的接口哈希查询，OneUI 的 jar 被 R8
 *            移除常量，系统里没有调用方，这里返回空串）
 *
 * 本机面板没有三星的户外可见性增强（该功能属于三星面板的 LTM/SVI 通路），调用
 * 只回「不支持」。框架的调用方对返回值只做记录，不会因此中断启动。
 *
 * 服务需先于 system_server 的 systemReady() 注册完成：进程由 /vendor/etc/init 下的
 * rc 以 class hal 启动，实测在 system_server 就绪之前。
 */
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

// 事务号与服务端的返回码，全部来自 services.jar 里 ISehDisplayQuality$Stub$Proxy
// 与 SemDisplayQualityAidlClient 的反编译结果：
//
//   1        setOutdoorVisibilityEnhancerEnabled(boolean) -> int
//   16777215 getInterfaceVersion() -> int（AIDL 的版本查询）
//   16777214 getInterfaceHash() -> String（AIDL 的接口哈希查询）
//
// 返回码是 Java 侧定义的协议：0 关闭、1 开启、2 失败、3 不支持。本机面板没有
// 三星的户外可见性增强，该调用只会得到 3。
constexpr transaction_code_t kSetOutdoorVisibilityEnhancerEnabled = 1;
constexpr transaction_code_t kGetInterfaceHash = 16777214;
constexpr transaction_code_t kGetInterfaceVersion = 16777215;

constexpr int32_t kResultNoSupport = 3;
// AIDL 生成的服务端把接口版本固定在 Stub 里，这里同样返回 1。
constexpr int32_t kInterfaceVersion = 1;
// 「无异常」的返回码，写入时机见 replyInt32 的说明。
constexpr int32_t kNoException = 0;

void* onCreate(void*) {
    return nullptr;
}

void onDestroy(void*) {}

// Java 代理每次事务都先 readException()，所以回包的第一个 int32 固定是「无异常」。
binder_status_t replyInt32(AParcel* out, int32_t value) {
    binder_status_t status = AParcel_writeInt32(out, kNoException);
    if (status != STATUS_OK) return status;
    return AParcel_writeInt32(out, value);
}

binder_status_t onTransact(AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        // 唯一的业务事务。读取入参的开关状态只为校验 Parcel，取值不影响结果：
        // 本机没有 LTM/SVI 通路，开与关都返回「不支持」，框架只记录返回值。
        case kSetOutdoorVisibilityEnhancerEnabled: {
            bool enable = false;
            binder_status_t status = AParcel_readBool(in, &enable);
            if (status != STATUS_OK) return status;
            LOG(INFO) << "displayquality: setOutdoorVisibilityEnhancerEnabled(" << enable
                      << ")，本机不支持，回 3";
            return replyInt32(out, kResultNoSupport);
        }
        // AIDL 的版本查询，返回后 Java 侧按它选择是否调用新事务。
        case kGetInterfaceVersion:
            return replyInt32(out, kInterfaceVersion);
        // AIDL 的接口哈希查询，回包是「无异常」加一个空串：OneUI 的 jar 被 R8 移除
        // 了哈希常量，系统里没有调用方。
        case kGetInterfaceHash: {
            binder_status_t status = AParcel_writeInt32(out, kNoException);
            if (status != STATUS_OK) return status;
            return AParcel_writeString(out, "", 0);
        }
        // 反编译得到的接口只有上面三个事务，其余事务均按未知事务回退。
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

}  // namespace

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
