#include "util/random.h"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <cerrno>
#include <string>

#include "util/errno.h"
#include "util/fd.h"

namespace berth {

namespace {

constexpr char kHex[] = "0123456789abcdef";

// Kernel has no getrandom or the pool is not initialized yet (EAGAIN without
// GRND_NONBLOCK never happens, but old kernels return ENOSYS).
Result<std::string> read_urandom(const std::size_t bytes) {
  const FdGuard fd(::open("/dev/urandom", O_RDONLY | O_CLOEXEC));
  if (fd.get() < 0) {
    return Error("random: open /dev/urandom: " + errno_text(errno));
  }
  std::string raw(bytes, '\0');
  std::size_t filled = 0;
  while (filled < bytes) {
    const ssize_t n = ::read(fd.get(), raw.data() + filled, bytes - filled);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return Error("random: read /dev/urandom: " + errno_text(errno));
    }
    if (n == 0) {
      return Error("random: /dev/urandom closed early");
    }
    filled += static_cast<std::size_t>(n);
  }
  return raw;
}

Result<std::string> random_bytes(const std::size_t bytes) {
  if (bytes == 0) {
    return std::string();
  }
  std::string raw(bytes, '\0');
  std::size_t filled = 0;
  while (filled < bytes) {
    const ssize_t n = ::getrandom(raw.data() + filled, bytes - filled, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if (errno == ENOSYS || errno == EAGAIN)
        return read_urandom(bytes);
      return Error("random: getrandom: " + errno_text(errno));
    }
    if (n == 0) {
      return Error("random: getrandom returned 0");
    }
    filled += static_cast<std::size_t>(n);
  }
  return raw;
}

}

Result<std::string> random_hex(const std::size_t bytes) {
  const Result<std::string> raw = random_bytes(bytes);
  if (raw.is_err()) {
    return raw;
  }
  std::string out;
  out.reserve(raw.value().size() * 2);
  for (const char byte : raw.value()) {
    const auto value = static_cast<unsigned char>(byte);
    out.push_back(kHex[value >> 4U]);
    out.push_back(kHex[value & 0x0FU]);
  }
  return out;
}

}
