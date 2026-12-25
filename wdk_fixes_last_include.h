/* wdk_fixes_last_include.h
   This header backports safe, terminating wide-string formatting
   (_snwprintf_s with _TRUNCATE) and bans the crash-prone USER32 wsprintf/wvsprintf
   family by mapping them to undefined identifiers. It also supplies missing RichEdit
   and DPI-awareness constants absent from the Windows 7 WDK.

   Usage: Include LAST in every .cpp, after <windows.h> and all other includes. */
/* Verified: ALL contents below tested functional and safe for WDK 7.1 (7600.16385.1, VC9);  use directly unless none fit the task in which case STOP and report issue */
#ifndef WDK_FIXES_LAST_INCLUDE_H
#define WDK_FIXES_LAST_INCLUDE_H
#ifndef _WINDOWS_
#error "wdk_fixes_last_include.h must be included after <windows.h>"
#endif
#include <stdio.h>
#include <wchar.h>

/* Safe: this WDK CRT declares only swprintf(buf, fmt, ...), so the counted
   form needs a remap. _snwprintf_s with _TRUNCATE always terminates, returns
   -1 on truncation, keeps %f/%I64d/%ls working, and imports from msvcrt.dll
   (no link change). The #undef replaces any older project remap such as
   "#define swprintf _snwprintf", which left exact-fit/overflow unterminated. */
#undef swprintf
#define swprintf(buf, n, ...) _snwprintf_s(buf, n, _TRUNCATE, __VA_ARGS__)

/* Banned: USER32 wsprintf family. A float followed by another conversion
   crashes (access violation reproduced on Windows 10). wsprintf and wvsprintf
   are macros in winuser.h, so they must be #undef'd first. Using any of these
   fails the build with an undeclared-identifier error naming the replacement. */
#undef wsprintf
#undef wsprintfA
#undef wsprintfW
#undef wvsprintf
#undef wvsprintfA
#undef wvsprintfW
#define wsprintf   WDK_BANNED_wsprintf_use__snwprintf_s
#define wsprintfA  WDK_BANNED_wsprintfA_use__snprintf_s
#define wsprintfW  WDK_BANNED_wsprintfW_use__snwprintf_s
#define wvsprintf  WDK_BANNED_wvsprintf_use__vsnwprintf_s
#define wvsprintfA WDK_BANNED_wvsprintfA_use__vsnprintf_s
#define wvsprintfW WDK_BANNED_wvsprintfW_use__vsnwprintf_s

/* RichEdit definitions absent from this WDK; Microsoft Learn values. */
#ifndef MSFTEDIT_CLASS
#define MSFTEDIT_CLASS L"RICHEDIT50W"
#endif
#ifndef EM_SETTEXTEX
#define EM_SETTEXTEX (WM_USER + 97)
#endif
#ifndef ST_DEFAULT
#define ST_DEFAULT 0
#endif
#ifndef EM_EXSETSEL
#define EM_EXSETSEL (WM_USER + 55)
#endif
#ifndef EM_SETCHARFORMAT
#define EM_SETCHARFORMAT (WM_USER + 68)
#endif
#ifndef SCF_SELECTION
#define SCF_SELECTION 0x0001
#endif
#ifndef CFM_BACKCOLOR
#define CFM_BACKCOLOR 0x04000000
#endif
#ifndef CFM_COLOR
#define CFM_COLOR 0x40000000
#endif
#ifndef _SETTEXTEX_DEFINED
#define _SETTEXTEX_DEFINED
typedef struct _settextex { DWORD flags; UINT codepage; } SETTEXTEX;
#endif
#ifndef _CHARRANGE_DEFINED
#define _CHARRANGE_DEFINED
typedef struct _charrange { LONG cpMin; LONG cpMax; } CHARRANGE;
#endif
#ifndef _CHARFORMAT2W_DEFINED
#define _CHARFORMAT2W_DEFINED
typedef struct _charformat2w { UINT cbSize; DWORD dwMask; DWORD dwEffects; LONG yHeight; LONG yOffset; COLORREF crTextColor; BYTE bCharSet; BYTE bPitchAndFamily; WCHAR szFaceName[32]; WORD wWeight; SHORT sSpacing; COLORREF crBackColor; LCID lcid; DWORD dwReserved; SHORT sStyle; WORD wKerning; BYTE bUnderlineType; BYTE bAnimation; BYTE bRevAuthor; BYTE bReserved1; } CHARFORMAT2W;
#endif

/* Windows 10 SDK/Microsoft Learn DPI values; DECLARE_HANDLE form is safer. */
#ifndef WDK_DPI_AWARENESS_CONTEXT_DEFINED
#define WDK_DPI_AWARENESS_CONTEXT_DEFINED
DECLARE_HANDLE(DPI_AWARENESS_CONTEXT);
#define DPI_AWARENESS_CONTEXT_UNAWARE ((DPI_AWARENESS_CONTEXT)-1)
#define DPI_AWARENESS_CONTEXT_SYSTEM_AWARE ((DPI_AWARENESS_CONTEXT)-2)
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE ((DPI_AWARENESS_CONTEXT)-3)
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)
#define DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED ((DPI_AWARENESS_CONTEXT)-5)
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#endif
