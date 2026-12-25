#define _WIN32_WINNT 0x0601

#include "fs_gateway.h"
#include "fs_shell.h"
#include "debug_log.h"

#include <windows.h>
#include <wincrypt.h>
#include <shellapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <knownfolders.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat_stl.h"
#include "wdk_fixes_last_include.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

/* Temporary stack-headroom probe for the native-open chain measurement pass.
   Reads NT_TIB via NtCurrentTeb() (already exposed by windows.h) instead of
   the Win8+ GetCurrentThreadStackLimits so the pass runs on the Win7 target.
   DELETE after the measurement pass. */
static void trace_stack(const char *tag)
{
    char detail[128];
    PNT_TIB tib = (PNT_TIB)NtCurrentTeb();
    /* StackBase - StackLimit is the committed extent.  Windows lowers
       StackLimit as deeper pages are touched, so this is the monotonic
       high-water mark of stack actually used by this thread -- the number
       that must stay under the stack reserve. */
    unsigned __int64 committed =
        (unsigned __int64)((char *)tib->StackBase - (char *)tib->StackLimit);
    _snprintf(detail, sizeof(detail) - 1,
              "%s committed=%I64u", tag, committed);
    detail[sizeof(detail) - 1] = 0;
    ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, "stack", detail);
}

namespace
{

static const char *API_PREFIX = "/__zhapp/fs/v1/";
static const char *CLIPBOARD_TEXT_PATH = "/__zhapp/clipboard/v1/text";
static const unsigned long MAX_HEADER_BYTES = 32768;
static const unsigned long MAX_JSON_BYTES = 262144;
static const unsigned long MAX_DEFAULT_READ = 64UL * 1024UL * 1024UL;
static const unsigned long MAX_DEFAULT_WRITE = 64UL * 1024UL * 1024UL;
static const unsigned long MAX_DEFAULT_LIST = 8UL * 1024UL * 1024UL;
static const unsigned long MAX_STATS_PATHS = 1024UL;
static const unsigned long MAX_RECYCLE_PATHS = 256UL;
static const unsigned long MAX_RESTORE_PATHS = 256UL;
static const unsigned long MAX_DIALOG_FILTER_BYTES = 16384UL;
static const unsigned long MAX_DIALOG_FILTER_PAIRS = 64UL;
static const unsigned long MAX_DEFAULT_CONCURRENT = 16UL;
static const unsigned long DEFAULT_TIMEOUT = 30000UL;
static const unsigned __int64 FILETIME_EPOCH =
    ((unsigned __int64)116444736000000000ULL);
static const unsigned long MAX_MANIFEST_BYTES = 16UL * 1024UL * 1024UL;
static const unsigned long MAX_PERMISSION_FILE_BYTES = 1024UL * 1024UL;
static const unsigned long MAX_STORAGE_BYTES = 1024UL * 1024UL;
static const char PERMISSION_FILE_MAGIC[] = "ZHAPP-FS-PERMISSION-1";

struct Request
{
    char method[8];
    char target[2048];
    char authorization[512];
    char range[256];
    char pathHeader[65536];
    char dialogDirectory[65536];
    char dialogName[4096];
    char dialogFilter[32768];
    char writeMode[32];
    unsigned __int64 mtimeMs;
    bool hasMtime;
    unsigned __int64 contentLength;
    bool hasContentLength;
    bool chunked;
    size_t bodyOffset;
    size_t headerLength;
};

struct ParsedJson
{
    std::string path;
    std::string source;
    std::string destination;
    std::string directory;
    std::string name;
    std::string filter;
    std::string glob;
    std::string id;
    std::string verb;
    std::string parameters;
    std::string commandLine;
    std::string show;
    unsigned __int64 offset;
    unsigned __int64 length;
    bool hasOffset;
    bool hasLength;
    bool recursive;
    bool includeDirectories;
    bool includeReparsePoints;
    bool overwrite;
    bool wait;
    std::vector<std::string> paths;
    std::vector<std::string> envKeys;
    std::vector<std::string> envValues;

    ParsedJson() : offset(0), length(0), hasOffset(false), hasLength(false),
                   recursive(false), includeDirectories(false),
                   includeReparsePoints(false), overwrite(false),
                   wait(false) {}
};

struct WorkerContext
{
    ZhappFsGateway::State *state;
    SOCKET socket;
};

struct PermissionRecord
{
    unsigned long access;
    unsigned long scope;
    std::wstring folder;

    PermissionRecord() : access(0), scope(0) {}
};

static bool ascii_equal_ci(const char *a, const char *b)
{
    while (*a && *b)
    {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == 0 && *b == 0;
}

static bool ascii_starts_ci(const char *value, const char *prefix)
{
    while (*prefix)
    {
        char a = *value++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

static bool send_all(SOCKET socket, const char *data, size_t size)
{
    while (size)
    {
        int part = (int)(size > 32768 ? 32768 : size);
        int sent = send(socket, data, part, 0);
        if (sent == SOCKET_ERROR || sent <= 0) return false;
        data += sent;
        size -= (size_t)sent;
    }
    return true;
}

static void append_format(std::string *out, const char *format,
                          unsigned __int64 value)
{
    char buffer[64];
    _snprintf(buffer, sizeof(buffer) - 1, format, value);
    buffer[sizeof(buffer) - 1] = 0;
    out->append(buffer);
}

static int hex_value(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static const char BASE64URL[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static void base64url_encode(const unsigned char *data, size_t length,
                             std::string *out)
{
    size_t i;
    out->clear();
    for (i = 0; i + 2 < length; i += 3)
    {
        out->push_back(BASE64URL[data[i] >> 2]);
        out->push_back(BASE64URL[((data[i] & 3) << 4) | (data[i + 1] >> 4)]);
        out->push_back(BASE64URL[((data[i + 1] & 15) << 2) | (data[i + 2] >> 6)]);
        out->push_back(BASE64URL[data[i + 2] & 63]);
    }
    if (i < length)
    {
        out->push_back(BASE64URL[data[i] >> 2]);
        if (i + 1 == length)
            out->push_back(BASE64URL[(data[i] & 3) << 4]);
        else
        {
            out->push_back(BASE64URL[((data[i] & 3) << 4) | (data[i + 1] >> 4)]);
            out->push_back(BASE64URL[(data[i + 1] & 15) << 2]);
        }
    }
}

static int base64_value(char ch)
{
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '-') return 62;
    if (ch == '_') return 63;
    return -1;
}

static bool base64url_decode(const char *text, size_t length,
                             std::string *out, size_t maxLength)
{
    size_t i = 0;
    out->clear();
    if (!length || (length & 3) == 1) return false;
    while (i + 4 <= length)
    {
        int a = base64_value(text[i++]);
        int b = base64_value(text[i++]);
        int c = base64_value(text[i++]);
        int d = base64_value(text[i++]);
        if (a < 0 || b < 0 || c < 0 || d < 0) return false;
        if (out->size() + 3 > maxLength) return false;
        out->push_back((char)((a << 2) | (b >> 4)));
        out->push_back((char)((b << 4) | (c >> 2)));
        out->push_back((char)((c << 6) | d));
    }
    if (i < length)
    {
        int a = base64_value(text[i++]);
        int b = base64_value(text[i++]);
        if (a < 0 || b < 0) return false;
        if (i == length)
        {
            if (out->size() + 1 > maxLength) return false;
            out->push_back((char)((a << 2) | (b >> 4)));
        }
        else
        {
            int c = base64_value(text[i++]);
            if (c < 0 || i != length || out->size() + 2 > maxLength)
                return false;
            out->push_back((char)((a << 2) | (b >> 4)));
            out->push_back((char)((b << 4) | (c >> 2)));
            if ((c & 3) != 0) return false;
        }
    }
    return true;
}

static bool valid_resume_token(const char *token)
{
    std::string decoded;
    std::string encoded;
    size_t length;
    size_t i;

    if (!token) return false;
    length = strlen(token);
    /* Tokens generated by Prepare are the unpadded base64url form of
       CryptGenRandom's 16 bytes.  Require that exact canonical form so a
       malformed command line cannot silently create a different token. */
    if (length != 22) return false;
    for (i = 0; i < length; ++i)
        if (base64_value(token[i]) < 0) return false;
    if (!base64url_decode(token, length, &decoded, 16) || decoded.size() != 16)
        return false;
    base64url_encode((const unsigned char *)decoded.data(), decoded.size(),
                     &encoded);
    return encoded == token;
}

static bool constant_time_equal(const char *a, const char *b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t i;
    unsigned int different = (unsigned int)(la ^ lb);
    size_t length = la > lb ? la : lb;
    for (i = 0; i < length; ++i)
    {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        different |= (unsigned int)(ca ^ cb);
    }
    return different == 0;
}

static bool utf8_to_wide(const std::string &text, std::wstring *out)
{
    int count;
    if (text.empty() || text.size() > 32767) return false;
    count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                (int)text.size(), 0, 0);
    if (count <= 0) return false;
    out->assign((size_t)count, L'\0');
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               (int)text.size(), &(*out)[0], count) == count;
}

static bool valid_dialog_filter(const std::string &filter)
{
    size_t start = 0;
    size_t fields = 0;
    size_t i;
    if (filter.empty()) return true;
    if (filter.size() > MAX_DIALOG_FILTER_BYTES) return false;
    for (i = 0; i <= filter.size(); ++i)
    {
        if (i == filter.size() || filter[i] == '\0')
        {
            std::string part;
            std::wstring wide;
            size_t j;
            if (i == start || ++fields > MAX_DIALOG_FILTER_PAIRS * 2)
                return false;
            part.assign(filter.data() + start, i - start);
            if (!utf8_to_wide(part, &wide)) return false;
            for (j = start; j != i; ++j)
            {
                unsigned char ch = (unsigned char)filter[j];
                if (ch < 0x20 || ch == 0x7f) return false;
            }
            start = i + 1;
        }
    }
    return fields >= 2 && !(fields & 1);
}

static bool wide_to_utf8(const wchar_t *text, size_t length, std::string *out)
{
    int count;
    if (length > 32767) return false;
    count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text,
                                (int)length, 0, 0, 0, 0);
    if (count <= 0) return false;
    out->assign((size_t)count, '\0');
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text,
                               (int)length, &(*out)[0], count, 0, 0) == count;
}

/*
 * Unbounded heap-backed UTF-8/UTF-16 converters for clipboard text.  The
 * capped utf8_to_wide/wide_to_utf8 pair stays the path validator (Windows
 * paths top out near 32K wide chars).  Clipboard text has no such bound, so
 * these process the input in 32767-unit chunks, appending into the
 * heap-backed compat_stl string.  Chunk edges split only on UTF-8
 * continuation bytes (10xxxxxx) on encode and never inside a UTF-16
 * surrogate pair on decode; strict MB_ERR_INVALID_CHARS /
 * WC_ERR_INVALID_CHARS behavior is preserved so malformed input still fails.
 */
static bool utf8_to_wide_large(const std::string &text, std::wstring *out)
{
    static const size_t CHUNK = 32767;
    size_t offset = 0;
    size_t length = text.size();
    out->assign(L"", 0);
    if (!length) return true;
    while (offset < length)
    {
        size_t piece = length - offset > CHUNK ? CHUNK : length - offset;
        size_t back = 0;
        int count;
        size_t i;
        std::wstring chunk;
        /* Count the trailing run of UTF-8 continuation bytes (10xxxxxx). */
        while (back < piece &&
               (((unsigned char)text[offset + piece - 1 - back]) & 0xc0) == 0x80)
            ++back;
        if (back == piece) return false; /* all continuation bytes: malformed */
        if (back)
        {
            /* Lead byte of the final sequence determines its expected length. */
            unsigned char lead = (unsigned char)text[offset + piece - 1 - back];
            size_t expected;
            if (lead < 0x80) expected = 1;
            else if (lead >= 0xc2 && lead <= 0xdf) expected = 2;
            else if (lead >= 0xe0 && lead <= 0xef) expected = 3;
            else if (lead >= 0xf0 && lead <= 0xf4) expected = 4;
            else return false; /* overlong lead, surrogate half, or >U+10FFFF */
            if (back + 1 > expected) return false; /* stray continuations */
            /* A complete trailing sequence stays; a truncated one defers to
               the next chunk so the converter never sees a split sequence. */
            if (back + 1 < expected) piece -= back + 1;
        }
        else if (offset + piece < length)
        {
            /* Piece ends on a lead byte with no continuations yet: the
               sequence must continue in the next chunk, so defer the lead
               rather than converting a split sequence. */
            unsigned char last =
                (unsigned char)text[offset + piece - 1];
            if ((last >= 0xc2 && last <= 0xdf) ||
                (last >= 0xe0 && last <= 0xef) ||
                (last >= 0xf0 && last <= 0xf4))
                --piece;
            else if (last >= 0x80)
                return false; /* overlong lead or >U+10FFFF */
        }
        if (!piece) return false;
        count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                    text.data() + offset, (int)piece, 0, 0);
        if (count <= 0) return false;
        chunk.assign((size_t)count, L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                text.data() + offset, (int)piece,
                                &chunk[0], count) != count) return false;
        /* push_back preserves previously converted chunks: assign would wipe. */
        for (i = 0; i < (size_t)count; ++i) out->push_back(chunk[i]);
        offset += piece;
    }
    return true;
}

static bool wide_to_utf8_large(const wchar_t *text, size_t length,
                               std::string *out)
{
    static const size_t CHUNK = 32767;
    size_t offset = 0;
    out->assign("", 0);
    if (!length) return true;
    if (!text) return false;
    while (offset < length)
    {
        size_t piece = length - offset > CHUNK ? CHUNK : length - offset;
        int count;
        size_t i;
        std::string chunk;
        /* A chunk ending in a lone high surrogate is malformed on its own
           under strict WC_ERR_INVALID_CHARS, so defer it to the next chunk.
           Low-surrogate handling is symmetric on decode. */
        if (piece > 1 && offset + piece < length &&
            text[offset + piece - 1] >= 0xd800 &&
            text[offset + piece - 1] <= 0xdbff &&
            text[offset + piece] >= 0xdc00 &&
            text[offset + piece] <= 0xdfff)
            --piece;
        if (!piece) return false;
        count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                    text + offset, (int)piece, 0, 0, 0, 0);
        if (count <= 0) return false;
        chunk.assign((size_t)count, '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                text + offset, (int)piece,
                                &chunk[0], count, 0, 0) != count) return false;
        /* push_back preserves previously converted chunks: assign would wipe. */
        for (i = 0; i < (size_t)count; ++i) out->push_back(chunk[i]);
        offset += piece;
    }
    return true;
}

static bool valid_path_text(const std::string &text)
{
    size_t i;
    if (text.empty()) return false;
    for (i = 0; i < text.size(); ++i)
    {
        unsigned char ch = (unsigned char)text[i];
        if (ch == 0 || ch < 0x20 || ch == 0x7f) return false;
    }
    return true;
}

/*
 * The ONE shared path normalization. Every route funnels client paths
 * through absolute_path below (itself a thin UTF-8 entry over to_long_path);
 * wide-char internals with already-absolute paths call to_long_path
 * directly. There are no other copies of this cleanup.
 *
 * Accepted input is an absolute drive path (C:\...), UNC path
 * (\\server\share\...), or already-extended path (\\?\...), with either
 * slash kind. Relative paths, drive-relative paths (C:foo), and device
 * paths (\\.\...) are rejected. Dots resolve lexically (. vanishes, ..
 * pops clamped at the root, like Win32), and per-component trailing
 * dots/spaces strip like Win32 normalization, so C:\name. keeps meaning
 * C:\name. Output is always \\?\ form (\\?\UNC\ for UNC) so filesystem
 * APIs accept paths past 260 characters; the prefix also disables Win32
 * parsing, which is why all cleanup happens here, once. Lexical (no
 * GetFullPathNameW) on purpose: GetFullPathNameW fails past MAX_PATH on
 * unprefixed input, which is exactly the input long paths need.
 */
static bool to_long_path(const std::wstring &absolute, std::wstring *out)
{
    std::wstring work;
    std::wstring root;
    std::vector<std::wstring> parts;
    size_t i;
    size_t tail;
    size_t length;
    size_t before;

    if (!out || absolute.empty() ||
        absolute.size() != wcslen(absolute.c_str()))
        return false;
    /* Forward slashes become backslashes before any shape detection. */
    work = absolute;
    for (i = 0; i < work.size(); ++i)
        if (work[i] == L'/') work[i] = L'\\';
    tail = std::wstring::npos;
    if (work.size() >= 4 && work[0] == L'\\' && work[1] == L'\\' &&
        work[2] == L'?' && work[3] == L'\\')
    {
        /* Already extended: \\?\X:\... or \\?\UNC\server\share\... */
        if (work.size() >= 8 && (work[4] == L'U' || work[4] == L'u') &&
            (work[5] == L'N' || work[5] == L'n') &&
            (work[6] == L'C' || work[6] == L'c') && work[7] == L'\\')
        {
            size_t serverEnd = 8;
            size_t shareEnd;
            while (serverEnd < work.size() && work[serverEnd] != L'\\')
                ++serverEnd;
            if (serverEnd >= work.size() || serverEnd == 8) return false;
            shareEnd = serverEnd + 1;
            while (shareEnd < work.size() && work[shareEnd] != L'\\')
                ++shareEnd;
            if (shareEnd == serverEnd + 1) return false;
            root.assign(work.c_str(), shareEnd);
            tail = shareEnd < work.size() ? shareEnd + 1 : work.size();
        }
        else if (work.size() >= 7 &&
                 ((work[4] >= L'A' && work[4] <= L'Z') ||
                  (work[4] >= L'a' && work[4] <= L'z')) &&
                 work[5] == L':' && work[6] == L'\\')
        {
            root.assign(work.c_str(), 7);
            tail = 7;
        }
        else
            return false;
    }
    else if (work.size() >= 3 &&
             ((work[0] >= L'A' && work[0] <= L'Z') ||
              (work[0] >= L'a' && work[0] <= L'z')) &&
             work[1] == L':' && work[2] == L'\\')
    {
        root.assign(L"\\\\?\\", 4);
        for (i = 0; i < 3; ++i) root.push_back(work[i]);
        tail = 3;
    }
    else if (work.size() >= 2 && work[0] == L'\\' && work[1] == L'\\')
    {
        size_t serverEnd = 2;
        size_t shareEnd;
        if (work.size() >= 4 && work[2] == L'.' && work[3] == L'\\')
            return false; /* device paths (\\.\...) are never accepted */
        while (serverEnd < work.size() && work[serverEnd] != L'\\')
            ++serverEnd;
        if (serverEnd >= work.size() || serverEnd == 2) return false;
        shareEnd = serverEnd + 1;
        while (shareEnd < work.size() && work[shareEnd] != L'\\')
            ++shareEnd;
        if (shareEnd == serverEnd + 1) return false;
        root.assign(L"\\\\?\\UNC\\", 8);
        for (i = 2; i < shareEnd; ++i) root.push_back(work[i]);
        tail = shareEnd < work.size() ? shareEnd + 1 : work.size();
    }
    else
        return false;
    i = tail;
    while (i < work.size())
    {
        size_t end = i;
        std::wstring part;
        while (end < work.size() && work[end] != L'\\') ++end;
        if (end > i)
        {
            part.assign(work.c_str() + i, end - i);
            if (part.size() == 1 && part[0] == L'.')
            {
            }
            else if (part.size() == 2 && part[0] == L'.' && part[1] == L'.')
            {
                if (!parts.empty()) parts.pop_back();
            }
            else
            {
                size_t kept = part.size();
                while (kept > 0 && (part[kept - 1] == L'.' ||
                                    part[kept - 1] == L' '))
                    --kept;
                if (!kept) return false;
                part.assign(part.c_str(), kept);
                if ((part.size() == 1 && part[0] == L'.') ||
                    (part.size() == 2 && part[0] == L'.' && part[1] == L'.'))
                    return false; /* .. smuggled past the walk: fail closed */
                before = parts.size();
                parts.push_back(part);
                if (parts.size() != before + 1) return false;
            }
        }
        i = end < work.size() ? end + 1 : work.size();
    }
    length = root.size();
    for (i = 0; i < parts.size(); ++i)
        length += parts[i].size() + 1;
    if (length > 32767) return false;
    out->assign(root.c_str(), root.size());
    for (i = 0; i < parts.size(); ++i)
    {
        if (out->empty() || out->at(out->size() - 1) != L'\\')
            out->push_back(L'\\');
        out->append(parts[i].c_str());
    }
    return !out->empty();
}

/* Strips the \\?\ / \\?\UNC\ prefix for display, API records, and the few
   APIs that predate long paths (shell, volume identity). Anything else
   passes through unchanged. */
static void strip_long_prefix(const std::wstring &path, std::wstring *out)
{
    /* Built in a local so in-place stripping is safe. */
    std::wstring plain;
    if (path.size() >= 8 && !wcsncmp(path.c_str(), L"\\\\?\\UNC\\", 8))
    {
        plain.assign(L"\\\\", 2);
        plain.append(path.c_str() + 8);
    }
    else if (path.size() >= 4 && !wcsncmp(path.c_str(), L"\\\\?\\", 4))
        plain.assign(path.c_str() + 4, path.size() - 4);
    else
        plain = path;
    *out = plain;
}

static bool absolute_path(const std::string &utf8, std::wstring *path)
{
    std::wstring wide;
    if (!valid_path_text(utf8) || !utf8_to_wide(utf8, &wide)) return false;
    return to_long_path(wide, path);
}

static bool path_join(const std::wstring &base, const wchar_t *name,
                      std::wstring *out)
{
    if (base.size() + 1 + wcslen(name) >= 32767) return false;
    *out = base;
    if (!out->empty() && out->at(out->size() - 1) != L'\\') out->push_back(L'\\');
    out->append(name);
    return true;
}

/* Parent of a normalized (\\?\ form) path. Anything else fails closed.
   Drive roots keep their separator (\\?\C: would be invalid); UNC roots
   canonically drop it (\\?\UNC\server\share). Volume roots have no parent. */
static bool parent_path(const std::wstring &path, std::wstring *parent)
{
    size_t rootLength = std::wstring::npos;
    size_t slash;
    if (path.size() >= 7 && path[0] == L'\\' && path[1] == L'\\' &&
        path[2] == L'?' && path[3] == L'\\')
    {
        if (((path[4] >= L'A' && path[4] <= L'Z') ||
             (path[4] >= L'a' && path[4] <= L'z')) &&
            path[5] == L':' && path[6] == L'\\')
            rootLength = 7;
        else if (path.size() > 8 &&
                 (path[4] == L'U' || path[4] == L'u') &&
                 (path[5] == L'N' || path[5] == L'n') &&
                 (path[6] == L'C' || path[6] == L'c') &&
                 path[7] == L'\\')
        {
            size_t serverEnd = 8;
            size_t shareEnd;
            while (serverEnd < path.size() && path[serverEnd] != L'\\')
                ++serverEnd;
            if (serverEnd < path.size() && serverEnd > 8)
            {
                shareEnd = serverEnd + 1;
                while (shareEnd < path.size() && path[shareEnd] != L'\\')
                    ++shareEnd;
                if (shareEnd > serverEnd + 1)
                    rootLength = shareEnd;
            }
        }
    }
    if (rootLength == std::wstring::npos || path.size() <= rootLength)
        return false;
    slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash < rootLength - 1)
        return false;
    if (slash + 1 <= rootLength)
        parent->assign(path.c_str(), rootLength);
    else
        parent->assign(path.c_str(), slash);
    return !parent->empty();
}

/*
 * SUBST drives report no volume identity of their own; resolve them to the
 * underlying path so the reparse-ancestor walk can check the real location.
 * Only \??\<drive> mappings substitute; real drives and redirector mappings
 * read \Device\... and keep the original path.  Best effort with a bounded
 * loop: anything odd falls back to the input, and callers fail closed
 * from there.  The bin pre-check deliberately does NOT use this: the shell
 * keys bins by drive letter, so recycling from a SUBST letter would
 * permanently delete even when the underlying volume has a bin.
 */
static void resolve_subst(const std::wstring &path, std::wstring *resolved)
{
    std::wstring plain;
    std::wstring current;
    int depth;
    strip_long_prefix(path, &plain);
    *resolved = path;
    if (plain.size() < 3 || plain[1] != L':' ||
        (plain[2] != L'\\' && plain[2] != L'/'))
        return;
    current = plain;
    for (depth = 0; depth != 8; ++depth)
    {
        wchar_t drive[4];
        wchar_t target[32768];
        DWORD length;
        drive[0] = current[0]; drive[1] = L':'; drive[2] = 0;
        length = QueryDosDeviceW(drive, target,
                                 sizeof(target) / sizeof(target[0]));
        if (!length || length >= sizeof(target) / sizeof(target[0]) ||
            wcslen(target) < 7 || wcsncmp(target, L"\\??\\", 4) != 0 ||
            target[5] != L':' ||
            (target[6] != L'\\' && target[6] != L'/'))
            return;
        {
            std::wstring mapped;
            mapped.assign(target + 4, wcslen(target + 4));
            mapped.append(current.c_str() + 2);
            current = mapped;
        }
        if (!to_long_path(current, resolved))
        {
            *resolved = path;
            return;
        }
    }
}

/* GetFileAttributesW reports a reparse point without opening/following it.
   Check every existing ancestor so a junction cannot redirect a mutation. */
static bool path_has_reparse_ancestor(const std::wstring &path,
                                      bool includeFinal)
{
    std::wstring target;
    std::wstring plain;
    wchar_t volume[32768];
    size_t start = 0;
    size_t i;
    resolve_subst(path, &target);
    /* Volume roots skip mounted-volume boundaries, not just drive letters,
       so this still goes through GetVolumePathNameW: long form first,
       plain form as fallback. A same-form root aligns directly; a plain
       root for a long target shifts by the stripped prefix length. */
    if (GetVolumePathNameW(target.c_str(), volume,
                           sizeof(volume) / sizeof(volume[0])) &&
        volume[0])
    {
        if (_wcsnicmp(volume, target.c_str(), wcslen(volume)) == 0)
            start = wcslen(volume);
        else
        {
            strip_long_prefix(target, &plain);
            start = wcslen(volume) + (target.size() - plain.size());
        }
    }
    else
    {
        strip_long_prefix(target, &plain);
        if (!GetVolumePathNameW(plain.c_str(), volume,
                                sizeof(volume) / sizeof(volume[0])) ||
            !volume[0])
            return true;
        start = wcslen(volume) + (target.size() - plain.size());
    }
    if (!start || start > target.size()) return true;
    if (start < target.size() && target[start - 1] != L'\\' &&
        target[start - 1] != L'/')
        return true;
    for (i = start; i <= target.size(); ++i)
    {
        if (i == target.size() || target[i] == L'\\' || target[i] == L'/')
        {
            if ((i != target.size() || includeFinal) && i > start)
            {
                std::wstring prefix;
                prefix.assign(target.c_str(), i);
                DWORD attributes = GetFileAttributesW(prefix.c_str());
                if (attributes != INVALID_FILE_ATTRIBUTES &&
                    (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    return true;
            }
        }
    }
    return false;
}

static bool same_volume(const std::wstring &first, const std::wstring &second)
{
    std::wstring firstPlain;
    std::wstring secondPlain;
    wchar_t firstVolume[32768];
    wchar_t secondVolume[32768];
    DWORD firstSerial = 0;
    DWORD secondSerial = 0;
    /* Volume identity is prefix-independent; the volume APIs predate \\?\ */
    strip_long_prefix(first, &firstPlain);
    strip_long_prefix(second, &secondPlain);
    if (!GetVolumePathNameW(firstPlain.c_str(), firstVolume,
                            sizeof(firstVolume) / sizeof(firstVolume[0])) ||
        !GetVolumePathNameW(secondPlain.c_str(), secondVolume,
                            sizeof(secondVolume) / sizeof(secondVolume[0])) ||
        !GetVolumeInformationW(firstVolume, 0, 0, &firstSerial, 0, 0, 0, 0) ||
        !GetVolumeInformationW(secondVolume, 0, 0, &secondSerial, 0, 0, 0, 0))
        return false;
    return firstSerial == secondSerial;
}

static bool path_is_same_or_child(const std::wstring &base,
                                  const std::wstring &candidate)
{
    size_t baseLength = base.size();
    while (baseLength > 3 &&
           (base[baseLength - 1] == L'\\' || base[baseLength - 1] == L'/'))
        --baseLength;
    if (candidate.size() < baseLength ||
        _wcsnicmp(base.c_str(), candidate.c_str(), baseLength) != 0)
        return false;
    return candidate.size() == baseLength ||
           candidate[baseLength] == L'\\' || candidate[baseLength] == L'/';
}

static unsigned __int64 filetime_unix_ms(const FILETIME &time)
{
    ULARGE_INTEGER value;
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    if (value.QuadPart < FILETIME_EPOCH) return 0;
    return (value.QuadPart - FILETIME_EPOCH) / 10000;
}

static void append_json_string(std::string *out, const std::string &text)
{
    size_t i;
    out->push_back('"');
    for (i = 0; i < text.size(); ++i)
    {
        unsigned char ch = (unsigned char)text[i];
        if (ch == '"' || ch == '\\')
        {
            out->push_back('\\'); out->push_back((char)ch);
        }
        else if (ch == '\b') out->append("\\b");
        else if (ch == '\f') out->append("\\f");
        else if (ch == '\n') out->append("\\n");
        else if (ch == '\r') out->append("\\r");
        else if (ch == '\t') out->append("\\t");
        else if (ch < 0x20)
        {
            char escaped[7];
            _snprintf(escaped, sizeof(escaped), "\\u%04x", (unsigned int)ch);
            out->append(escaped);
        }
        else out->push_back((char)ch);
    }
    out->push_back('"');
}

static bool json_string(const char *&cursor, const char *end,
                        std::string *out)
{
    out->clear();
    if (cursor >= end || *cursor++ != '"') return false;
    while (cursor < end)
    {
        unsigned char ch = (unsigned char)*cursor++;
        if (ch == '"') return true;
        if (ch < 0x20) return false;
        if (ch != '\\') { out->push_back((char)ch); continue; }
        if (cursor >= end) return false;
        ch = (unsigned char)*cursor++;
        if (ch == '"' || ch == '\\' || ch == '/') out->push_back((char)ch);
        else if (ch == 'b') out->push_back('\b');
        else if (ch == 'f') out->push_back('\f');
        else if (ch == 'n') out->push_back('\n');
        else if (ch == 'r') out->push_back('\r');
        else if (ch == 't') out->push_back('\t');
        else if (ch == 'u')
        {
            int a, b, c, d;
            if (end - cursor < 4 || (a = hex_value(cursor[0])) < 0 ||
                (b = hex_value(cursor[1])) < 0 || (c = hex_value(cursor[2])) < 0 ||
                (d = hex_value(cursor[3])) < 0) return false;
            cursor += 4;
            unsigned int code = (unsigned int)((a << 12) | (b << 8) | (c << 4) | d);
            if (code < 0x80) out->push_back((char)code);
            else if (code < 0x800)
            {
                out->push_back((char)(0xc0 | (code >> 6)));
                out->push_back((char)(0x80 | (code & 63)));
            }
            else
            {
                out->push_back((char)(0xe0 | (code >> 12)));
                out->push_back((char)(0x80 | ((code >> 6) & 63)));
                out->push_back((char)(0x80 | (code & 63)));
            }
        }
        else return false;
        if (out->size() > MAX_JSON_BYTES) return false;
    }
    return false;
}

static void skip_space(const char *&cursor, const char *end)
{
    while (cursor < end && (*cursor == ' ' || *cursor == '\t' ||
                            *cursor == '\r' || *cursor == '\n')) ++cursor;
}

static bool json_uint(const char *&cursor, const char *end,
                      unsigned __int64 *value)
{
    unsigned __int64 result = 0;
    const char *start = cursor;
    if (cursor >= end || *cursor < '0' || *cursor > '9') return false;
    while (cursor < end && *cursor >= '0' && *cursor <= '9')
    {
        unsigned int digit = (unsigned int)(*cursor++ - '0');
        if (result > (((unsigned __int64)-1) - digit) / 10) return false;
        result = result * 10 + digit;
    }
    if (cursor == start) return false;
    *value = result;
    return true;
}

static bool json_bool(const char *&cursor, const char *end, bool *value)
{
    if (end - cursor >= 4 && memcmp(cursor, "true", 4) == 0)
    { *value = true; cursor += 4; return true; }
    if (end - cursor >= 5 && memcmp(cursor, "false", 5) == 0)
    { *value = false; cursor += 5; return true; }
    return false;
}

static bool skip_json_value(const char *&cursor, const char *end)
{
    if (cursor >= end) return false;
    if (*cursor == '"') { std::string ignored; return json_string(cursor, end, &ignored); }
    if (*cursor == 't' || *cursor == 'f') { bool ignoredBool; return json_bool(cursor, end, &ignoredBool); }
    if ((*cursor >= '0' && *cursor <= '9')) { unsigned __int64 ignored; return json_uint(cursor, end, &ignored); }
    return false;
}

static bool parse_string_array(const char *&cursor, const char *end,
                               std::vector<std::string> *out,
                               unsigned long maxItems)
{
    std::string item;
    unsigned long count = 0;
    skip_space(cursor, end);
    if (cursor >= end || *cursor++ != '[') return false;
    skip_space(cursor, end);
    if (cursor < end && *cursor == ']') { ++cursor; return true; }
    while (cursor < end)
    {
        skip_space(cursor, end);
        if (!json_string(cursor, end, &item)) return false;
        if (++count > maxItems) return false;
        out->push_back(item);
        if (out->size() != (size_t)count) return false;
        skip_space(cursor, end);
        if (cursor >= end) return false;
        if (*cursor == ']') { ++cursor; return true; }
        if (*cursor++ != ',') return false;
    }
    return false;
}

static bool parse_string_map(const char *&cursor, const char *end,
                               std::vector<std::string> *keys,
                               std::vector<std::string> *values,
                               unsigned long maxItems)
{
    std::string key;
    std::string value;
    unsigned long count = 0;
    skip_space(cursor, end);
    if (cursor >= end || *cursor++ != '{') return false;
    skip_space(cursor, end);
    if (cursor < end && *cursor == '}') { ++cursor; return true; }
    while (cursor < end)
    {
        skip_space(cursor, end);
        if (!json_string(cursor, end, &key)) return false;
        skip_space(cursor, end);
        if (cursor >= end || *cursor++ != ':') return false;
        skip_space(cursor, end);
        if (!json_string(cursor, end, &value)) return false;
        if (++count > maxItems) return false;
        keys->push_back(key);
        values->push_back(value);
        if (keys->size() != (size_t)count || values->size() != (size_t)count)
            return false;
        skip_space(cursor, end);
        if (cursor >= end) return false;
        if (*cursor == '}') { ++cursor; return true; }
        if (*cursor++ != ',') return false;
    }
    return false;
}

static bool parse_json(const std::string &body, ParsedJson *result)
{
    const char *cursor = body.data();
    const char *end = cursor + body.size();
    std::string key;
    if (body.empty() || body.size() > MAX_JSON_BYTES) return false;
    skip_space(cursor, end);
    if (cursor >= end || *cursor++ != '{') return false;
    skip_space(cursor, end);
    if (cursor < end && *cursor == '}') { ++cursor; skip_space(cursor, end); return cursor == end; }
    while (cursor < end)
    {
        if (!json_string(cursor, end, &key)) return false;
        skip_space(cursor, end);
        if (cursor >= end || *cursor++ != ':') return false;
        skip_space(cursor, end);
        if (key == "path" || key == "source" || key == "destination" ||
            key == "directory" || key == "name" || key == "filter" ||
            key == "glob" || key == "id" || key == "verb" ||
            key == "parameters" || key == "commandLine" || key == "show")
        {
            std::string *value = 0;
            if (key == "path") value = &result->path;
            else if (key == "source") value = &result->source;
            else if (key == "destination") value = &result->destination;
            else if (key == "directory") value = &result->directory;
            else if (key == "name") value = &result->name;
            else if (key == "filter") value = &result->filter;
            else if (key == "glob") value = &result->glob;
            else if (key == "id") value = &result->id;
            else if (key == "verb") value = &result->verb;
            else if (key == "parameters") value = &result->parameters;
            else if (key == "commandLine") value = &result->commandLine;
            else value = &result->show;
            if (!json_string(cursor, end, value)) return false;
        }
        else if (key == "offset" || key == "length")
        {
            unsigned __int64 number;
            if (!json_uint(cursor, end, &number)) return false;
            if (key == "offset") { result->offset = number; result->hasOffset = true; }
            else { result->length = number; result->hasLength = true; }
        }
        else if (key == "recursive" || key == "includeDirectories" ||
                 key == "includeReparsePoints" || key == "overwrite" ||
                 key == "wait")
        {
            bool value;
            if (!json_bool(cursor, end, &value)) return false;
            if (key == "recursive") result->recursive = value;
            else if (key == "includeDirectories") result->includeDirectories = value;
            else if (key == "includeReparsePoints") result->includeReparsePoints = value;
            else if (key == "wait") result->wait = value;
            else result->overwrite = value;
        }
        else if (key == "paths")
        {
            /* Parser cap stays far above the handler limit so an oversize
               batch fails in handle_stats with 413 stats_limit, not here
               with a generic 400.  Body size is already bounded by
               MAX_JSON_BYTES. */
            if (!parse_string_array(cursor, end, &result->paths, 65535))
                return false;
        }
        else if (key == "environment")
        {
            if (!parse_string_map(cursor, end, &result->envKeys,
                                  &result->envValues, 512))
                return false;
        }
        else if (!skip_json_value(cursor, end)) return false;
        skip_space(cursor, end);
        if (cursor >= end) return false;
        if (*cursor == '}') { ++cursor; skip_space(cursor, end); return cursor == end; }
        if (*cursor++ != ',') return false;
        skip_space(cursor, end);
    }
    return false;
}

static bool glob_match(const char *pattern, const char *text)
{
    /* A double-star prefix can also match zero directory components. */
    if (pattern[0] == '*' && pattern[1] == '*')
    {
        if (pattern[2] == '/')
        {
            if (glob_match(pattern + 3, text)) return true;
            while (*text)
            {
                if (*text++ == '/' && glob_match(pattern + 3, text)) return true;
            }
            return false;
        }
        while (*text)
        {
            if (glob_match(pattern + 2, text)) return true;
            ++text;
        }
        return glob_match(pattern + 2, text);
    }
    if (!*pattern) return !*text;
    if (*pattern == '*')
    {
        if (glob_match(pattern + 1, text)) return true;
        return *text && *text != '/' && glob_match(pattern, text + 1);
    }
    if (*pattern == '?') return *text && *text != '/' && glob_match(pattern + 1, text + 1);
    if (!*text) return false;
    {
        char a = *pattern;
        char b = *text;
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        return a == b && glob_match(pattern + 1, text + 1);
    }
}

static bool peer_is_loopback(SOCKET socket)
{
    sockaddr_storage address;
    int length = sizeof(address);
    if (getpeername(socket, (sockaddr *)&address, &length) == SOCKET_ERROR) return false;
    if (address.ss_family == AF_INET)
        return ((sockaddr_in *)&address)->sin_addr.S_un.S_un_b.s_b1 == 127 &&
               ((sockaddr_in *)&address)->sin_addr.S_un.S_un_b.s_b2 == 0 &&
               ((sockaddr_in *)&address)->sin_addr.S_un.S_un_b.s_b3 == 0 &&
               ((sockaddr_in *)&address)->sin_addr.S_un.S_un_b.s_b4 == 1;
    return false;
}

static bool find_header_end(const char *data, size_t used, size_t *end)
{
    size_t i;
    if (used < 4) return false;
    for (i = 3; i < used; ++i)
        if (data[i - 3] == '\r' && data[i - 2] == '\n' &&
            data[i - 1] == '\r' && data[i] == '\n')
        { *end = i + 1; return true; }
    return false;
}

static char *trim(char *text)
{
    char *end;
    while (*text == ' ' || *text == '\t') ++text;
    end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t')) --end;
    *end = 0;
    return text;
}

/* Returns 0 on success, 1 on a malformed request, 2 when the request
   target exceeds the Request buffer (the caller answers 414). */
static int parse_request(char *data, size_t headerLength, Request *request)
{
    char *line;
    char *cursor = data;
    char *end = data + headerLength - 2;
    char *space;
    char *second;
    memset(request, 0, sizeof(*request));
    request->bodyOffset = headerLength;
    request->headerLength = headerLength;
    line = cursor;
    space = strchr(line, ' ');
    if (!space || space >= end) return 1;
    second = strchr(space + 1, ' ');
    if (!second || second >= end || (size_t)(space - line) >= sizeof(request->method))
        return 1;
    if ((size_t)(second - space - 1) >= sizeof(request->target))
        return 2;
    memcpy(request->method, line, (size_t)(space - line));
    request->method[space - line] = 0;
    memcpy(request->target, space + 1, (size_t)(second - space - 1));
    request->target[second - space - 1] = 0;
    cursor = strchr(second + 1, '\n');
    if (!cursor || cursor >= end) return 1;
    *cursor++ = 0;
    while (cursor < end)
    {
        char *colon;
        line = cursor;
        cursor = strchr(cursor, '\n');
        if (!cursor || cursor > end) return 1;
        *cursor++ = 0;
        if (line[0] == '\r' || line[0] == 0) break;
        if (line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
        colon = strchr(line, ':');
        if (!colon) return 1;
        *colon++ = 0;
        line = trim(line); colon = trim(colon);
        if (ascii_equal_ci(line, "Authorization"))
            strncpy(request->authorization, colon, sizeof(request->authorization) - 1);
        else if (ascii_equal_ci(line, "Range"))
            strncpy(request->range, colon, sizeof(request->range) - 1);
        else if (ascii_equal_ci(line, "Content-Length"))
        {
            char *number = colon;
            unsigned __int64 result = 0;
            if (!*number) return 1;
            while (*number)
            {
                if (*number < '0' || *number > '9' ||
                    result > (((unsigned __int64)-1) - (unsigned int)(*number - '0')) / 10)
                    return 1;
                result = result * 10 + (unsigned int)(*number++ - '0');
            }
            request->contentLength = result;
            request->hasContentLength = true;
        }
        else if (ascii_equal_ci(line, "Transfer-Encoding") && ascii_starts_ci(colon, "chunked"))
            request->chunked = true;
        else if (ascii_equal_ci(line, "X-Zhapp-Path"))
            strncpy(request->pathHeader, colon, sizeof(request->pathHeader) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Dialog-Directory"))
            strncpy(request->dialogDirectory, colon, sizeof(request->dialogDirectory) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Dialog-Name"))
            strncpy(request->dialogName, colon, sizeof(request->dialogName) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Dialog-Filter"))
            strncpy(request->dialogFilter, colon, sizeof(request->dialogFilter) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Write-Mode"))
            strncpy(request->writeMode, colon, sizeof(request->writeMode) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Mtime"))
        {
            char *number = colon;
            unsigned __int64 result = 0;
            if (!*number) return 1;
            while (*number)
            {
                if (*number < '0' || *number > '9' ||
                    result > (((unsigned __int64)-1) - (unsigned int)(*number - '0')) / 10)
                    return 1;
                result = result * 10 + (unsigned int)(*number++ - '0');
            }
            request->mtimeMs = result;
            request->hasMtime = true;
        }
    }
    return 0;
}

static bool send_response(SOCKET socket, int status, const char *reason,
                          const char *type, const std::string &body)
{
    char header[512];
    int length = _snprintf(header, sizeof(header) - 1,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
        status, reason, type, (unsigned int)body.size());
    header[sizeof(header) - 1] = 0;
    return length >= 0 && send_all(socket, header, (size_t)length) &&
           send_all(socket, body.data(), body.size());
}

static bool send_error(SOCKET socket, int status, const char *reason,
                       const char *code, const char *message)
{
    std::string body = "{\"error\":{\"code\":";
    append_json_string(&body, code);
    body.append(",\"message\":");
    append_json_string(&body, message);
    body.append("}}");
    return send_response(socket, status, reason, "application/json; charset=utf-8", body);
}

/* send_error plus the raw shell HRESULT, so a cancelled recycle names its
 * trigger (user cancel, elevation refusal, ...) instead of hiding it. */
static bool send_error_with_hresult(SOCKET socket, int status, const char *reason,
                                    const char *code, const char *message,
                                    unsigned __int64 hresult)
{
    std::string body = "{\"error\":{\"code\":";
    append_json_string(&body, code);
    body.append(",\"message\":");
    append_json_string(&body, message);
    body.append(",\"hresult\":");
    append_format(&body, "%I64u", hresult);
    body.append("}}");
    return send_response(socket, status, reason, "application/json; charset=utf-8", body);
}

/* send_error plus the current mtime, so a 412 client can retry without re-reading. */
static bool send_error_with_mtime(SOCKET socket, int status, const char *reason,
                                  const char *code, const char *message,
                                  unsigned __int64 mtimeMs)
{
    char header[512];
    int length;
    std::string body = "{\"error\":{\"code\":";
    append_json_string(&body, code);
    body.append(",\"message\":");
    append_json_string(&body, message);
    body.append("}}");
    length = _snprintf(header, sizeof(header) - 1,
        "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: %u\r\nX-Zhapp-Mtime: %I64u\r\nConnection: close\r\n\r\n",
        status, reason, (unsigned int)body.size(), mtimeMs);
    header[sizeof(header) - 1] = 0;
    return length >= 0 && send_all(socket, header, (size_t)length) &&
           send_all(socket, body.data(), body.size());
}

/*
 * List streaming.  The 200 headers say only that the request was accepted;
 * they carry no Content-Length and Connection: close ends the body.  One
 * NDJSON line goes out per match as it is found, and every stream ends with
 * exactly one terminal record: {"type":"end","count":N} for a complete walk,
 * or {"type":"error",...} as the last line when the walk aborted.  A warning
 * record names one skipped folder while the walk carries on to a normal end.
 * Warnings and errors never count toward the end record's count.
 */
static bool send_stream_headers(SOCKET socket)
{
    static const char header[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/x-ndjson; charset=utf-8\r\n"
        "Connection: close\r\n\r\n";
    return send_all(socket, header, sizeof(header) - 1);
}

static bool send_end_record(SOCKET socket, unsigned long count)
{
    char line[96];
    int length = _snprintf(line, sizeof(line) - 1,
                           "{\"type\":\"end\",\"count\":%lu}\n", count);
    line[sizeof(line) - 1] = 0;
    return length >= 0 && send_all(socket, line, (size_t)length);
}

static bool send_warning_record(SOCKET socket, const char *code,
                                const std::string &path, const char *message)
{
    std::string line("{\"type\":\"warning\",\"code\":");
    append_json_string(&line, code);
    line.append(",\"path\":");
    append_json_string(&line, path);
    line.append(",\"message\":");
    append_json_string(&line, message);
    line.append("}\n");
    return send_all(socket, line.data(), line.size());
}

static bool send_list_error_record(SOCKET socket, const char *code,
                                   const char *message)
{
    std::string line("{\"type\":\"error\",\"code\":");
    append_json_string(&line, code);
    line.append(",\"message\":");
    append_json_string(&line, message);
    line.append("}\n");
    return send_all(socket, line.data(), line.size());
}

/* A search with rare matches sends nothing for long stretches, so the walk
   probes for an aborted client about every 1000 visited entries.  A
   non-blocking peek is enough: it reports closed or reset connections, which
   is what an aborted fetch produces. */
static bool peer_closed_probe(SOCKET socket)
{
    u_long nonblocking = 1;
    char byte;
    int result;
    int error;
    if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) return false;
    result = recv(socket, &byte, 1, MSG_PEEK);
    error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
    nonblocking = 0;
    ioctlsocket(socket, FIONBIO, &nonblocking);
    if (result == 0) return true;
    return result == SOCKET_ERROR && error != WSAEWOULDBLOCK;
}

static bool receive_body(SOCKET socket, const char *initial, size_t initialSize,
                         unsigned __int64 length, std::string *body)
{
    char buffer[32768];
    unsigned __int64 received = 0;
    body->clear();
    body->reserve((size_t)length);
    if (initialSize > (size_t)length) return false;
    if (initialSize) body->append(initial, initialSize);
    received = initialSize;
    while (received < length)
    {
        int want = (int)((length - received) > sizeof(buffer) ? sizeof(buffer) : (length - received));
        int count = recv(socket, buffer, want, 0);
        if (count <= 0) return false;
        body->append(buffer, count);
        received += (unsigned int)count;
    }
    return true;
}

static bool receive_to_file(SOCKET socket, const char *initial, size_t initialSize,
                            unsigned __int64 length, HANDLE file,
                            unsigned __int64 *written)
{
    char buffer[32768];
    unsigned __int64 received = 0;
    *written = 0;
    while (received < length)
    {
        const char *data = 0;
        DWORD available;
        int count;
        if (received < initialSize)
        {
            available = (DWORD)((initialSize - (size_t)received) > sizeof(buffer) ?
                                sizeof(buffer) : (initialSize - (size_t)received));
            data = initial + (size_t)received;
            count = (int)available;
        }
        else
        {
            int want = (int)((length - received) > sizeof(buffer) ? sizeof(buffer) : (length - received));
            count = recv(socket, buffer, want, 0);
            if (count <= 0) return false;
            data = buffer;
        }
        if ((unsigned __int64)count > length - received) return false;
        {
            DWORD done = 0;
            if (!WriteFile(file, data, (DWORD)count, &done, 0) || done != (DWORD)count)
                return false;
        }
        received += (unsigned int)count;
        *written += (unsigned int)count;
    }
    return received == length;
}

static bool stat_file(const std::wstring &path, unsigned __int64 *size,
                      FILETIME *mtime)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, 0);
    LARGE_INTEGER length;
    bool ok;
    if (file == INVALID_HANDLE_VALUE) return false;
    ok = GetFileSizeEx(file, &length) && GetFileTime(file, 0, 0, mtime);
    if (ok) *size = (unsigned __int64)length.QuadPart;
    CloseHandle(file);
    return ok;
}

static bool stat_item(const std::wstring &path, unsigned __int64 *size,
                      FILETIME *mtime, bool *directory)
{
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        return false;
    *directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    *size = ((unsigned __int64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    *mtime = data.ftLastWriteTime;
    return true;
}

/*
 * Mutation streaming. Copy and recursive delete stream NDJSON like list:
 * 200 headers on acceptance, periodic {"type":"progress"} records, one
 * list-style {"type":"warning"} per skipped entry, and exactly one terminal
 * record: {"type":"end"} with exact entries/skipped/bytes counts, or
 * {"type":"error"} with no end record when the walk aborts. entries counts
 * every file and directory successfully processed INCLUDING the root;
 * skipped counts every entry not processed, exactly one warning each, so
 * skipped always equals the number of warnings; bytes counts file content
 * bytes actually copied or deleted. A dropped connection means partial,
 * same convention as list. Walks are iterative over an explicit heap
 * stack, so no depth or entry cap remains; cycles are impossible because
 * reparse points are never followed.
 */
struct MutationWalk
{
    SOCKET socket;
    unsigned __int64 entries;
    unsigned __int64 skipped;
    unsigned __int64 bytes;
    unsigned long visited;
    DWORD lastProgress;

    MutationWalk(SOCKET target) : socket(target), entries(0), skipped(0),
                                  bytes(0), visited(0),
                                  lastProgress(GetTickCount()) {}
};

static bool send_progress_record(SOCKET socket, unsigned __int64 entries,
                                 unsigned __int64 bytes)
{
    std::string line("{\"type\":\"progress\",\"entries\":");
    append_format(&line, "%I64u", entries);
    line.append(",\"bytes\":");
    append_format(&line, "%I64u", bytes);
    line.append("}\n");
    return send_all(socket, line.data(), line.size());
}

static bool send_mutation_end(SOCKET socket, const char *operation,
                              const std::string &source,
                              const char *destination,
                              unsigned __int64 entries,
                              unsigned __int64 skipped,
                              unsigned __int64 bytes)
{
    std::string line("{\"type\":\"end\",\"operation\":");
    append_json_string(&line, operation);
    line.append(",\"source\":");
    append_json_string(&line, source);
    if (destination)
    {
        line.append(",\"destination\":");
        append_json_string(&line, destination);
    }
    line.append(",\"entries\":");
    append_format(&line, "%I64u", entries);
    line.append(",\"skipped\":");
    append_format(&line, "%I64u", skipped);
    line.append(",\"bytes\":");
    append_format(&line, "%I64u", bytes);
    line.append("}\n");
    return send_all(socket, line.data(), line.size());
}

static void warning_for_error(DWORD error, const char **code,
                              const char **message)
{
    *code = "io_error"; *message = "The filesystem operation failed.";
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
    { *code = "not_found"; *message = "The file was not found."; }
    else if (error == ERROR_ACCESS_DENIED)
    { *code = "access_denied"; *message = "Access to the file was denied."; }
    else if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION)
    { *code = "sharing_violation"; *message = "The file is in use by another program."; }
    else if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
    { *code = "destination_exists"; *message = "The destination already exists."; }
    else if (error == ERROR_DIR_NOT_EMPTY)
    { *code = "not_empty"; *message = "The directory is not empty."; }
}

/* Per walk iteration: abort silently when the client is gone (the send
   below would fail anyway), else emit progress when 250 ms elapsed. No
   timer thread; the DWORD subtraction survives GetTickCount wrap. */
static bool mutation_poll(MutationWalk *walk)
{
    if (++walk->visited % 1000 == 0 && peer_closed_probe(walk->socket))
        return false;
    if ((DWORD)(GetTickCount() - walk->lastProgress) >= (DWORD)250)
    {
        if (!send_progress_record(walk->socket, walk->entries, walk->bytes))
            return false;
        walk->lastProgress = GetTickCount();
    }
    return true;
}

/* One warning per skipped entry; false stops the walk. An unencodable path
   cannot even be named, so it ends the stream with a fatal error record
   itself; any other false means the client is gone and no terminal record
   is possible. */
static bool mutation_warn(MutationWalk *walk, const char *code,
                          const std::wstring &path, const char *message)
{
    std::string plain;
    std::wstring stripped;
    strip_long_prefix(path, &stripped);
    if (!wide_to_utf8(stripped.c_str(), stripped.size(), &plain))
    {
        send_list_error_record(walk->socket, "encoding_error",
                               "Could not encode a path.");
        return false;
    }
    ++walk->skipped;
    return send_warning_record(walk->socket, code, plain, message);
}

/* After a per-entry failure: when the walk root itself is gone the volume
   went away and warning per remaining entry would flood; end fatally. */
static bool mutation_root_alive(MutationWalk *walk, const std::wstring &root)
{
    if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES)
        return true;
    send_list_error_record(walk->socket, "io_error",
                           "The volume is no longer available.");
    return false;
}

struct CopyEntry
{
    std::wstring source;
    std::wstring destination;
};

/* Iterative pre-order copy. Per-entry failures warn and never abort; an
   existing directory merges only when overwrite is explicit, and nothing
   is deleted as part of a copy. */
static bool copy_tree_streaming(MutationWalk *walk,
                                const std::wstring &sourceRoot,
                                const std::wstring &destinationRoot,
                                bool overwrite)
{
    std::vector<CopyEntry> pending;
    CopyEntry initial;
    initial.source = sourceRoot;
    initial.destination = destinationRoot;
    pending.push_back(initial);
    /* The root directory was created or merged before the stream started. */
    walk->entries = 1;
    while (!pending.empty())
    {
        std::wstring source = pending.back().source;
        std::wstring destination = pending.back().destination;
        std::wstring search;
        WIN32_FIND_DATAW data;
        HANDLE find;
        DWORD error;
        pending.pop_back();
        if (!mutation_poll(walk)) return false;
        if (!path_join(source, L"*", &search))
        {
            if (!mutation_root_alive(walk, destinationRoot)) return false;
            if (!mutation_warn(walk, "path_too_long", source,
                               "A path under this directory is too long."))
                return false;
            continue;
        }
        find = FindFirstFileW(search.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE)
        {
            const char *code;
            const char *message;
            error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND) continue;
            if (!mutation_root_alive(walk, destinationRoot)) return false;
            warning_for_error(error, &code, &message);
            if (!mutation_warn(walk, code, source, message)) return false;
            continue;
        }
        do
        {
            std::wstring sourceChild;
            std::wstring destinationChild;
            DWORD destinationAttributes;
            bool isDirectory;
            unsigned __int64 size;
            if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L".."))
                continue;
            if (!mutation_poll(walk)) { FindClose(find); return false; }
            if (!path_join(source, data.cFileName, &sourceChild) ||
                !path_join(destination, data.cFileName, &destinationChild))
            {
                if (!mutation_root_alive(walk, destinationRoot))
                { FindClose(find); return false; }
                if (!mutation_warn(walk, "path_too_long", source,
                                   "A path under this directory is too long."))
                { FindClose(find); return false; }
                continue;
            }
            if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                if (!mutation_warn(walk, "reparse_point_skipped", sourceChild,
                                   "Reparse points are not copied."))
                { FindClose(find); return false; }
                continue;
            }
            isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            size = ((unsigned __int64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
            destinationAttributes = GetFileAttributesW(destinationChild.c_str());
            if (destinationAttributes != INVALID_FILE_ATTRIBUTES)
            {
                if (destinationAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                {
                    if (!mutation_warn(walk, "reparse_point_skipped", sourceChild,
                                       "The destination is a reparse point and was not replaced."))
                    { FindClose(find); return false; }
                    continue;
                }
                if (isDirectory !=
                    ((destinationAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
                {
                    if (!mutation_warn(walk, "destination_exists", sourceChild,
                                       "The source and destination must both be files or both be directories."))
                    { FindClose(find); return false; }
                    continue;
                }
                if (!overwrite)
                {
                    if (!mutation_warn(walk, "destination_exists", sourceChild,
                                       "The destination already exists."))
                    { FindClose(find); return false; }
                    continue;
                }
            }
            else if (GetLastError() != ERROR_FILE_NOT_FOUND &&
                     GetLastError() != ERROR_PATH_NOT_FOUND)
            {
                const char *code;
                const char *message;
                error = GetLastError();
                if (!mutation_root_alive(walk, destinationRoot))
                { FindClose(find); return false; }
                warning_for_error(error, &code, &message);
                if (!mutation_warn(walk, code, sourceChild, message))
                { FindClose(find); return false; }
                continue;
            }
            if (isDirectory)
            {
                if (destinationAttributes == INVALID_FILE_ATTRIBUTES &&
                    !CreateDirectoryW(destinationChild.c_str(), 0))
                {
                    const char *code;
                    const char *message;
                    error = GetLastError();
                    if (!mutation_root_alive(walk, destinationRoot))
                    { FindClose(find); return false; }
                    warning_for_error(error, &code, &message);
                    if (!mutation_warn(walk, code, sourceChild, message))
                    { FindClose(find); return false; }
                    continue;
                }
                {
                    CopyEntry next;
                    next.source = sourceChild;
                    next.destination = destinationChild;
                    pending.push_back(next);
                }
                ++walk->entries;
            }
            else if (!CopyFileW(sourceChild.c_str(), destinationChild.c_str(),
                                overwrite ? FALSE : TRUE))
            {
                const char *code;
                const char *message;
                error = GetLastError();
                if (!mutation_root_alive(walk, destinationRoot))
                { FindClose(find); return false; }
                warning_for_error(error, &code, &message);
                if (!mutation_warn(walk, code, sourceChild, message))
                { FindClose(find); return false; }
                continue;
            }
            else
            {
                ++walk->entries;
                walk->bytes += size;
            }
        } while (FindNextFileW(find, &data));
        error = GetLastError();
        FindClose(find);
        if (error != ERROR_NO_MORE_FILES)
        {
            const char *code;
            const char *message;
            if (!mutation_root_alive(walk, destinationRoot)) return false;
            warning_for_error(error, &code, &message);
            if (!mutation_warn(walk, code, source, message)) return false;
        }
    }
    return true;
}

static bool make_error_from_last_error(DWORD error, int *status,
                                       const char **reason, const char **code,
                                       const char **message)
{
    *status = 500; *reason = "Internal Server Error"; *code = "io_error";
    *message = "The filesystem operation failed.";
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
    { *status = 404; *reason = "Not Found"; *code = "not_found"; *message = "The file was not found."; }
    else if (error == ERROR_ACCESS_DENIED)
    { *status = 403; *reason = "Forbidden"; *code = "access_denied"; *message = "Access to the file was denied."; }
    else if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION)
    { *status = 409; *reason = "Conflict"; *code = "sharing_violation"; *message = "The file is in use by another program."; }
    else if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
        { *status = 409; *reason = "Conflict"; *code = "destination_exists"; *message = "The destination already exists; set overwrite to true."; }
    else if (error == ERROR_NOT_SAME_DEVICE)
    { *status = 409; *reason = "Conflict"; *code = "cross_volume"; *message = "Move does not support cross-volume paths."; }
    else if (error == ERROR_INVALID_NAME || error == ERROR_BAD_PATHNAME ||
             error == ERROR_INVALID_PARAMETER)
    { *status = 400; *reason = "Bad Request"; *code = "invalid_path"; *message = "The path is invalid."; }
    return true;
}

/* make_error_from_last_error + send_error in one call. */
static bool send_last_error(SOCKET socket, DWORD error)
{
    int status; const char *reason; const char *code; const char *message;
    make_error_from_last_error(error, &status, &reason, &code, &message);
    return send_error(socket, status, reason, code, message);
}


static bool build_list_record(std::string *record, const std::string &path,
                              const std::string &name, const char *kind,
                              unsigned __int64 size, const FILETIME &mtime,
                              const FILETIME &ctime, const FILETIME &atime,
                              DWORD attributes)
{
    unsigned __int64 unixMs = filetime_unix_ms(mtime);
    unsigned long millis = (unsigned long)(unixMs % 1000);
    SYSTEMTIME utc;
    if (!FileTimeToSystemTime(&mtime, &utc)) return false;
    record->assign("", 0);
    record->append("{\"path\":"); append_json_string(record, path);
    record->append(",\"name\":"); append_json_string(record, name);
    record->append(",\"kind\":"); append_json_string(record, kind);
    record->append(",\"size\":"); append_format(record, "%I64u", size);
    record->append(",\"mtimeUtc\":\"");
    {
        char date[64];
        _snprintf(date, sizeof(date), "%04u-%02u-%02uT%02u:%02u:%02u.%03luZ",
                  (unsigned int)utc.wYear, (unsigned int)utc.wMonth,
                  (unsigned int)utc.wDay, (unsigned int)utc.wHour,
                  (unsigned int)utc.wMinute, (unsigned int)utc.wSecond, millis);
        record->append(date);
    }
    record->append("\",\"mtime\":"); append_format(record, "%I64u", unixMs);
    record->append(",\"ctime\":"); append_format(record, "%I64u", filetime_unix_ms(ctime));
    record->append(",\"atime\":"); append_format(record, "%I64u", filetime_unix_ms(atime));
    record->append(",\"attributes\":"); append_format(record, "%I64u", (unsigned __int64)attributes);
    record->append(",\"readonly\":");
    record->append((attributes & FILE_ATTRIBUTE_READONLY) ? "true" : "false");
    record->append(",\"hidden\":");
    record->append((attributes & FILE_ATTRIBUTE_HIDDEN) ? "true" : "false");
    record->append(",\"system\":");
    record->append((attributes & FILE_ATTRIBUTE_SYSTEM) ? "true" : "false");
    record->append(",\"reparse\":");
    record->append((attributes & FILE_ATTRIBUTE_REPARSE_POINT) ? "true" : "false");
    record->append("}\n");
    return true;
}

static bool append_list_record(std::string *json, const std::string &path,
                               const std::string &name, const char *kind,
                               unsigned __int64 size, const FILETIME &mtime,
                               const FILETIME &ctime, const FILETIME &atime,
                               DWORD attributes,
                               unsigned long maxBytes)
{
    std::string record;
    if (!build_list_record(&record, path, name, kind, size, mtime, ctime,
                           atime, attributes))
        return false;
    if (json->size() + record.size() > maxBytes) return false;
    json->append(record);
    return true;
}

} /* namespace */

#ifdef ZHAPP_FILE_MANAGER
static bool send_shell_error(SOCKET socket, const char *field,
                             unsigned __int64 value);
#endif

struct ZhappFsGateway::State
{
    ZhappFsGateway *owner;
    SOCKET listenSocket;
    HANDLE acceptThread;
    HANDLE noWorkers;
    volatile LONG stopping;
    volatile LONG workers;
    unsigned short port;
    bool prepared;
    Options options;
    char token[64];
    char fragment[96];
    unsigned char identityHash[32];
    bool identityReady;
    PermissionCallback permissionCallback;
    void *permissionContext;
    NativeDialogCallback nativeDialogCallback;
    void *nativeDialogContext;
    CRITICAL_SECTION permissionLock;
    bool permissionLockInitialized;
    CRITICAL_SECTION permissionPromptLock;
    bool permissionPromptLockInitialized;
    CRITICAL_SECTION nativeDialogPromptLock;
    bool nativeDialogPromptLockInitialized;
    std::vector<PermissionRecord> permissions;
    std::wstring permissionFile;
    std::string storagePath;
    unsigned long allowMask;
    bool allowFilter;

    State() : owner(0), listenSocket(INVALID_SOCKET), acceptThread(0), noWorkers(0),
              stopping(0), workers(0), port(0), prepared(false),
              identityReady(false), permissionCallback(0),
              permissionContext(0), nativeDialogCallback(0),
              nativeDialogContext(0), permissionLockInitialized(false),
              permissionPromptLockInitialized(false),
              nativeDialogPromptLockInitialized(false),
              allowMask(0), allowFilter(false)
    {
        token[0] = 0; fragment[0] = 0;
        memset(identityHash, 0, sizeof(identityHash));
        InitializeCriticalSection(&permissionLock);
        permissionLockInitialized = true;
        InitializeCriticalSection(&permissionPromptLock);
        permissionPromptLockInitialized = true;
        InitializeCriticalSection(&nativeDialogPromptLock);
        nativeDialogPromptLockInitialized = true;
    }

    ~State()
    {
        if (permissionLockInitialized) DeleteCriticalSection(&permissionLock);
        if (permissionPromptLockInitialized) DeleteCriticalSection(&permissionPromptLock);
        if (nativeDialogPromptLockInitialized) DeleteCriticalSection(&nativeDialogPromptLock);
    }
};

static bool make_identity_hash(const ZhappFsGateway::ApplicationIdentity *identity,
                               unsigned char result[32])
{
    static const unsigned char label[] = "zhapp-zip-crc-manifest";
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    unsigned long version = identity ? identity->manifestVersion : 0;
    const unsigned char *manifest = identity ? identity->zipCrcManifest : 0;
    size_t manifestSize = identity ? identity->zipCrcManifestSize : 0;
    DWORD size = 32;
    bool ok = false;
    if (manifestSize > MAX_MANIFEST_BYTES || (manifestSize && !manifest)) return false;
    if (!CryptAcquireContextW(&provider, 0, 0, PROV_RSA_AES,
                              CRYPT_VERIFYCONTEXT | CRYPT_SILENT) ||
        !CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash))
        goto cleanup;
    if (!CryptHashData(hash, label, sizeof(label) - 1, 0) ||
        !CryptHashData(hash, (const BYTE *)&version, sizeof(version), 0))
        goto cleanup;
    while (manifestSize)
    {
        DWORD part = manifestSize > 0xffffffffUL ? 0xffffffffUL : (DWORD)manifestSize;
        if (!CryptHashData(hash, manifest, part, 0)) goto cleanup;
        manifest += part;
        manifestSize -= part;
    }
    if (!CryptGetHashParam(hash, HP_HASHVAL, result, &size, 0) || size != 32)
        goto cleanup;
    ok = true;
cleanup:
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    return ok;
}

static bool permission_file_path(ZhappFsGateway::State *state)
{
    wchar_t localAppData[32768];
    wchar_t directory[32768];
    DWORD length;
    std::wstring base;
    char hex[65];
    size_t i;
    if (state->permissionFile.size()) return true;
    length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData,
                                     sizeof(localAppData) / sizeof(localAppData[0]));
    if (!length || length >= sizeof(localAppData) / sizeof(localAppData[0]))
    {
        length = GetEnvironmentVariableW(L"USERPROFILE", localAppData,
                                         sizeof(localAppData) / sizeof(localAppData[0]));
        if (!length || length >= sizeof(localAppData) / sizeof(localAppData[0])) return false;
    }
    base.assign(localAppData, length);
    if (base.size() + 7 >= sizeof(directory) / sizeof(directory[0])) return false;
    directory[0] = 0;
    wcsncpy(directory, base.c_str(), sizeof(directory) / sizeof(directory[0]) - 1);
    directory[(sizeof(directory) / sizeof(directory[0])) - 1] = 0;
    wcscat(directory, L"\\zhapp");
    if (!CreateDirectoryW(directory, 0) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    for (i = 0; i != sizeof(state->identityHash); ++i)
        _snprintf(hex + i * 2, 3, "%02x", (unsigned int)state->identityHash[i]);
    hex[64] = 0;
    state->permissionFile.assign(directory, wcslen(directory));
#ifdef ZHAPP_FILE_MANAGER
    /* File-manager builds keep separate grant files, so the wider scopes
       and capabilities never mix with (or wipe) base-build grants. */
    state->permissionFile.append(L"\\fs-permissions-2-");
#else
    state->permissionFile.append(L"\\fs-permissions-");
#endif
    {
        wchar_t wideHex[65];
        MultiByteToWideChar(CP_ACP, 0, hex, -1, wideHex,
                            sizeof(wideHex) / sizeof(wideHex[0]));
        state->permissionFile.append(wideHex);
    }
    state->permissionFile.append(L".dat");
    return true;
}

static bool read_file_bytes(HANDLE file, unsigned char *data, DWORD length)
{
    DWORD done = 0;
    while (done < length)
    {
        DWORD part = 0;
        if (!ReadFile(file, data + done, length - done, &part, 0) || !part) return false;
        done += part;
    }
    return true;
}

static unsigned long permission_u32(const unsigned char *data)
{
    return ((unsigned long)data[0]) | ((unsigned long)data[1] << 8) |
           ((unsigned long)data[2] << 16) | ((unsigned long)data[3] << 24);
}

static bool valid_access(unsigned long access)
{
#ifdef ZHAPP_FILE_MANAGER
    const unsigned long all = ZhappFsGateway::PermissionRead |
                              ZhappFsGateway::PermissionWrite |
                              ZhappFsGateway::PermissionExec;
#else
    const unsigned long all = ZhappFsGateway::PermissionRead |
                              ZhappFsGateway::PermissionWrite;
#endif
    return access && !(access & ~all);
}

static bool valid_scope(unsigned long scope)
{
    if (scope == ZhappFsGateway::PermissionFolder ||
        scope == ZhappFsGateway::PermissionAllFixedLocalDrives)
        return true;
#ifdef ZHAPP_FILE_MANAGER
    if (scope == ZhappFsGateway::PermissionAllDrives)
        return true;
#endif
    return false;
}

static bool access_satisfied(unsigned long have, unsigned long want)
{
#ifdef ZHAPP_FILE_MANAGER
    /* Read is implied by either of the others, so a grant naming only
       write or only exec still reads; write and exec stay exact. */
    if (want == ZhappFsGateway::PermissionRead)
        return (have & (ZhappFsGateway::PermissionRead |
                        ZhappFsGateway::PermissionWrite |
                        ZhappFsGateway::PermissionExec)) != 0;
#endif
    return (have & want) == want;
}

static bool load_permissions(ZhappFsGateway::State *state)
{
    HANDLE file;
    DWORD size;
    unsigned char *data;
    size_t offset;
    unsigned long count;
    unsigned long i;
    if (!permission_file_path(state)) return false;
    state->permissions.clear();
    file = CreateFileW(state->permissionFile.c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    size = GetFileSize(file, 0);
    if (size == INVALID_FILE_SIZE || size > MAX_PERMISSION_FILE_BYTES)
    { CloseHandle(file); return false; }
    data = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, size ? size : 1);
    if (!data || (size && !read_file_bytes(file, data, size)))
    { if (data) HeapFree(GetProcessHeap(), 0, data); CloseHandle(file); return false; }
    CloseHandle(file);
    offset = sizeof(PERMISSION_FILE_MAGIC) - 1;
    if (size < offset + 4 || memcmp(data, PERMISSION_FILE_MAGIC, offset) != 0)
        goto invalid;
    count = permission_u32(data + offset); offset += 4;
    if (count > 1024) goto invalid;
    for (i = 0; i != count; ++i)
    {
        unsigned long access;
        unsigned long scope;
        unsigned long chars;
        PermissionRecord record;
        if (offset + 12 > size) goto invalid;
        access = permission_u32(data + offset); offset += 4;
        scope = permission_u32(data + offset); offset += 4;
        chars = permission_u32(data + offset); offset += 4;
        if (!valid_access(access) || !valid_scope(scope) ||
            chars > 32767 || offset + (size_t)chars * sizeof(wchar_t) > size)
            goto invalid;
        record.access = access;
        record.scope = scope;
        if (chars) record.folder.assign((const wchar_t *)(data + offset), chars);
        offset += (size_t)chars * sizeof(wchar_t);
        if (scope == ZhappFsGateway::PermissionFolder)
        {
            std::string utf8;
            if (!wide_to_utf8(record.folder.c_str(), record.folder.size(), &utf8)) goto invalid;
            std::wstring checked;
            if (!absolute_path(utf8, &checked)) goto invalid;
            record.folder = checked;
        }
        else if (chars) goto invalid;
        state->permissions.push_back(record);
    }
    HeapFree(GetProcessHeap(), 0, data);
    return offset == size;
invalid:
    HeapFree(GetProcessHeap(), 0, data);
    state->permissions.clear();
    return false;
}

static void put_permission_u32(std::string *data, unsigned long value)
{
    data->push_back((char)(value & 255));
    data->push_back((char)((value >> 8) & 255));
    data->push_back((char)((value >> 16) & 255));
    data->push_back((char)((value >> 24) & 255));
}

static bool save_permissions_locked(ZhappFsGateway::State *state)
{
    std::string bytes(PERMISSION_FILE_MAGIC);
    std::wstring temporary;
    HANDLE file;
    unsigned long i;
    DWORD written;
    if (!permission_file_path(state) || state->permissions.size() > 1024) return false;
    put_permission_u32(&bytes, (unsigned long)state->permissions.size());
    for (i = 0; i != state->permissions.size(); ++i)
    {
        const PermissionRecord &record = state->permissions[i];
        if (record.folder.size() > 32767 ||
            bytes.size() + 12 + record.folder.size() * sizeof(wchar_t) > MAX_PERMISSION_FILE_BYTES)
            return false;
        put_permission_u32(&bytes, record.access);
        put_permission_u32(&bytes, record.scope);
        put_permission_u32(&bytes, (unsigned long)record.folder.size());
        bytes.append((const char *)record.folder.c_str(), record.folder.size() * sizeof(wchar_t));
    }
    temporary = state->permissionFile;
    temporary.append(L".tmp-");
    {
        wchar_t suffix[32];
        _snwprintf(suffix, sizeof(suffix) / sizeof(suffix[0]) - 1,
                   L"%lu-%lu", (unsigned long)GetCurrentProcessId(),
                   (unsigned long)GetTickCount());
        suffix[(sizeof(suffix) / sizeof(suffix[0])) - 1] = 0;
        temporary.append(suffix);
    }
    file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, 0, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) return false;
    written = 0;
    if (!WriteFile(file, bytes.data(), (DWORD)bytes.size(), &written, 0) ||
        written != (DWORD)bytes.size() || !FlushFileBuffers(file))
    { CloseHandle(file); DeleteFileW(temporary.c_str()); return false; }
    CloseHandle(file);
    if (!MoveFileExW(temporary.c_str(), state->permissionFile.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    { DeleteFileW(temporary.c_str()); return false; }
    return true;
}

static bool fixed_local_drive(const std::wstring &path)
{
    std::wstring plain;
    wchar_t volume[32768];
    bool unc;
    /* Volume identity is prefix-independent; the volume APIs predate \\?\ */
    strip_long_prefix(path, &plain);
    if (!GetVolumePathNameW(plain.c_str(), volume,
                            sizeof(volume) / sizeof(volume[0]))) return false;
    unc = volume[0] == L'\\' && volume[1] == L'\\' &&
          !(volume[2] == L'?' && volume[3] == L'\\');
    return !unc && GetDriveTypeW(volume) == DRIVE_FIXED;
}

static bool permission_record_matches(const PermissionRecord &record,
                                      const std::wstring &path,
                                      unsigned long access)
{
    if (!access_satisfied(record.access, access)) return false;
    if (record.scope == ZhappFsGateway::PermissionAllFixedLocalDrives)
        return fixed_local_drive(path);
#ifdef ZHAPP_FILE_MANAGER
    if (record.scope == ZhappFsGateway::PermissionAllDrives)
        return true;
#endif
    return record.scope == ZhappFsGateway::PermissionFolder &&
           path_is_same_or_child(record.folder, path);
}

static bool permission_allowed_locked(ZhappFsGateway::State *state,
                                      const std::wstring &path,
                                      unsigned long access)
{
    size_t i;
    /* An explicit policy refuses outside-mask requests before consulting
       any grant, so implication inside a record cannot smuggle them. */
    if (state->allowFilter &&
        (!access || (access & ~state->allowMask) != 0)) return false;
    for (i = 0; i != state->permissions.size(); ++i)
    {
        if (state->allowFilter)
        {
            PermissionRecord narrowed = state->permissions[i];
            narrowed.access &= state->allowMask;
            if (permission_record_matches(narrowed, path, access)) return true;
        }
        else if (permission_record_matches(state->permissions[i], path, access))
            return true;
    }
    return false;
}

static bool grant_is_valid(const ZhappFsGateway::PermissionGrant &grant,
                           const std::wstring &path,
                           unsigned long requested,
                           unsigned long requiredScope,
                           PermissionRecord *record)
{
    if ((grant.access & requested) != requested ||
        (requiredScope && grant.scope != requiredScope) ||
        !valid_access(grant.access) || !valid_scope(grant.scope))
        return false;
    record->access = grant.access;
    record->scope = grant.scope;
    if (grant.scope == ZhappFsGateway::PermissionAllFixedLocalDrives)
        return fixed_local_drive(path) && !grant.folderUtf8;
#ifdef ZHAPP_FILE_MANAGER
    if (grant.scope == ZhappFsGateway::PermissionAllDrives)
        return !grant.folderUtf8;
#endif
    if (grant.scope != ZhappFsGateway::PermissionFolder) return false;
    if (!grant.folderUtf8 || !valid_path_text(grant.folderUtf8)) return false;
    if (!absolute_path(grant.folderUtf8, &record->folder)) return false;
    return path_is_same_or_child(record->folder, path);
}

static bool request_permission(ZhappFsGateway::State *state,
                               const std::wstring &path,
                               unsigned long access,
                               unsigned long requiredScope)
{
    ZhappFsGateway::PermissionCallback callback;
    void *context;
    std::wstring display;
    std::string pathUtf8;
    ZhappFsGateway::PermissionRequest request;
    ZhappFsGateway::PermissionGrant grant;
    PermissionRecord record;
    size_t i;
    /* The dialog shows the plain form; folder grants re-normalize through
       absolute_path on the way back, so stored grants stay long-form. */
    strip_long_prefix(path, &display);
    if (!wide_to_utf8(display.c_str(), display.size(), &pathUtf8)) return false;
    EnterCriticalSection(&state->permissionPromptLock);
    EnterCriticalSection(&state->permissionLock);
    if (permission_allowed_locked(state, path, access))
    {
        LeaveCriticalSection(&state->permissionLock);
        LeaveCriticalSection(&state->permissionPromptLock);
        return true;
    }
    callback = state->permissionCallback;
    context = state->permissionContext;
    LeaveCriticalSection(&state->permissionLock);
    if (!callback)
    {
        LeaveCriticalSection(&state->permissionPromptLock);
        return false;
    }
    request.pathUtf8 = pathUtf8.c_str();
    request.access = access;
    request.scope = requiredScope;
    if (!callback(context, &request, &grant) ||
        !grant_is_valid(grant, path, access, requiredScope, &record))
    {
        LeaveCriticalSection(&state->permissionPromptLock);
        return false;
    }
    EnterCriticalSection(&state->permissionLock);
    if (!permission_allowed_locked(state, path, access))
    {
        for (i = 0; i != state->permissions.size(); ++i)
        {
            if (state->permissions[i].scope == record.scope &&
                state->permissions[i].folder == record.folder)
            {
                state->permissions[i].access |= record.access;
                break;
            }
        }
        if (i == state->permissions.size()) state->permissions.push_back(record);
        if (!save_permissions_locked(state))
        {
            LeaveCriticalSection(&state->permissionLock);
            LeaveCriticalSection(&state->permissionPromptLock);
            return false;
        }
    }
    LeaveCriticalSection(&state->permissionLock);
    LeaveCriticalSection(&state->permissionPromptLock);
    return true;
}

#ifdef ZHAPP_FILE_MANAGER
static const char *capability_key(unsigned long access)
{
    if (access == ZhappFsGateway::PermissionRead) return "read";
    if (access == ZhappFsGateway::PermissionWrite) return "write";
    if (access == ZhappFsGateway::PermissionExec) return "exec";
    return "filesystem";
}

static const char *capability_words(unsigned long access)
{
    if (access == ZhappFsGateway::PermissionRead) return "read files";
    if (access == ZhappFsGateway::PermissionWrite) return "change and delete files";
    if (access == ZhappFsGateway::PermissionExec) return "run programs";
    return "use the filesystem";
}

static bool send_permission_error(SOCKET socket, unsigned long access)
{
    std::string message("The application has not been granted the \"");
    std::string body;
    message.append(capability_words(access));
    message.append("\" (");
    message.append(capability_key(access));
    message.append(") capability.");
    body = "{\"error\":{\"code\":\"permission_required\",\"message\":";
    append_json_string(&body, message);
    body.append(",\"capability\":");
    append_json_string(&body, capability_key(access));
    body.append("}}");
    return send_response(socket, 403, "Forbidden",
                         "application/json; charset=utf-8", body);
}
#endif

/* The reply every permission refusal sends; require_permission and the
   recycle batch's per-item check both use it. */
static bool send_permission_denied(SOCKET socket, unsigned long access)
{
#ifdef ZHAPP_FILE_MANAGER
    return send_permission_error(socket, access);
#else
    (void)access;
    return send_error(socket, 403, "Forbidden", "permission_required",
                      "The application has not been granted filesystem permission for this operation.");
#endif
}

static bool require_permission(ZhappFsGateway::State *state, SOCKET socket,
                               const std::wstring &path, unsigned long access)
{
    if (request_permission(state, path, access, 0)) return true;
    send_permission_denied(socket, access);
    return false;
}

#ifdef ZHAPP_FILE_MANAGER
static bool capability_granted(ZhappFsGateway::State *state,
                               unsigned long access)
{
    size_t i;
    bool granted = false;
    EnterCriticalSection(&state->permissionLock);
    if (!state->allowFilter ||
        (access && (access & ~state->allowMask) == 0))
    {
        for (i = 0; i != state->permissions.size(); ++i)
        {
            unsigned long have = state->permissions[i].access;
            if (state->allowFilter) have &= state->allowMask;
            if (access_satisfied(have, access)) { granted = true; break; }
        }
    }
    LeaveCriticalSection(&state->permissionLock);
    return granted;
}

/*
 * Machine-wide capabilities (drives, exec): any grant of the capability
 * counts, whatever its scope.  When nothing is granted yet, the request
 * goes through the normal path against the system volume so interactive
 * prompts, launch flags and test approvals share one flow.
 */
static bool require_capability(ZhappFsGateway::State *state, SOCKET socket,
                               unsigned long access)
{
    wchar_t systemDir[32768];
    wchar_t systemVolume[32768];
    std::wstring root;
    if (capability_granted(state, access)) return true;
    if (!GetSystemDirectoryW(systemDir,
                             sizeof(systemDir) / sizeof(systemDir[0])) ||
        !GetVolumePathNameW(systemDir, systemVolume,
                            sizeof(systemVolume) / sizeof(systemVolume[0])))
    {
        send_permission_error(socket, access);
        return false;
    }
    root.assign(systemVolume, wcslen(systemVolume));
    if (!to_long_path(root, &root))
    {
        send_permission_error(socket, access);
        return false;
    }
    if (request_permission(state, root, access, 0)) return true;
    send_permission_error(socket, access);
    return false;
}
#endif

enum NativeDialogResult
{
    NativeDialogUnavailable = 0,
    NativeDialogCancelled = 1,
    NativeDialogSelected = 2,
    NativeDialogInvalid = 3
};

static int request_native_dialog(ZhappFsGateway::State *state,
                                 unsigned long kind,
                                 const std::string &initialDirectory,
                                 const std::string &suggestedName,
                                 const std::string &filter,
                                 std::string *selectedPath)
{
    ZhappFsGateway::NativeDialogCallback callback;
    void *context;
    ZhappFsGateway::NativeDialogRequest request;
    char selected[32768];
    std::wstring validated;
    trace_stack("request-dialog-entry");
    if (!state || !selectedPath) return NativeDialogUnavailable;
    EnterCriticalSection(&state->permissionLock);
    callback = state->nativeDialogCallback;
    context = state->nativeDialogContext;
    LeaveCriticalSection(&state->permissionLock);
    if (!callback) return NativeDialogUnavailable;
    request.kind = kind;
    request.initialDirectoryUtf8 = initialDirectory.empty() ? 0 : initialDirectory.c_str();
    request.suggestedNameUtf8 = suggestedName.empty() ? 0 : suggestedName.c_str();
    request.filterUtf8 = filter.empty() ? 0 : filter.data();
    request.filterUtf8Length = filter.size();
    selected[0] = 0;
    EnterCriticalSection(&state->nativeDialogPromptLock);
    TRACE_EVENT_DETAIL("dialog-callback-enter", kind == 1 ? "open" : kind == 2 ? "save" : "folder");
    if (!callback(context, &request, selected, sizeof(selected)))
    {
        LeaveCriticalSection(&state->nativeDialogPromptLock);
        return NativeDialogCancelled;
    }
    LeaveCriticalSection(&state->nativeDialogPromptLock);
    if (!valid_path_text(selected) || !absolute_path(std::string(selected), &validated))
        return NativeDialogInvalid;
    selectedPath->assign(selected, strlen(selected));
    return NativeDialogSelected;
}

static bool send_native_dialog_error(SOCKET socket, int result)
{
    if (result == NativeDialogCancelled)
        return send_error(socket, 409, "Conflict", "dialog_cancelled",
                          "The native dialog was cancelled.");
    if (result == NativeDialogInvalid)
        return send_error(socket, 500, "Internal Server Error", "invalid_selected_path",
                          "The native dialog returned an invalid path.");
    return send_error(socket, 501, "Not Implemented", "dialog_unavailable",
                      "Native dialogs are not available.");
}

/* Shared file-range sender for handle_read and the stream route.
   Seeks to offset, then sends count bytes in 32 KB ReadFile/send_all
   chunks. Returns false quietly on seek/read/send failure; the caller
   decides whether headers were already sent (quiet close) or an error
   reply is still possible. */
static bool send_file_range(HANDLE file, unsigned __int64 offset,
                            unsigned __int64 count, SOCKET socket)
{
    LARGE_INTEGER position;
    unsigned __int64 remaining;
    position.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(file, position, 0, FILE_BEGIN))
        return false;
    remaining = count;
    while (remaining)
    {
        char buffer[32768];
        DWORD want = (DWORD)(remaining > sizeof(buffer) ? sizeof(buffer) : remaining);
        DWORD got = 0;
        if (!ReadFile(file, buffer, want, &got, 0) || !got ||
            !send_all(socket, buffer, got))
            return false;
        remaining -= got;
    }
    return true;
}

static bool handle_read(ZhappFsGateway::State *state, SOCKET socket,
                        const std::string &body,
                        const char *initial, size_t initialSize,
                        bool pickerAuthorized)
{
    ParsedJson json;
    std::wstring path;
    HANDLE file;
    LARGE_INTEGER fileSize;
    FILETIME mtime;
    unsigned __int64 offset = 0;
    unsigned __int64 count;
    unsigned __int64 remaining;
    std::string encodedPath;
    char header[1024];
    trace_stack("handle-read-entry");
    if (!parse_json(body, &json) || json.path.empty() || !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request", "A valid absolute path is required.");
    if (!pickerAuthorized &&
        !require_permission(state, socket, path, ZhappFsGateway::PermissionRead)) return false;
    if (json.hasOffset) offset = json.offset;
    file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
    {
        return send_last_error(socket, GetLastError());
    }
    if (!GetFileSizeEx(file, &fileSize) || !GetFileTime(file, 0, 0, &mtime))
    { CloseHandle(file); return send_error(socket, 500, "Internal Server Error", "io_error", "Could not read file metadata."); }
    if ((unsigned __int64)fileSize.QuadPart < offset)
    { CloseHandle(file); return send_error(socket, 416, "Range Not Satisfiable", "invalid_offset", "The offset is past the end of the file."); }
    remaining = (unsigned __int64)fileSize.QuadPart - offset;
    count = json.hasLength ? json.length : remaining;
    if (count > state->options.maxReadBytes)
    { CloseHandle(file); return send_error(socket, 413, "Payload Too Large", "read_limit", "The requested read is too large."); }
    /* length is an upper bound, not a requirement to read beyond EOF. */
    if (count > remaining) count = remaining;
    {
        LARGE_INTEGER position; position.QuadPart = (LONGLONG)offset;
        if (!SetFilePointerEx(file, position, 0, FILE_BEGIN))
        { CloseHandle(file); return send_error(socket, 500, "Internal Server Error", "io_error", "Could not seek the file."); }
    }
    base64url_encode((const unsigned char *)json.path.data(), json.path.size(), &encodedPath);
    _snprintf(header, sizeof(header) - 1,
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %I64u\r\nX-Zhapp-Path: %s\r\nX-Zhapp-Size: %I64u\r\nX-Zhapp-Mtime: %I64u\r\nConnection: close\r\n\r\n",
        count, encodedPath.c_str(), (unsigned __int64)fileSize.QuadPart,
        filetime_unix_ms(mtime));
    header[sizeof(header) - 1] = 0;
    if (!send_all(socket, header, strlen(header))) { CloseHandle(file); return false; }
    if (!send_file_range(file, offset, count, socket)) { CloseHandle(file); return false; }
    CloseHandle(file);
    (void)initial; (void)initialSize;
    return true;
}

static bool handle_write(ZhappFsGateway::State *state, SOCKET socket,
                         const Request &request, const char *initial, size_t initialSize,
                         bool pickerAuthorized, const std::string *responsePath)
{
    std::string encodedPath;
    std::wstring path;
    std::wstring temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    unsigned __int64 written = 0;
    bool replace = !request.writeMode[0] || ascii_equal_ci(request.writeMode, "replace");
    bool append = ascii_equal_ci(request.writeMode, "append");
    std::string response;
    unsigned __int64 finalSize;
    FILETIME finalMtime;
    if (!request.hasContentLength || request.chunked || request.contentLength > state->options.maxWriteBytes)
        return send_error(socket, request.chunked ? 400 : 413, request.chunked ? "Bad Request" : "Payload Too Large",
                          request.chunked ? "chunked_unsupported" : "write_limit",
                          request.chunked ? "Chunked requests are not supported." : "The request body is too large.");
    if (!base64url_decode(request.pathHeader, strlen(request.pathHeader), &encodedPath, 32767) ||
        !valid_path_text(encodedPath) || !absolute_path(encodedPath, &path))
        return send_error(socket, 400, "Bad Request", "invalid_path", "X-Zhapp-Path must contain an absolute UTF-8 path.");
    if (!pickerAuthorized &&
        !require_permission(state, socket, path, ZhappFsGateway::PermissionWrite)) return false;
    if (!replace && !append)
        return send_error(socket, 400, "Bad Request", "invalid_mode", "The write mode must be replace or append.");
    /* Mtime precondition: the client's snapshot must not be older than the file.
       Checked after permission so a doomed request never prompts.  This narrows
       lost-update races; it is not atomic across the later rename (TOCTOU). */
    if (replace && request.hasMtime)
    {
        /* stat_item also reports the size, which this check deliberately
           ignores: a same-mtime size change is not a conflict the contract
           names, so only the timestamp gates the write. */
        unsigned __int64 currentSize;
        FILETIME currentMtime;
        bool isDirectory;
        if (!stat_item(path, &currentSize, &currentMtime, &isDirectory))
        {
            return send_last_error(socket, GetLastError());
        }
        if (isDirectory)
            return send_error(socket, 400, "Bad Request", "not_a_file",
                              "The destination is a directory.");
        {
            /* TEMPORARY diagnostics: one line per gated write so a failing
               chained-save test can be diagnosed from debug.log alone. */
            char detail[160];
            _snprintf(detail, sizeof(detail) - 1,
                      "mode=%s sent=%I64u current=%I64u delta=%I64d",
                      replace ? "replace" : "append",
                      request.mtimeMs, filetime_unix_ms(currentMtime),
                      (__int64)(filetime_unix_ms(currentMtime)) - (__int64)request.mtimeMs);
            detail[sizeof(detail) - 1] = 0;
            TRACE_EVENT_DETAIL("mtime-gate", detail);
        }
        if (filetime_unix_ms(currentMtime) > request.mtimeMs)
            return send_error_with_mtime(socket, 412, "Precondition Failed",
                                         "mtime_mismatch",
                                         "The file was modified after the client's snapshot.",
                                         filetime_unix_ms(currentMtime));
    }
    if (replace)
    {
        std::wstring directory = path;
        size_t slash = directory.find_last_of(L"\\/");
        unsigned long attempt;
        if (slash == std::wstring::npos) return send_error(socket, 400, "Bad Request", "invalid_path", "The destination has no parent directory.");
        directory.erase(slash);
        for (attempt = 0; attempt != 100; ++attempt)
        {
            wchar_t suffix[96];
            _snwprintf(suffix, sizeof(suffix) / sizeof(suffix[0]) - 1,
                       L".zhapp-tmp-%08lx-%08lx-%02lu", GetCurrentProcessId(),
                       GetTickCount(), attempt);
            suffix[(sizeof(suffix) / sizeof(suffix[0])) - 1] = 0;
            temporary = directory;
            if (!temporary.empty() && temporary[temporary.size() - 1] != L'\\') temporary.push_back(L'\\');
            temporary.append(suffix);
            file = CreateFileW(temporary.c_str(), GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, 0);
            if (file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
        }
        if (file == INVALID_HANDLE_VALUE)
            return send_error(socket, 409, "Conflict", "temporary_file", "Could not create an atomic replacement file.");
    }
    else
    {
        file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, 0);
    }
    if (file == INVALID_HANDLE_VALUE)
    {
        if (!temporary.empty()) DeleteFileW(temporary.c_str());
        return send_last_error(socket, GetLastError());
    }
    if (!receive_to_file(socket, initial, initialSize, request.contentLength, file, &written))
    { CloseHandle(file); if (!temporary.empty()) DeleteFileW(temporary.c_str()); return false; }
    if (!FlushFileBuffers(file))
    { CloseHandle(file); if (!temporary.empty()) DeleteFileW(temporary.c_str()); return send_error(socket, 500, "Internal Server Error", "io_error", "Could not flush the file."); }
    CloseHandle(file); file = INVALID_HANDLE_VALUE;
    if (replace && !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    { DeleteFileW(temporary.c_str()); return send_error(socket, 409, "Conflict", "replace_failed", "Could not atomically replace the file."); }
    if (!stat_file(path, &finalSize, &finalMtime))
        return send_error(socket, 500, "Internal Server Error", "io_error", "Could not stat the written file.");
    {
        /* TEMPORARY diagnostics: what the next chained hop will echo back, and
           whether the handle-based stat agrees with the attributes-based stat
           the precondition gate uses. */
        unsigned __int64 attributesSize;
        FILETIME attributesMtime;
        bool attributesIsDirectory;
        char detail[256];
        bool haveAttributes = stat_item(path, &attributesSize, &attributesMtime,
                                        &attributesIsDirectory);
        _snprintf(detail, sizeof(detail) - 1,
                  "mode=%s sent=%I64u handleStat=%I64u attrStat=%I64d size=%I64u",
                  replace ? "replace" : "append",
                  request.hasMtime ? request.mtimeMs : (unsigned __int64)0,
                  filetime_unix_ms(finalMtime),
                  haveAttributes ? (__int64)filetime_unix_ms(attributesMtime) : (__int64)-1,
                  finalSize);
        detail[sizeof(detail) - 1] = 0;
        TRACE_EVENT_DETAIL("mtime-wrote", detail);
    }
    if (responsePath)
    {
        char values[160];
        response = "{\"operation\":\"save\",\"path\":";
        append_json_string(&response, *responsePath);
        response.append(",");
        _snprintf(values, sizeof(values) - 1,
                  "\"bytesWritten\":%I64u,\"size\":%I64u,\"mtime\":%I64u}",
                  written, finalSize, filetime_unix_ms(finalMtime));
        values[sizeof(values) - 1] = 0;
        response.append(values);
    }
    else
    {
        char values[160];
        _snprintf(values, sizeof(values) - 1,
                  "{\"bytesWritten\":%I64u,\"size\":%I64u,\"mtime\":%I64u}",
                  written, finalSize, filetime_unix_ms(finalMtime));
        values[sizeof(values) - 1] = 0;
        response.assign(values, strlen(values));
    }
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

/* The one per-application storage file, served without a permission prompt.
   The server chooses the path and the client never supplies one, which is
   what makes the pickerAuthorized bypass safe here.  The existing read and
   write handlers supply atomic replacement and error mapping. */
static bool handle_storage(ZhappFsGateway::State *state, SOCKET socket,
                           Request &request, const char *initial,
                           size_t initialSize)
{
    std::wstring path;
    if (state->storagePath.empty() || !absolute_path(state->storagePath, &path))
        return send_error(socket, 404, "Not Found", "storage_unavailable",
                          "This application has no storage file.");
    if (ascii_equal_ci(request.method, "GET"))
    {
        WIN32_FILE_ATTRIBUTE_DATA info;
        std::string body("{\"path\":");
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) &&
            (info.nFileSizeHigh || info.nFileSizeLow > MAX_STORAGE_BYTES))
            return send_error(socket, 413, "Payload Too Large", "storage_limit",
                              "The storage file exceeds the 1 MB limit.");
        append_json_string(&body, state->storagePath);
        body.append("}");
        return handle_read(state, socket, body, 0, 0, true);
    }
    if (ascii_equal_ci(request.method, "PUT"))
    {
        std::string encoded;
        if (request.hasContentLength && request.contentLength > MAX_STORAGE_BYTES)
            return send_error(socket, 413, "Payload Too Large", "storage_limit",
                              "The request body exceeds the 1 MB storage limit.");
        base64url_encode((const unsigned char *)state->storagePath.data(),
                         state->storagePath.size(), &encoded);
        /* Discard any client-supplied destination, mode, or mtime precondition. */
        memset(request.pathHeader, 0, sizeof(request.pathHeader));
        strncpy(request.pathHeader, encoded.c_str(), sizeof(request.pathHeader) - 1);
        request.writeMode[0] = 0;
        request.hasMtime = false;
        return handle_write(state, socket, request, initial, initialSize, true, 0);
    }
    return send_error(socket, 405, "Method Not Allowed", "method_not_allowed",
                      "Use GET or PUT for storage.");
}

/*
 * Authenticated programmatic clipboard text, in both directions, with no
 * focus or gesture requirement -- the desktop-application behavior the
 * browser clipboard API cannot provide to a background page.  Bearer token
 * is still required; there is deliberately no permission prompt and no
 * per-format negotiation.  CF_UNICODETEXT only; images are out of scope.
 * One global lock serializes worker threads against each other (and the
 * tray copy path) so a concurrent get/set cannot interleave
 * OpenClipboard/EmptyClipboard windows.
 */
static CRITICAL_SECTION clipboardLock;
static bool clipboardLockInitialized = false;

/* Process-lifetime lock: constructed at CRT startup, single-threaded, so no
   racy lazy init when the first two worker threads arrive together. */
struct ClipboardLockInit
{
    ClipboardLockInit()
    {
        InitializeCriticalSection(&clipboardLock);
        clipboardLockInitialized = true;
    }
};
static ClipboardLockInit clipboardLockInit;

static void ensure_clipboard_lock(void)
{
    /* No-op guard: the global initializer above owns initialization. */
    (void)clipboardLockInitialized;
    (void)clipboardLock;
}

static bool open_clipboard_retry(void)
{
    int attempt;
    for (attempt = 0; attempt != 8; ++attempt)
    {
        if (OpenClipboard(NULL)) return true;
        if (GetLastError() != ERROR_ACCESS_DENIED) return false;
        Sleep(25);
    }
    return false;
}

static bool handle_clipboard_text(ZhappFsGateway::State *state, SOCKET socket,
                                  const Request &request, const char *initial,
                                  size_t initialSize)
{
    (void)state;
    ensure_clipboard_lock();
    if (ascii_equal_ci(request.method, "GET"))
    {
        HGLOBAL handle;
        const wchar_t *locked;
        SIZE_T bytes;
        size_t chars;
        std::string utf8;
        bool ok = false;
        EnterCriticalSection(&clipboardLock);
        if (!open_clipboard_retry())
        {
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 409, "Conflict", "clipboard_busy",
                              "The clipboard is in use by another application.");
        }
        if (!IsClipboardFormatAvailable(CF_UNICODETEXT))
        {
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 404, "Not Found", "clipboard_empty",
                              "The clipboard does not contain text.");
        }
        handle = GetClipboardData(CF_UNICODETEXT);
        if (!handle)
        {
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not read clipboard data.");
        }
        locked = (const wchar_t *)GlobalLock(handle);
        if (!locked)
        {
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not lock clipboard data.");
        }
        bytes = GlobalSize(handle);
        chars = bytes / sizeof(wchar_t);
        /* Trim the NUL terminator the clipboard guarantees. */
        while (chars && !locked[chars - 1]) --chars;
        ok = wide_to_utf8_large(locked, chars, &utf8);
        GlobalUnlock(handle);
        CloseClipboard();
        LeaveCriticalSection(&clipboardLock);
        if (!ok)
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not decode clipboard text.");
        if (utf8.size() > MAX_DEFAULT_WRITE)
            return send_error(socket, 413, "Payload Too Large", "body_limit",
                              "The clipboard text is too large.");
        return send_response(socket, 200, "OK", "text/plain; charset=utf-8", utf8);
    }
    if (ascii_equal_ci(request.method, "PUT"))
    {
        std::string body;
        std::wstring wide;
        HGLOBAL memory;
        wchar_t *destination;
        SIZE_T bytes;
        char values[64];
        std::string response;
        if (!request.hasContentLength || request.chunked)
            return send_error(socket, request.chunked ? 400 : 413,
                              request.chunked ? "Bad Request" : "Payload Too Large",
                              request.chunked ? "chunked_unsupported" : "body_limit",
                              request.chunked ? "Chunked requests are not supported."
                                              : "A Content-Length header is required.");
        if (request.contentLength > MAX_DEFAULT_WRITE)
            return send_error(socket, 413, "Payload Too Large", "body_limit",
                              "The request body is too large.");
        if (!receive_body(socket, initial, initialSize, request.contentLength, &body))
            return send_error(socket, 400, "Bad Request", "invalid_body",
                              "A clipboard text body is required.");
        if (!utf8_to_wide_large(body, &wide))
            return send_error(socket, 400, "Bad Request", "invalid_utf8",
                              "The clipboard text is not valid UTF-8.");
        bytes = (SIZE_T)(wide.size() + 1) * sizeof(wchar_t);
        EnterCriticalSection(&clipboardLock);
        if (!open_clipboard_retry())
        {
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 409, "Conflict", "clipboard_busy",
                              "The clipboard is in use by another application.");
        }
        EmptyClipboard();
        memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!memory)
        {
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not allocate clipboard memory.");
        }
        destination = (wchar_t *)GlobalLock(memory);
        if (!destination)
        {
            GlobalFree(memory);
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not lock clipboard memory.");
        }
        if (!wide.empty())
            CopyMemory(destination, wide.c_str(), wide.size() * sizeof(wchar_t));
        destination[wide.size()] = 0;
        GlobalUnlock(memory);
        if (!SetClipboardData(CF_UNICODETEXT, memory))
        {
            GlobalFree(memory);
            CloseClipboard();
            LeaveCriticalSection(&clipboardLock);
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "Could not set clipboard data.");
        }
        /* Ownership passes to the OS on success; do not free. */
        CloseClipboard();
        LeaveCriticalSection(&clipboardLock);
        _snprintf(values, sizeof(values) - 1, "{\"bytesWritten\":%u}",
                  (unsigned)body.size());
        values[sizeof(values) - 1] = 0;
        response.assign(values, strlen(values));
        return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                             response);
    }
    return send_error(socket, 405, "Method Not Allowed", "method_not_allowed",
                      "Use GET or PUT for clipboard text.");
}

static bool handle_native_open(ZhappFsGateway::State *state, SOCKET socket,
                               const std::string &body)
{
    ParsedJson json;
    std::string selected;
    std::string readBody;
    int result;
    trace_stack("native-open-entry");
    if (!parse_json(body, &json) || !valid_dialog_filter(json.filter))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A JSON dialog request with a valid filter is required.");
    result = request_native_dialog(state, ZhappFsGateway::NativeDialogOpenFile,
                                   json.directory,
                                   json.name, json.filter, &selected);
    if (result != NativeDialogSelected) return send_native_dialog_error(socket, result);
    readBody = "{\"path\":";
    append_json_string(&readBody, selected);
    readBody.append("}");
    trace_stack("native-open-pre-read");
    return handle_read(state, socket, readBody, 0, 0, true);
}

static bool handle_native_folder(ZhappFsGateway::State *state, SOCKET socket,
                                 const std::string &body)
{
    ParsedJson json;
    std::string selected;
    std::wstring path;
    DWORD attributes;
    std::string response;
    int result;
    if (!parse_json(body, &json))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A JSON dialog request is required.");
    result = request_native_dialog(state, ZhappFsGateway::NativeDialogPickFolder,
                                   json.directory,
                                   "", "", &selected);
    if (result != NativeDialogSelected) return send_native_dialog_error(socket, result);
    if (!absolute_path(selected, &path))
        return send_error(socket, 400, "Bad Request", "invalid_selected_path",
                          "The selected folder path is invalid.");
    attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return send_error(socket, 409, "Conflict", "selected_not_directory",
                          "The selected path is not a directory.");
    if (path_has_reparse_ancestor(path, true))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "The selected folder contains a reparse point.");
    response = "{\"operation\":\"folder\",\"path\":";
    append_json_string(&response, selected);
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

static bool decode_dialog_hint(const char *encoded, std::string *decoded)
{
    std::wstring wide;
    if (!encoded || !encoded[0])
    {
        decoded->clear();
        return true;
    }
    return base64url_decode(encoded, strlen(encoded), decoded, 32767) &&
           utf8_to_wide(*decoded, &wide);
}

static bool handle_native_save(ZhappFsGateway::State *state, SOCKET socket,
                               Request &request, const char *initial,
                               size_t initialSize)
{
    std::string directory;
    std::string name;
    std::string filter;
    std::string selected;
    std::string encodedPath;
    int result;
    if (!request.hasContentLength || request.chunked ||
        request.contentLength > state->options.maxWriteBytes)
        return send_error(socket, request.chunked ? 400 : 413,
                          request.chunked ? "Bad Request" : "Payload Too Large",
                          request.chunked ? "chunked_unsupported" : "write_limit",
                          request.chunked ? "Chunked requests are not supported." :
                          "The request body is too large.");
    if (!decode_dialog_hint(request.dialogDirectory, &directory) ||
        !decode_dialog_hint(request.dialogName, &name) ||
        !decode_dialog_hint(request.dialogFilter, &filter) ||
        !valid_dialog_filter(filter))
        return send_error(socket, 400, "Bad Request", "invalid_dialog_hint",
                          "Native dialog hints must be base64url-encoded UTF-8 with a valid filter.");
    result = request_native_dialog(state, ZhappFsGateway::NativeDialogSaveFile,
                                   directory, name, filter, &selected);
    if (result != NativeDialogSelected) return send_native_dialog_error(socket, result);
    base64url_encode((const unsigned char *)selected.data(), selected.size(), &encodedPath);
    memset(request.pathHeader, 0, sizeof(request.pathHeader));
    strncpy(request.pathHeader, encodedPath.c_str(), sizeof(request.pathHeader) - 1);
    request.pathHeader[sizeof(request.pathHeader) - 1] = 0;
    strncpy(request.writeMode, "replace", sizeof(request.writeMode) - 1);
    request.writeMode[sizeof(request.writeMode) - 1] = 0;
    /* A freshly picked file carries no client snapshot; drop any precondition. */
    request.hasMtime = false;
    return handle_write(state, socket, request, initial, initialSize, true, &selected);
}

static bool handle_mkdir(ZhappFsGateway::State *state, SOCKET socket,
                         const std::string &body)
{
    ParsedJson json;
    std::wstring path;
    std::wstring parent;
    DWORD attributes;
    DWORD error;
    std::string response;
    if (!parse_json(body, &json) || json.path.empty() ||
        !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A valid absolute path is required.");
    if (!require_permission(state, socket, path, ZhappFsGateway::PermissionWrite)) return false;
    attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES)
        return send_error(socket, 409, "Conflict", "destination_exists",
                          "The destination path already exists.");
    error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
    {
        return send_last_error(socket, error);
    }
    if (!parent_path(path, &parent))
        return send_error(socket, 400, "Bad Request", "invalid_path",
                          "The path has no parent directory.");
    attributes = GetFileAttributesW(parent.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return send_error(socket, 404, "Not Found", "parent_not_found",
                              "The parent directory was not found.");
        {
            return send_last_error(socket, error);
        }
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return send_error(socket, 409, "Conflict", "parent_not_directory",
                          "The parent path is not a directory.");
    if (path_has_reparse_ancestor(parent, true))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "The parent directory is a reparse point.");
    if (!CreateDirectoryW(path.c_str(), 0))
    {
        error = GetLastError();
        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
            return send_error(socket, 409, "Conflict", "destination_exists",
                              "The directory already exists.");
        if (error == ERROR_PATH_NOT_FOUND)
            return send_error(socket, 404, "Not Found", "parent_not_found",
                              "The parent directory was not found.");
        {
            return send_last_error(socket, error);
        }
    }
    response = "{\"operation\":\"mkdir\",\"path\":";
    append_json_string(&response, json.path);
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

static bool handle_move(ZhappFsGateway::State *state, SOCKET socket,
                        const std::string &body)
{
    ParsedJson json;
    std::wstring source;
    std::wstring destination;
    std::wstring destinationParent;
    DWORD sourceAttributes;
    DWORD destinationAttributes;
    DWORD destinationParentAttributes;
    DWORD error;
    unsigned __int64 size;
    FILETIME mtime;
    bool destinationIsDirectory;
    std::string response;

    if (!parse_json(body, &json) || json.source.empty() ||
        json.destination.empty() || !absolute_path(json.source, &source) ||
        !absolute_path(json.destination, &destination))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "Absolute source and destination paths are required.");
    if (!require_permission(state, socket, source, ZhappFsGateway::PermissionWrite) ||
        !require_permission(state, socket, destination, ZhappFsGateway::PermissionWrite))
        return false;

    sourceAttributes = GetFileAttributesW(source.c_str());
    if (sourceAttributes == INVALID_FILE_ATTRIBUTES)
    {
        return send_last_error(socket, GetLastError());
    }
    if (sourceAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "Reparse points are not supported for mutations.");
    if (path_has_reparse_ancestor(source, false))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "A source path component is a reparse point.");
    if (path_is_same_or_child(source, destination))
        return send_error(socket, 409, "Conflict", "destination_inside_source",
                          "The destination cannot be the source or one of its children.");
    if (!parent_path(destination, &destinationParent))
        return send_error(socket, 400, "Bad Request", "invalid_path",
                          "The destination has no parent directory.");
    destinationParentAttributes = GetFileAttributesW(destinationParent.c_str());
    if (destinationParentAttributes == INVALID_FILE_ATTRIBUTES)
    {
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return send_error(socket, 404, "Not Found", "parent_not_found",
                              "The destination parent directory was not found.");
        {
            return send_last_error(socket, error);
        }
    }
    if (!(destinationParentAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return send_error(socket, 409, "Conflict", "parent_not_directory",
                          "The destination parent path is not a directory.");
    if (path_has_reparse_ancestor(destinationParent, true))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "A destination path component is a reparse point.");

    destinationAttributes = GetFileAttributesW(destination.c_str());
    if (destinationAttributes != INVALID_FILE_ATTRIBUTES)
    {
        if (destinationAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                              "Reparse points are not supported for mutations.");
        if (((sourceAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) !=
            ((destinationAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
            return send_error(socket, 409, "Conflict", "destination_type",
                              "The source and destination must both be files or both be directories.");
        if (!json.overwrite)
            return send_error(socket, 409, "Conflict", "destination_exists",
                              "The destination already exists; set overwrite to true.");
    }
    else
    {
        error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        {
            return send_last_error(socket, error);
        }
    }

    if (!same_volume(source, destination))
        return send_error(socket, 409, "Conflict", "cross_volume",
                          "Move does not support cross-volume paths.");
    {
        DWORD flags = MOVEFILE_WRITE_THROUGH;
        if (json.overwrite) flags |= MOVEFILE_REPLACE_EXISTING;
        if (!MoveFileExW(source.c_str(), destination.c_str(), flags))
        {
            return send_last_error(socket, GetLastError());
        }
    }

    if (!stat_item(destination, &size, &mtime, &destinationIsDirectory))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The operation succeeded but the destination could not be inspected.");
    response = "{\"operation\":";
    append_json_string(&response, "move");
    response.append(",\"source\":");
    append_json_string(&response, json.source);
    response.append(",\"destination\":");
    append_json_string(&response, json.destination);
    response.append(",\"metadata\":{\"size\":");
    append_format(&response, "%I64u", size);
    response.append(",\"mtime\":");
    append_format(&response, "%I64u", filetime_unix_ms(mtime));
    response.append("}}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

/*
 * Streaming copy. Pre-stream HTTP errors cover only cheap pre-walk facts:
 * one source stat, the destination parent and existing-destination checks,
 * and the usual 403/409s. Everything found by touching the tree streams:
 * per-entry failures warn and never abort, and only a dead volume or a
 * dead client ends the stream with {type:error} and no end record. A
 * reparse-point source is skipped in-stream (warned, destination untouched),
 * never refused; reparse ancestors stay a pre-stream refusal since writing
 * through a junction would follow it.
 */
static bool handle_copy(ZhappFsGateway::State *state, SOCKET socket,
                        const std::string &body)
{
    ParsedJson json;
    std::wstring source;
    std::wstring destination;
    std::wstring destinationParent;
    DWORD sourceAttributes;
    DWORD destinationAttributes;
    DWORD destinationParentAttributes;
    DWORD error;
    unsigned __int64 sourceSize = 0;
    FILETIME sourceMtime;
    bool sourceIsDirectory = false;
    bool probeIsDirectory = false;
    MutationWalk walk(socket);

    if (!parse_json(body, &json) || json.source.empty() ||
        json.destination.empty() || !absolute_path(json.source, &source) ||
        !absolute_path(json.destination, &destination))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "Absolute source and destination paths are required.");
    if (!require_permission(state, socket, source, ZhappFsGateway::PermissionRead) ||
        !require_permission(state, socket, destination, ZhappFsGateway::PermissionWrite))
        return false;

    sourceAttributes = GetFileAttributesW(source.c_str());
    if (sourceAttributes == INVALID_FILE_ATTRIBUTES)
    {
        return send_last_error(socket, GetLastError());
    }
    if (path_has_reparse_ancestor(source, false))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "A source path component is a reparse point.");
    if (path_is_same_or_child(source, destination))
        return send_error(socket, 409, "Conflict", "destination_inside_source",
                          "The destination cannot be the source or one of its children.");
    if (!parent_path(destination, &destinationParent))
        return send_error(socket, 400, "Bad Request", "invalid_path",
                          "The destination has no parent directory.");
    destinationParentAttributes = GetFileAttributesW(destinationParent.c_str());
    if (destinationParentAttributes == INVALID_FILE_ATTRIBUTES)
    {
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return send_error(socket, 404, "Not Found", "parent_not_found",
                              "The destination parent directory was not found.");
        {
            return send_last_error(socket, error);
        }
    }
    if (!(destinationParentAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return send_error(socket, 409, "Conflict", "parent_not_directory",
                          "The destination parent path is not a directory.");
    if (path_has_reparse_ancestor(destinationParent, true))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "A destination path component is a reparse point.");

    sourceIsDirectory = (sourceAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    destinationAttributes = GetFileAttributesW(destination.c_str());
    if (destinationAttributes != INVALID_FILE_ATTRIBUTES)
    {
        if (destinationAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                              "Reparse points are not supported for mutations.");
        if (sourceIsDirectory !=
            ((destinationAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
            return send_error(socket, 409, "Conflict", "destination_type",
                              "The source and destination must both be files or both be directories.");
        if (!json.overwrite)
            return send_error(socket, 409, "Conflict", "destination_exists",
                              "The destination already exists; set overwrite to true.");
    }
    else
    {
        error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        {
            return send_last_error(socket, error);
        }
    }

    if (sourceAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        if (!send_stream_headers(socket)) return false;
        if (!mutation_warn(&walk, "reparse_point_skipped", source,
                           "Reparse points are not copied.")) return false;
        return send_mutation_end(socket, "copy", json.source,
                                 json.destination.c_str(),
                                 walk.entries, walk.skipped, walk.bytes);
    }

    if (!sourceIsDirectory)
    {
        const char *code;
        const char *message;
        if (!stat_item(source, &sourceSize, &sourceMtime, &probeIsDirectory))
        {
            return send_last_error(socket, GetLastError());
        }
        if (!send_stream_headers(socket)) return false;
        if (!CopyFileW(source.c_str(), destination.c_str(),
                       json.overwrite ? FALSE : TRUE))
        {
            error = GetLastError();
            warning_for_error(error, &code, &message);
            if (!mutation_warn(&walk, code, source, message)) return false;
        }
        else
        {
            walk.entries = 1;
            walk.bytes = sourceSize;
        }
        return send_mutation_end(socket, "copy", json.source,
                                 json.destination.c_str(),
                                 walk.entries, walk.skipped, walk.bytes);
    }

    /* The destination root is setup, not tree work: without it no entry
       could proceed, so it is created before the stream starts. */
    if (destinationAttributes == INVALID_FILE_ATTRIBUTES &&
        !CreateDirectoryW(destination.c_str(), 0))
    {
        return send_last_error(socket, GetLastError());
    }
    if (!send_stream_headers(socket)) return false;
    if (!copy_tree_streaming(&walk, source, destination, json.overwrite))
        return false;
    return send_mutation_end(socket, "copy", json.source,
                             json.destination.c_str(),
                             walk.entries, walk.skipped, walk.bytes);
}

static bool registry_dword_is_one(HKEY root, const wchar_t *subkey,
                                  const wchar_t *value)
{
    HKEY key;
    DWORD data;
    DWORD size = sizeof(data);
    DWORD type;
    LONG result;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;
    result = RegQueryValueExW(key, value, 0, &type, (BYTE *)&data, &size);
    RegCloseKey(key);
    return result == ERROR_SUCCESS && type == REG_DWORD && data == 1;
}

/*
 * Recycle must never silently become a permanent delete on volumes with no
 * Recycle Bin.  This pre-check is independent of whichever API does the
 * recycling: the bin folder must exist at the volume root (resolved through
 * the volume GUID), and neither the per-volume nor the global NukeOnDelete
 * setting nor the NoRecycleFiles policy may disable it.  Anything
 * undecidable fails closed.
 */
static bool recycle_bin_available(const std::wstring &path)
{
    std::wstring plain;
    wchar_t volumeRoot[32768];
    wchar_t volumeName[64];
    wchar_t binPath[32768];
    size_t nameLength;
    /* No SUBST resolution: a SUBST letter has no bin of its own, and
       GetVolumePathNameW fails on SUBST paths, which fails closed here. */
    strip_long_prefix(path, &plain);
    if (!GetVolumePathNameW(plain.c_str(), volumeRoot,
                            sizeof(volumeRoot) / sizeof(volumeRoot[0])) ||
        !volumeRoot[0])
        return false;
    if (GetVolumeNameForVolumeMountPointW(volumeRoot, volumeName,
                                          sizeof(volumeName) / sizeof(volumeName[0])) &&
        (nameLength = wcslen(volumeName)) > 5 &&
        !wcsncmp(volumeName, L"\\\\?\\", 4) &&
        volumeName[nameLength - 1] == L'\\' &&
        nameLength + 13 < sizeof(binPath) / sizeof(binPath[0]))
    {
        wchar_t subkey[256];
        static const wchar_t bucket[] =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\";
        size_t innerLength = nameLength - 5;
        if (innerLength >= sizeof(subkey) / sizeof(subkey[0]) -
                           sizeof(bucket) / sizeof(bucket[0]))
            return false;
        wcsncpy(binPath, volumeName, sizeof(binPath) / sizeof(binPath[0]) - 1);
        binPath[sizeof(binPath) / sizeof(binPath[0]) - 1] = 0;
        wcscat(binPath, L"$Recycle.Bin");
        if (GetFileAttributesW(binPath) == INVALID_FILE_ATTRIBUTES)
            return false;
        wcsncpy(subkey, bucket, sizeof(subkey) / sizeof(subkey[0]) - 1);
        subkey[sizeof(subkey) / sizeof(subkey[0]) - 1] = 0;
        wcsncat(subkey, volumeName + 4, innerLength);
        if (registry_dword_is_one(HKEY_CURRENT_USER, subkey, L"NukeOnDelete"))
            return false;
    }
    else
    {
        /* No volume identity (UNC shares): only the bin folder decides. */
        size_t rootLength = wcslen(volumeRoot);
        if (rootLength + 14 >= sizeof(binPath) / sizeof(binPath[0]))
            return false;
        wcsncpy(binPath, volumeRoot, sizeof(binPath) / sizeof(binPath[0]) - 1);
        binPath[sizeof(binPath) / sizeof(binPath[0]) - 1] = 0;
        if (rootLength && binPath[rootLength - 1] != L'\\' &&
            binPath[rootLength - 1] != L'/')
            wcscat(binPath, L"\\");
        wcscat(binPath, L"$Recycle.Bin");
        if (GetFileAttributesW(binPath) == INVALID_FILE_ATTRIBUTES)
            return false;
    }
    if (registry_dword_is_one(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket",
                              L"NukeOnDelete") ||
        registry_dword_is_one(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                              L"NoRecycleFiles"))
        return false;
    return true;
}

#ifdef ZHAPP_FILE_MANAGER
/* Gateway-side record of a shell mutation: what the shell reported, and
   whether the reply write reported success. A client that timed out has
   already left, and a write can "succeed" into the OS buffer without the
   client reading it, so the outcome line is the part to trust; the reply
   line only rules out an obvious send failure. */
static void trace_mutation_outcome(const char *op, int outcome, long status)
{
    char detail[96];
    _snprintf(detail, sizeof(detail) - 1, "%s outcome=%d status=0x%08lx",
              op, outcome, (unsigned long)status);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("mutation-outcome", detail);
}

static bool trace_mutation_reply(const char *op, bool sent)
{
    char detail[64];
    _snprintf(detail, sizeof(detail) - 1, "%s %s", op,
              sent ? "sent" : "send-failed");
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("mutation-reply", detail);
    return sent;
}
#endif

/* Whole-call stopwatch: ms since a QueryPerformanceCounter reading. */
static unsigned long elapsed_ms_since(const LARGE_INTEGER &from)
{
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&now);
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
        return 0;
    return (unsigned long)(((now.QuadPart - from.QuadPart) * 1000) /
                           frequency.QuadPart);
}

/* send_error with the batch index in front of the message ("paths[2]: ..."). */
static bool send_item_error(SOCKET socket, size_t index, int status,
                            const char *reason, const char *code,
                            const char *message)
{
    char prefix[32];
    std::string text;
    _snprintf(prefix, sizeof(prefix) - 1, "paths[%lu]: ", (unsigned long)index);
    prefix[sizeof(prefix) - 1] = 0;
    text = prefix;
    text.append(message);
    return send_error(socket, status, reason, code, text.c_str());
}

/* The "error" member of one failed result in a batch response. */
static void append_batch_error(std::string *out, const char *code,
                               const char *message, bool haveHresult,
                               unsigned __int64 hresult)
{
    out->append(",\"error\":{\"code\":");
    append_json_string(out, code);
    out->append(",\"message\":");
    append_json_string(out, message);
    if (haveHresult)
    {
        out->append(",\"hresult\":");
        append_format(out, "%I64u", hresult);
    }
    out->append("}");
}

/* 200 with hostMs (the whole-call time, read just before the send). */
static bool send_recycle_results(SOCKET socket, const LARGE_INTEGER &t0,
                                 const std::string &results)
{
    std::string response("{\"operation\":\"recycle\",\"hostMs\":");
    append_format(&response, "%lu", elapsed_ms_since(t0));
    response.append(",\"results\":[");
    response.append(results);
    response.append("]}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}

#ifdef ZHAPP_FILE_MANAGER
static void trace_recycle_batch(unsigned long n, unsigned long failed,
                                unsigned long hostMs)
{
    char detail[96];
    _snprintf(detail, sizeof(detail) - 1, "recycle n=%lu failed=%lu hostMs=%lu",
              n, failed, hostMs);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("mutation-outcome", detail);
}

/* queue = wait for the shell thread (gateway wall time around the shell call
   minus the work function's own time); work and perform come from the shell
   thread's GetTickCount, so they are coarse by about 15 ms. */
static void trace_recycle_timing(unsigned long n, unsigned long validateMs,
                                 unsigned long queueMs,
                                 const ZhappRecycleTiming &timing,
                                 unsigned long classifyMs,
                                 unsigned long totalMs)
{
    char detail[192];
    _snprintf(detail, sizeof(detail) - 1,
              "recycle n=%lu validate=%lu queue=%lu work=%lu perform=%lu classify=%lu total=%lu",
              n, validateMs, queueMs, (unsigned long)timing.workMs,
              (unsigned long)timing.performMs, classifyMs, totalMs);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("recycle-timing", detail);
}
#endif

static bool handle_recycle_batch(ZhappFsGateway::State *state, SOCKET socket,
                                 const std::string &body,
                                 const LARGE_INTEGER &t0)
{
    ParsedJson json;
    std::vector<std::wstring> sources;
    std::string items;
    size_t count;
    size_t i;
    size_t j;

    /* Batch only: the old single-item bodies (source, path) are rejected. */
    if (!parse_json(body, &json) || !json.path.empty() ||
        !json.source.empty() || json.paths.empty())
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A non-empty paths array of absolute paths is required.");
    count = json.paths.size();
    if (count > MAX_RECYCLE_PATHS)
        return send_error(socket, 413, "Payload Too Large", "recycle_limit",
                          "Too many paths were requested.");
    for (i = 0; i != count; ++i) sources.push_back(std::wstring());
    for (i = 0; i != count; ++i)
        if (json.paths[i].empty() || !absolute_path(json.paths[i], &sources[i]))
            return send_item_error(socket, i, 400, "Bad Request",
                                   "invalid_request",
                                   "An absolute path is required.");
    /* Duplicates, and a path inside another path of the batch (the shell
       would recycle the parent and then fail the child), before any
       permission prompt or shell work. */
    for (j = 1; j < count; ++j)
        for (i = 0; i != j; ++i)
        {
            bool jInsideI = path_is_same_or_child(sources[i], sources[j]);
            bool iInsideJ = path_is_same_or_child(sources[j], sources[i]);
            if (jInsideI && iInsideJ)
                return send_item_error(socket, j, 400, "Bad Request",
                                       "invalid_request",
                                       "Duplicate path in the batch.");
            if (jInsideI || iInsideJ)
                return send_item_error(socket, j, 400, "Bad Request",
                                       "invalid_request",
                                       "Path is nested inside another path of the batch.");
        }
    /* All-or-nothing validation, per item in request order, before any shell
       work: the first failing item fails the whole request and nothing is
       touched. */
    for (i = 0; i != count; ++i)
    {
        DWORD attributes;
        if (!request_permission(state, sources[i],
                                ZhappFsGateway::PermissionWrite, 0))
        {
            send_permission_denied(socket, ZhappFsGateway::PermissionWrite);
            return false;
        }
        attributes = GetFileAttributesW(sources[i].c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(GetLastError(), &status, &reason, &code,
                                       &message);
            return send_item_error(socket, i, status, reason, code, message);
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            path_has_reparse_ancestor(sources[i], false))
            return send_item_error(socket, i, 400, "Bad Request",
                                   "reparse_unsupported",
                                   "Reparse points are not supported for recycle.");
        if (!recycle_bin_available(sources[i]))
            return send_item_error(socket, i, 409, "Conflict",
                                   "no_recycle_bin",
                                   "This volume has no Recycle Bin; the item was not deleted.");
    }

#ifdef ZHAPP_FILE_MANAGER
    {
        std::vector<std::wstring> shellPaths;
        std::vector<ZhappRecycleResult> recycled;
        ZhappRecycleTiming timing;
        LARGE_INTEGER shellStart;
        LARGE_INTEGER classifyStart;
        unsigned long validateMs = elapsed_ms_since(t0);
        unsigned long shellCallMs;
        unsigned long queueMs;
        unsigned long classifyMs;
        unsigned long failed = 0;
        /* The shell namespace predates \\?\; it gets the plain form. */
        for (i = 0; i != count; ++i) shellPaths.push_back(std::wstring());
        for (i = 0; i != count; ++i) strip_long_prefix(sources[i], &shellPaths[i]);
        QueryPerformanceCounter(&shellStart);
        if (!ZhappShellRecycleBatch(shellPaths, &recycled, &timing))
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The items could not be recycled.");
        shellCallMs = elapsed_ms_since(shellStart);
        queueMs = shellCallMs > timing.workMs ? shellCallMs - timing.workMs : 0;
        QueryPerformanceCounter(&classifyStart);
        for (i = 0; i != count; ++i)
        {
            const ZhappRecycleResult &outcome = recycled[i];
            unsigned __int64 hresult =
                (unsigned __int64)(unsigned long)outcome.status;
            std::string item("{\"source\":");
            append_json_string(&item, json.paths[i]);
            if (outcome.outcome == ZhappRecycleOk)
            {
                std::string binId;
                if (wide_to_utf8(outcome.binId.c_str(), outcome.binId.size(),
                                 &binId))
                {
                    item.append(",\"id\":");
                    append_json_string(&item, binId);
                }
                else
                {
                    ++failed;
                    append_batch_error(&item, "encoding_error",
                                       "The recycled item could not be identified.",
                                       false, 0);
                }
            }
            else
            {
                ++failed;
                trace_mutation_outcome("recycle", (int)outcome.outcome,
                                       (long)outcome.status);
                if (outcome.outcome == ZhappRecycleCancelled)
                    append_batch_error(&item, "recycle_cancelled",
                                       "The path was not recycled.", true,
                                       hresult);
                else if (outcome.outcome == ZhappRecycleNotConfirmed)
                    append_batch_error(&item, "not_recycled",
                                       "The item is gone but did not reach the Recycle Bin; it may have been permanently deleted.",
                                       true, hresult);
                else
                    append_batch_error(&item, "shell_error",
                                       "The shell operation failed.", true,
                                       hresult);
            }
            item.append("}");
            if (i) items.append(",");
            items.append(item);
        }
        classifyMs = elapsed_ms_since(classifyStart);
        trace_recycle_timing((unsigned long)count, validateMs, queueMs, timing,
                             classifyMs, elapsed_ms_since(t0));
        trace_recycle_batch((unsigned long)count, failed, elapsed_ms_since(t0));
        return trace_mutation_reply("recycle",
            send_recycle_results(socket, t0, items));
    }
#else
    /* Plain builds have no shell worker and no batching: same request and
       response shape, one SHFileOperationW per item. */
    for (i = 0; i != count; ++i)
    {
        std::wstring shellPath;
        SHFILEOPSTRUCTW operation;
        int result;
        std::string item("{\"source\":");
        append_json_string(&item, json.paths[i]);
        /* SHFileOperationW predates \\?\; the shell gets the plain form. */
        strip_long_prefix(sources[i], &shellPath);
        shellPath.push_back(L'\0');
        shellPath.push_back(L'\0');
        memset(&operation, 0, sizeof(operation));
        operation.wFunc = FO_DELETE;
        operation.pFrom = shellPath.c_str();
        operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI;
        result = SHFileOperationW(&operation);
        if (result != 0 || operation.fAnyOperationsAborted)
        {
            DWORD error = result != 0 ? (DWORD)result : ERROR_CANCELLED;
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(error, &status, &reason, &code, &message);
            if (result == ERROR_CANCELLED || operation.fAnyOperationsAborted)
            {
                code = "recycle_cancelled";
                message = "The path was not recycled.";
            }
            append_batch_error(&item, code, message, false, 0);
        }
        item.append("}");
        if (i) items.append(",");
        items.append(item);
    }
    return send_recycle_results(socket, t0, items);
#endif
}

/* POST /recycle: batch only.  The whole call is timed from entry (before the
   JSON parse) on every exit path, errors included. */
static bool handle_recycle(ZhappFsGateway::State *state, SOCKET socket,
                           const std::string &body)
{
    LARGE_INTEGER t0;
    bool sent;
    QueryPerformanceCounter(&t0);
    sent = handle_recycle_batch(state, socket, body, t0);
#ifdef ZHAPP_FILE_MANAGER
    {
        char detail[64];
        _snprintf(detail, sizeof(detail) - 1, "recycle sent=%d hostMs=%lu",
                  sent ? 1 : 0, elapsed_ms_since(t0));
        detail[sizeof(detail) - 1] = 0;
        TRACE_EVENT_DETAIL("recycle-call", detail);
    }
#endif
    return sent;
}


#ifdef ZHAPP_FILE_MANAGER
static bool handle_bin_list(ZhappFsGateway::State *state, SOCKET socket)
{
    std::vector<ZhappBinItem> items;
    unsigned long i;
    if (!require_capability(state, socket, ZhappFsGateway::PermissionRead))
        return false;
    if (!ZhappShellListBin(&items))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The Recycle Bin could not be listed.");
    if (!send_stream_headers(socket)) return false;
    for (i = 0; i != (unsigned long)items.size(); ++i)
    {
        const ZhappBinItem &entry = items[i];
        std::string id;
        std::string name;
        std::string original;
        std::string line("{\"id\":");
        if (!wide_to_utf8(entry.id.c_str(), entry.id.size(), &id))
            return send_list_error_record(socket, "encoding_error",
                                          "A bin item could not be encoded.");
        if (!(entry.haveOriginal &&
              wide_to_utf8(entry.original.c_str(), entry.original.size(),
                           &original) &&
              wide_to_utf8(entry.name.c_str(), entry.name.size(), &name)))
        {
            /* One undecodable original path degrades to nulls rather than
               aborting the list; the id still restores it. */
            size_t slash = id.size();
            original.clear();
            while (slash > 0 && id[slash - 1] != '\\' && id[slash - 1] != '/')
                --slash;
            name.assign(id.data() + slash, id.size() - slash);
        }
        append_json_string(&line, id);
        line.append(",\"name\":");
        append_json_string(&line, name);
        line.append(",\"path\":");
        if (!original.empty()) append_json_string(&line, original);
        else line.append("null");
        line.append(",\"kind\":");
        append_json_string(&line, entry.isDirectory ? "directory" : "file");
        line.append(",\"size\":");
        append_format(&line, "%I64u", entry.size);
        line.append(",\"mtime\":");
        append_format(&line, "%I64u", entry.mtimeMs);
        line.append(",\"deleted\":");
        if (entry.haveDeleted) append_format(&line, "%I64u", entry.deletedMs);
        else line.append("null");
        line.append("}\n");
        if (!send_all(socket, line.data(), line.size())) return false;
    }
    return send_end_record(socket, (unsigned long)items.size());
}

/* 200 with hostMs (the whole-call time, read just before the send). */
static bool send_restore_results(SOCKET socket, const LARGE_INTEGER &t0,
                                 const std::string &results)
{
    std::string response("{\"operation\":\"restore\",\"hostMs\":");
    append_format(&response, "%lu", elapsed_ms_since(t0));
    response.append(",\"results\":[");
    response.append(results);
    response.append("]}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}

static void trace_restore_batch(unsigned long n, unsigned long failed,
                                unsigned long hostMs)
{
    char detail[96];
    _snprintf(detail, sizeof(detail) - 1, "restore n=%lu failed=%lu hostMs=%lu",
              n, failed, hostMs);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("mutation-outcome", detail);
}

/* queue = wait for the shell thread (gateway wall time around the shell call
   minus the work function's own time); the rest come from the shell thread's
   GetTickCount, so they are coarse by about 15 ms. */
static void trace_restore_timing(unsigned long n, unsigned long validateMs,
                                 unsigned long queueMs,
                                 const ZhappRestoreTiming &timing,
                                 unsigned long totalMs)
{
    char detail[256];
    _snprintf(detail, sizeof(detail) - 1,
              "restore n=%lu validate=%lu queue=%lu bind=%lu resolve=%lu checks=%lu verb=%lu verify=%lu work=%lu total=%lu",
              n, validateMs, queueMs, (unsigned long)timing.bindMs,
              (unsigned long)timing.resolveMs, (unsigned long)timing.checksMs,
              (unsigned long)timing.verbMs, (unsigned long)timing.verifyMs,
              (unsigned long)timing.workMs, totalMs);
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("restore-timing", detail);
}

static bool handle_restore_batch(ZhappFsGateway::State *state, SOCKET socket,
                                 const std::string &body,
                                 const LARGE_INTEGER &t0)
{
    ParsedJson json;
    std::vector<std::wstring> ids;
    std::vector<std::wstring> shellIds;
    std::vector<ZhappRestoreResult> restored;
    ZhappRestoreTiming timing;
    LARGE_INTEGER shellStart;
    std::string items;
    size_t count;
    size_t i;
    size_t j;
    unsigned long validateMs;
    unsigned long shellCallMs;
    unsigned long queueMs;
    unsigned long failed = 0;

    /* Batch only: the old single-item body (id) is rejected. */
    if (!parse_json(body, &json) || !json.id.empty() || !json.path.empty() ||
        !json.source.empty() || json.paths.empty())
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A non-empty paths array of absolute bin item ids is required.");
    count = json.paths.size();
    if (count > MAX_RESTORE_PATHS)
        return send_error(socket, 413, "Payload Too Large", "restore_limit",
                          "Too many bin items were requested.");
    for (i = 0; i != count; ++i) ids.push_back(std::wstring());
    for (i = 0; i != count; ++i)
        if (json.paths[i].empty() || !absolute_path(json.paths[i], &ids[i]))
            return send_item_error(socket, i, 400, "Bad Request",
                                   "invalid_request",
                                   "An absolute bin item id is required.");
    for (j = 1; j < count; ++j)
        for (i = 0; i != j; ++i)
            if (!_wcsicmp(ids[i].c_str(), ids[j].c_str()))
                return send_item_error(socket, j, 400, "Bad Request",
                                       "invalid_request",
                                       "Duplicate bin item id in the batch.");
    if (!require_capability(state, socket, ZhappFsGateway::PermissionWrite))
        return false;
    validateMs = elapsed_ms_since(t0);
    /* Bin ids compare against live shell paths, which are plain-form. */
    for (i = 0; i != count; ++i) shellIds.push_back(std::wstring());
    for (i = 0; i != count; ++i) strip_long_prefix(ids[i], &shellIds[i]);
    QueryPerformanceCounter(&shellStart);
    if (!ZhappShellRestoreBatch(shellIds, &restored, &timing) ||
        restored.size() != count)
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The items could not be restored.");
    shellCallMs = elapsed_ms_since(shellStart);
    queueMs = shellCallMs > timing.workMs ? shellCallMs - timing.workMs : 0;
    for (i = 0; i != count; ++i)
    {
        const ZhappRestoreResult &outcome = restored[i];
        unsigned __int64 hresult =
            (unsigned __int64)(unsigned long)outcome.status;
        std::string item("{\"id\":");
        append_json_string(&item, json.paths[i]);
        if (outcome.outcome == ZhappRestoreOk)
        {
            std::string path;
            if (wide_to_utf8(outcome.restoredPath.c_str(),
                             outcome.restoredPath.size(), &path))
            {
                item.append(",\"path\":");
                append_json_string(&item, path);
            }
            else
            {
                ++failed;
                append_batch_error(&item, "encoding_error",
                                   "The restored path could not be encoded.",
                                   false, 0);
            }
        }
        else
        {
            ++failed;
            trace_mutation_outcome("restore", (int)outcome.outcome,
                                   (long)outcome.status);
            if (outcome.outcome == ZhappRestoreNotFound)
                append_batch_error(&item, "not_found",
                                   "The item is no longer in the Recycle Bin.",
                                   false, 0);
            else if (outcome.outcome == ZhappRestoreCollision)
                append_batch_error(&item, "restore_collision",
                                   "The original name is occupied; restore needs the destination to be free.",
                                   false, 0);
            else if (outcome.outcome == ZhappRestoreParentMissing)
                append_batch_error(&item, "restore_parent_missing",
                                   "The original parent folder no longer exists.",
                                   false, 0);
            else
                append_batch_error(&item, "shell_error",
                                   "The shell operation failed.", true,
                                   hresult);
        }
        item.append("}");
        if (i) items.append(",");
        items.append(item);
    }
    trace_restore_timing((unsigned long)count, validateMs, queueMs, timing,
                         elapsed_ms_since(t0));
    trace_restore_batch((unsigned long)count, failed, elapsed_ms_since(t0));
    return trace_mutation_reply("restore",
        send_restore_results(socket, t0, items));
}

/* POST /restore: batch only.  The whole call is timed from entry (before the
   JSON parse) on every exit path, errors included. */
static bool handle_restore(ZhappFsGateway::State *state, SOCKET socket,
                           const std::string &body)
{
    LARGE_INTEGER t0;
    bool sent;
    char detail[64];
    QueryPerformanceCounter(&t0);
    sent = handle_restore_batch(state, socket, body, t0);
    _snprintf(detail, sizeof(detail) - 1, "restore sent=%d hostMs=%lu",
              sent ? 1 : 0, elapsed_ms_since(t0));
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("restore-call", detail);
    return sent;
}


static bool handle_empty_bin(ZhappFsGateway::State *state, SOCKET socket,
                             const std::string &body)
{
    ParsedJson json;
    HRESULT status;
    if (!parse_json(body, &json))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A JSON request body is required.");
    if (!require_capability(state, socket, ZhappFsGateway::PermissionWrite))
        return false;
    status = ZhappShellEmptyBin();
    trace_mutation_outcome("empty-bin", SUCCEEDED(status) ? 0 : 1, (long)status);
    if (SUCCEEDED(status))
        return trace_mutation_reply("empty-bin",
            send_response(socket, 200, "OK",
                          "application/json; charset=utf-8",
                          "{\"operation\":\"empty-bin\"}"));
    return trace_mutation_reply("empty-bin",
        send_shell_error(socket, "hresult",
                         (unsigned __int64)(unsigned long)status));
}

static bool delete_file_retry(const std::wstring &path)
{
    DWORD attributes;
    if (DeleteFileW(path.c_str())) return true;
    if (GetLastError() != ERROR_ACCESS_DENIED) return false;
    attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        !(attributes & FILE_ATTRIBUTE_READONLY))
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    if (!SetFileAttributesW(path.c_str(),
                            attributes & ~FILE_ATTRIBUTE_READONLY))
        return false;
    return DeleteFileW(path.c_str()) != FALSE;
}

static bool remove_directory_retry(const std::wstring &path)
{
    DWORD attributes;
    if (RemoveDirectoryW(path.c_str())) return true;
    if (GetLastError() != ERROR_ACCESS_DENIED) return false;
    attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        !(attributes & FILE_ATTRIBUTE_READONLY))
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    if (!SetFileAttributesW(path.c_str(),
                            attributes & ~FILE_ATTRIBUTE_READONLY))
        return false;
    return RemoveDirectoryW(path.c_str()) != FALSE;
}

struct DeleteEntry
{
    std::wstring path;
    unsigned __int64 size;
    bool isDirectory;
    bool expanded;
};

/* Iterative post-order delete: children before their directory. Reparse
   points are never removed or followed; each warns and counts skipped,
   and each ancestor left non-empty then warns not_empty on its own
   removal failure, so the stream says exactly what survived and why. */
static bool delete_tree_streaming(MutationWalk *walk,
                                  const std::wstring &root,
                                  bool rootIsDirectory,
                                  unsigned __int64 rootSize)
{
    std::vector<DeleteEntry> pending;
    DeleteEntry initial;
    initial.path = root;
    initial.size = rootSize;
    initial.isDirectory = rootIsDirectory;
    initial.expanded = false;
    pending.push_back(initial);
    while (!pending.empty())
    {
        DeleteEntry current = pending.back();
        DeleteEntry self;
        pending.pop_back();
        if (!mutation_poll(walk)) return false;
        self.path = current.path;
        self.size = 0;
        self.isDirectory = true;
        self.expanded = true;
        if (current.isDirectory && !current.expanded)
        {
            std::wstring search;
            WIN32_FIND_DATAW data;
            HANDLE find;
            DWORD error;
            /* Post-order on a LIFO stack: the directory itself goes
               under its children so it pops (and removes) last. */
            pending.push_back(self);
            if (!path_join(current.path, L"*", &search))
            {
                if (!mutation_root_alive(walk, root)) return false;
                if (!mutation_warn(walk, "path_too_long", current.path,
                                   "A path under this directory is too long."))
                    return false;
                continue;
            }
            find = FindFirstFileW(search.c_str(), &data);
            if (find == INVALID_HANDLE_VALUE)
            {
                error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND)
                {
                    const char *code;
                    const char *message;
                    if (!mutation_root_alive(walk, root)) return false;
                    warning_for_error(error, &code, &message);
                    if (!mutation_warn(walk, code, current.path, message))
                        return false;
                }
                /* Empty, gone, or unreadable: the directory itself is
                   still attempted below, best effort. */
                continue;
            }
            do
            {
                DeleteEntry child;
                if (!wcscmp(data.cFileName, L".") ||
                    !wcscmp(data.cFileName, L".."))
                    continue;
                if (!mutation_poll(walk)) { FindClose(find); return false; }
                if (!path_join(current.path, data.cFileName, &child.path))
                {
                    if (!mutation_root_alive(walk, root))
                    { FindClose(find); return false; }
                    if (!mutation_warn(walk, "path_too_long", current.path,
                                       "A path under this directory is too long."))
                    { FindClose(find); return false; }
                    continue;
                }
                if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                {
                    if (!mutation_warn(walk, "reparse_point_skipped",
                                       child.path,
                                       "Reparse points are never removed."))
                    { FindClose(find); return false; }
                    continue;
                }
                child.isDirectory =
                    (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                child.size = ((unsigned __int64)data.nFileSizeHigh << 32) |
                             data.nFileSizeLow;
                child.expanded = false;
                pending.push_back(child);
            } while (FindNextFileW(find, &data));
            error = GetLastError();
            FindClose(find);
            if (error != ERROR_NO_MORE_FILES)
            {
                const char *code;
                const char *message;
                if (!mutation_root_alive(walk, root)) return false;
                warning_for_error(error, &code, &message);
                if (!mutation_warn(walk, code, current.path, message))
                    return false;
            }
        }
        else if (current.isDirectory)
        {
            if (!remove_directory_retry(current.path))
            {
                DWORD error = GetLastError();
                const char *code;
                const char *message;
                if (!mutation_root_alive(walk, root)) return false;
                warning_for_error(error, &code, &message);
                if (!mutation_warn(walk, code, current.path, message))
                    return false;
            }
            else
                ++walk->entries;
        }
        else
        {
            if (!delete_file_retry(current.path))
            {
                DWORD error = GetLastError();
                const char *code;
                const char *message;
                if (!mutation_root_alive(walk, root)) return false;
                warning_for_error(error, &code, &message);
                if (!mutation_warn(walk, code, current.path, message))
                    return false;
            }
            else
            {
                ++walk->entries;
                walk->bytes += current.size;
            }
        }
    }
    return true;
}

static bool handle_delete(ZhappFsGateway::State *state, SOCKET socket,
                          const std::string &body)
{
    ParsedJson json;
    const std::string *sourceText;
    std::wstring source;
    DWORD attributes;
    unsigned __int64 sourceSize = 0;
    FILETIME sourceMtime;
    bool sourceIsDirectory = false;
    bool probeIsDirectory = false;
    MutationWalk walk(socket);
    if (!parse_json(body, &json))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "An absolute source path is required.");
    /* Single-path convention like recycle: path is canonical for readers,
       source for generic mutation clients. */
    sourceText = !json.path.empty() ? &json.path : &json.source;
    if (sourceText->empty() || !absolute_path(*sourceText, &source))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "An absolute source path is required.");
    if (!require_permission(state, socket, source, ZhappFsGateway::PermissionWrite)) return false;
    attributes = GetFileAttributesW(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        return send_last_error(socket, GetLastError());
    }
    if (path_has_reparse_ancestor(source, false))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "A source path component is a reparse point.");
    sourceIsDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!sourceIsDirectory &&
        !stat_item(source, &sourceSize, &sourceMtime, &probeIsDirectory))
    {
        return send_last_error(socket, GetLastError());
    }
    /* A reparse-point source is skipped in-stream: warned, never removed. */
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        if (!send_stream_headers(socket)) return false;
        if (!mutation_warn(&walk, "reparse_point_skipped", source,
                           "Reparse points are never removed.")) return false;
        return send_mutation_end(socket, "delete", *sourceText, 0,
                                 walk.entries, walk.skipped, walk.bytes);
    }
    if (sourceIsDirectory && !json.recursive)
    {
        std::wstring search;
        WIN32_FIND_DATAW data;
        HANDLE find;
        bool nonEmpty = false;
        if (!path_join(source, L"*", &search))
            return send_error(socket, 400, "Bad Request", "path_too_long",
                              "The path is too long.");
        find = FindFirstFileW(search.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE)
        {
            DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND)
            {
                return send_last_error(socket, error);
            }
        }
        else
        {
            do
            {
                if (wcscmp(data.cFileName, L".") &&
                    wcscmp(data.cFileName, L".."))
                {
                    nonEmpty = true;
                    break;
                }
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        if (nonEmpty)
            return send_error(socket, 409, "Conflict", "directory_not_empty",
                              "The directory is not empty; set recursive to true.");
    }
    if (!send_stream_headers(socket)) return false;
    if (!delete_tree_streaming(&walk, source, sourceIsDirectory, sourceSize))
        return false;
    return send_mutation_end(socket, "delete", *sourceText, 0,
                             walk.entries, walk.skipped, walk.bytes);
}

static bool valid_verb(const std::string &text)
{
    size_t i;
    if (text.empty() || text.size() > 64) return false;
    for (i = 0; i < text.size(); ++i)
    {
        char ch = text[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.')
            continue;
        return false;
    }
    return true;
}

static bool show_value(const std::string &text, int *show)
{
    if (text == "show") *show = SW_SHOWNORMAL;
    else if (text == "hide") *show = SW_HIDE;
    else if (text == "minimize") *show = SW_SHOWMINIMIZED;
    else if (text == "maximize") *show = SW_SHOWMAXIMIZED;
    else return false;
    return true;
}

static bool looks_like_url(const std::string &text)
{
    size_t i;
    if (text.empty() || text.size() > 8192 ||
        !((text[0] >= 'A' && text[0] <= 'Z') ||
          (text[0] >= 'a' && text[0] <= 'z')) ||
        !valid_path_text(text))
        return false;
    for (i = 1; i < text.size(); ++i)
    {
        char ch = text[i];
        /* Two-letter minimum keeps drive-relative paths out. */
        if (ch == ':') return i > 1;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.')
            continue;
        return false;
    }
    return false;
}

/*
 * Shell failures pass through unclassified: one status, the raw value, and
 * a generic message.  Only the missing-target shape is verified live (see
 * the exec suite); anything more exotic is marked for future verification
 * if ever encountered.
 */
static bool send_shell_error(SOCKET socket, const char *field,
                             unsigned __int64 value)
{
    std::string body("{\"error\":{\"code\":\"shell_error\",\"message\":");
    append_json_string(&body, "The shell operation failed.");
    body.append(",\"");
    body.append(field);
    body.append("\":");
    append_format(&body, "%I64u", value);
    body.append("}}");
    return send_response(socket, 500, "Internal Server Error",
                         "application/json; charset=utf-8", body);
}

static bool send_execute_response(SOCKET socket, const char *operation,
                                  const std::string &path,
                                  const ZhappExecuteResult &result)
{
    std::string response("{\"operation\":");
    if (result.outcome != ZhappExecuteOk)
        return send_shell_error(socket, "shellCode",
                                (unsigned __int64)(unsigned int)result.shellError);
    append_json_string(&response, operation);
    response.append(",\"path\":");
    append_json_string(&response, path);
    if (result.havePid)
    {
        response.append(",\"pid\":");
        append_format(&response, "%I64u", (unsigned __int64)result.pid);
    }
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}

static bool handle_shell_open(ZhappFsGateway::State *state, SOCKET socket,
                              const std::string &body)
{
    ParsedJson json;
    std::wstring path;
    std::wstring verb;
    ZhappExecuteResult result;
    if (!parse_json(body, &json) || json.path.empty() ||
        !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A valid absolute path is required.");
    if (!json.verb.empty())
    {
        if (!valid_verb(json.verb))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The verb is invalid.");
        if (!utf8_to_wide(json.verb, &verb))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The verb is invalid.");
    }
    if (!require_capability(state, socket, ZhappFsGateway::PermissionExec))
        return false;
    {
        /* ShellExecute predates \\?\; the shell gets the plain form. */
        std::wstring shellPath;
        strip_long_prefix(path, &shellPath);
        if (!ZhappShellExecute(shellPath.c_str(),
                               verb.empty() ? NULL : verb.c_str(),
                               NULL, NULL, SW_SHOWNORMAL, &result))
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The shell operation could not start.");
    }
    return send_execute_response(socket, "open-with-shell", json.path, result);
}

static bool handle_reveal(ZhappFsGateway::State *state, SOCKET socket,
                          const std::string &body)
{
    ParsedJson json;
    std::wstring path;
    ZhappExecuteResult result;
    if (!parse_json(body, &json) || json.path.empty() ||
        !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A valid absolute path is required.");
    if (json.path.find('"') != std::string::npos ||
        path.size() + 10 >= 32768)
        return send_error(socket, 400, "Bad Request", "invalid_path",
                          "The path is invalid.");
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        return send_last_error(socket, GetLastError());
    }
    if (!require_capability(state, socket, ZhappFsGateway::PermissionExec))
        return false;
    {
        /* Explorer predates \\?\; it gets the plain form. */
        std::wstring shellPath;
        strip_long_prefix(path, &shellPath);
        if (!ZhappShellReveal(shellPath.c_str(), &result))
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The shell operation could not start.");
    }
    if (result.outcome != ZhappExecuteOk)
        return send_shell_error(socket, "shellCode",
                                (unsigned __int64)(unsigned int)result.shellError);
    {
        std::string response("{\"operation\":\"reveal\",\"path\":");
        append_json_string(&response, json.path);
        response.append("}");
        return send_response(socket, 200, "OK",
                             "application/json; charset=utf-8", response);
    }
}

static bool handle_verbs(ZhappFsGateway::State *state, SOCKET socket,
                         const std::string &body)
{
    ParsedJson json;
    std::wstring path;
    std::vector<ZhappVerb> verbs;
    HRESULT status;
    std::string response("[");
    bool first = true;
    unsigned long i;
    if (!parse_json(body, &json) || json.path.empty() ||
        !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A valid absolute path is required.");
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        return send_last_error(socket, GetLastError());
    }
    if (!require_capability(state, socket, ZhappFsGateway::PermissionExec))
        return false;
    {
        /* The shell namespace predates \\?\; it gets the plain form. */
        std::wstring shellPath;
        strip_long_prefix(path, &shellPath);
        if (!ZhappShellVerbs(shellPath.c_str(), &verbs, &status))
            return send_shell_error(socket, "hresult",
                                    (unsigned __int64)(unsigned long)status);
    }
    for (i = 0; i != (unsigned long)verbs.size(); ++i)
    {
        std::string verb;
        std::string label;
        if ((!verbs[i].verb.empty() &&
             !wide_to_utf8(verbs[i].verb.c_str(), verbs[i].verb.size(),
                            &verb)) ||
            (!verbs[i].label.empty() &&
             !wide_to_utf8(verbs[i].label.c_str(), verbs[i].label.size(),
                            &label)))
            return send_error(socket, 500, "Internal Server Error",
                              "encoding_error",
                              "A verb could not be encoded.");
        if (!first) response.push_back(',');
        first = false;
        response.append("{\"verb\":");
        append_json_string(&response, verb);
        response.append(",\"label\":");
        append_json_string(&response, label);
        response.append("}");
    }
    response.push_back(']');
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}

static bool handle_shell_exec(ZhappFsGateway::State *state, SOCKET socket,
                              const std::string &body)
{
    ParsedJson json;
    std::wstring path;
    std::wstring verb;
    std::wstring parameters;
    std::wstring directory;
    int show = SW_SHOWNORMAL;
    ZhappExecuteResult result;
    if (!parse_json(body, &json) || json.path.empty())
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A path or URL is required.");
    if (!absolute_path(json.path, &path))
    {
        if (!looks_like_url(json.path) ||
            !utf8_to_wide(json.path, &path))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The path or URL is invalid.");
    }
    if (!json.verb.empty() &&
        (!valid_verb(json.verb) || !utf8_to_wide(json.verb, &verb)))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "The verb is invalid.");
    if (!json.parameters.empty())
    {
        if (json.parameters.size() > 32767 ||
            !utf8_to_wide(json.parameters, &parameters))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The parameters are invalid.");
    }
    if (!json.directory.empty())
    {
        std::wstring absolute;
        if (!absolute_path(json.directory, &absolute))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The working directory must be absolute.");
        directory = absolute;
    }
    if (!json.show.empty() && !show_value(json.show, &show))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "The show state is invalid.");
    if (!require_capability(state, socket, ZhappFsGateway::PermissionExec))
        return false;
    {
        /* The shell predates \\?\; it gets the plain form. URLs pass
           through the strip unchanged. */
        std::wstring shellPath;
        std::wstring shellDirectory;
        strip_long_prefix(path, &shellPath);
        strip_long_prefix(directory, &shellDirectory);
        if (!ZhappShellExecute(shellPath.c_str(),
                               verb.empty() ? NULL : verb.c_str(),
                               parameters.empty() ? NULL : parameters.c_str(),
                               shellDirectory.empty() ? NULL : shellDirectory.c_str(),
                               show, &result))
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The shell operation could not start.");
    }
    return send_execute_response(socket, "shell-exec", json.path, result);
}

enum EnvBlockResult
{
    ENV_OK,
    ENV_INVALID,
    ENV_ERROR
};

static EnvBlockResult build_env_block(const ParsedJson &json, wchar_t **block)
{
    std::vector<std::wstring> keys;
    std::vector<std::wstring> values;
    std::vector<std::wstring> entries;
    wchar_t *parent;
    const wchar_t *cursor;
    unsigned long i;
    unsigned long total;
    wchar_t *result;
    size_t offset;
    *block = 0;
    for (i = 0; i != (unsigned long)json.envKeys.size(); ++i)
    {
        std::wstring key;
        std::wstring value;
        size_t before;
        if (json.envKeys[i].empty() ||
            json.envKeys[i].find('=') != std::string::npos ||
            !utf8_to_wide(json.envKeys[i], &key) ||
            (!json.envValues[i].empty() &&
             !utf8_to_wide(json.envValues[i], &value)))
            return ENV_INVALID;
        before = keys.size();
        keys.push_back(key);
        values.push_back(value);
        if (keys.size() != before + 1 || values.size() != before + 1)
            return ENV_ERROR;
    }
    for (i = 0; i != (unsigned long)keys.size(); ++i)
    {
        unsigned long j;
        for (j = 0; j != i; ++j)
            if (!_wcsicmp(keys[i].c_str(), keys[j].c_str()))
                return ENV_INVALID;
    }
    parent = GetEnvironmentStringsW();
    if (!parent) return ENV_ERROR;
    cursor = parent;
    while (*cursor)
    {
        size_t length = wcslen(cursor);
        const wchar_t *equals = wcschr(cursor, L'=');
        bool skip = false;
        if (equals && equals != cursor)
        {
            for (i = 0; i != (unsigned long)keys.size(); ++i)
                if (keys[i].size() == (size_t)(equals - cursor) &&
                    !_wcsnicmp(cursor, keys[i].c_str(), keys[i].size()))
                {
                    skip = true;
                    break;
                }
        }
        if (!skip)
        {
            std::wstring entry;
            size_t before = entries.size();
            entry.assign(cursor, length);
            entries.push_back(entry);
            if (entries.size() != before + 1)
            {
                FreeEnvironmentStringsW(parent);
                return ENV_ERROR;
            }
        }
        cursor += length + 1;
    }
    FreeEnvironmentStringsW(parent);
    for (i = 0; i != (unsigned long)keys.size(); ++i)
    {
        std::wstring entry;
        size_t before = entries.size();
        entry = keys[i];
        entry.push_back(L'=');
        entry.append(values[i].c_str());
        entries.push_back(entry);
        if (entries.size() != before + 1) return ENV_ERROR;
    }
    total = 1;
    for (i = 0; i != (unsigned long)entries.size(); ++i)
    {
        size_t need = entries[i].size() + 1;
        if (need > 32767 || total > 32767 - need) return ENV_INVALID;
        total += (unsigned long)need;
    }
    result = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                  total * sizeof(wchar_t));
    if (!result) return ENV_ERROR;
    offset = 0;
    for (i = 0; i != (unsigned long)entries.size(); ++i)
    {
        CopyMemory(result + offset, entries[i].c_str(),
                   entries[i].size() * sizeof(wchar_t));
        offset += entries[i].size();
        result[offset++] = 0;
    }
    result[offset] = 0;
    *block = result;
    return ENV_OK;
}

static bool handle_process(ZhappFsGateway::State *state, SOCKET socket,
                           const std::string &body)
{
    ParsedJson json;
    std::wstring command;
    std::wstring directory;
    wchar_t *commandBuffer;
    wchar_t *environment;
    STARTUPINFOW startup;
    PROCESS_INFORMATION child;
    std::string response;
    if (!parse_json(body, &json) || json.commandLine.empty() ||
        json.commandLine.size() > 32767)
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A command line up to 32767 characters is required.");
    if (!json.directory.empty())
    {
        std::wstring absolute;
        if (!absolute_path(json.directory, &absolute))
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The working directory must be absolute.");
        directory = absolute;
    }
    if (!json.envKeys.empty())
    {
        EnvBlockResult built = build_env_block(json, &environment);
        if (built == ENV_INVALID)
            return send_error(socket, 400, "Bad Request", "invalid_request",
                              "The environment is invalid.");
        if (built != ENV_OK)
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The environment could not be built.");
    }
    else
        environment = NULL;
    if (!utf8_to_wide(json.commandLine, &command))
    {
        if (environment) HeapFree(GetProcessHeap(), 0, environment);
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "The command line is not valid UTF-8.");
    }
    if (!require_capability(state, socket, ZhappFsGateway::PermissionExec))
    {
        if (environment) HeapFree(GetProcessHeap(), 0, environment);
        return false;
    }
    commandBuffer = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                         (command.size() + 1) * sizeof(wchar_t));
    if (!commandBuffer)
    {
        if (environment) HeapFree(GetProcessHeap(), 0, environment);
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The process could not be started.");
    }
    CopyMemory(commandBuffer, command.c_str(),
               (command.size() + 1) * sizeof(wchar_t));
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    ZeroMemory(&child, sizeof(child));
    /* The child working directory predates \\?\; keep it plain. */
    strip_long_prefix(directory, &directory);
    if (!CreateProcessW(NULL, commandBuffer, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW |
                        (environment ? CREATE_UNICODE_ENVIRONMENT : 0),
                        environment,
                        directory.empty() ? NULL : directory.c_str(),
                        &startup, &child))
    {
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(GetLastError(), &status, &reason, &code,
                                   &message);
        HeapFree(GetProcessHeap(), 0, commandBuffer);
        if (environment) HeapFree(GetProcessHeap(), 0, environment);
        return send_error(socket, status, reason, code, message);
    }
    HeapFree(GetProcessHeap(), 0, commandBuffer);
    if (environment) HeapFree(GetProcessHeap(), 0, environment);
    response = "{\"operation\":\"process\",\"pid\":";
    append_format(&response, "%I64u", (unsigned __int64)child.dwProcessId);
    if (json.wait)
    {
        DWORD exitCode = 0;
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &exitCode);
        response.append(",\"exitCode\":");
        append_format(&response, "%I64u", (unsigned __int64)exitCode);
    }
    response.append("}");
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}

/*
 * Growable Win32 string fetch. Length-reporting calls
 * (GetCurrentDirectoryW, GetModuleFileNameW, ...) share this buffer-growth
 * loop so new code never hand-sizes fixed wchar_t buffers. Each adapter
 * fills buffer[0..capacity) and reports whether the value was truncated;
 * the loop doubles from 512 up to 32768 (paths top out at 32767 plus the
 * NUL) and fails closed past it. It lives in the file-manager section
 * until a base route needs it: an unreferenced static in base builds
 * would break the warning-clean build.
 */
typedef DWORD (*Win32StringFetch)(wchar_t *buffer, DWORD capacity,
                                 bool *truncated);

static DWORD fetch_working_directory(wchar_t *buffer, DWORD capacity,
                                    bool *truncated)
{
    DWORD length = GetCurrentDirectoryW(capacity, buffer);
    if (!length) return 0;
    /* Success writes length chars plus the NUL inside capacity, so a
       length at or past capacity is the too-small required size. */
    *truncated = length >= capacity;
    return length;
}

static DWORD fetch_module_path(wchar_t *buffer, DWORD capacity,
                              bool *truncated)
{
    DWORD length;
    SetLastError(ERROR_SUCCESS);
    length = GetModuleFileNameW(NULL, buffer, capacity);
    if (!length) return 0;
    /* Truncation is silent except for the last-error code, which is why
       the call above starts from a known value. */
    *truncated = GetLastError() == ERROR_INSUFFICIENT_BUFFER;
    return length;
}

static DWORD fetch_temp_directory(wchar_t *buffer, DWORD capacity,
                                  bool *truncated)
{
    DWORD length = GetTempPathW(capacity, buffer);
    if (!length) return 0;
    /* Length excludes the NUL on success, so at-or-past capacity means the
       required size did not fit. */
    *truncated = length >= capacity;
    return length;
}

static bool fetch_win32_string(Win32StringFetch fetch, std::wstring *out)
{
    DWORD capacity = 512;
    for (;;)
    {
        std::wstring buffer;
        DWORD length;
        bool truncated = false;
        buffer.assign(capacity, L'\0');
        length = fetch(&buffer[0], capacity, &truncated);
        if (!length) return false;
        if (!truncated)
        {
            out->assign(buffer.c_str(), length);
            return true;
        }
        if (capacity >= 32768) return false;
        capacity *= 2;
    }
}

static const char *integrity_name(DWORD rid)
{
    if (rid == SECURITY_MANDATORY_UNTRUSTED_RID) return "untrusted";
    if (rid == SECURITY_MANDATORY_LOW_RID) return "low";
    if (rid == SECURITY_MANDATORY_MEDIUM_RID) return "medium";
    if (rid == SECURITY_MANDATORY_MEDIUM_PLUS_RID) return "medium-plus";
    if (rid == SECURITY_MANDATORY_HIGH_RID) return "high";
    if (rid == SECURITY_MANDATORY_SYSTEM_RID) return "system";
    if (rid == SECURITY_MANDATORY_PROTECTED_PROCESS_RID) return "protected";
    return "unknown";
}

static DWORD mandatory_rid(TOKEN_MANDATORY_LABEL *label)
{
    DWORD count;
    if (!label || !label->Label.Sid) return 0;
    count = (DWORD)*GetSidSubAuthorityCount(label->Label.Sid);
    if (!count) return 0;
    return *GetSidSubAuthority(label->Label.Sid, count - 1);
}

/*
 * Process identity for the host route: the user behind the server token
 * (name plus SID string), whether the token is elevated now, whether the
 * user holds admin rights at all (split-token UAC admins included), and the
 * integrity level. One token open serves all queries; any failure fails the
 * request.
 */
static bool process_identity(std::string *user, std::string *userSid,
                             bool *isAdmin, bool *elevated,
                             std::string *integrity)
{
    HANDLE token = 0;
    DWORD length = 0;
    TOKEN_USER *userInfo = 0;
    TOKEN_ELEVATION elevation;
    DWORD elevationLength = 0;
    TOKEN_MANDATORY_LABEL *label = 0;
    DWORD labelLength = 0;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
    PSID adminSid = 0;
    BOOL member = FALSE;
    wchar_t *sidText = 0;
    wchar_t name[256];
    DWORD nameLength = sizeof(name) / sizeof(name[0]);
    wchar_t domain[256];
    DWORD domainLength = sizeof(domain) / sizeof(domain[0]);
    SID_NAME_USE use = SidTypeUnknown;
    std::wstring account;
    bool ok = false;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    GetTokenInformation(token, TokenUser, 0, 0, &length);
    if (!length) goto cleanup;
    userInfo = (TOKEN_USER *)HeapAlloc(GetProcessHeap(), 0, length);
    if (!userInfo ||
        !GetTokenInformation(token, TokenUser, userInfo, length, &length))
        goto cleanup;
    if (!GetTokenInformation(token, TokenElevation, &elevation,
                             sizeof(elevation), &elevationLength))
        goto cleanup;
    *elevated = elevation.TokenIsElevated != 0;
    /* NULL tests the thread's effective token — the process token here, since
       gateway workers never impersonate. A primary-token handle is rejected
       with ERROR_NO_IMPERSONATION_TOKEN. */
    if (!AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                  &adminSid) ||
        !CheckTokenMembership(0, adminSid, &member))
        goto cleanup;
    *isAdmin = member != FALSE;
    if (!ConvertSidToStringSidW(userInfo->User.Sid, &sidText) || !sidText ||
        !wide_to_utf8(sidText, wcslen(sidText), userSid))
        goto cleanup;
    if (!LookupAccountSidW(0, userInfo->User.Sid, name, &nameLength,
                           domain, &domainLength, &use) ||
        !name[0] || !domain[0])
        goto cleanup;
    account.assign(domain, wcslen(domain));
    account.push_back(L'\\');
    account.append(name);
    if (!wide_to_utf8(account.c_str(), account.size(), user))
        goto cleanup;
    GetTokenInformation(token, TokenIntegrityLevel, 0, 0, &labelLength);
    if (!labelLength) goto cleanup;
    label = (TOKEN_MANDATORY_LABEL *)HeapAlloc(GetProcessHeap(), 0,
                                               labelLength);
    if (!label ||
        !GetTokenInformation(token, TokenIntegrityLevel, label, labelLength,
                             &labelLength))
        goto cleanup;
    *integrity = integrity_name(mandatory_rid(label));
    ok = true;

cleanup:
    if (adminSid) FreeSid(adminSid);
    if (sidText) LocalFree(sidText);
    if (userInfo) HeapFree(GetProcessHeap(), 0, userInfo);
    if (label) HeapFree(GetProcessHeap(), 0, label);
    if (token) CloseHandle(token);
    return ok;
}

/*
 * Profile known folders for the host route, resolved host-side so clients
 * never guess profile paths (relocated profiles, OneDrive redirects).
 * Plain form like every other path the API returns. A folder that cannot
 * be resolved (or resolves empty/undecodable) reports false; the caller
 * emits null for that field and clients keep their fallback.
 */
struct KnownFolderField
{
    const char *name;
    const KNOWNFOLDERID *folder;
};

static const KnownFolderField KNOWN_FOLDER_FIELDS[] =
{
    { "profileDir", &FOLDERID_Profile },
    { "desktopDir", &FOLDERID_Desktop },
    { "documentsDir", &FOLDERID_Documents },
    { "downloadsDir", &FOLDERID_Downloads },
    { "musicDir", &FOLDERID_Music },
    { "picturesDir", &FOLDERID_Pictures },
    { "videosDir", &FOLDERID_Videos }
};

static bool known_folder_path(const KNOWNFOLDERID *folder, std::string *out)
{
    PWSTR path = NULL;
    std::wstring wide;
    std::wstring plain;
    if (FAILED(SHGetKnownFolderPath(*folder, KF_FLAG_DEFAULT, NULL, &path)) ||
        !path)
        return false;
    wide.assign(path, wcslen(path));
    CoTaskMemFree(path);
    /* Plain form: drop any long-path prefix and the trailing separator
       (a drive root keeps its three characters). */
    strip_long_prefix(wide, &plain);
    while (plain.size() > 3 &&
           (plain[plain.size() - 1] == L'\\' ||
            plain[plain.size() - 1] == L'/'))
        plain.erase(plain.size() - 1);
    if (plain.empty()) return false;
    return wide_to_utf8(plain.c_str(), plain.size(), out);
}

/*
 * Bearer-only host facts: process directories plus the temp folder, the
 * profile known folders, and the process identity (user, admin/elevated
 * state, integrity level). No filesystem capability is required (like
 * clipboard, and like restart-command, which already reports the full
 * executable path); the token still authenticates the loopback caller.
 */
static bool handle_host(ZhappFsGateway::State *state, SOCKET socket)
{
    std::wstring cwd;
    std::wstring module;
    std::wstring exeDir;
    std::wstring temp;
    std::string cwdUtf8;
    std::string exeUtf8;
    std::string tempUtf8;
    std::string user;
    std::string userSid;
    std::string integrity;
    bool isAdmin = false;
    bool elevated = false;
    std::string response;
    size_t slash;
    (void)state;
    if (!fetch_win32_string(fetch_working_directory, &cwd))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The working directory could not be read.");
    if (!fetch_win32_string(fetch_module_path, &module))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The executable path could not be read.");
    if (!fetch_win32_string(fetch_temp_directory, &temp))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The temp folder could not be read.");
    if (!process_identity(&user, &userSid, &isAdmin, &elevated, &integrity))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The process identity could not be read.");
    /* The working directory can drift; the executable folder is the stable
       answer for a client locating its own installation. Both stay plain
       form: these APIs predate \\?\ and never return it. */
    slash = module.find_last_of(L"\\/");
    if (slash == std::wstring::npos || !slash)
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The executable path could not be read.");
    exeDir.assign(module.c_str(), slash);
    /* GetTempPath trails a backslash; the contract shows the plain folder. */
    while (temp.size() > 3 &&
           (temp[temp.size() - 1] == L'\\' || temp[temp.size() - 1] == L'/'))
        temp.erase(temp.size() - 1);
    if (!wide_to_utf8(cwd.c_str(), cwd.size(), &cwdUtf8) ||
        !wide_to_utf8(exeDir.c_str(), exeDir.size(), &exeUtf8) ||
        !wide_to_utf8(temp.c_str(), temp.size(), &tempUtf8))
        return send_error(socket, 500, "Internal Server Error",
                          "encoding_error",
                          "A host path could not be encoded.");
    response = "{\"cwd\":";
    append_json_string(&response, cwdUtf8);
    response.append(",\"exeDir\":");
    append_json_string(&response, exeUtf8);
    response.append(",\"temp\":");
    append_json_string(&response, tempUtf8);
    {
        std::string knownFolder;
        unsigned long i;
        for (i = 0; i != sizeof(KNOWN_FOLDER_FIELDS) /
                            sizeof(KNOWN_FOLDER_FIELDS[0]); ++i)
        {
            response.append(",\"");
            response.append(KNOWN_FOLDER_FIELDS[i].name);
            response.append("\":");
            if (known_folder_path(KNOWN_FOLDER_FIELDS[i].folder,
                                  &knownFolder))
                append_json_string(&response, knownFolder);
            else
                response.append("null");
        }
    }
    response.append(",\"user\":");
    append_json_string(&response, user);
    response.append(",\"userSid\":");
    append_json_string(&response, userSid);
    response.append(",\"isAdmin\":");
    response.append(isAdmin ? "true" : "false");
    response.append(",\"elevated\":");
    response.append(elevated ? "true" : "false");
    response.append(",\"integrity\":");
    append_json_string(&response, integrity);
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8",
                         response);
}
#endif

static bool warn_skipped_folder(SOCKET socket, const std::wstring &folder,
                                DWORD error)
{
    std::string path;
    std::wstring stripped;
    strip_long_prefix(folder, &stripped);
    if (!wide_to_utf8(stripped.c_str(), stripped.size(), &path))
        return send_list_error_record(socket, "encoding_error",
                                      "Could not encode a path.");
    if (error == ERROR_ACCESS_DENIED)
        return send_warning_record(socket, "access_denied", path,
                                   "Access to the folder was denied.");
    if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION)
        return send_warning_record(socket, "sharing_violation", path,
                                   "The folder is in use by another program.");
    return send_warning_record(socket, "io_error", path,
                               "The folder could not be enumerated.");
}

static bool list_directory(ZhappFsGateway::State *state, SOCKET socket,
                           const std::wstring &directory, const std::string &glob,
                           bool recursive, bool includeDirectories,
                           bool includeReparsePoints)
{
    unsigned long matches = 0;
    unsigned long visited = 0;
    std::vector<std::wstring> pending;
    (void)state;
    pending.push_back(directory);
    if (!send_stream_headers(socket)) return false;
    while (!pending.empty())
    {
        std::wstring current = pending.back();
        pending.pop_back();
        std::wstring search;
        WIN32_FIND_DATAW data;
        HANDLE find;
        DWORD error;
        if (!path_join(current, L"*", &search))
            return send_list_error_record(socket, "path_too_long",
                                          "The path is too long.");
        find = FindFirstFileW(search.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE)
        {
            error = GetLastError();
            /* An empty (or concurrently removed) directory contributes
               nothing; any other failure skips the folder with a warning
               and the walk carries on. */
            if (error == ERROR_FILE_NOT_FOUND) continue;
            if (!warn_skipped_folder(socket, current, error)) return false;
            continue;
        }
        do
        {
            std::wstring child;
            std::wstring stripped;
            std::string childUtf8;
            std::string relative;
            std::string record;
            bool isDirectory;
            bool reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L"..")) continue;
            if (++visited % 1000 == 0 && peer_closed_probe(socket))
            { FindClose(find); return false; }
            isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (reparse && !includeReparsePoints) continue;
            if (!path_join(current, data.cFileName, &child))
            { FindClose(find); return send_list_error_record(socket, "path_too_long", "The path is too long."); }
            /* Records carry the plain form; the API contract is unchanged. */
            strip_long_prefix(child, &stripped);
            if (!wide_to_utf8(stripped.c_str(), stripped.size(), &childUtf8) ||
                !wide_to_utf8(data.cFileName, wcslen(data.cFileName), &relative))
            { FindClose(find); return send_list_error_record(socket, "encoding_error", "Could not encode a filename."); }
            if (current != directory)
            {
                size_t baseLength = directory.size();
                if (baseLength && directory[baseLength - 1] != L'\\' &&
                    directory[baseLength - 1] != L'/') ++baseLength;
                std::wstring relativeWide = child.substr(baseLength);
                if (!wide_to_utf8(relativeWide.c_str(), relativeWide.size(), &relative))
                { FindClose(find); return send_list_error_record(socket, "encoding_error", "Could not encode a filename."); }
            }
            {
                size_t slash;
                for (slash = 0; slash < relative.size(); ++slash)
                    if (relative[slash] == '\\') relative[slash] = '/';
            }
            if ((!isDirectory || includeDirectories) && glob_match(glob.c_str(), relative.c_str()))
            {
                unsigned __int64 size = ((unsigned __int64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
                if (!build_list_record(&record, childUtf8, relative, isDirectory ? "directory" : "file",
                                       size, data.ftLastWriteTime,
                                       data.ftCreationTime, data.ftLastAccessTime,
                                       data.dwFileAttributes))
                { FindClose(find); return send_list_error_record(socket, "encoding_error", "Could not encode a filename."); }
                if (!send_all(socket, record.data(), record.size()))
                { FindClose(find); return false; }
                ++matches;
            }
            if (recursive && isDirectory && (!reparse || includeReparsePoints))
                pending.push_back(child);
        } while (FindNextFileW(find, &data));
        error = GetLastError();
        FindClose(find);
        if (error != ERROR_NO_MORE_FILES && !warn_skipped_folder(socket, current, error))
            return false;
    }
    return send_end_record(socket, matches);
}

static bool handle_list(ZhappFsGateway::State *state, SOCKET socket,
                        const std::string &body)
{
    ParsedJson json;
    std::wstring directory;
    std::string glob;
    if (!parse_json(body, &json) || json.directory.empty() || !absolute_path(json.directory, &directory))
        return send_error(socket, 400, "Bad Request", "invalid_request", "A valid absolute directory is required.");
    if (!require_permission(state, socket, directory, ZhappFsGateway::PermissionRead)) return false;
    glob = json.glob.empty() ? (json.recursive ? "**" : "*") : json.glob;
    if (glob.size() > 1024 || glob.find('\\') != std::string::npos || glob.find('\0') != std::string::npos)
        return send_error(socket, 400, "Bad Request", "invalid_glob", "The glob is invalid.");
    /* One attribute check before any headers: a missing or non-directory
       root keeps a real status, so the walk itself never needs a dual-mode
       error path. */
    {
        DWORD attributes = GetFileAttributesW(directory.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            !(attributes & FILE_ATTRIBUTE_DIRECTORY))
            return send_error(socket, 404, "Not Found", "not_found",
                              "The directory was not found.");
    }
    return list_directory(state, socket, directory, glob, json.recursive,
                          json.includeDirectories, json.includeReparsePoints);
}

/*
 * aclapi.h is unusable in this WDK (it includes the DDK-only accctrl.h),
 * so the one function and two constants stats needs are declared here.
 * Values from Microsoft Learn; advapi32.lib is already linked.
 */
#ifndef ZHAPP_ACLAPI_DECLARED
#define ZHAPP_ACLAPI_DECLARED
typedef enum _ZHAPP_SE_OBJECT_TYPE
{
    ZHAPP_SE_UNKNOWN_OBJECT_TYPE = 0,
    ZHAPP_SE_FILE_OBJECT = 1
} ZHAPP_SE_OBJECT_TYPE;
typedef DWORD ZHAPP_SECURITY_INFORMATION;
#define ZHAPP_OWNER_SECURITY_INFORMATION 0x00000001
extern "C" DWORD WINAPI GetSecurityInfo(HANDLE pObject,
    ZHAPP_SE_OBJECT_TYPE ObjectType, ZHAPP_SECURITY_INFORMATION SecurityInfo,
    PSID *ppsidOwner, PSID *ppsidGroup, PACL *ppDacl, PACL *ppSacl,
    PSECURITY_DESCRIPTOR *ppSecurityDescriptor);
#endif

/*
 * Owner identity without following reparse points. The handle opens with
 * OPEN_REPARSE_POINT so a link reports its own owner, matching stats'
 * report-never-follow rule; only OWNER_SECURITY_INFORMATION is read, never
 * the DACL. Returns false (the caller emits nulls) when the owner cannot be
 * read; a name that does not resolve keeps the SID with an empty account.
 * openError, when non-null, receives the open's error code for lock
 * detection.
 */
static bool stat_owner_sid(const std::wstring &path, std::wstring *sid,
                           std::wstring *account, DWORD *openError)
{
    HANDLE file;
    PSECURITY_DESCRIPTOR descriptor = 0;
    PSID owner = 0;
    wchar_t *sidText = 0;
    wchar_t name[256];
    DWORD nameLength = sizeof(name) / sizeof(name[0]);
    wchar_t domain[256];
    DWORD domainLength = sizeof(domain) / sizeof(domain[0]);
    SID_NAME_USE use = SidTypeUnknown;
    bool ok = false;

    sid->assign(L"", 0);
    account->assign(L"", 0);
    if (openError) *openError = 0;
    file = CreateFileW(path.c_str(), READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, 0);
    if (file == INVALID_HANDLE_VALUE)
    {
        if (openError) *openError = GetLastError();
        return false;
    }
    if (GetSecurityInfo(file, ZHAPP_SE_FILE_OBJECT,
                        ZHAPP_OWNER_SECURITY_INFORMATION,
                        &owner, 0, 0, 0, &descriptor) != ERROR_SUCCESS ||
        !owner || !ConvertSidToStringSidW(owner, &sidText) || !sidText)
        goto cleanup;
    sid->assign(sidText, wcslen(sidText));
    ok = true;
    if (LookupAccountSidW(0, owner, name, &nameLength, domain, &domainLength,
                          &use) &&
        name[0] && domain[0])
    {
        account->assign(domain, wcslen(domain));
        account->push_back(L'\\');
        account->append(name);
    }

cleanup:
    if (sidText) LocalFree(sidText);
    if (descriptor) LocalFree(descriptor);
    CloseHandle(file);
    return ok;
}

/*
 * Access probes: open the object the way each operation would and report the
 * open's error code (0 for success). Locks read the same as denials for the
 * booleans (false either way answers "can I right now"); callers check
 * sharing_violation on the code to set the locked flag. Nothing is modified
 * and handles close immediately. Delete probes carry OPEN_REPARSE_POINT so a
 * link tests the link itself; read/write probes follow links like the
 * operations do.
 */
static DWORD probe_open_error(const std::wstring &path, DWORD access,
                              bool reparse)
{
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    HANDLE file;
    if (reparse) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    file = CreateFileW(path.c_str(), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
        OPEN_EXISTING, flags, 0);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(file);
    return 0;
}

/* Sharing and byte-range-lock conflicts mean "in use", distinct from denial. */
static bool sharing_violation(DWORD error)
{
    return error == ERROR_SHARING_VIOLATION ||
           error == ERROR_LOCK_VIOLATION;
}

static bool handle_stats(ZhappFsGateway::State *state, SOCKET socket,
                         const std::string &body)
{
    ParsedJson json;
    std::string response;
    unsigned long i;
    char endRecord[96];
    int endLength;
    if (!parse_json(body, &json) || json.paths.empty())
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A non-empty paths array is required.");
    if (json.paths.size() > MAX_STATS_PATHS)
        return send_error(socket, 413, "Payload Too Large", "stats_limit",
                          "Too many paths were requested.");
    for (i = 0; i != (unsigned long)json.paths.size(); ++i)
    {
        std::wstring path;
        DWORD attributes;
        std::string name;
        const char *kind;
        unsigned __int64 size;
        FILETIME ctime;
        FILETIME atime;
        FILETIME mtime;
        WIN32_FILE_ATTRIBUTE_DATA info;
        size_t slash;
        /* Absolute-path rejection mirrors list/read: error record, not failure. */
        if (json.paths[i].empty() || !absolute_path(json.paths[i], &path))
        {
            std::string entry = "{\"path\":";
            append_json_string(&entry, json.paths[i]);
            entry.append(",\"error\":{\"code\":\"invalid_path\","
                         "\"message\":\"The path is not an absolute Windows path.\"}}\n");
            if (response.size() + entry.size() > state->options.maxListBytes)
                return send_error(socket, 413, "Payload Too Large", "list_limit",
                                  "The stats result is too large.");
            response.append(entry);
            continue;
        }
        if (!require_permission(state, socket, path, ZhappFsGateway::PermissionRead))
            return false;
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info))
        {
            int status; const char *reason; const char *code; const char *message;
            std::string entry;
            make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
            entry = "{\"path\":"; append_json_string(&entry, json.paths[i]);
            entry.append(",\"error\":{\"code\":"); append_json_string(&entry, code);
            entry.append(",\"message\":"); append_json_string(&entry, message);
            entry.append(",\"status\":"); append_format(&entry, "%I64u", (unsigned __int64)status);
            entry.append("}}\n");
            if (response.size() + entry.size() > state->options.maxListBytes)
                return send_error(socket, 413, "Payload Too Large", "list_limit",
                                  "The stats result is too large.");
            response.append(entry);
            continue;
        }
        attributes = info.dwFileAttributes;
        size = ((unsigned __int64)info.nFileSizeHigh << 32) | info.nFileSizeLow;
        ctime = info.ftCreationTime;
        atime = info.ftLastAccessTime;
        mtime = info.ftLastWriteTime;
        kind = (attributes & FILE_ATTRIBUTE_DIRECTORY) ? "directory" : "file";
        /* compat_stl string has no find_last_of/substr: scan manually. */
        slash = std::string::npos;
        {
            size_t k;
            for (k = 0; k != json.paths[i].size(); ++k)
                if (json.paths[i][k] == '\\' || json.paths[i][k] == '/') slash = k;
        }
        if (slash == std::string::npos) name = json.paths[i];
        else
        {
            size_t k;
            name.clear();
            for (k = slash + 1; k != json.paths[i].size(); ++k)
                name.push_back(json.paths[i][k]);
        }
        if (kind[0] == 'd') size = 0; /* directory size is not recursive */
        {
            std::string record;
            std::wstring ownerSid;
            std::wstring ownerAccount;
            std::string ownerUtf8;
            std::string accountUtf8;
            bool haveOwner;
            bool haveAccount;
            DWORD probeError = 0;
            DWORD ownerError = 0;
            bool locked = false;
            if (!append_list_record(&record, json.paths[i], name, kind,
                                    size, mtime, ctime, atime, attributes,
                                    state->options.maxListBytes))
                return send_error(socket, 413, "Payload Too Large", "list_limit",
                                  "The stats result is too large.");
            /* Stats-only enrichment: list shares the builder above and must
               not see these fields. The record always ends "}\n"; drop it
               and append the new fields with a fresh terminator. */
            if (record.size() < 2 || record[record.size() - 2] != '}' ||
                record[record.size() - 1] != '\n')
                return send_error(socket, 500, "Internal Server Error",
                                  "encoding_error",
                                  "A stats record could not be encoded.");
            {
                /* compat string has no truncate: copy without the "}\n". */
                std::string prefix;
                prefix.assign(record.data(), record.size() - 2);
                record = prefix;
            }
            haveOwner = stat_owner_sid(path, &ownerSid, &ownerAccount,
                                       &ownerError);
            locked = locked || sharing_violation(ownerError);
            haveAccount = haveOwner && !ownerAccount.empty() &&
                wide_to_utf8(ownerAccount.c_str(), ownerAccount.size(),
                             &accountUtf8);
            if (haveOwner && !wide_to_utf8(ownerSid.c_str(), ownerSid.size(),
                                           &ownerUtf8))
                return send_error(socket, 500, "Internal Server Error",
                                  "encoding_error",
                                  "A stats record could not be encoded.");
            record.append(",\"owner\":");
            if (haveOwner) append_json_string(&record, ownerUtf8);
            else record.append("null");
            record.append(",\"ownerName\":");
            if (haveAccount) append_json_string(&record, accountUtf8);
            else record.append("null");
            record.append(",\"access\":{\"read\":");
            probeError = probe_open_error(path, GENERIC_READ, false);
            locked = locked || sharing_violation(probeError);
            record.append(probeError == 0 ? "true" : "false");
            record.append(",\"write\":");
            probeError = probe_open_error(path, GENERIC_WRITE, false);
            locked = locked || sharing_violation(probeError);
            record.append(probeError == 0 ? "true" : "false");
            record.append(",\"delete\":");
            probeError = probe_open_error(path, DELETE, true);
            locked = locked || sharing_violation(probeError);
            record.append(probeError == 0 ? "true" : "false");
            record.append("},\"locked\":");
            record.append(locked ? "true" : "false");
            record.append("}\n");
            if (response.size() + record.size() > state->options.maxListBytes)
                return send_error(socket, 413, "Payload Too Large", "list_limit",
                                  "The stats result is too large.");
            response.append(record);
        }
    }
    endLength = _snprintf(endRecord, sizeof(endRecord) - 1,
                          "{\"type\":\"end\",\"count\":%lu}\n",
                          (unsigned long)json.paths.size());
    if (endLength < 0 || response.size() + (size_t)endLength > state->options.maxListBytes)
        return send_error(socket, 413, "Payload Too Large", "list_limit",
                          "The stats result is too large.");
    endRecord[sizeof(endRecord) - 1] = 0;
    response.append(endRecord, (size_t)endLength);
    return send_response(socket, 200, "OK", "application/x-ndjson; charset=utf-8", response);
}

#ifdef ZHAPP_FILE_MANAGER
static const char *drive_type_name(UINT type)
{
    switch (type)
    {
    case DRIVE_REMOVABLE: return "removable";
    case DRIVE_FIXED: return "fixed";
    case DRIVE_REMOTE: return "remote";
    case DRIVE_CDROM: return "cdrom";
    case DRIVE_RAMDISK: return "ramdisk";
    case DRIVE_NO_ROOT_DIR: return "no_root";
    default: return "unknown";
    }
}

static bool handle_drives(ZhappFsGateway::State *state, SOCKET socket)
{
    wchar_t systemDir[32768];
    wchar_t systemVolume[32768];
    wchar_t roots[4096];
    DWORD length;
    const wchar_t *cursor;
    std::string body("[");
    bool first = true;
    if (!require_capability(state, socket, ZhappFsGateway::PermissionRead))
        return false;
    if (!GetSystemDirectoryW(systemDir,
                             sizeof(systemDir) / sizeof(systemDir[0])) ||
        !GetVolumePathNameW(systemDir, systemVolume,
                            sizeof(systemVolume) / sizeof(systemVolume[0])))
        systemVolume[0] = 0;
    length = GetLogicalDriveStringsW(sizeof(roots) / sizeof(roots[0]), roots);
    if (!length || length >= sizeof(roots) / sizeof(roots[0]))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The drive list could not be read.");
    for (cursor = roots; *cursor; cursor += wcslen(cursor) + 1)
    {
        UINT type = GetDriveTypeW(cursor);
        std::string rootUtf8;
        std::string label;
        std::string filesystem;
        DWORD serial = 0;
        unsigned __int64 freeBytes = 0;
        unsigned __int64 totalBytes = 0;
        bool haveInfo = false;
        bool haveSpace = false;
        bool query = type == DRIVE_FIXED || type == DRIVE_RAMDISK ||
                     type == DRIVE_REMOVABLE;
        DWORD oldMode = 0;
        bool restoreMode = false;
        if (!wide_to_utf8(cursor, wcslen(cursor), &rootUtf8))
            return send_error(socket, 500, "Internal Server Error", "io_error",
                              "The drive list could not be encoded.");
        /*
         * A disconnected share or an empty optical drive can block label
         * and capacity calls, so only fixed, RAM and removable volumes
         * are queried, and removable ones run with critical-error dialogs
         * suppressed; anything slow then costs only this request's
         * worker.  Remote, optical and unknown volumes report nulls.
         */
        if (type == DRIVE_REMOVABLE)
            restoreMode = SetThreadErrorMode(SEM_FAILCRITICALERRORS,
                                             &oldMode) != FALSE;
        if (query)
        {
            wchar_t labelWide[256];
            wchar_t fsWide[32];
            ULARGE_INTEGER freeAvailable;
            ULARGE_INTEGER totalSize;
            if (GetVolumeInformationW(cursor, labelWide,
                                      sizeof(labelWide) / sizeof(labelWide[0]),
                                      &serial, 0, 0, fsWide,
                                      sizeof(fsWide) / sizeof(fsWide[0])) &&
                wide_to_utf8(labelWide, wcslen(labelWide), &label) &&
                wide_to_utf8(fsWide, wcslen(fsWide), &filesystem))
                haveInfo = true;
            if (GetDiskFreeSpaceExW(cursor, &freeAvailable, &totalSize, 0))
            {
                freeBytes = freeAvailable.QuadPart;
                totalBytes = totalSize.QuadPart;
                haveSpace = true;
            }
        }
        if (restoreMode)
        {
            DWORD ignored = 0;
            SetThreadErrorMode(oldMode, &ignored);
        }
        if (!first) body.push_back(',');
        first = false;
        body.append("{\"path\":");
        append_json_string(&body, rootUtf8);
        body.append(",\"type\":");
        append_json_string(&body, drive_type_name(type));
        body.append(",\"label\":");
        if (haveInfo) append_json_string(&body, label); else body.append("null");
        body.append(",\"filesystem\":");
        if (haveInfo) append_json_string(&body, filesystem); else body.append("null");
        body.append(",\"free\":");
        if (haveSpace) append_format(&body, "%I64u", freeBytes); else body.append("null");
        body.append(",\"total\":");
        if (haveSpace) append_format(&body, "%I64u", totalBytes); else body.append("null");
        body.append(",\"serial\":");
        if (haveInfo) append_format(&body, "%I64u", (unsigned __int64)serial); else body.append("null");
        body.append(",\"isSystem\":");
        body.append(systemVolume[0] && !_wcsicmp(systemVolume, cursor) ? "true" : "false");
        body.append("}");
    }
    body.push_back(']');
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", body);
}
#endif

static DWORD WINAPI worker_entry(void *parameter)
{
    WorkerContext *worker = (WorkerContext *)parameter;
    ZhappFsGateway::State *state = worker->state;
    DWORD timeout = state->options.ioTimeoutMs;
    setsockopt(worker->socket, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
    setsockopt(worker->socket, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
    state->owner->HandleConnection(worker->socket);
    closesocket(worker->socket);
    if (InterlockedDecrement(&state->workers) == 0) SetEvent(state->noWorkers);
    HeapFree(GetProcessHeap(), 0, worker);
    return 0;
}

static DWORD WINAPI accept_entry(void *parameter)
{
    ZhappFsGateway::State *state = (ZhappFsGateway::State *)parameter;
    while (!InterlockedCompareExchange(&state->stopping, 0, 0))
    {
        SOCKET client = accept(state->listenSocket, 0, 0);
        WorkerContext *worker;
        HANDLE thread;
        if (client == INVALID_SOCKET)
        {
            if (InterlockedCompareExchange(&state->stopping, 0, 0)) break;
            continue;
        }
        if (!peer_is_loopback(client))
        {
            send_error(client, 403, "Forbidden", "loopback_only", "The gateway accepts loopback connections only.");
            closesocket(client);
            continue;
        }
        if ((unsigned long)InterlockedIncrement(&state->workers) > state->options.maxConcurrent)
        {
            InterlockedDecrement(&state->workers);
            send_error(client, 429, "Too Many Requests", "concurrency_limit", "The gateway is busy.");
            closesocket(client);
            continue;
        }
        ResetEvent(state->noWorkers);
        worker = (WorkerContext *)HeapAlloc(GetProcessHeap(), 0, sizeof(*worker));
        if (!worker)
        { InterlockedDecrement(&state->workers); closesocket(client); continue; }
        worker->state = state; worker->socket = client;
        thread = CreateThread(0, 0, worker_entry, worker, 0, 0);
        if (!thread)
        { HeapFree(GetProcessHeap(), 0, worker); InterlockedDecrement(&state->workers); closesocket(client); continue; }
        CloseHandle(thread);
    }
    return 0;
}

ZhappFsGateway::Options::Options() : port(0), maxReadBytes(MAX_DEFAULT_READ),
    maxWriteBytes(MAX_DEFAULT_WRITE), maxListBytes(MAX_DEFAULT_LIST),
    maxConcurrent(MAX_DEFAULT_CONCURRENT), ioTimeoutMs(DEFAULT_TIMEOUT) {}

ZhappFsGateway::ZhappFsGateway() : state_(new State) { state_->owner = this; }

ZhappFsGateway::~ZhappFsGateway()
{
    Stop();
    delete state_;
    state_ = 0;
}

bool ZhappFsGateway::SetApplicationIdentity(const ApplicationIdentity *identity)
{
    unsigned char hash[32];
    if (!identity || state_->prepared || state_->listenSocket != INVALID_SOCKET ||
        !make_identity_hash(identity, hash)) return false;
    CopyMemory(state_->identityHash, hash, sizeof(hash));
    state_->identityReady = true;
    state_->permissionFile.assign(L"", 0);
    EnterCriticalSection(&state_->permissionLock);
    state_->permissions.clear();
    LeaveCriticalSection(&state_->permissionLock);
    return true;
}

void ZhappFsGateway::SetAllowedAccess(unsigned long access)
{
    EnterCriticalSection(&state_->permissionLock);
    state_->allowMask = access;
    state_->allowFilter = true;
    LeaveCriticalSection(&state_->permissionLock);
}

void ZhappFsGateway::SetPermissionCallback(PermissionCallback callback,
                                            void *context)
{
    EnterCriticalSection(&state_->permissionLock);
    state_->permissionCallback = callback;
    state_->permissionContext = context;
    LeaveCriticalSection(&state_->permissionLock);
}

void ZhappFsGateway::SetNativeDialogCallback(NativeDialogCallback callback,
                                             void *context)
{
    EnterCriticalSection(&state_->permissionLock);
    state_->nativeDialogCallback = callback;
    state_->nativeDialogContext = context;
    LeaveCriticalSection(&state_->permissionLock);
}

bool ZhappFsGateway::SetStoragePath(const char *pathUtf8)
{
    std::wstring path;
    if (!pathUtf8 || !absolute_path(std::string(pathUtf8), &path)) return false;
    state_->storagePath.assign(pathUtf8, strlen(pathUtf8));
    return true;
}

bool ZhappFsGateway::RequestPermission(const char *pathUtf8,
                                       unsigned long access,
                                       unsigned long scope)
{
    std::wstring path;
    if (!pathUtf8 || !absolute_path(std::string(pathUtf8), &path) ||
        !valid_access(access) || !valid_scope(scope))
        return false;
    return request_permission(state_, path, access, scope);
}

bool ZhappFsGateway::Prepare(const Options *options, const char *resumeToken)
{
    unsigned char randomBytes[16];
    HCRYPTPROV provider;
    if (state_->prepared || state_->listenSocket != INVALID_SOCKET) return false;
    if (resumeToken && !valid_resume_token(resumeToken)) return false;
    state_->options = options ? *options : Options();
    if (!state_->options.maxConcurrent || !state_->options.maxReadBytes ||
        !state_->options.maxWriteBytes || !state_->options.maxListBytes ||
        !state_->options.ioTimeoutMs) return false;
    if (!state_->identityReady) return false;
    state_->permissionFile.assign(L"", 0);
    (void)load_permissions(state_);
    if (resumeToken)
    {
        strncpy(state_->token, resumeToken, sizeof(state_->token) - 1);
        state_->token[sizeof(state_->token) - 1] = 0;
    }
    else
    {
        provider = 0;
        if (!CryptAcquireContextW(&provider, 0, 0, PROV_RSA_FULL,
                                  CRYPT_VERIFYCONTEXT | CRYPT_SILENT) ||
            !CryptGenRandom(provider, sizeof(randomBytes), randomBytes))
        {
            if (provider) CryptReleaseContext(provider, 0);
            return false;
        }
        CryptReleaseContext(provider, 0);
        {
            std::string token;
            base64url_encode(randomBytes, sizeof(randomBytes), &token);
            strncpy(state_->token, token.c_str(), sizeof(state_->token) - 1);
            state_->token[sizeof(state_->token) - 1] = 0;
        }
    }
    _snprintf(state_->fragment, sizeof(state_->fragment) - 1,
              "#zhapp_token=%s", state_->token);
    state_->fragment[sizeof(state_->fragment) - 1] = 0;
    state_->prepared = true;
    return true;
}

void ZhappFsGateway::RevokePermissions()
{
    EnterCriticalSection(&state_->permissionPromptLock);
    EnterCriticalSection(&state_->permissionLock);
    state_->permissions.clear();
    if (state_->identityReady)
        (void)save_permissions_locked(state_);
    LeaveCriticalSection(&state_->permissionLock);
    LeaveCriticalSection(&state_->permissionPromptLock);
}

bool ZhappFsGateway::Start(const Options *options)
{
    WSADATA data;
    sockaddr_in address;
    int addressLength;
    ZhappTraceInstall();
    TRACE_EVENT("gateway-start");
    if (state_->listenSocket != INVALID_SOCKET) return false;
    if (!state_->prepared && !Prepare(options)) return false;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    state_->noWorkers = CreateEvent(0, TRUE, TRUE, 0);
    if (!state_->noWorkers) { WSACleanup(); return false; }
    state_->listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (state_->listenSocket == INVALID_SOCKET) { CloseHandle(state_->noWorkers); state_->noWorkers = 0; WSACleanup(); return false; }
    memset(&address, 0, sizeof(address)); address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); address.sin_port = htons(state_->options.port);
    if (bind(state_->listenSocket, (sockaddr *)&address, sizeof(address)) == SOCKET_ERROR ||
        listen(state_->listenSocket, (int)state_->options.maxConcurrent) == SOCKET_ERROR)
    { closesocket(state_->listenSocket); state_->listenSocket = INVALID_SOCKET; CloseHandle(state_->noWorkers); state_->noWorkers = 0; WSACleanup(); return false; }
    addressLength = sizeof(address);
    if (getsockname(state_->listenSocket, (sockaddr *)&address, &addressLength) == SOCKET_ERROR)
    { closesocket(state_->listenSocket); state_->listenSocket = INVALID_SOCKET; CloseHandle(state_->noWorkers); state_->noWorkers = 0; WSACleanup(); return false; }
    state_->port = ntohs(address.sin_port);
    InterlockedExchange(&state_->stopping, 0);
    state_->acceptThread = CreateThread(0, 0, accept_entry, state_, 0, 0);
    if (!state_->acceptThread) { closesocket(state_->listenSocket); state_->listenSocket = INVALID_SOCKET; CloseHandle(state_->noWorkers); state_->noWorkers = 0; WSACleanup(); return false; }
    return true;
}

void ZhappFsGateway::Stop()
{
    if (state_->listenSocket != INVALID_SOCKET)
    {
        InterlockedExchange(&state_->stopping, 1);
        closesocket(state_->listenSocket);
        state_->listenSocket = INVALID_SOCKET;
        if (state_->acceptThread) { WaitForSingleObject(state_->acceptThread, INFINITE); CloseHandle(state_->acceptThread); state_->acceptThread = 0; }
        if (state_->noWorkers) WaitForSingleObject(state_->noWorkers, INFINITE);
        if (state_->noWorkers) { CloseHandle(state_->noWorkers); state_->noWorkers = 0; }
        WSACleanup();
    }
    state_->port = 0;
    state_->prepared = false;
    state_->token[0] = 0;
    state_->fragment[0] = 0;
}

/* Sends 405 method_not_allowed and returns false unless request.method
 * equals `method` (case-insensitive, as today). */
static bool require_method(SOCKET socket, const Request &request,
                           const char *method, const char *message)
{
    if (ascii_equal_ci(request.method, method)) return true;
    send_error(socket, 405, "Method Not Allowed", "method_not_allowed",
               message);
    return false;
}

/* For POST+JSON routes: sends 413 body_limit ("The JSON request is too
 * large.") when request.contentLength > MAX_JSON_BYTES, then reads the body
 * with receive_body and sends 400 invalid_body (with invalidBodyMessage) on
 * failure.  Returns true with *body filled when the handler may run; returns
 * false after the error has already been sent. */
static bool read_json_body(SOCKET socket, const Request &request,
                           const char *bodyInitial, size_t bodyInitialSize,
                           const char *invalidBodyMessage, std::string *body)
{
    if (request.contentLength > MAX_JSON_BYTES)
    {
        send_error(socket, 413, "Payload Too Large", "body_limit",
                   "The JSON request is too large.");
        return false;
    }
    if (!receive_body(socket, bodyInitial, bodyInitialSize,
                      request.contentLength, body))
    {
        send_error(socket, 400, "Bad Request", "invalid_body",
                   invalidBodyMessage);
        return false;
    }
    return true;
}

/* The single query-token exception (see AGENTS.md): the read-only media
   stream route carries its token as ?t= because <video>/<audio> cannot
   send an Authorization header. Every other route keeps bearer auth and
   rejects query tokens by exact-match dispatch. */
static bool stream_path_matches(const char *target)
{
    static const char path[] = "/__zhapp/fs/v1/stream";
    const char *mark = strchr(target, '?');
    size_t length = mark ? (size_t)(mark - target) : strlen(target);
    size_t i;
    if (length != sizeof(path) - 1) return false;
    for (i = 0; i < length; ++i)
    {
        char a = target[i];
        char b = path[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

static bool stream_query_value(const char *target, const char *name,
                               std::string *out, size_t maxLength)
{
    const char *query;
    size_t nameLength;
    if (!target || !name || !out) return false;
    out->clear();
    query = strchr(target, '?');
    if (!query) return false;
    ++query;
    nameLength = strlen(name);
    while (*query)
    {
        const char *partEnd = strchr(query, '&');
        const char *equals;
        size_t keyLength;
        size_t valueLength;
        if (!partEnd) partEnd = query + strlen(query);
        equals = strchr(query, '=');
        if (!equals || equals > partEnd) equals = partEnd;
        keyLength = (size_t)(equals - query);
        if (keyLength == nameLength && memcmp(query, name, nameLength) == 0)
        {
            const char *text = equals < partEnd ? equals + 1 : partEnd;
            valueLength = (size_t)(partEnd - text);
            if (valueLength > maxLength) return false;
            out->assign(text, valueLength);
            return true;
        }
        query = *partEnd ? partEnd + 1 : partEnd;
    }
    return false;
}

static const char *stream_mime_type(const char *utf8Path)
{
    const char *slash = strrchr(utf8Path, '/');
    const char *back = strrchr(utf8Path, '\\');
    const char *name = utf8Path;
    const char *dot;
    if (slash && slash + 1 > name) name = slash + 1;
    if (back && back + 1 > name) name = back + 1;
    dot = strrchr(name, '.');
    if (!dot) return "application/octet-stream";
    if (ascii_equal_ci(dot, ".mp4")) return "video/mp4";
    if (ascii_equal_ci(dot, ".m4v")) return "video/x-m4v";
    if (ascii_equal_ci(dot, ".webm")) return "video/webm";
    if (ascii_equal_ci(dot, ".mp3")) return "audio/mpeg";
    if (ascii_equal_ci(dot, ".m4a")) return "audio/mp4";
    if (ascii_equal_ci(dot, ".wav")) return "audio/wav";
    if (ascii_equal_ci(dot, ".ogg")) return "audio/ogg";
    if (ascii_equal_ci(dot, ".flac")) return "audio/flac";
    return "application/octet-stream";
}

/* Single-range parser: 0 sends the whole file (200), 1 sends *start..*end
   (206), 2 is unsatisfiable (416). A missing, multi-range (comma), or
   malformed Range header is 0; only a well-formed but past-EOF range is 2. */
static int parse_stream_range(const char *header, unsigned __int64 size,
                              unsigned __int64 *start, unsigned __int64 *end)
{
    const char *value;
    unsigned __int64 first;
    unsigned __int64 last;
    bool haveLast;
    *start = 0;
    *end = size ? size - 1 : 0;
    if (!header || !header[0]) return 0;
    if (!ascii_starts_ci(header, "bytes=")) return 0;
    value = header + 6;
    while (*value == ' ' || *value == '\t') ++value;
    if (strchr(value, ',')) return 0;
    if (*value == '-')
    {
        unsigned __int64 count = 0;
        bool haveDigits = false;
        ++value;
        while (*value >= '0' && *value <= '9')
        {
            unsigned int digit = (unsigned int)(*value++ - '0');
            haveDigits = true;
            if (count > (((unsigned __int64)-1) - digit) / 10) return 0;
            count = count * 10 + digit;
        }
        while (*value == ' ' || *value == '\t') ++value;
        if (!haveDigits || *value) return 0;
        if (!count || !size) return 2;
        if (count >= size) { *start = 0; *end = size - 1; }
        else { *start = size - count; *end = size - 1; }
        return 1;
    }
    first = 0;
    {
        bool haveDigits = false;
        while (*value >= '0' && *value <= '9')
        {
            unsigned int digit = (unsigned int)(*value++ - '0');
            haveDigits = true;
            if (first > (((unsigned __int64)-1) - digit) / 10) return 0;
            first = first * 10 + digit;
        }
        if (!haveDigits) return 0;
    }
    if (*value != '-') return 0;
    ++value;
    haveLast = false;
    last = 0;
    while (*value >= '0' && *value <= '9')
    {
        unsigned int digit = (unsigned int)(*value++ - '0');
        haveLast = true;
        if (last > (((unsigned __int64)-1) - digit) / 10) return 0;
        last = last * 10 + digit;
    }
    while (*value == ' ' || *value == '\t') ++value;
    if (*value) return 0;
    if (!size || first >= size) return 2;
    if (haveLast)
    {
        if (last < first) return 2;
        if (last >= size) last = size - 1;
        *start = first;
        *end = last;
    }
    else
    {
        *start = first;
        *end = size - 1;
    }
    return 1;
}

static bool handle_stream(ZhappFsGateway::State *state, SOCKET socket,
                          const Request &request)
{
    std::string token;
    std::string encoded;
    std::string utf8;
    std::wstring path;
    HANDLE file;
    LARGE_INTEGER fileSize;
    unsigned __int64 size;
    unsigned __int64 start;
    unsigned __int64 end;
    unsigned __int64 count;
    int rangeResult;
    const char *mime;
    char header[512];
    int length;
    bool head;
    if (!ascii_equal_ci(request.method, "GET") &&
        !ascii_equal_ci(request.method, "HEAD"))
        return send_error(socket, 405, "Method Not Allowed", "method_not_allowed",
                          "Use GET or HEAD for media streams.");
    head = ascii_equal_ci(request.method, "HEAD");
    if (!stream_query_value(request.target, "t", &token, 128) || token.empty() ||
        !state->token[0] || !constant_time_equal(token.c_str(), state->token))
        return send_error(socket, 401, "Unauthorized", "unauthorized",
                          "A valid stream token is required.");
    if (!stream_query_value(request.target, "p", &encoded, 2048) || encoded.empty() ||
        !base64url_decode(encoded.c_str(), encoded.size(), &utf8, 32767) ||
        !valid_path_text(utf8) || !absolute_path(utf8, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "A valid absolute path is required.");
    if (!require_permission(state, socket, path, ZhappFsGateway::PermissionRead))
        return false;
    {
        DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY))
            return send_error(socket, 400, "Bad Request", "not_a_file",
                              "The path is a directory.");
    }
    file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
        return send_last_error(socket, GetLastError());
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0)
    { CloseHandle(file); return send_error(socket, 500, "Internal Server Error", "io_error", "Could not read file metadata."); }
    size = (unsigned __int64)fileSize.QuadPart;
    rangeResult = parse_stream_range(request.range, size, &start, &end);
    mime = stream_mime_type(utf8.c_str());
    if (rangeResult == 2)
    {
        length = _snprintf(header, sizeof(header) - 1,
            "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%I64u\r\nAccept-Ranges: bytes\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            size);
        header[sizeof(header) - 1] = 0;
        CloseHandle(file);
        if (length < 0) return false;
        return send_all(socket, header, (size_t)length);
    }
    if (rangeResult == 1)
    {
        count = end - start + 1;
        length = _snprintf(header, sizeof(header) - 1,
            "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nContent-Length: %I64u\r\nContent-Range: bytes %I64u-%I64u/%I64u\r\nAccept-Ranges: bytes\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
            mime, count, start, end, size);
    }
    else
    {
        start = 0;
        count = size;
        length = _snprintf(header, sizeof(header) - 1,
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %I64u\r\nAccept-Ranges: bytes\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
            mime, size);
    }
    header[sizeof(header) - 1] = 0;
    if (length < 0 || (size_t)length >= sizeof(header) - 1)
    { CloseHandle(file); return false; }
    if (!send_all(socket, header, (size_t)length)) { CloseHandle(file); return false; }
    if (head) { CloseHandle(file); return true; }
    if (!send_file_range(file, start, count, socket)) { CloseHandle(file); return false; }
    CloseHandle(file);
    return true;
}

bool ZhappFsGateway::HandleRequest(SOCKET socket, const char *initial,
                                    size_t initialSize)
{
    char buffer[MAX_HEADER_BYTES];
    size_t used = 0;
    size_t headerLength = 0;
    const char *bodyInitial = 0;
    size_t bodyInitialSize = 0;
    Request request;
    std::string body;
    bool authenticated;
    int received;
    trace_stack("HandleRequest-entry");
    if (!peer_is_loopback(socket)) return send_error(socket, 403, "Forbidden", "loopback_only", "The gateway accepts loopback connections only.");
    if (initialSize)
    {
        size_t scanSize = initialSize > sizeof(buffer) ? sizeof(buffer) : initialSize;
        if (find_header_end(initial, scanSize, &headerLength))
        {
            if (headerLength > sizeof(buffer))
                return send_error(socket, 413, "Payload Too Large", "header_limit", "The request headers are too large.");
            CopyMemory(buffer, initial, headerLength);
            used = headerLength;
            bodyInitial = initial + headerLength;
            bodyInitialSize = initialSize - headerLength;
        }
        else
        {
            if (initialSize > sizeof(buffer))
                return send_error(socket, 413, "Payload Too Large", "header_limit", "The request headers are too large.");
            CopyMemory(buffer, initial, initialSize);
            used = initialSize;
        }
    }
    while (used < sizeof(buffer) && !find_header_end(buffer, used, &headerLength))
    {
        received = recv(socket, buffer + used, (int)(sizeof(buffer) - used), 0);
        if (received <= 0) return false;
        used += (size_t)received;
    }
    if (!headerLength || headerLength > sizeof(buffer)) return send_error(socket, 413, "Payload Too Large", "header_limit", "The request headers are too large.");
    if (!bodyInitial)
    {
        bodyInitial = buffer + headerLength;
        bodyInitialSize = used - headerLength;
    }
    buffer[headerLength - 2] = 0;
    {
        int parsed = parse_request(buffer, headerLength, &request);
        bool isStream;
        if (parsed == 2) return send_error(socket, 414, "URI Too Long", "target_too_long", "The request target is too long.");
        if (parsed != 0) return send_error(socket, 400, "Bad Request", "malformed_request", "The HTTP request is malformed.");
        isStream = stream_path_matches(request.target);
        if (!isStream)
        {
            authenticated = state_->token[0] && ascii_starts_ci(request.authorization, "Bearer ") &&
                            constant_time_equal(request.authorization + 7, state_->token);
            if (!authenticated) return send_error(socket, 401, "Unauthorized", "unauthorized", "A valid bearer token is required.");
        }
        if (request.chunked) return send_error(socket, 400, "Bad Request", "chunked_unsupported", "Chunked requests are not supported.");
        if (!request.hasContentLength) request.contentLength = 0;
        {
            const char *mark = strchr(request.target, '?');
            if (isStream && mark)
            {
                /* Never log the stream query: it carries the token and path. */
                char logged[64];
                size_t pathLength = (size_t)(mark - request.target);
                if (pathLength >= sizeof(logged)) pathLength = sizeof(logged) - 1;
                memcpy(logged, request.target, pathLength);
                logged[pathLength] = 0;
                TRACE_EVENT_DETAIL("request", logged);
            }
            else
                TRACE_EVENT_DETAIL("request", request.target);
        }
        if (request.contentLength > MAX_DEFAULT_WRITE || request.bodyOffset > used ||
            request.contentLength > (unsigned __int64)(used - request.bodyOffset) + MAX_DEFAULT_WRITE)
            return send_error(socket, 413, "Payload Too Large", "body_limit", "The request body is too large.");
        if (isStream)
            return handle_stream(state_, socket, request);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/read"))
    {
        if (!require_method(socket, request, "POST", "Use POST for file reads.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        return handle_read(state_, socket, body, buffer, used, false);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/open") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/folder"))
    {
        if (!require_method(socket, request, "POST", "Use POST for native dialog requests.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON dialog request is required.", &body))
            return false;
        if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/open"))
            return handle_native_open(state_, socket, body);
        return handle_native_folder(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/list") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/stats"))
    {
        bool stats = ascii_equal_ci(request.target, "/__zhapp/fs/v1/stats");
        if (!require_method(socket, request, "POST", stats ? "Use POST for file stats." : "Use POST for file listings.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        if (stats) return handle_stats(state_, socket, body);
        return handle_list(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/mkdir"))
    {
        if (!require_method(socket, request, "POST", "Use POST for directory creation.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        return handle_mkdir(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/move") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/copy") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/recycle"))
    {
        bool move = ascii_equal_ci(request.target, "/__zhapp/fs/v1/move");
        bool recycle = ascii_equal_ci(request.target, "/__zhapp/fs/v1/recycle");
        if (!require_method(socket, request, "POST", "Use POST for filesystem mutations.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        if (recycle) return handle_recycle(state_, socket, body);
        if (move) return handle_move(state_, socket, body);
        return handle_copy(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/write"))
    {
        if (!require_method(socket, request, "PUT", "Use PUT for file writes."))
            return false;
        return handle_write(state_, socket, request, bodyInitial, bodyInitialSize, false, 0);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/save"))
    {
        if (!require_method(socket, request, "PUT", "Use PUT for native file saves."))
            return false;
        return handle_native_save(state_, socket, request, bodyInitial, bodyInitialSize);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/storage"))
        return handle_storage(state_, socket, request, bodyInitial, bodyInitialSize);
    if (ascii_equal_ci(request.target, CLIPBOARD_TEXT_PATH))
        return handle_clipboard_text(state_, socket, request, bodyInitial, bodyInitialSize);
#ifdef ZHAPP_FILE_MANAGER
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/drives"))
    {
        if (!require_method(socket, request, "GET", "Use GET for drive discovery."))
            return false;
        return handle_drives(state_, socket);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/host"))
    {
        if (!require_method(socket, request, "GET", "Use GET for host directories."))
            return false;
        return handle_host(state_, socket);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/bin"))
    {
        if (!require_method(socket, request, "GET", "Use GET for Recycle Bin listings."))
            return false;
        return handle_bin_list(state_, socket);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/restore") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/empty-bin") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/delete"))
    {
        bool restore = ascii_equal_ci(request.target, "/__zhapp/fs/v1/restore");
        bool empty = ascii_equal_ci(request.target, "/__zhapp/fs/v1/empty-bin");
        if (!require_method(socket, request, "POST", "Use POST for Recycle Bin and delete operations.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        if (restore) return handle_restore(state_, socket, body);
        if (empty) return handle_empty_bin(state_, socket, body);
        return handle_delete(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/shell-open") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/reveal") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/verbs") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/shell-exec") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/process"))
    {
        bool open = ascii_equal_ci(request.target, "/__zhapp/fs/v1/shell-open");
        bool reveal = ascii_equal_ci(request.target, "/__zhapp/fs/v1/reveal");
        bool verbs = ascii_equal_ci(request.target, "/__zhapp/fs/v1/verbs");
        bool shell = ascii_equal_ci(request.target, "/__zhapp/fs/v1/shell-exec");
        if (!require_method(socket, request, "POST", "Use POST for shell and process operations.") ||
            !read_json_body(socket, request, bodyInitial, bodyInitialSize,
                            "A JSON request body is required.", &body))
            return false;
        if (open) return handle_shell_open(state_, socket, body);
        if (reveal) return handle_reveal(state_, socket, body);
        if (verbs) return handle_verbs(state_, socket, body);
        if (shell) return handle_shell_exec(state_, socket, body);
        return handle_process(state_, socket, body);
    }
#endif
    if (ascii_starts_ci(request.target, API_PREFIX)) return send_error(socket, 404, "Not Found", "not_found", "The filesystem route was not found.");
    return send_error(socket, 404, "Not Found", "not_found", "The route was not found.");
}

bool ZhappFsGateway::HandleConnection(SOCKET socket)
{
    return HandleRequest(socket, 0, 0);
}

unsigned short ZhappFsGateway::Port() const { return state_->port; }
const char *ZhappFsGateway::Token() const { return state_->token; }
const char *ZhappFsGateway::UrlFragment() const { return state_->fragment; }
