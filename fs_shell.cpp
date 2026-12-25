#define _WIN32_WINNT 0x0601

#include "fs_shell.h"

#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <knownfolders.h>

#include <stdio.h>

#include "debug_log.h"
#include "foreground_attach.h"
#include "wdk_fixes_last_include.h"

/* STAGE A EXPERIMENT (handoff-recycle-perform-gap.md, A1): run file
   operations ownerless, like P:\recycler\recyc.exe.  Delete this block, or
   build with the macro already defined, to restore the owner window. */
#ifndef ZHAPP_NO_SHELL_OWNER
#define ZHAPP_NO_SHELL_OWNER
#endif

#ifdef ZHAPP_FILE_MANAGER

namespace
{

struct WorkItem
{
    WorkItem *next;
    ZhappShellWorkFn fn;
    void *context;
    HANDLE done;
    const char *op;
};

static CRITICAL_SECTION queueLock;
static bool queueLockInitialized = false;
static HANDLE workEvent = 0;
static bool shellThreadStarted = false;
static WorkItem *queueHead = 0;
static WorkItem *queueTail = 0;

/* Process-lifetime init: runs single-threaded at CRT startup, so worker
   threads can never race it. */
struct ShellLockInit
{
    ShellLockInit()
    {
        InitializeCriticalSection(&queueLock);
        queueLockInitialized = true;
        workEvent = CreateEventW(0, FALSE, FALSE, 0);
    }
};
static ShellLockInit shellLockInit;

static DWORD WINAPI ShellThreadProc(void *unused);

static bool ensure_shell_thread(void)
{
    HANDLE thread;
    if (shellThreadStarted) return true;
    thread = CreateThread(0, 0, ShellThreadProc, 0, 0, 0);
    if (!thread) return false;
    CloseHandle(thread);
    shellThreadStarted = true;
    return true;
}

static DWORD WINAPI ShellThreadProc(void *unused)
{
    (void)unused;
    if (FAILED(CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
        return 1;
    for (;;)
    {
        WorkItem *item;
        DWORD wait;
        MSG message;
        for (;;)
        {
            EnterCriticalSection(&queueLock);
            item = queueHead;
            if (item)
            {
                queueHead = item->next;
                if (!queueHead) queueTail = 0;
            }
            LeaveCriticalSection(&queueLock);
            if (!item) break;
            {
                DWORD start = GetTickCount();
                char detail[128];
                TRACE_EVENT_DETAIL("shell-work", item->op);
                item->fn(item->context);
                _snprintf(detail, sizeof(detail) - 1, "%s %lums",
                          item->op ? item->op : "?",
                          (unsigned long)(GetTickCount() - start));
                detail[sizeof(detail) - 1] = 0;
                TRACE_EVENT_DETAIL("shell-work-done", detail);
            }
            SetEvent(item->done);
        }
        /* Modeless shell dialogs live on this thread, so wait for more
           work while pumping messages. */
        wait = MsgWaitForMultipleObjects(1, &workEvent, FALSE, INFINITE,
                                         QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) continue;
        if (wait == WAIT_FAILED)
        {
            Sleep(50);
            continue;
        }
        while (PeekMessageW(&message, 0, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                CoUninitialize();
                return 0;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

static BOOL CALLBACK find_tabless_window(HWND window, LPARAM result)
{
    wchar_t klass[64];
    if (GetClassNameW(window, klass, sizeof(klass) / sizeof(klass[0])) &&
        !wcscmp(klass, L"TablessMain"))
    {
        *(HWND *)result = window;
        return FALSE;
    }
    return TRUE;
}

static const unsigned __int64 FILETIME_EPOCH_SHELL =
    ((unsigned __int64)116444736000000000ULL);

static unsigned __int64 filetime_unix_ms_shell(const FILETIME &time)
{
    ULARGE_INTEGER value;
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    if (value.QuadPart < FILETIME_EPOCH_SHELL) return 0;
    return (value.QuadPart - FILETIME_EPOCH_SHELL) / 10000;
}

static bool path_exists_shell(const wchar_t *path)
{
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/*
 * Phase breadcrumb: cumulative ms since t0 plus free-form extra. The
 * caller captures the timestamp BEFORE tracing, so log I/O never lands
 * inside the measured span.
 */
static void phase_mark(DWORD t0, const char *op, const char *phase,
                       DWORD now, const char *extra)
{
    char detail[256];
    _snprintf(detail, sizeof(detail) - 1, "%s %s %lums%s%s",
              op, phase, (unsigned long)(now - t0),
              extra ? " " : "", extra ? extra : "");
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("shell-phase", detail);
}


static void leaf_name(const wchar_t *path, std::wstring *leaf)
{
    const wchar_t *slash = wcsrchr(path, L'\\');
    const wchar_t *forward = wcsrchr(path, L'/');
    const wchar_t *name = path;
    if (forward && (!slash || forward > slash)) slash = forward;
    if (slash) name = slash + 1;
    leaf->assign(name, wcslen(name));
}

static bool parent_dir(const std::wstring &path, std::wstring *parent)
{
    size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    if (slash == 2 && path.size() > 1 && path[1] == L':')
        parent->assign(path.c_str(), 3);
    else if (slash == 0)
        parent->assign(path.c_str(), 1);
    else
        parent->assign(path.c_str(), slash);
    return !parent->empty();
}

/*
 * $I metadata beside a $R bin path: 8-byte version, u64 size, FILETIME
 * deletion time, then the original path.  Version 1 (Vista/7) stores the
 * NUL-terminated UTF-16 path at offset 24; version 2 (8 and later) stores
 * a u32 path length at 24 and the path at 28.
 */
static bool read_bin_info(const wchar_t *binPath, std::wstring *original,
                          unsigned __int64 *size, FILETIME *deleted)
{
    const wchar_t *leaf;
    const wchar_t *slash;
    std::wstring sibling;
    HANDLE file;
    DWORD fileSize;
    unsigned char *data;
    DWORD done;
    size_t pathChars;
    size_t i;
    slash = wcsrchr(binPath, L'\\');
    leaf = slash ? slash + 1 : binPath;
    if (leaf[0] != L'$' || leaf[1] != L'R') return false;
    sibling.assign(binPath, (size_t)(leaf - binPath));
    sibling.push_back(L'$');
    sibling.push_back(L'I');
    sibling.append(leaf + 2);
    file = CreateFileW(sibling.c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return false;
    fileSize = GetFileSize(file, 0);
    if (fileSize == INVALID_FILE_SIZE || fileSize < 26 || fileSize > 65536)
    {
        CloseHandle(file);
        return false;
    }
    data = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, fileSize);
    if (!data)
    {
        CloseHandle(file);
        return false;
    }
    done = 0;
    if (!ReadFile(file, data, fileSize, &done, 0) || done != fileSize)
    {
        HeapFree(GetProcessHeap(), 0, data);
        CloseHandle(file);
        return false;
    }
    CloseHandle(file);
    CopyMemory(size, data + 8, 8);
    {
        unsigned __int64 version = 0;
        unsigned __int64 deletedValue = 0;
        CopyMemory(&version, data, 8);
        CopyMemory(&deletedValue, data + 16, 8);
        deleted->dwLowDateTime = (DWORD)(deletedValue & 0xffffffff);
        deleted->dwHighDateTime = (DWORD)(deletedValue >> 32);
        if (version == 1)
        {
            pathChars = (fileSize - 24) / sizeof(wchar_t);
            for (i = 0; i < pathChars; ++i)
                if (((const wchar_t *)(data + 24))[i] == 0) break;
            if (i == 0 || i >= pathChars)
            {
                HeapFree(GetProcessHeap(), 0, data);
                return false;
            }
            original->assign((const wchar_t *)(data + 24), i);
        }
        else if (version == 2)
        {
            unsigned long pathLength = 0;
            CopyMemory(&pathLength, data + 24, 4);
            if (!pathLength || pathLength > 32767 ||
                28 + (unsigned __int64)pathLength * 2 > fileSize)
            {
                HeapFree(GetProcessHeap(), 0, data);
                return false;
            }
            for (i = 0; i < pathLength; ++i)
                if (((const wchar_t *)(data + 28))[i] == 0) break;
            if (!i)
            {
                HeapFree(GetProcessHeap(), 0, data);
                return false;
            }
            original->assign((const wchar_t *)(data + 28), i);
        }
        else
        {
            HeapFree(GetProcessHeap(), 0, data);
            return false;
        }
    }
    HeapFree(GetProcessHeap(), 0, data);
    return true;
}

/*
 * One record per requested item.  The sink fills seen/hr/inBin/binId from
 * PostDeleteItem; classification happens after PerformOperations.
 */
struct BatchRecord
{
    std::wstring path;
    bool queued;
    bool seen;
    HRESULT hr;
    bool inBin;
    std::wstring binId;

    BatchRecord() : queued(false), seen(false), hr(E_FAIL), inBin(false) {}
};

struct BatchSink : IFileOperationProgressSink
{
    LONG ref;
    std::vector<BatchRecord> records;
    /* Batch-level progress accounting: set by recycle_batch_work (t0) and by
       the pre/post callbacks as the shell walks the items and their trees. */
    DWORD t0;
    unsigned long preItems;
    unsigned long postItems;
    unsigned long slowPosts;
    DWORD maxPostMs;
    DWORD preStart;
    /* Stage A5: where the time sits relative to the delete itself.  Absolute
       GetTickCount values (0 = never fired); performBase is the tick taken
       just before PerformOperations. */
    DWORD performBase;
    DWORD startAt;
    DWORD firstPreAt;
    DWORD lastPostAt;
    DWORD finishAt;

    BatchSink() : ref(1), t0(0), preItems(0), postItems(0), slowPosts(0),
                  maxPostMs(0), preStart(GetTickCount()), performBase(0),
                  startAt(0), firstPreAt(0), lastPostAt(0), finishAt(0)
    {
    }

    static void *operator new(size_t bytes) throw()
    {
        return HeapAlloc(GetProcessHeap(), 0, bytes);
    }
    static void operator delete(void *p) throw()
    {
        if (p) HeapFree(GetProcessHeap(), 0, p);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv)
    {
        if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink)
        {
            *ppv = static_cast<IFileOperationProgressSink *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release()
    {
        LONG remaining = InterlockedDecrement(&ref);
        if (!remaining) delete this;
        return remaining;
    }
    STDMETHODIMP PostDeleteItem(DWORD, IShellItem *item, HRESULT hr,
                               IShellItem *created)
    {
        DWORD now = GetTickCount();
        DWORD ms = now - preStart;
        lastPostAt = now;
        ++postItems;
        if (ms > maxPostMs) maxPostMs = ms;
        if (ms > 500 || FAILED(hr))
        {
            char slow[96];
            ++slowPosts;
            _snprintf(slow, sizeof(slow) - 1, "index=%lu item=%lums hr=0x%08lx",
                      postItems, (unsigned long)ms, (unsigned long)hr);
            slow[sizeof(slow) - 1] = 0;
            phase_mark(t0, "recycle", "slow-item", now, slow);
        }
        /* Match the callback to a record by exact path (case-insensitive).
           When the shell walks a directory tree it fires PostDeleteItem for
           every child too; those match no record and are ignored, so they
           can never mark a top-level record as seen. */
        if (item)
        {
            PWSTR name = NULL;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) &&
                name)
            {
                size_t i;
                for (i = 0; i != records.size(); ++i)
                {
                    BatchRecord &record = records[i];
                    if (!record.queued || record.seen) continue;
                    if (_wcsicmp(record.path.c_str(), name)) continue;
                    record.seen = true;
                    record.hr = hr;
                    record.inBin = (created != NULL);
                    if (created)
                    {
                        PWSTR binName = NULL;
                        if (SUCCEEDED(created->GetDisplayName(SIGDN_FILESYSPATH,
                                                              &binName)) &&
                            binName)
                        {
                            record.binId.assign(binName, wcslen(binName));
                            CoTaskMemFree(binName);
                        }
                    }
                    break;
                }
                CoTaskMemFree(name);
            }
        }
        return S_OK;
    }
    STDMETHODIMP StartOperations()
    {
        startAt = GetTickCount();
        return S_OK;
    }
    STDMETHODIMP FinishOperations(HRESULT)
    {
        finishAt = GetTickCount();
        return S_OK;
    }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem *, LPCWSTR) { return S_OK; }
    STDMETHODIMP PostRenameItem(DWORD, IShellItem *, LPCWSTR, HRESULT, IShellItem *) { return S_OK; }
    STDMETHODIMP PreMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) { return S_OK; }
    STDMETHODIMP PostMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT, IShellItem *) { return S_OK; }
    STDMETHODIMP PreCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) { return S_OK; }
    STDMETHODIMP PostCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT, IShellItem *) { return S_OK; }
    STDMETHODIMP PreDeleteItem(DWORD, IShellItem *)
    {
        ++preItems;
        preStart = GetTickCount();
        if (!firstPreAt) firstPreAt = preStart;
        return S_OK;
    }
    STDMETHODIMP PreNewItem(DWORD, IShellItem *, LPCWSTR) { return S_OK; }
    STDMETHODIMP PostNewItem(DWORD, IShellItem *, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem *) { return S_OK; }
    STDMETHODIMP UpdateProgress(UINT, UINT) { return S_OK; }
    STDMETHODIMP ResetTimer() { return S_OK; }
    STDMETHODIMP PauseTimer() { return S_OK; }
    STDMETHODIMP ResumeTimer() { return S_OK; }
};

struct RecycleBatchWork
{
    const std::vector<std::wstring> *paths;
    std::vector<ZhappRecycleResult> *results;
    ZhappRecycleTiming *timing;
};

static bool cancelled_result(HRESULT hr)
{
    return hr == COPYENGINE_E_USER_CANCELLED ||
           hr == HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

/*
 * Owner window for file operations: the recycle batch and the restore verb.
 * Stage A runs ownerless (ZHAPP_NO_SHELL_OWNER is defined at the top of this
 * file); remove that define to put the TablessMain owner back.
 */
static HWND owner_for_file_ops(void)
{
#ifdef ZHAPP_NO_SHELL_OWNER
    return NULL;
#else
    return ZhappShellOwnerWindow();
#endif
}

static void fail_all(std::vector<ZhappRecycleResult> *results, HRESULT hr)
{
    size_t i;
    for (i = 0; i != results->size(); ++i)
    {
        (*results)[i].outcome = ZhappRecycleFailed;
        (*results)[i].status = hr;
    }
}

static void recycle_batch_work(void *opaque)
{
    RecycleBatchWork *work = (RecycleBatchWork *)opaque;
    const std::vector<std::wstring> &paths = *work->paths;
    std::vector<ZhappRecycleResult> &results = *work->results;
    size_t count = paths.size();
    std::vector<IShellItem *> items;
    IFileOperation *operation = NULL;
    BatchSink *sink = NULL;
    DWORD cookie = 0;
    HRESULT hr;
    BOOL aborted = FALSE;
    size_t queued = 0;
    size_t i;
    DWORD t0 = GetTickCount();
    DWORD performStart = 0;
    DWORD performEnd = 0;

    for (i = 0; i != count; ++i) items.push_back((IShellItem *)NULL);
    results.clear();
    for (i = 0; i != count; ++i) results.push_back(ZhappRecycleResult());
    work->timing->workMs = 0;
    work->timing->performMs = 0;
    sink = new BatchSink;
    if (!sink)
    {
        fail_all(&results, E_OUTOFMEMORY);
        return;
    }
    sink->t0 = t0;
    for (i = 0; i != count; ++i) sink->records.push_back(BatchRecord());
    for (i = 0; i != count; ++i) sink->records[i].path = paths[i];

    hr = CoCreateInstance(CLSID_FileOperation, NULL, CLSCTX_ALL,
                          IID_PPV_ARGS(&operation));
    /* SDK 6.1 declares SetOperationFlags as taking a plain DWORD. */
    if (SUCCEEDED(hr))
        /* No FOF_NOCONFIRMATION: with it the shell silently answers "yes" to
           "too big / can't recycle, delete permanently?" and deletes the tree
           item by item (seen: 9336 items, 20s, outcome not_recycled).
           Stage A4: also skip third-party copy hooks.  0x00800000 is
           FOFX_NOCOPYHOOKS from shobjidl.h; spelled as a number so it cannot
           collide with whatever form the SDK declares it in. */
        hr = operation->SetOperationFlags(FOF_ALLOWUNDO |
                                          FOF_NOERRORUI | FOF_SILENT |
                                          0x00800000);
    if (SUCCEEDED(hr))
    {
        HWND owner = owner_for_file_ops();
        if (owner) operation->SetOwnerWindow(owner);
        hr = operation->Advise(sink, &cookie);
    }
    if (FAILED(hr))
    {
        /* Whole-operation failure: every item reports it. */
        fail_all(&results, hr);
    }
    else
    {
        char extra[96];
        /* Queue every item.  An item that cannot be opened or queued gets its
           own error and the rest still run.  Every IShellItem stays alive
           until after PerformOperations. */
        for (i = 0; i != count; ++i)
        {
            HRESULT itemHr = SHCreateItemFromParsingName(
                paths[i].c_str(), NULL, IID_PPV_ARGS(&items[i]));
            if (SUCCEEDED(itemHr)) itemHr = operation->DeleteItem(items[i], NULL);
            if (FAILED(itemHr))
            {
                results[i].outcome = ZhappRecycleFailed;
                results[i].status = itemHr;
            }
            else
            {
                sink->records[i].queued = true;
                ++queued;
            }
        }
        _snprintf(extra, sizeof(extra) - 1, "queued=%lu of %lu",
                  (unsigned long)queued, (unsigned long)count);
        extra[sizeof(extra) - 1] = 0;
        phase_mark(t0, "recycle", "setup", GetTickCount(), extra);
        if (queued)
        {
            performStart = GetTickCount();
            sink->performBase = performStart;
            hr = operation->PerformOperations();
            performEnd = GetTickCount();
            operation->GetAnyOperationsAborted(&aborted);
            _snprintf(extra, sizeof(extra) - 1, "hr=0x%08lx aborted=%d",
                      (unsigned long)hr, aborted ? 1 : 0);
            extra[sizeof(extra) - 1] = 0;
            phase_mark(t0, "recycle", "perform", performEnd, extra);
            {
                char sinkExtra[200];
                /* t_* are ms after PerformOperations began; -1 = never fired.
                   The delete itself sits between t_pre and t_post. */
                #define SINK_REL(v) ((v) ? (long)((v) - sink->performBase) : -1L)
                _snprintf(sinkExtra, sizeof(sinkExtra) - 1,
                          "pre=%lu post=%lu slow=%lu maxpost=%lums "
                          "t_start=%ld t_pre=%ld t_post=%ld t_fin=%ld",
                          sink->preItems, sink->postItems, sink->slowPosts,
                          (unsigned long)sink->maxPostMs,
                          SINK_REL(sink->startAt), SINK_REL(sink->firstPreAt),
                          SINK_REL(sink->lastPostAt), SINK_REL(sink->finishAt));
                #undef SINK_REL
                sinkExtra[sizeof(sinkExtra) - 1] = 0;
                phase_mark(t0, "recycle", "sink", performEnd, sinkExtra);
            }
            /* Per-item outcome.  The sink record is item-specific evidence,
               so Ok does not depend on the batch-wide hr or aborted flag:
               items done before a later cancel really are in the bin.  An
               item whose record never matched (the shell spelled the path
               differently: 8.3 names, junctions, subst) and is gone reports
               NotConfirmed, never a false Ok. */
            for (i = 0; i != count; ++i)
            {
                const BatchRecord &record = sink->records[i];
                ZhappRecycleResult &result = results[i];
                bool gone;
                HRESULT bad;
                if (!record.queued) continue;
                gone = !path_exists_shell(paths[i].c_str());
                bad = FAILED(hr) ? hr : record.hr;
                if (gone && record.seen && SUCCEEDED(record.hr))
                {
                    if (record.inBin && !record.binId.empty())
                    {
                        result.outcome = ZhappRecycleOk;
                        result.status = S_OK;
                        result.binId = record.binId;
                    }
                    else
                    {
                        result.outcome = ZhappRecycleNotConfirmed;
                        result.status = bad;
                    }
                }
                else if (aborted || cancelled_result(hr) ||
                         cancelled_result(record.hr))
                {
                    result.outcome = ZhappRecycleCancelled;
                    result.status = bad;
                }
                else if (gone)
                {
                    result.outcome = ZhappRecycleNotConfirmed;
                    result.status = bad;
                }
                else
                {
                    result.outcome = ZhappRecycleFailed;
                    result.status = bad;
                }
            }
        }
    }
    if (operation)
    {
        if (cookie) operation->Unadvise(cookie);
        operation->Release();
    }
    for (i = 0; i != count; ++i)
        if (items[i]) items[i]->Release();
    sink->Release();
    work->timing->workMs = GetTickCount() - t0;
    work->timing->performMs = performEnd - performStart;
}

/*
 * STAGE A EXPERIMENT (handoff-recycle-perform-gap.md, A3): run the recycle on
 * a new short-lived STA thread, the way recyc.exe gets a fresh apartment per
 * call.  The caller is still a queued shell work item, so ordering against
 * other shell work and the shell-enter/shell-done lines are unchanged; this
 * thread exists only for the duration of one recycle.  The logic in
 * recycle_batch_work is untouched.
 */
static DWORD WINAPI recycle_fresh_thread_proc(void *opaque)
{
    if (FAILED(CoInitializeEx(0, COINIT_APARTMENTTHREADED |
                                 COINIT_DISABLE_OLE1DDE)))
        return 1; /* recycle_batch_work never ran */
    recycle_batch_work(opaque);
    CoUninitialize();
    return 0;
}

static void recycle_on_fresh_thread(void *opaque)
{
    HANDLE thread = CreateThread(0, 0, recycle_fresh_thread_proc, opaque, 0, 0);
    DWORD code = 1;
    if (thread)
    {
        WaitForSingleObject(thread, INFINITE);
        GetExitCodeThread(thread, &code);
        CloseHandle(thread);
        if (code == 0)
        {
            TRACE_EVENT_DETAIL("recycle-thread", "thread=fresh");
            return;
        }
    }
    /* CreateThread or COM init failed on the fresh thread: nothing ran, so
       run it here exactly as before. */
    TRACE_EVENT_DETAIL("recycle-thread", "thread=shell-fallback");
    recycle_batch_work(opaque);
}


struct BinListWork
{
    std::vector<ZhappBinItem> *items;
    bool ok;
};

static void list_bin_work(void *opaque)
{
    BinListWork *work = (BinListWork *)opaque;
    IShellItem *bin = NULL;
    IShellFolder *folder = NULL;
    IEnumIDList *penum = NULL;
    DWORD t0 = GetTickCount();
    unsigned long scanned = 0;
    work->ok = false;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT,
                                    NULL, IID_PPV_ARGS(&bin))))
        return;
    if (FAILED(bin->BindToHandler(NULL, BHID_SFObject, IID_PPV_ARGS(&folder))))
    {
        bin->Release();
        return;
    }
    if (FAILED(folder->EnumObjects(NULL, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS,
                                   &penum)))
    {
        folder->Release();
        bin->Release();
        return;
    }
    phase_mark(t0, "bin", "bind-enum", GetTickCount(), 0);
    for (;;)
    {
        DWORD itemStart = GetTickCount();
        LPITEMIDLIST pidl = NULL;
        HRESULT next = penum->Next(1, &pidl, NULL);
        IShellItem *child = NULL;
        PWSTR parsing = NULL;
        if (next == S_FALSE)
        {
            work->ok = true;
            break;
        }
        if (FAILED(next)) break;
        ++scanned;
        if (SUCCEEDED(SHCreateShellItem(NULL, folder, pidl, &child)) &&
            SUCCEEDED(child->GetDisplayName(SIGDN_FILESYSPATH, &parsing)) &&
            parsing && parsing[0])
        {
            ZhappBinItem entry;
            WIN32_FILE_ATTRIBUTE_DATA info;
            entry.id.assign(parsing, wcslen(parsing));
            if (GetFileAttributesExW(parsing, GetFileExInfoStandard, &info))
            {
                entry.size = ((unsigned __int64)info.nFileSizeHigh << 32) |
                             info.nFileSizeLow;
                entry.mtimeMs = filetime_unix_ms_shell(info.ftLastWriteTime);
                entry.isDirectory = (info.dwFileAttributes &
                                     FILE_ATTRIBUTE_DIRECTORY) != 0;
            }
            {
                std::wstring original;
                unsigned __int64 size = 0;
                FILETIME deleted;
                if (read_bin_info(parsing, &original, &size, &deleted))
                {
                    entry.original = original;
                    entry.haveOriginal = true;
                    entry.size = size;
                    entry.deletedMs = filetime_unix_ms_shell(deleted);
                    entry.haveDeleted = true;
                    leaf_name(original.c_str(), &entry.name);
                }
                else
                    leaf_name(parsing, &entry.name);
            }
            work->items->push_back(entry);
        }
        {
            DWORD itemMs = GetTickCount() - itemStart;
            if (itemMs > 500)
            {
                char slow[64];
                _snprintf(slow, sizeof(slow) - 1, "index=%lu item=%lums",
                          scanned, (unsigned long)itemMs);
                slow[sizeof(slow) - 1] = 0;
                phase_mark(t0, "bin", "slow-item", GetTickCount(), slow);
            }
        }
        if (parsing) CoTaskMemFree(parsing);
        if (child) child->Release();
        if (pidl) CoTaskMemFree(pidl);
    }
    {
        char extra[48];
        _snprintf(extra, sizeof(extra) - 1, "items=%lu", scanned);
        extra[sizeof(extra) - 1] = 0;
        phase_mark(t0, "bin", "scan-done", GetTickCount(), extra);
    }
    penum->Release();
    folder->Release();
    bin->Release();
}

struct RestoreBatchWork
{
    const std::vector<std::wstring> *ids;
    std::vector<ZhappRestoreResult> *results;
    ZhappRestoreTiming *timing;
};

static void fail_all_restore(std::vector<ZhappRestoreResult> *results,
                             HRESULT hr)
{
    size_t i;
    for (i = 0; i != results->size(); ++i)
    {
        (*results)[i].outcome = ZhappRestoreFailed;
        (*results)[i].status = hr;
    }
}

/*
 * ONE GetUIObjectOf, QueryContextMenu and InvokeCommand("undelete") for every
 * picked item.  CMF_DEFAULTONLY first (the shell skips registered
 * context-menu handlers); if the menu or the verb fails, retry once with
 * CMF_NORMAL and trace that the fallback ran.  The retry only happens when
 * no picked $R is gone, so a verb that half-ran is never invoked twice.
 *
 * ANSI CMINVOKECOMMANDINFO on purpose: the bin menu rejects the EX/Unicode
 * invoke with E_INVALIDARG (verified against the live shell 2026-11-15).  The
 * canonical restore verb is "undelete" (Raymond Chen, "Invoking commands on
 * items in the Recycle Bin").
 */
static HRESULT run_undelete(IShellFolder *folder,
                            std::vector<LPCITEMIDLIST> &picked,
                            const std::vector<std::wstring> &pickedIds,
                            DWORD t0)
{
    IContextMenu *menu = NULL;
    HRESULT hr;
    UINT flags[2];
    int attempt;
    size_t k;
    char extra[48];

    flags[0] = CMF_DEFAULTONLY;
    flags[1] = CMF_NORMAL;
    hr = folder->GetUIObjectOf(NULL, (UINT)picked.size(), &picked[0],
                               IID_IContextMenu, NULL, (void **)&menu);
    _snprintf(extra, sizeof(extra) - 1, "hr=0x%08lx n=%lu",
              (unsigned long)hr, (unsigned long)picked.size());
    extra[sizeof(extra) - 1] = 0;
    phase_mark(t0, "restore", "uiobject", GetTickCount(), extra);
    if (FAILED(hr)) return hr;
    for (attempt = 0; attempt != 2; ++attempt)
    {
        HMENU popup = CreatePopupMenu();
        bool moved = false;
        if (!popup)
        {
            hr = E_FAIL;
            break;
        }
        hr = menu->QueryContextMenu(popup, 0, 1, 0x7FFF, flags[attempt]);
        phase_mark(t0, "restore", "qcm", GetTickCount(),
                   attempt ? "cmf=normal" : "cmf=defaultonly");
        if (SUCCEEDED(hr))
        {
            CMINVOKECOMMANDINFO info;
            ZeroMemory(&info, sizeof(info));
            info.cbSize = sizeof(info);
            info.fMask = CMIC_MASK_FLAG_NO_UI;
            info.hwnd = owner_for_file_ops();
            info.lpVerb = "undelete";
            info.nShow = SW_SHOWNORMAL;
            phase_mark(t0, "restore", "invoke-begin", GetTickCount(), 0);
            hr = menu->InvokeCommand(&info);
            _snprintf(extra, sizeof(extra) - 1, "hr=0x%08lx",
                      (unsigned long)hr);
            extra[sizeof(extra) - 1] = 0;
            phase_mark(t0, "restore", "invoke-done", GetTickCount(), extra);
        }
        DestroyMenu(popup);
        if (SUCCEEDED(hr)) break;
        for (k = 0; k != pickedIds.size(); ++k)
            if (!path_exists_shell(pickedIds[k].c_str())) moved = true;
        if (moved) break;
        if (!attempt)
            phase_mark(t0, "restore", "retry", GetTickCount(),
                       "fallback=cmf_normal");
    }
    menu->Release();
    return hr;
}

static void restore_batch_work(void *opaque)
{
    RestoreBatchWork *work = (RestoreBatchWork *)opaque;
    const std::vector<std::wstring> &ids = *work->ids;
    std::vector<ZhappRestoreResult> &results = *work->results;
    ZhappRestoreTiming *timing = work->timing;
    size_t count = ids.size();
    std::vector<LPITEMIDLIST> pidls;
    std::vector<std::wstring> originals;
    std::vector<int> eligible;
    std::vector<LPCITEMIDLIST> picked;
    std::vector<size_t> pickedIndex;
    std::vector<std::wstring> pickedIds;
    IShellItem *bin = NULL;
    IShellFolder *folder = NULL;
    DWORD t0 = GetTickCount();
    DWORD mark = t0;
    DWORD now;
    unsigned long directHits = 0;
    unsigned long scanned = 0;
    size_t unresolved = 0;
    size_t i;
    size_t j;
    char extra[96];

    results.clear();
    for (i = 0; i != count; ++i) results.push_back(ZhappRestoreResult());
    for (i = 0; i != count; ++i) pidls.push_back((LPITEMIDLIST)NULL);
    for (i = 0; i != count; ++i) originals.push_back(std::wstring());
    for (i = 0; i != count; ++i) eligible.push_back(0);
    *timing = ZhappRestoreTiming();
    do
    {
        HRESULT verb;
        /* One bind of the Recycle Bin folder for the whole request. */
        if (FAILED(SHGetKnownFolderItem(FOLDERID_RecycleBinFolder,
                                        KF_FLAG_DEFAULT, NULL,
                                        IID_PPV_ARGS(&bin))) ||
            FAILED(bin->BindToHandler(NULL, BHID_SFObject,
                                      IID_PPV_ARGS(&folder))))
        {
            fail_all_restore(&results, E_FAIL);
            break;
        }
        now = GetTickCount();
        timing->bindMs = now - mark;
        mark = now;
        phase_mark(t0, "restore", "bind-bin", now, 0);

        /*
         * Direct lookup per item: ask the bin folder to parse the id to its
         * item instead of walking the whole bin (a walk measured about 26 ms
         * per item on Windows 11).  A result is accepted only when its
         * display path equals the id, so a wrong or unsupported parse just
         * falls through to the single fallback scan below.
         */
        for (i = 0; i != count; ++i)
        {
            LPITEMIDLIST direct = NULL;
            IShellItem *probe = NULL;
            PWSTR probeName = NULL;
            if (SUCCEEDED(folder->ParseDisplayName(NULL, NULL,
                              (LPWSTR)ids[i].c_str(), NULL, &direct, NULL)) &&
                direct)
            {
                if (SUCCEEDED(SHCreateShellItem(NULL, folder, direct,
                                                &probe)) &&
                    SUCCEEDED(probe->GetDisplayName(SIGDN_FILESYSPATH,
                                                    &probeName)) &&
                    probeName && !_wcsicmp(probeName, ids[i].c_str()))
                {
                    pidls[i] = direct;
                    ++directHits;
                }
                else
                    CoTaskMemFree(direct);
            }
            if (probeName) CoTaskMemFree(probeName);
            if (probe) probe->Release();
            if (!pidls[i]) ++unresolved;
        }
        /* Fallback: ONE enumeration for every unresolved item. */
        if (unresolved)
        {
            IEnumIDList *penum = NULL;
            size_t remaining = unresolved;
            if (SUCCEEDED(folder->EnumObjects(NULL,
                              SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &penum)))
            {
                while (remaining)
                {
                    LPITEMIDLIST pidl = NULL;
                    HRESULT next = penum->Next(1, &pidl, NULL);
                    IShellItem *child = NULL;
                    PWSTR parsing = NULL;
                    bool taken = false;
                    if (next == S_FALSE || FAILED(next))
                    {
                        if (pidl) CoTaskMemFree(pidl);
                        break;
                    }
                    ++scanned;
                    if (SUCCEEDED(SHCreateShellItem(NULL, folder, pidl,
                                                    &child)) &&
                        SUCCEEDED(child->GetDisplayName(SIGDN_FILESYSPATH,
                                                        &parsing)) &&
                        parsing)
                    {
                        for (j = 0; j != count; ++j)
                        {
                            if (pidls[j] || _wcsicmp(parsing, ids[j].c_str()))
                                continue;
                            pidls[j] = pidl;
                            taken = true;
                            --remaining;
                            break;
                        }
                    }
                    if (!taken && pidl) CoTaskMemFree(pidl);
                    if (parsing) CoTaskMemFree(parsing);
                    if (child) child->Release();
                }
                penum->Release();
            }
        }
        now = GetTickCount();
        timing->resolveMs = now - mark;
        mark = now;
        _snprintf(extra, sizeof(extra) - 1,
                  "direct=%lu scanned=%lu unresolved=%lu",
                  directHits, scanned, (unsigned long)unresolved);
        extra[sizeof(extra) - 1] = 0;
        phase_mark(t0, "restore", "resolve", now, extra);

        /*
         * Per-item checks BEFORE any verb, so the bin never raises a dialog
         * and never recreates a parent: the $I record, the original name
         * already occupied, the same original named twice in this batch, and
         * a missing parent folder.
         */
        for (i = 0; i != count; ++i)
        {
            unsigned __int64 size = 0;
            FILETIME deleted;
            std::wstring parent;
            DWORD attributes;
            bool duplicate = false;
            /* No $R on disk means no longer in the bin, however the id
               resolved: the direct parse accepts a structurally valid dead
               $R path, and the $I record can outlive the $R.  Without this
               a second restore reports a bogus collision. */
            if (!pidls[i] || !path_exists_shell(ids[i].c_str()))
            {
                results[i].outcome = ZhappRestoreNotFound;
                results[i].status = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
                continue;
            }
            if (!read_bin_info(ids[i].c_str(), &originals[i], &size, &deleted))
            {
                results[i].outcome = ZhappRestoreFailed;
                results[i].status = E_FAIL;
                continue;
            }
            attributes = GetFileAttributesW(originals[i].c_str());
            for (j = 0; j != i; ++j)
                if (eligible[j] &&
                    !_wcsicmp(originals[j].c_str(), originals[i].c_str()))
                    duplicate = true;
            if (attributes != INVALID_FILE_ATTRIBUTES || duplicate)
            {
                results[i].outcome = ZhappRestoreCollision;
                results[i].status = HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
                continue;
            }
            if (!parent_dir(originals[i], &parent))
            {
                results[i].outcome = ZhappRestoreFailed;
                results[i].status = E_FAIL;
                continue;
            }
            attributes = GetFileAttributesW(parent.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES ||
                !(attributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                results[i].outcome = ZhappRestoreParentMissing;
                results[i].status = HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
                continue;
            }
            eligible[i] = 1;
            picked.push_back(pidls[i]);
            pickedIndex.push_back(i);
            pickedIds.push_back(ids[i]);
        }
        now = GetTickCount();
        timing->checksMs = now - mark;
        mark = now;
        _snprintf(extra, sizeof(extra) - 1, "eligible=%lu of %lu",
                  (unsigned long)picked.size(), (unsigned long)count);
        extra[sizeof(extra) - 1] = 0;
        phase_mark(t0, "restore", "precheck", now, extra);
        if (picked.empty()) break;

        verb = run_undelete(folder, picked, pickedIds, t0);
        now = GetTickCount();
        timing->verbMs = now - mark;
        mark = now;

        /* Per-item post-check: $R gone and the original exists. */
        for (j = 0; j != picked.size(); ++j)
        {
            size_t index = pickedIndex[j];
            bool rGone;
            bool origSeen;
            if (FAILED(verb))
            {
                results[index].outcome = ZhappRestoreFailed;
                results[index].status = verb;
                continue;
            }
            rGone = !path_exists_shell(ids[index].c_str());
            origSeen = path_exists_shell(originals[index].c_str());
            if (rGone && origSeen)
            {
                results[index].outcome = ZhappRestoreOk;
                results[index].status = S_OK;
                results[index].restoredPath = originals[index];
            }
            else
            {
                results[index].outcome = ZhappRestoreFailed;
                results[index].status = E_FAIL;
            }
        }
        now = GetTickCount();
        timing->verifyMs = now - mark;
        phase_mark(t0, "restore", "postcheck", now, 0);
    } while (0);
    for (i = 0; i != count; ++i)
        if (pidls[i]) CoTaskMemFree(pidls[i]);
    if (folder) folder->Release();
    if (bin) bin->Release();
    timing->workMs = GetTickCount() - t0;
}


static void empty_work(void *opaque)
{
    *(HRESULT *)opaque = SHEmptyRecycleBinW(NULL, NULL,
                                            SHERB_NOCONFIRMATION |
                                            SHERB_NOPROGRESSUI |
                                            SHERB_NOSOUND);
}

struct ExecuteWork
{
    const wchar_t *path;
    const wchar_t *verb;
    const wchar_t *parameters;
    const wchar_t *directory;
    int showCommand;
    ZhappExecuteResult *result;
};

static void trace_execute_failed(int code)
{
    char detail[96];
    _snprintf(detail, sizeof(detail) - 1, "execute failed code=%d (0x%08x)",
              code, (unsigned int)code);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("shell-launch-failed", detail);
}

/* "Open with…" routed the way Explorer routes it: through the file's own
 * context menu. ShellExecuteEx's "openas" verb no longer shows the dialog
 * on current Windows (it fails instead, typically naming no association),
 * and SEE_MASK_FLAG_NO_UI in the generic path would suppress shell UI in
 * any case — so the one verb whose whole purpose is a dialog goes through
 * IContextMenu::InvokeCommand, like verbs_work builds the menu above.
 * Runs on the shell STA thread like every other execute. A failure keeps
 * the raw HRESULT in shellError (the gateway forwards it shellCode-shaped;
 * the client decodes either form). */
static void execute_openas_work(const wchar_t *path, ZhappExecuteResult *result)
{
    LPITEMIDLIST pidl = NULL;
    IShellFolder *parent = NULL;
    LPCITEMIDLIST child = NULL;
    IContextMenu *menu = NULL;
    CMINVOKECOMMANDINFO info;
    HWND hwnd = ZhappShellOwnerWindow();
    HRESULT hr;

    result->pid = 0;
    result->havePid = false;
    hr = SHParseDisplayName(path, NULL, &pidl, 0, NULL);
    if (FAILED(hr))
    {
        result->outcome = ZhappExecuteFailed;
        result->shellError = (int)hr;
        trace_execute_failed(result->shellError);
        return;
    }
    hr = SHBindToParent(pidl, IID_PPV_ARGS(&parent), &child);
    if (SUCCEEDED(hr))
        hr = parent->GetUIObjectOf(hwnd, 1, &child, IID_IContextMenu, NULL,
                                   (void **)&menu);
    if (SUCCEEDED(hr))
    {
        ZeroMemory(&info, sizeof(info));
        info.cbSize = sizeof(info);
        info.hwnd = hwnd;
        info.lpVerb = "openas";
        info.nShow = SW_SHOWNORMAL;
        {
            ZhappForegroundAttach foregroundAttach(true);
            hr = menu->InvokeCommand((LPCMINVOKECOMMANDINFO)&info);
        }
    }
    if (menu) menu->Release();
    if (parent) parent->Release();
    CoTaskMemFree(pidl);
    if (FAILED(hr))
    {
        result->outcome = ZhappExecuteFailed;
        result->shellError = (int)hr;
        trace_execute_failed(result->shellError);
        return;
    }
    result->outcome = ZhappExecuteOk;
    result->shellError = 0;
}

static void execute_work(void *opaque)
{
    ExecuteWork *work = (ExecuteWork *)opaque;
    if (work->verb && _wcsicmp(work->verb, L"openas") == 0)
    {
        execute_openas_work(work->path, work->result);
        return;
    }
    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.hwnd = ZhappShellOwnerWindow();
    info.lpVerb = work->verb;
    info.lpFile = work->path;
    info.lpParameters = work->parameters;
    info.lpDirectory = work->directory;
    info.nShow = work->showCommand;
    ZhappExecuteResult *result = work->result;
    BOOL launched;
    {
        /* zhapp has no foreground rights of its own; borrow them and hand
           out the permission slip so the launched program can come to the
           front instead of opening behind the window the user clicked in. */
        ZhappForegroundAttach foregroundAttach(true);
        launched = ShellExecuteExW(&info);
    }
    if (!launched)
    {
        work->result->outcome = ZhappExecuteFailed;
        work->result->shellError = (int)GetLastError();
        trace_execute_failed(work->result->shellError);
        return;
    }
    work->result->outcome = ZhappExecuteOk;
    work->result->shellError = (int)(INT_PTR)info.hInstApp;
    if (info.hProcess)
    {
        work->result->pid = GetProcessId(info.hProcess);
        work->result->havePid = work->result->pid != 0;
        CloseHandle(info.hProcess);
    }
    TRACE_EVENT_DETAIL("shell-launch-pid", result->havePid ? "have-pid" : "no-pid");
}

struct RevealWork
{
    const wchar_t *path;
    ZhappExecuteResult *result;
};

static void reveal_work(void *opaque)
{
    RevealWork *work = (RevealWork *)opaque;
    ExecuteWork inner;
    wchar_t parameters[32780];
    _snwprintf(parameters, sizeof(parameters) / sizeof(parameters[0]) - 1,
               L"/select,\"%s\"", work->path);
    parameters[sizeof(parameters) / sizeof(parameters[0]) - 1] = 0;
    inner.path = L"explorer.exe";
    inner.verb = NULL;
    inner.parameters = parameters;
    inner.directory = NULL;
    inner.showCommand = SW_SHOWNORMAL;
    inner.result = work->result;
    execute_work(&inner);
}

struct VerbsWork
{
    const wchar_t *path;
    std::vector<ZhappVerb> *verbs;
    HRESULT status;
};

static void verbs_work(void *opaque)
{
    VerbsWork *work = (VerbsWork *)opaque;
    LPITEMIDLIST pidl = NULL;
    IShellFolder *parent = NULL;
    LPCITEMIDLIST child = NULL;
    IContextMenu *menu = NULL;
    HMENU popup = NULL;
    HRESULT hr;
    int count;
    int i;

    work->status = E_FAIL;
    hr = SHParseDisplayName(work->path, NULL, &pidl, 0, NULL);
    if (FAILED(hr))
    {
        work->status = hr;
        return;
    }
    hr = SHBindToParent(pidl, IID_PPV_ARGS(&parent), &child);
    if (FAILED(hr))
    {
        work->status = hr;
        CoTaskMemFree(pidl);
        return;
    }
    hr = parent->GetUIObjectOf(NULL, 1, &child, IID_IContextMenu, NULL,
                               (void **)&menu);
    if (FAILED(hr))
    {
        work->status = hr;
        parent->Release();
        CoTaskMemFree(pidl);
        return;
    }
    popup = CreatePopupMenu();
    if (!popup ||
        FAILED(menu->QueryContextMenu(popup, 0, 1, 0x7FFF, CMF_NORMAL)))
    {
        if (popup) DestroyMenu(popup);
        menu->Release();
        parent->Release();
        CoTaskMemFree(pidl);
        return;
    }
    count = GetMenuItemCount(popup);
    for (i = 0; i < count; ++i)
    {
        MENUITEMINFOW item;
        wchar_t verb[256];
        wchar_t label[512];
        ZhappVerb entry;
        ZeroMemory(&item, sizeof(item));
        ZeroMemory(verb, sizeof(verb));
        ZeroMemory(label, sizeof(label));
        item.cbSize = sizeof(item);
        item.fMask = MIIM_TYPE | MIIM_ID;
        if (!GetMenuItemInfoW(popup, (UINT)i, TRUE, &item) ||
            (item.fType & MFT_SEPARATOR))
            continue;
        if (SUCCEEDED(menu->GetCommandString((UINT_PTR)(item.wID - 1),
                                            GCS_VERBW, NULL, (LPSTR)verb,
                                            sizeof(verb) / sizeof(verb[0]))))
            verb[sizeof(verb) / sizeof(verb[0]) - 1] = 0;
        else
            verb[0] = 0;
        GetMenuStringW(popup, (UINT)i, label,
                       sizeof(label) / sizeof(label[0]), MF_BYPOSITION);
        if (!verb[0] && !label[0]) continue;
        entry.verb.assign(verb, wcslen(verb));
        entry.label.assign(label, wcslen(label));
        work->verbs->push_back(entry);
    }
    work->status = S_OK;
    DestroyMenu(popup);
    menu->Release();
    parent->Release();
    CoTaskMemFree(pidl);
}

} /* namespace */

bool ZhappShellInvoke(ZhappShellWorkFn fn, void *context, const char *op)
{
    WorkItem *item;
    bool queued = false;
    DWORD start;
    char detail[128];
    if (!fn || !queueLockInitialized || !workEvent) return false;
    item = (WorkItem *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                 sizeof(*item));
    if (!item) return false;
    item->done = CreateEventW(0, TRUE, FALSE, 0);
    if (!item->done)
    {
        HeapFree(GetProcessHeap(), 0, item);
        return false;
    }
    item->fn = fn;
    item->context = context;
    item->op = op ? op : "?";
    EnterCriticalSection(&queueLock);
    if (ensure_shell_thread())
    {
        item->next = 0;
        if (queueTail) queueTail->next = item;
        else queueHead = item;
        queueTail = item;
        queued = true;
    }
    LeaveCriticalSection(&queueLock);
    if (!queued)
    {
        CloseHandle(item->done);
        HeapFree(GetProcessHeap(), 0, item);
        return false;
    }
    TRACE_EVENT_DETAIL("shell-enter", item->op);
    SetEvent(workEvent);
    start = GetTickCount();
    WaitForSingleObject(item->done, INFINITE);
    _snprintf(detail, sizeof(detail) - 1, "%s %lums", item->op,
              (unsigned long)(GetTickCount() - start));
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("shell-done", detail);
    CloseHandle(item->done);
    HeapFree(GetProcessHeap(), 0, item);
    return true;
}

HWND ZhappShellOwnerWindow(void)
{
    HWND found = 0;
    EnumWindows(find_tabless_window, (LPARAM)&found);
    return found;
}

bool ZhappShellRecycleBatch(const std::vector<std::wstring> &paths,
                            std::vector<ZhappRecycleResult> *results,
                            ZhappRecycleTiming *timing)
{
    RecycleBatchWork work;
    ZhappRecycleTiming local;
    if (paths.empty() || !results) return false;
    work.paths = &paths;
    work.results = results;
    work.timing = timing ? timing : &local;
    return ZhappShellInvoke(recycle_on_fresh_thread, &work, "recycle");
}

bool ZhappShellListBin(std::vector<ZhappBinItem> *items)
{
    BinListWork work;
    if (!items) return false;
    work.items = items;
    work.ok = false;
    if (!ZhappShellInvoke(list_bin_work, &work, "bin")) return false;
    return work.ok;
}

bool ZhappShellRestoreBatch(const std::vector<std::wstring> &ids,
                            std::vector<ZhappRestoreResult> *results,
                            ZhappRestoreTiming *timing)
{
    RestoreBatchWork work;
    ZhappRestoreTiming local;
    if (ids.empty() || !results) return false;
    work.ids = &ids;
    work.results = results;
    work.timing = timing ? timing : &local;
    return ZhappShellInvoke(restore_batch_work, &work, "restore");
}

HRESULT ZhappShellEmptyBin(void)
{
    HRESULT result = E_FAIL;
    if (!ZhappShellInvoke(empty_work, &result, "empty")) return E_FAIL;
    return result;
}

bool ZhappShellExecute(const wchar_t *path, const wchar_t *verb,
                       const wchar_t *parameters, const wchar_t *directory,
                       int showCommand, ZhappExecuteResult *result)
{
    ExecuteWork work;
    if (!path || !path[0] || !result) return false;
    work.path = path;
    work.verb = verb && verb[0] ? verb : NULL;
    work.parameters = parameters && parameters[0] ? parameters : NULL;
    work.directory = directory && directory[0] ? directory : NULL;
    work.showCommand = showCommand;
    work.result = result;
    return ZhappShellInvoke(execute_work, &work, "execute");
}

bool ZhappShellReveal(const wchar_t *path, ZhappExecuteResult *result)
{
    RevealWork work;
    if (!path || !path[0] || !result) return false;
    work.path = path;
    work.result = result;
    return ZhappShellInvoke(reveal_work, &work, "reveal");
}

bool ZhappShellVerbs(const wchar_t *path, std::vector<ZhappVerb> *verbs,
                     HRESULT *status)
{
    VerbsWork work;
    HRESULT local = E_FAIL;
    if (!path || !path[0] || !verbs) return false;
    if (!status) status = &local;
    work.path = path;
    work.verbs = verbs;
    work.status = E_FAIL;
    if (!ZhappShellInvoke(verbs_work, &work, "verbs")) return false;
    *status = work.status;
    return SUCCEEDED(work.status);
}

#endif /* ZHAPP_FILE_MANAGER */
