/*
 * StandbyCleaner - native Win32 rebuild of the original StandbyCleaner.exe
 * (Windows 7 and later, 32-bit build that runs on 32- and 64-bit Windows,
 * no runtime required: links only against the system msvcrt.dll).
 *
 * Mechanism (identical to the original, recovered by reverse engineering):
 *   NtSetSystemInformation(SystemMemoryListInformation = 0x50,
 *                          MemoryPurgeStandbyList = 4, sizeof(ULONG))
 * every 2 seconds. Requires SeProfileSingleProcessPrivilege, which the
 * LocalSystem service token and an elevated administrator both hold.
 *
 * Modes:
 *   StandbyCleaner.exe                started by the SCM -> runs as the service;
 *                                     otherwise -> resident background process
 *   StandbyCleaner.exe -i <ms>        same, custom purge interval (>= 100)
 *   StandbyCleaner.exe -install       create/start the service (auto start,
 *                                     LocalSystem), disable SysMain/Superfetch
 *   StandbyCleaner.exe -uninstall     stop/delete the service, restore SysMain
 *   StandbyCleaner.exe -test          one purge with full diagnostics
 *
 * Interactive modes elevate themselves (UAC prompt) when started unelevated;
 * the elevated copy attaches to the same console, so output stays visible.
 *
 * Build (llvm-mingw or MinGW-w64, msvcrt runtime; 32-bit = universal):
 *   i686-w64-mingw32-gcc -O2 -static -mwindows -o StandbyCleaner.exe \
 *       StandbyCleaner.c -ladvapi32 -luser32 -lshell32
 */

#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>

/* ---------------------------------------------------------------- constants */

#define SVC_NAME        L"StandbyCleaner"
#define SVC_DISPLAY     L"StandbyCleaner"
#define SVC_DESC        L"Periodically purges the Windows standby memory list."
#define OLD_SVC_NAME    L"StandbyCleaner2"       /* obsolete debug build */
#define SYSMAIN         L"SysMain"               /* Superfetch's service name */
#define MUTEX_NAME      L"Global\\StandbyCleaner_Instance"
#define SVC_REGKEY      L"SYSTEM\\CurrentControlSet\\Services\\StandbyCleaner"
#define SYSMAIN_VALUE   L"SysMainStart"          /* original start type, DWORD */
#define DEFAULT_INTERVAL 2000
#define MIN_INTERVAL    100
#define MAX_INTERVAL    86400000

/* ---------------------------------------------------------------- native API */

typedef LONG NTSTATUS;
#define NT_SUCCESS(s)           ((NTSTATUS)(s) >= 0)
#define STATUS_ACCESS_DENIED    ((NTSTATUS)0xC0000022L)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xC0000003L)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)

typedef NTSTATUS (NTAPI *PFN_NtSetSystemInformation)(ULONG infoClass, PVOID info, ULONG length);
typedef NTSTATUS (NTAPI *PFN_NtQuerySystemInformation)(ULONG infoClass, PVOID info, ULONG length, PULONG returnLength);

#define SystemMemoryListInformation 0x50
#define MemoryPurgeStandbyList      4

/* Win8+ layout; Win7 lacks the trailing ModifiedPageCountPageFile */
typedef struct _SYSTEM_MEMORY_LIST_INFORMATION {
    ULONG ZeroPageCount;
    ULONG FreePageCount;
    ULONG ModifiedPageCount;
    ULONG ModifiedNoWritePageCount;
    ULONG BadPageCount;
    ULONG PageCountByPriority[8];
    ULONG RepurposedPagesByPriority[8];
    ULONG ModifiedPageCountPageFile;
} SYSTEM_MEMORY_LIST_INFORMATION;

static PFN_NtSetSystemInformation   pNtSetSystemInformation;
static PFN_NtQuerySystemInformation pNtQuerySystemInformation;

static BOOL InitNative(void)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) return FALSE;
    pNtSetSystemInformation = (PFN_NtSetSystemInformation)
        (void (*)(void))GetProcAddress(nt, "NtSetSystemInformation");
    pNtQuerySystemInformation = (PFN_NtQuerySystemInformation)
        (void (*)(void))GetProcAddress(nt, "NtQuerySystemInformation");
    return pNtSetSystemInformation && pNtQuerySystemInformation;
}

static NTSTATUS PurgeOnce(void)
{
    ULONG cmd = MemoryPurgeStandbyList;
    return pNtSetSystemInformation(SystemMemoryListInformation, &cmd, sizeof(cmd));
}

/* Approximate standby-list size in bytes (sum of all priority buckets). */
static BOOL QueryStandbyBytes(ULONGLONG *bytes)
{
    SYSTEM_MEMORY_LIST_INFORMATION mli;
    ULONG cb = sizeof(mli);
    ZeroMemory(&mli, sizeof(mli));
    NTSTATUS st = pNtQuerySystemInformation(SystemMemoryListInformation, &mli, cb, &cb);
    if (st == STATUS_INFO_LENGTH_MISMATCH) {           /* Windows 7 layout */
        cb = (ULONG)sizeof(mli) - sizeof(ULONG);
        st = pNtQuerySystemInformation(SystemMemoryListInformation, &mli, cb, &cb);
    }
    if (!NT_SUCCESS(st)) return FALSE;
    ULONGLONG pages = 0;
    for (int i = 0; i < 8; i++) pages += mli.PageCountByPriority[i];
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    *bytes = pages * si.dwPageSize;
    return TRUE;
}

/* ---------------------------------------------------------------- console I/O */

static HANDLE gOut = INVALID_HANDLE_VALUE;
static BOOL   gOwnConsole;    /* we AllocConsole'd: keep the window open at the end */

static void WriteW(const wchar_t *s)
{
    DWORD n = (DWORD)wcslen(s), done;
    if (!gOut || gOut == INVALID_HANDLE_VALUE) return;
    DWORD mode;
    if (GetConsoleMode(gOut, &mode)) {
        /* a real console: UTF-16 straight to it, no code page involved */
        WriteConsoleW(gOut, s, n, &done, NULL);
        return;
    }
    /* redirected to a file or pipe: emit UTF-8 */
    char buf[2048];
    int m = WideCharToMultiByte(CP_UTF8, 0, s, (int)n, buf, sizeof(buf), NULL, NULL);
    if (m > 0) WriteFile(gOut, buf, (DWORD)m, &done, NULL);
}

/* printf for wide strings. Only %ls (wide), %hs (narrow), %lu/%08lX are used. */
static void Out(const wchar_t *fmt, ...)
{
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnwprintf(buf, 1024, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n > 1023) n = 1023;
    buf[n] = 0;
    WriteW(buf);
}

/* GUI-subsystem exe has no console. Text modes either write UTF-8 to a
 * redirected stdout (pipe/file from a script, '>' or the PowerShell pipeline)
 * without touching any console, or attach to the launching console (cmd,
 * PowerShell), or open their own window (Explorer, shortcut) and keep it open. */
static HANDLE OpenConOut(void)
{
    return CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ,
                       FILE_SHARE_WRITE | FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL IsUsableOutput(HANDLE h)
{
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    DWORD type = GetFileType(h);
    return type == FILE_TYPE_CHAR || type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK;
}

static void AttachConsoleForOutput(void)
{
    /* check before AttachConsole: it replaces the standard handles once attached */
    HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
    if (o && o != INVALID_HANDLE_VALUE) {
        DWORD type = GetFileType(o);
        if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) { gOut = o; return; }
    }
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        AllocConsole();
        gOwnConsole = TRUE;
    }
    gOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!IsUsableOutput(gOut)) gOut = OpenConOut();
}

static void WaitIfOwnConsole(void)
{
    if (!gOwnConsole) return;
    Out(L"\nPress Enter to exit...");
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE)
        in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    wchar_t ch;
    DWORD n;
    if (in && in != INVALID_HANDLE_VALUE) {
        ReadConsoleW(in, &ch, 1, &n, NULL);
        CloseHandle(in);
    }
}

static void MsgBox(const wchar_t *text, UINT type)
{
    MessageBoxW(NULL, text, L"StandbyCleaner", type);
}

/* ---------------------------------------------------------------- privilege */

static BOOL EnablePrivilege(wchar_t *err, size_t errCch)
{
    err[0] = 0;
    LUID luid;
    if (!LookupPrivilegeValueW(NULL, SE_PROF_SINGLE_PROCESS_NAME, &luid)) {
        DWORD e = GetLastError();
        _snwprintf(err, errCch, L"LookupPrivilegeValue failed (error %lu).", (unsigned long)e);
        return FALSE;
    }
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        DWORD e = GetLastError();
        _snwprintf(err, errCch, L"OpenProcessToken failed (error %lu).", (unsigned long)e);
        return FALSE;
    }
    SetLastError(0);
    BOOL ok = AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
    DWORD gle = GetLastError();
    CloseHandle(tok);
    if (!ok) {
        _snwprintf(err, errCch, L"AdjustTokenPrivileges failed (error %lu).", (unsigned long)gle);
        return FALSE;
    }
    /* AdjustTokenPrivileges returns TRUE even when the privilege is absent
     * from the token; that is what silently broke the original build. */
    if (gle == ERROR_NOT_ALL_ASSIGNED) {
        _snwprintf(err, errCch,
                   L"This account does not hold SeProfileSingleProcessPrivilege.\n"
                   L"The service must run as LocalSystem; a manual run needs administrator rights.");
        return FALSE;
    }
    return TRUE;
}

/* ---------------------------------------------------------------- elevation */

static BOOL IsElevated(void)
{
    HANDLE tok;
    TOKEN_ELEVATION e;
    DWORD cb;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return FALSE;
    BOOL r = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &cb) && e.TokenIsElevated;
    CloseHandle(tok);
    return r;
}

/* Re-run this exe with the given arguments through UAC. Optionally waits for
 * the elevated copy and returns its exit code. */
static int RelaunchElevated(const wchar_t *params, BOOL wait)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    SHELLEXECUTEINFOW sei;
    ZeroMemory(&sei, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = wait ? SEE_MASK_NOCLOSEPROCESS : 0;
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = params;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        DWORD e = GetLastError();
        if (e == ERROR_CANCELLED) Out(L"Elevation cancelled, nothing was changed.\n");
        else Out(L"Failed to request administrator rights (error %lu).\n", (unsigned long)e);
        return 1;
    }
    int rc = 1;
    if (wait && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD code = 1;
        if (GetExitCodeProcess(sei.hProcess, &code)) rc = (int)code;
        CloseHandle(sei.hProcess);
    }
    return rc;
}

/* ---------------------------------------------------------------- service */

static DWORD gIntervalMs = DEFAULT_INTERVAL;

static SERVICE_STATUS_HANDLE gStatusHandle;
static SERVICE_STATUS        gStatus;
static HANDLE                gStopEvent;

static void Report(DWORD state, DWORD exitCode, DWORD waitHint)
{
    gStatus.dwCurrentState  = state;
    gStatus.dwWin32ExitCode = exitCode;
    gStatus.dwWaitHint      = waitHint;
    gStatus.dwControlsAccepted =
        (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    SetServiceStatus(gStatusHandle, &gStatus);
}

static DWORD WINAPI ServiceCtrl(DWORD control, DWORD eventType, LPVOID eventData, LPVOID context)
{
    (void)eventType; (void)eventData; (void)context;
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        Report(SERVICE_STOP_PENDING, NO_ERROR, 2000);
        SetEvent(gStopEvent);
    } else {
        SetServiceStatus(gStatusHandle, &gStatus);
    }
    return NO_ERROR;
}

static VOID WINAPI ServiceMain(DWORD argc, LPWSTR *argv)
{
    /* set everything up before the handler exists, so it can never be called
     * against an uninitialised status block or a NULL stop event */
    ZeroMemory(&gStatus, sizeof(gStatus));
    gStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gStopEvent = CreateEventW(NULL, TRUE /*manual reset*/, FALSE, NULL);
    if (!gStopEvent) return;

    gStatusHandle = RegisterServiceCtrlHandlerExW(SVC_NAME, ServiceCtrl, NULL);
    if (!gStatusHandle) return;

    /* the SCM passes the binary path as argv[0]; "-i <ms>" may follow */
    for (DWORD i = 1; i + 1 < argc; i++) {
        if (wcscmp(argv[i], L"-i") == 0) {
            long v = wcstol(argv[i + 1], NULL, 10);
            if (v >= MIN_INTERVAL && v <= MAX_INTERVAL) gIntervalMs = (DWORD)v;
        }
    }

    /* held (never waited on) so that a resident copy can see the service runs */
    (void)CreateMutexW(NULL, TRUE, MUTEX_NAME);

    Report(SERVICE_START_PENDING, NO_ERROR, 2000);
    wchar_t err[512];
    if (!InitNative()) { Report(SERVICE_STOPPED, ERROR_INVALID_FUNCTION, 0); return; }
    if (!EnablePrivilege(err, 512)) {
        /* the SCM logs "service terminated with error 1314" in the System event log */
        Report(SERVICE_STOPPED, 1314 /* ERROR_PRIVILEGE_NOT_HELD */, 0);
        return;
    }
    Report(SERVICE_RUNNING, NO_ERROR, 0);

    int denied = 0;
    for (;;) {
        if (PurgeOnce() == STATUS_ACCESS_DENIED) {
            /* the privilege went away mid-run: stop cleanly instead of spinning */
            if (++denied >= 3) { Report(SERVICE_STOPPED, 1314, 0); return; }
        } else {
            denied = 0;
        }
        if (WaitForSingleObject(gStopEvent, gIntervalMs) != WAIT_TIMEOUT) break;
    }
    Report(SERVICE_STOPPED, NO_ERROR, 0);
}

/* ---------------------------------------------------------------- resident */

static int RunResident(void)
{
    HANDLE mx = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (!mx || GetLastError() == ERROR_ALREADY_EXISTS) {
        MsgBox(L"StandbyCleaner is already running (service or another resident instance).",
               MB_ICONINFORMATION);
        return 0;
    }
    wchar_t err[512];
    if (!InitNative()) { MsgBox(L"Cannot resolve ntdll!NtSetSystemInformation.", MB_ICONERROR); return 1; }
    if (!EnablePrivilege(err, 512)) { MsgBox(err, MB_ICONERROR); return 1314; }
    for (;;) {
        PurgeOnce();
        Sleep(gIntervalMs);
    }
}

/* ---------------------------------------------------------------- SCM helpers */

static const wchar_t *StateName(DWORD s)
{
    switch (s) {
    case SERVICE_STOPPED:        return L"Stopped";
    case SERVICE_START_PENDING:  return L"Starting";
    case SERVICE_STOP_PENDING:   return L"Stopping";
    case SERVICE_RUNNING:        return L"Running";
    case SERVICE_PAUSED:         return L"Paused";
    default:                     return L"Unknown";
    }
}

static const wchar_t *StartTypeName(DWORD s)
{
    switch (s) {
    case SERVICE_BOOT_START:     return L"Boot";
    case SERVICE_SYSTEM_START:   return L"System";
    case SERVICE_AUTO_START:     return L"Automatic";
    case SERVICE_DEMAND_START:   return L"Manual";
    case SERVICE_DISABLED:       return L"Disabled";
    default:                     return L"Unknown";
    }
}

static const wchar_t *StatusText(NTSTATUS st)
{
    switch (st) {
    case 0:                              return L"STATUS_SUCCESS";
    case STATUS_ACCESS_DENIED:           return L"STATUS_ACCESS_DENIED, privilege not enabled or not held";
    case STATUS_INVALID_INFO_CLASS:      return L"STATUS_INVALID_INFO_CLASS, not supported by this Windows version";
    default:                             return L"other error";
    }
}

/* "timed out" or "error 5" text for StopServiceAndWait results; buf holds >= 48 chars */
static const wchar_t *StopErrorText(DWORD e, wchar_t *buf)
{
    if (e == ERROR_TIMEOUT) wcscpy(buf, L"timed out");
    else _snwprintf(buf, 48, L"error %lu", (unsigned long)e);
    return buf;
}

static BOOL QueryState(SC_HANDLE svc, DWORD *state, DWORD *exitCode)
{
    SERVICE_STATUS_PROCESS ssp;
    DWORD cb;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &cb)) return FALSE;
    if (state)    *state    = ssp.dwCurrentState;
    if (exitCode) *exitCode = ssp.dwWin32ExitCode;
    return TRUE;
}

static BOOL WaitForState(SC_HANDLE svc, DWORD target, DWORD timeoutMs, DWORD *finalState)
{
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        DWORD state;
        if (!QueryState(svc, &state, NULL)) { if (finalState) *finalState = 0; return FALSE; }
        if (state == target)                       { if (finalState) *finalState = state; return TRUE; }
        if (target != SERVICE_STOPPED && state == SERVICE_STOPPED) { if (finalState) *finalState = state; return FALSE; }
        if (GetTickCount64() - t0 > timeoutMs)     { if (finalState) *finalState = state; return FALSE; }
        Sleep(200);
    }
}

/* Stop the service if needed and wait until it is fully stopped.
 * Returns NO_ERROR, ERROR_TIMEOUT, or the Win32 error that prevented the stop. */
static DWORD StopServiceAndWait(SC_HANDLE svc, DWORD timeoutMs)
{
    DWORD state;
    if (!QueryState(svc, &state, NULL)) return GetLastError();
    if (state == SERVICE_STOPPED) return NO_ERROR;
    if (state != SERVICE_STOP_PENDING) {
        SERVICE_STATUS ss;
        if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
            DWORD e = GetLastError();
            if (e != ERROR_SERVICE_NOT_ACTIVE) return e;
        }
    }
    return WaitForState(svc, SERVICE_STOPPED, timeoutMs, NULL) ? NO_ERROR : ERROR_TIMEOUT;
}

static DWORD QueryStartType(SC_HANDLE svc)
{
    DWORD needed = 0;
    QueryServiceConfigW(svc, NULL, 0, &needed);
    if (!needed) return 0xFFFFFFFF;
    QUERY_SERVICE_CONFIGW *cfg = (QUERY_SERVICE_CONFIGW *)malloc(needed);
    if (!cfg) return 0xFFFFFFFF;
    DWORD st = QueryServiceConfigW(svc, cfg, needed, &needed) ? cfg->dwStartType : 0xFFFFFFFF;
    free(cfg);
    return st;
}

static BOOL ChangeStartType(SC_HANDLE svc, DWORD startType)
{
    return ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, startType, SERVICE_NO_CHANGE,
                                NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* The original SysMain start type lives in our own service key, so it vanishes
 * together with the service. Kept only on first install; a reinstall must not
 * record "disabled" as the original. */
static void SaveSysMainStart(DWORD startType)
{
    HKEY hk;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SVC_REGKEY, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hk) != ERROR_SUCCESS)
        return;
    DWORD v, cb = sizeof(v), type;
    if (RegQueryValueExW(hk, SYSMAIN_VALUE, NULL, &type, (LPBYTE)&v, &cb) != ERROR_SUCCESS)
        RegSetValueExW(hk, SYSMAIN_VALUE, 0, REG_DWORD, (LPBYTE)&startType, sizeof(startType));
    RegCloseKey(hk);
}

static BOOL ReadSavedSysMainStart(DWORD *startType)
{
    HKEY hk;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SVC_REGKEY, 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS) return FALSE;
    DWORD cb = sizeof(*startType), type;
    BOOL ok = RegQueryValueExW(hk, SYSMAIN_VALUE, NULL, &type, (LPBYTE)startType, &cb) == ERROR_SUCCESS
              && type == REG_DWORD && cb == sizeof(*startType);
    RegCloseKey(hk);
    return ok;
}

static void DisableSysMain(SC_HANDLE scm)
{
    SC_HANDLE sm = OpenServiceW(scm, SYSMAIN, SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG |
                                             SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!sm) {
        if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) Out(L"  SysMain (Superfetch) service not found, skipped.\n");
        else Out(L"  Cannot open SysMain (error %lu), skipped.\n", (unsigned long)GetLastError());
        return;
    }
    DWORD st = QueryStartType(sm);
    if (st == 0xFFFFFFFF) {
        Out(L"  Cannot read the SysMain configuration (error %lu).\n", (unsigned long)GetLastError());
    } else if (st == SERVICE_DISABLED) {
        Out(L"  SysMain (Superfetch) is already disabled.\n");
    } else {
        SaveSysMainStart(st);
        if (ChangeStartType(sm, SERVICE_DISABLED))
            Out(L"  SysMain (Superfetch) start type: %ls -> disabled\n", StartTypeName(st));
        else
            Out(L"  Failed to disable SysMain (error %lu).\n", (unsigned long)GetLastError());
    }
    DWORD state;
    if (QueryState(sm, &state, NULL) && state != SERVICE_STOPPED) {
        wchar_t buf[48];
        DWORD e = StopServiceAndWait(sm, 10000);
        if (e == NO_ERROR) Out(L"  SysMain stopped.\n");
        else Out(L"  SysMain could not be stopped (%ls); it will not start again after a reboot.\n", StopErrorText(e, buf));
    }
    CloseServiceHandle(sm);
}

static void RestoreSysMain(SC_HANDLE scm, DWORD saved)
{
    SC_HANDLE sm = OpenServiceW(scm, SYSMAIN, SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG |
                                             SERVICE_START | SERVICE_QUERY_STATUS);
    if (!sm) { Out(L"  Cannot open SysMain (error %lu); its start type was not restored.\n", (unsigned long)GetLastError()); return; }
    if (ChangeStartType(sm, saved)) {
        Out(L"  SysMain (Superfetch) start type restored to: %ls\n", StartTypeName(saved));
        DWORD state;
        if (saved == SERVICE_AUTO_START && QueryState(sm, &state, NULL) && state != SERVICE_RUNNING
            && StartServiceW(sm, 0, NULL))
            Out(L"  SysMain restarted.\n");
    } else {
        Out(L"  Failed to restore the SysMain start type (error %lu).\n", (unsigned long)GetLastError());
    }
    CloseServiceHandle(sm);
}

static void RemoveServiceIfExists(SC_HANDLE scm, const wchar_t *name, const wchar_t *label)
{
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) return;
    Out(L"Found %ls, removing...\n", label);
    StopServiceAndWait(svc, 10000);
    if (DeleteService(svc)) Out(L"  Deleted.\n");
    else Out(L"  Delete failed (error %lu).\n", (unsigned long)GetLastError());
    CloseServiceHandle(svc);
}

/* ---------------------------------------------------------------- install */

static int DoInstall(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, SERVICES_ACTIVE_DATABASE, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        Out(L"Cannot open the Service Control Manager (error %lu). %ls", (unsigned long)GetLastError(),
            GetLastError() == ERROR_ACCESS_DENIED ? L"Administrator rights are required.\n" : L"\n");
        return 1;
    }
    int rc = 1;
    SC_HANDLE svc = NULL;

    wchar_t exe[MAX_PATH], binpath[MAX_PATH + 40];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    /* always quoted: an unquoted path with spaces is a classic service bug */
    _snwprintf(binpath, sizeof(binpath) / sizeof(binpath[0]), L"\"%ls\"", exe);
    if (gIntervalMs != DEFAULT_INTERVAL)
        _snwprintf(binpath + wcslen(binpath), 24, L" -i %lu", (unsigned long)gIntervalMs);

    Out(L"Installing StandbyCleaner\n-------------------------\n");

    RemoveServiceIfExists(scm, OLD_SVC_NAME, L"the obsolete debug service StandbyCleaner2");

    svc = OpenServiceW(scm, SVC_NAME, SERVICE_ALL_ACCESS);
    if (svc) {
        DWORD state;
        QueryState(svc, &state, NULL);
        Out(L"Service already exists (state: %ls), updating configuration...\n", StateName(state));
        /* the binary may have been replaced: stop so the new one is used */
        if (state != SERVICE_STOPPED) {
            DWORD e = StopServiceAndWait(svc, 15000);
            if (e != NO_ERROR) {
                wchar_t buf[48];
                Out(L"  The service did not stop (%ls); updating the configuration anyway.\n", StopErrorText(e, buf));
            }
        }
        if (ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                 binpath, NULL, NULL, NULL, NULL, NULL, NULL))
            Out(L"  Path: %ls\n  Start type: Automatic   Account: LocalSystem\n", binpath);
        else {
            Out(L"  Failed to update the service configuration (error %lu).\n", (unsigned long)GetLastError());
            goto done;
        }
    } else if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
        /* no service (running): an instance mutex therefore belongs to a stray
         * resident copy, which would duplicate the service's work */
        HANDLE other = OpenMutexW(SYNCHRONIZE, FALSE, MUTEX_NAME);
        if (other) {
            CloseHandle(other);
            Out(L"Note: a resident StandbyCleaner instance is running; end it in Task Manager or it will duplicate the service.\n");
        }
        svc = CreateServiceW(scm, SVC_NAME, SVC_DISPLAY, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binpath, NULL, NULL, NULL, NULL, NULL);
        if (!svc) { Out(L"Failed to create the service (error %lu).\n", (unsigned long)GetLastError()); goto done; }
        Out(L"Service StandbyCleaner created\n  Path: %ls\n  Start type: Automatic   Account: LocalSystem\n", binpath);
    } else {
        Out(L"Cannot open the service (error %lu).\n", (unsigned long)GetLastError());
        goto done;
    }

    SERVICE_DESCRIPTIONW desc;
    desc.lpDescription = (LPWSTR)SVC_DESC;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    Out(L"\nSysMain (Superfetch) keeps refilling the standby list:\n");
    DisableSysMain(scm);

    Out(L"\nStarting the service...\n");
    if (!StartServiceW(svc, 0, NULL) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        Out(L"  Start failed (error %lu).\n", (unsigned long)GetLastError());
        goto done;
    }
    DWORD state;
    if (WaitForState(svc, SERVICE_RUNNING, 10000, &state)) {
        Out(L"  Service started.\n");
        rc = 0;
    } else if (state == SERVICE_STOPPED) {
        DWORD code = 0;
        QueryState(svc, NULL, &code);
        Out(L"  The service stopped immediately with exit code %lu. %ls\n", (unsigned long)code,
            code == 1314 ? L"The service account lacks SeProfileSingleProcessPrivilege."
                         : L"See Event Viewer -> Windows Logs -> System.");
    } else {
        Out(L"  Service state: %ls (timed out waiting).\n", StateName(state));
    }

done:
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    Out(rc == 0 ? L"\nService StandbyCleaner installed successfully.\n" : L"\nInstallation did not complete.\n");
    return rc;
}

/* ---------------------------------------------------------------- uninstall */

static int DoUninstall(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, SERVICES_ACTIVE_DATABASE, SC_MANAGER_CONNECT);
    if (!scm) {
        Out(L"Cannot open the Service Control Manager (error %lu).\n", (unsigned long)GetLastError());
        return 1;
    }
    Out(L"Uninstalling StandbyCleaner\n---------------------------\n");

    SC_HANDLE svc = OpenServiceW(scm, SVC_NAME, SERVICE_ALL_ACCESS);
    if (!svc) {
        int rc = 1;
        if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) { Out(L"Service StandbyCleaner is not installed, nothing to uninstall.\n"); rc = 0; }
        else Out(L"Cannot open the service (error %lu).\n", (unsigned long)GetLastError());
        CloseServiceHandle(scm);
        return rc;
    }

    Out(L"Stopping the service...\n");
    {
        DWORD e = StopServiceAndWait(svc, 15000);
        if (e != NO_ERROR) {
            wchar_t buf[48];
            Out(L"  The service did not stop (%ls); deleting anyway.\n", StopErrorText(e, buf));
        }
    }

    DWORD saved;
    BOOL haveSaved = ReadSavedSysMainStart(&saved);

    int rc = 1;
    if (DeleteService(svc))
        Out(L"Service StandbyCleaner deleted (if services.msc is open, it is removed only after it is closed).\n");
    else {
        Out(L"Failed to delete the service (error %lu).\n", (unsigned long)GetLastError());
        goto done;
    }
    CloseServiceHandle(svc);
    svc = NULL;                    /* let the SCM finish the deletion */

    Out(L"\nRestoring SysMain (Superfetch)...\n");
    if (haveSaved) RestoreSysMain(scm, saved);
    else Out(L"  No saved original state (probably installed by an old version); left as is.\n");
    rc = 0;

done:
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    Out(rc == 0 ? L"\nUninstall completed.\n" : L"\nUninstall did not complete.\n");
    return rc;
}

/* ---------------------------------------------------------------- test */

static const wchar_t *FmtBytes(ULONGLONG b, wchar_t *buf, size_t cch)
{
    if (b >= (1ULL << 30))
        _snwprintf(buf, cch, L"%lu.%lu GB", (unsigned long)(b >> 30),
                   (unsigned long)((b % (1ULL << 30)) * 10 >> 30));
    else if (b >= (1ULL << 20))
        _snwprintf(buf, cch, L"%lu MB", (unsigned long)(b >> 20));
    else
        _snwprintf(buf, cch, L"%lu KB", (unsigned long)(b >> 10));
    return buf;
}

static int DoTest(void)
{
    Out(L"StandbyCleaner diagnostic run, pid = %lu\n\n", (unsigned long)GetCurrentProcessId());
    if (!InitNative()) { Out(L"[1] Resolving ntdll!NtSetSystemInformation ... FAILED\n"); return 1; }
    Out(L"[1] Resolving ntdll!NtSetSystemInformation ... OK\n");

    wchar_t err[512];
    Out(L"[2] Enabling SeProfileSingleProcessPrivilege ... ");
    if (!EnablePrivilege(err, 512)) { Out(L"FAILED\n    -> %ls\n", err); return 1; }
    Out(L"OK\n");

    ULONGLONG before, after;
    wchar_t b1[32];
    Out(L"[3] Standby memory before ... %ls\n",
        QueryStandbyBytes(&before) ? FmtBytes(before, b1, 32) : L"(not available)");

    NTSTATUS st = PurgeOnce();
    Out(L"[4] NtSetSystemInformation(0x50, MemoryPurgeStandbyList) ... NTSTATUS = 0x%08lX (%ls)\n",
        (unsigned long)st, StatusText(st));

    wchar_t b2[32];
    Out(L"[5] Standby memory after ... %ls\n",
        QueryStandbyBytes(&after) ? FmtBytes(after, b2, 32) : L"(not available)");

    if (NT_SUCCESS(st))
        Out(L"\nEnvironment OK. If the standby list fills right back up, SysMain (Superfetch)\n"
              L"is refilling it; Install.bat disables it automatically.\n");
    else
        Out(L"\nSomething is wrong; check the NTSTATUS above (see README.txt).\n");
    return NT_SUCCESS(st) ? 0 : 1;
}

/* ---------------------------------------------------------------- main */

static void Usage(void)
{
    Out(L"StandbyCleaner - purges the Windows standby memory list\n\n"
        "Usage:\n"
        "  StandbyCleaner.exe                 started by the Service Control Manager: runs as the\n"
        "                                     service; started directly: silent resident process\n"
        "  StandbyCleaner.exe -i <ms>         purge interval (default 2000, minimum 100)\n"
        "  StandbyCleaner.exe -install        install as an auto-start service and disable SysMain (Superfetch)\n"
        "  StandbyCleaner.exe -uninstall      stop and delete the service, restore SysMain's start type\n"
        "  StandbyCleaner.exe -test           run one purge and show diagnostics\n");
}

enum { MODE_RUN = 0, MODE_INSTALL, MODE_UNINSTALL, MODE_TEST };

int main(int argc, char **argv)
{
    int mode = MODE_RUN;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-install"))        mode = MODE_INSTALL;
        else if (!strcmp(argv[i], "-uninstall")) mode = MODE_UNINSTALL;
        else if (!strcmp(argv[i], "-test"))      mode = MODE_TEST;
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v >= MIN_INTERVAL && v <= MAX_INTERVAL) gIntervalMs = (DWORD)v;
        }
        else if (!strcmp(argv[i], "-?") || !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            AttachConsoleForOutput();
            Usage();
            WaitIfOwnConsole();
            return 0;
        } else {
            AttachConsoleForOutput();
            Out(L"Unknown argument: %hs\n\n", argv[i]);
            Usage();
            WaitIfOwnConsole();
            return 2;
        }
    }

    if (mode == MODE_RUN) {
        /* Started by the SCM -> run the service until it is stopped. The call
         * fails immediately (1063) when we were not started by the SCM. */
        SERVICE_TABLE_ENTRYW table[2] = { { (LPWSTR)SVC_NAME, ServiceMain }, { NULL, NULL } };
        if (StartServiceCtrlDispatcherW(table)) return 0;

        /* otherwise: resident background mode; needs elevation, ask for it */
        if (!IsElevated()) {
            wchar_t params[64];
            params[0] = 0;
            if (gIntervalMs != DEFAULT_INTERVAL) {
                wcscat(params, L"-i ");
                _snwprintf(params + wcslen(params), 24, L"%lu", (unsigned long)gIntervalMs);
            }
            RelaunchElevated(params, FALSE);     /* the elevated copy stays resident */
            return 1;
        }
        return RunResident();
    }

    AttachConsoleForOutput();

    if (!IsElevated()) {
        wchar_t params[64];
        wcscpy(params, mode == MODE_INSTALL ? L"-install" :
                        mode == MODE_UNINSTALL ? L"-uninstall" : L"-test");
        if (gIntervalMs != DEFAULT_INTERVAL) {
            wcscat(params, L" -i ");
            _snwprintf(params + wcslen(params), 24, L"%lu", (unsigned long)gIntervalMs);
        }
        Out(L"Administrator rights are required, requesting elevation (UAC)...\n");
        int rc = RelaunchElevated(params, TRUE);  /* the elevated copy writes into this console */
        WaitIfOwnConsole();
        return rc;
    }

    int rc;
    switch (mode) {
    case MODE_INSTALL:   rc = DoInstall();   break;
    case MODE_UNINSTALL: rc = DoUninstall(); break;
    default:             rc = DoTest();      break;
    }
    WaitIfOwnConsole();
    return rc;
}
