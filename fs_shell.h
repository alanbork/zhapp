#ifndef ZHAPP_FS_SHELL_H
#define ZHAPP_FS_SHELL_H

#include <windows.h>

#include "compat_stl.h"

#ifdef ZHAPP_FILE_MANAGER

/*
 * Shell-UI worker thread (file-manager builds only).  Properties and other
 * shell dialogs are modeless and die when their thread exits, and the
 * gateway's request threads have no message loop, so all shell and COM
 * work runs on one long-lived STA thread with a message pump.
 *
 * ZhappShellInvoke runs fn(context) on that thread and blocks the caller
 * until it finishes.  The thread is created on first use and lives for the
 * process; concurrent callers queue FIFO.  Returns false only when the
 * work could not be queued.  op names the work for the trace log.
 *
 * ZhappShellOwnerWindow returns a best-effort dialog owner: a tabless
 * top-level window when one exists, else NULL (ownerless is acceptable).
 */
typedef void (*ZhappShellWorkFn)(void *context);

bool ZhappShellInvoke(ZhappShellWorkFn fn, void *context, const char *op);
HWND ZhappShellOwnerWindow(void);

/*
 * Recycle Bin operations.  Each runs on the shell thread and blocks the
 * caller.  A bin item id is the item's path under $Recycle.Bin; ids last
 * for the session (until the item leaves the bin) and are opaque to the
 * client beyond that.
 */
struct ZhappBinItem
{
    std::wstring id;
    std::wstring name;
    std::wstring original;
    bool haveOriginal;
    unsigned __int64 size;
    unsigned __int64 mtimeMs;
    unsigned __int64 deletedMs;
    bool haveDeleted;
    bool isDirectory;

    ZhappBinItem() : haveOriginal(false), size(0), mtimeMs(0),
                     deletedMs(0), haveDeleted(false), isDirectory(false) {}
};

enum ZhappRecycleOutcome
{
    ZhappRecycleOk,
    ZhappRecycleFailed,
    ZhappRecycleCancelled,
    /* Gone, but the shell never confirmed it reached the bin: it may have
       been permanently deleted (a settings race the pre-check missed). */
    ZhappRecycleNotConfirmed
};

struct ZhappRecycleResult
{
    ZhappRecycleOutcome outcome;
    HRESULT status;
    std::wstring binId;

    ZhappRecycleResult() : outcome(ZhappRecycleFailed), status(E_FAIL) {}
};

enum ZhappRestoreOutcome
{
    ZhappRestoreOk,
    ZhappRestoreNotFound,
    ZhappRestoreCollision,
    ZhappRestoreParentMissing,
    ZhappRestoreFailed
};

struct ZhappRestoreResult
{
    ZhappRestoreOutcome outcome;
    HRESULT status;
    std::wstring restoredPath;

    ZhappRestoreResult() : outcome(ZhappRestoreFailed), status(E_FAIL) {}
};

/* Shell-side timing of one recycle batch, in ms (GetTickCount resolution).
   workMs is the whole work function on the shell thread; performMs is the
   single PerformOperations call inside it.  The gateway subtracts workMs
   from its own wall time to get the wait for the shell thread. */
struct ZhappRecycleTiming
{
    DWORD workMs;
    DWORD performMs;

    ZhappRecycleTiming() : workMs(0), performMs(0) {}
};

/* Shell-side timing of one restore batch, in ms (GetTickCount resolution),
   one field per phase of the work function.  workMs is the whole function;
   the gateway subtracts it from its own wall time to get the wait for the
   shell thread. */
struct ZhappRestoreTiming
{
    DWORD bindMs;
    DWORD resolveMs;
    DWORD checksMs;
    DWORD verbMs;
    DWORD verifyMs;
    DWORD workMs;

    ZhappRestoreTiming() : bindMs(0), resolveMs(0), checksMs(0), verbMs(0),
                           verifyMs(0), workMs(0) {}
};

/*
 * Recycles every path with ONE IFileOperation (one DeleteItem per item, one
 * PerformOperations).  Paths are plain-form (no \\?\ prefix).  On a true
 * return *results holds exactly one entry per path, in order.  A false
 * return means the work could not be queued or paths is empty.
 */
bool ZhappShellRecycleBatch(const std::vector<std::wstring> &paths,
                            std::vector<ZhappRecycleResult> *results,
                            ZhappRecycleTiming *timing);
bool ZhappShellListBin(std::vector<ZhappBinItem> *items);
/*
 * Restores every bin id (plain-form $R paths) with ONE undelete verb call.
 * On a true return *results holds exactly one entry per id, in order.  A
 * false return means the work could not be queued or ids is empty.
 */
bool ZhappShellRestoreBatch(const std::vector<std::wstring> &ids,
                            std::vector<ZhappRestoreResult> *results,
                            ZhappRestoreTiming *timing);
HRESULT ZhappShellEmptyBin(void);

/*
 * Shell launch and verbs.  Each runs on the shell thread and blocks the
 * caller.  A NULL verb means the default verb (what a double-click does);
 * launched programs run as themselves, outside any client sandbox.
 */
struct ZhappVerb
{
    std::wstring verb;
    std::wstring label;
};

enum ZhappExecuteOutcome
{
    ZhappExecuteOk,
    ZhappExecuteFailed
};

struct ZhappExecuteResult
{
    ZhappExecuteOutcome outcome;
    /* SE_ERR_* code when Failed; informational otherwise. */
    int shellError;
    DWORD pid;
    bool havePid;

    ZhappExecuteResult() : outcome(ZhappExecuteFailed), shellError(0),
                           pid(0), havePid(false) {}
};

bool ZhappShellExecute(const wchar_t *path, const wchar_t *verb,
                       const wchar_t *parameters, const wchar_t *directory,
                       int showCommand, ZhappExecuteResult *result);
bool ZhappShellReveal(const wchar_t *path, ZhappExecuteResult *result);
bool ZhappShellVerbs(const wchar_t *path, std::vector<ZhappVerb> *verbs,
                     HRESULT *status);

#endif /* ZHAPP_FILE_MANAGER */

#endif /* ZHAPP_FS_SHELL_H */
