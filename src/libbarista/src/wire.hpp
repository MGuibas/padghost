// SPDX-License-Identifier: 0BSD
// Adapted Barista's MUG1 protocol and GamePad decoding for libbarista on 2026-12-13. See NOTICE.md.

#pragma once

#include <barista/barista.h>
#include <barista/engine/api/gamepad_motion.h>
#include <barista/engine/api/keyboard_text.h>
#include "transport.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace barista::wire
{
    // Private Barista MUG1 codec. Keep packet layout out of the public ABI.
    constexpr uint32_t Magic = 0x3147554d, MotionCapability = 0x31554d49, NfcCapability = 0x3143464e;
    constexpr size_t Header = 16, Chunk = 16384;
    enum Type : uint32_t
    {
        Video = 1, Idle = 2, Active = 3, Pcm = 4, Input = 5, Reject = 6, Rumble = 7,
        KeyboardOpen = 8, KeyboardCancel = 9, KeyboardReply = 10,
        NfcCapabilities = 11, NfcScan = 12, NfcWrite = 13, NfcCancel = 14, NfcReply = 15
    };

    inline void Put(uint8_t* dst, uint32_t value)
    {
        for (unsigned i = 0; i < 4; ++i)
            dst[i] = static_cast<uint8_t>(value >> (8 * i));
    }

    inline uint32_t Get(const uint8_t* src)
    {
        return src[0] | uint32_t(src[1]) << 8 | uint32_t(src[2]) << 16 | uint32_t(src[3]) << 24;
    }

    inline std::span<const uint8_t> EncodeRecord(std::array<uint8_t, Header + Chunk>& record,
        Type type, uint32_t id, uint32_t offset, std::span<const uint8_t> payload)
    {
        if (payload.size() > Chunk) return {};
        Put(record.data(), Magic);
        Put(record.data() + 4, type);
        Put(record.data() + 8, id);
        Put(record.data() + 12, offset);
        std::copy(payload.begin(), payload.end(), record.begin() + Header);
        return std::span(record).first(Header + payload.size());
    }

    inline bool Send(detail::Connection& connection, Type type, uint32_t id, uint32_t offset,
                     std::span<const uint8_t> payload)
    {
        std::array<uint8_t, Header + Chunk> storage;
        const auto record = EncodeRecord(storage, type, id, offset, payload);
        return !record.empty() && connection.send(record);
    }

    constexpr size_t MotionInputBytes = 128 + 6 * sizeof(uint32_t);
    inline bool ValidMotion(const GamePadMotion& motion)
    {
        for (size_t axis = 0; axis < 3; ++axis)
        {
            const float accel = motion.accelerationG[axis];
            const float gyro = motion.angularVelocityDegreesPerSecond[axis];
            if (!std::isfinite(accel) || std::abs(accel) > 16.0f ||
                !std::isfinite(gyro) || std::abs(gyro) > 100000.0f)
                return false;
        }
        return true;
    }
    inline std::array<uint8_t, MotionInputBytes> EncodeInput(std::span<const uint8_t, 128> report,
                                                             const GamePadMotion& motion)
    {
        std::array<uint8_t, MotionInputBytes> bytes;
        std::copy(report.begin(), report.end(), bytes.begin());
        const auto sample = ValidMotion(motion) ? motion : DecodeGamePadMotion(report);
        for (size_t axis = 0; axis < 3; ++axis)
        {
            Put(bytes.data() + 128 + axis * 4, std::bit_cast<uint32_t>(sample.accelerationG[axis]));
            Put(bytes.data() + 140 + axis * 4, std::bit_cast<uint32_t>(sample.angularVelocityDegreesPerSecond[axis]));
        }
        return bytes;
    }

    inline bool DecodeInput(std::span<const uint8_t> data, barista_input& out)
    {
        if (data.size() != 128 && data.size() != MotionInputBytes) return false;
        std::copy_n(data.begin(), 128, out.raw);
        auto motion = DecodeGamePadMotion(data.first<128>());
        if (data.size() == MotionInputBytes)
        {
            auto sample = motion;
            for (size_t i = 0; i < 3; ++i)
            {
                const auto accel = std::bit_cast<float>(Get(data.data() + 128 + 4 * i));
                const auto gyro = std::bit_cast<float>(Get(data.data() + 140 + 4 * i));
                sample.accelerationG[i] = accel;
                sample.angularVelocityDegreesPerSecond[i] = gyro;
            }
            if (ValidMotion(sample)) motion = sample;
        }
        out.sequence = motion.sequence;
        std::copy_n(motion.accelerationG.begin(), 3, out.acceleration_g);
        std::copy_n(motion.angularVelocityDegreesPerSecond.begin(), 3, out.gyro_dps);
        out.buttons = uint32_t(data[80]) << 16 | uint32_t(data[2]) << 8 | data[3];
        for (size_t axis = 0; axis < 4; ++axis)
        {
            const size_t pos = 6 + 2 * axis;
            int value = std::clamp((data[pos] | int(data[pos + 1]) << 8) - 2050, -1150, 1150);
            if (std::abs(value) < 115) value = 0;
            out.sticks[axis] = static_cast<int16_t>(value * 32767 / 1150 * (axis % 2 ? -1 : 1));
        }

        unsigned pressure = 0;
        for (unsigned i = 0; i < 4; ++i)
            pressure |= ((data[37 + i * 2] >> 4) & 7u) << (3 * i);
        out.touch_pressure = static_cast<uint16_t>(pressure);
        if (pressure)
        {
            int x = 0, y = 0;
            for (unsigned i = 36; i < 76; i += 4)
            {
                x += data[i] | ((data[i + 1] & 15) << 8);
                y += data[i + 2] | ((data[i + 3] & 15) << 8);
            }
            out.touch_x = std::clamp((-23.1097f + (x / 10) * 0.2210755f) / 854.0f, 0.0f, 1.0f);
            out.touch_y = std::clamp((507.639f - (y / 10) * 0.12772f) / 480.0f, 0.0f, 1.0f);
        }
        return true;
    }

    inline bool ValidText(std::string_view text, size_t limit)
    {
        std::vector<uint32_t> scalars;
        return api::Utf8Characters(text, scalars) && scalars.size() <= limit;
    }

    inline bool DecodeKeyboard(std::span<const uint8_t> data, uint32_t limit, barista_keyboard_result& reply)
    {
        if (data.size() < 4 || data.size() > 4100) return false;
        const uint32_t outcome = Get(data.data());
        const std::string_view text(reinterpret_cast<const char*>(data.data() + 4), data.size() - 4);
        if (outcome > BARISTA_KEYBOARD_BUSY || (outcome != BARISTA_KEYBOARD_SUBMITTED && !text.empty()) ||
            !ValidText(text, limit)) return false;
        reply.outcome = outcome;
        std::copy(text.begin(), text.end(), reply.text);
        reply.text[text.size()] = 0;
        return true;
    }

    inline bool DecodeNfc(std::span<const uint8_t> data, barista_nfc_result& reply)
    {
        if (data.size() < 8) return false;
        const uint32_t outcome = Get(data.data());
        if (outcome == BARISTA_NFC_FOUND || outcome == BARISTA_NFC_WRITTEN)
        {
            if (data.size() != 8 + BARISTA_NFC_BYTES) return false;
            std::copy(data.begin() + 8, data.end(), reply.pages);
        }
        else if (outcome < BARISTA_NFC_NO_TAG || outcome > BARISTA_NFC_CANCELLED || data.size() != 8)
            return false;
        reply.outcome = outcome;
        reply.generation = Get(data.data() + 4);
        return true;
    }
}
