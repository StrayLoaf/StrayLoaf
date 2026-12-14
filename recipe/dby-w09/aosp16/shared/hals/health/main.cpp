// SPDX-License-Identifier: GPL-3.0-or-later
// IHealth/default 的注册入口与事件循环。
//
// 循环把三路输入并进一个 epoll：
//   binder_fd  IHealth 的事务与回调登记，派发给本进程的 binder 服务
//   uevent_fd  power_supply 的 uevent，由 PM8150B 的输入中断驱动
//   timer_fd   60 秒的心跳，把电流与温度的当前值定期送给回调
//
// 采样本身由 Health 完成，这里只决定什么时刻去采。采样不挂在固定周期上：uevent
// 到达时读取并只推变化，心跳到点或客户端调 update() 时无条件推一份完整快照。
#include "Health.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <linux/netlink.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::IHealth;

namespace {

// 心跳周期，与 AOSP 参考实现的 fast period 同值。电池容量变化、充电状态变化与
// 温度变化都靠内核在同一个事件上通知，这条定时器只保证框架即使没收到事件也能
// 拿到完整快照。
constexpr int64_t kHeartbeatIntervalSeconds = 60;
// uevent 的接收缓冲。内核按 NLMSG_GOODSIZE 截断报文，一条 power_supply 消息
// 远小于这个值。
constexpr size_t kUeventBufferBytes = 4096;

void AddToEpoll(int epoll_fd, int fd, const char* what) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) != 0) {
        PLOG(FATAL) << "把" << what << "加入 epoll 失败";
    }
}

int CreateHeartbeatTimer() {
    const int fd = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0) {
        PLOG(FATAL) << "创建心跳定时器失败";
    }
    itimerspec spec{};
    spec.it_interval.tv_sec = kHeartbeatIntervalSeconds;
    spec.it_value.tv_sec = kHeartbeatIntervalSeconds;
    if (timerfd_settime(fd, 0, &spec, nullptr) != 0) {
        PLOG(FATAL) << "设置心跳周期失败";
    }
    return fd;
}

int ConnectUeventSocket() {
    const int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                          NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        PLOG(FATAL) << "创建 uevent 套接字失败";
    }
    sockaddr_nl address{};
    address.nl_family = AF_NETLINK;
    address.nl_pid = getpid();
    // 组 1 是内核的 uevent 组。平台策略已给 hal_health_server 开放
    // netlink_kobject_uevent_socket 的 create_socket_perms_no_ioctl。
    address.nl_groups = 1;
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        PLOG(FATAL) << "绑定 uevent 套接字失败";
    }
    return fd;
}

// uevent 报文是若干以 NUL 结尾的「键=值」，第一项是「动作@设备路径」。本机只关心
// power_supply 子系统：其它子系统的报文读完就丢，不触发采样。
bool IsPowerSupplyEvent(const char* buffer, size_t length) {
    for (size_t offset = 0; offset < length;) {
        const char* entry = buffer + offset;
        const size_t left = length - offset;
        const size_t entry_length = strnlen(entry, left);
        if (entry_length == left) break;  // 报文缺少结尾的 NUL，按不完整丢弃
        if (std::string_view(entry, entry_length) == "SUBSYSTEM=power_supply") return true;
        offset += entry_length + 1;
    }
    return false;
}

}  // namespace

// init 把服务的 stderr 重定向到 /dev/null，缺省记录器写出的日志因此看不见；
// InitLogging 装上 logd 记录器，LOG 才能进 logcat。argc 用不上。
int main(int /*argc*/, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());

    // 事务统一由下面的 epoll 循环派发，因此不启动 binder 的线程池。
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        PLOG(FATAL) << "创建 epoll 失败";
    }

    int binder_fd = -1;
    if (ABinderProcess_setupPolling(&binder_fd) != STATUS_OK || binder_fd < 0) {
        LOG(FATAL) << "把 binder 切成轮询派发失败";
    }
    AddToEpoll(epoll_fd, binder_fd, "binder 通道");

    const int timer_fd = CreateHeartbeatTimer();
    AddToEpoll(epoll_fd, timer_fd, "心跳定时器");

    const int uevent_fd = ConnectUeventSocket();
    AddToEpoll(epoll_fd, uevent_fd, "uevent 套接字");

    auto health = ndk::SharedRefBase::make<Health>();
    const std::string instance = std::string(IHealth::descriptor) + "/default";
    if (AServiceManager_addService(health->asBinder().get(), instance.c_str()) != STATUS_OK) {
        LOG(FATAL) << "注册 " << instance << " 失败";
    }
    LOG(INFO) << "健康 HAL 已注册 " << instance << "，心跳周期 " << kHeartbeatIntervalSeconds
              << " 秒";

    epoll_event events[3];
    while (true) {
        const int ready = epoll_wait(epoll_fd, events, 3, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            PLOG(FATAL) << "epoll_wait 失败";
        }

        for (int i = 0; i < ready; ++i) {
            const int fd = events[i].data.fd;
            if (fd == binder_fd) {
                ABinderProcess_handlePolledCommands();
            } else if (fd == timer_fd) {
                uint64_t expirations = 0;
                // 读掉计数，否则定时器一直可读。错过的周期合并成一次心跳。
                if (read(timer_fd, &expirations, sizeof(expirations)) < 0 && errno != EAGAIN) {
                    PLOG(FATAL) << "读心跳定时器失败";
                }
                health->Poll(true);
            } else if (fd == uevent_fd) {
                char buffer[kUeventBufferBytes];
                while (true) {
                    const ssize_t length = recv(uevent_fd, buffer, sizeof(buffer), 0);
                    if (length < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        PLOG(ERROR) << "读 uevent 失败";
                        break;
                    }
                    if (length == 0) break;
                    if (IsPowerSupplyEvent(buffer, static_cast<size_t>(length))) {
                        // 中断只是把变化写进 PMIC 的寄存器，取值仍由采样现读；
                        // 同一个事件往往带来多份报文，变化只推一次。
                        health->Poll(false);
                    }
                }
            }
        }
    }
}
