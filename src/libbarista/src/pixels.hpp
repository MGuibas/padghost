// SPDX-License-Identifier: 0BSD

#pragma once

#include <barista/barista.h>

#include <cstdint>
#include <vector>

namespace barista::detail
{
    bool valid_video(const barista_video_frame& frame) noexcept;

    // Returns tightly packed 864x480 I420, or an empty vector for an invalid frame.
    std::vector<std::uint8_t> convert_video(const barista_video_frame& frame);
}
