#ifndef ZHAPP_FOREGROUND_ATTACH_H
#define ZHAPP_FOREGROUND_ATTACH_H

#include <windows.h>
#include <stdio.h>

#include "debug_log.h"

#ifndef ASFW_ANY
#define ASFW_ANY ((DWORD)-1)
#endif

/*
 * Foreground borrowing for background threads.  zhapp is a headless server
 * and owns no foreground rights of its own, so UI it shows (native pickers,
 * the permission prompt) and programs it launches would otherwise open
 * behind whatever the user was just working in.  Constructing this object
 * attaches the calling thread's input state to the current foreground
 * window's thread, which makes the caller qualify for foreground rights
 * (the AutoHotkey technique); destruction detaches again.  Scope it tightly
 * around the call that needs it: while attached, the two threads share an
 * input queue, so a stall here can stall the foreground app's input.
 *
 * allowAnyProcess additionally calls AllowSetForegroundWindow(ASFW_ANY)
 * while holding the rights.  That is the permission slip for programs we
 * launch: the process that ends up creating the window (not necessarily
 * the one we started, and often not knowable) may then take the foreground.
 * Windows revokes it on the next user input.  Native dialogs that only
 * raise their own windows leave it off.
 */
class ZhappForegroundAttach
{
public:
    explicit ZhappForegroundAttach(bool allowAnyProcess = false)
        : currentThread_(GetCurrentThreadId()), foregroundThread_(0),
          attached_(false)
    {
        HWND foreground = GetForegroundWindow();
        foregroundThread_ = foreground ?
            GetWindowThreadProcessId(foreground, 0) : 0;
        attached_ = foregroundThread_ && foregroundThread_ != currentThread_ &&
                    AttachThreadInput(currentThread_, foregroundThread_, TRUE) != FALSE;
        if (allowAnyProcess)
        {
            char detail[160];
            /* Inject a key-up for an unassigned virtual key (0xE8) that is
               not down.  It does nothing visible, but Windows counts the
               injecting process as having just supplied input, which is
               what AllowSetForegroundWindow requires of its caller (an
               attach alone was refused with error 5). */
            INPUT input;
            ZeroMemory(&input, sizeof(input));
            input.type = INPUT_KEYBOARD;
            input.ki.wVk = 0xE8;
            input.ki.dwFlags = KEYEVENTF_KEYUP;
            UINT injected = SendInput(1, &input, sizeof(INPUT));
            DWORD injectError = injected ? 0 : GetLastError();
            BOOL granted = AllowSetForegroundWindow(ASFW_ANY);
            DWORD error = granted ? 0 : GetLastError();
            _snprintf(detail, sizeof(detail) - 1,
                      "foreground-thread=%lu attached=%d injected=%u injectError=%lu granted=%d error=%lu",
                      (unsigned long)foregroundThread_, attached_ ? 1 : 0,
                      injected, (unsigned long)injectError,
                      granted ? 1 : 0, (unsigned long)error);
            detail[sizeof(detail) - 1] = 0;
            TRACE_EVENT_DETAIL("foreground-grant", detail);
        }
    }

    ~ZhappForegroundAttach()
    {
        if (attached_)
            AttachThreadInput(currentThread_, foregroundThread_, FALSE);
    }

private:
    ZhappForegroundAttach(const ZhappForegroundAttach &);
    ZhappForegroundAttach &operator=(const ZhappForegroundAttach &);

    DWORD currentThread_;
    DWORD foregroundThread_;
    bool attached_;
};

#endif /* ZHAPP_FOREGROUND_ATTACH_H */
