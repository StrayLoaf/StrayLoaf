/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <string>

namespace {

int WriteLedAttribute(const char* name, const char* value) {
  const std::string path = std::string("/sys/class/leds/white:flash/") + name;
  int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return -errno;
  }

  const std::string payload(value);
  ssize_t written = ::write(fd, payload.data(), payload.size());
  int saved_errno = errno;
  ::close(fd);

  if (written != static_cast<ssize_t>(payload.size())) {
    return saved_errno ? -saved_errno : -EIO;
  }
  return 0;
}

[[maybe_unused]] int SetTorch(bool enabled) {
  return WriteLedAttribute("brightness", enabled ? "255" : "0");
}

[[maybe_unused]] int TriggerFlash() {
  return WriteLedAttribute("flash_strobe", "1");
}

}  // namespace
