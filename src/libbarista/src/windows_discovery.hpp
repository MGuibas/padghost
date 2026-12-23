// SPDX-License-Identifier: 0BSD
// Adapted Barista's Windows endpoint definitions for libbarista on 2026-12-13. See NOTICE.md.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace barista::detail::windows
{
struct Endpoint
{
    std::uint16_t port{};
    std::array<std::uint8_t, 32> key{};
};

bool discover(Endpoint& endpoint, const std::atomic_bool& stopping);
using ServiceQuery = bool (*)(std::string_view, std::string&, const std::atomic_bool&);
bool discover(Endpoint& endpoint, const std::atomic_bool& stopping, ServiceQuery query);
}
