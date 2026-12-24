// PadghostEngine: shows Windows on the Wii U GamePad and uses it as mouse, touch and keyboard.
// Picture: DXGI Desktop Duplication scaled on the GPU. Sound: WASAPI loopback.
#include <winsock2.h>
#include <windows.h>
#include <audioclient.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <shellapi.h>
#include <timeapi.h>
#include <functional>
#include <wrl/client.h>
#include <xinput.h>

#include <ViGEm/Client.h>
#include <barista/barista.h>
#include "windows_discovery.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
#include "camera.hpp"

constexpr int W = 854, H = 480;
static std::atomic_bool g_stop{false};
static std::atomic_int g_screen{0};
static std::mutex g_area_lock;
static RECT g_area{};          // monitor shown on the GamePad
static RECT g_view{0, 0, W, H}; // area of the GamePad that monitor takes up

// The program that starts the virtual machine passes the local port and its key.
namespace barista::detail::windows
{
bool discover(Endpoint& out, const std::atomic_bool&)
{
    const char* port = std::getenv("PADGHOST_PORT");
    const char* key = std::getenv("PADGHOST_KEY");
    if (!port || !key || std::string_view(key).size() != 64) return false;
    out.port = static_cast<uint16_t>(std::atoi(port));
    for (size_t i = 0; i < 32; ++i)
        out.key[i] = static_cast<uint8_t>(std::stoul(std::string(key + i * 2, 2), nullptr, 16));
    return out.port != 0;
}
}

// The GamePad's own screen: the monitor created by Virtual Display Driver.
struct Size { int w, h; };
static constexpr Size kSizes[]{{1280, 720}, {854, 480}, {1920, 1080}};
static std::atomic_int g_size{0};        // chosen resolution
static std::atomic_int g_quality{1};     // compression: 0 like Barista, 1 high, 2 maximum (applied by Linux, see diagnostico.sh)
static std::atomic_bool g_sharp{true};   // scale the picture with a sharper filter
static std::atomic_int g_fps{60};        // frames per second sent: 60 or 30
static std::atomic_bool g_camera{false};  // GamePad camera on (always starts off)
static std::atomic_bool g_notice{true};  // show a notice on the GamePad if it runs badly, and what's to blame
static std::atomic_bool g_reopen{false}; // the capture has to be reopened
static bool OwnDevice(std::wstring& name, bool& attached)
{
    DISPLAY_DEVICEW device{sizeof(device)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i)
    {
        if (!wcsstr(device.DeviceString, L"Virtual Display Driver")) continue;
        name = device.DeviceName;
        attached = device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP;
        return true;
    }
    return false;
}
static bool OwnArea(RECT& area)
{
    std::wstring name;
    bool attached = false;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!OwnDevice(name, attached) || !attached || !EnumDisplaySettingsW(name.c_str(), ENUM_CURRENT_SETTINGS, &mode)) return false;
    area = {mode.dmPosition.x, mode.dmPosition.y, mode.dmPosition.x + LONG(mode.dmPelsWidth), mode.dmPosition.y + LONG(mode.dmPelsHeight)};
    return true;
}
static std::wstring NearExe(const wchar_t* file)
{
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const std::wstring exe = path;
    return exe.substr(0, exe.find_last_of(L'\\') + 1) + file;
}

// Games open on the main monitor: while playing, that's the GamePad's.
static std::recursive_mutex g_display_lock;
struct Monitor { std::wstring name; POINT at; LONG w, h; bool primary, own; DWORD hz; };
static std::vector<Monitor> Monitors()
{
    std::vector<Monitor> list;
    DISPLAY_DEVICEW device{sizeof(device)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i)
    {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || !EnumDisplaySettingsW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode)) continue;
        list.push_back({device.DeviceName, {mode.dmPosition.x, mode.dmPosition.y}, LONG(mode.dmPelsWidth), LONG(mode.dmPelsHeight),
            (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0, wcsstr(device.DeviceString, L"Virtual Display Driver") != nullptr, mode.dmDisplayFrequency});
    }
    return list;
}
static bool OwnIsPrimary()
{
    for (const auto& m : Monitors()) if (m.primary) return m.own;
    return false;
}
#include "icons.hpp"
// true: the GamePad is the main one. false: the previous one is main again, with everything in place.
static bool SetGamePadPrimary(bool gamepad)
{
    std::lock_guard lock(g_display_lock);
    const auto list = Monitors();
    const Monitor *current = nullptr, *target = nullptr;
    for (const auto& m : list) if (m.primary) current = &m;
    if (!current) return false;
    if (gamepad)
    {
        for (const auto& m : list) if (m.own) target = &m;
        if (!target) return false;
        if (!current->own) // noted down in case the app closes suddenly
            if (FILE* f = _wfopen(NearExe(L"principal.txt").c_str(), L"w")) { fprintf(f, "%ls\n", current->name.c_str()); fclose(f); }
    }
    else
    {
        if (!current->own) return true;
        wchar_t saved[64]{};
        if (FILE* f = _wfopen(NearExe(L"principal.txt").c_str(), L"r")) { if (fwscanf(f, L"%63ls", saved) != 1) saved[0] = 0; fclose(f); }
        for (const auto& m : list) if (!m.own && m.name == saved) target = &m;
        if (!target) // if we don't know which one it was, the largest
            for (const auto& m : list) if (!m.own && (!target || m.w * m.h > target->w * target->h)) target = &m;
        if (!target) return false;
    }
    if (target == current) return true;
    IconKeeper::before();
    // Only the positions are shifted, all at once: resolution and Hz stay as they are. It isn't
    // saved in Windows, so a reboot always brings the normal layout back.
    const POINT origin = target->at;
    UINT32 paths = 0, modes = 0;
    LONG result = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes);
    std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
    if (result == ERROR_SUCCESS) result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr);
    if (result == ERROR_SUCCESS)
    {
        for (UINT32 i = 0; i < modes; ++i)
            if (mode[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                mode[i].sourceMode.position.x -= origin.x;
                mode[i].sourceMode.position.y -= origin.y;
            }
        result = SetDisplayConfig(paths, path.data(), modes, mode.data(), SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    }
    printf("main monitor: %s -> %ld\n", gamepad ? "GamePad" : "the usual one", result);
    fflush(stdout);
    g_reopen = true;
    return result == ERROR_SUCCESS;
}

// Turns on the screen to the right of the main monitor, or removes it from the desktop.
static bool SetOwnScreen(bool on, Size size)
{
    std::lock_guard display_lock(g_display_lock);
    const bool primary = OwnIsPrimary();
    if (on && primary)
    {   // resizing while playing: with the normal layout, and then main again
        if (!SetGamePadPrimary(false)) return false;
        const bool done = SetOwnScreen(true, size);
        return SetGamePadPrimary(true) && done;
    }
    if (!on && primary) SetGamePadPrimary(false);
    std::wstring name;
    bool attached = false;
    if (!OwnDevice(name, attached)) return false;
    if (!on && !attached) return true;
    IconKeeper::before();
    // Starts from the current configuration and changes only the GamePad's entry.
    std::vector<DISPLAYCONFIG_PATH_INFO> path;
    std::vector<DISPLAYCONFIG_MODE_INFO> mode;
    const auto query = [&](UINT32 what, auto& p, auto& m) {
        UINT32 np = 0, nm = 0;
        LONG r = GetDisplayConfigBufferSizes(what, &np, &nm);
        if (r != ERROR_SUCCESS) return r;
        p.resize(np);
        m.resize(nm);
        r = QueryDisplayConfig(what, &np, p.data(), &nm, m.data(), nullptr);
        p.resize(np);
        m.resize(nm);
        return r;
    };
    const auto is_own = [&](const DISPLAYCONFIG_PATH_INFO& p) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), p.sourceInfo.adapterId, p.sourceInfo.id};
        return DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS && name == source.viewGdiDeviceName;
    };
    LONG b = query(QDC_ONLY_ACTIVE_PATHS, path, mode);
    auto mine = std::find_if(path.begin(), path.end(), is_own);
    if (b == ERROR_SUCCESS && !on) { if (mine != path.end()) path.erase(mine); }
    else if (b == ERROR_SUCCESS)
    {
        if (mine == path.end())
        {   // off: its entry only shows up in the full list
            std::vector<DISPLAYCONFIG_PATH_INFO> all;
            std::vector<DISPLAYCONFIG_MODE_INFO> unused;
            b = query(QDC_ALL_PATHS, all, unused);
            const auto off = std::find_if(all.begin(), all.end(), [&](const auto& p) { return p.targetInfo.targetAvailable && is_own(p); });
            if (b != ERROR_SUCCESS || off == all.end()) { printf("own screen: not found (%ld)\n", b); fflush(stdout); return false; }
            path.push_back(*off);
            mine = path.end() - 1;
            mine->flags |= DISPLAYCONFIG_PATH_ACTIVE;
            mine->sourceInfo.modeInfoIdx = UINT32(mode.size());
            DISPLAYCONFIG_MODE_INFO source{};
            source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
            source.id = mine->sourceInfo.id;
            source.adapterId = mine->sourceInfo.adapterId;
            source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
            mode.push_back(source);
        }
        auto& source = mode[mine->sourceInfo.modeInfoIdx].sourceMode;
        source.width = size.w;
        source.height = size.h;
        source.position = {GetSystemMetrics(SM_CXSCREEN), 0};
        mine->targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID; // Windows picks the signal for that size
        mine->targetInfo.refreshRate = {60, 1};
        mine->targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        mine->targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
    }
    if (b == ERROR_SUCCESS)
        b = SetDisplayConfig(UINT32(path.size()), path.data(), UINT32(mode.size()), mode.data(),
            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES);
    printf("own screen: %s %dx%d -> %ld\n", on ? "turn on" : "turn off", size.w, size.h, b);
    fflush(stdout);
    g_reopen = true;
    return b == ERROR_SUCCESS;
}
// The screen exists while the GamePad is connected; without it, it's removed so no windows get lost there.
static void OwnScreenLoop(barista_session* session)
{
    if (FILE* f = _wfopen(NearExe(L"resolucion.txt").c_str(), L"r"))
    {
        int saved = 0;
        if (fscanf(f, "%d", &saved) == 1 && saved >= 0 && saved < int(std::size(kSizes))) g_size = saved;
        fclose(f);
    }
    SetGamePadPrimary(false); // in case it closed suddenly last time
    bool on = false;
    int shown = -1;
    auto seen = Clock::now();
    while (!g_stop)
    {
        if (barista_connected(session))
        {
            seen = Clock::now();
            const int size = g_size;
            if (!on || size != shown)
            {
                if (SetOwnScreen(true, kSizes[size]) && !on) g_screen = 0;
                if (on)
                    if (FILE* f = _wfopen(NearExe(L"resolucion.txt").c_str(), L"w")) { fprintf(f, "%d\n", size); fclose(f); }
                on = true;
                shown = size;
            }
        }
        else if (on && Clock::now() - seen > 20s) { SetOwnScreen(false, {0, 0}); on = false; }
        Sleep(100);
    }
    SetOwnScreen(false, {0, 0});
    IconKeeper::finish();
}

// Monitors in the order the GamePad goes through them: its own screen, the main one and the rest.
static std::vector<RECT> Screens()
{
    std::vector<RECT> list;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(m, &info);
        auto& v = *reinterpret_cast<std::vector<RECT>*>(p);
        if (info.dwFlags & MONITORINFOF_PRIMARY) v.insert(v.begin(), info.rcMonitor);
        else v.push_back(info.rcMonitor);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&list));
    RECT own;
    if (OwnArea(own))
        for (size_t i = 1; i < list.size(); ++i)
            if (EqualRect(&list[i], &own)) { std::rotate(list.begin(), list.begin() + i, list.begin() + i + 1); break; }
    return list;
}

// --- Picture ----------------------------------------------------------------
class Capture
{
public:
    bool open(int index)
    {
        *this = Capture{};
        const auto screens = Screens();
        if (screens.empty()) return false;
        const RECT want = screens[index % screens.size()];
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; ++a)
        {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; ++o)
            {
                DXGI_OUTPUT_DESC desc;
                output->GetDesc(&desc);
                if (!desc.AttachedToDesktop || !EqualRect(&desc.DesktopCoordinates, &want)) continue;
                ComPtr<IDXGIOutput1> output1;
                if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                        D3D11_SDK_VERSION, &m_device, nullptr, &m_context)) ||
                    FAILED(output.As(&output1)) || FAILED(output1->DuplicateOutput(m_device.Get(), &m_dup)))
                    return false;
                // With a game that fills the GPU, this (very light) copy doesn't wait in line behind it.
                ComPtr<IDXGIDevice> gpu;
                const HRESULT first = SUCCEEDED(m_device.As(&gpu)) ? gpu->SetGPUThreadPriority(7) : E_NOINTERFACE;
                static bool told = false;
                if (!std::exchange(told, true)) printf("GPU priority: %s\n", SUCCEEDED(first) ? "high" : "normal");
                const int sw = want.right - want.left, sh = want.bottom - want.top;
                const double scale = std::min(double(W) / sw, double(H) / sh);
                const int vw = std::min(W, int(std::lround(sw * scale))), vh = std::min(H, int(std::lround(sh * scale)));
                m_view = {(W - vw) / 2, (H - vh) / 2, (W - vw) / 2 + vw, (H - vh) / 2 + vh};
                std::lock_guard lock(g_area_lock);
                g_area = want;
                g_view = m_view;
                return pipeline(double(sw) / vw, double(sh) / vh);
            }
        }
        return false;
    }

    // 1 = new frame, 0 = no changes, -1 = has to be reopened
    int grab(std::vector<uint8_t>& rgba)
    {
        if (!m_dup) return -1;
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        const HRESULT hr = m_dup->AcquireNextFrame(0, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
        if (FAILED(hr)) return -1;
        if (info.LastPresentTime.QuadPart == 0 && !rgba.empty()) { m_dup->ReleaseFrame(); return 0; }
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        resource.As(&texture);
        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);
        // Our own copy: the desktop picture can't always be read from a shader.
        if (!m_copy)
        {
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            desc.CPUAccessFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_copy)) ||
                FAILED(m_device->CreateShaderResourceView(m_copy.Get(), nullptr, &m_source)))
            { m_dup->ReleaseFrame(); return -1; }
        }
        m_context->CopyResource(m_copy.Get(), texture.Get());
        m_dup->ReleaseFrame();

        const float black[4]{0, 0, 0, 1};
        m_context->ClearRenderTargetView(m_target.Get(), black);
        D3D11_VIEWPORT port{float(m_view.left), float(m_view.top), float(m_view.right - m_view.left),
                            float(m_view.bottom - m_view.top), 0, 1};
        m_context->RSSetViewports(1, &port);
        m_context->OMSetRenderTargets(1, m_target.GetAddressOf(), nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->VSSetShader(m_vs.Get(), nullptr, 0);
        m_context->PSSetShader(g_sharp && m_ps_sharp ? m_ps_sharp.Get() : m_ps.Get(), nullptr, 0);
        m_context->PSSetShaderResources(0, 1, m_source.GetAddressOf());
        m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
        m_context->Draw(3, 0);
        m_context->CopyResource(m_staging.Get(), m_small.Get());
        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return -1;
        rgba.resize(size_t(W) * H * 4);
        for (int y = 0; y < H; ++y)
            memcpy(rgba.data() + size_t(y) * W * 4, static_cast<uint8_t*>(map.pData) + size_t(y) * map.RowPitch, size_t(W) * 4);
        m_context->Unmap(m_staging.Get(), 0);
        return 1;
    }

private:
    // Two ways to scale the picture: the average of each pixel's samples (soft) and
    // Catmull-Rom, which takes neighbouring pixels into account and makes text sharper.
    bool shader(const char* body, ComPtr<ID3D11PixelShader>& out)
    {
        const std::string code = std::string(
            "Texture2D t:register(t0);SamplerState s:register(s0);"
            "struct V{float4 p:SV_Position;float2 u:TEXCOORD0;};"
            "V vs(uint i:SV_VertexID){V o;o.u=float2((i<<1)&2,i&2);o.p=float4(o.u*float2(2,-2)+float2(-1,1),0,1);return o;}"
            "float w(float x){x=abs(x);return x<1?(1.5*x-2.5)*x*x+1:x<2?((-.5*x+2.5)*x-4)*x+2:0;}") + body;
        ComPtr<ID3DBlob> vs, ps, err;
        if (FAILED(D3DCompile(code.c_str(), code.size(), nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vs, &err)) ||
            FAILED(D3DCompile(code.c_str(), code.size(), nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &ps, &err)))
            return false;
        return (m_vs || SUCCEEDED(m_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs))) &&
               SUCCEEDED(m_device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &out));
    }
    bool pipeline(double rx, double ry)
    {
        char code[1400];
        const int nx = std::clamp(int(std::ceil(rx)), 1, 6), ny = std::clamp(int(std::ceil(ry)), 1, 6);
        snprintf(code, sizeof(code),
            "float4 ps(V v):SV_Target{float2 d=float2(ddx(v.u.x),ddy(v.u.y));float3 c=0;"
            "[unroll]for(int y=0;y<%d;++y)[unroll]for(int x=0;x<%d;++x)"
            "c+=t.SampleLevel(s,v.u+d*(float2((x+.5)/%d,(y+.5)/%d)-.5),0).rgb;return float4(c/%d,1);}",
            ny, nx, nx, ny, nx * ny);
        m_ps.Reset(); m_ps_sharp.Reset(); m_vs.Reset();
        if (!shader(code, m_ps)) return false;
        // r = Windows pixels per GamePad pixel. We read those less than 2 GamePad pixels
        // away; on huge screens some are skipped (k) and the bilinear filter covers the gap.
        const double r[2]{std::max(1.0, rx), std::max(1.0, ry)};
        int n[2]; double k[2];
        for (int i = 0; i < 2; ++i) { n[i] = std::min(12, int(std::ceil(4 * r[i]))); k[i] = std::max(1.0, 4 * r[i] / n[i]); }
        snprintf(code, sizeof(code),
            "float4 ps(V v):SV_Target{float2 z;t.GetDimensions(z.x,z.y);const float2 r=float2(%.6f,%.6f),k=float2(%.6f,%.6f);"
            "float2 c=v.u*z,b=floor(c-2*r)+.5;float3 o=0;float q=0;"
            "[loop]for(int y=0;y<=%d;++y)[loop]for(int x=0;x<=%d;++x){float2 e=b+float2(x,y)*k,g=(e-c)/r;"
            "float m=w(g.x)*w(g.y);if(m!=0){o+=m*t.SampleLevel(s,e/z,0).rgb;q+=m;}}return float4(saturate(o/q),1);}",
            r[0], r[1], k[0], k[1], n[1], n[0]);
        shader(code, m_ps_sharp); // if it can't be done, the soft one stays
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        D3D11_TEXTURE2D_DESC desc{W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_RENDER_TARGET, 0, 0};
        auto staging = desc;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(m_device->CreateSamplerState(&sampler, &m_sampler)) &&
               SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, &m_small)) &&
               SUCCEEDED(m_device->CreateTexture2D(&staging, nullptr, &m_staging)) &&
               SUCCEEDED(m_device->CreateRenderTargetView(m_small.Get(), nullptr, &m_target));
    }

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGIOutputDuplication> m_dup;
    ComPtr<ID3D11Texture2D> m_copy, m_small, m_staging;
    ComPtr<ID3D11ShaderResourceView> m_source;
    ComPtr<ID3D11RenderTargetView> m_target;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps, m_ps_sharp;
    ComPtr<ID3D11SamplerState> m_sampler;
    RECT m_view{};
};

// The capture doesn't include the pointer: it's drawn separately and a bit larger so it can be seen.
class Pointer
{
    static constexpr int Size = 26;
public:
    void draw(std::vector<uint8_t>& rgba)
    {
        CURSORINFO info{sizeof(info)};
        if (!GetCursorInfo(&info) || !(info.flags & CURSOR_SHOWING) || !info.hCursor) return;
        if (info.hCursor != m_cursor) load(info.hCursor);
        RECT area, view;
        { std::lock_guard lock(g_area_lock); area = g_area; view = g_view; }
        if (!PtInRect(&area, info.ptScreenPos)) return;
        const int x0 = view.left + MulDiv(info.ptScreenPos.x - area.left, view.right - view.left, area.right - area.left) - m_hot.x;
        const int y0 = view.top + MulDiv(info.ptScreenPos.y - area.top, view.bottom - view.top, area.bottom - area.top) - m_hot.y;
        for (int y = 0; y < Size; ++y)
            for (int x = 0; x < Size; ++x)
            {
                const int px = x0 + x, py = y0 + y;
                if (px < 0 || py < 0 || px >= W || py >= H) continue;
                auto* dst = &rgba[(size_t(py) * W + px) * 4];
                const auto* b = &m_black[(size_t(y) * Size + x) * 4];
                const auto* w = &m_white[(size_t(y) * Size + x) * 4];
                for (int c = 0; c < 3; ++c)
                {   // over black it gives colour*alpha; the difference with white gives the transparency
                    const int through = std::clamp(int(w[2 - c]) - int(b[2 - c]), 0, 255);
                    dst[c] = uint8_t(std::min(255, b[2 - c] + dst[c] * through / 255));
                }
            }
    }

private:
    void load(HCURSOR cursor)
    {
        m_cursor = cursor;
        m_hot = {};
        ICONINFO icon{};
        if (GetIconInfo(cursor, &icon))
        {
            BITMAP bitmap{};
            GetObjectW(icon.hbmColor ? icon.hbmColor : icon.hbmMask, sizeof(bitmap), &bitmap);
            if (bitmap.bmWidth)
                m_hot = {LONG(icon.xHotspot) * Size / bitmap.bmWidth, LONG(icon.yHotspot) * Size / bitmap.bmWidth};
            if (icon.hbmColor) DeleteObject(icon.hbmColor);
            DeleteObject(icon.hbmMask);
        }
        render(cursor, BLACK_BRUSH, m_black);
        render(cursor, WHITE_BRUSH, m_white);
    }
    static void render(HCURSOR cursor, int brush, std::vector<uint8_t>& out)
    {
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), Size, -Size, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(dc, bitmap);
        RECT all{0, 0, Size, Size};
        FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(brush)));
        DrawIconEx(dc, 0, 0, cursor, Size, Size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        out.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + Size * Size * 4);
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
    }
    HCURSOR m_cursor = nullptr;
    POINT m_hot{};
    std::vector<uint8_t> m_black = std::vector<uint8_t>(Size * Size * 4), m_white = std::vector<uint8_t>(Size * Size * 4, 255);
};

// Language and settings. They live in the data folder (the working one), shared with the PC window.
static std::atomic_bool g_spanish{false}, g_vibration{true};
static bool g_home = true;               // HOME reaches us; otherwise the menu opens with + and -
static std::atomic_int g_battery{-1};    // GamePad battery, 0-100
static std::atomic_int g_speed{1}; // pointer speed: slow, normal, fast
static const wchar_t* T(const wchar_t* english, const wchar_t* spanish) { return g_spanish ? spanish : english; }
// What can be saved for each game. "pad": 1 = Xbox controller, 0 = mouse and keyboard.
struct Profile { int pad = 0, quality = 1, sharp = 1, speed = 1, vibration = 1, fps = 60; };
static Profile Current(bool pad) { return {pad, g_quality, g_sharp, g_speed, g_vibration, g_fps}; }
static void Use(const Profile& p)
{
    g_quality = std::clamp(p.quality, 0, 2); g_sharp = p.sharp != 0; g_speed = std::clamp(p.speed, 0, 2);
    g_vibration = p.vibration != 0; g_fps = p.fps == 30 ? 30 : 60;
}
// With a game profile on (own = false) the settings in the file aren't applied.
static void LoadSettings(bool own = true)
{
    char word[8]{};
    if (FILE* f = fopen("idioma.txt", "r")) { if (fscanf(f, "%7s", word) == 1) g_spanish = !strcmp(word, "es"); fclose(f); }
    Profile p;
    int notice = 1;
    if (FILE* f = fopen("ajustes.txt", "r"))
    {
        if (fscanf(f, "%d %d %d %d %d %d", &p.speed, &p.vibration, &p.quality, &p.sharp, &p.fps, &notice) >= 2) { if (own) Use(p); g_notice = notice != 0; }
        fclose(f);
    }
}
static void SaveSettings(const Profile& p)
{
    if (FILE* f = fopen("idioma.txt", "w")) { fputs(g_spanish ? "es" : "en", f); fclose(f); }
    if (FILE* f = fopen("ajustes.txt", "w")) { fprintf(f, "%d %d %d %d %d %d\n", p.speed, p.vibration, p.quality, p.sharp, p.fps, int(g_notice)); fclose(f); }
}
// Per-game profiles: one line per program, with the name at the end.
static std::map<std::wstring, Profile> LoadProfiles()
{
    std::map<std::wstring, Profile> all;
    FILE* f = _wfopen(L"perfiles.txt", L"r, ccs=UTF-8");
    if (!f) return all;
    wchar_t line[400];
    while (fgetws(line, 400, f))
    {
        Profile p;
        wchar_t name[300]{};
        if (swscanf(line, L"%d %d %d %d %d %d %299[^\r\n]", &p.pad, &p.quality, &p.sharp, &p.speed, &p.vibration, &p.fps, name) == 7) all[name] = p;
    }
    fclose(f);
    return all;
}
static void SaveProfiles(const std::map<std::wstring, Profile>& all)
{
    FILE* f = _wfopen(L"perfiles.txt", L"w, ccs=UTF-8");
    if (!f) return;
    for (const auto& [name, p] : all) fwprintf(f, L"%d %d %d %d %d %d %ls\n", p.pad, p.quality, p.sharp, p.speed, p.vibration, p.fps, name.c_str());
    fclose(f);
}

// Short notice shown over the GamePad picture.
class Banner
{
public:
    static void show(std::wstring text)
    {
        std::lock_guard lock(s_lock);
        s_text = std::move(text);
        s_until = Clock::now() + 2s;
    }
    // true if a frame has to be sent even if the desktop doesn't change
    bool update()
    {
        std::lock_guard lock(s_lock);
        const bool visible = Clock::now() < s_until, changed = visible != m_visible || (visible && s_text != m_text);
        if (visible && s_text != m_text) { m_text = s_text; render(); }
        m_visible = visible;
        return changed;
    }
    void draw(std::vector<uint8_t>& rgba) const
    {
        if (!m_visible) return;
        for (int y = 0; y < Tall; ++y)
            for (int x = 0; x < Wide; ++x)
            {
                auto* dst = &rgba[(size_t(y + 20) * W + (W - Wide) / 2 + x) * 4];
                for (int c = 0; c < 3; ++c) dst[c] = m_image[(size_t(y) * Wide + x) * 4 + 2 - c];
            }
    }
private:
    static constexpr int Wide = 420, Tall = 56;
    void render()
    {
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), Wide, -Tall, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HFONT font = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, bitmap), old_font = SelectObject(dc, font);
        RECT all{0, 0, Wide, Tall};
        HBRUSH back = CreateSolidBrush(RGB(20, 24, 32));
        FillRect(dc, &all, back);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, m_text.c_str(), -1, &all, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        m_image.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + Wide * Tall * 4);
        SelectObject(dc, old_font);
        SelectObject(dc, old);
        DeleteObject(back);
        DeleteObject(font);
        DeleteObject(bitmap);
        DeleteDC(dc);
    }
    static inline std::mutex s_lock;
    static inline std::wstring s_text;
    static inline Clock::time_point s_until{};
    std::wstring m_text;
    std::vector<uint8_t> m_image;
    bool m_visible = false;
};

// Small label at the top right when the GamePad loses frames, with what's to blame.
class Badge
{
public:
    enum Cause { None, Busy, Signal, Camera };
    explicit Badge(bool camera = false) : m_camera(camera) {}
    static inline std::atomic_int s_cause{None};
    bool update()
    {
        const int cause = m_camera ? (g_camera ? Camera : None) : g_notice ? s_cause.load() : None;
        const bool changed = cause != m_cause;
        if (changed && cause == Camera) render(T(L"Camera on", L"Cámara activa"), RGB(255, 40, 40));
        else if (changed && cause) render(cause == Busy ? T(L"PC overloaded", L"PC al límite") : T(L"Weak signal", L"Señal débil"), cause == Busy ? RGB(255, 170, 40) : RGB(255, 90, 90));
        m_cause = cause;
        return changed;
    }
    void draw(std::vector<uint8_t>& rgba) const
    {
        if (!m_cause) return;
        for (int y = 0; y < Tall; ++y)
            for (int x = 0; x < Wide; ++x)
            {
                auto* dst = &rgba[(size_t(y + 8) * W + (m_camera ? 8 : W - Wide - 8) + x) * 4];
                for (int c = 0; c < 3; ++c) dst[c] = m_image[(size_t(y) * Wide + x) * 4 + 2 - c];
            }
    }
private:
    static constexpr int Wide = 150, Tall = 28;
    void render(const wchar_t* text, COLORREF color)
    {
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), Wide, -Tall, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HFONT font = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        HBRUSH back = CreateSolidBrush(RGB(20, 24, 32)), dot = CreateSolidBrush(color);
        HGDIOBJ old = SelectObject(dc, bitmap), old_font = SelectObject(dc, font), old_brush = SelectObject(dc, dot), old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
        RECT all{0, 0, Wide, Tall}, words{28, 0, Wide - 4, Tall};
        FillRect(dc, &all, back);
        Ellipse(dc, 9, 8, 22, 21);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, text, -1, &words, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        GdiFlush();
        m_image.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + Wide * Tall * 4);
        SelectObject(dc, old_pen); SelectObject(dc, old_brush); SelectObject(dc, old_font); SelectObject(dc, old);
        for (HGDIOBJ o : {HGDIOBJ(back), HGDIOBJ(dot), HGDIOBJ(font), HGDIOBJ(bitmap)}) DeleteObject(o);
        DeleteDC(dc);
    }
    int m_cause = None;
    bool m_camera;
    std::vector<uint8_t> m_image;
};
// Linux writes every 5 s how many frames were lost. With that and the PC load we choose the notice.
struct Health
{
    long long resync = -1;
    int skip = 0;
    // -1 if the line isn't one of those; otherwise, the cause to show
    int line(const std::string& text, double cpu)
    {
        if (text.find("libbarista client connected") != std::string::npos) { skip = 2; return Badge::None; } // there are always some when connecting
        if (text.find("traffic timed out") != std::string::npos) return Badge::None;                        // without a GamePad there's nobody to notify
        if (text.find("Media UDP: video=") == std::string::npos) return -1;
        const auto number = [&](const char* key) { const size_t at = text.find(key); return at == std::string::npos ? 0LL : atoll(text.c_str() + at + strlen(key)); };
        const long long total = number(" resync="), lost = resync < 0 || total < resync ? 0 : total - resync;
        resync = total;
        if (skip > 0) { --skip; return Badge::None; }
        if (lost < 12 && number(" dropped_frames=") < 1) return Badge::None;
        return cpu >= 85 ? Badge::Busy : Badge::Signal;
    }
};
static void HealthLoop()
{
    Health health;
    std::string rest;
    const HANDLE file = CreateFileW(L"linux-servicio.log", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER zero{};
    SetFilePointerEx(file, zero, nullptr, FILE_END);
    const auto times = [](ULONGLONG& idle, ULONGLONG& all) {
        FILETIME i{}, k{}, u{};
        GetSystemTimes(&i, &k, &u);
        const auto n = [](FILETIME t) { return ULONGLONG(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
        idle = n(i); all = n(k) + n(u);
    };
    ULONGLONG idle0, all0;
    times(idle0, all0);
    while (!g_stop)
    {
        Sleep(500);
        char data[4096];
        DWORD got = 0;
        while (ReadFile(file, data, sizeof(data), &got, nullptr) && got) rest.append(data, got);
        for (size_t end; (end = rest.find('\n')) != std::string::npos; rest.erase(0, end + 1))
        {
            const std::string text = rest.substr(0, end);
            const bool report = text.find("Media UDP: video=") != std::string::npos;
            double cpu = 0;
            if (report)
            {
                ULONGLONG idle, all;
                times(idle, all);
                cpu = all > all0 ? 100.0 - 100.0 * double(idle - idle0) / double(all - all0) : 0;
                idle0 = idle; all0 = all;
            }
            const int cause = health.line(text, cpu);
            if (cause < 0 || cause == Badge::s_cause) continue;
            Badge::s_cause = cause;
            printf("notice: %s (CPU %.0f%%)\n", cause == Badge::Busy ? "PC at its limit" : cause == Badge::Signal ? "weak signal" : "none", cpu);
            fflush(stdout);
        }
        if (rest.size() > 65536) rest.clear();
    }
    CloseHandle(file);
}

// GamePad menu (+ and - together). Controls runs it and VideoLoop draws it.
class Menu
{
public:
    static constexpr int Columns = 2; // always an even number of options
    static bool is_open() { return s_open; }
    static int count() { std::lock_guard lock(s_lock); return int(s_labels.size()); }
    static void show(std::wstring title, std::vector<std::wstring> labels, int selected)
    {
        std::lock_guard lock(s_lock);
        s_title = std::move(title);
        s_labels = std::move(labels);
        s_many = s_labels.size() > 10;
        s_selected = selected;
        s_open = true;
        ++s_version;
    }
    static void close() { std::lock_guard lock(s_lock); s_open = false; ++s_version; }
    static int selected() { std::lock_guard lock(s_lock); return s_selected; }
    static void select(int i) { std::lock_guard lock(s_lock); if (i != s_selected) { s_selected = i; ++s_version; } }
    static RECT tile(int i)
    {
        const int x = Panel.left + 20 + i % Columns * 315, step = s_many ? 54 : 64, y = Panel.top + 60 + i / Columns * step;
        return {x, y, x + 305, y + step - 8};
    }
    static int at(double x, double y) // option under the finger, or -1
    {
        for (int i = 0, n = count(); i < n; ++i)
        {
            const RECT r = tile(i);
            if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i;
        }
        return -1;
    }
    static bool outside(double x, double y) { return x < Panel.left || x >= Panel.right || y < Panel.top || y >= Panel.bottom; }

    bool update()
    {
        std::lock_guard lock(s_lock);
        if (m_version == s_version) return false;
        m_version = s_version;
        m_visible = s_open;
        if (m_visible) render();
        return true;
    }
    void draw(std::vector<uint8_t>& rgba) const
    {
        if (!m_visible) return;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
            {
                auto* dst = &rgba[(size_t(y) * W + x) * 4];
                const bool panel = x >= Panel.left && x < Panel.right && y >= Panel.top && y < Panel.bottom;
                for (int c = 0; c < 3; ++c) dst[c] = panel ? m_image[(size_t(y) * W + x) * 4 + 2 - c] : uint8_t(dst[c] * 2 / 5);
            }
    }
private:
    static constexpr RECT Panel{(W - 660) / 2, 22, (W + 660) / 2, 458};
    void render()
    {
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        const auto font = [](int size, int weight) {
            return CreateFontW(-size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI"); };
        HFONT title = font(26, FW_SEMIBOLD), label = font(22, FW_SEMIBOLD), hint = font(16, FW_NORMAL);
        HGDIOBJ old = SelectObject(dc, bitmap), old_font = SelectObject(dc, title);
        const auto fill = [&](RECT r, COLORREF color) { HBRUSH b = CreateSolidBrush(color); FillRect(dc, &r, b); DeleteObject(b); };
        const auto text = [&](RECT r, HFONT f, COLORREF color, const wchar_t* t) {
            SelectObject(dc, f);
            SetTextColor(dc, color);
            DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        };
        SetBkMode(dc, TRANSPARENT);
        fill(Panel, RGB(20, 24, 32));
        text({Panel.left, Panel.top + 8, Panel.right, Panel.top + 56}, title, RGB(255, 255, 255), s_title.c_str());
        for (int i = 0; i < int(s_labels.size()); ++i)
        {
            const bool on = i == s_selected;
            fill(tile(i), on ? RGB(0, 120, 215) : RGB(44, 51, 66));
            RECT r = tile(i);
            InflateRect(&r, -10, 0);
            text(r, label, RGB(255, 255, 255), s_labels[i].c_str());
        }
        text({Panel.left, Panel.bottom - 54, Panel.right, Panel.bottom - 8}, hint, RGB(190, 198, 212),
             T(L"Tap an option, or use the D-pad     A: select     B: back", L"Toca una opción, o usa la cruceta     A: elegir     B: volver"));
        GdiFlush();
        m_image.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + W * H * 4);
        SelectObject(dc, old_font);
        SelectObject(dc, old);
        for (HGDIOBJ o : {HGDIOBJ(title), HGDIOBJ(label), HGDIOBJ(hint), HGDIOBJ(bitmap)}) DeleteObject(o);
        DeleteDC(dc);
    }
    static inline std::mutex s_lock;
    static inline std::wstring s_title;
    static inline std::vector<std::wstring> s_labels;
    static inline std::atomic_bool s_open{false}, s_many{false};
    static inline int s_selected = 0, s_version = 0;
    int m_version = 0;
    bool m_visible = false;
    std::vector<uint8_t> m_image;
};

static std::atomic<uint64_t> g_frames{0};
static std::atomic<int> g_grab_us{0}, g_slow{0}; // slowest capture and how many went over 16 ms, since the last report

static void VideoLoop(barista_session* session)
{
    Capture capture;
    Pointer pointer;
    Banner banner;
    Badge badge, camera(true);
    Menu menu;
    std::vector<uint8_t> screen, frame;
    int opened = -1;
    POINT last_cursor{-1, -1};
    auto last_sent = Clock::time_point{};
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    auto next = Clock::now();
    while (!g_stop)
    {
        const auto period = g_fps == 30 && !Menu::is_open() ? 33333us : 16667us; // with the menu open, always smooth
        next = std::max(next + period, Clock::now() - period);
        const auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(next - Clock::now()).count() / 100;
        if (wait > 0)
        {
            LARGE_INTEGER due;
            due.QuadPart = -wait;
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
            else Sleep(DWORD(wait / 10000));
        }
        if (g_reopen.exchange(false)) opened = -1;
        if (opened != g_screen)
        {
            screen.clear();
            opened = capture.open(g_screen) ? g_screen.load() : -1;
        }
        const auto began = Clock::now();
        const int result = opened < 0 ? -1 : capture.grab(screen);
        const int took = int(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count());
        if (took > g_grab_us) g_grab_us = took;
        if (took > 16667) ++g_slow;
        // Test: imitates switching windows twice per second by flipping the picture.
        static const char* const stress = std::getenv("PADGHOST_STRESS");
        static uint64_t tick = 0;
        const bool flipped = stress && GetFileAttributesA(stress) != INVALID_FILE_ATTRIBUTES && (++tick / 30) % 2;
        if (result < 0)
        {   // happens with the administrator prompt, the lock screen or a resolution change
            opened = -1;
            std::this_thread::sleep_for(250ms);
        }
        if (screen.empty()) continue;
        POINT cursor{};
        GetCursorPos(&cursor);
        const auto now = Clock::now();
        static bool was_flipped = false;
        const bool banner_changed = banner.update(), badge_changed = badge.update(), camera_changed = camera.update(), notice = menu.update() || banner_changed || badge_changed || camera_changed;
        if (result != 1 && !notice && flipped == was_flipped && cursor.x == last_cursor.x && cursor.y == last_cursor.y && now - last_sent < 200ms) continue;
        last_cursor = cursor;
        last_sent = now;
        was_flipped = flipped;
        frame = screen;
        if (flipped)
            for (size_t i = 0, n = frame.size() / 4; i < n / 2; ++i)
                std::swap(reinterpret_cast<uint32_t*>(frame.data())[i], reinterpret_cast<uint32_t*>(frame.data())[n - 1 - i]);
        pointer.draw(frame);
        badge.draw(frame);
        camera.draw(frame);
        menu.draw(frame);
        banner.draw(frame);
        const barista_video_frame out{BARISTA_RGBA32, W, H, frame.data(), frame.size(), 0};
        if (barista_submit_video(session, &out) >= 0) ++g_frames;
    }
    if (timer) CloseHandle(timer);
}

#include "webcam_engine.hpp"

// --- Camera -----------------------------------------------------------------
static LRESULT CALLBACK CameraProc(HWND w, UINT message, WPARAM a, LPARAM b)
{
    if (message == WM_CLOSE) { g_camera = false; return 0; } // closing the window turns the camera off
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT)
    {
        const auto* image = reinterpret_cast<std::vector<uint8_t>*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        PAINTSTRUCT paint;
        RECT r;
        const HDC dc = BeginPaint(w, &paint);
        GetClientRect(w, &r);
        const HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        if (image && !image->empty())
        {
            const double scale = std::min(double(r.right) / CameraDecoder::Wide, double(r.bottom) / CameraDecoder::Tall);
            const int wide = int(CameraDecoder::Wide * scale), tall = int(CameraDecoder::Tall * scale), x = (r.right - wide) / 2, y = (r.bottom - tall) / 2;
            const BITMAPINFO info{{sizeof(BITMAPINFOHEADER), CameraDecoder::Wide, -CameraDecoder::Tall, 1, 32, BI_RGB}};
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchDIBits(dc, x, y, wide, tall, 0, 0, CameraDecoder::Wide, CameraDecoder::Tall, image->data(), &info, DIB_RGB_COLORS, SRCCOPY);
            for (const RECT edge : {RECT{0, 0, r.right, y}, RECT{0, y + tall, r.right, r.bottom}, RECT{0, y, x, y + tall}, RECT{x + wide, y, r.right, y + tall}}) FillRect(dc, &edge, black);
        }
        else
        {
            FillRect(dc, &r, black);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            DrawTextW(dc, T(L"Waiting for the GamePad camera...", L"Esperando a la cámara del mando..."), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        EndPaint(w, &paint);
        return 0;
    }
    return DefWindowProcW(w, message, a, b);
}
static void CameraLoop()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ready = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    WNDCLASSW type{};
    type.lpfnWndProc = CameraProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // arrow
    type.lpszClassName = L"PadghostCamera";
    RegisterClassW(&type);
    while (!g_stop)
    {
        if (!g_camera) { Sleep(100); continue; }
        CameraDecoder decoder;
        std::vector<uint8_t> data, image;
        CameraFeed::clear();
        if (!ready || !decoder.open())
        {
            puts("camera: Windows can't open the H.264 video"); fflush(stdout);
            Banner::show(T(L"Camera not available", L"No se puede abrir la cámara"));
            g_camera = false;
            continue;
        }
        barista::detail::padghostCamera = CameraFeed::piece;
        // On a PC monitor, not on the GamePad screen, and without taking the focus from the game.
        POINT at{80, 80};
        for (const auto& m : Monitors()) if (!m.own) { at = {m.at.x + 80, m.at.y + 80}; if (m.primary) break; }
        RECT size{0, 0, CameraDecoder::Wide, CameraDecoder::Tall};
        AdjustWindowRect(&size, WS_OVERLAPPEDWINDOW, FALSE);
        const HWND w = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_APPWINDOW, type.lpszClassName, T(L"Padghost Camera", L"Cámara de Padghost"), WS_OVERLAPPEDWINDOW,
            at.x, at.y, size.right - size.left, size.bottom - size.top, nullptr, nullptr, type.hInstance, nullptr);
        SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&image));
        ShowWindow(w, SW_SHOWNOACTIVATE);
        const auto began = Clock::now();
        auto report = began + 5s;
        int received = 0, shown = 0;
        bool first = true, told = false;
        while (g_camera && !g_stop)
        {
            for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) { TranslateMessage(&m); DispatchMessageW(&m); }
            bool fresh = false;
            while (CameraFeed::next(data)) { ++received; const int n = decoder.push(data, image); shown += n; fresh |= n > 0; }
            if (fresh) Webcam::show(decoder.nv12.data());
            const auto now = Clock::now();
            if (fresh)
            {
                if (std::exchange(first, false)) { printf("camera: first frame after %.1f s\n", std::chrono::duration<double>(now - began).count()); fflush(stdout); }
                InvalidateRect(w, nullptr, FALSE);
            }
            if (first && !told && now - began > 12s) { told = true; Banner::show(T(L"The camera doesn't answer", L"La cámara no responde")); puts("camera: not responding"); fflush(stdout); }
            if (now >= report) { printf("camera: %.0f frames/s received, %.0f shown\n", received / 5.0, shown / 5.0); fflush(stdout); received = shown = 0; report = now + 5s; }
            Sleep(5);
        }
        barista::detail::padghostCamera = nullptr;
        DestroyWindow(w);
    }
    if (ready) MFShutdown();
    CoUninitialize();
}

// --- Sound ------------------------------------------------------------------
static bool AudioSession(barista_session* session)
{
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) ||
        FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) ||
        FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 1000000, 0, &format, nullptr)) ||
        FAILED(client->GetService(IID_PPV_ARGS(&capture))) || FAILED(client->Start()))
        return false;
    LPWSTR id = nullptr;
    device->GetId(&id);
    const std::wstring current = id ? id : L"";
    CoTaskMemFree(id);
    auto check = Clock::now() + 2s;
    while (!g_stop)
    {
        Sleep(5);
        UINT32 frames = 0;
        HRESULT hr;
        while ((hr = capture->GetNextPacketSize(&frames)) == S_OK && frames)
        {
            BYTE* data = nullptr;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) return false;
            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
                for (UINT32 at = 0; at < frames; at += 4800)
                    barista_submit_audio(session, reinterpret_cast<int16_t*>(data) + size_t(at) * 2, std::min(4800u, frames - at));
            capture->ReleaseBuffer(frames);
        }
        if (FAILED(hr)) return false;
        if (Clock::now() > check)
        {   // if you switch from speakers to headphones, follow the new one
            check = Clock::now() + 2s;
            ComPtr<IMMDevice> now;
            if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &now)) && SUCCEEDED(now->GetId(&id)))
            {
                const bool changed = current != id;
                CoTaskMemFree(id);
                if (changed) return true;
            }
        }
    }
    return true;
}

static void AudioLoop(barista_session* session)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!g_stop)
        if (!AudioSession(session)) std::this_thread::sleep_for(1s);
    CoUninitialize();
}

// --- Controls ---------------------------------------------------------------
enum Button : uint32_t
{
    A = 0x8000, B = 0x4000, X = 0x2000, Y = 0x1000, Left = 0x800, Right = 0x400, Up = 0x200, Down = 0x100,
    ZL = 0x80, ZR = 0x40, L = 0x20, R = 0x10, Plus = 0x8, Minus = 0x4, L3 = 0x800000, R3 = 0x400000, Home = 0x2
};

static bool g_dry = false; // in the tests we count what would be sent to Windows, without sending it
static int g_sent = 0;
static void Send(INPUT& input)
{
    ++g_sent;
    if (!g_dry) SendInput(1, &input, sizeof(input));
}
static void Mouse(DWORD flags, DWORD data = 0)
{
    INPUT input{INPUT_MOUSE};
    input.mi.dwFlags = flags;
    input.mi.mouseData = data;
    Send(input);
}
static void MoveTo(double x, double y)
{
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT input{INPUT_MOUSE};
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    input.mi.dx = LONG((x - vx + 0.5) * 65536.0 / vw);
    input.mi.dy = LONG((y - vy + 0.5) * 65536.0 / vh);
    Send(input);
}
static void Key(WORD key, bool down)
{
    INPUT input{INPUT_KEYBOARD};
    input.ki.wVk = key;
    input.ki.wScan = WORD(MapVirtualKeyW(key, MAPVK_VK_TO_VSC));
    const bool extended = (key >= VK_PRIOR && key <= VK_DOWN) || key == VK_LWIN;
    input.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    Send(input);
}
static void TypeText(const char* utf8)
{
    wchar_t text[4097];
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, text, 4097);
    for (int i = 0; i + 1 < n; ++i)
        for (DWORD up : {DWORD(0), DWORD(KEYEVENTF_KEYUP)})
        {
            INPUT input{INPUT_KEYBOARD};
            input.ki.wScan = text[i];
            input.ki.dwFlags = KEYEVENTF_UNICODE | up;
            Send(input);
        }
}

// Opens or closes Steam in full screen and takes it to the monitor shown on the GamePad.
static HWND SteamWindow()
{
    HWND found = nullptr;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        wchar_t type[32]{}, title[128]{};
        GetClassNameW(w, type, 32);
        GetWindowTextW(w, title, 128);
        if (!IsWindowVisible(w) || wcscmp(type, L"SDL_app") || !wcsstr(title, L"Picture")) return TRUE; // in Spanish it has a special space: "Big\u00A0Picture"
        *reinterpret_cast<HWND*>(p) = w;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}
static std::atomic_bool g_playing{false}; // Steam was opened from the GamePad
// Takes Steam games that open on another monitor to the GamePad. Returns whether there is one.
// Puts a window in front of everything and gives it the keyboard and controller. Windows only allows that to
// whoever sent the last input: that's why a zero mouse move goes first.
static bool Raise(HWND w)
{
    if (IsIconic(w)) ShowWindowAsync(w, SW_RESTORE);
    constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
    if (!(GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST))
    {
        SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, flags);
        SetWindowPos(w, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
    }
    INPUT none{};
    none.type = INPUT_MOUSE;
    SendInput(1, &none, sizeof(none));
    SetForegroundWindow(w);
    return GetForegroundWindow() == w;
}
struct GameWindows { ULONGLONG since; RECT own; bool any; int moved; std::vector<std::pair<HWND, int>>* tries; std::vector<std::pair<HWND, int>>* front; };
static bool MoveGames(ULONGLONG since, std::vector<std::pair<HWND, int>>& tries, std::vector<std::pair<HWND, int>>& front)
{
    GameWindows find{since, {}, false, 0, &tries, &front};
    if (!OwnArea(find.own)) return false;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        auto& find = *reinterpret_cast<GameWindows*>(p);
        RECT r;
        const bool iconic = IsIconic(w); // in full screen, a game that loses the focus can end up minimized
        if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER) || !GetWindowRect(w, &r) || (!iconic && (r.right - r.left < 300 || r.bottom - r.top < 200))) return TRUE;
        DWORD id = 0;
        GetWindowThreadProcessId(w, &id);
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (!process) return TRUE;
        wchar_t path[1024]{};
        DWORD size = 1024;
        FILETIME made{}, end, kernel, user;
        QueryFullProcessImageNameW(process, 0, path, &size);
        GetProcessTimes(process, &made, &end, &kernel, &user);
        CloseHandle(process);
        CharLowerW(path);
        // Only games opened after Steam: whatever you already had running is left alone.
        if (!wcsstr(path, L"\\steamapps\\common\\") || wcsstr(path, L"\\wallpaper_engine\\") ||
            (ULONGLONG(made.dwHighDateTime) << 32 | made.dwLowDateTime) < find.since) return TRUE;
        find.any = true;
        // In front of Steam, until it has been there once: after that, the user is in charge.
        auto front = std::find_if(find.front->begin(), find.front->end(), [w](auto& t) { return t.first == w; });
        if (front == find.front->end()) front = find.front->insert(front, {w, 0});
        if (front->second >= 0 && front->second < 40)
        {
            const bool done = GetForegroundWindow() == w || Raise(w);
            if (done || ++front->second == 40)
            {
                printf("game in front: %ls %s\n", wcsrchr(path, L'\\') + 1, done ? "si" : "NO");
                fflush(stdout);
            }
            if (done) front->second = -1;
        }
        if (iconic) return TRUE;
        const POINT middle{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        if (PtInRect(&find.own, middle)) return TRUE;
        auto it = std::find_if(find.tries->begin(), find.tries->end(), [w](auto& t) { return t.first == w; });
        if (it == find.tries->end()) it = find.tries->insert(it, {w, 0});
        if (++it->second > 20) return TRUE; // don't insist forever if the game won't let us
        SetWindowPos(w, HWND_TOP, find.own.left, find.own.top, find.own.right - find.own.left, find.own.bottom - find.own.top, SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
        printf("game moved to the GamePad: %ls\n", wcsrchr(path, L'\\') + 1);
        fflush(stdout);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&find));
    return find.any;
}
static void PlayLoop()
{
    std::vector<std::pair<HWND, int>> tries, front;
    ULONGLONG since = 0;
    auto alive = Clock::now();
    bool started = false;
    int attempts = 0, fits = 0;
    RECT fitted{};
    while (!g_stop)
    {
        Sleep(250);
        if (!g_playing) { started = false; continue; }
        if (!started)
        {
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            since = ULONGLONG(now.dwHighDateTime) << 32 | now.dwLowDateTime;
            alive = Clock::now() + 40s; // time for Steam to start
            tries.clear();
            front.clear();
            attempts = 0;
            started = true;
        }
        RECT own;
        if (OwnArea(own) && !OwnIsPrimary() && attempts < 5) { ++attempts; SetGamePadPrimary(true); }
        // If the screen size changes, Steam adapts to it.
        if (OwnArea(own) && !EqualRect(&own, &fitted)) { fitted = own; fits = 8; }
        RECT now;
        const HWND steam = SteamWindow();
        if (fits > 0 && steam && !IsIconic(steam) && GetWindowRect(steam, &now) && !EqualRect(&now, &own))
        {
            --fits;
            SetWindowPos(steam, nullptr, own.left, own.top, own.right - own.left, own.bottom - own.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
        const bool game = MoveGames(since, tries, front);
        if (SteamWindow() || game) alive = Clock::now();
        else if (Clock::now() - alive > 3s) { g_playing = false; SetGamePadPrimary(false); }
    }
    SetGamePadPrimary(false);
}
static void ToggleSteam()
{
    static std::atomic_int turn{0}; // each press replaces the previous one
    std::thread([mine = ++turn] {
        const bool open = !SteamWindow();
        if (open)
        {   // the main monitor first, so Steam and the games are already born on the GamePad
            g_playing = true;
            for (int i = 0; i < 30 && !OwnIsPrimary(); ++i) Sleep(100);
            Sleep(300);
        }
        // Through Explorer, so Steam doesn't inherit administrator permission.
        ShellExecuteW(nullptr, L"open", L"explorer.exe", open ? L"steam://open/bigpicture" : L"steam://close/bigpicture", nullptr, SW_SHOWNORMAL);
        // Steam moves around several times while opening: we watch it until 8 s after it appears.
        auto limit = Clock::now() + 40s;
        bool seen = false;
        int moves = 0;
        while (open && !g_stop && turn == mine && Clock::now() < limit)
        {
            Sleep(100);
            const HWND w = SteamWindow();
            if (!w) { if (seen) break; continue; }
            if (!seen) { seen = true; limit = Clock::now() + 8s; }
            RECT area, now;
            if (OwnArea(area)) g_screen = 0; // make the GamePad look at its own screen
            else { std::lock_guard lock(g_area_lock); area = g_area; }
            GetWindowRect(w, &now);
            if (EqualRect(&now, &area)) continue;
            SetWindowPos(w, HWND_TOP, area.left, area.top, area.right - area.left, area.bottom - area.top, SWP_SHOWWINDOW);
            SetForegroundWindow(w);
            ++moves;
        }
        if (open) { printf("steam: window=%d moved %d times\n", seen, moves); fflush(stdout); }
    }).detach();
}

// Volume of the PC speakers (the GamePad's has its own wheel). Returns 0-100, or -1.
static int Volume(int change)
{
    static thread_local const HRESULT ready = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)ready;
    IMMDeviceEnumerator* all = nullptr;
    IMMDevice* device = nullptr;
    IAudioEndpointVolume* volume = nullptr;
    float level = -1;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&all))) &&
        SUCCEEDED(all->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) &&
        SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&volume))) &&
        SUCCEEDED(volume->GetMasterVolumeLevelScalar(&level)) && change)
    {
        level = std::clamp(level + change / 100.0f, 0.0f, 1.0f);
        volume->SetMasterVolumeLevelScalar(level, nullptr);
        volume->SetMute(level < 0.005f, nullptr);
    }
    if (volume) volume->Release();
    if (device) device->Release();
    if (all) all->Release();
    return level < 0 ? -1 : int(level * 100 + 0.5f);
}
// The window in use, if it can be closed (not the desktop or the taskbar).
static HWND Closable()
{
    const HWND w = GetForegroundWindow();
    wchar_t type[64]{};
    if (w) GetClassNameW(w, type, 64);
    for (const wchar_t* no : {L"", L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"XamlExplorerHostIslandWindow"})
        if (!wcscmp(type, no)) return nullptr;
    return w;
}
// Program in front (not counting the desktop), in lowercase.
static std::wstring FrontApp(DWORD& id)
{
    id = 0;
    const HWND w = Closable();
    if (w) GetWindowThreadProcessId(w, &id);
    const HANDLE process = id ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id) : nullptr;
    wchar_t path[1024]{};
    DWORD size = 1024;
    if (!process || !QueryFullProcessImageNameW(process, 0, path, &size)) path[0] = 0;
    if (process) CloseHandle(process);
    CharLowerW(path);
    const wchar_t* slash = wcsrchr(path, L'\\');
    const std::wstring name = slash ? slash + 1 : L"";
    return name == L"explorer.exe" || name == L"padghost.exe" || name == L"padghostengine.exe" || name.size() > 290 ? L"" : name;
}
// Asks Padghost's main window for something.
static bool Ask(const wchar_t* name)
{
    const HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    const bool ok = e && SetEvent(e);
    if (e) CloseHandle(e);
    return ok;
}

// Learns where each stick rests when released, so the mouse doesn't move by itself.
class Stick
{
public:
    // Returns the position without drift, from -1 to 1.
    std::pair<double, double> read(int16_t raw_x, int16_t raw_y)
    {
        const double x = raw_x / 32767.0, y = raw_y / 32767.0;
        const auto now = Clock::now();
        // A finger always shakes a little: completely still and near the centre means it's released.
        if (std::hypot(x - m_x, y - m_y) > 0.015) { m_x = x; m_y = y; m_still = now; }
        else if (now - m_still > 800ms && std::hypot(x, y) < 0.3) { m_center_x = m_x; m_center_y = m_y; }
        const double dx = x - m_center_x, dy = y - m_center_y, size = std::hypot(dx, dy);
        constexpr double dead = 0.13;
        if (size < dead) return {0, 0};
        const double scale = std::min(1.0, (size - dead) / (0.95 - dead)) / size;
        return {dx * scale, dy * scale};
    }
private:
    double m_x = 0, m_y = 0, m_center_x = 0, m_center_y = 0;
    Clock::time_point m_still = Clock::now();
};

// Virtual Xbox 360 controller (ViGEmBus). Buttons go by position, as on Nintendo
// controllers for PC: the bottom one (B) is Xbox's A and the right one (A) is B.
class XboxPad
{
public:
    ~XboxPad() { unplug(); }
    bool plugged() const { return m_target; }
    bool plug(barista_session* session)
    {
        unplug();
        m_session = session;
        m_client = vigem_alloc();
        VIGEM_ERROR error = m_client ? vigem_connect(m_client) : VIGEM_ERROR_BUS_NOT_FOUND;
        if (VIGEM_SUCCESS(error))
        {
            m_target = vigem_target_x360_alloc();
            error = vigem_target_add(m_client, m_target);
            if (!VIGEM_SUCCESS(error)) { vigem_target_free(m_target); m_target = nullptr; vigem_disconnect(m_client); }
        }
        if (!VIGEM_SUCCESS(error))
        {
            if (m_client) vigem_free(m_client);
            m_client = nullptr;
        }
        else vigem_target_x360_register_notification(m_client, m_target, Rumble, this);
        printf("xbox controller: %s (%08x)\n", m_target ? "connected" : "not available", unsigned(error));
        fflush(stdout);
        return m_target;
    }
    void unplug()
    {
        if (!m_target) return;
        vigem_target_x360_unregister_notification(m_target);
        vigem_target_remove(m_client, m_target);
        vigem_target_free(m_target);
        vigem_disconnect(m_client);
        vigem_free(m_client);
        m_target = nullptr;
        m_client = nullptr;
        if (m_session) barista_set_rumble(m_session, 0);
        puts("xbox controller: unplugged");
        fflush(stdout);
    }
    void update(uint32_t now, std::pair<double, double> left, std::pair<double, double> right)
    {
        static constexpr std::pair<uint32_t, WORD> map[]{{B, XUSB_GAMEPAD_A}, {A, XUSB_GAMEPAD_B}, {Y, XUSB_GAMEPAD_X},
            {X, XUSB_GAMEPAD_Y}, {L, XUSB_GAMEPAD_LEFT_SHOULDER}, {R, XUSB_GAMEPAD_RIGHT_SHOULDER}, {Plus, XUSB_GAMEPAD_START},
            {Minus, XUSB_GAMEPAD_BACK}, {L3, XUSB_GAMEPAD_LEFT_THUMB}, {R3, XUSB_GAMEPAD_RIGHT_THUMB}, {Up, XUSB_GAMEPAD_DPAD_UP},
            {Down, XUSB_GAMEPAD_DPAD_DOWN}, {Left, XUSB_GAMEPAD_DPAD_LEFT}, {Right, XUSB_GAMEPAD_DPAD_RIGHT}};
        XUSB_REPORT report{};
        for (const auto& [mask, button] : map)
            if (now & mask) report.wButtons |= button;
        report.bLeftTrigger = now & ZL ? 255 : 0;
        report.bRightTrigger = now & ZR ? 255 : 0;
        const auto axis = [](double v) { return SHORT(std::clamp(v, -1.0, 1.0) * 32767); };
        report.sThumbLX = axis(left.first);
        report.sThumbLY = axis(-left.second);
        report.sThumbRX = axis(right.first);
        report.sThumbRY = axis(-right.second);
        if (m_target) vigem_target_x360_update(m_client, m_target, report);
    }
    static inline std::atomic_int s_engine{0};
private:
    static void CALLBACK Rumble(PVIGEM_CLIENT, PVIGEM_TARGET, UCHAR large, UCHAR small_, UCHAR, LPVOID user)
    {   // the GamePad either vibrates or doesn't
        s_engine = std::max(large, small_);
        if (auto* session = static_cast<XboxPad*>(user)->m_session) barista_set_rumble(session, g_vibration && (large > 40 || small_ > 60));
    }
    barista_session* m_session = nullptr;
    PVIGEM_CLIENT m_client = nullptr;
    PVIGEM_TARGET m_target = nullptr;
};

class Controls
{
public:
    explicit Controls(barista_session* session) : m_session(session) {}

    void step(double seconds)
    {
        barista_keyboard_result typed;
        while (barista_poll_keyboard(m_session, &typed) >= 0)
        {
            m_keyboard = false;
            if (typed.outcome == BARISTA_KEYBOARD_SUBMITTED) TypeText(typed.text);
        }
        barista_input input{};
        if (barista_read_input(m_session, &input) < 0 || m_keyboard)
        {   // no GamePad, or typing: leave nothing pressed
            input = {};
            if (!barista_connected(m_session))
            {
                m_quality = -1;
                g_camera = false; m_camera = true; // when the GamePad comes back it's told to turn it off: it never turns on by itself
                m_keyboard = false; // the Xbox controller stays plugged in with nothing pressed: if the GamePad returns, the game hasn't lost it
                Menu::close();
            }
        }
        else if (input.raw[5]) g_battery = std::clamp((int(input.raw[5]) * 100 + 88) / 176, 0, 100);
        handle(input, seconds);
        games(barista_connected(m_session) != 0);
        if (g_home && !m_keyboard && !m_barista && m_camera != g_camera && barista_connected(m_session))
        {
            const bool on = g_camera;
            if (barista_request_keyboard(m_session, ++m_request, on ? "padghost:camera=1" : "padghost:camera=0", "", 1, 0) >= 0) m_camera = on;
        }
        if (g_home && !m_keyboard && !m_barista && m_quality != g_quality && barista_connected(m_session))
        {
            const int level = g_quality;
            const char title[]{'p','a','d','g','h','o','s','t',':','q','u','a','l','i','t','y','=', char('0' + level), 0};
            if (barista_request_keyboard(m_session, ++m_request, title, "", 1, 0) >= 0) m_quality = level;
        }
    }

    enum Option { Mode, Steam, Write, CloseWindow_, Quieter, Louder, Start, Windows, Monitor, Camera, Settings, Power,
        First = 100, Language = First, Resolution, Quality, Sharp, Speed, Vibration, Rate, Notice, Barista, ByGame, Back, CloseAll, // settings page
        PowerFirst = 200, Quit = PowerFirst, Suspend, PowerBack, PowerClose };                         // power page
    std::function<void(int)> on_choice; // tests only: replaces the action
    std::function<std::wstring(DWORD&)> look = FrontApp; // program in front
    const std::wstring& game() const { return m_game; }  // game whose profile is on

    // Applies a game's profile when it opens and goes back to the usual settings when it closes.
    void games(bool connected)
    {
        const auto time = Clock::now();
        if (time < m_next_look) return;
        m_next_look = time + 500ms;
        DWORD code = 0;
        if (m_process && (!GetExitCodeProcess(m_process, &code) || code != STILL_ACTIVE) && !Menu::is_open())
        {
            leave();
            Banner::show(T(L"Usual settings", L"Ajustes de siempre"));
        }
        if (!connected || Menu::is_open()) return;
        DWORD id = 0;
        const std::wstring name = look(id);
        if (name.empty() || name == m_game) return;
        if (name != m_front) { m_front = name; m_before = Current(m_pad.plugged()); return; } // twice in a row: it isn't a passing window
        const auto found = m_profiles.find(name);
        if (found == m_profiles.end()) return;
        const Profile base = m_game.empty() ? Current(m_pad.plugged()) : m_base;
        enter(name, id, base);
        apply(found->second);
        Banner::show(T(L"Profile: ", L"Perfil: ") + title(name));
    }

    void handle(barista_input input, double seconds)
    {
        const auto time = Clock::now();
        const bool idle = !input.buttons && !input.touch_pressure;
        if (g_home)
        {
            const bool home = input.buttons & Home;
            if (home && !m_home) { if (Menu::is_open()) close_menu(); else open_menu(input); }
            m_home = home;
            input.buttons &= ~Home;
        }
        else chord(input);

        if (Menu::is_open()) { navigate(input); return; }
        if (m_quiet)
        {   // when the menu closes, whatever is still pressed doesn't reach the game or Windows
            m_pulse = 0;
            if (!idle) m_quiet_since = time;
            else if (time - m_quiet_since > 60ms)
            {
                m_quiet = false;
                // With everything released, so Barista's menu doesn't get the press that chose it.
                if (m_barista) barista_request_keyboard(m_session, ++m_request, "padghost:barista", "", 1, 0);
                m_barista = false;
            }
            return;
        }
        if (m_pad.plugged())
            m_pad.update(input.buttons, m_left.read(input.sticks[0], input.sticks[1]), m_right.read(input.sticks[2], input.sticks[3]));
        else
        {
            buttons(input.buttons);
            sticks(input, seconds);
        }
        touch(input);
    }
    int page() const { return m_page; }
    bool pad_mode() const { return m_pad.plugged(); }
    void release() { buttons(0); touch({}); m_pad.unplug(); }

private:
    static std::wstring title(std::wstring name)
    {
        if (name.size() > 4 && name.ends_with(L".exe")) name.resize(name.size() - 4);
        if (name.size() > 18) name = name.substr(0, 17) + L"…";
        return name;
    }
    void enter(const std::wstring& name, DWORD id, const Profile& base)
    {
        if (m_process) CloseHandle(m_process);
        m_process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        m_game = name;
        m_base = base;
        printf("profile: %ls\n", name.c_str());
        fflush(stdout);
    }
    void leave()
    {
        if (m_process) CloseHandle(m_process);
        m_process = nullptr;
        m_game.clear();
        m_front.clear();
        apply(m_base);
        puts("profile: none");
        fflush(stdout);
    }
    void apply(const Profile& p)
    {
        Use(p);
        if (!g_vibration && m_session) barista_set_rumble(m_session, 0);
        if ((p.pad != 0) == m_pad.plugged()) return;
        buttons(0); // nothing stays pressed when changing mode
        if (m_touch == Dragging) Mouse(MOUSEEVENTF_LEFTUP);
        m_touch = None;
        m_quiet = true;
        m_quiet_since = Clock::now();
        if (p.pad) m_pad.plug(m_session); else m_pad.unplug();
    }
    // With a profile on, changes belong to that game; without one, they're the usual settings.
    void remember()
    {
        const Profile now = Current(m_pad.plugged());
        if (!m_game.empty()) { m_profiles[m_game] = now; SaveProfiles(m_profiles); }
        SaveSettings(m_game.empty() ? now : m_base);
    }
    void by_game()
    {
        if (m_target.empty()) return;
        if (m_profiles.erase(m_target))
        {
            SaveProfiles(m_profiles);
            if (m_target == m_game) leave();
            return;
        }
        enter(m_target, m_target_id, m_target == m_front ? m_before : Current(m_pad.plugged()));
        remember();
    }
    // Only if HOME couldn't be freed: + and - together open or close the menu.
    void chord(barista_input& input)
    {
        const auto time = Clock::now();
        constexpr uint32_t both = Plus | Minus;
        const uint32_t pair = input.buttons & both;
        if (pair == both && !m_chord)
        {
            m_chord = true;
            m_pair_wait = 0;
            if (Menu::is_open()) close_menu(); else open_menu(input);
        }
        // On their own they wait a moment, in case the other one comes right after.
        if (!pair)
        {
            if (m_pair_wait) { m_pulse = m_pair_wait; m_pulse_until = time + 50ms; }
            m_pair_wait = 0;
            m_chord = m_pair_ok = false;
        }
        else if (!m_chord && !m_pair_ok)
        {
            if (!m_pair_wait) { m_pair_wait = pair; m_pair_since = time; }
            if (time - m_pair_since >= 90ms) { m_pair_ok = true; m_pair_wait = 0; }
        }
        if (!m_pair_ok || m_chord) input.buttons &= ~both;
        if (m_pulse && time < m_pulse_until) input.buttons |= m_pulse;
        else m_pulse = 0;
    }
    void show_main(int selected)
    {
        m_page = 0;
        std::wstring title = L"Padghost", close = T(L"Close window", L"Cerrar ventana"), volume;
        if (g_battery >= 0) title += std::wstring(L"  ·  ") + T(L"Battery ", L"Batería ") + std::to_wstring(g_battery) + L"%";
        if (m_sure == CloseWindow_)
        {
            wchar_t name[40]{};
            GetWindowTextW(m_closing, name, 40);
            close = std::wstring(T(L"Close ", L"¿Cerrar ")) + (name[0] ? name : T(L"it", L"esto")) + L"?";
        }
        const int level = on_choice ? 50 : Volume(0);
        if (level >= 0) volume = L" (" + std::to_wstring(level) + L"%)";
        Menu::show(title, {
            m_pad.plugged() ? T(L"Use mouse and keyboard", L"Usar ratón y teclado") : T(L"Use Xbox controller", L"Usar mando de Xbox"),
            SteamWindow() ? T(L"Close Steam", L"Cerrar Steam") : T(L"Open Steam", L"Abrir Steam"),
            T(L"Type text", L"Escribir"), close,
            T(L"PC volume −", L"Volumen del PC −"), std::wstring(T(L"PC volume +", L"Volumen del PC +")) + volume,
            T(L"Start menu", L"Menú Inicio"), T(L"Open windows", L"Ventanas abiertas"),
            T(L"Switch monitor", L"Ver otro monitor"), g_camera ? T(L"Turn camera off", L"Apagar la cámara") : T(L"Turn camera on", L"Encender la cámara"),
            T(L"Settings", L"Ajustes"), T(L"Turn off...", L"Apagar...")}, selected);
    }
    void show_power(int selected)
    {
        m_page = PowerFirst;
        Menu::show(T(L"Turn off", L"Apagar"), {
            m_sure == Quit ? T(L"Sure? Turn off Padghost", L"¿Seguro? Apagar Padghost") : T(L"Turn off Padghost", L"Apagar Padghost"),
            m_sure == Suspend ? T(L"Sure? Sleep the PC", L"¿Seguro? Suspender el PC") : T(L"Sleep the PC", L"Suspender el PC"),
            T(L"Back", L"Volver"), T(L"Close menu", L"Cerrar menú")}, selected);
    }
    void show_settings(int selected)
    {
        m_page = First;
        const Size size = kSizes[g_size];
        const std::wstring app = title(m_target);
        const std::wstring profile = m_target.empty() ? T(L"Game profile: open a game", L"Perfil: abre un juego") :
            (m_profiles.count(m_target) ? T(L"Forget profile: ", L"Olvidar perfil: ") : T(L"Save for: ", L"Guardar para: ")) + app;
        const wchar_t* speeds[]{T(L"slow", L"lento"), T(L"normal", L"normal"), T(L"fast", L"rápido")};
        const wchar_t* levels[]{T(L"normal", L"normal"), T(L"high", L"alta"), T(L"maximum", L"máxima")};
        Menu::show(m_game.empty() ? T(L"Settings", L"Ajustes") : T(L"Settings for ", L"Ajustes de ") + title(m_game), {
            T(L"Language: English", L"Idioma: Español"),
            std::wstring(T(L"Resolution: ", L"Resolución: ")) + std::to_wstring(size.w) + L" × " + std::to_wstring(size.h),
            std::wstring(T(L"Quality: ", L"Calidad: ")) + levels[g_quality],
            g_sharp ? T(L"Sharp image: on", L"Imagen nítida: sí") : T(L"Sharp image: off", L"Imagen nítida: no"),
            std::wstring(T(L"Pointer: ", L"Puntero: ")) + speeds[g_speed],
            g_vibration ? T(L"Vibration: on", L"Vibración: sí") : T(L"Vibration: off", L"Vibración: no"),
            g_fps == 30 ? T(L"Picture: steady 30 FPS", L"Imagen: 30 FPS fijos") : T(L"Picture: 60 FPS", L"Imagen: 60 FPS"),
            g_notice ? T(L"Connection alerts: on", L"Avisos de conexión: sí") : T(L"Connection alerts: off", L"Avisos de conexión: no"),
            T(L"Barista menu (brightness)", L"Menú de Barista (brillo)"), profile,
            T(L"Back", L"Volver"), T(L"Close menu", L"Cerrar menú")}, selected);
    }
    void open_menu(const barista_input& input)
    {   // release everything first, so nothing stays pressed underneath
        m_y_used = m_r3_used = true;
        buttons(0);
        if (m_touch == Dragging) Mouse(MOUSEEVENTF_LEFTUP);
        m_touch = None;
        m_same = 0;
        if (m_pad.plugged()) m_pad.update(0, {0, 0}, {0, 0});
        m_menu_buttons = input.buttons | Plus | Minus;
        m_menu_touch = -1;
        m_menu_down = input.touch_pressure != 0;
        m_menu_ignore = m_menu_down;
        m_menu_same = 0;
        m_menu_dir = -1;
        m_sure = -1;
        m_barista = false;
        LoadSettings(m_game.empty()); // in case the language was changed on the PC
        m_target = look(m_target_id);
        show_main(0);
    }
    void close_menu() { Menu::close(); m_quiet = true; m_quiet_since = Clock::now(); }
    void navigate(const barista_input& input)
    {
        const auto time = Clock::now();
        const uint32_t pressed = input.buttons & ~m_menu_buttons;
        m_menu_buttons = input.buttons;
        const auto stick = m_left.read(input.sticks[0], input.sticks[1]);
        int dir = -1;
        if (input.buttons & Up || stick.second < -0.6) dir = 0;
        else if (input.buttons & Down || stick.second > 0.6) dir = 1;
        else if (input.buttons & Left || stick.first < -0.6) dir = 2;
        else if (input.buttons & Right || stick.first > 0.6) dir = 3;
        if (dir != m_menu_dir || (dir >= 0 && time >= m_menu_repeat))
        {
            m_menu_repeat = time + (dir != m_menu_dir ? 400ms : 150ms);
            m_menu_dir = dir;
            const int now = Menu::selected(), c = Menu::Columns, n = Menu::count();
            if (dir == 0) Menu::select((now + n - c) % n);
            if (dir == 1) Menu::select((now + c) % n);
            if (dir >= 2) Menu::select(now ^ 1);
        }
        // Touch: highlighted when the finger lands and chosen when it lifts.
        const bool down = input.touch_pressure != 0;
        m_menu_same = down == m_menu_down ? m_menu_same + 1 : 0;
        m_menu_down = down;
        if (m_menu_same >= 2)
        {
            if (!down)
            {
                const int chosen = m_menu_touch;
                m_menu_touch = -1;
                m_menu_ignore = false;
                if (chosen >= 0) { choose(m_page + chosen); return; }
                if (chosen == -2) { close_menu(); return; }
            }
            else if (!m_menu_ignore)
            {
                const double x = input.touch_x * W, y = input.touch_y * H;
                m_menu_touch = Menu::at(x, y);
                if (m_menu_touch >= 0) Menu::select(m_menu_touch);
                else if (Menu::outside(x, y)) m_menu_touch = -2;
            }
        }
        if (pressed & B) { if (m_page) back(); else close_menu(); }
        else if (pressed & A) choose(m_page + Menu::selected());
    }
    void back() { m_sure = -1; show_main(m_page == PowerFirst ? Power : Settings); }
    // Things that can't be undone ask first: they have to be chosen twice in a row.
    bool sure(int option)
    {
        const bool yes = m_sure == option;
        m_sure = yes ? -1 : option;
        if (!yes) { if (m_page) show_power(option - PowerFirst); else show_main(option); }
        return yes;
    }
    void choose(int option)
    {
        if (option == Settings) { show_settings(0); return; }
        if (option == Power) { m_sure = -1; show_power(0); return; }
        if (option == Back || option == PowerBack) { back(); return; }
        if (option == CloseWindow_)
        {
            if (m_sure != option) m_closing = on_choice ? nullptr : Closable();
            if (!on_choice && !IsWindow(m_closing)) { close_menu(); Banner::show(T(L"No window to close", L"No hay ninguna ventana que cerrar")); return; }
        }
        if ((option == CloseWindow_ || option == Quit || option == Suspend) && !sure(option)) return;
        if (m_sure != -1) m_sure = -1;
        const bool stays = option == Quieter || option == Louder || (option >= First && option < Barista) || option == ByGame;
        if (!stays) close_menu();
        if (on_choice) { on_choice(option); return; }
        if (on_choice) { on_choice(option); return; }
        switch (option)
        {
        case Mode:
            if (m_pad.plugged()) { m_pad.unplug(); Banner::show(T(L"Mouse & keyboard mode", L"Modo ratón y teclado")); }
            else Banner::show(m_pad.plug(m_session) ? T(L"Xbox controller mode", L"Modo mando de Xbox") : T(L"Xbox controller not available", L"No se puede crear el mando"));
            if (!m_game.empty()) remember();
            break;
        case Steam: ToggleSteam(); break;
        case Write: write(); break;
        case Start: Key(VK_LWIN, true); Key(VK_LWIN, false); break;
        case Windows: Key(VK_LWIN, true); Key(VK_TAB, true); Key(VK_TAB, false); Key(VK_LWIN, false); break;
        case Language: g_spanish = !g_spanish; break;
        case Resolution: g_size = (g_size + 1) % int(std::size(kSizes)); break;
        case Quality: g_quality = (g_quality + 1) % 3; break;
        case Sharp: g_sharp = !g_sharp; break;
        case Speed: g_speed = (g_speed + 1) % 3; break;
        case Vibration: g_vibration = !g_vibration; if (!g_vibration && m_session) barista_set_rumble(m_session, 0); break;
        case Rate: g_fps = g_fps == 30 ? 60 : 30; break;
        case Notice: g_notice = !g_notice; break;
        case Monitor: ++g_screen; break;
        case Camera:
            if (!m_session || !barista_connected(m_session)) break;
            g_camera = !g_camera;
            Banner::show(g_camera ? T(L"Camera on: see it on the PC", L"Cámara encendida: mira el PC") : T(L"Camera off", L"Cámara apagada"));
            break;
        case ByGame: by_game(); show_settings(option - First); break;
        case CloseWindow_: PostMessageW(m_closing, WM_CLOSE, 0, 0); break;
        case Quieter: case Louder: Volume(option == Louder ? 5 : -5); show_main(option); break;
        case Barista: if (g_home) m_barista = true; else Banner::show(T(L"Press HOME", L"Pulsa HOME")); break;
        case Quit: case Suspend:
            if (!Ask(option == Quit ? L"Padghost.Salir" : L"Padghost.Suspender")) Banner::show(T(L"It didn't work. Use the PC", L"No se ha podido. Hazlo en el PC"));
            break;
        }
        if (option >= First && option < Barista) { remember(); show_settings(option - First); }
    }
    void write()
    {
        if (barista_request_keyboard(m_session, ++m_request, g_spanish ? "Escribir en Windows" : "Type in Windows", "", 200, 0) >= 0) m_keyboard = true;
    }

    void buttons(uint32_t now)
    {
        const uint32_t changed = now ^ m_buttons, pressed = changed & now;
        m_buttons = now;
        const auto hold = [&](uint32_t mask, DWORD down, DWORD up, DWORD data = 0) {
            const bool is = now & mask, was = (now ^ changed) & mask;
            if (is != was) Mouse(is ? down : up, data);
        };
        hold(A | ZR, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP);
        hold(B | ZL, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP);
        hold(L3, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP);
        hold(L, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1);
        hold(R, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2);
        static constexpr std::pair<uint32_t, WORD> keys[]{{Left, VK_LEFT}, {Right, VK_RIGHT}, {Up, VK_UP},
            {Down, VK_DOWN}, {Plus, VK_RETURN}, {Minus, VK_ESCAPE}};
        const auto time = Clock::now();
        for (const auto& [mask, key] : keys)
        {
            if (changed & mask)
            {
                Key(key, now & mask);
                if (now & mask) { m_repeat = mask; m_repeat_at = time + 400ms; }
                else if (m_repeat == mask) m_repeat = 0;
            }
            else if (m_repeat == mask && time >= m_repeat_at)
            {
                Key(key, true);
                m_repeat_at = time + 40ms;
            }
        }
        // Short Y: Start menu. Held Y: open or close Steam.
        if (pressed & Y) { m_y_since = time; m_y_used = false; }
        if (now & Y && !m_y_used && time - m_y_since > 700ms) { m_y_used = true; ToggleSteam(); }
        if (changed & Y && !(now & Y) && !m_y_used) { Key(VK_LWIN, true); Key(VK_LWIN, false); }
        if (pressed & X) write();
        // Right stick pressed: short, another monitor; held, another resolution.
        if (pressed & R3) { m_r3_since = time; m_r3_used = false; }
        if (now & R3 && !m_r3_used && time - m_r3_since > 700ms) { m_r3_used = true;
            const Size next = kSizes[g_size = (g_size + 1) % int(std::size(kSizes))];
            Banner::show(std::to_wstring(next.w) + L" × " + std::to_wstring(next.h));
        }
        if (changed & R3 && !(now & R3) && !m_r3_used) ++g_screen;
    }

    void sticks(const barista_input& input, double seconds)
    {
        const auto curve = [](double f) { return f * std::abs(f); };
        const auto left = m_left.read(input.sticks[0], input.sticks[1]), right = m_right.read(input.sticks[2], input.sticks[3]);
        const double x = curve(left.first), y = curve(left.second);
        if (x || y)
        {
            POINT at;
            GetCursorPos(&at);
            if (std::abs(at.x - m_x) > 1.5 || std::abs(at.y - m_y) > 1.5) { m_x = at.x; m_y = at.y; }
            RECT area;
            { std::lock_guard lock(g_area_lock); area = g_area; }
            const double speed = (area.right - area.left) * (g_speed == 0 ? 0.4 : g_speed == 1 ? 0.75 : 1.2) * seconds;
            m_x = std::clamp(m_x + x * speed, double(area.left), double(area.right - 1));
            m_y = std::clamp(m_y + y * speed, double(area.top), double(area.bottom - 1));
            MoveTo(m_x, m_y);
        }
        m_wheel -= curve(right.second) * 2400 * seconds;
        m_hwheel += curve(right.first) * 2400 * seconds;
        if (const int n = int(m_wheel / 30) * 30) { Mouse(MOUSEEVENTF_WHEEL, DWORD(n)); m_wheel -= n; }
        if (const int n = int(m_hwheel / 30) * 30) { Mouse(MOUSEEVENTF_HWHEEL, DWORD(n)); m_hwheel -= n; }
    }

    // Tap = click; hold still = right click; move = drag.
    void touch(const barista_input& input)
    {
        const bool down = input.touch_pressure != 0;
        m_same = down == m_touch_raw ? m_same + 1 : 0;
        m_touch_raw = down;
        const auto time = Clock::now();
        if (m_same < 2) return; // the first sample when touching or releasing is usually bad
        if (down)
        {
            const double px = input.touch_x * W, py = input.touch_y * H;
            if (m_touch == None)
            {
                m_touch = Waiting;
                m_since = time;
                m_px = px; m_py = py;
                // A second tap nearby lands on the same point: that's how double click works.
                if (time - m_tapped < 500ms && std::hypot(px - m_tap_x, py - m_tap_y) < 25) { m_px = m_tap_x; m_py = m_tap_y; }
                point(m_px, m_py);
            }
            else if (m_touch == Waiting && std::hypot(px - m_px, py - m_py) > 10)
            {
                m_touch = Dragging;
                Mouse(MOUSEEVENTF_LEFTDOWN);
            }
            else if (m_touch == Waiting && time - m_since > 650ms)
            {
                m_touch = Done;
                Mouse(MOUSEEVENTF_RIGHTDOWN);
                Mouse(MOUSEEVENTF_RIGHTUP);
            }
            if (m_touch == Dragging) point(px, py);
        }
        else if (m_touch != None)
        {
            if (m_touch == Waiting)
            {
                Mouse(MOUSEEVENTF_LEFTDOWN);
                Mouse(MOUSEEVENTF_LEFTUP);
                m_tapped = time; m_tap_x = m_px; m_tap_y = m_py;
            }
            else if (m_touch == Dragging) Mouse(MOUSEEVENTF_LEFTUP);
            m_touch = None;
        }
    }
    void point(double px, double py)
    {
        RECT area, view;
        { std::lock_guard lock(g_area_lock); area = g_area; view = g_view; }
        const double x = std::clamp((px - view.left) / (view.right - view.left), 0.0, 1.0);
        const double y = std::clamp((py - view.top) / (view.bottom - view.top), 0.0, 1.0);
        MoveTo(std::min<double>(area.left + x * (area.right - area.left), area.right - 1),
               std::min<double>(area.top + y * (area.bottom - area.top), area.bottom - 1));
    }

    std::map<std::wstring, Profile> m_profiles = LoadProfiles();
    std::wstring m_game, m_front, m_target; // with a profile on, the program in front and the one there was when the menu opened
    DWORD m_target_id = 0;
    HANDLE m_process = nullptr;
    Profile m_base, m_before;               // usual settings, and the ones there were when the program came to the front
    Clock::time_point m_next_look{};
    barista_session* m_session;
    uint32_t m_buttons = 0, m_repeat = 0, m_request = 0;
    Stick m_left, m_right;
    XboxPad m_pad;
    bool m_camera = false; // last thing Linux was told about the camera
    int m_quality = -1; // last quality Linux was told
    bool m_home = false, m_barista = false; // HOME pressed; open Barista's menu when everything is released
    int m_sure = -1;                       // option waiting for confirmation
    HWND m_closing = nullptr;
    bool m_chord = false, m_pair_ok = false, m_quiet = false;
    uint32_t m_pair_wait = 0, m_pulse = 0, m_menu_buttons = 0;
    Clock::time_point m_pair_since{}, m_pulse_until{}, m_quiet_since{}, m_menu_repeat{};
    int m_menu_touch = -1, m_menu_same = 0, m_menu_dir = -1, m_page = 0;
    bool m_menu_down = false, m_menu_ignore = false;
    bool m_y_used = false, m_r3_used = false;
    Clock::time_point m_y_since{}, m_r3_since{}, m_repeat_at{}, m_since{}, m_tapped{};
    double m_x = 0, m_y = 0, m_wheel = 0, m_hwheel = 0, m_px = 0, m_py = 0, m_tap_x = 0, m_tap_y = 0;
    bool m_touch_raw = false, m_keyboard = false;
    int m_same = 0;
    enum { None, Waiting, Dragging, Done } m_touch = None;
};

// Checks our own screen without a GamePad: turn it on at each resolution, capture it and remove it.
static int ScreenTest()
{
    int bad = 0;
    const auto others = [] { std::string t; for (const auto& m : Monitors()) if (!m.own) { char b[99]; snprintf(b, 99, "%ld,%ld %ldx%ld %luHz%s; ", m.at.x, m.at.y, m.w, m.h, m.hz, m.primary ? " main" : ""); t += b; } return t; };
    const auto before = others();
    for (const Size size : kSizes)
    {
        RECT area{};
        const bool set = SetOwnScreen(true, size);
        Sleep(1500);
        const bool found = OwnArea(area);
        Capture capture;
        std::vector<uint8_t> screen;
        const bool opened = capture.open(0);
        int got = -1;
        for (int i = 0; opened && i < 60 && got != 1; ++i) { got = capture.grab(screen); Sleep(16); }
        printf("  asked %dx%d: applied=%d area=%ld,%ld %ldx%ld capture=%d region=%ldx%ld picture=%d\n", size.w, size.h, set, area.left, area.top,
               area.right - area.left, area.bottom - area.top, opened, g_view.right - g_view.left, g_view.bottom - g_view.top, got);
        if (!set || !found || area.right - area.left != size.w || area.bottom - area.top != size.h || got != 1) ++bad;
    }
    SetOwnScreen(false, {0, 0});
    Sleep(1000);
    RECT area;
    if (OwnArea(area)) { puts("  it was not removed"); ++bad; }
    printf("  other monitors: %s-> %s\n", others().c_str(), others() == before ? "same" : "CHANGED");
    bad += others() != before;
    printf("failures: %d\n", bad);
    return bad;
}

// Checks the capture without a GamePad: speed and colours against a normal Windows capture.
static int SelfTest()
{
    {
        Stick stick; // -0.16 at rest must not move anything; the full travel must
        for (int i = 0; i < 100; ++i) { stick.read(-5243, 0); Sleep(10); }
        const auto rest = stick.read(-5243, 0), full = stick.read(32767, 0), left = stick.read(-32767, 0), soft = stick.read(3000, 0);
        printf("stick: rest %.2f, right %.2f, left %.2f, gentle %.2f\n", rest.first, full.first, left.first, soft.first);
        if (rest.first != 0 || full.first < 0.95 || left.first > -0.8) return 1;
    }
    Capture capture;
    if (!capture.open(0)) { puts("FAILED: the screen can't be captured"); return 1; }
    std::vector<uint8_t> screen;
    double worst = 0, total = 0;
    int frames = 0;
    for (int i = 0; i < 120; ++i)
    {
        const auto t = Clock::now();
        const int result = capture.grab(screen);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t).count();
        if (result < 0) { puts("FAILED: capture lost"); return 1; }
        if (result == 1) { ++frames; total += ms; if (frames > 1) worst = std::max(worst, ms); }
        Sleep(16);
    }
    if (screen.empty()) { puts("FAILED: no picture"); return 1; }
    BITMAPINFO info{{sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB}};
    void* bits = nullptr;
    HDC desktop = GetDC(nullptr), dc = CreateCompatibleDC(desktop);
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(dc, bitmap);
    SetStretchBltMode(dc, HALFTONE);
    StretchBlt(dc, 0, 0, W, H, desktop, g_area.left, g_area.top, g_area.right - g_area.left, g_area.bottom - g_area.top, SRCCOPY);
    GdiFlush();
    const auto* gdi = static_cast<uint8_t*>(bits);
    double same = 0, swapped = 0;
    for (size_t i = 0; i < size_t(W) * H; ++i)
        for (int c = 0; c < 3; ++c)
        {
            same += std::abs(int(screen[i * 4 + c]) - int(gdi[i * 4 + 2 - c]));
            swapped += std::abs(int(screen[i * 4 + c]) - int(gdi[i * 4 + c]));
        }
    printf("capture: %d changes, average %.2f ms, worst %.2f ms\n", frames, total / std::max(1, frames), worst);
    printf("difference with Windows: %.2f of 255 (with red and blue swapped: %.2f)\n", same / (W * H * 3.0), swapped / (W * H * 3.0));
    return 0;
}

int main(int argc, char** argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);
    // Windows 11 slows down programs in the background: here it would show in the frames.
    PROCESS_POWER_THROTTLING_STATE power{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof(power));
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    if (argc > 1 && !strcmp(argv[1], "--install-webcam")) return Webcam::install(true);
    if (argc > 1 && !strcmp(argv[1], "--remove-webcam")) return Webcam::install(false);
    if (argc > 1 && !strcmp(argv[1], "--test")) return SelfTest();
    if (argc > 1 && !strcmp(argv[1], "--screen")) return ScreenTest();
    if (argc > 1 && !strcmp(argv[1], "--controller"))
    {   // creates the controller and reads it as a game would
        bool before[4]{};
        XINPUT_STATE state{};
        for (DWORD i = 0; i < 4; ++i) before[i] = XInputGetState(i, &state) == ERROR_SUCCESS;
        XboxPad pad;
        if (!pad.plug(nullptr)) return 1;
        Sleep(1500);
        int slot = -1, bad = 0;
        for (DWORD i = 0; i < 4; ++i)
            if (!before[i] && XInputGetState(i, &state) == ERROR_SUCCESS) slot = int(i);
        printf("  Windows sees it: %s (player %d)\n", slot >= 0 ? "SI" : "NO", slot + 1);
        if (slot < 0) return 1;
        const auto check = [&](const char* name, uint32_t buttons, WORD want, double x, double y) {
            pad.update(buttons, {x, y}, {-x, -y});
            Sleep(60);
            XInputGetState(slot, &state);
            const auto& g = state.Gamepad;
            const bool ok = g.wButtons == want && std::abs(g.sThumbLX - x * 32767) < 300 && std::abs(g.sThumbLY + y * 32767) < 300 &&
                g.bLeftTrigger == (buttons & ZL ? 255 : 0) && g.bRightTrigger == (buttons & ZR ? 255 : 0);
            printf("  %-22s %s\n", name, ok ? "ok" : "BAD");
            bad += !ok;
        };
        check("B -> Xbox A", B, XINPUT_GAMEPAD_A, 0, 0);
        check("A -> Xbox B", A, XINPUT_GAMEPAD_B, 0, 0);
        check("Y -> Xbox X", Y, XINPUT_GAMEPAD_X, 0, 0);
        check("X -> Xbox Y", X, XINPUT_GAMEPAD_Y, 0, 0);
        check("L y R", L | R, XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER, 0, 0);
        check("ZL y ZR", ZL | ZR, 0, 0, 0);
        check("+ y -", Plus | Minus, XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK, 0, 0);
        check("d-pad up", Up, XINPUT_GAMEPAD_DPAD_UP, 0, 0);
        check("d-pad left", Left, XINPUT_GAMEPAD_DPAD_LEFT, 0, 0);
        check("sticks pressed", L3 | R3, XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB, 0, 0);
        check("stick up right", 0, 0, 1, -1);
        check("everything released", 0, 0, 0, 0);
        XINPUT_VIBRATION shake{50000, 0};
        XInputSetState(slot, &shake);
        Sleep(200);
        const int strength = XboxPad::s_engine;
        shake = {};
        XInputSetState(slot, &shake);
        printf("  vibration received: %d of 255\n", strength);
        bad += strength < 100;
        pad.unplug();
        printf("failures: %d\n", bad);
        return bad;
    }
    if (argc > 1 && !strcmp(argv[1], "--menu"))
    {   // drives the menu with made-up presses; nothing is sent to Windows
        g_dry = true;
        Controls c(nullptr);
        int chosen = -1, bad = 0;
        c.on_choice = [&](int i) { chosen = i; };
        const auto run = [&](uint32_t b, int ms, double x = -1, double y = -1) {
            barista_input in{};
            in.buttons = b;
            if (x >= 0) { in.touch_pressure = 1; in.touch_x = decltype(in.touch_x)(x / W); in.touch_y = decltype(in.touch_y)(y / H); }
            for (int t = 0; t < ms; t += 5) { c.handle(in, 0.005); Sleep(5); }
        };
        const auto tap = [&](uint32_t b) { run(b, 40); run(0, 120); };
        const auto open = [&] { if (g_home) run(Home, 60); else { run(Plus, 20); run(Plus | Minus, 40); run(Minus, 20); } run(0, 120); };
        const auto check = [&](const char* name, bool ok) { printf("  %-44s %s\n", name, ok ? "ok" : "BAD"); bad += !ok; };
        const auto touch = [&](int i) { const RECT r = Menu::tile(i); run(0, 60, (r.left + r.right) / 2, (r.top + r.bottom) / 2); run(0, 120); };
        for (bool home : {false, true})
        {   // with HOME free, HOME rules; otherwise, + and - together
            g_home = home;
            g_sent = 0; tap(Plus); check("+ alone is still Enter", g_sent == 2 && !Menu::is_open());
            g_sent = 0; run(Minus, 200); run(0, 120); check("- held is still Escape", g_sent == 2 && !Menu::is_open());
            g_sent = 0; open(); check(home ? "HOME opens the menu without sending anything" : "+ and - opens the menu without sending anything", Menu::is_open() && !g_sent);
            open(); check("again closes it", !Menu::is_open() && !g_sent);
            run(Home, 400); run(0, 120); check(home ? "HOME held opens it only once" : "without HOME free, HOME does nothing", Menu::is_open() == home); if (home) tap(B);
        }
        run(Plus | Minus, 100); run(0, 120); check("with HOME, + and - no longer open the menu", !Menu::is_open());
        g_sent = 0; open();
        const auto go = [&](int i) {
            for (int k = Menu::selected() / 2; k < i / 2; ++k) tap(Down);
            for (int k = Menu::selected() / 2; k > i / 2; --k) tap(Up);
            if (Menu::selected() % 2 != i % 2) tap(Right);
        };
        const auto settings = [&] { if (!Menu::is_open()) open(); if (Controls::First != c.page()) { go(Controls::Settings); tap(A); } };
        const auto option = [&](int i, int want, bool stays, bool inside) {
            char name[64];
            if (inside) settings(); else if (!Menu::is_open()) open();
            go(i); chosen = -1; tap(A);
            const bool keys = chosen == want;
            if (inside) settings(); else if (!Menu::is_open()) open();
            chosen = -1; touch(i);
            snprintf(name, 64, "%s %d with buttons and touch", inside ? "setting" : "option", i + 1);
            check(name, keys && chosen == want && Menu::is_open() == stays);
        };
        for (int i : {0, 1, 2, 6, 7, 8, 9}) option(i, i, false, false);
        for (int i : {4, 5}) option(i, i, true, false);
        for (int i = 0; i < 8; ++i) option(i, Controls::First + i, true, true);
        option(9, Controls::ByGame, true, true);
        option(8, Controls::Barista, false, true);
        option(11, Controls::CloseAll, false, true);
        settings(); check("settings: 12 options", Menu::count() == 12);
        go(10); tap(A); check("Back goes to the menu", Menu::is_open() && Menu::count() == 12 && Menu::selected() == Controls::Settings);
        settings(); tap(B); check("B in settings goes back to the menu", Menu::is_open() && Menu::selected() == Controls::Settings);
        tap(B);
        if (!Menu::is_open()) open();
        go(Controls::CloseWindow_); chosen = -1; tap(A); check("closing a window asks first", chosen == -1 && Menu::is_open());
        tap(A); check("and closes the second time", chosen == Controls::CloseWindow_ && !Menu::is_open());
        open(); go(Controls::CloseWindow_); tap(A); go(Controls::Louder); tap(A); go(Controls::CloseWindow_); chosen = -1; tap(A); check("if you do something else, it asks again", chosen == -1); tap(B);
        const auto power = [&] { open(); go(Controls::Power); tap(A); };
        for (int i : {0, 1})
        {
            power(); go(i); chosen = -1; tap(A); const bool asked = chosen == -1 && Menu::is_open();
            tap(A); check(i ? "sleep: asks and then does it" : "power off: asks and then does it", asked && chosen == Controls::PowerFirst + i && !Menu::is_open());
        }
        power(); tap(B); check("B in power goes back to the menu", Menu::is_open() && Menu::selected() == Controls::Power); tap(B);
        check("none of that reached Windows", !g_sent);
        open(); tap(B); check("B closes", !Menu::is_open());
        open(); open(); check("HOME again closes", !Menu::is_open());
        open(); run(0, 60, 10, 240); run(0, 120); check("touching outside closes", !Menu::is_open());
        g_sent = 0; run(A, 60); run(Home | A, 60); run(A, 60); run(0, 120);
        check("opening with A pressed releases it and picks nothing", Menu::is_open() && g_sent == 2);
        tap(B); g_sent = 0; tap(A); check("after closing, A clicks again", g_sent == 2);
        c.on_choice = nullptr;
        g_battery = 78;
        open(); tap(A); Sleep(1500); check("switches to Xbox controller", c.pad_mode());
        g_sent = 0; tap(A); check("in controller mode A doesn't click", !g_sent);
        open(); check("the menu opens in controller mode", Menu::is_open());
        Menu menu;
        const auto photo = [&](const char* end) {
            std::vector<uint8_t> image(size_t(W) * H * 4);
            for (size_t i = 0; i < image.size(); ++i) image[i] = uint8_t(i % 4 == 3 ? 255 : 90 + (i / 4 % W) / 8);
            menu.update(); menu.draw(image);
            if (FILE* f = argc > 2 ? fopen((std::string(argv[2]) + end).c_str(), "wb") : nullptr) { fprintf(f, "P6 %d %d 255\n", W, H); for (size_t i = 0; i < image.size(); i += 4) fwrite(&image[i], 1, 3, f); fclose(f); }
        };
        photo("1.ppm");
        go(Controls::Power); tap(A); go(1); tap(A); photo("4.ppm"); check("sleep really asks for confirmation", Menu::is_open()); tap(B);
        const int before = Volume(0);
        go(Controls::Louder); tap(A); const int up = Volume(0); go(Controls::Quieter); tap(A);
        check("volume goes up and back", before < 0 || (up >= before && std::abs(Volume(0) - (before > 95 ? 95 : before)) <= 1));
        if (before > 95) Volume(before - 95);
        settings(); photo("2.ppm");
        const bool spanish = g_spanish, vibration = g_vibration;
        const int speed = g_speed;
        tap(A); photo("3.ppm"); check("changes the language right away", g_spanish != spanish);
        const int quality = g_quality; const bool sharp = g_sharp;
        go(2); tap(A); go(3); tap(A); go(4); tap(A); go(5); tap(A);
        check("changes pointer and vibration", g_speed != speed && g_vibration != vibration);
        check("changes quality and sharpness", g_quality == (quality + 1) % 3 && g_sharp != sharp);
        g_spanish = spanish; g_speed = speed; g_vibration = vibration; g_quality = quality; g_sharp = sharp;
        LoadSettings(); check("the settings are saved", g_spanish != spanish && g_speed != speed && g_vibration != vibration && g_quality != quality && g_sharp != sharp);
        SaveSettings(Current(false));
        go(6); tap(A); check("switches to 30 FPS", g_fps == 30); go(7); tap(A); check("turns the notices off", !g_notice);
        g_fps = 60; g_notice = true; LoadSettings(); check("30 FPS and notices are saved", g_fps == 30 && !g_notice);
        g_fps = 60; g_notice = true; SaveSettings(Current(false));
        tap(B); go(0);
        tap(A); check("goes back to mouse and keyboard", !c.pad_mode());
        {   // profiles: two made-up programs; the "game" is a real process, without a window
            _wremove(L"perfiles.txt");
            const auto start = [] {
                STARTUPINFOW si{sizeof(si)};
                PROCESS_INFORMATION pi{};
                wchar_t line[] = L"ping.exe -n 60 127.0.0.1";
                CreateProcessW(nullptr, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
                CloseHandle(pi.hThread);
                return pi;
            };
            const auto stop = [](PROCESS_INFORMATION& pi) { TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 2000); CloseHandle(pi.hProcess); };
            std::wstring front = L"other program.exe";
            DWORD id = GetCurrentProcessId();
            Controls p(nullptr);
            p.look = [&](DWORD& out) { out = id; return front; };
            const auto wait = [&] { for (int i = 0; i < 4; ++i) { Sleep(510); p.games(true); } };
            const auto press = [&](uint32_t b) {
                for (uint32_t now : {b, 0u}) { barista_input in{}; in.buttons = now; for (int t = 0; t < (now ? 40 : 120); t += 5) { p.handle(in, 0.005); Sleep(5); } }
            };
            const auto pick = [&](int i) { // i on the settings page
                press(Home); while (Menu::selected() / 2 < Controls::Settings / 2) press(Down); press(A);
                while (Menu::selected() / 2 < i / 2) press(Down);
                if (Menu::selected() % 2 != i % 2) press(Right);
                press(A);
            };
            Use({0, 1, 1, 1, 1, 60}); SaveSettings(Current(false));
            wait(); check("without a profile nothing changes", p.game().empty() && g_fps == 60);
            auto run1 = start(); front = L"game ñ.exe"; id = run1.dwProcessId; wait();
            pick(Controls::Rate - Controls::First); press(Home);          // changes and then saves
            pick(Controls::ByGame - Controls::First); check("save for the game", p.game() == front && g_fps == 30); photo("5.ppm"); press(Home);
            pick(Controls::Quality - Controls::First); press(Home); const int quality2 = g_quality;
            press(Home); press(A); Sleep(300); check("in the game, Xbox controller", p.pad_mode());
            stop(run1); front = L"other program.exe"; id = GetCurrentProcessId(); wait(); check("when it closes, the usual settings return", p.game().empty() && g_fps == 60 && g_quality == 1 && !p.pad_mode());
            LoadSettings(); check("the settings file wasn't touched", g_fps == 60 && g_quality == 1);
            front = L"other program.exe"; id = GetCurrentProcessId(); wait(); check("another program still has no profile", p.game().empty());
            auto run2 = start(); front = L"game ñ.exe"; id = run2.dwProcessId;
            p.games(false); check("without a GamePad it does nothing", p.game().empty());
            wait(); check("opening it again applies it by itself", p.game() == front && g_fps == 30 && g_quality == quality2 && quality2 != 1 && p.pad_mode());
            front = L"other program.exe"; wait(); check("switching windows doesn't remove it", p.game() == L"game ñ.exe" && p.pad_mode());
            const auto disk = LoadProfiles(); check("it stays in the file", disk.size() == 1 && disk.begin()->first == L"game ñ.exe" && disk.begin()->second.pad == 1 && disk.begin()->second.fps == 30);
            front = L"game ñ.exe"; pick(Controls::ByGame - Controls::First); press(Home);
            check("forget the profile", p.game().empty() && LoadProfiles().empty() && g_fps == 60 && !p.pad_mode());
            stop(run2);
            p.release();
        }
        {   // connection notice with lines like the ones from Linux
            Health h;
            const auto line = [&](int resync, int dropped, double cpu) { char t[200]; snprintf(t, 200, "Media UDP: video=1 audio=2 errors=0 resync=%d interval_us=5005040 sent_frames=300 dropped_frames=%d x=1", resync, dropped); return h.line(t, cpu); };
            check("notice: other lines don't count", h.line("TRAFFIC 23:10:56 wlan0 rx=1", 99) == -1);
            check("notice: the first one doesn't count", line(500, 0, 99) == Badge::None);
            check("notice: all good", line(503, 0, 99) == Badge::None);
            check("notice: PC at its limit", line(540, 0, 97) == Badge::Busy);
            check("notice: weak signal", line(580, 0, 30) == Badge::Signal && line(580, 3, 30) == Badge::Signal);
            check("notice: goes away by itself", line(581, 0, 97) == Badge::None);
            h.line("libbarista client connected: python3", 0); check("notice: waits when connecting", line(620, 0, 30) == Badge::None && line(660, 0, 30) == Badge::None && line(700, 0, 30) == Badge::Signal);
            Badge badge;
            for (int cause : {Badge::Busy, Badge::Signal})
            {
                Badge::s_cause = cause; check("notice: is drawn", badge.update() && !badge.update());
                std::vector<uint8_t> image(size_t(W) * H * 4, 90); badge.draw(image);
                if (FILE* f = argc > 2 ? fopen((std::string(argv[2]) + (cause == Badge::Busy ? "6.ppm" : "7.ppm")).c_str(), "wb") : nullptr) { fprintf(f, "P6 %d %d 255\n", W, H); for (size_t i = 0; i < image.size(); i += 4) fwrite(&image[i], 1, 3, f); fclose(f); }
            }
            Badge::s_cause = Badge::None; check("notice: disappears", badge.update());
        }
        c.release();
        printf("failures: %d\n", bad);
        return bad;
    }
    if (argc > 1 && !strcmp(argv[1], "--icons-restore"))
    {   // what it does when opened after a sudden exit
        SetGamePadPrimary(false);
        std::thread loop(IconKeeper::loop);
        Sleep(3000);
        g_stop = true;
        loop.join();
        SetOwnScreen(false, {0, 0});
        IconKeeper::finish();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--icons"))
    {   // turns on the GamePad screen, makes it the main one and undoes it, checking the icons at each step
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto first = DesktopIcons::read();
        const auto x = [] { LONG v = LONG_MAX; for (const auto& m : Monitors()) v = std::min(v, m.at.x); return v; };
        const auto main_at = [] { for (const auto& m : Monitors()) if (!m.own && m.w == 2560) return m.at.x; return 0L; };
        const LONG base = x() - main_at();
        int bad = 0;
        LONG room = 0; // while playing, Windows shifts the grid a little
        const auto look = [&](const char* step) {
            int same = 0;
            const LONG shift = x() - main_at() - base;
            for (const auto& i : DesktopIcons::read()) for (const auto& j : first) same += i.name == j.name && labs(i.at.x + shift - j.at.x) <= room && labs(i.at.y - j.at.y) <= room * 116 / 94;
            std::map<std::pair<LONG, LONG>, int> steps;
            for (const auto& i : DesktopIcons::read()) for (const auto& j : first) if (i.name == j.name) ++steps[{i.at.x + shift - j.at.x, i.at.y - j.at.y}];
            for (const auto& s : steps) if (s.first.first || s.first.second) printf("    shifted %ld,%ld: %d\n", s.first.first, s.first.second, s.second);
            printf("  %-34s in place %d of %zu\n", step, same, first.size()); fflush(stdout);
            return same == int(first.size());
        };
        std::thread loop(IconKeeper::loop);
        const auto wait = [] { Sleep(1500); for (int i = 0; i < 24 && IconKeeper::pending(); ++i) Sleep(250); };
        SetOwnScreen(true, {1280, 720}); wait(); bad += !look("screen on");
        room = 56; SetGamePadPrimary(true); Sleep(500); look("GamePad as main, right away"); Sleep(3500); bad += !look("GamePad as main"); Sleep(5500); bad += !look("GamePad as main, a while later"); room = 0;
        SetGamePadPrimary(false); wait(); bad += !look("the usual one is back");
        SetGamePadPrimary(true); Sleep(1500);
        if (argc > 2) { puts("  sudden exit while playing"); fflush(stdout); TerminateProcess(GetCurrentProcess(), 9); }
        g_stop = true;
        loop.join();
        const auto t = Clock::now();
        SetOwnScreen(false, {0, 0});
        IconKeeper::finish();
        printf("  exit while playing: %.1f s\n", std::chrono::duration<double>(Clock::now() - t).count());
        Sleep(2500);
        bad += !look("everything off");
        printf("failures: %d\n", bad);
        return bad;
    }
    if (argc > 3 && !strcmp(argv[1], "--webcam"))
    {   // publishes the webcam for a few seconds with a test video: argv[2] seconds, argv[3] file
        g_spanish = true;
        const auto end = Clock::now() + std::chrono::seconds(atoi(argv[2]));
        std::thread out(Webcam::loop);
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
        while (Clock::now() < end)
        {
            CameraDecoder decoder;
            std::vector<uint8_t> data, image;
            FILE* f = decoder.open() ? fopen(argv[3], "rb") : nullptr;
            if (!f) break;
            for (uint32_t n; Clock::now() < end && fread(&n, 4, 1, f) == 1; Sleep(33)) { data.resize(n); if (fread(data.data(), 1, n, f) != n) break; if (decoder.push(data, image)) Webcam::show(decoder.nv12.data()); }
            fclose(f);
            for (int i = 0; i < 30 && Clock::now() < end; ++i) Sleep(100); // and a while "off"
        }
        g_stop = true;
        out.join();
        return 0;
    }
    if (argc > 3 && !strcmp(argv[1], "--camera-window"))
    {   // the real window, 3 s, with a file as if it came from the GamePad; saves what is shown
        const HWND before = GetForegroundWindow();
        g_camera = true;
        std::thread loop(CameraLoop);
        for (int i = 0; i < 50 && !barista::detail::padghostCamera.load(); ++i) Sleep(50);
        std::vector<uint8_t> data;
        if (FILE* f = fopen(argv[2], "rb"))
        {
            for (uint32_t n; fread(&n, 4, 1, f) == 1; Sleep(33))
            {
                data.resize(n);
                if (fread(data.data(), 1, n, f) != n) break;
                for (uint32_t at = 0; at < n; at += 16000)
                {
                    std::vector<uint8_t> piece(8);
                    memcpy(piece.data(), &n, 4); memcpy(piece.data() + 4, &at, 4);
                    piece.insert(piece.end(), data.begin() + at, data.begin() + std::min(n, at + 16000));
                    if (const auto sink = barista::detail::padghostCamera.load()) sink(piece.data(), piece.size());
                }
            }
            fclose(f);
        }
        const HWND w = FindWindowW(L"PadghostCamera", nullptr);
        RECT r{};
        GetClientRect(w, &r);
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), r.right, -r.bottom, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        SelectObject(dc, bitmap);
        const BOOL seen = w && PrintWindow(w, dc, PW_CLIENTONLY | 2);
        GdiFlush();
        if (FILE* f = seen ? fopen(argv[3], "wb") : nullptr) { fprintf(f, "P6 %ld %ld 255\n", r.right, r.bottom); const auto* b = static_cast<uint8_t*>(bits); for (LONG i = 0; i < r.right * r.bottom; ++i) { const uint8_t p[]{b[i * 4 + 2], b[i * 4 + 1], b[i * 4]}; fwrite(p, 1, 3, f); } fclose(f); }
        const bool focus = GetForegroundWindow() == before;
        PostMessageW(w, WM_CLOSE, 0, 0);
        Sleep(500);
        const bool closed = !g_camera && !IsWindow(w);
        printf("window=%d %ldx%ld without taking the focus=%d closing it turns it off=%d\n", seen, r.right, r.bottom, focus, closed);
        g_stop = true;
        loop.join();
        return !(seen && closed);
    }
    if (argc > 3 && !strcmp(argv[1], "--camera"))
    {   // decodes a file (each frame with its size in front) and saves the last one
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
        CameraDecoder decoder;
        std::vector<uint8_t> data, image;
        int in = 0, out = 0;
        const bool ok = decoder.open();
        if (FILE* f = ok ? fopen(argv[2], "rb") : nullptr)
        {
            for (uint32_t n; fread(&n, 4, 1, f) == 1;) { data.resize(n); if (fread(data.data(), 1, n, f) != n) break; ++in; out += decoder.push(data, image); }
            fclose(f);
        }
        printf("open=%d in=%d out=%d\n", ok, in, out);
        if (FILE* f = image.empty() ? nullptr : fopen(argv[3], "wb")) { fprintf(f, "P6 640 480 255\n"); for (size_t i = 0; i < image.size(); i += 4) { const uint8_t p[]{image[i + 2], image[i + 1], image[i]}; fwrite(p, 1, 3, f); } fclose(f); }
        return !(ok && in && out);
    }
    if (argc > 2 && !strcmp(argv[1], "--window"))
    {   // a test window: title and seconds
        const HWND w = CreateWindowExW(0, L"STATIC", argc > 3 ? L"Game test" : L"Steam test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 200, 200, 420, 260, nullptr, nullptr, nullptr, nullptr);
        if (argc > 3 && argv[3][0] == 'm') ShowWindow(w, SW_MINIMIZE);
        const auto end = Clock::now() + std::chrono::seconds(atoi(argv[2]));
        for (MSG m; Clock::now() < end; Sleep(5)) while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--front"))
    {   // brings another program's window to the front, covered or minimized
        const HWND game = FindWindowW(L"STATIC", L"Game test"), old = GetForegroundWindow();
        bool ok = false;
        for (int i = 0; game && i < 12 && !ok; ++i) { ok = Raise(game); Sleep(100); }
        ok = game && GetForegroundWindow() == game && !IsIconic(game);
        printf("  the game stays in front and with the focus  %s\n", ok ? "ok" : "BAD");
        if (old) Raise(old);
        return !ok;
    }
    if (argc > 1 && !strcmp(argv[1], "--game"))
    {   // Steam (and a game, if its number is given) on the GamePad screen; then everything as it was
        if (SteamWindow()) { ToggleSteam(); for (int i = 0; i < 20 && SteamWindow(); ++i) Sleep(500); }
        RECT there;
        if (!OwnArea(there)) { SetOwnScreen(true, {854, 480}); Sleep(1500); }
        const auto before = Monitors();
        std::thread play(PlayLoop);
        ToggleSteam();
        RECT own{}, r{};
        const auto place = [&](const char* what, HWND w) {
            OwnArea(own);
            const bool ok = w && GetWindowRect(w, &r) && r.left == own.left && r.top == own.top;
            printf("  %s: %ld,%ld %ldx%ld on the GamePad: %s\n", what, r.left, r.top, r.right - r.left, r.bottom - r.top, ok ? "SI" : "NO");
            return ok;
        };
        Sleep(7000);
        int bad = !place("steam", SteamWindow());
        printf("  the GamePad is the main one: %s\n", OwnIsPrimary() ? "SI" : "NO");
        bad += !OwnIsPrimary();
        const auto fit = [&](Size size) {
            SetOwnScreen(true, size);
            Sleep(4000);
            const bool ok = OwnArea(own) && own.right - own.left == size.w && OwnIsPrimary() && SteamWindow() && GetWindowRect(SteamWindow(), &r) && EqualRect(&r, &own);
            printf("  with steam open at %dx%d: %s\n", size.w, size.h, ok ? "ok" : "BAD");
            bad += !ok;
        };
        Size first{1280, 720};
        for (const auto& m : before) if (m.own) first = {int(m.w), int(m.h)};
        if (argc <= 3) { for (const Size size : kSizes) fit(size); fit(first); }
        if (argc > 3)
        {
            ShellExecuteA(nullptr, "open", "explorer.exe", (std::string("steam://rungameid/") + argv[2]).c_str(), nullptr, SW_SHOWNORMAL);
            wchar_t title[128]{};
            MultiByteToWideChar(CP_ACP, 0, argv[3], -1, title, 128);
            HWND w = nullptr;
            for (int i = 0; i < 60 && !w; ++i) { Sleep(500); w = FindWindowW(nullptr, title); }
            for (int i = 0; i < 4; ++i) { Sleep(2500); if (!place("game", w) && i == 3) ++bad; }
            if (w) PostMessageW(w, WM_CLOSE, 0, 0);
            for (int i = 0; i < 20 && IsWindow(w); ++i) Sleep(500);
            printf("  game closed: %s\n", IsWindow(w) ? "NO" : "SI");
        }
        ToggleSteam();
        for (int i = 0; i < 24 && g_playing; ++i) Sleep(500);
        printf("  steam closed: %s\n", SteamWindow() ? "NO" : "SI");
        bad += SteamWindow() != nullptr;
        Sleep(500);
        g_stop = true;
        play.join();
        const auto after = Monitors();
        bool same = before.size() == after.size();
        for (size_t i = 0; same && i < before.size(); ++i)
            same = before[i].name == after[i].name && before[i].at.x == after[i].at.x && before[i].at.y == after[i].at.y &&
                before[i].w == after[i].w && before[i].h == after[i].h && before[i].primary == after[i].primary && before[i].hz == after[i].hz;
        for (const auto& m : after) printf("  %ls: %ld,%ld %ldx%ld %lu Hz%s\n", m.name.c_str(), m.at.x, m.at.y, m.w, m.h, m.hz, m.primary ? " main" : "");
        printf("  monitors as before: %s\nfailures: %d\n", same ? "SI" : "NO", bad + !same);
        return bad + !same;
    }

    if (const char* home = std::getenv("PADGHOST_HOME")) g_home = *home != '0';
    LoadSettings();
    SetConsoleCtrlHandler([](DWORD) -> BOOL { g_stop = true; Sleep(500); return TRUE; }, TRUE);
    barista_session* session = nullptr;
    if (barista_open(BARISTA_ABI_VERSION, nullptr, &session) != BARISTA_OK) { puts("FAILED: the session can't be opened"); return 1; }
    std::thread video(VideoLoop, session), audio(AudioLoop, session), own(OwnScreenLoop, session), play(PlayLoop), health(HealthLoop), camera(CameraLoop), webcam_out(Webcam::loop), icons(IconKeeper::loop);
    Controls controls(session);
    auto last = Clock::now(), report = last + 5s;
    uint64_t shown = 0;
    // If the main program disappears, its pipe closes and this one exits too.
    std::thread parent([] { char c; while (fread(&c, 1, 1, stdin) == 1) {} g_stop = true; });
    parent.detach();
    while (!g_stop)
    {
        Sleep(4);
        const auto now = Clock::now();
        controls.step(std::min(0.05, std::chrono::duration<double>(now - last).count()));
        last = now;
        if (now >= report)
        {
            barista_stats s{};
            barista_get_stats(session, &s);
            const uint64_t frames = g_frames;
            printf("connected=%u captured=%.0f/s sent=%llu replaced=%llu audio_lost=%llu controls=%llu capture_max=%.1fms slow=%d\n", s.connected,
                   (frames - shown) / 5.0, s.frames_sent, s.frames_replaced, s.audio_frames_dropped, s.input_reports,
                   g_grab_us.exchange(0) / 1000.0, g_slow.exchange(0));
            fflush(stdout);
            shown = frames;
            report = now + 5s;
        }
    }
    controls.release();
    video.join();
    play.join();
    own.join();
    health.join();
    camera.join();
    webcam_out.join();
    icons.join();
    audio.join();
    barista_close(session);
    return 0;
}
