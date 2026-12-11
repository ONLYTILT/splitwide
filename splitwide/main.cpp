// splitwide
//
// Shows two virtual monitors of Virtual Display Driver (hwid MTT1337) side by side (or one above
// the other on a portrait monitor) on a physical monitor (any; first run picks an ultrawide) using
// a topmost fullscreen window there. The physical monitor stays part of the desktop (Windows 11
// Pro can't remove it), so the cursor is clipped away from it and stray windows that land on it
// are moved back.
//
//   splitwide.exe            tray app (default). Click icon = toggle split mode.
//   splitwide.exe --stats    tray app + FPS stats in the log
//   splitwide.exe --layout   only apply split layout   (virtual monitors in place of the target)
//   splitwide.exe --restore  only apply normal layout  (Mi primary, virtual detached)
//   splitwide.exe --list     list monitors
//   splitwide.exe --setup    installer step (admin): create config.ini (auto-detects the monitor
//                            on first run), write vdd_settings.xml, restart the VDD devices
//   splitwide.exe --mode \\.\DISPLAYn WxH rotDeg X,Y
//
//   Ctrl+Alt+Shift+S  toggle split mode       Ctrl+Alt+Shift+Q  quit
//   Log: %LOCALAPPDATA%\Splitwide\log.txt

#include <windows.h>
#include <unknwn.h>
#include <shellapi.h>
#include <setupapi.h>
#include <dwmapi.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

static const wchar_t* kSourceDesc = L"Virtual Display Driver";

static bool g_stats = false;
static FILE* g_log = nullptr;
static void Log(const char* fmt, ...);
static std::string Narrow(const std::wstring& w);

// ---------------------------------------------------------------- config.ini (next to the exe)

// A physical monitor that can be split (see DetectTarget / TargetFromMon with the monitor code).
struct Detected {
    std::wstring hwid;     // id matched against the monitor interface path, e.g. XMI3446
    std::wstring adapter;  // GPU it is connected to
    int w = 0, h = 0, hz = 0;
};
static bool DetectTarget(Detected& out);

// A landscape monitor is split into left + right, a portrait one into top + bottom.
// Preset value = size of the first (left/top) part along the split axis.
static bool PresetOk(int total, int first) {
    int second = total - first;
    return first >= 320 && second >= 320 && first % 8 == 0 && second % 8 == 0;
}

// 16:9 part + rest, 2/3 + 1/3, halves, rest + 16:9 part (duplicates/invalid dropped)
static std::vector<int> DefaultPresets(int w, int h) {
    bool vertical = h > w;
    int total = vertical ? h : w;
    int wide = (vertical ? w * 9 / 16 : h * 16 / 9) / 8 * 8;  // part with a 16:9 aspect ratio
    std::vector<int> out;
    for (int v : {wide, total * 2 / 3 / 8 * 8, total / 2 / 8 * 8, total - wide})
        if (PresetOk(total, v) && std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
    return out;
}

static std::wstring PresetName(int total, int first) {
    return std::to_wstring(first) + L" + " + std::to_wstring(total - first);
}

static std::wstring DefaultConfigText(const Detected& d) {
    int total = d.h > d.w ? d.h : d.w;
    std::vector<int> presets = DefaultPresets(d.w, d.h);
    std::wstring s =
        L"; Splitwide. После правки: меню в трее -> «Перечитать config.ini».\r\n"
        L"; Монитор выбирается в меню трея; удалите этот файл, чтобы он определился заново.\r\n"
        L"\r\n"
        L"[general]\r\n"
        L"; часть Hardware ID виртуальных мониторов (Virtual Display Driver) и физического монитора\r\n"
        L"source_hwid=MTT1337\r\n"
        L"target_hwid=" + d.hwid + L"\r\n"
        L"; разрешение физического монитора (с учётом поворота)\r\n"
        L"target_width=" + std::to_wstring(d.w) + L"\r\n"
        L"height=" + std::to_wstring(d.h) + L"\r\n"
        L"; частота виртуальных мониторов (пишется в vdd_settings.xml)\r\n"
        L"refresh=" + std::to_wstring(d.hz) + L"\r\n"
        L"vdd_settings=C:\\VirtualDisplayDriver\\vdd_settings.xml\r\n"
        L"; активный пресет (имя из [presets]); меняется из меню трея\r\n"
        L"preset=" + (presets.empty() ? L"" : PresetName(total, presets[0])) + L"\r\n"
        L"\r\n"
        L"[presets]\r\n"
        L"; Горизонтальный монитор делится на левый + правый, вертикальный - на верхний + нижний.\r\n"
        L"; имя = размер ПЕРВОГО (левого/верхнего) монитора; второй = остаток. Первый - основной.\r\n"
        L"; Размеры должны делиться на 8 и быть не меньше 320.\r\n";
    for (int v : presets) s += PresetName(total, v) + L"=" + std::to_wstring(v) + L"\r\n";
    return s;
}

// UTF-16LE so the *PrivateProfile* APIs keep Cyrillic intact
static bool WriteConfigFile(const std::wstring& path, const std::wstring& text, bool overwrite) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, overwrite ? CREATE_ALWAYS : CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n;
    WORD bom = 0xFEFF;
    BOOL ok = WriteFile(f, &bom, 2, &n, nullptr) &&
              WriteFile(f, text.c_str(), DWORD(text.size() * sizeof(wchar_t)), &n, nullptr);
    CloseHandle(f);
    return ok;
}

struct Config {
    std::wstring path;
    std::wstring sourceHwid = L"MTT1337", targetHwid = L"XMI3446";
    int targetW = 3440, height = 1440, refresh = 144;
    std::wstring vddSettings = L"C:\\VirtualDisplayDriver\\vdd_settings.xml";
    std::wstring preset;
    std::vector<std::pair<std::wstring, int>> presets;  // name -> first part size

    bool Vertical() const { return height > targetW; }
    int Total() const { return Vertical() ? height : targetW; }
    int First() const {
        for (auto& p : presets)
            if (p.first == preset) return p.second;
        return presets.empty() ? Total() / 2 : presets[0].second;
    }
    int Second() const { return Total() - First(); }
    // desktop size of a virtual monitor whose size along the split axis is `part`
    SIZE PartSize(int part) const { return Vertical() ? SIZE{targetW, part} : SIZE{part, height}; }
} g_cfg;

static std::wstring Trim(std::wstring s) {
    auto b = s.find_first_not_of(L" \t"), e = s.find_last_not_of(L" \t");
    return b == std::wstring::npos ? L"" : s.substr(b, e - b + 1);
}

// %LOCALAPPDATA%\Splitwide: config.ini and the log (the exe itself lives in Program Files)
static std::wstring DataDir() {
    wchar_t dir[MAX_PATH] = L".";
    GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
    std::wstring d = std::wstring(dir) + L"\\Splitwide";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

static void LoadConfig() {
    Config c;
    c.path = DataDir() + L"\\config.ini";
    const wchar_t* path = c.path.c_str();
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        Detected d;
        g_cfg = c;  // DetectTarget needs sourceHwid to skip the virtual monitors
        if (DetectTarget(d)) {
            Log("detected monitor %s %dx%d@%d on %s", Narrow(d.hwid).c_str(), d.w, d.h, d.hz, Narrow(d.adapter).c_str());
            WriteConfigFile(c.path, DefaultConfigText(d), false);
        } else {
            Log("no physical monitor found, config.ini not created");
            c.targetHwid.clear();
        }
    }
    auto str = [&](const wchar_t* key, const std::wstring& def) {
        wchar_t b[1024];
        GetPrivateProfileStringW(L"general", key, def.c_str(), b, 1024, path);
        return Trim(b);
    };
    auto num = [&](const wchar_t* key, int def) { return int(GetPrivateProfileIntW(L"general", key, def, path)); };
    c.sourceHwid = str(L"source_hwid", c.sourceHwid);
    c.targetHwid = str(L"target_hwid", c.targetHwid);
    c.targetW = num(L"target_width", c.targetW);
    c.height = num(L"height", c.height);
    c.refresh = num(L"refresh", c.refresh);
    c.vddSettings = str(L"vdd_settings", c.vddSettings);
    c.preset = str(L"preset", L"");

    std::vector<wchar_t> sec(32768);
    GetPrivateProfileSectionW(L"presets", sec.data(), DWORD(sec.size()), path);
    for (const wchar_t* p = sec.data(); *p; p += wcslen(p) + 1) {
        std::wstring line = Trim(p);
        auto eq = line.find(L'=');
        if (line.empty() || line[0] == L';' || eq == std::wstring::npos) continue;
        std::wstring name = Trim(line.substr(0, eq));
        int v = _wtoi(line.c_str() + eq + 1);
        if (!PresetOk(c.Total(), v)) {
            Log("preset '%s' skipped: sizes %d + %d must be >= 320 and divisible by 8", Narrow(name).c_str(), v,
                c.Total() - v);
            continue;
        }
        c.presets.push_back({name, v});
    }
    if (c.presets.empty()) {
        int half = c.Total() / 2 / 8 * 8;
        c.presets.push_back({PresetName(c.Total(), half), half});
    }
    bool found = false;
    for (auto& p : c.presets) found |= p.first == c.preset;
    if (!found) c.preset = c.presets[0].first;
    g_cfg = c;
    Log("config: %s, %s, preset '%s' = %d + %d", Narrow(c.path).c_str(), c.Vertical() ? "top+bottom" : "left+right",
        Narrow(c.preset).c_str(), c.First(), c.Second());
}

static void SavePreset() {
    WritePrivateProfileStringW(L"general", L"preset", g_cfg.preset.c_str(), g_cfg.path.c_str());
}

// ---------------------------------------------------------------- vdd_settings.xml + driver restart

static bool ReadAll(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    GetFileSizeEx(f, &size);
    out.resize(size_t(size.QuadPart));
    DWORD n = 0;
    BOOL ok = ReadFile(f, out.data(), DWORD(out.size()), &n, nullptr);
    CloseHandle(f);
    return ok && n == out.size();
}

static bool WriteAll(const std::wstring& path, const std::string& data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = WriteFile(f, data.data(), DWORD(data.size()), &n, nullptr);
    CloseHandle(f);
    return ok && n == data.size();
}

static std::string XmlEscape(const std::string& s) {
    std::string o;
    for (char ch : s) {
        if (ch == '&') o += "&amp;";
        else if (ch == '<') o += "&lt;";
        else if (ch == '>') o += "&gt;";
        else o += ch;
    }
    return o;
}

// The complete vdd_settings.xml for the current config: one monitor per VDD instance (two monitors
// in one instance freeze, VDD bugs #140/#319), rendered on `gpu`, every mode the presets need, and
// a single global refresh rate (VDD multiplies every resolution by every <g_refresh_rate>; its mode
// buffer is small and silently drops modes when it overflows).
static std::string VddSettingsXml(const std::wstring& gpu) {
    std::set<std::pair<int, int>> modes;
    for (auto& p : g_cfg.presets)
        for (int part : {p.second, g_cfg.Total() - p.second}) {
            SIZE s = g_cfg.PartSize(part);
            modes.insert({s.cx, s.cy});
        }
    std::string x = "<?xml version='1.0' encoding='utf-8'?>\n<vdd_settings>\n"
                    "    <monitors>\n        <count>1</count>\n    </monitors>\n";
    if (!gpu.empty()) x += "    <gpu>\n        <friendlyname>" + XmlEscape(Narrow(gpu)) + "</friendlyname>\n    </gpu>\n";
    x += "    <global>\n        <g_refresh_rate>" + std::to_string(g_cfg.refresh) + "</g_refresh_rate>\n    </global>\n";
    x += "    <resolutions>\n";
    for (auto& [w, h] : modes) {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "        <resolution>\n            <width>%d</width>\n            <height>%d</height>\n"
                 "            <refresh_rate>%d</refresh_rate>\n        </resolution>\n",
                 w, h, g_cfg.refresh);
        x += buf;
    }
    x += "    </resolutions>\n";
    x += "    <options>\n"
         "        <CustomEdid>false</CustomEdid>\n        <PreventSpoof>false</PreventSpoof>\n"
         "        <EdidCeaOverride>false</EdidCeaOverride>\n        <HardwareCursor>true</HardwareCursor>\n"
         "        <SDR10bit>false</SDR10bit>\n        <HDRPlus>false</HDRPlus>\n"
         "        <logging>false</logging>\n        <debuglogging>false</debuglogging>\n"
         "    </options>\n</vdd_settings>\n";
    return x;
}

static std::wstring TargetAdapter();  // GPU of the configured monitor (monitor code below)

// Makes vdd_settings.xml match the current config. Needs admin to write. Returns:
//  1 = file changed (driver restart needed), 0 = already fine, -1 = error
static int EnsureVddModes() {
    std::string want = VddSettingsXml(TargetAdapter()), have;
    if (ReadAll(g_cfg.vddSettings, have) && have == want) return 0;
    std::wstring dir = g_cfg.vddSettings.substr(0, g_cfg.vddSettings.find_last_of(L"\\/"));
    CreateDirectoryW(dir.c_str(), nullptr);
    if (!WriteAll(g_cfg.vddSettings, want)) {
        Log("cannot write %s (admin rights needed)", Narrow(g_cfg.vddSettings).c_str());
        return -1;
    }
    Log("vdd_settings.xml updated");
    return 1;
}

// Disables ALL Root\MttVDD instances, then enables them again. Restarting them one by one is not
// enough: both instances share one WUDFHost process, so the driver DLL stays loaded and never
// re-reads vdd_settings.xml. Needs admin.
static int RestartVdd() {
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"ROOT", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return 0;
    std::vector<SP_DEVINFO_DATA> devs;
    SP_DEVINFO_DATA d{sizeof(d)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i, d = {sizeof(d)}) {
        wchar_t ids[2048]{};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, nullptr, reinterpret_cast<PBYTE>(ids),
                                               sizeof(ids) - 4, nullptr))
            continue;
        bool match = false;
        for (const wchar_t* p = ids; *p; p += wcslen(p) + 1) match |= !_wcsicmp(p, L"Root\\MttVDD");
        if (match) devs.push_back(d);
    }
    auto change = [&](SP_DEVINFO_DATA& dev, DWORD state) {
        SP_PROPCHANGE_PARAMS pc{};
        pc.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        pc.StateChange = state;
        pc.Scope = DICS_FLAG_CONFIGSPECIFIC;
        bool ok = SetupDiSetClassInstallParamsW(set, &dev, &pc.ClassInstallHeader, sizeof(pc)) &&
                  SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev);
        if (!ok) Log("VDD %s failed: %lu", state == DICS_DISABLE ? "disable" : "enable", GetLastError());
        return ok;
    };
    int n = 0;
    for (auto& dev : devs) change(dev, DICS_DISABLE);
    Sleep(1000);  // let WUDFHost unload the driver
    for (auto& dev : devs) n += change(dev, DICS_ENABLE) ? 1 : 0;
    SetupDiDestroyDeviceInfoList(set);
    Log("VDD devices restarted: %d", n);
    return n;
}

static void Log(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    if (g_log) {
        fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fflush(g_log);
    }
    fprintf(stderr, "%s\n", buf);
    fflush(stderr);
}

static std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// ---------------------------------------------------------------- monitors

struct Mon {
    std::wstring gdi;   // \\.\DISPLAYn
    std::wstring hwid;  // monitor device interface path
    std::wstring desc;  // adapter description
    bool attached = false, primary = false;
    DWORD orient = DMDO_DEFAULT;
    RECT rc{};
    DWORD hz = 0;
    HMONITOR h = nullptr;
};

static int W(const RECT& r) { return r.right - r.left; }
static int H(const RECT& r) { return r.bottom - r.top; }

static bool Contains(const std::wstring& hay, const wchar_t* needle) {
    std::wstring a = hay, b = needle;
    std::transform(a.begin(), a.end(), a.begin(), ::towupper);
    std::transform(b.begin(), b.end(), b.begin(), ::towupper);
    return a.find(b) != std::wstring::npos;
}

static int GdiIndex(const std::wstring& gdi) {
    size_t p = gdi.find_last_not_of(L"0123456789");
    return p == std::wstring::npos || p + 1 >= gdi.size() ? 0 : _wtoi(gdi.c_str() + p + 1);
}

static std::vector<Mon> ListMonitors() {
    std::vector<Mon> out;
    DISPLAY_DEVICEW ad{sizeof(ad)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &ad, 0); ++i, ad = {sizeof(ad)}) {
        Mon m;
        m.gdi = ad.DeviceName;
        m.desc = ad.DeviceString;
        m.attached = (ad.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        m.primary = (ad.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        DISPLAY_DEVICEW md{sizeof(md)};
        if (EnumDisplayDevicesW(ad.DeviceName, 0, &md, EDD_GET_DEVICE_INTERFACE_NAME)) m.hwid = md.DeviceID;
        if (m.hwid.empty() && !m.attached) continue;  // unused output without monitor
        if (m.attached) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(ad.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                m.rc = {dm.dmPosition.x, dm.dmPosition.y, dm.dmPosition.x + LONG(dm.dmPelsWidth),
                        dm.dmPosition.y + LONG(dm.dmPelsHeight)};
                m.hz = dm.dmDisplayFrequency;
                m.orient = dm.dmDisplayOrientation;
                POINT c{(m.rc.left + m.rc.right) / 2, (m.rc.top + m.rc.bottom) / 2};
                m.h = MonitorFromPoint(c, MONITOR_DEFAULTTONULL);
            }
        }
        out.push_back(m);
    }
    return out;
}

static bool IsSource(const Mon& m) {
    return Contains(m.hwid, g_cfg.sourceHwid.c_str()) || Contains(m.desc, kSourceDesc);
}
static bool IsTarget(const Mon& m) {
    return !g_cfg.targetHwid.empty() && Contains(m.hwid, g_cfg.targetHwid.c_str());
}

static DWORD BestHz(const std::wstring& gdi, int w, int h);

// "\\?\DISPLAY#XMI3446#5&...&UID4355#{guid}" -> "XMI3446" (withInstance: "XMI3446#5&...&UID4355")
static std::wstring MonitorId(const std::wstring& iface, bool withInstance) {
    std::wstring u = iface;
    std::transform(u.begin(), u.end(), u.begin(), ::towupper);
    size_t a = u.find(L"DISPLAY#");
    if (a == std::wstring::npos) return {};
    a += 8;
    size_t b = u.find(L'#', a);
    if (withInstance && b != std::wstring::npos) b = u.find(L'#', b + 1);
    return iface.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a);
}

static bool IsPhysical(const Mon& m) { return m.attached && !m.hwid.empty() && !IsSource(m); }

// Everything needed to configure `m` as the split target. Two monitors of the same model get
// the instance part in their id so they can be told apart.
static Detected TargetFromMon(const Mon& m, const std::vector<Mon>& all) {
    std::wstring id = MonitorId(m.hwid, false);
    int same = 0;
    for (auto& o : all) same += IsPhysical(o) && MonitorId(o.hwid, false) == id;
    if (same > 1) id = MonitorId(m.hwid, true);
    int w = W(m.rc), h = H(m.rc);
    DWORD hz = BestHz(m.gdi, w, h);
    return {id, m.desc, w, h, int(hz ? hz : m.hz ? m.hz : 60)};
}

// Physical monitors that can be split (attached, not virtual, large enough for two parts).
static std::vector<const Mon*> SplittableMonitors(const std::vector<Mon>& mons) {
    std::vector<const Mon*> out;
    for (auto& m : mons)
        if (IsPhysical(m) && !MonitorId(m.hwid, false).empty() && std::max(W(m.rc), H(m.rc)) >= 640) out.push_back(&m);
    return out;
}

// First run: the widest ultrawide (aspect >= 21:10) if there is one, otherwise the primary
// monitor, otherwise any.
static bool DetectTarget(Detected& out) {
    auto mons = ListMonitors();
    auto cand = SplittableMonitors(mons);
    const Mon* best = nullptr;
    for (auto m : cand) {
        int w = W(m->rc), h = H(m->rc);
        if (w * 10 >= h * 21 && (!best || w > W(best->rc))) best = m;
    }
    for (auto m : cand)
        if (!best && m->primary) best = m;
    if (!best && !cand.empty()) best = cand[0];
    if (!best) return false;
    out = TargetFromMon(*best, mons);
    return true;
}

static std::wstring TargetAdapter() {
    for (auto& m : ListMonitors())
        if (IsTarget(m)) return m.desc;
    return {};
}

static DWORD BestHz(const std::wstring& gdi, int w, int h) {
    DWORD best = 0;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(gdi.c_str(), i, &dm); ++i)
        if (int(dm.dmPelsWidth) == w && int(dm.dmPelsHeight) == h) best = std::max(best, dm.dmDisplayFrequency);
    return best;
}

// orientation: -1 = keep current, otherwise DMDO_*. w/h are the desktop (rotated) size.
static LONG SetMode(const std::wstring& gdi, int w, int h, int x, int y, bool primary, int orientation = -1) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(gdi.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        EnumDisplaySettingsW(gdi.c_str(), ENUM_REGISTRY_SETTINGS, &dm);
    dm.dmSize = sizeof(dm);
    if (orientation >= 0) dm.dmDisplayOrientation = orientation;
    bool rotated = dm.dmDisplayOrientation == DMDO_90 || dm.dmDisplayOrientation == DMDO_270;
    dm.dmPelsWidth = w;
    dm.dmPelsHeight = h;
    dm.dmPosition = {x, y};
    DWORD hz = rotated ? BestHz(gdi, h, w) : BestHz(gdi, w, h);
    if (hz) dm.dmDisplayFrequency = hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION | DM_DISPLAYORIENTATION | (hz ? DM_DISPLAYFREQUENCY : 0);
    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (primary ? CDS_SET_PRIMARY : 0);
    LONG r = ChangeDisplaySettingsExW(gdi.c_str(), &dm, nullptr, flags, nullptr);
    Log("  %s -> %dx%d@%lu rot%lu at (%d,%d)%s : %ld", Narrow(gdi).c_str(), w, h, dm.dmDisplayFrequency,
        dm.dmDisplayOrientation * 90, x, y, primary ? " primary" : "", r);
    return r;
}

// Applies a mode right away (not staged), optionally saving it to the registry. Unlike staging
// with CDS_NORESET this reliably keeps the rotation of portrait monitors.
static LONG SetModeNow(const std::wstring& gdi, int w, int h, int x, int y, DWORD orientation, bool save) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    EnumDisplaySettingsW(gdi.c_str(), ENUM_CURRENT_SETTINGS, &dm);
    dm.dmPelsWidth = w;
    dm.dmPelsHeight = h;
    dm.dmPosition = {x, y};
    dm.dmDisplayOrientation = orientation;
    bool rotated = orientation == DMDO_90 || orientation == DMDO_270;
    DWORD hz = rotated ? BestHz(gdi, h, w) : BestHz(gdi, w, h);
    if (hz) dm.dmDisplayFrequency = hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION | DM_DISPLAYORIENTATION | (hz ? DM_DISPLAYFREQUENCY : 0);
    LONG r = ChangeDisplaySettingsExW(gdi.c_str(), &dm, nullptr, save ? CDS_UPDATEREGISTRY : 0, nullptr);
    Log("  %s -> %dx%d rot%lu at (%d,%d) now%s : %ld", Narrow(gdi).c_str(), w, h, orientation * 90, x, y,
        save ? " + registry" : "", r);
    return r;
}


// ---- the normal (unsplit) layout of the physical monitors, remembered in HKCU so that both the
// split and the normal layout can be applied in absolute coordinates whatever state Windows is in
// (after a VDD restart it re-adds the virtual monitors at arbitrary spots).

struct SavedMon {
    std::wstring path;  // monitor interface path
    int x = 0, y = 0, w = 0, h = 0;
    DWORD orient = DMDO_DEFAULT;
    bool primary = false;
};

static void SaveNormalLayout(const std::vector<Mon>& mons) {
    std::wstring s;
    for (auto& m : mons) {
        if (!IsPhysical(m)) continue;
        s += m.hwid + L"\t" + std::to_wstring(m.rc.left) + L"\t" + std::to_wstring(m.rc.top) + L"\t" +
             std::to_wstring(W(m.rc)) + L"\t" + std::to_wstring(H(m.rc)) + L"\t" + std::to_wstring(m.orient) + L"\t" +
             (m.primary ? L"1" : L"0") + L"\n";
    }
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"NormalLayout", REG_SZ, s.c_str(),
                    DWORD((s.size() + 1) * sizeof(wchar_t)));
}

static std::vector<SavedMon> LoadNormalLayout() {
    std::vector<SavedMon> out;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"NormalLayout", RRF_RT_REG_SZ, nullptr, nullptr,
                     &size) != ERROR_SUCCESS)
        return out;
    std::wstring s(size / sizeof(wchar_t), L'\0');
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"NormalLayout", RRF_RT_REG_SZ, nullptr, s.data(), &size);
    s.resize(wcslen(s.c_str()));
    size_t pos = 0;
    while (pos < s.size()) {
        size_t nl = s.find(L'\n', pos);
        std::wstring line = s.substr(pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos);
        pos = nl == std::wstring::npos ? s.size() : nl + 1;
        std::vector<std::wstring> f;
        for (size_t a = 0;;) {
            size_t t = line.find(L'\t', a);
            f.push_back(line.substr(a, t == std::wstring::npos ? std::wstring::npos : t - a));
            if (t == std::wstring::npos) break;
            a = t + 1;
        }
        if (f.size() != 7) continue;
        out.push_back({f[0], _wtoi(f[1].c_str()), _wtoi(f[2].c_str()), _wtoi(f[3].c_str()), _wtoi(f[4].c_str()),
                       DWORD(_wtoi(f[5].c_str())), f[6] == L"1"});
    }
    return out;
}

// Saves the live layout to Windows' display database (what Windows restores at boot/logon).
static bool PersistLayout() {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return false;
    LONG r = SetDisplayConfig(np, paths.data(), nm, modes.data(),
                              SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES);
    Log("layout saved to the display database: %ld", r);
    return r == ERROR_SUCCESS;
}

static const SavedMon* FindSaved(const std::vector<SavedMon>& layout, const Mon& m) {
    for (auto& s : layout)
        if (!_wcsicmp(s.path.c_str(), m.hwid.c_str())) return &s;
    return nullptr;
}

// Windows may bring back stale settings for the other monitors at boot (e.g. a portrait monitor
// as landscape). Counts the other physical monitors that differ from the remembered normal layout.
static int OthersChanged() {
    auto layout = LoadNormalLayout();
    int changed = 0;
    for (auto& m : ListMonitors()) {
        if (!IsPhysical(m) || IsTarget(m)) continue;
        const SavedMon* s = FindSaved(layout, m);
        if (!s) continue;
        if (m.rc.left == s->x && m.rc.top == s->y && W(m.rc) == s->w && H(m.rc) == s->h && m.orient == s->orient)
            continue;
        Log("  %s is %dx%d rot%lu at (%ld,%ld), remembered %dx%d rot%lu at (%d,%d)", Narrow(m.gdi).c_str(), W(m.rc),
            H(m.rc), m.orient * 90, m.rc.left, m.rc.top, s->w, s->h, s->orient * 90, s->x, s->y);
        ++changed;
    }
    return changed;
}

// ---- layout through the CCD API (QueryDisplayConfig / SetDisplayConfig). The legacy
// ChangeDisplaySettingsEx + CDS_UPDATEREGISTRY path fails with -1 on Windows 11 build 26300 after
// the December 2026 updates, and it never kept the rotation of portrait monitors; CCD changes the
// whole layout in one call, keeps rotation and saves it to the database Windows uses at boot.

struct Ccd {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

static bool QueryCcd(UINT32 flags, Ccd& c) {
    for (int tries = 0; tries < 3; ++tries) {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(flags, &np, &nm) != ERROR_SUCCESS) return false;
        c.paths.resize(np);
        c.modes.resize(nm);
        LONG r = QueryDisplayConfig(flags, &np, c.paths.data(), &nm, c.modes.data(), nullptr);
        if (r == ERROR_INSUFFICIENT_BUFFER) continue;  // topology changed in between
        if (r != ERROR_SUCCESS) return false;
        c.paths.resize(np);
        c.modes.resize(nm);
        return true;
    }
    return false;
}

// monitor interface path of a path's target, same as Mon::hwid ("\\?\DISPLAY#XMI3446#...")
static std::wstring CcdMonitor(const DISPLAYCONFIG_PATH_INFO& p) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
    tn.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(tn), p.targetInfo.adapterId, p.targetInfo.id};
    return DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS ? tn.monitorDevicePath : L"";
}

static bool SameLuid(const LUID& a, const LUID& b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

static DISPLAYCONFIG_ROTATION CcdRotation(DWORD dmdo) {
    switch (dmdo) {
    case DMDO_90: return DISPLAYCONFIG_ROTATION_ROTATE90;
    case DMDO_180: return DISPLAYCONFIG_ROTATION_ROTATE180;
    case DMDO_270: return DISPLAYCONFIG_ROTATION_ROTATE270;
    default: return DISPLAYCONFIG_ROTATION_IDENTITY;
    }
}

// What a monitor should look like after the layout change. size = desktop size (after rotation);
// size {0,0} keeps the current mode.
struct Placement {
    std::wstring hwid;
    POINT pos{};
    SIZE size{};
    int orient = -1;  // DMDO_*, -1 = keep
};

// Applies `want` as the complete set of active monitors (everything else is turned off) in one
// SetDisplayConfig call, saved to the display database. Monitors that are off now get a free
// source of their adapter and a mode Windows picks to match `size`.
static LONG ApplyCcd(const std::vector<Placement>& want) {
    Ccd all;
    if (!QueryCcd(QDC_ALL_PATHS, all)) { Log("  QueryDisplayConfig failed"); return ERROR_GEN_FAILURE; }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    std::vector<std::pair<LUID, UINT32>> usedSources;
    auto sourceUsed = [&](const DISPLAYCONFIG_PATH_INFO& p) {
        for (auto& [a, id] : usedSources)
            if (SameLuid(a, p.sourceInfo.adapterId) && id == p.sourceInfo.id) return true;
        return false;
    };
    std::vector<std::wstring> names(all.paths.size());
    for (size_t i = 0; i < all.paths.size(); ++i) names[i] = CcdMonitor(all.paths[i]);

    // active paths first, so their sources stay theirs
    std::vector<size_t> order;
    for (size_t i = 0; i < all.paths.size(); ++i)
        if (all.paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) order.push_back(i);
    for (size_t i = 0; i < all.paths.size(); ++i)
        if (!(all.paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE)) order.push_back(i);

    for (auto& w : want) {
        const DISPLAYCONFIG_PATH_INFO* pick = nullptr;
        for (size_t i : order) {
            if (_wcsicmp(names[i].c_str(), w.hwid.c_str())) continue;
            bool active = all.paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE;
            if (!active && sourceUsed(all.paths[i])) continue;
            pick = &all.paths[i];
            break;
        }
        if (!pick) { Log("  no display path for %s", Narrow(w.hwid).c_str()); return ERROR_NOT_FOUND; }
        DISPLAYCONFIG_PATH_INFO p = *pick;
        usedSources.push_back({p.sourceInfo.adapterId, p.sourceInfo.id});
        bool active = p.flags & DISPLAYCONFIG_PATH_ACTIVE;
        p.flags = DISPLAYCONFIG_PATH_ACTIVE;
        if (w.orient >= 0) p.targetInfo.rotation = CcdRotation(DWORD(w.orient));
        bool rotated = p.targetInfo.rotation == DISPLAYCONFIG_ROTATION_ROTATE90 ||
                       p.targetInfo.rotation == DISPLAYCONFIG_ROTATION_ROTATE270;

        // source mode: unrotated size + desktop position
        DISPLAYCONFIG_SOURCE_MODE sm{};
        bool haveSource = active && p.sourceInfo.modeInfoIdx < all.modes.size() &&
                          all.modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        if (haveSource) sm = all.modes[p.sourceInfo.modeInfoIdx].sourceMode;
        bool resize = w.size.cx > 0;
        if (resize) {
            UINT32 uw = UINT32(rotated ? w.size.cy : w.size.cx), uh = UINT32(rotated ? w.size.cx : w.size.cy);
            resize = !haveSource || sm.width != uw || sm.height != uh;
            sm.width = uw;
            sm.height = uh;
        }
        if (!haveSource && !w.size.cx) { Log("  %s: no size for an inactive monitor", Narrow(w.hwid).c_str()); return ERROR_INVALID_PARAMETER; }
        sm.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
        sm.position = {w.pos.x, w.pos.y};
        DISPLAYCONFIG_MODE_INFO smi{};
        smi.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        smi.id = p.sourceInfo.id;
        smi.adapterId = p.sourceInfo.adapterId;
        smi.sourceMode = sm;
        modes.push_back(smi);
        p.sourceInfo.modeInfoIdx = UINT32(modes.size() - 1);

        // target mode: keep it unless the size changes or the monitor was off (Windows picks one)
        bool haveTarget = active && !resize && p.targetInfo.modeInfoIdx < all.modes.size() &&
                          all.modes[p.targetInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
        if (haveTarget) {
            modes.push_back(all.modes[p.targetInfo.modeInfoIdx]);
            p.targetInfo.modeInfoIdx = UINT32(modes.size() - 1);
        } else {
            p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        }
        paths.push_back(p);
    }
    LONG r = SetDisplayConfig(UINT32(paths.size()), paths.data(), UINT32(modes.size()), modes.data(),
                              SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
    Log("  SetDisplayConfig (%zu monitors): %ld", paths.size(), r);
    return r;
}

// Raises a monitor to its best refresh rate for the current size if it is below it (Windows may
// pick a low one, e.g. 50 Hz, when it chooses the mode itself).
static void FixRefresh(const std::wstring& hwid) {
    for (auto& m : ListMonitors()) {
        if (_wcsicmp(m.hwid.c_str(), hwid.c_str()) || !m.attached) continue;
        bool rotated = m.orient == DMDO_90 || m.orient == DMDO_270;
        DWORD best = rotated ? BestHz(m.gdi, H(m.rc), W(m.rc)) : BestHz(m.gdi, W(m.rc), H(m.rc));
        if (best <= m.hz) return;
        Log("  %s runs at %lu Hz, raising to %lu", Narrow(m.gdi).c_str(), m.hz, best);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        EnumDisplaySettingsW(m.gdi.c_str(), ENUM_CURRENT_SETTINGS, &dm);
        dm.dmDisplayFrequency = best;
        dm.dmFields = DM_DISPLAYFREQUENCY;
        ChangeDisplaySettingsExW(m.gdi.c_str(), &dm, nullptr, 0, nullptr);
        PersistLayout();
        return;
    }
}

// Split: the two virtual monitors take the place of the target (left+right or top+bottom) and the
// target is parked to the right of everything. Normal: the target goes back and the virtual
// monitors are detached. Other monitors keep their remembered position, size and rotation.
static bool ApplyLayout(bool split) {
    auto mons = ListMonitors();
    const Mon* target = nullptr;
    std::vector<const Mon*> src, other;
    bool anySource = false;
    for (auto& m : mons) {
        if (IsTarget(m)) target = &m;
        else if (IsSource(m)) { src.push_back(&m); anySource |= m.attached; }
        else if (m.attached) other.push_back(&m);
    }
    if (!target) { Log("layout: monitor %s not found", Narrow(g_cfg.targetHwid).c_str()); return false; }
    if (split && src.size() < 2) { Log("layout: need 2 virtual monitors, found %zu", src.size()); return false; }
    std::sort(src.begin(), src.end(), [](auto a, auto b) { return GdiIndex(a->gdi) < GdiIndex(b->gdi); });

    if (!anySource && target->attached) SaveNormalLayout(mons);  // this is the normal layout right now
    // Where the target lives in the normal layout: remembered, or right where it is if nothing is
    // split now, or (split, nothing remembered) 0,0 as the primary monitor.
    auto layout = LoadNormalLayout();
    const SavedMon* saved = FindSaved(layout, *target);
    POINT home{0, 0};
    bool primary = true;
    if (saved) home = {saved->x, saved->y}, primary = saved->primary;
    else if (!anySource) home = {target->rc.left, target->rc.top}, primary = target->primary;
    LONG right = LONG_MIN;
    for (auto m : other) {
        const SavedMon* s = FindSaved(layout, *m);
        right = std::max<LONG>(right, s ? s->x + s->w : m->rc.right);
    }

    Log("applying %s layout, home (%ld,%ld)%s%s", split ? "split" : "normal", home.x, home.y,
        primary ? " primary" : "", saved ? " (remembered)" : "");
    // The complete set of active monitors; the one at 0,0 becomes the primary monitor.
    std::vector<Placement> want;
    for (auto m : other) {
        if (const SavedMon* s = FindSaved(layout, *m))
            want.push_back({m->hwid, {s->x, s->y}, {s->w, s->h}, int(s->orient)});
        else
            want.push_back({m->hwid, {m->rc.left, m->rc.top}, {W(m->rc), H(m->rc)}, int(m->orient)});
    }
    SIZE tsize{g_cfg.targetW, g_cfg.height};
    if (split) {
        SIZE a = g_cfg.PartSize(g_cfg.First()), b = g_cfg.PartSize(g_cfg.Second());
        POINT pb = g_cfg.Vertical() ? POINT{home.x, home.y + a.cy} : POINT{home.x + a.cx, home.y};
        want.push_back({src[0]->hwid, home, a, DMDO_DEFAULT});
        want.push_back({src[1]->hwid, pb, b, DMDO_DEFAULT});
        right = std::max<LONG>(right, home.x + (g_cfg.Vertical() ? a.cx : a.cx + b.cx));
        want.push_back({target->hwid, {right, home.y}, tsize, -1});
    } else {
        want.push_back({target->hwid, home, tsize, -1});
    }
    for (auto& w : want)
        Log("  %s -> %ldx%ld at (%ld,%ld) rot%d", Narrow(MonitorId(w.hwid, false)).c_str(), w.size.cx, w.size.cy,
            w.pos.x, w.pos.y, w.orient < 0 ? -1 : w.orient * 90);
    LONG r = ApplyCcd(want);
    if (r == ERROR_SUCCESS) FixRefresh(target->hwid);
    return r == ERROR_SUCCESS;
}

// ---------------------------------------------------------------- helpers

static void Check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        Log("%s failed: 0x%08lX", what, static_cast<unsigned long>(hr));
        throw hresult_error(hr);
    }
}

static com_ptr<ID3D11Texture2D> TextureFromSurface(IDirect3DSurface const& surface) {
    auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> tex;
    Check(access->GetInterface(IID_PPV_ARGS(tex.put())), "GetInterface");
    return tex;
}

static double NowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000.0 / f.QuadPart;
}

// ---------------------------------------------------------------- stray windows

struct StrayCtx { HWND self; RECT target; RECT home; };

static BOOL CALLBACK MoveStray(HWND w, LPARAM p) {
    auto& c = *reinterpret_cast<StrayCtx*>(p);
    if (w == c.self || !IsWindowVisible(w) || IsIconic(w) || GetWindow(w, GW_OWNER)) return TRUE;
    if (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(w, cls, 64);
    if (!wcscmp(cls, L"Shell_SecondaryTrayWnd") || !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Progman") ||
        !wcscmp(cls, L"WorkerW"))
        return TRUE;
    RECT r;
    GetWindowRect(w, &r);
    POINT ctr{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    if (!PtInRect(&c.target, ctr)) return TRUE;
    bool maxed = IsZoomed(w);
    if (maxed) ShowWindow(w, SW_RESTORE);
    GetWindowRect(w, &r);
    int nx = c.home.left + std::max(0L, std::min(r.left - c.target.left, LONG(W(c.home)) - W(r)));
    int ny = c.home.top + std::max(0L, std::min(r.top - c.target.top, LONG(H(c.home)) - H(r)));
    SetWindowPos(w, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (maxed) ShowWindow(w, SW_MAXIMIZE);
    return TRUE;
}

// ---------------------------------------------------------------- compositor

// posted to the tray window by the render thread when a frame fails (wParam = HRESULT)
static const UINT WM_APP_RENDER_ERROR = WM_APP + 2;

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST: return HTTRANSPARENT;
    }
    return DefWindowProcW(h, m, w, l);
}

class Compositor {
public:
    bool Active() const { return hwnd_ != nullptr; }

    // true = layout matches the active preset (sources side by side with the right widths,
    // ultrawide outside the bounding box of the other monitors)
    static bool LayoutValid() {
        auto mons = ListMonitors();
        const Mon* target = nullptr;
        std::vector<RECT> src;
        RECT box{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
        for (auto& m : mons) {
            if (!m.attached) continue;
            if (IsTarget(m)) { target = &m; continue; }
            if (IsSource(m)) src.push_back(m.rc);
            box = {std::min(box.left, m.rc.left), std::min(box.top, m.rc.top), std::max(box.right, m.rc.right),
                   std::max(box.bottom, m.rc.bottom)};
        }
        std::sort(src.begin(), src.end(),
                  [](auto& a, auto& b) { return a.left != b.left ? a.left < b.left : a.top < b.top; });
        RECT x;
        if (!target || src.size() < 2 || IntersectRect(&x, &box, &target->rc)) return false;
        SIZE a = g_cfg.PartSize(g_cfg.First()), b = g_cfg.PartSize(g_cfg.Second());
        bool sizes = W(src[0]) == a.cx && H(src[0]) == a.cy && W(src[1]) == b.cx && H(src[1]) == b.cy;
        bool adjacent = g_cfg.Vertical() ? src[1].left == src[0].left && src[1].top == src[0].bottom
                                         : src[1].top == src[0].top && src[1].left == src[0].right;
        return sizes && adjacent;
    }

    // Called on the UI thread. Frames are rendered on a dedicated thread so that modal UI
    // (tray menu, dialogs) on the UI thread never freezes the picture.
    bool Start(HWND notify) {
        try {
            if (!StartImpl()) return false;
        } catch (hresult_error const& e) {
            Log("start failed 0x%08X: %s", static_cast<unsigned>(e.code()), Narrow(std::wstring(e.message())).c_str());
            Stop();
            return false;
        }
        stopRender_ = false;
        render_ = std::thread([this, notify] {
            init_apartment(apartment_type::multi_threaded);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            try {
                while (!stopRender_) Tick();
            } catch (hresult_error const& e) {
                Log("frame error 0x%08X", static_cast<unsigned>(e.code()));
                PostMessageW(notify, WM_APP_RENDER_ERROR, WPARAM(static_cast<uint32_t>(e.code())), 0);
            }
        });
        return true;
    }

    void Stop() {
        if (render_.joinable()) {
            stopRender_ = true;
            render_.join();
        }
        if (hwnd_ || !sources_.empty()) Log("compositor stopped");
        ClipCursor(nullptr);
        for (auto& s : sources_) {
            try { if (s.session) s.session.Close(); } catch (...) {}
            try { if (s.pool) s.pool.Close(); } catch (...) {}
        }
        sources_.clear();
        composite_ = nullptr;
        if (frameWait_) { CloseHandle(frameWait_); frameWait_ = nullptr; }
        sc_ = nullptr;
        rtDevice_ = nullptr;
        if (ctx_) { ctx_->ClearState(); ctx_->Flush(); }
        ctx_ = nullptr;
        d3d_ = nullptr;
        if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    }

    // One frame. Throws hresult_error on device loss.
    void Tick() {
        double tLoop = NowMs();
        stat_.maxLoop = std::max(stat_.maxLoop, tLoop - stat_.prevLoop);
        stat_.prevLoop = tLoop;
        ++stat_.loops;
        if (g_stats && tLoop - stat_.t0 >= 1000) {
            char line[512];
            int n = snprintf(line, sizeof(line), "loops %3d maxLoop %5.1fms present %5.1fms |", stat_.loops,
                             stat_.maxLoop, stat_.maxPresent);
            for (auto& s : sources_)
                n += snprintf(line + n, sizeof(line) - n, " %3d fps gap %5.1fms", s.frames, s.maxGap);
            Log("%s", line);
            for (auto& s : sources_) { s.frames = 0; s.maxGap = 0; }
            stat_.loops = 0;
            stat_.maxLoop = stat_.maxPresent = 0;
            stat_.t0 = tLoop;
        }

        WaitForSingleObjectEx(frameWait_, 100, TRUE);

        // keep cursor off the ultrawide unless an app (e.g. a game) set a tighter clip itself
        if (W(clip_) > 0) {
            RECT cur, x;
            GetClipCursor(&cur);
            if (IntersectRect(&x, &cur, &target_)) ClipCursor(&clip_);
        }
        ULONGLONG now = GetTickCount64();
        if (now - lastHousekeeping_ > 500) {
            lastHousekeeping_ = now;
            // async: the overlay belongs to the UI thread, which may be joining this thread
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            StrayCtx stray{hwnd_, target_, home_};
            EnumWindows(MoveStray, reinterpret_cast<LPARAM>(&stray));
        }

        for (auto& s : sources_) {
            Direct3D11CaptureFrame latest{nullptr};
            while (auto f = s.pool.TryGetNextFrame()) {
                latest = f;
                double t = NowMs();
                if (s.last > 0) s.maxGap = std::max(s.maxGap, t - s.last);
                s.last = t;
                ++s.frames;
            }
            if (!latest) continue;
            auto tex = TextureFromSurface(latest.Surface());
            D3D11_TEXTURE2D_DESC td;
            tex->GetDesc(&td);
            int w = std::min<int>(td.Width, W(target_) - s.dx), h = std::min<int>(td.Height, H(target_) - s.dy);
            if (w > 0 && h > 0) {
                D3D11_BOX box{0, 0, 0, UINT(w), UINT(h), 1};
                ctx_->CopySubresourceRegion(composite_.get(), 0, s.dx, s.dy, 0, tex.get(), 0, &box);
            }
            auto cs = latest.ContentSize(), is = s.item.Size();
            if (cs.Width != is.Width || cs.Height != is.Height)
                s.pool.Recreate(rtDevice_, DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, is);
        }
        com_ptr<ID3D11Texture2D> back;
        Check(sc_->GetBuffer(0, IID_PPV_ARGS(back.put())), "GetBuffer");
        ctx_->CopyResource(back.get(), composite_.get());
        double tp = NowMs();
        HRESULT hr = sc_->Present(1, 0);
        stat_.maxPresent = std::max(stat_.maxPresent, NowMs() - tp);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) Check(hr, "Present");
    }

private:
    struct Source {
        Mon mon;
        int dx = 0, dy = 0;
        GraphicsCaptureItem item{nullptr};
        Direct3D11CaptureFramePool pool{nullptr};
        GraphicsCaptureSession session{nullptr};
        int frames = 0;
        double last = 0, maxGap = 0;
    };

    bool StartImpl() {
        Stop();
        auto mons = ListMonitors();
        const Mon* target = nullptr;
        RECT clip{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
        for (auto& m : mons) {
            if (!m.attached) continue;
            if (IsTarget(m)) { target = &m; continue; }
            clip = {std::min(clip.left, m.rc.left), std::min(clip.top, m.rc.top), std::max(clip.right, m.rc.right),
                    std::max(clip.bottom, m.rc.bottom)};
            if (IsSource(m) && m.h) { Source s; s.mon = m; sources_.push_back(std::move(s)); }
        }
        if (!target) { Log("ultrawide is not attached to the desktop"); return false; }
        if (sources_.empty()) { Log("no virtual monitors attached"); return false; }
        std::sort(sources_.begin(), sources_.end(), [](auto& a, auto& b) {
            return a.mon.rc.left != b.mon.rc.left ? a.mon.rc.left < b.mon.rc.left : a.mon.rc.top < b.mon.rc.top;
        });
        LONG minX = sources_[0].mon.rc.left, minY = LONG_MAX;
        for (auto& s : sources_) minY = std::min(minY, s.mon.rc.top);
        for (auto& s : sources_) { s.dx = s.mon.rc.left - minX; s.dy = s.mon.rc.top - minY; }
        target_ = target->rc;
        home_ = sources_[0].mon.rc;
        for (auto& m : mons)
            if (m.primary && IsSource(m)) home_ = m.rc;
        clip_ = clip;
        if (RECT i; IntersectRect(&i, &clip_, &target_)) {
            Log("warning: ultrawide overlaps other monitors, cursor clip disabled");
            clip_ = {};
        }
        Log("target %s %dx%d at (%d,%d) %lu Hz", Narrow(target->gdi).c_str(), W(target_), H(target_), target_.left,
            target_.top, target->hz);
        for (auto& s : sources_)
            Log("source %s %dx%d -> (%d,%d)", Narrow(s.mon.gdi).c_str(), W(s.mon.rc), H(s.mon.rc), s.dx, s.dy);

        // D3D11 on the adapter that drives the ultrawide
        com_ptr<IDXGIFactory2> factory;
        Check(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())), "CreateDXGIFactory2");
        com_ptr<IDXGIAdapter1> adapter;
        for (UINT i = 0; !adapter; ++i) {
            com_ptr<IDXGIAdapter1> a;
            if (factory->EnumAdapters1(i, a.put()) == DXGI_ERROR_NOT_FOUND) break;
            com_ptr<IDXGIOutput> o;
            for (UINT j = 0; a->EnumOutputs(j, o.put()) != DXGI_ERROR_NOT_FOUND; ++j, o = nullptr) {
                DXGI_OUTPUT_DESC od;
                o->GetDesc(&od);
                if (target->gdi == od.DeviceName) { adapter = a; break; }
            }
        }
        com_ptr<ID3D11Device> dev;
        com_ptr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        Check(D3D11CreateDevice(adapter.get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, dev.put(), nullptr,
                                ctx.put()),
              "D3D11CreateDevice");
        d3d_ = dev;
        ctx_ = ctx;
        com_ptr<IInspectable> rtInsp;
        Check(CreateDirect3D11DeviceFromDXGIDevice(d3d_.as<IDXGIDevice>().get(), rtInsp.put()),
              "CreateDirect3D11DeviceFromDXGIDevice");
        rtDevice_ = rtInsp.as<IDirect3DDevice>();

        // fullscreen topmost click-through window on the ultrawide
        static bool registered = false;
        if (!registered) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = OverlayProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"SplitwideOverlay";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassW(&wc);
            registered = true;
        }
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                L"SplitwideOverlay", L"splitwide", WS_POPUP, target_.left, target_.top,
                                W(target_), H(target_), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!hwnd_) Check(HRESULT_FROM_WIN32(GetLastError()), "CreateWindowEx");
        // Aero Peek (hovering a taskbar thumbnail) hides every other window; keep this one visible
        BOOL keep = TRUE;
        DwmSetWindowAttribute(hwnd_, DWMWA_EXCLUDED_FROM_PEEK, &keep, sizeof(keep));

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = W(target_);
        sd.Height = H(target_);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        com_ptr<IDXGISwapChain1> sc1;
        Check(factory->CreateSwapChainForHwnd(d3d_.get(), hwnd_, &sd, nullptr, nullptr, sc1.put()),
              "CreateSwapChainForHwnd");
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
        sc_ = sc1.as<IDXGISwapChain2>();
        sc_->SetMaximumFrameLatency(1);
        frameWait_ = sc_->GetFrameLatencyWaitableObject();

        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = W(target_);
        cd.Height = H(target_);
        cd.MipLevels = cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cd.SampleDesc.Count = 1;
        cd.BindFlags = D3D11_BIND_RENDER_TARGET;
        Check(d3d_->CreateTexture2D(&cd, nullptr, composite_.put()), "CreateTexture2D");
        {
            com_ptr<ID3D11RenderTargetView> rtv;
            Check(d3d_->CreateRenderTargetView(composite_.get(), nullptr, rtv.put()), "CreateRenderTargetView");
            const float black[4] = {0, 0, 0, 1};
            ctx_->ClearRenderTargetView(rtv.get(), black);
        }

        static bool accessRequested = false;
        if (!accessRequested) {
            accessRequested = true;
            try { GraphicsCaptureAccess::RequestAccessAsync(GraphicsCaptureAccessKind::Borderless).get(); } catch (...) {}
        }
        auto itemInterop = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        for (auto& s : sources_) {
            Check(itemInterop->CreateForMonitor(s.mon.h, guid_of<GraphicsCaptureItem>(), put_abi(s.item)),
                  "CreateForMonitor");
            s.pool = Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice_, DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, s.item.Size());
            s.session = s.pool.CreateCaptureSession(s.item);
            s.session.IsCursorCaptureEnabled(true);
            try { s.session.IsBorderRequired(false); } catch (...) {}
            try { s.session.MinUpdateInterval(std::chrono::milliseconds(1)); } catch (...) {
                Log("MinUpdateInterval not supported (capture capped at ~60 fps)");
            }
            s.session.StartCapture();
        }
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        stat_ = {};
        stat_.t0 = stat_.prevLoop = NowMs();
        Log("compositor started");
        return true;
    }

    std::vector<Source> sources_;
    RECT target_{}, home_{}, clip_{};
    com_ptr<ID3D11Device> d3d_;
    com_ptr<ID3D11DeviceContext> ctx_;
    IDirect3DDevice rtDevice_{nullptr};
    com_ptr<IDXGISwapChain2> sc_;
    HANDLE frameWait_ = nullptr;
    com_ptr<ID3D11Texture2D> composite_;
    HWND hwnd_ = nullptr;
    std::thread render_;
    std::atomic<bool> stopRender_{false};
    ULONGLONG lastHousekeeping_ = 0;
    struct { int loops = 0; double t0 = 0, prevLoop = 0, maxLoop = 0, maxPresent = 0; } stat_;
};

// ---------------------------------------------------------------- tray app

enum : UINT {
    WM_APP_TRAY = WM_APP + 1,
    ID_TOGGLE = 100,
    ID_EXIT = 101,
    ID_OPEN_CONFIG = 102,
    ID_RELOAD_CONFIG = 103,
    ID_UAC_VISIBLE = 104,
    ID_PRESET_BASE = 200,
    ID_MONITOR_BASE = 300,
    HK_QUIT = 1,
    HK_TOGGLE = 2,
    TIMER_RESTART = 1,
    TIMER_LAYOUT = 2,
};

struct App {
    HWND wnd = nullptr;
    NOTIFYICONDATAW nid{};
    HICON iconOn = nullptr, iconOff = nullptr;
    UINT taskbarCreated = 0;
    bool split = false;
    bool running = true;
    bool layoutPending = false;  // waiting for VDD monitors to come back after a driver restart
    int layoutFixes = 0;
    Compositor comp;
} g_app;

static HICON MakeIcon(bool on) {
    const int S = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = S;
    bi.bV5Height = -S;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    auto px = static_cast<uint32_t*>(bits);
    std::fill(px, px + S * S, 0u);
    auto rect = [&](int x0, int y0, int x1, int y1, uint32_t c) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) px[y * S + x] = c;
    };
    uint32_t a = on ? 0xFF3B82F6 : 0xFF8A8F98;
    uint32_t b = on ? 0xFF22C55E : 0xFFB4B8BE;
    rect(0, 7, 23, 25, a);   // 2560 part
    rect(25, 7, 32, 25, b);  // 880 part
    rect(13, 26, 19, 29, 0xFF6B7280);
    std::vector<BYTE> maskBits(S * S / 8, 0);
    HBITMAP mask = CreateBitmap(S, S, 1, 1, maskBits.data());
    ICONINFO ii{TRUE, 0, 0, mask, color};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

// UAC normally runs on the secure desktop, which the compositor can't capture: in split mode the
// prompt lands on the (invisible) primary virtual monitor. PromptOnSecureDesktop=0 shows it on the
// normal desktop instead. HKCU\...\Splitwide\UacChanged remembers that we did it, so the uninstaller
// can turn the secure desktop back on.
static const wchar_t kUacKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";

static bool UacOnNormalDesktop() {
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_LOCAL_MACHINE, kUacKey, L"PromptOnSecureDesktop", RRF_RT_REG_DWORD, nullptr, &v, &size);
    return v == 0;
}

static bool SetUacOnNormalDesktop(bool on) {
    DWORD v = on ? 0 : 1;
    LSTATUS r = RegSetKeyValueW(HKEY_LOCAL_MACHINE, kUacKey, L"PromptOnSecureDesktop", REG_DWORD, &v, sizeof(v));
    Log("PromptOnSecureDesktop -> %lu : %ld", v, r);
    if (r != ERROR_SUCCESS) return false;
    DWORD changed = on ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"UacChanged", REG_DWORD, &changed, sizeof(changed));
    return true;
}

static void SaveSplitPref(bool on) {
    DWORD v = on ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"Split", REG_DWORD, &v, sizeof(v));
}

static bool LoadSplitPref() {
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Splitwide", L"Split", RRF_RT_REG_DWORD, nullptr, &v, &size);
    return v != 0;
}

static void UpdateTray(bool add = false) {
    auto& n = g_app.nid;
    n.cbSize = sizeof(n);
    n.hWnd = g_app.wnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    n.uCallbackMessage = WM_APP_TRAY;
    n.hIcon = g_app.split ? g_app.iconOn : g_app.iconOff;
    std::wstring tip = g_app.split ? L"Splitwide: " + g_cfg.preset : L"Splitwide: выключен";
    wcsncpy_s(n.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(add ? NIM_ADD : NIM_MODIFY, &n);
}

static void Notify(const wchar_t* title, const wchar_t* text) {
    NOTIFYICONDATAW n = g_app.nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_WARNING;
    wcsncpy_s(n.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(n.szInfo, text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

static void ScheduleRestart(UINT ms) {
    if (g_app.split) SetTimer(g_app.wnd, TIMER_RESTART, ms, nullptr);
}

// Make sure VDD offers the needed modes (restarting it if they changed), then apply the layout.
static void SyncVddAndLayout(bool forceLayout) {
    int r = EnsureVddModes();
    if (r == 1) {
        if (RestartVdd() == 0)
            Notify(L"Не удалось перезапустить драйвер", L"Нужны права администратора. Новые режимы появятся после перезагрузки.");
        g_app.layoutPending = true;
        SetTimer(g_app.wnd, TIMER_LAYOUT, 3000, nullptr);  // let the monitors come back first
        return;
    }
    if (r < 0) Notify(L"vdd_settings.xml", L"Не удалось обновить режимы драйвера, подробности в log.txt");
    if (forceLayout || !Compositor::LayoutValid()) ApplyLayout(true);
    ScheduleRestart(1500);  // start after the display change settles
}

static void SetSplit(bool on) {
    Log("split mode -> %s", on ? "on" : "off");
    g_app.comp.Stop();
    KillTimer(g_app.wnd, TIMER_RESTART);
    KillTimer(g_app.wnd, TIMER_LAYOUT);
    g_app.layoutPending = false;
    g_app.split = on;
    g_app.layoutFixes = 0;
    SaveSplitPref(on);
    UpdateTray();
    if (on) SyncVddAndLayout(true);
    else ApplyLayout(false);
}

static void SelectPreset(size_t i) {
    if (i >= g_cfg.presets.size()) return;
    g_cfg.preset = g_cfg.presets[i].first;
    SavePreset();
    Log("preset -> '%s'", Narrow(g_cfg.preset).c_str());
    SetSplit(true);
}

// Monitors offered in the tray menu (rebuilt each time the menu opens).
static std::vector<Detected> g_monChoices;

static std::wstring MonitorLabel(const Detected& d) {
    std::wstring id = d.hwid.substr(0, d.hwid.find(L'#'));
    return id + L"  " + std::to_wstring(d.w) + L"×" + std::to_wstring(d.h) +
           (d.h > d.w ? L"  (верх + низ)" : L"");
}

// Switches the split target to another monitor: new config.ini (presets for its size), then the
// split is re-applied there if it was on.
static void SelectMonitor(size_t i) {
    if (i >= g_monChoices.size() || g_monChoices[i].hwid == g_cfg.targetHwid) return;
    Detected d = g_monChoices[i];
    bool wasSplit = g_app.split;
    if (wasSplit) SetSplit(false);
    if (!WriteConfigFile(g_cfg.path, DefaultConfigText(d), true)) {
        Notify(L"Не удалось записать config.ini", g_cfg.path.c_str());
        return;
    }
    Log("monitor -> %s %dx%d", Narrow(d.hwid).c_str(), d.w, d.h);
    LoadConfig();
    if (wasSplit) SetSplit(true);
    else UpdateTray();
}

static void ReloadConfig() {
    LoadConfig();
    if (g_app.split) SetSplit(true);
    else UpdateTray();
}

static void OnRestartTimer() {
    KillTimer(g_app.wnd, TIMER_RESTART);
    if (!g_app.split) return;
    g_app.comp.Stop();
    if (!Compositor::LayoutValid()) {
        if (g_app.layoutFixes++ < 3) {
            Log("layout is not split, re-applying");
            ApplyLayout(true);
        }
        ScheduleRestart(3000);
        return;
    }
    if (!g_app.comp.Start(g_app.wnd)) ScheduleRestart(3000);
    else g_app.layoutFixes = 0;
}

static void Quit() {
    Log("quit");
    g_app.comp.Stop();
    KillTimer(g_app.wnd, TIMER_RESTART);
    if (g_app.split) ApplyLayout(false);  // don't leave the desktop on invisible monitors
    Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
    g_app.running = false;
    PostQuitMessage(0);
}

static LRESULT CALLBACK TrayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_app.taskbarCreated && m) { UpdateTray(true); return 0; }
    switch (m) {
    case WM_APP_TRAY:
        if (l == WM_LBUTTONUP) SetSplit(!g_app.split);
        else if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING | (g_app.split ? MF_CHECKED : 0), ID_TOGGLE,
                        L"Разделённый режим\tCtrl+Alt+Shift+S");
            HMENU presets = CreatePopupMenu();
            for (size_t i = 0; i < g_cfg.presets.size(); ++i)
                AppendMenuW(presets, MF_STRING | (g_cfg.presets[i].first == g_cfg.preset ? MF_CHECKED : 0),
                            ID_PRESET_BASE + UINT(i), g_cfg.presets[i].first.c_str());
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(presets), L"Пресет");
            HMENU monitors = CreatePopupMenu();
            auto mons = ListMonitors();
            g_monChoices.clear();
            for (auto mon : SplittableMonitors(mons)) g_monChoices.push_back(TargetFromMon(*mon, mons));
            for (size_t i = 0; i < g_monChoices.size(); ++i)
                AppendMenuW(monitors, MF_STRING | (g_monChoices[i].hwid == g_cfg.targetHwid ? MF_CHECKED : 0),
                            ID_MONITOR_BASE + UINT(i), MonitorLabel(g_monChoices[i]).c_str());
            if (g_monChoices.empty()) AppendMenuW(monitors, MF_STRING | MF_GRAYED, 0, L"нет подходящих мониторов");
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(monitors), L"Монитор");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | (UacOnNormalDesktop() ? MF_CHECKED : 0), ID_UAC_VISIBLE,
                        L"Показывать окна UAC в разделённом режиме");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, ID_OPEN_CONFIG, L"Открыть config.ini");
            AppendMenuW(menu, MF_STRING, ID_RELOAD_CONFIG, L"Перечитать config.ini");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, ID_EXIT, L"Выход\tCtrl+Alt+Shift+Q");
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(h);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
            PostMessageW(h, WM_NULL, 0, 0);
            DestroyMenu(menu);
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(w) == ID_TOGGLE) SetSplit(!g_app.split);
        else if (LOWORD(w) == ID_EXIT) Quit();
        else if (LOWORD(w) == ID_OPEN_CONFIG)
            ShellExecuteW(nullptr, L"open", L"notepad.exe", g_cfg.path.c_str(), nullptr, SW_SHOWNORMAL);
        else if (LOWORD(w) == ID_RELOAD_CONFIG) ReloadConfig();
        else if (LOWORD(w) == ID_UAC_VISIBLE) {
            if (!SetUacOnNormalDesktop(!UacOnNormalDesktop()))
                Notify(L"Не удалось изменить настройку UAC", L"Нужны права администратора: запустите Splitwide через установщик.");
        }
        else if (LOWORD(w) >= ID_MONITOR_BASE) SelectMonitor(LOWORD(w) - ID_MONITOR_BASE);
        else if (LOWORD(w) >= ID_PRESET_BASE) SelectPreset(LOWORD(w) - ID_PRESET_BASE);
        return 0;
    case WM_HOTKEY:
        if (w == HK_TOGGLE) SetSplit(!g_app.split);
        else if (w == HK_QUIT) Quit();
        return 0;
    case WM_TIMER:
        if (w == TIMER_RESTART) OnRestartTimer();
        else if (w == TIMER_LAYOUT) {
            KillTimer(h, TIMER_LAYOUT);
            g_app.layoutPending = false;
            if (g_app.split) { ApplyLayout(true); ScheduleRestart(1500); }
        }
        return 0;
    case WM_APP_RENDER_ERROR:
        Log("render thread failed 0x%08X, restarting", static_cast<unsigned>(w));
        g_app.comp.Stop();
        ScheduleRestart(2000);
        return 0;
    case WM_DISPLAYCHANGE:
        if (g_app.split && !g_app.layoutPending) {
            Log("display change detected, restarting compositor");
            g_app.comp.Stop();
            ScheduleRestart(1500);
        }
        return 0;
    case WM_POWERBROADCAST:
        if (w == PBT_APMRESUMEAUTOMATIC && g_app.split) { g_app.comp.Stop(); ScheduleRestart(3000); }
        return TRUE;
    case WM_ENDSESSION:
        if (w) {  // logoff/shutdown: keep the layout for next logon
            g_app.comp.Stop();
            Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
            g_app.running = false;
            PostQuitMessage(0);
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int RunTray() {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\SplitwideSingleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        Log("already running");
        return 0;
    }
    init_apartment(apartment_type::multi_threaded);

    WNDCLASSW wc{};
    wc.lpfnWndProc = TrayProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SplitwideTray";
    RegisterClassW(&wc);
    g_app.wnd = CreateWindowExW(0, wc.lpszClassName, L"Splitwide", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                                wc.hInstance, nullptr);
    g_app.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_app.iconOn = MakeIcon(true);
    g_app.iconOff = MakeIcon(false);
    if (!RegisterHotKey(g_app.wnd, HK_QUIT, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'Q'))
        Log("hotkey Ctrl+Alt+Shift+Q unavailable");
    if (!RegisterHotKey(g_app.wnd, HK_TOGGLE, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'S'))
        Log("hotkey Ctrl+Alt+Shift+S unavailable");

    g_app.split = LoadSplitPref();
    UpdateTray(true);
    Log("tray started, split=%d", g_app.split);
    if (g_cfg.targetHwid.empty()) {
        Notify(L"Монитор не найден", L"Выберите монитор в меню трея: правый клик → «Монитор».");
        g_app.split = false;
        UpdateTray();
    }
    // Windows may have brought back stale settings for the other monitors at boot; the split
    // layout below sets them anyway, the normal one only needs it when something is off
    if (!g_app.split && OthersChanged()) ApplyLayout(false);
    if (g_app.split) SyncVddAndLayout(OthersChanged() > 0);

    MSG msg;
    while (g_app.running && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_app.comp.Stop();
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return 0;
}

// ---------------------------------------------------------------- entry

static void SetupStdio() {
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if ((err == nullptr || err == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
}

static void OpenLog() {
    std::wstring d = DataDir();
    std::wstring p = d + L"\\log.txt";
    std::wstring old = d + L"\\log.old.txt";
    MoveFileExW(p.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    g_log = _wfsopen(p.c_str(), L"w", _SH_DENYWR);
}

int wmain(int argc, wchar_t** argv) {
    SetupStdio();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::wstring cmd = argc > 1 ? argv[1] : L"";
    bool tray = cmd.empty() || cmd == L"--stats";
    if (tray) OpenLog();
    LoadConfig();
    try {
        if (cmd == L"--layout") return ApplyLayout(true) ? 0 : 1;
        if (cmd == L"--restore") return ApplyLayout(false) ? 0 : 1;
        if (cmd == L"--list") {
            for (auto& m : ListMonitors())
                printf("%s %dx%d at (%d,%d) %luHz%s%s [%s]\n  %s\n", Narrow(m.gdi).c_str(), W(m.rc), H(m.rc),
                       m.rc.left, m.rc.top, m.hz, m.primary ? " primary" : "", m.attached ? "" : " DETACHED",
                       Narrow(m.desc).c_str(), Narrow(m.hwid).c_str());
            return 0;
        }
        if (cmd == L"--setup") {  // run elevated by install.ps1, from the installed copy
            const Mon* target = nullptr;
            auto mons = ListMonitors();
            for (auto& m : mons)
                if (IsTarget(m)) target = &m;
            if (!target) {
                fprintf(stderr, "monitor not found (target_hwid=%s)\n", Narrow(g_cfg.targetHwid).c_str());
                return 3;
            }
            printf("monitor: %s %dx%d @ %d Hz on %s, %s\n", Narrow(g_cfg.targetHwid).c_str(), g_cfg.targetW,
                   g_cfg.height, g_cfg.refresh, Narrow(target->desc).c_str(),
                   g_cfg.Vertical() ? "top + bottom" : "left + right");
            for (auto& p : g_cfg.presets) printf("preset:  %s\n", Narrow(p.first).c_str());
            if (EnsureVddModes() < 0) return 4;
            RestartVdd();  // no-op before the devices exist
            return 0;
        }
        if (cmd == L"--persist") return PersistLayout() ? 0 : 1;  // save the live layout for boot/logon
        if (cmd == L"--diag") {  // current vs registry settings (legacy API) vs CCD view of every monitor
            for (auto& m : ListMonitors()) {
                DEVMODEW c{}, r{};
                c.dmSize = r.dmSize = sizeof(DEVMODEW);
                EnumDisplaySettingsW(m.gdi.c_str(), ENUM_CURRENT_SETTINGS, &c);
                EnumDisplaySettingsW(m.gdi.c_str(), ENUM_REGISTRY_SETTINGS, &r);
                printf("%s current %lux%lu rot%lu at (%ld,%ld) | registry %lux%lu rot%lu at (%ld,%ld)\n",
                       Narrow(m.gdi).c_str(), c.dmPelsWidth, c.dmPelsHeight, c.dmDisplayOrientation * 90,
                       c.dmPosition.x, c.dmPosition.y, r.dmPelsWidth, r.dmPelsHeight, r.dmDisplayOrientation * 90,
                       r.dmPosition.x, r.dmPosition.y);
            }
            UINT32 np = 0, nm = 0;
            GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm);
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
            QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
            for (UINT32 i = 0; i < np; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
                sn.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(sn), paths[i].sourceInfo.adapterId,
                             paths[i].sourceInfo.id};
                DisplayConfigGetDeviceInfo(&sn.header);
                UINT32 mi = paths[i].sourceInfo.modeInfoIdx;
                if (mi < nm && modes[mi].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    auto& sm = modes[mi].sourceMode;
                    printf("CCD %s %ux%u at (%ld,%ld) rotation %d\n", Narrow(sn.viewGdiDeviceName).c_str(), sm.width,
                           sm.height, sm.position.x, sm.position.y, int(paths[i].targetInfo.rotation));
                }
            }
            return 0;
        }
        // --mode \\.\DISPLAYn WxH rotDeg X,Y [--now | --reg]
        //   --now: apply immediately, registry untouched; --reg: apply immediately and save to registry
        if (cmd == L"--mode" && (argc == 6 || argc == 7)) {
            if (argc == 7) {
                int w, h, rot, x, y;
                if (swscanf_s(argv[3], L"%dx%d", &w, &h) != 2 || swscanf_s(argv[4], L"%d", &rot) != 1 ||
                    swscanf_s(argv[5], L"%d,%d", &x, &y) != 2)
                    return 2;
                LONG r = SetModeNow(argv[2], w, h, x, y, DWORD(rot / 90), !wcscmp(argv[6], L"--reg"));
                return r == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
            }
            int w, h, rot, x, y;
            if (swscanf_s(argv[3], L"%dx%d", &w, &h) != 2 || swscanf_s(argv[4], L"%d", &rot) != 1 ||
                swscanf_s(argv[5], L"%d,%d", &x, &y) != 2)
                return 2;
            SetMode(argv[2], w, h, x, y, false, rot / 90);
            LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
            printf("apply: %ld\n", r);
            return r == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
        }
        if (!tray) { fprintf(stderr, "unknown command\n"); return 2; }
        g_stats = cmd == L"--stats";
        return RunTray();
    } catch (hresult_error const& e) {
        ClipCursor(nullptr);
        Log("fatal 0x%08X: %s", static_cast<unsigned>(e.code()), Narrow(std::wstring(e.message())).c_str());
        return 1;
    }
}
