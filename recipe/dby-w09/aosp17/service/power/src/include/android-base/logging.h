#pragma once

namespace android::base {

class NullLogStream final {
  public:
    template <typename T>
    NullLogStream& operator<<(const T&) {
        return *this;
    }
};

}

#define LOG(severity) ::android::base::NullLogStream()
