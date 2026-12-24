// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#ifndef EXPERIMENT_FABRIC_APPS_ARGUMENTS_HPP
#define EXPERIMENT_FABRIC_APPS_ARGUMENTS_HPP

#include <charconv>
#include <iostream>
#include <string>
#include <system_error>

namespace ef_tools {

/// Reads a complete decimal number of the target's range. A port, identity, or
/// count that is not such a number must not become a different one.
template <typename Number>
[[nodiscard]] bool parse_number(const std::string& option, const std::string& text, Number& out) {
  Number value{};
  const char* const end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end) {
    std::cerr << option << " expects an unsigned number in range, got '" << text << "'\n";
    return false;
  }
  out = value;
  return true;
}

}  // namespace ef_tools

#endif  // EXPERIMENT_FABRIC_APPS_ARGUMENTS_HPP
