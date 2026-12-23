// SPDX-License-Identifier: 0BSD
// Adapted Barista's keyboard and NFC transaction handling for libbarista on 2026-12-13. See NOTICE.md.

#pragma once

#include "wire.hpp"

#include <chrono>
#include <optional>
#include <utility>

namespace barista::detail
{
    struct Command
    {
        wire::Type type;
        uint32_t id;
        std::vector<uint8_t> payload;
        bool Send(Connection& socket) const { return wire::Send(socket, type, id, 0, payload); }
    };

    // The game may replace a keyboard before its previous cancellation arrives.
    // Preserve outbound order independently of the order in which replies arrive.
    class KeyboardQueue
    {
        struct Entry
        {
            uint32_t id = 0, limit = 0;
            uint64_t order = 0;
            bool cancelling = false;
            std::optional<Command> command;
            std::optional<barista_keyboard_result> result;
        };
        std::array<Entry, 16> entries{};
        uint64_t serial = 0;

        void Finish(Entry& item, const barista_keyboard_result& result)
        {
            item.command.reset();
            item.result = result;
            item.order = ++serial;
        }

        void Abort(Entry& item)
        {
            barista_keyboard_result reply{};
            reply.id = item.id;
            reply.outcome = BARISTA_KEYBOARD_CANCELLED;
            Finish(item, reply);
        }

    public:
        barista_status Start(Command value, uint32_t limit)
        {
            Entry* slot = nullptr;
            for (auto& item : entries)
            {
                if (item.id == value.id) return BARISTA_BUSY;
                if (!item.id && !slot) slot = &item;
            }
            if (!slot) return BARISTA_BUSY;
            slot->id = value.id;
            slot->limit = limit;
            slot->order = ++serial;
            slot->command = std::move(value);
            return BARISTA_OK;
        }

        bool Pending() const
        {
            for (const auto& item : entries)
                if (item.command) return true;
            return false;
        }

        std::optional<Command> Take()
        {
            Entry* first = nullptr;
            for (auto& item : entries)
                if (item.command && (!first || item.order < first->order)) first = &item;
            if (!first) return {};
            return std::exchange(first->command, std::nullopt);
        }

        bool Reply(uint32_t id, std::span<const uint8_t> payload)
        {
            for (auto& item : entries)
            {
                if (item.id != id || item.result) continue;
                if (item.command && !item.cancelling) return false;
                barista_keyboard_result reply{};
                reply.id = id;
                if (!wire::DecodeKeyboard(payload, item.limit, reply)) return false;
                Finish(item, reply);
                return true;
            }
            return true; // Already retired.
        }

        barista_status Cancel(uint32_t id)
        {
            if (!id) return BARISTA_INVALID_ARGUMENT;
            for (auto& item : entries)
            {
                if (item.id != id || item.result) continue;
                if (item.cancelling) return BARISTA_OK;
                if (item.command) Abort(item);
                else
                {
                    item.cancelling = true;
                    item.command = Command{wire::KeyboardCancel, id, {}};
                    item.order = ++serial;
                }
                return BARISTA_OK;
            }
            return BARISTA_NO_DATA;
        }

        void Abort()
        {
            for (auto& item : entries)
                if (item.id && !item.result) Abort(item);
        }

        barista_status Poll(barista_keyboard_result* out)
        {
            Entry* first = nullptr;
            for (auto& item : entries)
                if (item.result && (!first || item.order < first->order)) first = &item;
            if (!first) return BARISTA_NO_DATA;
            *out = *first->result;
            *first = {};
            return BARISTA_OK;
        }
    };

    class NfcRequest
    {
        using Clock = std::chrono::steady_clock;
        using Image = std::array<uint8_t, BARISTA_NFC_BYTES>;
        std::optional<barista_nfc_result> verified, result;
        std::optional<Command> command;
        uint32_t id = 0, generation = 0;
        bool writing = false, checking = false, sent = false, cancelling = false;
        Clock::time_point deadline{};
        Image image{};

        bool Matches(const barista_nfc_result& previous) const
        {
            return verified && verified->id == previous.id && verified->generation == previous.generation &&
                   verified->outcome == previous.outcome &&
                   std::memcmp(verified->pages, previous.pages, BARISTA_NFC_BYTES) == 0;
        }

        static bool ValidSave(const uint8_t* original, const uint8_t* desired)
        {
            // The engine additionally checks physical UID, tag version and fresh
            // readback. Only the save ranges allowed by IsAmiiboSave may change.
            constexpr uint8_t marker[]{0xf1, 0x10, 0xff, 0xee};
            return std::memcmp(original + 12, marker, 4) == 0 &&
                   std::memcmp(original, desired, 17) == 0 && original[19] == desired[19] &&
                   std::memcmp(original + 52, desired + 52, 76) == 0 &&
                   std::memcmp(original + 520, desired + 520, 20) == 0;
        }

        void Begin(Command value, Clock::duration timeout)
        {
            verified.reset();
            id = value.id;
            sent = cancelling = false;
            writing = value.type == wire::NfcWrite;
            command = std::move(value);
            deadline = Clock::now() + timeout;
        }

        void Finish(barista_nfc_result reply)
        {
            reply.id = id;
            if (reply.outcome == BARISTA_NFC_FOUND || reply.outcome == BARISTA_NFC_WRITTEN)
                verified = reply;
            result = reply;
            command.reset();
            id = 0;
            image.fill(0);
        }

        void End(uint32_t outcome)
        {
            barista_nfc_result reply{};
            reply.outcome = outcome;
            Finish(reply);
        }

    public:
        bool Pending() const { return command.has_value(); }

        std::optional<Command> Take()
        {
            if (command) sent = true;
            return std::exchange(command, std::nullopt);
        }

        barista_status Scan(uint32_t request, uint32_t timeout, const barista_nfc_result* previous)
        {
            if (id || result) return BARISTA_BUSY;
            if (previous && !Matches(*previous)) return BARISTA_STALE;
            std::vector<uint8_t> data(4);
            wire::Put(data.data(), timeout);
            checking = previous != nullptr;
            if (previous) std::copy_n(previous->pages, image.size(), image.begin());
            // Allow the engine's final read and its own 12-second grace period.
            Begin({wire::NfcScan, request, std::move(data)}, std::chrono::milliseconds(timeout + 15000u));
            return BARISTA_OK;
        }

        barista_status Write(uint32_t request, const barista_nfc_result& previous, const uint8_t* desired)
        {
            if (id || result) return BARISTA_BUSY;
            if (!Matches(previous)) return BARISTA_STALE;
            if (!ValidSave(previous.pages, desired)) return BARISTA_INVALID_ARGUMENT;
            std::vector<uint8_t> data(4 + 2 * BARISTA_NFC_BYTES);
            generation = previous.generation;
            wire::Put(data.data(), generation);
            std::copy_n(previous.pages, image.size(), data.begin() + 4);
            std::copy_n(desired, image.size(), data.begin() + 4 + image.size());
            std::copy_n(desired, image.size(), image.begin());
            checking = false;
            Begin({wire::NfcWrite, request, std::move(data)}, std::chrono::seconds(65));
            return BARISTA_OK;
        }

        bool Reply(uint32_t request, std::span<const uint8_t> payload)
        {
            if (request != id) return true;
            if (!sent) return false;
            barista_nfc_result reply{};
            if (!wire::DecodeNfc(payload, reply)) return false;
            if (reply.outcome == BARISTA_NFC_WRITTEN)
            {
                if (!writing) return false;
                if (reply.generation != generation + 1u || !std::equal(image.begin(), image.end(), reply.pages))
                {
                    End(BARISTA_NFC_UNCONFIRMED);
                    return true;
                }
            }
            else if (reply.outcome == BARISTA_NFC_FOUND)
            {
                if (writing) return false;
                // NTAG215 UID bytes straddle the block check byte at index 3.
                if (checking && (std::memcmp(image.data(), reply.pages, 3) ||
                                 std::memcmp(image.data() + 4, reply.pages + 4, 4)))
                {
                    End(BARISTA_NFC_CHANGED);
                    return true;
                }
            }
            Finish(reply);
            return true;
        }

        barista_status Cancel(uint32_t target)
        {
            if (!target) return BARISTA_INVALID_ARGUMENT;
            if (target != id) return BARISTA_NO_DATA;
            if (cancelling) return BARISTA_OK;
            if (!sent) End(BARISTA_NFC_CANCELLED);
            else
            {
                // A submitted write may still complete. Never invent cancellation.
                cancelling = true;
                command = Command{wire::NfcCancel, id, {}};
            }
            return BARISTA_OK;
        }

        bool Expired()
        {
            if (!id || Clock::now() < deadline) return false;
            End(writing && sent ? BARISTA_NFC_UNCONFIRMED : BARISTA_NFC_TIMED_OUT);
            return true;
        }

        void Abort()
        {
            verified.reset();
            if (id) End(writing && sent ? BARISTA_NFC_UNCONFIRMED : BARISTA_NFC_CANCELLED);
        }

        barista_status Poll(barista_nfc_result* out)
        {
            if (!result) return BARISTA_NO_DATA;
            *out = *result;
            result.reset();
            return BARISTA_OK;
        }
    };
}
