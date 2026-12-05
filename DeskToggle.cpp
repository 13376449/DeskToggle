/**
 * DeskToggle v2.0 - 高稳定、低内存、防崩溃的 Win11 桌面图标双击隐藏工具
 *
 * 核心设计亮点：
 * 1. 双线程零阻塞防卡死架构：
 *    - 低级鼠标钩子 (WH_MOUSE_LL) 仅做 O(1) 无锁环形队列写入与合并通知，耗时微秒级，永不拖慢系统鼠标。
 *    - 所有跨进程桌面探测与消息发送 (SendMessageTimeoutW) 全部隔离在独立后台工作线程，
 *      即使 explorer.exe 卡顿、重启或崩溃，也绝不连带拖死主界面窗口或系统输入。
 * 2. 全方位意外与崩溃兜底：
 *    - 屏蔽阻塞型系统崩溃弹窗，注册顶层 SEH / CRT / C++ 异常处理，异常时第一时间卸载钩子并清理托盘，
 *      写入限长诊断日志至 %LOCALAPPDATA%\DeskToggle\crash.log 后安全退出。
 *    - 兼容 Explorer 重启 (TaskbarCreated 退避重试)、休眠唤醒、锁屏解锁、RDP 切换、显示器热插拔、
 *      高分多屏异构 DPI、系统关机注销、49.7 天计时回绕。
 * 3. 完美兼容 Win11 (含 24H2+) 与 Wallpaper Engine / Lively 动态壁纸：
 *    - 零进程注入（无 OpenProcess/VirtualAllocEx），使用原生 WM_COMMAND (0x7402) 指令与双重选中态校验。
 *    - 智能识别隐藏后的壁纸层，同时严格排除任务栏、小组件、右键菜单、重命名输入框及普通窗口。
 * 4. 完善交互与多重防误触：
 *    - 拖拽框选过滤、长按过滤、鼠标微动连点过滤、三击冷却防抖、修饰键忽略、右键/滚轮打断。
 *    - 托盘三态矢量图标（显示/隐藏/暂停）、全局快捷键 (Ctrl+Alt+D)、暂停检测、退出自动显示图标、
 *      一键急救恢复、精确路径开机自启、单实例二次启动气泡提醒。
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <psapi.h>
#include <shlobj.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <new>
#include <string>

#include "resource.h"

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "psapi.lib")
#endif

// 兼容较旧头文件可能缺失的 WTS / DPI 常量
#ifndef WM_WTSSESSION_CHANGE
#define WM_WTSSESSION_CHANGE 0x02B1
#endif
#ifndef WTS_CONSOLE_CONNECT
#define WTS_CONSOLE_CONNECT 0x1
#define WTS_CONSOLE_DISCONNECT 0x2
#define WTS_REMOTE_CONNECT 0x3
#define WTS_REMOTE_DISCONNECT 0x4
#define WTS_SESSION_LOGON 0x5
#define WTS_SESSION_LOGOFF 0x6
#define WTS_SESSION_LOCK 0x7
#define WTS_SESSION_UNLOCK 0x8
#endif
#ifndef NOTIFY_FOR_THIS_SESSION
#define NOTIFY_FOR_THIS_SESSION 0
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#ifndef PBT_APMRESUMEAUTOMATIC
#define PBT_APMRESUMEAUTOMATIC 0x0012
#endif
#ifndef PBT_APMRESUMESUSPEND
#define PBT_APMRESUMESUSPEND 0x0007
#endif
#ifndef PBT_APMSUSPEND
#define PBT_APMSUSPEND 0x0004
#endif
#ifndef MDT_EFFECTIVE_DPI
#define MDT_EFFECTIVE_DPI 0
#endif
#ifndef LLMHF_INJECTED
#define LLMHF_INJECTED 0x00000001
#endif
#ifndef LLMHF_LOWER_IL_INJECTED
#define LLMHF_LOWER_IL_INJECTED 0x00000002
#endif

namespace {

// ============================================================================
// 常量与消息定义
// ============================================================================
constexpr UINT WM_APP_TRAYICON          = WM_APP + 1;
constexpr UINT WM_APP_MOUSE_EVENT       = WM_APP + 2;
constexpr UINT WM_APP_STATE_UPDATED     = WM_APP + 3;
constexpr UINT WM_APP_WORKER_NOTIFY     = WM_APP + 4;

constexpr UINT TRAY_ICON_ID             = 1001;
constexpr int  HOTKEY_TOGGLE_ID         = 1;

constexpr UINT_PTR TIMER_TRAY_RETRY     = 101;
constexpr UINT_PTR TIMER_IDLE_TRIM      = 102;
constexpr UINT_PTR TIMER_HEALTH_CHECK   = 103;

constexpr UINT IDM_TOGGLE_ICONS         = 2001;
constexpr UINT IDM_PAUSE_DETECT         = 2002;
constexpr UINT IDM_HOTKEY_ENABLE        = 2003;
constexpr UINT IDM_RESTORE_ON_EXIT      = 2004;
constexpr UINT IDM_AUTOSTART            = 2005;
constexpr UINT IDM_EMERGENCY_RESET      = 2006;
constexpr UINT IDM_SHOW_STATUS          = 2007;
constexpr UINT IDM_EXIT                 = 2008;

// Windows 桌面原生“显示/隐藏桌面图标”命令 ID
constexpr WPARAM CMD_TOGGLE_ICONS       = 0x7402;

constexpr wchar_t APP_NAME[]            = L"DeskToggle";
constexpr wchar_t WINDOW_CLASS[]        = L"DeskToggle_HiddenHostWnd_v2";
constexpr wchar_t MUTEX_NAME[]          = L"Local\\DeskToggle_SingleInstance_Mutex_v2";
constexpr wchar_t ACTIVATE_MSG_NAME[]   = L"DeskToggle_ActivateExistingInstance_v2";
constexpr wchar_t REG_RUN_PATH[]        = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t REG_CFG_PATH[]        = L"Software\\DeskToggle";

// 防误触与防抖参数
constexpr ULONGLONG MIN_DBLCLICK_MS     = 35;    // 过滤鼠标微动异常连点
constexpr ULONGLONG MAX_CLICK_HOLD_MS   = 500;   // 超过 500ms 视为长按而非点击
constexpr ULONGLONG TOGGLE_COOLDOWN_MS  = 350;   // 切换后防抖冷却时间，防止三击连切
constexpr DWORD     POST_CLICK_WAIT_MS  = 45;    // 等待 Explorer 更新图标选中态的微小延迟
constexpr DWORD     QUERY_TIMEOUT_MS    = 300;   // 查询 ListView 超时时间（毫秒）
constexpr DWORD     COMMAND_TIMEOUT_MS  = 800;   // 发送切换命令超时时间（毫秒）
constexpr int       MAX_TRAY_RETRIES    = 12;    // 托盘添加最大退避重试次数
constexpr DWORD     MAX_LOG_FILE_BYTES  = 65536; // 诊断日志上限 64KB

// ============================================================================
// 数据结构定义
// ============================================================================

enum class MouseEvtKind : uint8_t {
    LeftDown = 1,
    LeftUp,
    Interrupt // 右键/中键/滚轮，用于打断双击序列
};

struct RawMouseEvent {
    MouseEvtKind kind = MouseEvtKind::Interrupt;
    POINT        pt   = { 0, 0 };
    ULONGLONG    tick = 0;
};

// 单生产者（钩子回调）单消费者（主线程）无锁环形队列，固定 64 槽位，零堆分配
class LockFreeMouseRing {
public:
    static constexpr size_t kCapacity = 64; // 必须为 2 的幂

    bool Push(const RawMouseEvent& evt) noexcept {
        const size_t head = m_head.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & (kCapacity - 1);
        if (next == m_tail.load(std::memory_order_acquire)) {
            // 队列满时丢弃新事件（例如极端连点器），绝不阻塞钩子或溢出消息队列
            return false;
        }
        m_buf[head] = evt;
        m_head.store(next, std::memory_order_release);
        return true;
    }

    bool Pop(RawMouseEvent& out) noexcept {
        const size_t tail = m_tail.load(std::memory_order_relaxed);
        if (tail == m_head.load(std::memory_order_acquire)) {
            return false;
        }
        out = m_buf[tail];
        m_tail.store((tail + 1) & (kCapacity - 1), std::memory_order_release);
        return true;
    }

    void Clear() noexcept {
        m_tail.store(m_head.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    RawMouseEvent       m_buf[kCapacity] = {};
    std::atomic<size_t> m_head{ 0 };
    std::atomic<size_t> m_tail{ 0 };
};

struct DesktopHandles {
    HWND hParent    = nullptr; // Progman 或承载 SHELLDLL_DefView 的 WorkerW
    HWND hShellView = nullptr; // SHELLDLL_DefView
    HWND hListView  = nullptr; // SysListView32
};

enum class WorkerTaskKind : uint8_t {
    None = 0,
    VerifyDoubleClick, // 验证桌面双击并切换
    ToggleNow,         // 立即切换（快捷键/菜单/托盘双击）
    EnsureVisible,     // 强制确保图标可见（退出自动恢复/急救）
    RefreshState       // 仅刷新图标可见状态
};

struct WorkerTask {
    WorkerTaskKind kind = WorkerTaskKind::None;
    POINT          pt   = { 0, 0 };
    bool           notifyUser = false;
};

struct UserConfig {
    bool hotkeyEnabled = true;
    bool restoreOnExit = true;
};

// ============================================================================
// 全局状态
// ============================================================================
HINSTANCE           g_hInstance          = nullptr;
HWND                g_hMainWnd           = nullptr;
HHOOK               g_hMouseHook         = nullptr;
HANDLE              g_hMutex             = nullptr;
UINT                g_uTaskbarCreated    = 0;
UINT                g_uActivateMsg       = 0;

HICON               g_hIconVisible       = nullptr;
HICON               g_hIconHidden        = nullptr;
HICON               g_hIconPaused        = nullptr;

UserConfig          g_config             = {};
std::atomic<bool>   g_isPaused{ false };
std::atomic<bool>   g_isSessionLocked{ false };
std::atomic<bool>   g_inTrayMenu{ false };
std::atomic<bool>   g_iconsVisible{ true };
std::atomic<bool>   g_trayAdded{ false };
std::atomic<bool>   g_hotkeyRegistered{ false };
std::atomic<bool>   g_exiting{ false };
std::atomic<bool>   g_mouseNotifyPending{ false };
std::atomic<ULONGLONG> g_lastToggleTick{ 0 };
std::atomic<ULONGLONG> g_toggleCount{ 0 };

int                 g_trayRetryCount     = 0;
bool                g_wtsRegistered      = false;

// 无锁鼠标事件缓冲
LockFreeMouseRing   g_mouseRing;

// 主线程双击状态机
struct ClickState {
    bool      hasFirstDown   = false;
    bool      firstReleased  = false;
    bool      firstValid     = false;
    POINT     firstDownPt    = { 0, 0 };
    ULONGLONG firstDownTick  = 0;
    ULONGLONG firstUpTick    = 0;
} g_clickState;

// 后台工作线程同步原语
CRITICAL_SECTION    g_workerLock;
bool                g_workerLockInit     = false;
HANDLE              g_hWorkerWakeEvent   = nullptr;
HANDLE              g_hWorkerStopEvent   = nullptr;
HANDLE              g_hWorkerDoneEvent   = nullptr; // 用于同步等待 EnsureVisible
HANDLE              g_hWorkerThread      = nullptr;
WorkerTask          g_pendingTask        = {};

// ============================================================================
// 动态加载系统 API（兼容不同 Win10/Win11 版本与工具链）
// ============================================================================
using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
using GetSystemMetricsForDpiFn        = int(WINAPI*)(int, UINT);
using GetDpiForMonitorFn              = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
using WTSRegisterSessionNotificationFn   = BOOL(WINAPI*)(HWND, DWORD);
using WTSUnRegisterSessionNotificationFn = BOOL(WINAPI*)(HWND);

GetSystemMetricsForDpiFn g_pGetSystemMetricsForDpi = nullptr;
GetDpiForMonitorFn       g_pGetDpiForMonitor       = nullptr;
HMODULE                  g_hShcoreDll              = nullptr;
HMODULE                  g_hWtsApiDll              = nullptr;
WTSUnRegisterSessionNotificationFn g_pWtsUnregister = nullptr;

// ============================================================================
// 1. 轻量诊断日志（限长，写入失败静默忽略，绝不抛错）
// ============================================================================
void WriteDiagnosticLog(const wchar_t* level, const wchar_t* message) noexcept {
    try {
        wchar_t localAppData[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0) {
            return;
        }
        std::wstring dirPath = std::wstring(localAppData) + L"\\DeskToggle";
        CreateDirectoryW(dirPath.c_str(), nullptr);
        std::wstring logPath = dirPath + L"\\crash.log";

        // 超过大小上限则覆盖重写，防止撑爆磁盘
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        DWORD disposition = OPEN_ALWAYS;
        if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
            if (fad.nFileSizeHigh > 0 || fad.nFileSizeLow >= MAX_LOG_FILE_BYTES) {
                disposition = CREATE_ALWAYS;
            }
        }

        HANDLE hFile = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                                   nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            return;
        }

        SYSTEMTIME st = {};
        GetLocalTime(&st);
        wchar_t line[512] = {};
        swprintf(line, ARRAYSIZE(line),
                 L"[%04u-%02u-%02u %02u:%02u:%02u] [%ls] %ls\r\n",
                 st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond,
                 level ? level : L"INFO",
                 message ? message : L"");

        // 转为 UTF-8 写入
        char utf8[1024] = {};
        int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr);
        if (bytes > 1) {
            DWORD written = 0;
            WriteFile(hFile, utf8, static_cast<DWORD>(bytes - 1), &written, nullptr);
        }
        CloseHandle(hFile);
    } catch (...) {
        // 日志写入自身绝对不能引发二次异常
    }
}

// ============================================================================
// 2. 紧急安全清理（供异常处理器调用，极简且只做最安全操作）
// ============================================================================
void EmergencyUnhookAndCleanup() noexcept {
    // 第一优先级：立即卸载低级鼠标钩子，绝对避免拖死整个系统鼠标输入
    HHOOK hook = g_hMouseHook;
    g_hMouseHook = nullptr;
    if (hook) {
        UnhookWindowsHookEx(hook);
    }

    // 第二优先级：清理系统托盘图标，避免残留幽灵图标
    HWND hWnd = g_hMainWnd;
    if (hWnd && g_trayAdded.exchange(false)) {
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = hWnd;
        nid.uID    = TRAY_ICON_ID;
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
}

LONG WINAPI TopLevelExceptionFilter(EXCEPTION_POINTERS* pExInfo) noexcept {
    EmergencyUnhookAndCleanup();

    wchar_t buf[256] = {};
    if (pExInfo && pExInfo->ExceptionRecord) {
        swprintf(buf, ARRAYSIZE(buf),
                 L"捕获未处理异常 Code=0x%08lX Addr=%p，已安全卸载鼠标钩子并清理托盘。",
                 pExInfo->ExceptionRecord->ExceptionCode,
                 pExInfo->ExceptionRecord->ExceptionAddress);
    } else {
        lstrcpynW(buf, L"捕获未知异常，已安全卸载鼠标钩子并清理托盘。", ARRAYSIZE(buf));
    }
    WriteDiagnosticLog(L"FATAL", buf);

    // 静默安全退出，避免弹出阻塞型系统崩溃框影响用户主界面
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_EXECUTE_HANDLER;
}

void HandleCppTerminate() noexcept {
    EmergencyUnhookAndCleanup();
    WriteDiagnosticLog(L"FATAL", L"触发 std::terminate，已安全卸载鼠标钩子并退出。");
    TerminateProcess(GetCurrentProcess(), 1);
}

#ifdef _MSC_VER
void InvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    EmergencyUnhookAndCleanup();
    WriteDiagnosticLog(L"FATAL", L"触发 CRT InvalidParameter，已安全卸载鼠标钩子并退出。");
    TerminateProcess(GetCurrentProcess(), 1);
}
void PurecallHandler() {
    EmergencyUnhookAndCleanup();
    WriteDiagnosticLog(L"FATAL", L"触发 Purecall，已安全卸载鼠标钩子并退出。");
    TerminateProcess(GetCurrentProcess(), 1);
}
#endif

void InstallCrashGuards() noexcept {
    // 屏蔽 Windows 崩溃弹窗与严重错误对话框，避免冻结界面
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(TopLevelExceptionFilter);
    std::set_terminate(HandleCppTerminate);
#ifdef _MSC_VER
    _set_invalid_parameter_handler(InvalidParameterHandler);
    _set_purecall_handler(PurecallHandler);
#endif
}

// ============================================================================
// 3. 基础工具：内存裁剪、DPI 感知、路径获取、配置持久化
// ============================================================================
void TrimProcessMemory() noexcept {
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

template <typename Fn>
Fn GetProcAddressTyped(HMODULE hMod, const char* name) noexcept {
    if (!hMod || !name) return nullptr;
    FARPROC raw = GetProcAddress(hMod, name);
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(raw), "Function pointer size mismatch");
    std::memcpy(&fn, &raw, sizeof(fn));
    return fn;
}

void InitDynamicApis() noexcept {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        auto pSetDpi = GetProcAddressTyped<SetProcessDpiAwarenessContextFn>(
            hUser32, "SetProcessDpiAwarenessContext");
        if (pSetDpi) {
            pSetDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        } else {
            SetProcessDPIAware();
        }
        g_pGetSystemMetricsForDpi = GetProcAddressTyped<GetSystemMetricsForDpiFn>(
            hUser32, "GetSystemMetricsForDpi");
    } else {
        SetProcessDPIAware();
    }

    g_hShcoreDll = LoadLibraryW(L"shcore.dll");
    if (g_hShcoreDll) {
        g_pGetDpiForMonitor = GetProcAddressTyped<GetDpiForMonitorFn>(
            g_hShcoreDll, "GetDpiForMonitor");
    }
}

UINT GetDpiAtPoint(POINT pt) noexcept {
    UINT dpiX = 96, dpiY = 96;
    if (g_pGetDpiForMonitor) {
        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (hMon && SUCCEEDED(g_pGetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
            if (dpiX >= 96 && dpiX <= 960) {
                return dpiX;
            }
        }
    }
    HDC hdc = GetDC(nullptr);
    if (hdc) {
        int d = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(nullptr, hdc);
        if (d >= 96) return static_cast<UINT>(d);
    }
    return 96;
}

int GetScaledMetric(int index, UINT dpi, int minAt96) noexcept {
    int val = 0;
    if (g_pGetSystemMetricsForDpi) {
        val = g_pGetSystemMetricsForDpi(index, dpi);
    } else {
        val = GetSystemMetrics(index);
    }
    int minScaled = MulDiv(minAt96, static_cast<int>(dpi), 96);
    if (val < minScaled) val = minScaled;
    return val;
}

// 获取当前可执行文件的完整路径（支持超长路径）
std::wstring GetCurrentExePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
        if (len == 0) {
            return L"";
        }
        if (len < path.size() - 1) {
            path.resize(len);
            return path;
        }
        if (path.size() >= 32768) {
            return L"";
        }
        path.resize(path.size() * 2);
    }
}

void LoadUserConfig() noexcept {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_CFG_PATH, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    DWORD val = 0, type = 0, size = sizeof(val);
    if (RegQueryValueExW(hKey, L"HotkeyEnabled", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS
        && type == REG_DWORD) {
        g_config.hotkeyEnabled = (val != 0);
    }
    size = sizeof(val);
    if (RegQueryValueExW(hKey, L"RestoreOnExit", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS
        && type == REG_DWORD) {
        g_config.restoreOnExit = (val != 0);
    }
    RegCloseKey(hKey);
}

void SaveUserConfig() noexcept {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_CFG_PATH, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return;
    }
    DWORD hotkeyVal  = g_config.hotkeyEnabled ? 1u : 0u;
    DWORD restoreVal = g_config.restoreOnExit ? 1u : 0u;
    RegSetValueExW(hKey, L"HotkeyEnabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&hotkeyVal), sizeof(hotkeyVal));
    RegSetValueExW(hKey, L"RestoreOnExit", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&restoreVal), sizeof(restoreVal));
    RegCloseKey(hKey);
}

// ============================================================================
// 4. 开机自启动管理（精确匹配当前 exe 路径，移动后自动识别失效）
// ============================================================================
bool IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_PATH, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD dwType = 0;
    DWORD dwBytes = 0;
    LONG rc = RegQueryValueExW(hKey, APP_NAME, nullptr, &dwType, nullptr, &dwBytes);
    if (rc != ERROR_SUCCESS || (dwType != REG_SZ && dwType != REG_EXPAND_SZ) || dwBytes < sizeof(wchar_t)) {
        RegCloseKey(hKey);
        return false;
    }

    std::wstring regVal(dwBytes / sizeof(wchar_t), L'\0');
    rc = RegQueryValueExW(hKey, APP_NAME, nullptr, &dwType, reinterpret_cast<BYTE*>(&regVal[0]), &dwBytes);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    // 去掉尾部多余空字符
    while (!regVal.empty() && regVal.back() == L'\0') {
        regVal.pop_back();
    }

    std::wstring curExe = GetCurrentExePath();
    if (curExe.empty()) {
        return false;
    }
    std::wstring expectedQuoted = L"\"" + curExe + L"\"";
    return (_wcsicmp(regVal.c_str(), expectedQuoted.c_str()) == 0 ||
            _wcsicmp(regVal.c_str(), curExe.c_str()) == 0);
}

bool SetAutoStart(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_PATH, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enable) {
        std::wstring exePath = GetCurrentExePath();
        if (!exePath.empty()) {
            std::wstring quoted = L"\"" + exePath + L"\"";
            DWORD bytes = static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(hKey, APP_NAME, 0, REG_SZ,
                                 reinterpret_cast<const BYTE*>(quoted.c_str()), bytes) == ERROR_SUCCESS);
        }
    } else {
        LONG rc = RegDeleteValueW(hKey, APP_NAME);
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hKey);
    return ok;
}

// ============================================================================
// 5. 桌面层级探测与精准判定（只在后台工作线程中调用，绝不阻塞 UI 与钩子）
// ============================================================================
bool GetWindowClassSafe(HWND hWnd, wchar_t* buf, int cch) noexcept {
    if (!hWnd || !buf || cch <= 0) return false;
    buf[0] = L'\0';
    return GetClassNameW(hWnd, buf, cch) > 0;
}

BOOL CALLBACK FindDesktopWorkerProc(HWND hWnd, LPARAM lParam) noexcept {
    HWND hShellView = FindWindowExW(hWnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (hShellView != nullptr) {
        auto* pOut = reinterpret_cast<DesktopHandles*>(lParam);
        pOut->hParent    = hWnd;
        pOut->hShellView = hShellView;
        pOut->hListView  = FindWindowExW(hShellView, nullptr, L"SysListView32", nullptr);
        return FALSE;
    }
    return TRUE;
}

DesktopHandles GetDesktopHandles() noexcept {
    DesktopHandles dh;

    // 优先检查 Progman（标准 Win10/Win11 及 Win11 24H2+）
    HWND hProgman = FindWindowW(L"Progman", nullptr);
    if (hProgman && IsWindow(hProgman)) {
        HWND hShellView = FindWindowExW(hProgman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (hShellView && IsWindow(hShellView)) {
            dh.hParent    = hProgman;
            dh.hShellView = hShellView;
            dh.hListView  = FindWindowExW(hShellView, nullptr, L"SysListView32", nullptr);
            return dh;
        }
    }

    // 兼容 Wallpaper Engine / Lively Wallpaper 创建的多层 WorkerW 结构
    EnumWindows(FindDesktopWorkerProc, reinterpret_cast<LPARAM>(&dh));
    return dh;
}

bool IsDesktopIconsVisible(const DesktopHandles& dh) noexcept {
    return (dh.hListView != nullptr && IsWindow(dh.hListView) && IsWindowVisible(dh.hListView) != FALSE);
}

// 检查桌面是否正在重命名图标（存在可见 Edit 子窗口）
bool IsDesktopRenaming(const DesktopHandles& dh) noexcept {
    if (!dh.hListView || !IsWindow(dh.hListView)) return false;
    HWND hEdit = FindWindowExW(dh.hListView, nullptr, L"Edit", nullptr);
    return (hEdit != nullptr && IsWindowVisible(hEdit) != FALSE);
}

// 检查当前是否处于菜单弹出或窗口拖拽调整模式
bool IsSystemInMenuOrMoveMode() noexcept {
    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(0, &gti)) {
        const DWORD busyFlags = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
        if (gti.flags & busyFlags) {
            return true;
        }
    }
    return false;
}

// 严格排除非桌面系统 UI 与弹窗控件
bool IsExcludedWindowClass(const wchar_t* cls) noexcept {
    if (!cls || cls[0] == L'\0') return true;
    static const wchar_t* const kExcluded[] = {
        L"Edit",
        L"#32768",                              // 右键上下文菜单
        L"#32770",                              // 系统对话框
        L"Shell_TrayWnd",                       // 主屏任务栏
        L"Shell_SecondaryTrayWnd",              // 副屏任务栏
        L"NotifyIconOverflowWindow",            // 托盘溢出窗口
        L"TopLevelWindowForOverflowXamlIsland", // Win11 托盘溢出 XAML
        L"Windows.UI.Core.CoreWindow",          // 开始菜单/搜索/通知中心/小组件
        L"ApplicationFrameWindow",              // UWP 应用
        L"XamlExplorerHostIslandWindow",        // 任务视图/Snap 布局
        L"MultitaskingViewFrame",               // Alt+Tab 视图
        L"ForegroundStaging"
    };
    for (const wchar_t* ex : kExcluded) {
        if (_wcsicmp(cls, ex) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * 精准判断屏幕坐标是否落在桌面空白/壁纸层区域
 * - 图标显示时：点中 SysListView32 / SHELLDLL_DefView / Progman / 桌面 WorkerW
 * - 图标隐藏时：同样兼容点穿到 Wallpaper Engine / Lively 的底层壁纸子窗口
 */
bool IsPointOnDesktop(POINT pt, const DesktopHandles& dh) noexcept {
    if (!dh.hShellView || !IsWindow(dh.hShellView)) return false;
    if (IsDesktopRenaming(dh)) return false;

    HWND hUnder = WindowFromPoint(pt);
    if (!hUnder || !IsWindow(hUnder)) return false;

    wchar_t clsUnder[128] = {};
    if (GetWindowClassSafe(hUnder, clsUnder, ARRAYSIZE(clsUnder))) {
        if (IsExcludedWindowClass(clsUnder)) {
            return false;
        }
    }

    // 直接命中桌面三层核心句柄之一
    if (hUnder == dh.hListView || hUnder == dh.hShellView || hUnder == dh.hParent) {
        return true;
    }

    // 检查顶层祖先：兼容 Win11 24H2 Progman 内部壁纸层与 Wallpaper Engine/Lively 挂载在 WorkerW 下的壁纸渲染窗
    HWND hRoot = GetAncestor(hUnder, GA_ROOT);
    if (!hRoot || !IsWindow(hRoot)) return false;

    if (hRoot == dh.hParent) {
        return true;
    }

    wchar_t clsRoot[128] = {};
    if (!GetWindowClassSafe(hRoot, clsRoot, ARRAYSIZE(clsRoot))) {
        return false;
    }
    if (IsExcludedWindowClass(clsRoot)) {
        return false;
    }

    // 仅当顶层窗口是 Progman 或无标题栏/无边框的底层 WorkerW 壁纸宿主时，才认为是桌面
    if (_wcsicmp(clsRoot, L"Progman") == 0 || _wcsicmp(clsRoot, L"WorkerW") == 0) {
        LONG_PTR style = GetWindowLongPtrW(hRoot, GWL_STYLE);
        if ((style & WS_CAPTION) != 0 || (style & WS_THICKFRAME) != 0 || IsIconic(hRoot)) {
            return false;
        }
        return true;
    }

    return false;
}

// 向 SHELLDLL_DefView 安全发送原生切换命令（带超时保护，不卡死）
bool SendToggleDesktopCommand(const DesktopHandles& dh) noexcept {
    if (!dh.hShellView || !IsWindow(dh.hShellView)) return false;
    DWORD_PTR dwResult = 0;
    LRESULT ok = SendMessageTimeoutW(
        dh.hShellView,
        WM_COMMAND,
        CMD_TOGGLE_ICONS,
        0,
        SMTO_ABORTIFHUNG | SMTO_BLOCK,
        COMMAND_TIMEOUT_MS,
        &dwResult
    );
    return (ok != 0);
}

// 可中断睡眠：退出时立刻唤醒，绝不阻塞关机/退出
bool InterruptibleSleep(DWORD ms) noexcept {
    if (!g_hWorkerStopEvent) {
        Sleep(ms);
        return !g_exiting.load(std::memory_order_acquire);
    }
    DWORD wait = WaitForSingleObject(g_hWorkerStopEvent, ms);
    return (wait == WAIT_TIMEOUT && !g_exiting.load(std::memory_order_acquire));
}

// 判断是否有桌面图标处于选中状态（双接口校验，零进程注入，零杀软误报）
bool HasAnyDesktopIconSelected(HWND hListView, bool& querySucceeded) noexcept {
    querySucceeded = false;
    if (!hListView || !IsWindow(hListView)) return false;

    DWORD_PTR selectedCount = 0;
    if (!SendMessageTimeoutW(hListView, LVM_GETSELECTEDCOUNT, 0, 0,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, QUERY_TIMEOUT_MS, &selectedCount)) {
        return false;
    }
    if (selectedCount > 0) {
        querySucceeded = true;
        return true;
    }

    // 二次确认：检查是否存在第一个选中项索引
    DWORD_PTR firstSelected = static_cast<DWORD_PTR>(-1);
    if (!SendMessageTimeoutW(hListView, LVM_GETNEXTITEM, static_cast<WPARAM>(-1),
                             MAKELPARAM(LVNI_SELECTED, 0),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, QUERY_TIMEOUT_MS, &firstSelected)) {
        return false;
    }
    querySucceeded = true;
    return (static_cast<intptr_t>(firstSelected) != -1);
}

// ============================================================================
// 6. 后台工作线程（完全隔离所有跨进程阻塞交互）
// ============================================================================
void ExecuteWorkerTask(const WorkerTask& task) noexcept {
    try {
        DesktopHandles dh = GetDesktopHandles();
        bool visibleBefore = IsDesktopIconsVisible(dh);
        g_iconsVisible.store(visibleBefore, std::memory_order_release);

        if (task.kind == WorkerTaskKind::RefreshState) {
            if (g_hMainWnd && IsWindow(g_hMainWnd)) {
                PostMessageW(g_hMainWnd, WM_APP_STATE_UPDATED, visibleBefore ? 1 : 0, 0);
            }
            return;
        }

        if (task.kind == WorkerTaskKind::EnsureVisible) {
            if (!visibleBefore && dh.hShellView) {
                if (SendToggleDesktopCommand(dh)) {
                    InterruptibleSleep(60);
                    dh = GetDesktopHandles();
                    visibleBefore = IsDesktopIconsVisible(dh);
                    g_iconsVisible.store(visibleBefore, std::memory_order_release);
                }
            }
            if (g_hMainWnd && IsWindow(g_hMainWnd)) {
                PostMessageW(g_hMainWnd, WM_APP_STATE_UPDATED, visibleBefore ? 1 : 0, task.notifyUser ? 2 : 0);
            }
            return;
        }

        if (task.kind == WorkerTaskKind::ToggleNow) {
            if (!dh.hShellView) {
                if (task.notifyUser && g_hMainWnd && IsWindow(g_hMainWnd)) {
                    PostMessageW(g_hMainWnd, WM_APP_WORKER_NOTIFY, 1, 0);
                }
                return;
            }
            if (SendToggleDesktopCommand(dh)) {
                g_lastToggleTick.store(GetTickCount64(), std::memory_order_release);
                g_toggleCount.fetch_add(1, std::memory_order_relaxed);
                InterruptibleSleep(60);
                dh = GetDesktopHandles();
                bool visibleAfter = IsDesktopIconsVisible(dh);
                g_iconsVisible.store(visibleAfter, std::memory_order_release);
                if (g_hMainWnd && IsWindow(g_hMainWnd)) {
                    PostMessageW(g_hMainWnd, WM_APP_STATE_UPDATED, visibleAfter ? 1 : 0, 0);
                }
            }
            return;
        }

        if (task.kind == WorkerTaskKind::VerifyDoubleClick) {
            // 防抖冷却期内忽略
            ULONGLONG now = GetTickCount64();
            if (now - g_lastToggleTick.load(std::memory_order_acquire) < TOGGLE_COOLDOWN_MS) {
                return;
            }
            if (g_isPaused.load(std::memory_order_acquire) ||
                g_isSessionLocked.load(std::memory_order_acquire) ||
                g_inTrayMenu.load(std::memory_order_acquire)) {
                return;
            }
            if (IsSystemInMenuOrMoveMode()) {
                return;
            }
            if (!IsPointOnDesktop(task.pt, dh)) {
                return;
            }

            if (!visibleBefore) {
                // 图标当前处于隐藏状态：双击桌面空白处直接恢复显示
                if (SendToggleDesktopCommand(dh)) {
                    g_lastToggleTick.store(GetTickCount64(), std::memory_order_release);
                    g_toggleCount.fetch_add(1, std::memory_order_relaxed);
                    InterruptibleSleep(60);
                    dh = GetDesktopHandles();
                    bool visibleAfter = IsDesktopIconsVisible(dh);
                    g_iconsVisible.store(visibleAfter, std::memory_order_release);
                    if (g_hMainWnd && IsWindow(g_hMainWnd)) {
                        PostMessageW(g_hMainWnd, WM_APP_STATE_UPDATED, visibleAfter ? 1 : 0, 0);
                    }
                }
                return;
            }

            // 图标当前可见：短暂等待 45ms，确保 Explorer 已经处理完双击鼠标消息并更新图标选中态
            if (!InterruptibleSleep(POST_CLICK_WAIT_MS)) {
                return;
            }

            // 再次确认修饰键、菜单状态、桌面重命名状态与鼠标下窗口
            if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ||
                (GetAsyncKeyState(VK_SHIFT) & 0x8000) ||
                (GetAsyncKeyState(VK_MENU) & 0x8000) ||
                (GetAsyncKeyState(VK_LWIN) & 0x8000) ||
                (GetAsyncKeyState(VK_RWIN) & 0x8000)) {
                return;
            }
            if (IsSystemInMenuOrMoveMode()) {
                return;
            }

            // 重新获取当前鼠标坐标，确保双击后没有瞬间弹出新窗口（例如双击图标打开了程序）
            POINT curPt = task.pt;
            GetCursorPos(&curPt);
            dh = GetDesktopHandles();
            if (!IsPointOnDesktop(task.pt, dh) || !IsPointOnDesktop(curPt, dh)) {
                return;
            }

            bool queryOk = false;
            bool hasSelected = HasAnyDesktopIconSelected(dh.hListView, queryOk);
            if (!queryOk || hasSelected) {
                // 查询超时或有图标被选中，绝不误隐藏
                return;
            }

            // 安全执行隐藏
            if (SendToggleDesktopCommand(dh)) {
                g_lastToggleTick.store(GetTickCount64(), std::memory_order_release);
                g_toggleCount.fetch_add(1, std::memory_order_relaxed);
                InterruptibleSleep(60);
                dh = GetDesktopHandles();
                bool visibleAfter = IsDesktopIconsVisible(dh);
                g_iconsVisible.store(visibleAfter, std::memory_order_release);
                if (g_hMainWnd && IsWindow(g_hMainWnd)) {
                    PostMessageW(g_hMainWnd, WM_APP_STATE_UPDATED, visibleAfter ? 1 : 0, 0);
                }
            }
        }
    } catch (...) {
        WriteDiagnosticLog(L"ERROR", L"后台工作线程捕获到异常，已隔离恢复。");
    }
}

DWORD WINAPI WorkerThreadProc(LPVOID) noexcept {
    HANDLE handles[2] = { g_hWorkerStopEvent, g_hWorkerWakeEvent };
    for (;;) {
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || g_exiting.load(std::memory_order_acquire)) {
            // 退出前如果还有挂起的 EnsureVisible 任务，执行一次后再退出
            WorkerTask lastTask = {};
            EnterCriticalSection(&g_workerLock);
            if (g_pendingTask.kind == WorkerTaskKind::EnsureVisible) {
                lastTask = g_pendingTask;
                g_pendingTask.kind = WorkerTaskKind::None;
            }
            LeaveCriticalSection(&g_workerLock);
            if (lastTask.kind == WorkerTaskKind::EnsureVisible) {
                ExecuteWorkerTask(lastTask);
            }
            if (g_hWorkerDoneEvent) SetEvent(g_hWorkerDoneEvent);
            break;
        }
        if (wait == WAIT_OBJECT_0 + 1) {
            WorkerTask task = {};
            EnterCriticalSection(&g_workerLock);
            task = g_pendingTask;
            g_pendingTask.kind = WorkerTaskKind::None;
            LeaveCriticalSection(&g_workerLock);

            if (task.kind != WorkerTaskKind::None) {
                ExecuteWorkerTask(task);
            }
            if (g_hWorkerDoneEvent) SetEvent(g_hWorkerDoneEvent);
        }
    }
    return 0;
}

void EnqueueWorkerTask(WorkerTaskKind kind, POINT pt = { 0, 0 }, bool notifyUser = false) noexcept {
    if (!g_workerLockInit || !g_hWorkerWakeEvent) return;
    EnterCriticalSection(&g_workerLock);
    // 高优先级任务（EnsureVisible / ToggleNow）不被低优先级 RefreshState 覆盖
    bool canOverwrite = true;
    if (kind == WorkerTaskKind::RefreshState &&
        (g_pendingTask.kind == WorkerTaskKind::ToggleNow ||
         g_pendingTask.kind == WorkerTaskKind::EnsureVisible ||
         g_pendingTask.kind == WorkerTaskKind::VerifyDoubleClick)) {
        canOverwrite = false;
    }
    if (canOverwrite) {
        g_pendingTask.kind       = kind;
        g_pendingTask.pt         = pt;
        g_pendingTask.notifyUser = notifyUser;
        if (g_hWorkerDoneEvent) ResetEvent(g_hWorkerDoneEvent);
        SetEvent(g_hWorkerWakeEvent);
    }
    LeaveCriticalSection(&g_workerLock);
}

// ============================================================================
// 7. 低级鼠标钩子（微秒级无锁入队，绝不拖慢或卡死系统鼠标）
// ============================================================================
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
    if (nCode == HC_ACTION && lParam != 0) {
        if (!g_isPaused.load(std::memory_order_relaxed) &&
            !g_isSessionLocked.load(std::memory_order_relaxed) &&
            !g_inTrayMenu.load(std::memory_order_relaxed) &&
            !g_exiting.load(std::memory_order_relaxed)) {

            MouseEvtKind kind = static_cast<MouseEvtKind>(0);
            if (wParam == WM_LBUTTONDOWN) {
                kind = MouseEvtKind::LeftDown;
            } else if (wParam == WM_LBUTTONUP) {
                kind = MouseEvtKind::LeftUp;
            } else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN ||
                       wParam == WM_MOUSEWHEEL  || wParam == WM_MOUSEHWHEEL) {
                kind = MouseEvtKind::Interrupt;
            }

            if (kind != static_cast<MouseEvtKind>(0)) {
                const auto* pMouse = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
                // 忽略软件模拟注入点击
                if ((pMouse->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) == 0) {
                    RawMouseEvent evt;
                    evt.kind = kind;
                    evt.pt   = pMouse->pt;
                    evt.tick = GetTickCount64();
                    if (g_mouseRing.Push(evt)) {
                        // 合并唤醒通知，确保消息队列永远不会堆积
                        if (!g_mouseNotifyPending.exchange(true, std::memory_order_acq_rel)) {
                            if (g_hMainWnd) {
                                PostMessageW(g_hMainWnd, WM_APP_MOUSE_EVENT, 0, 0);
                            }
                        }
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_hMouseHook, nCode, wParam, lParam);
}

bool InstallOrReinstallMouseHook() noexcept {
    if (g_hMouseHook) {
        UnhookWindowsHookEx(g_hMouseHook);
        g_hMouseHook = nullptr;
    }
    g_hMouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, g_hInstance, 0);
    if (!g_hMouseHook) {
        WriteDiagnosticLog(L"WARN", L"安装 WH_MOUSE_LL 鼠标钩子失败。");
        return false;
    }
    return true;
}

// ============================================================================
// 8. 双击防误触状态机（运行在主线程，零跨进程阻塞）
// ============================================================================
void ResetClickState() noexcept {
    g_clickState.hasFirstDown  = false;
    g_clickState.firstReleased = false;
    g_clickState.firstValid    = false;
    g_clickState.firstDownPt   = { 0, 0 };
    g_clickState.firstDownTick = 0;
    g_clickState.firstUpTick   = 0;
}

bool AreModifiersPressed() noexcept {
    return ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_LWIN)    & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_RWIN)    & 0x8000) != 0);
}

void ProcessSingleMouseEvent(const RawMouseEvent& evt) noexcept {
    if (g_isPaused.load(std::memory_order_acquire) ||
        g_isSessionLocked.load(std::memory_order_acquire) ||
        g_inTrayMenu.load(std::memory_order_acquire)) {
        ResetClickState();
        return;
    }

    if (evt.kind == MouseEvtKind::Interrupt) {
        ResetClickState();
        return;
    }

    if (AreModifiersPressed()) {
        ResetClickState();
        return;
    }

    if (evt.kind == MouseEvtKind::LeftUp) {
        if (g_clickState.hasFirstDown && !g_clickState.firstReleased) {
            g_clickState.firstReleased = true;
            g_clickState.firstUpTick   = evt.tick;

            UINT dpi   = GetDpiAtPoint(evt.pt);
            int dragX  = GetScaledMetric(SM_CXDRAG, dpi, 6);
            int dragY  = GetScaledMetric(SM_CYDRAG, dpi, 6);
            ULONGLONG holdMs = (evt.tick >= g_clickState.firstDownTick) ? (evt.tick - g_clickState.firstDownTick) : 0;

            bool movedTooFar = (std::abs(evt.pt.x - g_clickState.firstDownPt.x) > dragX) ||
                               (std::abs(evt.pt.y - g_clickState.firstDownPt.y) > dragY);
            if (movedTooFar || holdMs > MAX_CLICK_HOLD_MS) {
                // 用户进行了拖拽框选或长按，作废这次点击
                ResetClickState();
            } else {
                g_clickState.firstValid = true;
            }
        }
        return;
    }

    // 处理 MouseEvtKind::LeftDown
    UINT rawDblTime = GetDoubleClickTime();
    ULONGLONG maxDblMs = (rawDblTime >= 200 && rawDblTime <= 1000) ? rawDblTime : 500;

    UINT dpi  = GetDpiAtPoint(evt.pt);
    int maxDx = GetScaledMetric(SM_CXDOUBLECLK, dpi, 8);
    int maxDy = GetScaledMetric(SM_CYDOUBLECLK, dpi, 8);

    if (g_clickState.hasFirstDown && g_clickState.firstValid) {
        ULONGLONG dt = (evt.tick >= g_clickState.firstDownTick) ? (evt.tick - g_clickState.firstDownTick) : 0;
        bool withinDist = (std::abs(evt.pt.x - g_clickState.firstDownPt.x) <= maxDx) &&
                          (std::abs(evt.pt.y - g_clickState.firstDownPt.y) <= maxDy);

        if (dt < MIN_DBLCLICK_MS) {
            // 极短间隔视为鼠标微动硬件抖动连点，忽略此次抖动
            return;
        }

        if (dt <= maxDblMs && withinDist) {
            // 匹配到有效双击！立即重置状态防止三击连发，然后交由后台线程验证并切换
            ResetClickState();
            EnqueueWorkerTask(WorkerTaskKind::VerifyDoubleClick, evt.pt, false);
            return;
        }
    }

    // 作为新一轮首次点击记录
    g_clickState.hasFirstDown  = true;
    g_clickState.firstReleased = false;
    g_clickState.firstValid    = false;
    g_clickState.firstDownPt   = evt.pt;
    g_clickState.firstDownTick = evt.tick;
    g_clickState.firstUpTick   = 0;
}

void DrainMouseEvents() noexcept {
    g_mouseNotifyPending.store(false, std::memory_order_release);
    RawMouseEvent evt;
    while (g_mouseRing.Pop(evt)) {
        ProcessSingleMouseEvent(evt);
    }
}

// ============================================================================
// 9. 系统托盘图标、气泡提示与右键菜单
// ============================================================================
HICON GetCurrentTrayIconHandle() noexcept {
    if (g_isPaused.load(std::memory_order_acquire)) {
        return g_hIconPaused ? g_hIconPaused : LoadIconW(nullptr, IDI_WARNING);
    }
    if (!g_iconsVisible.load(std::memory_order_acquire)) {
        return g_hIconHidden ? g_hIconHidden : LoadIconW(nullptr, IDI_APPLICATION);
    }
    return g_hIconVisible ? g_hIconVisible : LoadIconW(nullptr, IDI_APPLICATION);
}

const wchar_t* GetCurrentTrayTooltip() noexcept {
    if (g_isPaused.load(std::memory_order_acquire)) {
        return L"DeskToggle - 已暂停双击检测（右键恢复）";
    }
    if (!g_iconsVisible.load(std::memory_order_acquire)) {
        return L"DeskToggle - 桌面图标已隐藏（双击桌面或 Ctrl+Alt+D 显示）";
    }
    return L"DeskToggle - 桌面图标已显示（双击空白处隐藏）";
}

bool AddOrUpdateTrayIcon(HWND hWnd, bool forceAdd) noexcept {
    if (!hWnd || !IsWindow(hWnd)) return false;

    NOTIFYICONDATAW nid = {};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hWnd;
    nid.uID              = TRAY_ICON_ID;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAYICON;
    nid.hIcon            = GetCurrentTrayIconHandle();
    lstrcpynW(nid.szTip, GetCurrentTrayTooltip(), ARRAYSIZE(nid.szTip));

    BOOL ok = FALSE;
    if (forceAdd || !g_trayAdded.load(std::memory_order_acquire)) {
        ok = Shell_NotifyIconW(NIM_ADD, &nid);
        if (!ok) {
            // 可能已存在，尝试 NIM_MODIFY
            ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
        if (ok) {
            g_trayAdded.store(true, std::memory_order_release);
            g_trayRetryCount = 0;
            KillTimer(hWnd, TIMER_TRAY_RETRY);
        } else {
            g_trayAdded.store(false, std::memory_order_release);
        }
    } else {
        ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
        if (!ok) {
            ok = Shell_NotifyIconW(NIM_ADD, &nid);
            g_trayAdded.store(ok != FALSE, std::memory_order_release);
        }
    }
    return (ok != FALSE);
}

void ScheduleTrayAddWithRetry(HWND hWnd) noexcept {
    if (AddOrUpdateTrayIcon(hWnd, true)) {
        return;
    }
    if (g_trayRetryCount < MAX_TRAY_RETRIES) {
        ++g_trayRetryCount;
        UINT delayMs = (g_trayRetryCount <= 3) ? 500u : (g_trayRetryCount <= 6 ? 1500u : 3000u);
        SetTimer(hWnd, TIMER_TRAY_RETRY, delayMs, nullptr);
    }
}

void RemoveTrayIcon(HWND hWnd) noexcept {
    if (!hWnd) return;
    if (g_trayAdded.exchange(false)) {
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = hWnd;
        nid.uID    = TRAY_ICON_ID;
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
}

void ShowTrayBalloon(HWND hWnd, const wchar_t* title, const wchar_t* text, DWORD infoFlags = NIIF_INFO) noexcept {
    if (!hWnd || !g_trayAdded.load(std::memory_order_acquire)) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize      = sizeof(nid);
    nid.hWnd        = hWnd;
    nid.uID         = TRAY_ICON_ID;
    nid.uFlags      = NIF_INFO;
    nid.dwInfoFlags = infoFlags | NIIF_NOSOUND;
    lstrcpynW(nid.szInfoTitle, title ? title : APP_NAME, ARRAYSIZE(nid.szInfoTitle));
    lstrcpynW(nid.szInfo, text ? text : L"", ARRAYSIZE(nid.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UpdateGlobalHotkey(HWND hWnd, bool notifyOnFail) noexcept {
    if (!hWnd) return;
    if (g_hotkeyRegistered.exchange(false)) {
        UnregisterHotKey(hWnd, HOTKEY_TOGGLE_ID);
    }
    if (g_config.hotkeyEnabled) {
        if (RegisterHotKey(hWnd, HOTKEY_TOGGLE_ID, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'D')) {
            g_hotkeyRegistered.store(true, std::memory_order_release);
        } else if (notifyOnFail) {
            ShowTrayBalloon(hWnd, L"DeskToggle 快捷键提示",
                            L"全局快捷键 Ctrl+Alt+D 已被其他软件占用，仍可使用双击桌面或托盘菜单切换。",
                            NIIF_WARNING);
        }
    }
}

void ShowStatusBalloon(HWND hWnd) noexcept {
    PROCESS_MEMORY_COUNTERS pmc = {};
    double memMb = 0.0;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        memMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }

    const wchar_t* iconState = g_iconsVisible.load(std::memory_order_acquire) ? L"已显示" : L"已隐藏";
    const wchar_t* hookState = (g_hMouseHook != nullptr) ? L"正常" : L"未挂载";
    const wchar_t* detState  = g_isPaused.load(std::memory_order_acquire) ? L"已暂停" : L"运行中";
    const wchar_t* hkState   = g_hotkeyRegistered.load(std::memory_order_acquire) ? L"Ctrl+Alt+D" : L"未启用";

    wchar_t msg[256] = {};
    swprintf(msg, ARRAYSIZE(msg),
             L"图标状态：%ls | 检测：%ls\n鼠标钩子：%ls | 快捷键：%ls\n累计切换：%llu 次 | 内存：%.2f MB",
             iconState, detState, hookState, hkState,
             static_cast<unsigned long long>(g_toggleCount.load(std::memory_order_relaxed)),
             memMb);
    ShowTrayBalloon(hWnd, L"DeskToggle v2.0 运行状态", msg, NIIF_INFO);
}

void ShowTrayMenu(HWND hWnd) noexcept {
    g_inTrayMenu.store(true, std::memory_order_release);
    ResetClickState();

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        g_inTrayMenu.store(false, std::memory_order_release);
        return;
    }

    const bool visible = g_iconsVisible.load(std::memory_order_acquire);
    const bool paused  = g_isPaused.load(std::memory_order_acquire);

    AppendMenuW(hMenu, MF_STRING, IDM_TOGGLE_ICONS,
                visible ? L"隐藏桌面图标" : L"显示桌面图标");
    SetMenuDefaultItem(hMenu, IDM_TOGGLE_ICONS, FALSE);

    AppendMenuW(hMenu, MF_STRING | (paused ? MF_CHECKED : MF_UNCHECKED),
                IDM_PAUSE_DETECT, L"暂停双击检测");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING | (g_config.hotkeyEnabled ? MF_CHECKED : MF_UNCHECKED),
                IDM_HOTKEY_ENABLE, L"全局快捷键 (Ctrl+Alt+D)");
    AppendMenuW(hMenu, MF_STRING | (g_config.restoreOnExit ? MF_CHECKED : MF_UNCHECKED),
                IDM_RESTORE_ON_EXIT, L"退出时自动显示图标");
    AppendMenuW(hMenu, MF_STRING | (IsAutoStartEnabled() ? MF_CHECKED : MF_UNCHECKED),
                IDM_AUTOSTART, L"开机自启动");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDM_EMERGENCY_RESET, L"重置桌面与钩子（急救恢复）");
    AppendMenuW(hMenu, MF_STRING, IDM_SHOW_STATUS, L"查看运行状态");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"退出 DeskToggle");

    POINT pt = {};
    GetCursorPos(&pt);

    SetForegroundWindow(hWnd);
    TrackPopupMenuEx(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                     pt.x, pt.y, hWnd, nullptr);
    PostMessageW(hWnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);
    g_inTrayMenu.store(false, std::memory_order_release);
    TrimProcessMemory();
}

// ============================================================================
// 10. 隐藏宿主窗口过程（不弹出任何阻塞窗口，安全响应所有系统广播）
// ============================================================================
void PerformEmergencyReset(HWND hWnd) noexcept {
    ResetClickState();
    g_mouseRing.Clear();
    g_isPaused.store(false, std::memory_order_release);
    g_isSessionLocked.store(false, std::memory_order_release);

    InstallOrReinstallMouseHook();
    UpdateGlobalHotkey(hWnd, false);
    ScheduleTrayAddWithRetry(hWnd);
    EnqueueWorkerTask(WorkerTaskKind::EnsureVisible, { 0, 0 }, true);
}

LRESULT CALLBACK MainWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    try {
        // 1. 资源管理器重启广播：自动重建托盘并刷新桌面状态
        if (g_uTaskbarCreated != 0 && msg == g_uTaskbarCreated) {
            g_trayAdded.store(false, std::memory_order_release);
            g_trayRetryCount = 0;
            ResetClickState();
            ScheduleTrayAddWithRetry(hWnd);
            EnqueueWorkerTask(WorkerTaskKind::RefreshState);
            return 0;
        }

        // 2. 二次启动唤醒消息：提醒用户已在托盘运行
        if (g_uActivateMsg != 0 && msg == g_uActivateMsg) {
            if (!g_trayAdded.load(std::memory_order_acquire)) {
                ScheduleTrayAddWithRetry(hWnd);
            }
            ShowTrayBalloon(hWnd, L"DeskToggle 已在运行",
                            L"程序已在系统托盘中运行，双击桌面空白处或按 Ctrl+Alt+D 即可切换图标。",
                            NIIF_INFO);
            return 0;
        }

        switch (msg) {
            case WM_APP_MOUSE_EVENT:
                DrainMouseEvents();
                return 0;

            case WM_APP_STATE_UPDATED:
                g_iconsVisible.store(wParam != 0, std::memory_order_release);
                AddOrUpdateTrayIcon(hWnd, false);
                if (lParam == 2) {
                    ShowTrayBalloon(hWnd, L"DeskToggle 急救恢复完成",
                                    L"已重新挂载鼠标钩子并恢复桌面图标显示。", NIIF_INFO);
                }
                return 0;

            case WM_APP_WORKER_NOTIFY:
                if (wParam == 1) {
                    ShowTrayBalloon(hWnd, L"DeskToggle 提示",
                                    L"暂未找到桌面窗口（资源管理器可能正在重启），请稍后再试。",
                                    NIIF_WARNING);
                }
                return 0;

            case WM_HOTKEY:
                if (static_cast<int>(wParam) == HOTKEY_TOGGLE_ID) {
                    EnqueueWorkerTask(WorkerTaskKind::ToggleNow, { 0, 0 }, true);
                }
                return 0;

            case WM_APP_TRAYICON:
                if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                    // 先异步刷新一次状态，再立即弹出菜单（零阻塞）
                    EnqueueWorkerTask(WorkerTaskKind::RefreshState);
                    ShowTrayMenu(hWnd);
                } else if (lParam == WM_LBUTTONDBLCLK) {
                    EnqueueWorkerTask(WorkerTaskKind::ToggleNow, { 0, 0 }, true);
                }
                return 0;

            case WM_COMMAND:
                switch (LOWORD(wParam)) {
                    case IDM_TOGGLE_ICONS:
                        EnqueueWorkerTask(WorkerTaskKind::ToggleNow, { 0, 0 }, true);
                        break;
                    case IDM_PAUSE_DETECT: {
                        bool nextPaused = !g_isPaused.load(std::memory_order_acquire);
                        g_isPaused.store(nextPaused, std::memory_order_release);
                        ResetClickState();
                        g_mouseRing.Clear();
                        AddOrUpdateTrayIcon(hWnd, false);
                        break;
                    }
                    case IDM_HOTKEY_ENABLE:
                        g_config.hotkeyEnabled = !g_config.hotkeyEnabled;
                        SaveUserConfig();
                        UpdateGlobalHotkey(hWnd, true);
                        break;
                    case IDM_RESTORE_ON_EXIT:
                        g_config.restoreOnExit = !g_config.restoreOnExit;
                        SaveUserConfig();
                        break;
                    case IDM_AUTOSTART: {
                        bool target = !IsAutoStartEnabled();
                        if (!SetAutoStart(target)) {
                            ShowTrayBalloon(hWnd, L"DeskToggle 提示",
                                            L"更新开机自启动注册表项失败，请检查安全软件拦截。",
                                            NIIF_WARNING);
                        }
                        break;
                    }
                    case IDM_EMERGENCY_RESET:
                        PerformEmergencyReset(hWnd);
                        break;
                    case IDM_SHOW_STATUS:
                        EnqueueWorkerTask(WorkerTaskKind::RefreshState);
                        ShowStatusBalloon(hWnd);
                        break;
                    case IDM_EXIT:
                        DestroyWindow(hWnd);
                        break;
                }
                return 0;

            case WM_TIMER:
                if (wParam == TIMER_TRAY_RETRY) {
                    if (AddOrUpdateTrayIcon(hWnd, true) || g_trayRetryCount >= MAX_TRAY_RETRIES) {
                        KillTimer(hWnd, TIMER_TRAY_RETRY);
                    }
                } else if (wParam == TIMER_IDLE_TRIM) {
                    TrimProcessMemory();
                } else if (wParam == TIMER_HEALTH_CHECK) {
                    // 低频自检：若钩子意外丢失则自动恢复
                    if (!g_hMouseHook && !g_exiting.load(std::memory_order_acquire)) {
                        InstallOrReinstallMouseHook();
                    }
                    if (!g_trayAdded.load(std::memory_order_acquire) && !g_exiting.load(std::memory_order_acquire)) {
                        AddOrUpdateTrayIcon(hWnd, true);
                    }
                }
                return 0;

            case WM_DISPLAYCHANGE:
            case WM_DPICHANGED:
                // 分辨率或显示器热插拔时清除旧坐标基准
                ResetClickState();
                g_mouseRing.Clear();
                return 0;

            case WM_POWERBROADCAST:
                if (wParam == PBT_APMSUSPEND) {
                    ResetClickState();
                    g_mouseRing.Clear();
                } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                    // 休眠/睡眠唤醒后重建钩子，防止钩子静默失效
                    ResetClickState();
                    g_mouseRing.Clear();
                    InstallOrReinstallMouseHook();
                    EnqueueWorkerTask(WorkerTaskKind::RefreshState);
                }
                return TRUE;

            case WM_WTSSESSION_CHANGE:
                if (wParam == WTS_SESSION_LOCK || wParam == WTS_CONSOLE_DISCONNECT || wParam == WTS_REMOTE_DISCONNECT) {
                    g_isSessionLocked.store(true, std::memory_order_release);
                    ResetClickState();
                    g_mouseRing.Clear();
                } else if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT || wParam == WTS_REMOTE_CONNECT) {
                    g_isSessionLocked.store(false, std::memory_order_release);
                    ResetClickState();
                    g_mouseRing.Clear();
                    InstallOrReinstallMouseHook();
                    EnqueueWorkerTask(WorkerTaskKind::RefreshState);
                }
                return 0;

            case WM_QUERYENDSESSION:
                // 绝不阻塞 Windows 关机/注销
                return TRUE;

            case WM_ENDSESSION:
                if (wParam) {
                    g_exiting.store(true, std::memory_order_release);
                    EmergencyUnhookAndCleanup();
                }
                return 0;

            case WM_CLOSE:
                DestroyWindow(hWnd);
                return 0;

            case WM_DESTROY:
                KillTimer(hWnd, TIMER_TRAY_RETRY);
                KillTimer(hWnd, TIMER_IDLE_TRIM);
                KillTimer(hWnd, TIMER_HEALTH_CHECK);
                if (g_hotkeyRegistered.exchange(false)) {
                    UnregisterHotKey(hWnd, HOTKEY_TOGGLE_ID);
                }
                if (g_wtsRegistered && g_pWtsUnregister) {
                    g_pWtsUnregister(hWnd);
                    g_wtsRegistered = false;
                }
                RemoveTrayIcon(hWnd);
                PostQuitMessage(0);
                return 0;
        }
    } catch (...) {
        WriteDiagnosticLog(L"ERROR", L"MainWndProc 捕获异常，已安全忽略以保护消息循环。");
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ============================================================================
// 11. 会话通知与图标资源初始化
// ============================================================================
void RegisterSessionNotifications(HWND hWnd) noexcept {
    g_hWtsApiDll = LoadLibraryW(L"wtsapi32.dll");
    if (!g_hWtsApiDll) return;

    auto pReg = GetProcAddressTyped<WTSRegisterSessionNotificationFn>(
        g_hWtsApiDll, "WTSRegisterSessionNotification");
    g_pWtsUnregister = GetProcAddressTyped<WTSUnRegisterSessionNotificationFn>(
        g_hWtsApiDll, "WTSUnRegisterSessionNotification");
    if (pReg && pReg(hWnd, NOTIFY_FOR_THIS_SESSION)) {
        g_wtsRegistered = true;
    }
}

void LoadAppIcons(HINSTANCE hInst) noexcept {
    int smX = GetSystemMetrics(SM_CXSMICON);
    int smY = GetSystemMetrics(SM_CYSMICON);
    g_hIconVisible = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_VISIBLE), IMAGE_ICON, smX, smY, LR_DEFAULTCOLOR));
    g_hIconHidden  = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_HIDDEN),  IMAGE_ICON, smX, smY, LR_DEFAULTCOLOR));
    g_hIconPaused  = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_PAUSED),  IMAGE_ICON, smX, smY, LR_DEFAULTCOLOR));
}

void DestroyAppIcons() noexcept {
    if (g_hIconVisible) { DestroyIcon(g_hIconVisible); g_hIconVisible = nullptr; }
    if (g_hIconHidden)  { DestroyIcon(g_hIconHidden);  g_hIconHidden  = nullptr; }
    if (g_hIconPaused)  { DestroyIcon(g_hIconPaused);  g_hIconPaused  = nullptr; }
}

bool StartWorkerThread() noexcept {
    InitializeCriticalSection(&g_workerLock);
    g_workerLockInit   = true;
    g_hWorkerWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_hWorkerStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hWorkerDoneEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    if (!g_hWorkerWakeEvent || !g_hWorkerStopEvent || !g_hWorkerDoneEvent) {
        return false;
    }
    g_hWorkerThread = CreateThread(nullptr, 0, WorkerThreadProc, nullptr, 0, nullptr);
    return (g_hWorkerThread != nullptr);
}

void StopWorkerThread(bool restoreIconsIfHidden) noexcept {
    if (restoreIconsIfHidden && g_hWorkerThread) {
        EnqueueWorkerTask(WorkerTaskKind::EnsureVisible, { 0, 0 }, false);
        if (g_hWorkerDoneEvent) {
            WaitForSingleObject(g_hWorkerDoneEvent, 900);
        }
    }

    g_exiting.store(true, std::memory_order_release);
    if (g_hWorkerStopEvent) {
        SetEvent(g_hWorkerStopEvent);
    }
    if (g_hWorkerThread) {
        // 限时等待工作线程优雅退出，绝不永久卡死
        WaitForSingleObject(g_hWorkerThread, 1200);
        CloseHandle(g_hWorkerThread);
        g_hWorkerThread = nullptr;
    }
    if (g_hWorkerWakeEvent) { CloseHandle(g_hWorkerWakeEvent); g_hWorkerWakeEvent = nullptr; }
    if (g_hWorkerStopEvent) { CloseHandle(g_hWorkerStopEvent); g_hWorkerStopEvent = nullptr; }
    if (g_hWorkerDoneEvent) { CloseHandle(g_hWorkerDoneEvent); g_hWorkerDoneEvent = nullptr; }
    if (g_workerLockInit)   { DeleteCriticalSection(&g_workerLock); g_workerLockInit = false; }
}

} // namespace

// ============================================================================
// 12. 程序主入口
// ============================================================================
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    // 1. 第一时间安装全套崩溃护盾
    InstallCrashGuards();
    g_hInstance = hInstance;

    // 2. 注册系统广播与单实例唤醒消息
    g_uTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_uActivateMsg    = RegisterWindowMessageW(ACTIVATE_MSG_NAME);

    // 3. 单实例防多开：若已有实例运行，唤醒它显示托盘气泡提示后静默退出
    g_hMutex = CreateMutexW(nullptr, TRUE, MUTEX_NAME);
    if (!g_hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND hExisting = FindWindowW(WINDOW_CLASS, nullptr);
        if (hExisting && g_uActivateMsg != 0) {
            PostMessageW(hExisting, g_uActivateMsg, 0, 0);
        }
        CloseHandle(g_hMutex);
        g_hMutex = nullptr;
        return 0;
    }

    // 4. 初始化 Per-Monitor V2 DPI 感知与动态 API
    InitDynamicApis();
    LoadUserConfig();
    LoadAppIcons(hInstance);

    // 5. 创建不可见顶级宿主窗口（WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE，
    //    不占任务栏、不抢任何主界面焦点、可接收全部系统广播）
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInstance;
    wc.hIcon         = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_VISIBLE));
    wc.hIconSm       = g_hIconVisible;
    wc.lpszClassName = WINDOW_CLASS;
    if (!RegisterClassExW(&wc)) {
        DestroyAppIcons();
        CloseHandle(g_hMutex);
        return 1;
    }

    g_hMainWnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        WINDOW_CLASS,
        APP_NAME,
        WS_POPUP,
        -32000, -32000, 0, 0,
        nullptr, nullptr, hInstance, nullptr
    );
    if (!g_hMainWnd) {
        DestroyAppIcons();
        CloseHandle(g_hMutex);
        return 1;
    }

    // 6. 启动独立后台工作线程（隔离所有跨进程 Explorer 消息）
    if (!StartWorkerThread()) {
        DestroyWindow(g_hMainWnd);
        DestroyAppIcons();
        CloseHandle(g_hMutex);
        return 1;
    }

    // 7. 注册会话变更通知（锁屏/解锁/RDP）
    RegisterSessionNotifications(g_hMainWnd);

    // 8. 注册托盘图标（含 Explorer 未就绪自动退避重试）与全局快捷键
    ScheduleTrayAddWithRetry(g_hMainWnd);
    UpdateGlobalHotkey(g_hMainWnd, false);

    // 9. 安装微秒级无阻塞低级鼠标钩子
    if (!InstallOrReinstallMouseHook()) {
        ShowTrayBalloon(g_hMainWnd, L"DeskToggle 启动警告",
                        L"鼠标双击钩子挂载失败，您仍可通过托盘菜单或 Ctrl+Alt+D 切换图标。",
                        NIIF_WARNING);
    }

    // 10. 异步初始化一次当前桌面图标显示状态
    EnqueueWorkerTask(WorkerTaskKind::RefreshState);

    // 11. 启动低频维护定时器（每 10 分钟裁剪内存，每 60 秒自检钩子与托盘）
    SetTimer(g_hMainWnd, TIMER_IDLE_TRIM, 600000, nullptr);
    SetTimer(g_hMainWnd, TIMER_HEALTH_CHECK, 60000, nullptr);

    // 初始化完成后立即裁剪工作集内存
    TrimProcessMemory();

    // 12. 主消息循环（永不执行耗时或跨进程阻塞调用）
    MSG msg = {};
    BOOL bRet = 0;
    while ((bRet = GetMessageW(&msg, nullptr, 0, 0)) != 0) {
        if (bRet == -1) {
            WriteDiagnosticLog(L"ERROR", L"GetMessageW 返回 -1，终止消息循环。");
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 13. 优雅释放全部资源：第一时间卸钩子 → 按需恢复桌面图标 → 停工作线程 → 释放句柄
    if (g_hMouseHook) {
        UnhookWindowsHookEx(g_hMouseHook);
        g_hMouseHook = nullptr;
    }
    StopWorkerThread(g_config.restoreOnExit);

    if (g_hMainWnd && IsWindow(g_hMainWnd)) {
        RemoveTrayIcon(g_hMainWnd);
    }
    DestroyAppIcons();

    if (g_hShcoreDll) { FreeLibrary(g_hShcoreDll); g_hShcoreDll = nullptr; }
    if (g_hWtsApiDll) { FreeLibrary(g_hWtsApiDll); g_hWtsApiDll = nullptr; }

    if (g_hMutex) {
        ReleaseMutex(g_hMutex);
        CloseHandle(g_hMutex);
        g_hMutex = nullptr;
    }
    return 0;
}
