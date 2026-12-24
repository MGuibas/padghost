// The "Padghost" webcam seen from the engine: publishes it in Windows and hands it the frames.
// It only appears if PadghostCamara.dll is installed (needs administrator permission once).
#pragma once
#include <mfvirtualcamera.h>
#include "webcam.hpp"

class Webcam
{
public:
    static constexpr wchar_t Key[] = L"Software\\Classes\\CLSID\\{6B0D1E52-7C1B-4E0C-9A35-50AD6057CA3E}";
    static bool installed()
    {
        wchar_t path[MAX_PATH]{};
        DWORD size = sizeof path;
        return !RegGetValueW(HKEY_LOCAL_MACHINE, (std::wstring(Key) + L"\\InprocServer32").c_str(), nullptr, RRF_RT_REG_SZ, nullptr, path, &size) && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    }
    // One camera frame (NV12, 640x480).
    static void show(const uint8_t* nv12)
    {
        std::lock_guard lock(s_lock);
        s_live = GetTickCount64();
        send(nv12);
    }
    static void loop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool ready = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        const HMODULE library = LoadLibraryExW(L"mfsensorgroup.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // Windows 10 has no virtual cameras
        const auto create = library ? reinterpret_cast<decltype(&MFCreateVirtualCamera)>(GetProcAddress(library, "MFCreateVirtualCamera")) : nullptr;
        ComPtr<IMFVirtualCamera> camera;
        std::vector<uint8_t> card;
        ULONGLONG retry = 0;
        int drawn = -1;
        HRESULT told = S_OK;
        while (!g_stop)
        {
            const ULONGLONG now = GetTickCount64();
            if (ready && create && !camera && now >= retry)
            {
                retry = now + 5000;
                if (installed())
                {
                    HRESULT hr = create(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_CurrentUser, L"Padghost", webcam::ClassText, nullptr, 0, &camera);
                    if (SUCCEEDED(hr) && FAILED(hr = camera->Start(nullptr))) { camera->Shutdown(); camera.Reset(); }
                    if (SUCCEEDED(hr)) { puts("webcam: ready"); fflush(stdout); }
                    else if (hr != told) { printf("webcam: error %08lx\n", static_cast<unsigned long>(hr)); fflush(stdout); }
                    told = hr;
                }
            }
            {
                std::lock_guard lock(s_lock);
                open();
                if (now - s_live > (g_camera ? 1800u : 300u)) // with room to restart the camera
                {   // no camera: a card, so the last frame never stays frozen
                    const int state = g_camera ? 1 : 0;
                    if (drawn != state * 2 + g_spanish) { drawn = state * 2 + g_spanish; card = text(state ? T(L"Starting the camera...", L"Encendiendo la cámara...") : T(L"Camera off\nPress HOME on the GamePad to turn it on", L"Cámara apagada\nEnciéndela con HOME en el mando")); }
                    send(card.data());
                }
            }
            for (int i = 0; i < 4 && !g_stop; ++i) Sleep(50);
        }
        if (camera) { camera->Remove(); camera->Shutdown(); camera.Reset(); }
        { std::lock_guard lock(s_lock); if (s_view) { std::vector<uint8_t> black(webcam::Bytes); webcam::Black(black.data()); for (int i = 0; i < 3; ++i) send(black.data()); } }
        if (ready) MFShutdown();
        CoUninitialize();
    }
    // With administrator permission: copies the DLL to Program Files and adds it to the registry, or undoes it.
    static int install(bool on)
    {
        wchar_t programs[MAX_PATH]{}, me[MAX_PATH]{};
        GetEnvironmentVariableW(L"ProgramW6432", programs, MAX_PATH);
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        const std::wstring from = std::wstring(me).substr(0, std::wstring(me).rfind(L'\\')) + L"\\PadghostCamara.dll", folder = std::wstring(programs) + L"\\Padghost", to = folder + L"\\PadghostCamara.dll";
        if (!on)
        {
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, Key);
            if (!DeleteFileW(to.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) MoveFileExW(to.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            RemoveDirectoryW(folder.c_str());
            return installed();
        }
        CreateDirectoryW(folder.c_str(), nullptr);
        if (!CopyFileW(from.c_str(), to.c_str(), FALSE))
        {   // in use: Windows lets us rename it
            const std::wstring old = to + L".old";
            MoveFileExW(to.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
            if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) return int(GetLastError());
            MoveFileExW(old.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        const auto put = [](const std::wstring& key, const wchar_t* name, const std::wstring& value) { return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, REG_SZ, value.c_str(), DWORD((value.size() + 1) * 2)); };
        const std::wstring server = std::wstring(Key) + L"\\InprocServer32";
        LSTATUS e = put(Key, nullptr, L"Padghost");
        if (!e) e = put(server, nullptr, to);
        if (!e) e = put(server, L"ThreadingModel", L"Both");
        return int(e);
    }
    static std::vector<uint8_t> text(const wchar_t* words)
    {
        const int w = int(webcam::Wide), h = int(webcam::Tall);
        const BITMAPINFO info{{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}};
        void* bits = nullptr;
        const HDC dc = CreateCompatibleDC(nullptr);
        const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        const HFONT font = CreateFontW(-28, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        std::vector<uint8_t> out(webcam::Bytes);
        webcam::Black(out.data());
        if (bits)
        {
            const HGDIOBJ old = SelectObject(dc, bitmap), before = SelectObject(dc, font);
            RECT r{0, 0, w, h};
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            DrawTextW(dc, words, -1, &r, DT_CENTER | DT_CALCRECT);
            r = {0, (h - r.bottom) / 2, w, h};
            DrawTextW(dc, words, -1, &r, DT_CENTER);
            GdiFlush();
            for (int i = 0; i < w * h; ++i) out[i] = uint8_t(16 + static_cast<uint8_t*>(bits)[i * 4 + 1] * 219 / 255);
            SelectObject(dc, before);
            SelectObject(dc, old);
        }
        DeleteObject(font);
        DeleteObject(bitmap);
        DeleteDC(dc);
        return out;
    }
private:
    static void open()
    {
        // Kept open until the end: if released, the next program would create a different memory.
        if (!s_view && (s_map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, webcam::Memory))) // exists when some program opens the webcam
        {
            s_view = static_cast<webcam::Shared*>(MapViewOfFile(s_map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(webcam::Shared)));
            if (!s_view) CloseHandle(std::exchange(s_map, nullptr));
            else { puts("webcam: a program opened it"); fflush(stdout); }
        }
        if (s_view && !s_fresh && (s_fresh = OpenEventW(EVENT_MODIFY_STATE, FALSE, webcam::Fresh))) { puts("webcam: frame signal ready"); fflush(stdout); }
    }
    static void send(const uint8_t* nv12)
    {
        if (!s_view) return;
        webcam::Write(*s_view, nv12);
        if (s_fresh) SetEvent(s_fresh);
    }
    static inline std::mutex s_lock;
    static inline webcam::Shared* s_view = nullptr;
    static inline HANDLE s_map = nullptr, s_fresh = nullptr;
    static inline ULONGLONG s_live = 0;
};
