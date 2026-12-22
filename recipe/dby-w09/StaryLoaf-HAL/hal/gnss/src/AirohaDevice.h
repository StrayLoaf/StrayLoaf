// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace aidl::android::hardware::gnss::strayloaf {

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

    bool Start();

    void Stop();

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

}
