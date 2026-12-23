#include <aidl/android/hardware/power/BnPower.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <fcntl.h>
#include <unistd.h>

using aidl::android::hardware::power::BnPower;
using aidl::android::hardware::power::Boost;
using aidl::android::hardware::power::ChannelConfig;
using aidl::android::hardware::power::CompositionData;
using aidl::android::hardware::power::CompositionUpdate;
using aidl::android::hardware::power::CpuHeadroomParams;
using aidl::android::hardware::power::CpuHeadroomResult;
using aidl::android::hardware::power::GpuHeadroomParams;
using aidl::android::hardware::power::GpuHeadroomResult;
using aidl::android::hardware::power::IPower;
using aidl::android::hardware::power::IPowerHintSession;
using aidl::android::hardware::power::Mode;
using aidl::android::hardware::power::SessionConfig;
using aidl::android::hardware::power::SessionTag;
using aidl::android::hardware::power::SupportInfo;

namespace {

int WriteGestureEnable(bool enabled) {
  const char* paths[] = {
      "/sys/module/novatek_n9z/parameters/gesture_enable",
      "/sys/module/novatek-n9z/parameters/gesture_enable",
  };
  for (const char* path : paths) {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    const char value = enabled ? '1' : '0';
    ssize_t written = ::write(fd, &value, 1);
    ::close(fd);
    if (written == 1) {
      return 0;
    }
  }
  return -1;
}

class StrayPower final : public BnPower {
 public:
  ndk::ScopedAStatus setMode(Mode type, bool enabled) override {
    if (type == Mode::DOUBLE_TAP_TO_WAKE) {
      (void)WriteGestureEnable(enabled);
    }
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus isModeSupported(Mode, bool* supported) override {
    *supported = true;
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus setBoost(Boost, int32_t) override {
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus isBoostSupported(Boost, bool* supported) override {
    *supported = true;
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus createHintSession(
          int32_t, int32_t, const std::vector<int32_t>&, int64_t,
          std::shared_ptr<IPowerHintSession>*) override {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
  }

  ndk::ScopedAStatus createHintSessionWithConfig(
          int32_t, int32_t, const std::vector<int32_t>&, int64_t, SessionTag, SessionConfig*,
          std::shared_ptr<IPowerHintSession>*) override {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
  }

  ndk::ScopedAStatus getHintSessionPreferredRate(int64_t* nanos) override {
    *nanos = 1000000;
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus getSessionChannel(int32_t, int32_t, ChannelConfig*) override {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
  }

  ndk::ScopedAStatus closeSessionChannel(int32_t, int32_t) override {
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus getSupportInfo(SupportInfo* info) override {
    *info = SupportInfo{};
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus getCpuHeadroom(const CpuHeadroomParams&,
                                    CpuHeadroomResult*) override {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
  }

  ndk::ScopedAStatus getGpuHeadroom(const GpuHeadroomParams&,
                                    GpuHeadroomResult*) override {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
  }

  ndk::ScopedAStatus sendCompositionData(const std::vector<CompositionData>&) override {
    return ndk::ScopedAStatus::ok();
  }

  ndk::ScopedAStatus sendCompositionUpdate(const CompositionUpdate&) override {
    return ndk::ScopedAStatus::ok();
  }
};

}  // namespace

int main() {
  ABinderProcess_setThreadPoolMaxThreadCount(0);
  std::shared_ptr<BnPower> power = ndk::SharedRefBase::make<StrayPower>();
  const std::string instance = std::string() + IPower::descriptor + "/default";
  binder_status_t status = AServiceManager_addService(power->asBinder().get(), instance.c_str());
  if (status != STATUS_OK) {
    return EXIT_FAILURE;
  }
  ABinderProcess_joinThreadPool();
  return EXIT_FAILURE;
}
