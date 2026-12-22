// Tests for util/random.h. Only the properties that are observable without
// a statistical claim: length, alphabet, and that two draws differ.

#include "util/random.h"

#include <string>

#include "runner.h"

TEST(random_hex_has_the_requested_byte_count) {
  const auto a = berth::random_hex(32);
  CHECK(a.is_ok());
  CHECK(a.value().size() == std::string::size_type{64});
  const auto b = berth::random_hex(4);
  CHECK(b.is_ok());
  CHECK(b.value().size() == std::string::size_type{8});
  CHECK(berth::random_hex(0).value().empty());
}

TEST(random_hex_emits_only_lowercase_hex) {
  const auto drawn = berth::random_hex(64);
  CHECK(drawn.is_ok());
  bool ok = true;
  for (const char c : drawn.value()) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      ok = false;
    }
  }
  CHECK(ok);
}

TEST(random_hex_draws_differ) {
  const auto a = berth::random_hex(32);
  const auto b = berth::random_hex(32);
  CHECK(a.is_ok());
  CHECK(b.is_ok());
  CHECK(a.value() != b.value());
}
