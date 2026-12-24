// SPDX-License-Identifier: 0BSD
// Adapted Barista's AppHook session and media handling for libbarista on 2026-12-13. See NOTICE.md.

#include <barista/barista.h>
#include "info.hpp"
#include "pixels.hpp"
#include "requests.hpp"
#include "transport.hpp"
#include "wire.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

// Padghost: receives the camera pieces; empty while nobody wants them.
namespace barista::detail { std::atomic<void (*)(const uint8_t*, size_t)> padghostCamera{nullptr}; }

namespace
{
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Bytes = std::vector<uint8_t>;
    using barista::detail::Connection;
    namespace wire = barista::wire;
    constexpr size_t MaxAudioBytes = 4800 * 4;
    constexpr uint32_t BaseCapabilities = BARISTA_CAP_VIDEO | BARISTA_CAP_AUDIO | BARISTA_CAP_INPUT |
        BARISTA_CAP_MOTION | BARISTA_CAP_RUMBLE | BARISTA_CAP_KEYBOARD | BARISTA_CAP_IDLE;

    struct Picture
    {
        uint32_t format = 0, width = 0, height = 0;
        Bytes pixels;

        explicit Picture(const barista_video_frame& src) : format(src.format), width(src.width), height(src.height)
        {
            if (format == BARISTA_I420)
            {
                pixels.assign(src.data, src.data + BARISTA_I420_BYTES);
                return;
            }
            const size_t row = width * (format == BARISTA_RGB24 ? 3u : 4u);
            const size_t stride = src.stride ? src.stride : row;
            if (stride == row)
                pixels.assign(src.data, src.data + row * height);
            else
            {
                pixels.resize(row * height);
                for (size_t y = 0; y < height; ++y)
                    std::memcpy(pixels.data() + y * row, src.data + y * stride, row);
            }
        }

        Bytes Convert()
        {
            if (format == BARISTA_I420) return std::move(pixels);
            return barista::detail::convert_video({format, width, height, pixels.data(), pixels.size(), 0});
        }
    };

    using barista::detail::Command;
}

struct barista_session
{
    const std::string endpoint, resolved;
    std::recursive_mutex callbackMutex;
    barista_input_callback callback = nullptr;
    void* callbackUser = nullptr;
    std::shared_ptr<const Bytes> idle;
    uint64_t idleRevision = 0, audioChunks = 0;
    std::string rejection;
    bool restart = false;
    std::atomic_bool stopping{false};
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    Connection* connection = nullptr;
    barista_stats stats{};
    bool dirty = true, rumble = false;
    uint64_t mediaEpoch = 0;
    std::optional<Picture> pending;
    Bytes audio;
    std::optional<barista_input> input;
    Clock::time_point received;
    std::atomic<int64_t> pulse{0}; // Padghost: last keepalive from the relay, in ms (0 = none yet)
    barista::detail::KeyboardQueue keyboard;
    barista::detail::NfcRequest nfc;

    explicit barista_session(std::string path)
        : endpoint(std::move(path)), resolved(barista::detail::effective_endpoint(endpoint))
    {
        stats.active = 1;
        audio.reserve(MaxAudioBytes);
        worker = std::thread([this] { Run(); });
    }

    ~barista_session()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            if (connection) connection->shutdown();
        }
        wake.notify_all();
        worker.join();
    }

    static int64_t Now()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    }

    void ClearMedia()
    {
        ++mediaEpoch;
        pending.reset();
        audio.clear();
        rumble = false;
    }

    bool Handle(std::span<const uint8_t> record)
    {
        if (record.size() < wire::Header || wire::Get(record.data()) != wire::Magic) return false;
        const uint32_t type = wire::Get(record.data() + 4);
        const uint32_t id = wire::Get(record.data() + 8);
        if (wire::Get(record.data() + 12) != 0) return false;
        const auto payload = record.subspan(wire::Header);
        if (type == 100) // Padghost: relay keepalive. QEMU keeps the socket open after the guest side closes.
        {
            pulse = Now();
            return true;
        }
        if (type == 101) // Padghost: a piece of a GamePad camera frame (total size, offset, H.264)
        {
            if (const auto sink = barista::detail::padghostCamera.load()) sink(payload.data(), payload.size());
            return true;
        }
        if (type == wire::Input)
        {
            barista_input report{};
            if (!wire::DecodeInput(payload, report)) return false;
            const auto now = Clock::now();
            report.received_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            {
                std::lock_guard lock(mutex);
                if (!stats.connected || stopping) return false;
                report.revision = stats.revision;
                ++stats.input_reports;
                input = report;
                received = now;
            }
            // No session lock during a callback. Unregister waits for any
            // invocation to finish, including when the caller owns the context.
            std::lock_guard callbackLock(callbackMutex);
            if (callback) callback(&report, callbackUser);
            return true;
        }
        std::lock_guard lock(mutex);
        if (type == wire::Reject)
        {
            stats.rejected = 1;
            rejection.assign(reinterpret_cast<const char*>(payload.data()), std::min<size_t>(payload.size(), 1023));
            return false;
        }
        if (type == wire::NfcCapabilities && id == 0 && payload.size() == 4)
        {
            const uint32_t flags = wire::Get(payload.data());
            stats.capabilities &= ~uint32_t(BARISTA_CAP_NFC | BARISTA_CAP_NFC_WRITE);
            if (flags & 1u) stats.capabilities |= BARISTA_CAP_NFC;
            if ((flags & 3u) == 3u) stats.capabilities |= BARISTA_CAP_NFC_WRITE;
            return true;
        }
        if (type == wire::KeyboardReply && id) return keyboard.Reply(id, payload);
        if (type == wire::NfcReply && id) return nfc.Reply(id, payload);
        return false;
    }

    void Read(Connection& socket) noexcept
    {
        try
        {
            std::array<uint8_t, wire::Header + wire::Chunk> record;
            size_t size = 0;
            while (!stopping && socket.receive(record, size) && size <= record.size())
                if (!Handle(std::span(record).first(size))) break;
        }
        catch (...) {} // Transport failure and malformed replies end this connection.
        {
            std::lock_guard lock(mutex);
            stats.connected = stats.capabilities = 0;
        }
        socket.shutdown();
        wake.notify_all();
    }

    void Write(Connection& socket)
    {
        auto heartbeat = Clock::now();
        uint32_t frameId = 0;
        Bytes pcm, video;
        std::shared_ptr<const Bytes> logo;
        uint64_t sentIdle = 0;
        pcm.reserve(MaxAudioBytes);
        size_t offset = 0;
        uint64_t epoch = 0;
        while (!stopping)
        {
            std::optional<Picture> picture;
            std::optional<Command> text, scan;
            bool announce;
            uint8_t active, vibrating;
            {
                std::unique_lock lock(mutex);
                wake.wait_until(lock, heartbeat, [&] {
                    return stopping || !stats.connected || dirty || keyboard.Pending() || nfc.Pending() ||
                           pending || !video.empty() || logo || sentIdle != idleRevision || !audio.empty();
                });
                if (stopping || !stats.connected || nfc.Expired()) break;
                if (const int64_t last = pulse; last && Now() - last > 6000) break;
                announce = dirty || Clock::now() >= heartbeat;
                active = static_cast<uint8_t>(stats.active);
                vibrating = static_cast<uint8_t>(rumble);
                dirty = false;
                text = keyboard.Take();
                scan = nfc.Take();
                pcm.swap(audio);
                if (epoch != mediaEpoch)
                {
                    video.clear();
                    epoch = mediaEpoch;
                }
                // Idle and active frames share one assembly buffer in AppHook.
                // Complete one picture before starting the other.
                if (video.empty() && !logo)
                {
                    if (idle && sentIdle != idleRevision)
                    {
                        logo = idle;
                        sentIdle = idleRevision;
                        offset = 0;
                        ++frameId;
                    }
                    else if (pending)
                        picture = std::exchange(pending, std::nullopt);
                }
            }

            // No locks across conversion or I/O. Revisit control and PCM between
            // video chunks so a full picture cannot monopolize the writer.
            if (announce)
            {
                if (!wire::Send(socket, wire::Active, wire::MotionCapability, wire::NfcCapability, {&active, 1}) ||
                    !wire::Send(socket, wire::Rumble, 0, 0, {&vibrating, 1})) return;
                heartbeat = Clock::now() + 100ms;
            }
            if ((text && !text->Send(socket)) || (scan && !scan->Send(socket))) return;
            for (size_t pos = 0; pos < pcm.size(); pos += wire::Chunk)
                if (!wire::Send(socket, wire::Pcm, 0, 0,
                    std::span(pcm).subspan(pos, std::min(wire::Chunk, pcm.size() - pos)))) return;
            if (!pcm.empty())
            {
                std::lock_guard lock(mutex);
                audioChunks += (pcm.size() + wire::Chunk - 1) / wire::Chunk;
                pcm.clear();
            }

            if (picture)
            {
                video = picture->Convert();
                if (video.size() != BARISTA_I420_BYTES) return;
                offset = 0;
                ++frameId;
            }
            const auto& bytes = logo ? *logo : video;
            if (bytes.empty()) continue;
            const size_t count = std::min(wire::Chunk, bytes.size() - offset);
            if (!wire::Send(socket, logo ? wire::Idle : wire::Video, frameId, static_cast<uint32_t>(offset),
                            std::span(bytes).subspan(offset, count))) return;
            offset += count;
            if (offset == bytes.size())
            {
                if (logo) logo.reset();
                else
                {
                    video.clear();
                    std::lock_guard lock(mutex);
                    ++stats.frames_sent;
                }
            }
        }
    }

    void Serve(Connection& socket)
    {
        {
            std::lock_guard lock(mutex);
            if (stopping || restart) return;
            connection = &socket;
            ++stats.revision;
            stats.connected = 1;
            stats.rejected = 0;
            rejection.clear();
            stats.capabilities = BaseCapabilities;
            dirty = true;
            pulse = 0;
        }
        std::thread reader;
        try
        {
            reader = std::thread([&] { Read(socket); });
            Write(socket);
        }
        catch (...) {} // Always wake and join the reader before destroying the transport.
        socket.shutdown();
        if (reader.joinable()) reader.join();
        std::lock_guard lock(mutex);
        connection = nullptr;
        stats.connected = stats.capabilities = 0;
        ClearMedia();
        input.reset();
        keyboard.Abort();
        nfc.Abort();
    }

    void Run() noexcept
    {
        while (!stopping)
        {
            try
            {
                auto socket = barista::detail::connect_transport(endpoint, stopping);
                if (socket) Serve(*socket);
            }
            catch (...) {} // Discovery can fail while the service is restarting.
            std::unique_lock lock(mutex);
            wake.wait_for(lock, 500ms, [&] { return stopping || restart; });
            restart = false;
        }
    }
};

extern "C" {

uint32_t barista_abi_version(void) { return BARISTA_ABI_VERSION; }

const char* barista_status_string(barista_status status)
{
    switch (status)
    {
        case BARISTA_OK: return "OK";
        case BARISTA_REPLACED: return "Accepted, replacing older queued media";
        case BARISTA_INVALID_ARGUMENT: return "Invalid argument";
        case BARISTA_ABI_MISMATCH: return "Incompatible libbarista ABI";
        case BARISTA_DISCONNECTED: return "Disconnected";
        case BARISTA_INACTIVE: return "Session inactive";
        case BARISTA_BUSY: return "Busy";
        case BARISTA_NO_DATA: return "No data";
        case BARISTA_UNSUPPORTED: return "Feature unavailable";
        case BARISTA_ERROR: return "Internal error";
        case BARISTA_STALE: return "Tag or connection changed. Scan again";
        default: return "Unknown status";
    }
}

barista_status barista_open(uint32_t abi, const char* endpoint, barista_session** out)
{
    if (!out) return BARISTA_INVALID_ARGUMENT;
    *out = nullptr;
    if (abi != BARISTA_ABI_VERSION) return BARISTA_ABI_MISMATCH;
    if (!endpoint) endpoint = "";
    if (!barista::detail::valid_endpoint(endpoint)) return BARISTA_INVALID_ARGUMENT;
    try
    {
        *out = new barista_session(endpoint);
        return BARISTA_OK;
    }
    catch (...) { return BARISTA_ERROR; }
}

void barista_close(barista_session* s) { delete s; }

int barista_connected(barista_session* s)
{
    if (!s) return 0;
    std::lock_guard lock(s->mutex);
    return s->stats.connected != 0;
}

uint32_t barista_capabilities(barista_session* s)
{
    if (!s) return 0;
    std::lock_guard lock(s->mutex);
    return s->stats.capabilities;
}

barista_status barista_get_stats(barista_session* s, barista_stats* out)
{
    if (!s || !out) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    *out = s->stats;
    return BARISTA_OK;
}

barista_status barista_get_connection_info(barista_session* s, barista_connection_info* out)
{
    if (!s || !out) return BARISTA_INVALID_ARGUMENT;
    *out = {};
    const bool available = barista::detail::endpoint_available(s->resolved);
    std::lock_guard lock(s->mutex);
    out->revision = s->stats.revision;
    out->connected = s->stats.connected;
    out->endpoint_available = available || s->stats.connected;
    out->audio_chunks_sent = s->audioChunks;
    out->idle_revision = s->idleRevision;
    out->last_input_ms_ago = -1;
    if (s->stats.connected && s->input)
    {
        out->last_input_ms_ago = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - s->received).count();
        out->input_available = out->last_input_ms_ago < 500;
    }
    s->resolved.copy(out->endpoint, sizeof(out->endpoint) - 1);
    s->rejection.copy(out->rejection_reason, sizeof(out->rejection_reason) - 1);
    return BARISTA_OK;
}

barista_status barista_reconnect(barista_session* s)
{
    if (!s) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    s->restart = true;
    s->stats.connected = s->stats.capabilities = 0;
    if (s->connection) s->connection->shutdown();
    s->wake.notify_one();
    return BARISTA_OK;
}

barista_status barista_set_input_callback(barista_session* s, barista_input_callback callback, void* user)
{
    if (!s) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->callbackMutex);
    s->callback = callback;
    s->callbackUser = callback ? user : nullptr;
    return BARISTA_OK;
}

barista_status barista_set_active(barista_session* s, int active)
{
    if (!s || (active != 0 && active != 1)) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    if (s->stats.active == static_cast<uint32_t>(active)) return BARISTA_OK;
    s->stats.active = static_cast<uint32_t>(active);
    if (!active) s->ClearMedia();
    s->dirty = true;
    s->wake.notify_one();
    return BARISTA_OK;
}

barista_status barista_set_rumble(barista_session* s, int enabled)
{
    if (!s || (enabled != 0 && enabled != 1)) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    if (!s->stats.connected) return BARISTA_DISCONNECTED;
    if (!s->stats.active) return BARISTA_INACTIVE;
    if (s->rumble != (enabled != 0))
    {
        s->rumble = enabled != 0;
        s->dirty = true;
        s->wake.notify_one();
    }
    return BARISTA_OK;
}

barista_status barista_convert_i420(const barista_video_frame* frame, uint8_t* out, size_t size)
{
    if (!frame || !out || size < BARISTA_I420_BYTES || !barista::detail::valid_video(*frame))
        return BARISTA_INVALID_ARGUMENT;
    try
    {
        const auto data = barista::detail::convert_video(*frame);
        std::copy(data.begin(), data.end(), out);
        return BARISTA_OK;
    }
    catch (...) { return BARISTA_ERROR; }
}

barista_status barista_set_idle_frame(barista_session* s, const barista_video_frame* frame)
{
    if (!s || !frame || !barista::detail::valid_video(*frame)) return BARISTA_INVALID_ARGUMENT;
    try
    {
        // Idle art is configured infrequently. Convert once, even across reconnects.
        auto art = std::make_shared<const Bytes>(barista::detail::convert_video(*frame));
        std::lock_guard lock(s->mutex);
        s->idle = std::move(art);
        ++s->idleRevision;
        s->wake.notify_one();
        return BARISTA_OK;
    }
    catch (...) { return BARISTA_ERROR; }
}

uint64_t barista_idle_revision(barista_session* s)
{
    if (!s) return 0;
    std::lock_guard lock(s->mutex);
    return s->idleRevision;
}

barista_status barista_submit_video(barista_session* s, const barista_video_frame* frame)
{
    if (!s || !frame || !barista::detail::valid_video(*frame)) return BARISTA_INVALID_ARGUMENT;
    try
    {
        uint64_t epoch;
        {
            std::unique_lock lock(s->mutex, std::try_to_lock);
            if (!lock) return BARISTA_BUSY;
            if (!s->stats.connected) return BARISTA_DISCONNECTED;
            if (!s->stats.active) return BARISTA_INACTIVE;
            epoch = s->mediaEpoch;
        }
        std::optional<Picture> next(std::in_place, *frame);
        std::unique_lock lock(s->mutex, std::try_to_lock);
        if (!lock) return BARISTA_BUSY;
        if (!s->stats.connected) return BARISTA_DISCONNECTED;
        if (!s->stats.active) return BARISTA_INACTIVE;
        if (s->mediaEpoch != epoch) return BARISTA_BUSY;
        s->pending.swap(next);
        if (next) ++s->stats.frames_replaced;
        s->wake.notify_one();
        return next ? BARISTA_REPLACED : BARISTA_OK;
    }
    catch (...) { return BARISTA_ERROR; }
}

barista_status barista_submit_audio(barista_session* s, const int16_t* samples, size_t frames)
{
    if (!s || !samples || frames == 0 || frames > 4800) return BARISTA_INVALID_ARGUMENT;
    std::unique_lock lock(s->mutex, std::try_to_lock);
    if (!lock) return BARISTA_BUSY;
    if (!s->stats.connected) return BARISTA_DISCONNECTED;
    if (!s->stats.active) return BARISTA_INACTIVE;
    const size_t bytes = frames * 4;
    const size_t drop = s->audio.size() > MaxAudioBytes - bytes ? s->audio.size() + bytes - MaxAudioBytes : 0;
    if (drop)
    {
        s->audio.erase(s->audio.begin(), s->audio.begin() + drop);
        s->stats.audio_frames_dropped += drop / 4;
    }
    // Both PCM buffers are reserved to full capacity before the first swap.
    const auto start = s->audio.size();
    s->audio.resize(start + bytes);
    if constexpr (std::endian::native == std::endian::little)
        std::memcpy(s->audio.data() + start, samples, bytes);
    else
        for (size_t i = 0; i < frames * 2; ++i)
        {
            const auto value = static_cast<uint16_t>(samples[i]);
            s->audio[start + 2 * i] = static_cast<uint8_t>(value);
            s->audio[start + 2 * i + 1] = static_cast<uint8_t>(value >> 8);
        }
    s->wake.notify_one();
    return drop ? BARISTA_REPLACED : BARISTA_OK;
}

barista_status barista_read_input(barista_session* s, barista_input* out)
{
    if (!s || !out) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    if (!s->stats.connected) return BARISTA_DISCONNECTED;
    if (!s->input || Clock::now() - s->received >= 500ms) return BARISTA_NO_DATA;
    *out = *s->input;
    return BARISTA_OK;
}

barista_status barista_request_keyboard(barista_session* s, uint32_t id, const char* title,
                                        const char* initial, uint32_t limit, int password)
{
    if (!s || !id || !title || !initial || !limit || limit > 1024 || (password != 0 && password != 1))
        return BARISTA_INVALID_ARGUMENT;
    try
    {
        std::string_view caption(title), text(initial);
        if (caption.size() > 256 || text.size() > 4096 || !wire::ValidText(caption, 256) ||
            !wire::ValidText(text, limit)) return BARISTA_INVALID_ARGUMENT;
        Bytes data(12 + caption.size() + text.size());
        wire::Put(data.data(), limit);
        wire::Put(data.data() + 4, static_cast<uint32_t>(password));
        wire::Put(data.data() + 8, static_cast<uint32_t>(caption.size()));
        std::memcpy(data.data() + 12, title, caption.size());
        std::memcpy(data.data() + 12 + caption.size(), initial, text.size());
        std::lock_guard lock(s->mutex);
        if (!s->stats.connected) return BARISTA_DISCONNECTED;
        const auto status = s->keyboard.Start({wire::KeyboardOpen, id, std::move(data)}, limit);
        if (status == BARISTA_OK) s->wake.notify_one();
        return status;
    }
    catch (...) { return BARISTA_ERROR; }
}

static barista_status start_scan(barista_session* s, uint32_t id, const barista_nfc_result* scanned,
                                 uint32_t timeout_ms)
{
    if (!s || !id || timeout_ms < 1000 || timeout_ms > 60000) return BARISTA_INVALID_ARGUMENT;
    try
    {
        std::lock_guard lock(s->mutex);
        if (!s->stats.connected) return BARISTA_DISCONNECTED;
        if (!(s->stats.capabilities & BARISTA_CAP_NFC)) return BARISTA_UNSUPPORTED;
        const auto status = s->nfc.Scan(id, timeout_ms, scanned);
        if (status == BARISTA_OK) s->wake.notify_one();
        return status;
    }
    catch (...) { return BARISTA_ERROR; }
}

barista_status barista_scan_nfc(barista_session* s, uint32_t id, uint32_t timeout_ms)
{
    return start_scan(s, id, nullptr, timeout_ms);
}

barista_status barista_check_nfc(barista_session* s, uint32_t id, const barista_nfc_result* scanned,
                                 uint32_t timeout_ms)
{
    if (!scanned) return BARISTA_INVALID_ARGUMENT;
    return start_scan(s, id, scanned, timeout_ms);
}

barista_status barista_write_nfc(barista_session* s, uint32_t id, const barista_nfc_result* scanned,
                                 const uint8_t* replacement, size_t size)
{
    if (!s || !id || !scanned || !replacement || size != BARISTA_NFC_BYTES) return BARISTA_INVALID_ARGUMENT;
    try
    {
        std::lock_guard lock(s->mutex);
        if (!s->stats.connected) return BARISTA_DISCONNECTED;
        if (!(s->stats.capabilities & BARISTA_CAP_NFC_WRITE)) return BARISTA_UNSUPPORTED;
        const auto status = s->nfc.Write(id, *scanned, replacement);
        if (status == BARISTA_OK) s->wake.notify_one();
        return status;
    }
    catch (...) { return BARISTA_ERROR; }
}

barista_status barista_cancel_keyboard(barista_session* s, uint32_t id)
{
    if (!s) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    const auto status = s->keyboard.Cancel(id);
    s->wake.notify_one();
    return status;
}

barista_status barista_cancel_nfc(barista_session* s, uint32_t id)
{
    if (!s) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    const auto status = s->nfc.Cancel(id);
    s->wake.notify_one();
    return status;
}

barista_status barista_poll_keyboard(barista_session* s, barista_keyboard_result* out)
{
    if (!s || !out) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    return s->keyboard.Poll(out);
}

barista_status barista_poll_nfc(barista_session* s, barista_nfc_result* out)
{
    if (!s || !out) return BARISTA_INVALID_ARGUMENT;
    std::lock_guard lock(s->mutex);
    return s->nfc.Poll(out);
}

} // extern "C"
