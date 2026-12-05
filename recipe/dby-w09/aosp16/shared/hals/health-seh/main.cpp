// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * [OEM:OneUI] OneUI（Samsung 的 system）要求的 health HAL 扩展。
 *
 * Samsung 的 framework 在 BatteryService.onStart → HealthServiceWrapperAidl.<init> 里
 * 拿 android.hardware.health.IHealth/default，再对这个 binder 调
 * IBinder.getExtension() 拿一个 ISehHealth 代理，随后调它的 registerCallback()。
 * 没有扩展时 getExtension() 返回空，Samsung 那边没有判空，直接 NPE：
 *
 *   FATAL EXCEPTION IN SYSTEM PROCESS: main
 *   java.lang.NullPointerException: Attempt to invoke virtual method
 *   'void vendor.samsung.hardware.health.ISehHealth$Stub$Proxy.registerCallback(...)'
 *   on a null object reference
 *       at com.android.server.health.HealthRegCallbackAidl.onRegistration
 *       at com.android.server.health.HealthServiceWrapperAidl.<init>
 *       at com.android.server.BatteryService.onStart
 *
 * 补上扩展之后还有第二层：Samsung 的 BatteryService 不读 IHealth 的
 * registerCallback，改成拿 ISehHealth 的回调方向。服务的四个事务见同目录 aidl/ 下的
 * ISehHealth.aidl（只作文档，不参与编译）：1 registerCallback、2 unregisterCallback、
 * 3 update、4 sehWriteEnableToParam。registerCallback 的入参是框架的
 * ISehHealthInfoCallback，HAL 要在这个回调上传 SehHealthInfo；BatteryService 只在
 * 收到第一份 SehHealthInfo 时才置 mHealthInfo（见 services.jar 里
 * BatteryService$$ExternalSyntheticLambda14.update 与进程内解析出的
 * HealthRegCallbackAidl$HalInfoCallback.onTransact）。只回包不上报时
 * BatteryService.onStart 能过，但 mHealthInfo 一直是 null，随后
 * JobSchedulerService 构造里读 batteryLevel 又崩溃一次：
 *
 *   java.lang.NullPointerException: Attempt to read from field
 *   'int android.hardware.health.HealthInfo.batteryLevel' on a null object reference
 *       at com.android.server.BatteryService$LocalService.getBatteryLevel
 *       at com.android.server.job.JobSchedulerService.<init>
 *
 * 因此这里两个方向都做：服务端按事务号回 int32 0（Java 侧 Parcel.readException
 * 读到「无异常」），并在登记回调之后与每次 update 事务里主动上传一份 SehHealthInfo。
 *
 * 为什么不用 AIDL 生成的服务端：生成的 onTransact 会用 AParcel_readData 读入参，而
 * 框架传过来的回调 binder 标了 VINTF 稳定，读入这一步在实测里以 BAD_TYPE 失败，
 * 表现出来是客户端 BinderProxy.transact 抛 IllegalArgumentException，服务端代码
 * 一行都没有执行。于是服务端用 AIBinder 的 C 接口自己定义类，入参按字节自己读。
 *
 * 接口头交给 libbinder_ndk 自己读：类的描述符与 Java 侧 ISehHealth.DESCRIPTOR 相
 * 同，onTransact 之前 checkInterface 会把这段头读掉并校验，入参从 binder 项开始。
 * （试过自己按「strict policy 的 int32 加描述符的 string16」跳过这段头，实测第二
 * 个 int32 起就错位：Android 15 起的头部还带调用方的 work source uid 与 kHeader
 * 两个 int32，见 Parcel::writeInterfaceToken。）
 *
 * SehHealthInfo 是 Samsung 私有的 Parcelable：外层是 Java parcelable 共有的长度
 * 前缀，字段顺序来自 services.jar 里 SehHealthInfo$1.createFromParcel 与
 * writeToParcel 的反编译结果。第一个字段 aospHealthInfo 是 VINTF 稳定的
 * android.hardware.health.HealthInfo，直接用它自己的 writeToParcel 写；其余十个
 * 扩展字段本机没有对应的三星节点，写 0 并把能对上的连通状态填进 batteryOnline。
 *
 * 时序：Health 的构造函数里不注册，OnInit 才调 AServiceManager_addService，所以扩展
 * 只要在 HalHealthLoop 启动之前挂上即可。IHealth 的 AIBinder 需要留在文件作用域里：
 * BnCInterface::asBinder() 把上一次的 AIBinder 放在 weak 引用里，强引用断了就新建一个，
 * 于是扩展会挂在一个没被 parcel 过的对象上，注册出去的仍是没扩展的那个。
 * 2026-11-29 那轮就撞在这里，日志里的
 * `Binder ... destroyed with extension attached before being parceled` 即是证据。
 */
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
// 回调接口名与事务号来自 services.jar 里 ISehHealthInfoCallback 与
// HealthRegCallbackAidl$HalInfoCallback.onTransact：接口名按 Java 的 DESCRIPTOR
// 拼法，update 是事务 1，入参是一个 SehHealthInfo。
constexpr char kSehCallbackDescriptor[] =
        "vendor.samsung.hardware.health.ISehHealthInfoCallback";
constexpr transaction_code_t kSehRegisterCallback = 1;
constexpr transaction_code_t kSehUnregisterCallback = 2;
constexpr transaction_code_t kSehUpdate = 3;
constexpr transaction_code_t kSehWriteEnableToParam = 4;
constexpr transaction_code_t kSehCallbackUpdate = 1;

// 回调 binder 与 Health 实例都放在文件作用域：前者由 registerCallback 写入、由轮询
// 线程读出，后者给事务线程现读 HealthInfo 用。
std::mutex gSehMutex;
ndk::SpAIBinder gSehCallback;
std::shared_ptr<Health> gSehHealth;

void* onCreate(void*) {
    return nullptr;
}

// 诊断期间的 kmsg 输出：logd 在 HAL 卡死或 system_server 重启时可能拿不到，
// 关键路径同时写 /dev/kmsg，便于用 dmesg 直接观察回调与事务的走向。平台策略
// 已允许 hal_health_server 写 kmsg_device（hal_health.te），无需额外授权。
void kmsg(android::base::LogSeverity severity, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    android::base::KernelLogger(android::base::MAIN, severity, "health-seh", __FILE__, __LINE__,
                                buf);
}

void onDestroy(void*) {}

// 回调方向的类只用来写接口头，不会收到事务。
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

// 读出框架注册进来的回调 binder。关联本进程的回调类之后，
// AIBinder_prepareTransaction 才会按描述符写接口头。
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

// 把一份 SehHealthInfo 送给框架。字段顺序见文件头，扩展字段全部写 0，只有
// batteryOnline 来自 AOSP 的充电器在线位。
void pushSehHealthInfo(const HealthInfo& info) {
    ndk::SpAIBinder callback;
    {
        std::lock_guard<std::mutex> lock(gSehMutex);
        callback = gSehCallback;
    }
    if (callback == nullptr) {
        kmsg(android::base::WARNING, "push: gSehCallback 为空，跳过上报");
        return;
    }

    ndk::ScopedAParcel in;
    binder_status_t status = AIBinder_prepareTransaction(callback.get(), in.getR());
    if (status != STATUS_OK) {
        LOG(ERROR) << "ISehHealth: 准备回调事务失败 " << status;
        return;
    }

    AParcel_writeInt32(in.get(), 1);  // readTypedObject 的存在位
    int32_t seh_start = AParcel_getDataPosition(in.get());
    AParcel_writeInt32(in.get(), 0);  // 长度前缀，最后回填
    AParcel_writeInt32(in.get(), 1);  // aospHealthInfo 的存在位
    status = info.writeToParcel(in.get());
    if (status != STATUS_OK) {
        LOG(ERROR) << "ISehHealth: 写 HealthInfo 失败 " << status;
        return;
    }
    const bool any_charger_online = info.chargerAcOnline || info.chargerUsbOnline ||
                                    info.chargerWirelessOnline || info.chargerDockOnline;
    AParcel_writeInt32(in.get(), 0);                          // batteryCurrentNow
    AParcel_writeInt32(in.get(), any_charger_online ? 1 : 0);  // batteryOnline
    AParcel_writeInt32(in.get(), 0);                          // batteryChargeType
    AParcel_writeBool(in.get(), false);                       // batteryPowerSharingOnline
    AParcel_writeBool(in.get(), false);                       // chargerPogoOnline
    AParcel_writeInt32(in.get(), 0);                          // batteryHighVoltageCharger
    AParcel_writeInt32(in.get(), 0);                          // batteryEvent
    AParcel_writeInt32(in.get(), 0);                          // batteryCurrentEvent
    AParcel_writeBool(in.get(), false);                       // chargerOtgOnline
    AParcel_writeInt32(in.get(), 0);                          // wirelessPowerSharingTxEvent

    int32_t seh_end = AParcel_getDataPosition(in.get());
    AParcel_setDataPosition(in.get(), seh_start);
    AParcel_writeInt32(in.get(), seh_end - seh_start);
    AParcel_setDataPosition(in.get(), seh_end);

    ndk::ScopedAParcel out;
    status = AIBinder_transact(callback.get(), kSehCallbackUpdate, in.getR(), out.getR(), 0);
    if (status != STATUS_OK) {
        LOG(ERROR) << "ISehHealth: 上传 SehHealthInfo 失败 " << status;
        kmsg(android::base::ERROR, "push: transact=%d usb_online=%d status=%d level=%d", status,
             info.chargerUsbOnline ? 1 : 0, static_cast<int>(info.batteryStatus),
             info.batteryLevel);
    } else {
        kmsg(android::base::INFO, "push: transact=0 usb_online=%d status=%d level=%d cur=%d",
             info.chargerUsbOnline ? 1 : 0, static_cast<int>(info.batteryStatus),
             info.batteryLevel, info.batteryCurrentMicroamps);
    }
}

// 现读一份 HealthInfo 上报：登记回调与收到 update 事务时都要用，不能依赖轮询
// 线程是否执行过一轮。
void pushCurrentHealthInfo() {
    if (gSehHealth == nullptr) {
        kmsg(android::base::WARNING, "pushCurrent: gSehHealth 为空");
        return;
    }
    HealthInfo info;
    ndk::ScopedAStatus status = gSehHealth->getHealthInfo(&info);
    if (!status.isOk()) {
        LOG(ERROR) << "ISehHealth: 拿 HealthInfo 失败 " << status.getDescription();
        kmsg(android::base::ERROR, "pushCurrent: getHealthInfo 失败");
        return;
    }
    kmsg(android::base::INFO, "pushCurrent: 取到 HealthInfo level=%d usb_online=%d",
         info.batteryLevel, info.chargerUsbOnline ? 1 : 0);
    pushSehHealthInfo(info);
}

binder_status_t onTransact(AIBinder* /*binder*/, transaction_code_t code, const AParcel* in,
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
            void* current_ptr = nullptr;
            {
                std::lock_guard<std::mutex> lock(gSehMutex);
                callback_ptr = callback.get();
                if (code == kSehRegisterCallback) {
                    gSehCallback = callback;
                } else if (gSehCallback.get() == callback.get()) {
                    gSehCallback = nullptr;
                }
                current_ptr = gSehCallback.get();
            }
            LOG(INFO) << "ISehHealth: 事务 " << code << " 处理完毕，回调现在是 "
                      << callback.get();
            kmsg(android::base::INFO, "onTransact code=%u 入参=%p gSehCallback=%p", code,
                 callback_ptr, current_ptr);
            if (code == kSehRegisterCallback) pushCurrentHealthInfo();
            break;
        }
        case kSehUpdate:
            pushCurrentHealthInfo();
            break;
        case kSehWriteEnableToParam:
            // 入参（int 与 boolean）不读，本机没有三星的充电参数节点。
            break;
        default:
            return STATUS_UNKNOWN_TRANSACTION;
    }
    binder_status_t status = AParcel_writeInt32(out, 0);
    if (status != STATUS_OK) LOG(ERROR) << "ISehHealth: 写回包失败 " << status;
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

// 扩展与 IHealth 的 AIBinder 的生命周期：见文件头。
ndk::SpAIBinder gSehBinder;
ndk::SpAIBinder gHealthBinder;

constexpr const char* gInstanceName = "default";
constexpr std::string_view gChargerArg{"--charger"};

// 在每一轮健康信息变化时把 SehHealthInfo 推给框架：框架的 scheduleUpdate() 调
// IHealth.update()，这里跟着把新数据上报，与 Samsung 原厂 HAL 的行为一致。
class SehHealth : public Health {
  public:
    using Health::Health;

    void OnHealthInfoChanged(const HealthInfo& info) override {
        kmsg(android::base::INFO, "OnHealthInfoChanged: level=%d status=%d usb_online=%d",
             info.batteryLevel, static_cast<int>(info.batteryStatus),
             info.chargerUsbOnline ? 1 : 0);
        Health::OnHealthInfoChanged(info);
        pushSehHealthInfo(info);
    }
};

}  // namespace

int main(int argc, char** argv) {
#ifdef __ANDROID_RECOVERY__
    android::base::InitLogging(argv, android::base::KernelLogger);
#endif

    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    auto binder = ndk::SharedRefBase::make<SehHealth>(gInstanceName, std::move(config));
    gSehHealth = binder;

    // 扩展需先于 Health::OnInit 注册挂上，理由见文件头。两个 AIBinder 都留在
    // 文件作用域里，注册时 asBinder() 才会拿到同一个带扩展的对象。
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
