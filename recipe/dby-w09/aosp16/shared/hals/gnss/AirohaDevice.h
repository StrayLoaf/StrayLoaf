// SPDX-License-Identifier: GPL-3.0-or-later
// AG3335 控制面：电源、宿主唤醒脉冲、SE0 串口与 $PAIR 初始化命令。
#pragma once

#include <string>

namespace aidl::android::hardware::gnss::dby {

class AirohaDevice {
  public:
    enum class ReadResult {
        kLine,
        kTimeout,
        kError,
    };

    AirohaDevice() = default;
    ~AirohaDevice() { Stop(); }

    AirohaDevice(const AirohaDevice&) = delete;
    AirohaDevice& operator=(const AirohaDevice&) = delete;

    // 上电并完成固件唤醒与 GNSS 子系统初始化；重复调用前会先关闭旧句柄。
    bool Start();

    // 断电并关闭串口与控制节点，可重复调用。
    void Stop();

    // 读取下一条完整的 $...*HH 语句（不含 CRLF），二进制调试帧与引导日志被跳过。
    ReadResult ReadLine(std::string* line, int timeout_ms);

  private:
    bool OpenNodes();
    bool SetPower(bool on);
    bool PulseHostWakeup();
    bool SendPair(const std::string& body);
    bool WaitPairAck(const std::string& ack_id, int timeout_ms);
    bool WaitForBoot(int timeout_ms);
    bool WriteAll(const std::string& data);
    bool ExtractLine(std::string* line);

    int power_fd_ = -1;
    int tty_fd_ = -1;
    std::string buffer_;
};

}  // namespace aidl::android::hardware::gnss::dby
