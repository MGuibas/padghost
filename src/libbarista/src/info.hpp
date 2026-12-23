// SPDX-License-Identifier: 0BSD

#pragma once

#include <string>
#include <string_view>

namespace barista::detail
{
    std::string effective_endpoint(std::string_view endpoint);
    bool endpoint_available(const std::string& resolved) noexcept;
}
