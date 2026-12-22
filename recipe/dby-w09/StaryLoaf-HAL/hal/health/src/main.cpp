// SPDX-License-Identifier: GPL-3.0-or-later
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

constexpr int64_t kHeartbeatIntervalSeconds = 60;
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
    address.nl_groups = 1;
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        PLOG(FATAL) << "绑定 uevent 套接字失败";
    }
    return fd;
}

bool IsPowerSupplyEvent(const char* buffer, size_t length) {
    for (size_t offset = 0; offset < length;) {
        const char* entry = buffer + offset;
        const size_t left = length - offset;
        const size_t entry_length = strnlen(entry, left);
        if (entry_length == left) break;
        if (std::string_view(entry, entry_length) == "SUBSYSTEM=power_supply") return true;
        offset += entry_length + 1;
    }
    return false;
}

}

int main(int, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());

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
                        health->Poll(false);
                    }
                }
            }
        }
    }
}
