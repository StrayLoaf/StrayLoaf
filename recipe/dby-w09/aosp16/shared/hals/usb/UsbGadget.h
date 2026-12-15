// SPDX-License-Identifier: GPL-3.0-or-later
// android.hardware.usb.gadget.IUsbGadget/default 的实现声明。
//
// 框架在 VINTF 里看到这个实例后选择 UsbHandlerHal 分支：功能组合、函数链接与
// UDC 绑定全部交给本服务，sys.usb.config 系列属性不再参与。实现直接操作
// configfs，函数目录与 functionfs 挂载由 usb-gadget.rc 预先建立。
//
// 两种函数要分开处理：ffs.* 由用户态进程（adbd、system_server 里的 MtpServer）
// 写描述符，端点文件出现之后才能绑定 UDC；midi 与 rndis 是内核函数，链接后立刻
// 可以绑定。
//
// 实现侧把 configfs 的写入集中到 writeConfigfs()，UDC 枚举使用
// std::filesystem 的 error_code 接口。组合表、函数表与超时常量集中在
// UsbGadget.cpp 的匿名命名空间；回调失败只记录日志，不改变返回状态。
#pragma once

#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>
#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <aidl/android/hardware/usb/gadget/IUsbGadgetCallback.h>

#include <chrono>
#include <mutex>
#include <string>
#include <thread>

namespace aidl::android::hardware::usb::gadget {

class UsbGadget : public BnUsbGadget {
  public:
    static std::shared_ptr<UsbGadget> create() {
        auto gadget = ndk::SharedRefBase::make<UsbGadget>();
        gadget->startMonitor();
        return gadget;
    }

    // 公开只因为 ndk::SharedRefBase::make<>() 要在自己的上下文里构造，外部入口是 create()。
    UsbGadget() = default;

    ndk::ScopedAStatus setCurrentUsbFunctions(int64_t functions,
                                              const std::shared_ptr<IUsbGadgetCallback>& callback,
                                              int64_t timeoutMs, int64_t transactionId) override;
    ndk::ScopedAStatus getCurrentUsbFunctions(
        const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t transactionId) override;
    ndk::ScopedAStatus getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                   int64_t transactionId) override;
    ndk::ScopedAStatus reset(const std::shared_ptr<IUsbGadgetCallback>& callback,
                             int64_t transactionId) override;

  private:
    // 一次完整的装配：拆除旧组合、按 functions 链接新函数、等待端点就位、绑定 UDC。
    // 返回 Status，成功时 mFunctions 与 mApplied 同时更新。
    Status applyFunctions(int64_t functions, std::chrono::steady_clock::time_point deadline,
                          bool* ffsReadyReset);
    Status tearDown();
    Status writeUdc(const std::string& value, std::chrono::steady_clock::time_point deadline);
    void startMonitor();
    void monitorLoop();

    // 串行化整段装配与状态查询：configfs 的操作不是原子的，两个请求交错会留下
    // 半套配置（前一个刚拆除、后一个已经绑定）。
    std::mutex mMutex;
    // 上一次成功应用的组合，含 ADB 位；框架查询时原样回报。
    int64_t mFunctions = GadgetFunction::NONE;
    // UDC 是否已经绑定。拆除之后为 false，getCurrentUsbFunctions 据此回报状态。
    bool mApplied = false;
    // UDC 名在每次装配时即时查询：dwc3 的 probe 晚于本服务启动，构造函数里读取不到。
    std::string mUdc;
};

}  // namespace aidl::android::hardware::usb::gadget
