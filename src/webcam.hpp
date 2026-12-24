// What PadghostEngine.exe (writes the frames) and PadghostCamara.dll (the Windows webcam) share.
// The memory is created by the DLL, which lives in Windows' camera service; the engine only opens it.
// The frames never go through the disk.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace webcam
{
    // {6B0D1E52-7C1B-4E0C-9A35-50AD6057CA3E}
    constexpr CLSID Class{0x6B0D1E52, 0x7C1B, 0x4E0C, {0x9A, 0x35, 0x50, 0xAD, 0x60, 0x57, 0xCA, 0x3E}};
    constexpr wchar_t ClassText[] = L"{6B0D1E52-7C1B-4E0C-9A35-50AD6057CA3E}";
    constexpr wchar_t Memory[] = L"Global\\PadghostWebcam1", Fresh[] = L"Global\\PadghostWebcam1Nueva";
    constexpr UINT32 Wide = 640, Tall = 480, Rate = 30;
    constexpr size_t Bytes = size_t(Wide) * Tall * 3 / 2; // NV12
    constexpr ULONGLONG Stale = 2000;                      // ms without news from the engine: black picture

    struct Shared
    {
        volatile LONG64 number;  // last finished frame; it's in slots[number % 3]
        volatile LONG64 written; // GetTickCount64 of that frame
        uint8_t slots[3][Bytes];
    };

    inline void Black(uint8_t* nv12) { memset(nv12, 16, size_t(Wide) * Tall); memset(nv12 + size_t(Wide) * Tall, 128, Bytes - size_t(Wide) * Tall); }

    inline void Write(Shared& s, const uint8_t* nv12)
    {
        const LONG64 next = s.number + 1;
        memcpy(s.slots[next % 3], nv12, Bytes);
        InterlockedExchange64(&s.written, LONG64(GetTickCount64()));
        InterlockedExchange64(&s.number, next);
    }
    inline void Read(Shared& s, uint8_t* nv12)
    {
        for (int i = 0; i < 4; ++i)
        {
            const LONG64 n = InterlockedCompareExchange64(&s.number, 0, 0);
            if (n <= 0 || GetTickCount64() - ULONGLONG(s.written) > Stale) return Black(nv12);
            memcpy(nv12, s.slots[n % 3], Bytes);
            if (InterlockedCompareExchange64(&s.number, 0, 0) - n < 2) return; // it wasn't overwritten halfway
        }
    }
}
