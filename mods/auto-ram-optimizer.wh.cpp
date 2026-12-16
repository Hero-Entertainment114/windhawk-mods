// ==WindhawkMod==
// @id              auto-ram-optimizer
// @name            Auto RAM Optimizer
// @description     Automatically monitors physical memory usage and trims idle process working sets (with optional standby list purge) on a schedule or when RAM exceeds a threshold.
// @version         1.0.0
// @author          Hero-Entertainment114
// @github          https://github.com/Hero-Entertainment114
// @include         explorer.exe
// @compilerOptions -lpsapi
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Auto RAM Optimizer

A lightweight background mod running inside `explorer.exe` that monitors physical RAM usage and automatically trims process working sets (and optionally purges the Standby List) when memory usage exceeds your configured threshold.

## Features
- **Scheduled & Threshold-Based Cleaning**: Only trims memory when physical RAM usage reaches your configured percentage threshold (or set the threshold to `0` to clean on every interval).
- **Foreground App Protection**: Optionally skips the currently focused window's process to avoid micro-stutters in active games or apps.
- **Process Exclusion List**: Skip critical system or user-defined processes via a semicolon- or comma-separated list.
- **Optional Standby List Purge**: Uses `NtSetSystemInformation` to clear the Windows Standby List (requires elevated/Administrator privileges with `SeProfileSingleProcessPrivilege` to take effect).

## Configuration
Open the mod's **Settings** tab in Windhawk to customize the check interval, RAM threshold, minimum process working set size, foreground exclusion, and excluded process names.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- CheckIntervalSeconds: 60
  $name: Check interval (seconds)
  $description: How often to check physical RAM usage (minimum 5 seconds).
- RamThresholdPercent: 75
  $name: RAM threshold (%)
  $description: Only trigger cleanup when physical RAM usage is at or above this percentage (0 - 99). Set to 0 to always clean on interval.
- MinProcessRamMB: 50
  $name: Minimum process RAM (MB)
  $description: Only trim processes whose working set is at least this size in MB.
- SkipForegroundProcess: true
  $name: Skip foreground process
  $description: Do not trim the currently active window's process to prevent stutters while gaming or working.
- PurgeStandbyList: false
  $name: Purge Standby List (Admin required)
  $description: Also clear the Windows Standby memory list (only succeeds if the host process has elevated privileges).
- CleanOnStartup: true
  $name: Clean on mod startup
  $description: Run an initial check and cleanup immediately when the mod is loaded.
- ExcludedProcesses: "dwm.exe;audiodg.exe;csrss.exe;smss.exe;wininit.exe;services.exe;lsass.exe;explorer.exe"
  $name: Excluded processes
  $description: Executable names to skip, separated by semicolons (;) or commas (,).
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#endif

#ifndef SE_DEBUG_NAME
#define SE_DEBUG_NAME L"SeDebugPrivilege"
#endif

#ifndef SE_PROFILE_SINGLE_PROCESS_NAME
#define SE_PROFILE_SINGLE_PROCESS_NAME L"SeProfileSingleProcessPrivilege"
#endif

typedef NTSTATUS(NTAPI* PFN_NtSetSystemInformation)(
    ULONG SystemInformationClass,
    PVOID SystemInformation,
    ULONG SystemInformationLength);

constexpr ULONG SystemMemoryListInformationClass = 80;
constexpr ULONG MemoryPurgeStandbyListCommand = 4;

struct ModSettings {
    int checkIntervalSeconds = 60;
    int ramThresholdPercent = 75;
    int minProcessRamMB = 50;
    bool skipForegroundProcess = true;
    bool purgeStandbyList = false;
    bool cleanOnStartup = true;
    std::vector<std::wstring> excludedProcesses;
};

static CRITICAL_SECTION g_settingsLock;
static ModSettings g_settings;
static HANDLE g_stopEvent = nullptr;
static HANDLE g_wakeEvent = nullptr;
static HANDLE g_workerThread = nullptr;

static std::wstring ToLower(std::wstring str) {
    std::transform(str.begin(), str.end(), str.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return str;
}

static std::wstring Trim(const std::wstring& str) {
    size_t start = 0;
    while (start < str.size() && std::iswspace(str[start])) {
        ++start;
    }
    size_t end = str.size();
    while (end > start && std::iswspace(str[end - 1])) {
        --end;
    }
    return str.substr(start, end - start);
}

static std::vector<std::wstring> ParseExcludedProcesses(PCWSTR raw) {
    std::vector<std::wstring> result;
    if (!raw) {
        return result;
    }

    std::wstring input(raw);
    size_t pos = 0;
    while (pos < input.size()) {
        size_t next = input.find_first_of(L";,", pos);
        if (next == std::wstring::npos) {
            next = input.size();
        }
        std::wstring item = ToLower(Trim(input.substr(pos, next - pos)));
        if (!item.empty()) {
            result.push_back(item);
        }
        pos = next + 1;
    }
    return result;
}

static void LoadSettings() {
    ModSettings newSettings;

    int interval = Wh_GetIntSetting(L"CheckIntervalSeconds");
    newSettings.checkIntervalSeconds = (interval < 5) ? 5 : interval;

    int threshold = Wh_GetIntSetting(L"RamThresholdPercent");
    if (threshold < 0) threshold = 0;
    if (threshold > 99) threshold = 99;
    newSettings.ramThresholdPercent = threshold;

    int minRam = Wh_GetIntSetting(L"MinProcessRamMB");
    newSettings.minProcessRamMB = (minRam < 0) ? 0 : minRam;

    newSettings.skipForegroundProcess = Wh_GetIntSetting(L"SkipForegroundProcess") != 0;
    newSettings.purgeStandbyList = Wh_GetIntSetting(L"PurgeStandbyList") != 0;
    newSettings.cleanOnStartup = Wh_GetIntSetting(L"CleanOnStartup") != 0;

    PCWSTR rawExcluded = Wh_GetStringSetting(L"ExcludedProcesses");
    newSettings.excludedProcesses = ParseExcludedProcesses(rawExcluded);
    Wh_FreeStringSetting(rawExcluded);

    EnterCriticalSection(&g_settingsLock);
    g_settings = std::move(newSettings);
    LeaveCriticalSection(&g_settingsLock);
}

static bool IsProcessExcluded(const std::wstring& exeNameLower,
                              const std::vector<std::wstring>& excludedList) {
    for (const auto& item : excludedList) {
        if (exeNameLower == item) {
            return true;
        }
    }
    return false;
}

static void TryEnablePrivilege(LPCWSTR privilegeName) {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) {
        return;
    }

    LUID luid{};
    if (LookupPrivilegeValueW(nullptr, privilegeName, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    }
    CloseHandle(hToken);
}

static void RunMemoryOptimization(const ModSettings& cfg) {
    MEMORYSTATUSEX memBefore{};
    memBefore.dwLength = sizeof(memBefore);
    if (!GlobalMemoryStatusEx(&memBefore)) {
        return;
    }

    if (cfg.ramThresholdPercent > 0 &&
        static_cast<int>(memBefore.dwMemoryLoad) < cfg.ramThresholdPercent) {
        Wh_Log(L"Current RAM usage %lu%% < threshold %d%%, skipping cleanup.",
               memBefore.dwMemoryLoad, cfg.ramThresholdPercent);
        return;
    }

    DWORD foregroundPid = 0;
    if (cfg.skipForegroundProcess) {
        HWND hFgWnd = GetForegroundWindow();
        if (hFgWnd) {
            GetWindowThreadProcessId(hFgWnd, &foregroundPid);
        }
    }

    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnapshot == INVALID_HANDLE_VALUE) {
        return;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);

    const SIZE_T minBytes = static_cast<SIZE_T>(cfg.minProcessRamMB) * 1024ULL * 1024ULL;
    int trimmedCount = 0;

    if (Process32FirstW(hSnapshot, &pe)) {
        do {
            DWORD pid = pe.th32ProcessID;
            if (pid == 0 || pid == 4) {
                continue;
            }
            if (cfg.skipForegroundProcess && pid == foregroundPid) {
                continue;
            }

            std::wstring exeLower = ToLower(pe.szExeFile);
            if (IsProcessExcluded(exeLower, cfg.excludedProcesses)) {
                continue;
            }

            HANDLE hProc = OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, pid);
            if (!hProc) {
                continue;
            }

            bool shouldTrim = true;
            if (minBytes > 0) {
                PROCESS_MEMORY_COUNTERS pmc{};
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
                    if (pmc.WorkingSetSize < minBytes) {
                        shouldTrim = false;
                    }
                }
            }

            if (shouldTrim) {
                if (SetProcessWorkingSetSize(hProc, static_cast<SIZE_T>(-1),
                                             static_cast<SIZE_T>(-1))) {
                    ++trimmedCount;
                }
            }

            CloseHandle(hProc);
        } while (Process32NextW(hSnapshot, &pe));
    }

    CloseHandle(hSnapshot);

    if (cfg.purgeStandbyList) {
        HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
        if (hNtdll) {
            auto pNtSetSystemInformation =
                reinterpret_cast<PFN_NtSetSystemInformation>(
                    GetProcAddress(hNtdll, "NtSetSystemInformation"));
            if (pNtSetSystemInformation) {
                ULONG command = MemoryPurgeStandbyListCommand;
                NTSTATUS status = pNtSetSystemInformation(
                    SystemMemoryListInformationClass, &command, sizeof(command));
                if (status != STATUS_SUCCESS) {
                    Wh_Log(L"Failed to purge Standby List (status=0x%08X, admin privileges required).",
                           static_cast<unsigned int>(status));
                }
            }
        }
    }

    MEMORYSTATUSEX memAfter{};
    memAfter.dwLength = sizeof(memAfter);
    if (GlobalMemoryStatusEx(&memAfter)) {
        Wh_Log(L"Trimmed %d processes. RAM load: %lu%% -> %lu%%.",
               trimmedCount, memBefore.dwMemoryLoad, memAfter.dwMemoryLoad);
    } else {
        Wh_Log(L"Trimmed %d processes.", trimmedCount);
    }
}

static DWORD WINAPI OptimizerThreadProc(LPVOID) {
    TryEnablePrivilege(SE_DEBUG_NAME);
    TryEnablePrivilege(SE_PROFILE_SINGLE_PROCESS_NAME);

    ModSettings cfg;
    EnterCriticalSection(&g_settingsLock);
    cfg = g_settings;
    LeaveCriticalSection(&g_settingsLock);

    if (cfg.cleanOnStartup) {
        RunMemoryOptimization(cfg);
    }

    HANDLE waitHandles[2] = {g_stopEvent, g_wakeEvent};

    while (true) {
        EnterCriticalSection(&g_settingsLock);
        cfg = g_settings;
        LeaveCriticalSection(&g_settingsLock);

        DWORD timeoutMs = static_cast<DWORD>(cfg.checkIntervalSeconds) * 1000UL;
        DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, timeoutMs);

        if (waitResult == WAIT_OBJECT_0) {
            break;
        }

        if (waitResult == WAIT_OBJECT_0 + 1) {
            continue;
        }

        if (waitResult == WAIT_TIMEOUT) {
            EnterCriticalSection(&g_settingsLock);
            cfg = g_settings;
            LeaveCriticalSection(&g_settingsLock);
            RunMemoryOptimization(cfg);
        }
    }

    return 0;
}

BOOL Wh_ModInit() {
    Wh_Log(L"Auto RAM Optimizer initializing...");

    InitializeCriticalSection(&g_settingsLock);
    LoadSettings();

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_stopEvent || !g_wakeEvent) {
        if (g_stopEvent) CloseHandle(g_stopEvent);
        if (g_wakeEvent) CloseHandle(g_wakeEvent);
        g_stopEvent = nullptr;
        g_wakeEvent = nullptr;
        DeleteCriticalSection(&g_settingsLock);
        return FALSE;
    }

    g_workerThread = CreateThread(nullptr, 0, OptimizerThreadProc, nullptr, 0, nullptr);
    if (!g_workerThread) {
        CloseHandle(g_stopEvent);
        CloseHandle(g_wakeEvent);
        g_stopEvent = nullptr;
        g_wakeEvent = nullptr;
        DeleteCriticalSection(&g_settingsLock);
        return FALSE;
    }

    return TRUE;
}

void Wh_ModUninit() {
    Wh_Log(L"Auto RAM Optimizer unloading...");

    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 5000);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (g_wakeEvent) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
    }

    DeleteCriticalSection(&g_settingsLock);
}

void Wh_ModSettingsChanged() {
    Wh_Log(L"Auto RAM Optimizer settings updated.");
    LoadSettings();
    if (g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }
}
