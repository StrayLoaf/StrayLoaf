// SPDX-License-Identifier: GPL-3.0-or-later
// AG3335 控制面实现。
#define LOG_TAG "GnssAiroha"

#include "AirohaDevice.h"

#include <android-base/logging.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "Nmea.h"

namespace aidl::android::hardware::gnss::dby {

namespace {

// 与原厂内核驱动、anld 一致的命令字，按原样传给 ioctl
constexpr unsigned long kPowerCtrl = 0xc0ad;
constexpr unsigned long kHostWakeupCtrl = 0xc0ae;

constexpr char kPowerNode[] = "/dev/airoha_gps";
constexpr char kTtyNode[] = "/dev/ttyHS1";

double NowSeconds() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

}  // namespace

bool AirohaDevice::OpenNodes() {
    if (power_fd_ < 0) {
        power_fd_ = open(kPowerNode, O_RDWR | O_CLOEXEC);
        if (power_fd_ < 0) {
            LOG(ERROR) << "打开 " << kPowerNode << " 失败: " << std::strerror(errno);
            return false;
        }
    }
    if (tty_fd_ >= 0) return true;

    tty_fd_ = open(kTtyNode, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (tty_fd_ < 0) {
        LOG(ERROR) << "打开 " << kTtyNode << " 失败: " << std::strerror(errno);
        return false;
    }

    struct termios tio {};
    if (tcgetattr(tty_fd_, &tio) != 0) {
        LOG(ERROR) << "读取 " << kTtyNode << " 终端属性失败: " << std::strerror(errno);
        close(tty_fd_);
        tty_fd_ = -1;
        return false;
    }
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~CRTSCTS;
    cfsetispeed(&tio, B921600);
    cfsetospeed(&tio, B921600);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(tty_fd_, TCSANOW, &tio) != 0) {
        LOG(ERROR) << "配置 " << kTtyNode << " 失败: " << std::strerror(errno);
        close(tty_fd_);
        tty_fd_ = -1;
        return false;
    }
    tcflush(tty_fd_, TCIOFLUSH);
    buffer_.clear();
    return true;
}

void AirohaDevice::Stop() {
    if (power_fd_ >= 0) {
        SetPower(false);
        close(power_fd_);
        power_fd_ = -1;
    }
    if (tty_fd_ >= 0) {
        close(tty_fd_);
        tty_fd_ = -1;
    }
    buffer_.clear();
}

bool AirohaDevice::SetPower(bool on) {
    if (power_fd_ < 0) return false;
    if (ioctl(power_fd_, kPowerCtrl, on ? 1 : 0) != 0) {
        LOG(ERROR) << "切换 GNSS 电源失败: " << std::strerror(errno);
        return false;
    }
    return true;
}

bool AirohaDevice::PulseHostWakeup() {
    if (ioctl(power_fd_, kHostWakeupCtrl, 0) != 0) {
        LOG(ERROR) << "拉低宿主唤醒线失败: " << std::strerror(errno);
        return false;
    }
    usleep(50000);
    if (ioctl(power_fd_, kHostWakeupCtrl, 1) != 0) {
        LOG(ERROR) << "拉高宿主唤醒线失败: " << std::strerror(errno);
        return false;
    }
    return true;
}

bool AirohaDevice::WriteAll(const std::string& data) {
    size_t done = 0;
    while (done < data.size()) {
        ssize_t written = write(tty_fd_, data.data() + done, data.size() - done);
        if (written > 0) {
            done += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return false;
        struct pollfd pfd {};
        pfd.fd = tty_fd_;
        pfd.events = POLLOUT;
        int ready = poll(&pfd, 1, 100);
        if (ready < 0 && errno != EINTR) return false;
    }
    return true;
}

bool AirohaDevice::SendPair(const std::string& body) {
    std::string sentence = MakeNmeaSentence(body);
    if (!WriteAll(sentence)) {
        LOG(ERROR) << "写串口失败: " << std::strerror(errno);
        return false;
    }
    return true;
}

bool AirohaDevice::ExtractLine(std::string* line) {
    while (true) {
        size_t dollar = buffer_.find('$');
        if (dollar == std::string::npos) {
            buffer_.clear();
            return false;
        }
        if (dollar > 0) buffer_.erase(0, dollar);

        size_t newline = buffer_.find('\n', 1);
        if (newline == std::string::npos) {
            if (buffer_.size() > 256) {
                buffer_.erase(0, 1);
                continue;
            }
            return false;
        }

        std::string candidate = buffer_.substr(0, newline);
        buffer_.erase(0, newline + 1);
        if (!candidate.empty() && candidate.back() == '\r') candidate.pop_back();
        if (candidate.size() <= 128 && VerifyNmeaChecksum(candidate)) {
            *line = std::move(candidate);
            return true;
        }
    }
}

AirohaDevice::ReadResult AirohaDevice::ReadLine(std::string* line, int timeout_ms) {
    if (tty_fd_ < 0) return ReadResult::kError;
    double deadline = NowSeconds() + static_cast<double>(timeout_ms) / 1000.0;
    while (true) {
        if (ExtractLine(line)) return ReadResult::kLine;

        int remaining_ms = static_cast<int>((deadline - NowSeconds()) * 1000.0);
        if (remaining_ms <= 0) return ReadResult::kTimeout;

        struct pollfd pfd {};
        pfd.fd = tty_fd_;
        pfd.events = POLLIN;
        int ready = poll(&pfd, 1, remaining_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return ReadResult::kError;
        }
        if (ready == 0) return ReadResult::kTimeout;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return ReadResult::kError;

        char chunk[4096];
        ssize_t got = read(tty_fd_, chunk, sizeof(chunk));
        if (got > 0) {
            buffer_.append(chunk, static_cast<size_t>(got));
        } else if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return ReadResult::kError;
        }
    }
}

bool AirohaDevice::WaitForBoot(int timeout_ms) {
    double deadline = NowSeconds() + static_cast<double>(timeout_ms) / 1000.0;
    while (true) {
        int remaining_ms = static_cast<int>((deadline - NowSeconds()) * 1000.0);
        if (remaining_ms <= 0) return false;
        std::string line;
        ReadResult result = ReadLine(&line, remaining_ms);
        if (result == ReadResult::kError) return false;
        if (result == ReadResult::kTimeout) return false;
        if (line.rfind("$PAIR021,", 0) == 0 || line.rfind("$TMS_info_init,", 0) == 0) {
            return true;
        }
    }
}

bool AirohaDevice::WaitPairAck(const std::string& ack_id, int timeout_ms) {
    double deadline = NowSeconds() + static_cast<double>(timeout_ms) / 1000.0;
    while (true) {
        int remaining_ms = static_cast<int>((deadline - NowSeconds()) * 1000.0);
        if (remaining_ms <= 0) return false;
        std::string line;
        ReadResult result = ReadLine(&line, remaining_ms);
        if (result == ReadResult::kError) return false;
        if (result == ReadResult::kTimeout) return false;
        if (line.rfind("$PAIR001,", 0) != 0 || line.size() < 15) continue;
        if (line.compare(9, 3, ack_id) != 0 || line[12] != ',') continue;
        char status = line[13];
        if (status == '1') continue;  // 处理中，等待最终结果
        if (status == '0') return true;
        LOG(ERROR) << "PAIR 命令 " << ack_id << " 返回错误码 " << status;
        return false;
    }
}

bool AirohaDevice::Start() {
    Stop();
    if (!OpenNodes()) return false;

    if (!SetPower(false)) {
        Stop();
        return false;
    }
    usleep(300000);
    if (!SetPower(true)) {
        Stop();
        return false;
    }

    if (!WaitForBoot(3000)) {
        LOG(ERROR) << "AG3335 上电后没有输出固件启动横幅";
        Stop();
        return false;
    }
    // 启动横幅之后固件会进入 UART 睡眠，等它静下来再拉低宿主唤醒脚。
    usleep(500000);
    if (!PulseHostWakeup()) {
        Stop();
        return false;
    }
    if (!SendPair("PAIR382,1") || !WaitPairAck("382", 1000)) {
        LOG(ERROR) << "关闭 AG3335 的 UART 睡眠失败";
        Stop();
        return false;
    }
    if (!SendPair("PAIR100,1,0") || !WaitPairAck("100", 1000)) {
        LOG(ERROR) << "设置 AG3335 的 NMEA ASCII 输出模式失败";
        Stop();
        return false;
    }
    if (!SendPair("PAIR002") || !WaitPairAck("002", 3000)) {
        LOG(ERROR) << "启动 AG3335 的 GNSS 子系统失败";
        Stop();
        return false;
    }
    return true;
}

}  // namespace aidl::android::hardware::gnss::dby
