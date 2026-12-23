// SPDX-License-Identifier: 0BSD

/* libbarista client API. See LICENSE and NOTICE.md. */
#ifndef BARISTA_BARISTA_H
#define BARISTA_BARISTA_H

#include <stddef.h>
#include <stdint.h>

#if defined(BARISTA_STATIC)
#  define BARISTA_API
#elif defined(_WIN32)
#  if defined(BARISTA_BUILD)
#    define BARISTA_API __declspec(dllexport)
#  else
#    define BARISTA_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__)
#  define BARISTA_API __attribute__((visibility("default")))
#else
#  define BARISTA_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define BARISTA_ABI_VERSION 1u
#define BARISTA_I420_BYTES 622080u
#define BARISTA_NFC_BYTES 540u

typedef struct barista_session barista_session;
typedef int32_t barista_status;
enum {
    BARISTA_OK = 0,
    BARISTA_REPLACED = 1, /* Accepted, replacing an unsent picture or older PCM. */
    BARISTA_INVALID_ARGUMENT = -1,
    BARISTA_ABI_MISMATCH = -2,
    BARISTA_DISCONNECTED = -3,
    BARISTA_INACTIVE = -4,
    BARISTA_BUSY = -5,
    BARISTA_NO_DATA = -6,
    BARISTA_UNSUPPORTED = -7,
    BARISTA_ERROR = -8,
    BARISTA_STALE = -9
};

enum {
    BARISTA_CAP_VIDEO = 1u << 0,
    BARISTA_CAP_AUDIO = 1u << 1,
    BARISTA_CAP_INPUT = 1u << 2,
    BARISTA_CAP_RUMBLE = 1u << 3,
    BARISTA_CAP_KEYBOARD = 1u << 4,
    BARISTA_CAP_MOTION = 1u << 5,
    BARISTA_CAP_NFC = 1u << 6,
    BARISTA_CAP_NFC_WRITE = 1u << 7,
    BARISTA_CAP_IDLE = 1u << 8
};

enum { BARISTA_RGB24 = 1, BARISTA_RGBA32 = 2, BARISTA_I420 = 3 };
typedef struct barista_video_frame {
    uint32_t format, width, height;
    const uint8_t* data;
    size_t size;   /* Readable bytes in data. */
    size_t stride; /* Bytes per row. Zero means tightly packed. */
} barista_video_frame;

typedef struct barista_input {
    uint64_t revision;      /* Changes after each reconnect. */
    uint64_t received_ns;   /* Local monotonic clock. */
    uint32_t buttons;       /* Native DRC mask, including extended buttons. */
    int16_t sticks[4];      /* LX, LY, RX, RY. Positive Y points down. */
    uint16_t sequence;      /* Native report sequence, wraps. */
    uint16_t touch_pressure;
    float touch_x, touch_y; /* Normalized 0..1 while pressure is nonzero. */
    float acceleration_g[3], gyro_dps[3];
    uint8_t raw[128];
} barista_input;

typedef void (*barista_input_callback)(const barista_input* input, void* user);

typedef struct barista_stats {
    uint64_t revision, frames_sent, frames_replaced, audio_frames_dropped, input_reports;
    uint32_t connected, active, capabilities;
    uint32_t rejected; /* Last connection refused by the Barista engine. */
} barista_stats;

/* Separate from barista_stats so existing ABI 1 callers keep their layout. */
typedef struct barista_connection_info {
    uint64_t revision, audio_chunks_sent, idle_revision;
    int64_t last_input_ms_ago; /* -1 before input or after disconnect. */
    uint32_t connected, input_available, endpoint_available;
    char endpoint[256];
    char rejection_reason[1024];
} barista_connection_info;

typedef struct barista_app_info {
    uint32_t pid, uid;
    uint64_t connected_at, last_seen;
    char name[256], idle_logo[256];
} barista_app_info;

enum { BARISTA_KEYBOARD_SUBMITTED = 0, BARISTA_KEYBOARD_CANCELLED = 1, BARISTA_KEYBOARD_BUSY = 2 };
typedef struct barista_keyboard_result {
    uint32_t id, outcome;
    char text[4097]; /* NUL-terminated UTF-8. */
} barista_keyboard_result;

enum {
    BARISTA_NFC_FOUND = 0, BARISTA_NFC_WRITTEN = 1, BARISTA_NFC_NO_TAG = 2, BARISTA_NFC_BUSY = 3,
    BARISTA_NFC_FAILED = 4, BARISTA_NFC_CANCELLED = 5, BARISTA_NFC_CHANGED = 6,
    BARISTA_NFC_UNCONFIRMED = 7, BARISTA_NFC_TIMED_OUT = 8
};
typedef struct barista_nfc_result {
    uint32_t id, outcome, generation;
    uint8_t pages[BARISTA_NFC_BYTES]; /* Populated on FOUND or verified WRITTEN. */
} barista_nfc_result;

BARISTA_API uint32_t barista_abi_version(void);
BARISTA_API const char* barista_status_string(barista_status status);

/* Use BARISTA_ABI_VERSION. NULL, "" and "barista://local" select local discovery.
 * Opening starts an active session and returns before connection. Reconnect is
 * automatic. Calls on a session are thread safe. Stop all callers before close. */
BARISTA_API barista_status barista_open(uint32_t abi, const char* endpoint, barista_session** out);
BARISTA_API void barista_close(barista_session* session);
BARISTA_API int barista_connected(barista_session* session);
BARISTA_API uint32_t barista_capabilities(barista_session* session);
BARISTA_API barista_status barista_get_stats(barista_session* session, barista_stats* out);
BARISTA_API barista_status barista_get_connection_info(barista_session* session, barista_connection_info* out);
/* Linux socket owner metadata. Use NULL for the default endpoint. */
BARISTA_API barista_status barista_get_app_info(const char* endpoint, barista_app_info* out);
BARISTA_API barista_status barista_reconnect(barista_session* session);
BARISTA_API barista_status barista_set_active(barista_session* session, int active);
BARISTA_API barista_status barista_set_rumble(barista_session* session, int enabled);

/* No caller buffers are retained. Media calls never wait for socket I/O.
 * RGB/RGBA are top-down. I420 is tight 864x480 Y, U, V with stride 0 or 864.
 * Audio is 48 kHz signed 16-bit interleaved stereo. 1..4800 frames per call. */
BARISTA_API barista_status barista_submit_video(barista_session* session, const barista_video_frame* frame);
/* Cache connector idle art across reconnects. May be set before connecting. */
BARISTA_API barista_status barista_set_idle_frame(barista_session* session, const barista_video_frame* frame);
BARISTA_API uint64_t barista_idle_revision(barista_session* session);
/* Standalone conversion into at least BARISTA_I420_BYTES of caller storage. */
BARISTA_API barista_status barista_convert_i420(const barista_video_frame* frame, uint8_t* out, size_t size);
BARISTA_API barista_status barista_submit_audio(barista_session* session, const int16_t* stereo, size_t frames);
/* Returns the most recent sample until it reaches 500 ms of age. */
BARISTA_API barista_status barista_read_input(barista_session* session, barista_input* out);
/* Runs on the receive thread for every report. Copy the sample before returning.
 * Unregister with NULL. Do not block, close or destroy the session in the callback. */
BARISTA_API barista_status barista_set_input_callback(barista_session* session,
    barista_input_callback callback, void* user);

/* Use unique nonzero IDs. Up to 16 keyboard requests and one NFC operation,
 * including unread replies. Poll consumes one result in completion order.
 * Strings are NUL-terminated single-line UTF-8. Maximum length is in scalars. */
BARISTA_API barista_status barista_request_keyboard(barista_session* session, uint32_t id,
    const char* title, const char* initial, uint32_t max_characters, int password);
BARISTA_API barista_status barista_cancel_keyboard(barista_session* session, uint32_t id);
BARISTA_API barista_status barista_poll_keyboard(barista_session* session, barista_keyboard_result* out);
/* NTAG215 scan. Timeout is 1000..60000 ms. Requires BARISTA_CAP_NFC. */
BARISTA_API barista_status barista_scan_nfc(barista_session* session, uint32_t id, uint32_t timeout_ms);
/* Rescan and compare the UID with the last verified result. Use the new result
 * for any subsequent write. A different UID returns BARISTA_NFC_CHANGED. */
BARISTA_API barista_status barista_check_nfc(barista_session* session, uint32_t id,
    const barista_nfc_result* scanned, uint32_t timeout_ms);
/* Requires BARISTA_CAP_NFC_WRITE and the latest unchanged FOUND or WRITTEN result.
 * Replacement is a complete 540-byte amiibo save. OK means queued. Only a
 * polled WRITTEN confirms success. Rescan after any unconfirmed outcome. */
BARISTA_API barista_status barista_write_nfc(barista_session* session, uint32_t id,
    const barista_nfc_result* scanned, const uint8_t* replacement, size_t size);
/* A dispatched save can still complete after cancellation. Keep polling. */
BARISTA_API barista_status barista_cancel_nfc(barista_session* session, uint32_t id);
BARISTA_API barista_status barista_poll_nfc(barista_session* session, barista_nfc_result* out);

#ifdef __cplusplus
}
#endif
#endif
