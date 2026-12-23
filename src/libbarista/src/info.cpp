// SPDX-License-Identifier: 0BSD
// Adapted Barista's AppHook connection metadata parsing for libbarista on 2026-12-13. See NOTICE.md.

#include "info.hpp"
#include "transport.hpp"
#include <barista/barista.h>

#ifndef _WIN32
#include "lock.hpp"
#endif

namespace barista::detail
{
    std::string effective_endpoint(std::string_view endpoint)
    {
#ifdef _WIN32
        (void)endpoint;
        return "barista://local";
#else
        if (endpoint.empty() || endpoint == "barista://local")
            return "/run/barista/media-" + std::to_string(::geteuid()) + ".sock";
        return std::string(endpoint);
#endif
    }

    bool endpoint_available(const std::string& resolved) noexcept
    {
#ifdef _WIN32
        (void)resolved;
        return false;
#else
        struct stat info{};
        return valid_endpoint(resolved) && ::lstat(resolved.c_str(), &info) == 0 &&
               S_ISSOCK(info.st_mode) && (info.st_uid == ::geteuid() || info.st_uid == 0);
#endif
    }
}

extern "C" barista_status barista_get_app_info(const char* endpoint, barista_app_info* out)
{
    if (!out) return BARISTA_INVALID_ARGUMENT;
    *out = {};
#ifdef _WIN32
    (void)endpoint;
    return BARISTA_UNSUPPORTED;
#else
    try
    {
        const std::string_view requested = endpoint ? endpoint : "";
        if (!barista::detail::valid_endpoint(requested)) return BARISTA_INVALID_ARGUMENT;
        barista_app_info info{};
        if (!barista::detail::read_lock(barista::detail::effective_endpoint(requested) + ".lock", info))
            return BARISTA_NO_DATA;
        *out = info;
        return BARISTA_OK;
    }
    catch (...) { return BARISTA_ERROR; }
#endif
}
