#define _WIN32_WINNT 0x0601

#include "debug_log.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

/* ---- crash diagnostics -------------------------------------------------
   One append per event into debug.log next to the executable, plus an
   unhandled-exception filter that records the faulting exception code and
   address.  debug.log rotates to debug.last.log once it reaches 1 MB; the
   older copy is discarded.  No allocation, failures ignored, and the crash
   path writes directly without taking any lock, so a crash during another
   trace write cannot deadlock away the report.  Normal events share one
   persistent append handle behind an SRW lock; see the persistent append
   handle block below.  Concurrent appends are safe because each event is
   a single WriteFile on a FILE_APPEND_DATA handle. */

static const wchar_t * const DEBUG_LOG_NAME = L"debug.log";
static const wchar_t * const DEBUG_LAST_LOG_NAME = L"debug.last.log";
static const LONGLONG DEBUG_LOG_MAX_BYTES = 1024 * 1024;

static bool debug_log_path(wchar_t *path, size_t capacity, const wchar_t *name)
{
    wchar_t executable[MAX_PATH * 4];
    wchar_t *last = 0;
    size_t i, directoryLength, nameLength;
    DWORD length = GetModuleFileNameW(0, executable,
                                      (DWORD)((sizeof(executable) / sizeof(executable[0])) - 1));
    if (!length || length >= (sizeof(executable) / sizeof(executable[0])) - 1) return false;
    executable[length] = 0;
    for (i = 0; executable[i]; ++i)
        if (executable[i] == L'\\' || executable[i] == L'/') last = executable + i;
    directoryLength = last ? (size_t)(last - executable) + 1 : 0;
    nameLength = wcslen(name);
    if (directoryLength + nameLength + 1 > capacity) return false;
    CopyMemory(path, executable, directoryLength * sizeof(wchar_t));
    CopyMemory(path + directoryLength, name, (nameLength + 1) * sizeof(wchar_t));
    return true;
}

static ULONGLONG debug_log_elapsed()
{
    static ULONGLONG start = 0;
    ULONGLONG now = GetTickCount64();
    ULONGLONG base = start;
    if (!base)
    {
        base = now;
        start = now;
    }
    return now - base;
}

static void debug_log_write(const wchar_t *path, const wchar_t *lastPath,
                            const char *text, int length)
{
    HANDLE handle;
    DWORD written;
    LARGE_INTEGER size;
    handle = CreateFileW(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, 0);
    if (handle == INVALID_HANDLE_VALUE) return;
    if (GetFileSizeEx(handle, &size) && size.QuadPart >= DEBUG_LOG_MAX_BYTES)
    {
        CloseHandle(handle);
        MoveFileExW(path, lastPath, MOVEFILE_REPLACE_EXISTING);
        handle = CreateFileW(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, 0);
        if (handle == INVALID_HANDLE_VALUE) return;
    }
    WriteFile(handle, text, (DWORD)length, &written, 0);
    CloseHandle(handle);
}

/* ---- persistent append handle (normal events only) ----------------------
   The original code opened, sized, wrote and closed debug.log for every
   event. With the exe (and so the log) on a network share that is four
   round trips per line, about 60 ms each, on the request thread: a single
   file recycle logged ~13 lines and paid close to a second in log I/O.

   Now ZhappTraceEvent keeps one append handle open for the life of the
   process. Writers share an SRW lock (so they still run concurrently);
   only open, reopen and rotation take it exclusively. The size is tracked
   in memory instead of asking the server per line, and FlushFileBuffers
   runs at most once per DEBUG_LOG_FLUSH_MS, claimed by whichever writer
   notices it is due. Between flushes the OS decides when data reaches the
   server; a process crash still loses nothing (the handle closes at exit),
   only a power loss or dropped connection can cost the last second.

   If the persistent open or a write fails, the event falls back to the old
   open-write-close path and the handle is retried later, so logging never
   gets worse than before. The crash filter and session-start line keep the
   old direct path and never touch the lock, so a crash cannot deadlock on
   a held lock. The in-memory size counts only this process's own bytes, so
   rotation can lag if another process appends heavily to the same file. */
static HANDLE g_logHandle = INVALID_HANDLE_VALUE;
static LONGLONG volatile g_logSize = 0;
static LONGLONG volatile g_logFlushTick = 0;
static LONGLONG volatile g_logNextOpenTick = 0;
static SRWLOCK g_logLock = SRWLOCK_INIT;
static const LONGLONG DEBUG_LOG_FLUSH_MS = 1000;
static const LONGLONG DEBUG_LOG_REOPEN_MS = 2000;

/* Caller holds g_logLock exclusively. Closes any old handle, opens the log,
   and rotates it first if it is already at the size cap. */
static void debug_log_open_locked(const wchar_t *path, const wchar_t *lastPath)
{
    LARGE_INTEGER size;
    int pass;
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        FlushFileBuffers(g_logHandle);
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
    }
    for (pass = 0; pass < 2; ++pass)
    {
        g_logHandle = CreateFileW(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, 0,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        if (g_logHandle == INVALID_HANDLE_VALUE) break;
        size.QuadPart = 0;
        if (pass == 0 && GetFileSizeEx(g_logHandle, &size) &&
            size.QuadPart >= DEBUG_LOG_MAX_BYTES)
        {
            CloseHandle(g_logHandle);
            g_logHandle = INVALID_HANDLE_VALUE;
            MoveFileExW(path, lastPath, MOVEFILE_REPLACE_EXISTING);
            continue;
        }
        g_logSize = size.QuadPart;
        g_logFlushTick = (LONGLONG)GetTickCount64();
        return;
    }
    g_logNextOpenTick = (LONGLONG)GetTickCount64() + DEBUG_LOG_REOPEN_MS;
}

static void debug_log_append(const wchar_t *path, const wchar_t *lastPath,
                             const char *text, int length)
{
    DWORD written = 0;
    LONGLONG now;
    LONGLONG last;
    int attempt;
    int done;
    int reopen;

    for (attempt = 0; attempt < 2; ++attempt)
    {
        done = 0;
        reopen = 0;
        AcquireSRWLockShared(&g_logLock);
        if (g_logHandle != INVALID_HANDLE_VALUE &&
            g_logSize < DEBUG_LOG_MAX_BYTES)
        {
            if (WriteFile(g_logHandle, text, (DWORD)length, &written, 0))
            {
                InterlockedExchangeAdd64(&g_logSize, length);
                now = (LONGLONG)GetTickCount64();
                last = g_logFlushTick;
                if (now - last >= DEBUG_LOG_FLUSH_MS &&
                    InterlockedCompareExchange64(&g_logFlushTick, now, last) == last)
                    FlushFileBuffers(g_logHandle);
                done = 1;
            }
            else
                reopen = 1;
        }
        ReleaseSRWLockShared(&g_logLock);
        if (done) return;

        AcquireSRWLockExclusive(&g_logLock);
        if (reopen || g_logHandle == INVALID_HANDLE_VALUE ||
            g_logSize >= DEBUG_LOG_MAX_BYTES)
        {
            if (reopen || (LONGLONG)GetTickCount64() >= g_logNextOpenTick)
                debug_log_open_locked(path, lastPath);
        }
        ReleaseSRWLockExclusive(&g_logLock);
        if (g_logHandle == INVALID_HANDLE_VALUE) break;
    }
    debug_log_write(path, lastPath, text, length);
}

static LONG WINAPI debug_log_crash(EXCEPTION_POINTERS *info)
{
    char text[512];
    wchar_t path[MAX_PATH * 4];
    wchar_t lastPath[MAX_PATH * 4];
    ULONGLONG elapsed;
    EXCEPTION_RECORD *record = info ? info->ExceptionRecord : 0;
    int length;
    if (!debug_log_path(path, sizeof(path) / sizeof(path[0]), DEBUG_LOG_NAME))
        return EXCEPTION_CONTINUE_SEARCH;
    if (!debug_log_path(lastPath, sizeof(lastPath) / sizeof(lastPath[0]), DEBUG_LAST_LOG_NAME))
        return EXCEPTION_CONTINUE_SEARCH;
    elapsed = debug_log_elapsed();
    text[0] = 0;
    length = _snprintf(text, sizeof(text) - 3,
                       "+%u.%03u tid=%lu CRASH code=0x%08lx address=%p\r\n",
                       (unsigned)(elapsed / 1000), (unsigned)(elapsed % 1000),
                       (unsigned long)GetCurrentThreadId(),
                       record ? (unsigned long)record->ExceptionCode : 0ul,
                       record ? record->ExceptionAddress : (PVOID)0);
    if (length < 0)
    {
        text[sizeof(text) - 3] = 0;
        text[sizeof(text) - 2] = 0;
        length = (int)strlen(text);
    }
    if (length > 0) debug_log_write(path, lastPath, text, length);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ZhappTraceInstall()
{
    static LONG installed = 0;
    char text[128];
    wchar_t path[MAX_PATH * 4];
    wchar_t lastPath[MAX_PATH * 4];
    SYSTEMTIME now;
    int length;
    if (InterlockedCompareExchange(&installed, 1, 0) != 0) return;
    (void)debug_log_elapsed();
    SetUnhandledExceptionFilter(debug_log_crash);
    if (!debug_log_path(path, sizeof(path) / sizeof(path[0]), DEBUG_LOG_NAME)) return;
    if (!debug_log_path(lastPath, sizeof(lastPath) / sizeof(lastPath[0]), DEBUG_LAST_LOG_NAME)) return;
    GetLocalTime(&now);
    text[0] = 0;
    length = _snprintf(text, sizeof(text) - 3,
                       "%04u-%02u-%02uT%02u:%02u:%02u.%03u session-start pid=%lu\r\n",
                       (unsigned)now.wYear, (unsigned)now.wMonth, (unsigned)now.wDay,
                       (unsigned)now.wHour, (unsigned)now.wMinute, (unsigned)now.wSecond,
                       (unsigned)now.wMilliseconds,
                       (unsigned long)GetCurrentProcessId());
    if (length < 0)
    {
        text[sizeof(text) - 3] = 0;
        text[sizeof(text) - 2] = 0;
        length = (int)strlen(text);
    }
    if (length > 0) debug_log_write(path, lastPath, text, length);
}

void ZhappTraceEvent(const char *file, unsigned long line,
                     const char *event, const char *detail)
{
    char text[1024];
    char bounded[512];
    wchar_t path[MAX_PATH * 4];
    wchar_t lastPath[MAX_PATH * 4];
    ULONGLONG elapsed;
    int length;
    const char *base = file;
    size_t i;

    if (file)
        for (i = 0; file[i]; ++i)
            if (file[i] == '\\' || file[i] == '/') base = file + i + 1;
    bounded[0] = 0;
    if (detail)
    {
        for (i = 0; detail[i] && i < sizeof(bounded) - 1; ++i) bounded[i] = detail[i];
        bounded[i] = 0;
    }
    if (!debug_log_path(path, sizeof(path) / sizeof(path[0]), DEBUG_LOG_NAME)) return;
    if (!debug_log_path(lastPath, sizeof(lastPath) / sizeof(lastPath[0]), DEBUG_LAST_LOG_NAME)) return;
    elapsed = debug_log_elapsed();
    text[0] = 0;
    length = _snprintf(text, sizeof(text) - 3,
                       "+%u.%03u tid=%lu %s:%lu %s %s\r\n",
                       (unsigned)(elapsed / 1000), (unsigned)(elapsed % 1000),
                       (unsigned long)GetCurrentThreadId(),
                       base ? base : "?", line, event ? event : "?", bounded);
    if (length < 0)
    {
        text[sizeof(text) - 3] = 0;
        text[sizeof(text) - 2] = 0;
        length = (int)strlen(text);
    }
    if (length > 0) debug_log_append(path, lastPath, text, length);
}