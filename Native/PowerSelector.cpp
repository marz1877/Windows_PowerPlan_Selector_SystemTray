// PowerSelector - battery tray icon that switches Windows power plans.
// Native Win32 port of PowerSelector.ps1. No CLR, no PowerShell host: the process is a few
// MB, because that is all a tray menu needs.
//
// Behaviour kept from the script version:
//   - battery icon drawn from the live charge (green while on AC, red at <= 20%)
//   - tooltip: full active plan name, plus the charge when a battery exists
//   - menu: short labels, Ultimate first, the two High plans, the Balanced pair, the rest,
//     Power saver last; active plan checked and bold
//   - Power options... opens control.exe powercfg.cpl, Exit removes the icon
//   - one instance per session, system DPI aware, idle working set trimmed
//
// Test hooks (no UI):
//   PowerSelector.exe --dump-plans <file>   write the parsed menu order to <file>
//   PowerSelector.exe --tray-probe          add the icon, report, exit

#ifndef UNICODE
#define UNICODE
#endif
#define _UNICODE

// SetProcessDpiAwarenessContext and the per-monitor DPI types need Windows 10 headers.
#define _WIN32_WINNT 0x0A00
// windows.h defines min/max as macros; keep the std:: versions usable.
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>
#include <powrprof.h>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <string>
#include <vector>
#include <algorithm>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "powrprof.lib")

static const UINT WM_TRAY = WM_APP + 1;
static const UINT_PTR TIMER_REFRESH = 1;
static const UINT_PTR TIMER_TRIM = 2;
static const int REFRESH_MS = 30000;
static const int TRIM_MS = 500;

static const int ID_PLAN_FIRST = 1000;
static const int ID_POWER_OPTIONS = 2000;
static const int ID_EXIT = 2001;

struct Plan {
    std::wstring guid;
    std::wstring name;
    std::wstring label;
    int group = 0;
    bool active = false;
};

struct TrayState {
    std::wstring text;
    int percent = -1;
    bool charging = false;
    bool light = false;
};

static HWND g_hwnd = nullptr;
static HICON g_icon = nullptr;
static HINSTANCE g_instance = nullptr;
static UINT g_taskbarCreated = 0;
static std::vector<Plan> g_plans;
static TrayState g_shown;
static bool g_shownValid = false;

// ---------------------------------------------------------------- helpers

static std::wstring Lower(std::wstring s)
{
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
}

static bool StartsWith(const std::wstring& s, const wchar_t* prefix)
{
    return s.rfind(prefix, 0) == 0;
}

static bool EndsWith(const std::wstring& s, const wchar_t* suffix)
{
    size_t n = wcslen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" -> "xxxxxxxx-...", lower case: the form powercfg
// /setactive takes and the form the API returns, so the two can be compared.
static std::wstring GuidText(const GUID& guid)
{
    wchar_t text[40];
    swprintf_s(text, L"%08lx-%04hx-%04hx-%02x%02x-%02x%02x%02x%02x%02x%02x",
               guid.Data1, guid.Data2, guid.Data3,
               guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
               guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
    return text;
}

// The localized display name of a scheme. Read from the registry through the power API, which
// keeps the trademark sign that powercfg's console output turns into a plain "T".
static std::wstring FriendlyName(const GUID& guid)
{
    DWORD bytes = 0;
    if (PowerReadFriendlyName(nullptr, &guid, nullptr, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t)) {
        return L"";
    }
    std::vector<BYTE> buffer(bytes);
    if (PowerReadFriendlyName(nullptr, &guid, nullptr, nullptr, buffer.data(), &bytes) != ERROR_SUCCESS) {
        return L"";
    }
    return std::wstring(reinterpret_cast<const wchar_t*>(buffer.data()));
}

// Runs powercfg.exe and returns its exit code. Only plan switching needs the tool; the list and
// the active scheme come from the power API, so opening the menu spawns nothing.
static bool RunPowerCfg(const std::wstring& args, DWORD& exitCode)
{
    exitCode = (DWORD)-1;

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return false;
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;

    PROCESS_INFORMATION pi = {};
    std::wstring cmd = L"powercfg.exe " + args;
    BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi);
    CloseHandle(writeEnd);
    if (!ok) {
        CloseHandle(readEnd);
        return false;
    }

    // Drain the pipe so powercfg never blocks on a full buffer, then wait for it.
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(readEnd, buf, sizeof(buf), &got, nullptr) && got) {
    }

    WaitForSingleObject(pi.hProcess, 5000);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(readEnd);
    return true;
}

static std::wstring LabelFor(const std::wstring& name)
{
    std::wstring n = Lower(name);
    if (StartsWith(n, L"amd ryzen")) {
        if (EndsWith(n, L"balanced")) return L"AMD Balanced";
        if (EndsWith(n, L"high performance")) return L"AMD High";
    }
    if (n == L"high performance") return L"High";
    if (n == L"ultimate performance") return L"Ultimate";
    return name;
}

// 0 Ultimate, 1 High, 2 Balanced, 3 Power saver, 4 everything else.
static int GroupFor(const std::wstring& label)
{
    std::wstring l = Lower(label);
    if (StartsWith(l, L"ultimate")) return 0;
    if (EndsWith(l, L"high")) return 1;
    if (l.find(L"balanced") != std::wstring::npos) return 2;
    if (StartsWith(l, L"power saver")) return 3;
    return 4;
}

static bool LoadPlans(std::vector<Plan>& plans)
{
    plans.clear();

    GUID* active = nullptr;
    std::wstring activeGuid;
    if (PowerGetActiveScheme(nullptr, &active) == ERROR_SUCCESS && active) {
        activeGuid = GuidText(*active);
        LocalFree(active);
    }

    for (DWORD index = 0;; ++index) {
        GUID scheme = {};
        DWORD size = sizeof(scheme);
        if (PowerEnumerate(nullptr, nullptr, nullptr, ACCESS_SCHEME, index,
                           reinterpret_cast<UCHAR*>(&scheme), &size) != ERROR_SUCCESS) {
            break;
        }

        Plan plan;
        plan.guid = GuidText(scheme);
        plan.name = FriendlyName(scheme);
        if (plan.name.empty()) continue;
        plan.label = LabelFor(plan.name);
        plan.group = GroupFor(plan.label);
        plan.active = !activeGuid.empty() && plan.guid == activeGuid;
        plans.push_back(plan);
    }

    // Two plans can shorten to the same label; mark them with a short GUID suffix.
    for (size_t i = 0; i < plans.size(); ++i) {
        bool duplicate = false;
        for (size_t j = 0; j < plans.size(); ++j) {
            if (i != j && Lower(plans[i].label) == Lower(plans[j].label)) duplicate = true;
        }
        if (duplicate) plans[i].label += L"  [" + plans[i].guid.substr(0, 4) + L"]";
    }

    std::stable_sort(plans.begin(), plans.end(),
                     [](const Plan& a, const Plan& b) { return a.group < b.group; });
    return !plans.empty();
}

// ---------------------------------------------------------------- icon

static HICON MakeBatteryIcon(int percent, bool charging, bool light)
{
    int size = GetSystemMetrics(SM_CXSMICON);
    if (size < 16) size = 16;

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }

    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ oldBitmap = SelectObject(dc, color);

    // Transparent background: black pixels become alpha 0 below.
    RECT all = { 0, 0, size, size };
    HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(dc, &all, black);
    DeleteObject(black);

    const double scale = size / 32.0;
    auto sx = [scale](int v) { return (int)lround(v * scale); };

    COLORREF ink = light ? RGB(26, 26, 26) : RGB(255, 255, 255);
    HPEN pen = CreatePen(PS_SOLID, std::max(1, sx(3)), ink);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, sx(4), sx(8), sx(24) + 1, sx(24) + 1);   // body
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);

    RECT cap = { sx(25), sx(13), sx(29), sx(19) };           // terminal
    HBRUSH inkBrush = CreateSolidBrush(ink);
    FillRect(dc, &cap, inkBrush);
    DeleteObject(inkBrush);

    if (percent >= 0) {
        int width = (int)lround(16 * (percent / 100.0));
        if (width < 2) width = 2;
        if (width > 16) width = 16;

        COLORREF fillColor = ink;
        if (charging) fillColor = RGB(46, 204, 113);
        else if (percent <= 20) fillColor = RGB(231, 76, 60);

        RECT fill = { sx(6), sx(10), sx(6 + width), sx(22) };
        HBRUSH fillBrush = CreateSolidBrush(fillColor);
        FillRect(dc, &fill, fillBrush);
        DeleteObject(fillBrush);
    }

    GdiFlush();

    // GDI leaves alpha at 0; every painted pixel becomes opaque.
    DWORD* pixels = (DWORD*)bits;
    for (int i = 0; i < size * size; ++i) {
        if (pixels[i] & 0x00FFFFFFu) pixels[i] |= 0xFF000000u;
    }

    SelectObject(dc, oldBitmap);
    DeleteDC(dc);

    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO info = {};
    info.fIcon = TRUE;
    info.hbmMask = mask;
    info.hbmColor = color;
    HICON icon = CreateIconIndirect(&info);

    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

static bool TaskbarIsLight()
{
    DWORD value = 0, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
        return false;
    }
    return value == 1;
}

static void TrimWorkingSet()
{
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

// ---------------------------------------------------------------- tray

static void UpdateTray(bool force)
{
    SYSTEM_POWER_STATUS power = {};
    GetSystemPowerStatus(&power);

    bool present = !(power.BatteryFlag & 128);   // 128 = no system battery
    int percent = -1;
    bool charging = false;
    if (present) {
        if (power.BatteryLifePercent <= 100) percent = power.BatteryLifePercent;
        charging = (power.ACLineStatus == 1);
    }

    std::wstring planName;
    std::vector<Plan> plans;
    if (LoadPlans(plans)) {
        for (const Plan& p : plans) {
            if (p.active) {
                planName = p.name;
                break;
            }
        }
    }

    std::wstring text = planName;
    if (present && percent >= 0) {
        wchar_t suffix[32];
        swprintf_s(suffix, L"  -  %d%%", percent);
        text += suffix;
    }
    if (text.size() > 127) text.resize(127);

    bool light = TaskbarIsLight();
    if (!force && g_shownValid && g_shown.text == text && g_shown.percent == percent &&
        g_shown.charging == charging && g_shown.light == light) {
        return;
    }

    HICON icon = MakeBatteryIcon(percent, charging, light);
    if (!icon) return;

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP;
    nid.hIcon = icon;
    wcsncpy_s(nid.szTip, text.c_str(), _TRUNCATE);
    bool updated = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
    if (!updated) {
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = WM_TRAY;
        updated = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    }

    if (updated) {
        if (g_icon) DestroyIcon(g_icon);
        g_icon = icon;
        g_shown.text = text;
        g_shown.percent = percent;
        g_shown.charging = charging;
        g_shown.light = light;
        g_shownValid = true;
    } else {
        DestroyIcon(icon);
    }
}

static void ShowBalloon(const wchar_t* title, const wchar_t* message)
{
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(nid.szInfo, message, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void SwitchPlan(const std::wstring& guid)
{
    DWORD code = 0;
    RunPowerCfg(L"/setactive " + guid, code);
    if (code != 0) {
        wchar_t message[128];
        swprintf_s(message, L"powercfg returned %lu. Try running as administrator.", code);
        ShowBalloon(L"Power plan not changed", message);
    }
    g_shownValid = false;
    UpdateTray(true);
}

static void ShowPlanMenu()
{
    if (!LoadPlans(g_plans) || g_plans.empty()) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    int defaultId = 0;
    for (size_t i = 0; i < g_plans.size(); ++i) {
        int id = ID_PLAN_FIRST + (int)i;
        UINT flags = MF_STRING;
        if (g_plans[i].active) {
            flags |= MF_CHECKED;
            defaultId = id;
        }
        AppendMenuW(menu, flags, id, g_plans[i].label.c_str());
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_POWER_OPTIONS, L"Power options...");
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"Exit");
    if (defaultId) SetMenuDefaultItem(menu, defaultId, FALSE);   // draws the active plan bold

    POINT pt = {};
    GetCursorPos(&pt);
    // A tray popup only dismisses itself when the owning window is foreground.
    SetForegroundWindow(g_hwnd);
    int command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN,
                                   pt.x, pt.y, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (command >= ID_PLAN_FIRST && command < ID_POWER_OPTIONS) {
        size_t index = (size_t)(command - ID_PLAN_FIRST);
        if (index < g_plans.size()) SwitchPlan(g_plans[index].guid);
    } else if (command == ID_POWER_OPTIONS) {
        ShellExecuteW(nullptr, L"open", L"control.exe", L"powercfg.cpl", nullptr, SW_SHOWNORMAL);
    } else if (command == ID_EXIT) {
        DestroyWindow(g_hwnd);
        return;
    }

    // Idle again: hand the pages back.
    KillTimer(g_hwnd, TIMER_TRIM);
    SetTimer(g_hwnd, TIMER_TRIM, TRIM_MS, nullptr);
}

static void AddTrayIcon()
{
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = g_icon ? g_icon : LoadIconW(nullptr, IDI_APPLICATION);
    Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

// ---------------------------------------------------------------- window

static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == g_taskbarCreated && g_taskbarCreated != 0) {
        // Explorer restarted and dropped every tray icon.
        AddTrayIcon();
        g_shownValid = false;
        UpdateTray(true);
        return 0;
    }

    switch (message) {
    case WM_TRAY: {
        UINT event = LOWORD(lParam);
        if (event == WM_LBUTTONUP || event == WM_RBUTTONUP || event == WM_CONTEXTMENU ||
            event == NIN_SELECT || event == NIN_KEYSELECT) {
            ShowPlanMenu();
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == TIMER_REFRESH) {
            UpdateTray(false);
        } else if (wParam == TIMER_TRIM) {
            KillTimer(hwnd, TIMER_TRIM);
            TrimWorkingSet();
        }
        return 0;
    case WM_ENDSESSION:
        if (wParam) DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_REFRESH);
        KillTimer(hwnd, TIMER_TRIM);
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        if (g_icon) {
            DestroyIcon(g_icon);
            g_icon = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------- hooks

// Writes UTF-8 text, used by the CLI hooks below so a test can read the output without a console.
static bool WriteUtf8File(const std::wstring& path, const std::wstring& text)
{
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string utf8(bytes, 0);
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), &utf8[0], bytes, nullptr, nullptr);

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(file, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    CloseHandle(file);
    return true;
}

// Returns -1 when the flag is not a hook, so the caller starts the tray normally.
static int RunHook(const std::wstring& flag, const std::wstring& argument)
{
    if (flag == L"--dump-plans") {
        std::vector<Plan> plans;
        if (!LoadPlans(plans)) return 2;

        std::wstring out;
        for (const Plan& p : plans) {
            wchar_t head[512];
            swprintf_s(head, L"%ls group=%d  label=", p.active ? L"[x]" : L"[ ]", p.group);
            out += head;
            out += p.label + L"\n";
            out += L"      name: " + p.name + L"\n";
            out += L"      guid: " + p.guid + L"\n";
        }
        return WriteUtf8File(argument, out) ? 0 : 3;
    }

    if (flag == L"--tray-probe") {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = g_instance;
        wc.lpszClassName = L"PowerSelectorTrayWnd";
        RegisterClassW(&wc);
        g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"PowerSelectorTrayWnd", L"", WS_POPUP,
                                 0, 0, 0, 0, nullptr, nullptr, g_instance, nullptr);
        if (!g_hwnd) return 4;
        g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

        AddTrayIcon();
        UpdateTray(true);
        const bool ok = g_shownValid;
        const std::wstring detail = g_shown.text;
        Sleep(400);
        DestroyWindow(g_hwnd);

        std::wstring out = std::wstring(ok ? L"tray icon updated: yes\n" : L"tray icon updated: no\n") +
                           L"tooltip: " + detail + L"\n";
        return WriteUtf8File(argument, out) ? (ok ? 0 : 5) : 3;
    }

    return -1;
}

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int)
{
    g_instance = instance;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 3) {
        int hook = RunHook(argv[1], argv[2]);
        if (hook >= 0) {
            LocalFree(argv);
            return hook;
        }
    }
    LocalFree(argv);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);

    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\PowerSelectorTray");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"PowerSelectorTrayWnd";
    RegisterClassW(&wc);

    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"PowerSelectorTrayWnd", L"", WS_POPUP,
                             0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (!g_hwnd) {
        CloseHandle(mutex);
        return 1;
    }

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    AddTrayIcon();          // empty shell slot first, then fill in icon + tooltip
    UpdateTray(true);

    SetTimer(g_hwnd, TIMER_REFRESH, REFRESH_MS, nullptr);
    SetTimer(g_hwnd, TIMER_TRIM, TRIM_MS, nullptr);   // trim once, shortly after startup

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return 0;
}
