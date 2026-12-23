// SPDX-License-Identifier: 0BSD
// Adapted from Barista core/api/app_hook.h (b41ece5). See NOTICE.md.

#pragma once

#include <cstdint>
#include <string>

namespace barista::api
{
struct KeyboardRequest
{
    uint32_t id = 0;
    std::string title = "Enter text";
    std::string initialText;
    uint32_t maxCharacters = 256;
    bool password = false;
};
enum class KeyboardOutcome : uint32_t { Submitted = 0, Cancelled = 1, Busy = 2 };
struct KeyboardResult
{
    uint32_t id = 0;
    KeyboardOutcome outcome = KeyboardOutcome::Cancelled;
    std::string text;
};
struct KeyboardCommand
{
    KeyboardRequest request;
    bool cancel = false;
    uint64_t connectionRevision = 0; // Server-side connection identity, never on the wire.
};
}
