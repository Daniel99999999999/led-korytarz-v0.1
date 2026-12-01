#pragma once

#include <cstdint>

namespace terminal_ui {
inline constexpr const char* kReset = "\x1b[0m";

[[nodiscard]] inline const char* logColor(const char* format) noexcept {
    if (format == nullptr || format[0] == '\0' || format[1] != ' ' || format[2] != '(') {
        return nullptr;
    }
    switch (format[0]) {
    case 'E':
        return "\x1b[91m";
    case 'W':
        return "\x1b[93m";
    case 'I':
        return "\x1b[92m";
    case 'D':
    case 'V':
        return "\x1b[97m";
    default:
        return nullptr;
    }
}

[[nodiscard]] inline std::uint32_t lineHash(const char* text) noexcept {
    std::uint32_t hash = 2'166'136'261U;
    if (text != nullptr) {
        for (const auto* cursor = text; *cursor != '\0'; ++cursor) {
            hash ^= static_cast<unsigned char>(*cursor);
            hash *= 16'777'619U;
        }
    }
    return hash;
}
} // namespace terminal_ui
