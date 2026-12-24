// Desktop icons: Windows rearranges them when a screen appears or goes away. We note them before and put them back after.
#pragma once
#include <exdisp.h>
#include <shlobj.h>
#include <shlwapi.h>

class DesktopIcons
{
public:
    struct Icon { std::wstring name; POINT at; };
    static ComPtr<IFolderView2> view()
    {
        ComPtr<IShellWindows> windows;
        ComPtr<IDispatch> found;
        ComPtr<IServiceProvider> services;
        ComPtr<IShellBrowser> browser;
        ComPtr<IShellView> shell;
        ComPtr<IFolderView2> out;
        VARIANT where{}, none{};
        where.vt = VT_I4;
        where.lVal = CSIDL_DESKTOP;
        long w = 0;
        if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&windows))) ||
            windows->FindWindowSW(&where, &none, SWC_DESKTOP, &w, SWFO_NEEDDISPATCH, &found) != S_OK || FAILED(found.As(&services)) ||
            FAILED(services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || FAILED(browser->QueryActiveShellView(&shell))) return nullptr;
        shell.As(&out);
        return out;
    }
    static std::vector<Icon> read()
    {
        std::vector<Icon> out;
        each([&](IFolderView2*, PCUITEMID_CHILD, const std::wstring& name, POINT at) { out.push_back({name, at}); });
        return out;
    }
    // Returns how many had to be moved. The ones that are gone, or are new, are left alone.
    // "loose": being in their cell is enough. With another main monitor, Windows shifts the whole grid a little.
    static int write(const std::vector<Icon>& icons, bool loose)
    {
        int moved = 0;
        POINT cell{};
        if (loose) if (const auto v = view()) v->GetSpacing(&cell);
        const LONG dx = cell.x * 6 / 10, dy = cell.y * 6 / 10;
        for (int turn = 0; turn < 2; ++turn) // the second pass is for icons whose place was taken by another one
            each([&](IFolderView2* v, PCUITEMID_CHILD id, const std::wstring& name, POINT at)
            {
                for (const auto& i : icons)
                    if (i.name == name && (labs(i.at.x - at.x) > dx || labs(i.at.y - at.y) > dy))
                    {
                        POINT to = i.at;
                        if (SUCCEEDED(v->SelectAndPositionItems(1, &id, &to, SVSI_POSITIONITEM))) moved += turn == 0;
                        break;
                    }
            });
        return moved;
    }
    static bool automatic() { const auto v = view(); return !v || v->GetAutoArrange() == S_OK; }
private:
    template<class F> static void each(F act)
    {
        const auto v = view();
        ComPtr<IShellFolder> folder;
        int count = 0;
        if (!v || FAILED(v->GetFolder(IID_PPV_ARGS(&folder))) || FAILED(v->ItemCount(SVGIO_ALLVIEW, &count))) return;
        for (int i = 0; i < count; ++i)
        {
            PITEMID_CHILD id = nullptr;
            POINT at{};
            STRRET text{};
            PWSTR name = nullptr;
            if (FAILED(v->Item(i, &id))) continue;
            if (SUCCEEDED(v->GetItemPosition(id, &at)) && SUCCEEDED(folder->GetDisplayNameOf(id, SHGDN_FORPARSING, &text)) && SUCCEEDED(StrRetToStrW(&text, id, &name))) { act(v.Get(), id, name, at); CoTaskMemFree(name); }
            CoTaskMemFree(id);
        }
    }
};

// While playing, the GamePad screen becomes the main one and Windows squeezes all the icons into it; when it goes away, it drops them
// wherever it can. before() notes them right before each change and restore() returns each one to its monitor.
// Kept in a file in the data folder while pending, in case the app closes halfway.
class IconKeeper
{
public:
    static void before()
    {
        std::lock_guard lock(s_lock);
        if (!s_pending && load()) {} // last time it closed halfway: what was noted then is what counts
        else if (!s_pending)
        {
            s_strays = false;
            const Com com;
            if (DesktopIcons::automatic()) return; // Windows sorts them
            const auto monitors = Monitors();
            const auto old = std::move(s_places);
            s_places.clear();
            for (const auto& i : DesktopIcons::read())
            {
                const Monitor* m = find(monitors, i.at);
                if (m && !m->own) { s_places.push_back({i.name, m->name, {i.at.x + left(monitors) - m->at.x, i.at.y + top(monitors) - m->at.y}}); continue; }
                for (const auto& p : old) if (p.icon == i.name) { s_places.push_back(p); break; } // on the GamePad screen: use its last place on the PC
            }
            if (s_places.empty()) return;
            save();
        }
        s_pending = true;
        s_changed = Clock::now();
    }
    // Windows takes a moment to rearrange them, so we insist until there is nothing left to move.
    static void restore(bool leaving)
    {
        std::lock_guard lock(s_lock);
        const auto age = Clock::now() - s_changed;
        const bool playing = OwnIsPrimary(); // not finished until playing ends: the last change is still to come
        if (!s_pending || playing && age > 8s || age < (leaving ? 700ms : 1000ms)) return;
        const Com com;
        const int moved = put(s_strays, playing);
        if (moved) { printf("icons: %d put back in place\n", moved); fflush(stdout); }
        s_calm = moved ? 0 : s_calm + 1;
        if (!playing && (s_calm >= 3 && age > (leaving ? 1500ms : 4000ms) || age > 10s)) { s_pending = false; s_calm = 0; DeleteFileW(File); }
    }
    static bool pending() { std::lock_guard lock(s_lock); return s_pending; }
    static void loop()
    {
        {   // last time it closed halfway
            std::lock_guard lock(s_lock);
            if (!s_pending && load()) { s_pending = true; s_changed = Clock::now(); }
        }
        while (!g_stop) { restore(false); Sleep(500); }
    }
    // On exit, with the screens already back in place.
    static void finish() { for (int i = 0; i < 14 && pending(); ++i) { Sleep(250); restore(true); } }
private:
    struct Place { std::wstring icon, monitor; POINT at; };
    struct Com { HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); ~Com() { if (SUCCEEDED(hr)) CoUninitialize(); } };
    static constexpr wchar_t File[] = L"iconos.txt";
    static LONG left(const std::vector<Monitor>& list) { LONG v = LONG_MAX; for (const auto& m : list) v = std::min(v, m.at.x); return v; }
    static LONG top(const std::vector<Monitor>& list) { LONG v = LONG_MAX; for (const auto& m : list) v = std::min(v, m.at.y); return v; }
    static const Monitor* find(const std::vector<Monitor>& list, POINT at)
    {
        at.x += left(list) + 16; // the centre of a small icon
        at.y += top(list) + 16;
        for (const auto& m : list) if (at.x >= m.at.x && at.y >= m.at.y && at.x < m.at.x + m.w && at.y < m.at.y + m.h) return &m;
        return nullptr;
    }
    static int put(bool strays, bool loose)
    {
        const auto monitors = Monitors();
        std::map<std::wstring, std::wstring> where;
        if (strays) for (const auto& i : DesktopIcons::read()) if (const auto* m = find(monitors, i.at)) where[i.name] = m->name;
        std::vector<DesktopIcons::Icon> icons;
        for (const auto& p : s_places)
            for (const auto& m : monitors)
                if (m.name == p.monitor && !(strays && where[p.icon] == p.monitor)) icons.push_back({p.icon, {p.at.x + m.at.x - left(monitors), p.at.y + m.at.y - top(monitors)}});
        return DesktopIcons::write(icons, loose);
    }
    static void save()
    {
        FILE* f = _wfopen(File, L"w, ccs=UTF-8");
        if (!f) return;
        for (const auto& p : s_places) fwprintf(f, L"%ld %ld %ls %ls\n", p.at.x, p.at.y, p.monitor.c_str(), p.icon.c_str());
        fclose(f);
    }
    static bool load()
    {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        FILETIME now{};
        if (!GetFileAttributesExW(File, GetFileExInfoStandard, &info)) return false;
        GetSystemTimeAsFileTime(&now);
        const auto ticks = [](const FILETIME& t) { return ULONGLONG(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
        s_strays = ticks(now) - ticks(info.ftLastWriteTime) > 36000000000ull * 12; // from long ago: only the ones still on another monitor
        s_places.clear();
        FILE* f = _wfopen(File, L"r, ccs=UTF-8");
        if (!f) return false;
        wchar_t line[1200], monitor[64];
        for (int n = 0; fgetws(line, 1200, f);)
        {
            Place p;
            if (swscanf(line, L"%ld %ld %63ls %n", &p.at.x, &p.at.y, monitor, &n) != 3) continue;
            p.monitor = monitor;
            p.icon = line + n;
            while (!p.icon.empty() && p.icon.back() == L'\n') p.icon.pop_back();
            s_places.push_back(p);
        }
        fclose(f);
        return !s_places.empty();
    }
    static inline std::mutex s_lock;
    static inline std::vector<Place> s_places;
    static inline bool s_pending = false, s_strays = false;
    static inline int s_calm = 0;
    static inline Clock::time_point s_changed;
};
