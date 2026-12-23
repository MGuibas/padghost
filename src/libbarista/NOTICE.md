# License and attribution

Copyright (c) 2026 libbarista contributors

Starting with version 0.3.1, the copyright holders offer the libbarista client, Linux engine, headers, examples, tests and build files under the [BSD Zero Clause License](LICENSE) (`0BSD`). The credits below document the origins of the SDK. Keeping these credits is optional.

[Version 0.3.0](https://github.com/ProjectBarista/libbarista/tree/14084f95f202e1a6c737f15be3f8a0c26e8318e6) was distributed under GPL-2.0-only. For the permissively licensed SDK, use 0.3.1 or newer. This change covers the code distributed here. Barista, Cortado, external dependencies and any separate Barista checkout used for optional compatibility tests retain their own licenses.

## Source history

The SDK began on December 13, 2026 with code from [Barista revision `b41ece5`](https://github.com/ProjectBarista/Barista/tree/b41ece5e2b7221bd3d8889267d785b12f964fd1c).

- **Client.** The media protocol, controller decoding, RGB conversion, Linux transport, Windows service discovery and authentication come from Barista's AppHook client. The SDK adds a C ABI, bounded queues and separate receive and transmit paths. Touch decoding uses the report layout and calibration constants from [the original Cemu connector](https://github.com/ProjectBarista/Cortado/blob/e4898fb4866f0126932620f3133b01facb11a0ed/src/Common/BaristaAppHook.cpp). Motion decoding reverses the axis order and scale documented by Vanilla's SDL input encoder.
- **Shared headers.** The motion, keyboard and NFC types in `include/barista/engine/api` come from Barista's `core/api`. The SDK collects the keyboard types in `keyboard.h` and uses a local include in `nfc_reader.h`.
- **Linux engine.** `engine/engine.cpp` and `engine/nfc_session.hpp` adapt the server code in `app_hook.cpp`, `app_hook_wire.h` and `app_hook_nfc.h`. The engine shares the wire codec, lock reader and pixel conversion with the client.
- **Tests.** SDK tests adapt Barista's AppHook, pixel conversion, NFC, keyboard and Windows transport tests.
