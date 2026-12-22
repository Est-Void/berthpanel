#pragma once

#include <cstddef>
#include <string>

#include "result.h"

namespace berth {

// CSPRNG bytes as lowercase hex (2 * bytes characters). getrandom(2) with a
// /dev/urandom fallback: std::random_device is not guaranteed to be
// cryptographically strong, so secrets never come from it.
[[nodiscard]] Result<std::string> random_hex(std::size_t bytes);

}
