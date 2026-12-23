// SPDX-License-Identifier: 0BSD
// Adapted Barista's RGB to I420 conversion for libbarista on 2026-12-13. See NOTICE.md.

#include "pixels.hpp"

#include <algorithm>
#include <array>
#include <cstddef>

namespace barista::detail
{
    using std::size_t;
    using std::uint8_t;

    namespace
    {
        constexpr size_t visible_width = 854;
        constexpr size_t width = 864;
        constexpr size_t height = 480;
        constexpr size_t plane_size = width * height;
        constexpr size_t frame_size = BARISTA_I420_BYTES;
        static_assert(frame_size == plane_size * 3 / 2);

        uint8_t luma(const uint8_t* pixel)
        {
            return static_cast<uint8_t>(((66 * pixel[0] + 129 * pixel[1] + 25 * pixel[2] + 128) >> 8) + 16);
        }
    }

    bool valid_video(const barista_video_frame& frame) noexcept
    {
        if (!frame.data || !frame.width || !frame.height || frame.width > 8192 || frame.height > 8192)
            return false;

        if (frame.format == BARISTA_I420)
            return frame.width == width && frame.height == height && frame.size == frame_size &&
                   (frame.stride == 0 || frame.stride == width);

        if (frame.format != BARISTA_RGB24 && frame.format != BARISTA_RGBA32)
            return false;

        const size_t row_bytes = frame.width * (frame.format == BARISTA_RGB24 ? 3u : 4u);
        const size_t stride = frame.stride ? frame.stride : row_bytes;
        // The last row need not have trailing padding. Divide before multiplying
        // so an oversized caller-supplied stride cannot wrap the byte count.
        return stride >= row_bytes && frame.size >= row_bytes &&
               (frame.size - row_bytes) / stride >= frame.height - 1;
    }

    std::vector<uint8_t> convert_video(const barista_video_frame& frame)
    {
        if (!valid_video(frame))
            return {};
        if (frame.format == BARISTA_I420)
            return {frame.data, frame.data + frame_size};

        const size_t pixel_bytes = frame.format == BARISTA_RGB24 ? 3 : 4;
        const size_t stride = frame.stride ? frame.stride : frame.width * pixel_bytes;
        const bool extend_edge = frame.width == visible_width && frame.height == height;
        std::array<size_t, width> offsets;
        for (size_t x = 0; x < width; ++x)
        {
            // Only a native GamePad surface has an invisible right margin.
            const size_t source = extend_edge ? std::min(x, visible_width - 1) : x * frame.width / width;
            offsets[x] = source * pixel_bytes;
        }

        std::vector<uint8_t> output(frame_size);
        auto* u = output.data() + plane_size;
        auto* v = u + plane_size / 4;
        for (size_t y = 0; y < height; y += 2)
        {
            const auto* top = frame.data + (y * frame.height / height) * stride;
            const auto* bottom = frame.data + ((y + 1) * frame.height / height) * stride;
            auto* dst = output.data() + y * width;
            for (size_t x = 0; x < width; x += 2)
            {
                const auto* p = top + offsets[x];
                const auto* q = top + offsets[x + 1];
                const auto* s = bottom + offsets[x];
                const auto* t = bottom + offsets[x + 1];
                dst[x] = luma(p);
                dst[x + 1] = luma(q);
                dst[width + x] = luma(s);
                dst[width + x + 1] = luma(t);

                // Match AppHook's limited-range BT.601 rounding. Average RGB
                // over each 2x2 block before computing its single chroma pair.
                const int r = (p[0] + q[0] + s[0] + t[0]) / 4;
                const int g = (p[1] + q[1] + s[1] + t[1]) / 4;
                const int b = (p[2] + q[2] + s[2] + t[2]) / 4;
                *u++ = static_cast<uint8_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                *v++ = static_cast<uint8_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
        return output;
    }
}
