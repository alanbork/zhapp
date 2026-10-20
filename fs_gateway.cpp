#define _WIN32_WINNT 0x0601

#include "fs_gateway.h"

#include <windows.h>
#include <wincrypt.h>
#include <shellapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat_stl.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{

static const char *API_PREFIX = "/__zhapp/fs/v1/";
static const unsigned long MAX_HEADER_BYTES = 32768;
static const unsigned long MAX_JSON_BYTES = 262144;
static const unsigned long MAX_DEFAULT_READ = 64UL * 1024UL * 1024UL;
static const unsigned long MAX_DEFAULT_WRITE = 64UL * 1024UL * 1024UL;
static const unsigned long MAX_DEFAULT_LIST = 8UL * 1024UL * 1024UL;
static const unsigned long MAX_DEFAULT_ENTRIES = 4096UL;
static const unsigned long MAX_MUTATION_ENTRIES = 4096UL;
static const unsigned long MAX_MUTATION_DEPTH = 128UL;
static const unsigned long MAX_DEFAULT_CONCURRENT = 16UL;
static const unsigned long DEFAULT_TIMEOUT = 30000UL;
static const unsigned __int64 FILETIME_EPOCH =
    ((unsigned __int64)116444736000000000ULL);
static const unsigned long MAX_MANIFEST_BYTES = 16UL * 1024UL * 1024UL;
static const unsigned long MAX_PERMISSION_FILE_BYTES = 1024UL * 1024UL;
static const char PERMISSION_FILE_MAGIC[] = "ZHAPP-FS-PERMISSION-1";

struct Request
{
    char method[8];
    char target[256];
    char authorization[512];
    char pathHeader[65536];
    char writeMode[32];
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
    std::string glob;
    unsigned __int64 offset;
    unsigned __int64 length;
    bool hasOffset;
    bool hasLength;
    bool recursive;
    bool includeDirectories;
    bool includeReparsePoints;
    bool overwrite;

    ParsedJson() : offset(0), length(0), hasOffset(false), hasLength(false),
                   recursive(false), includeDirectories(false),
                   includeReparsePoints(false), overwrite(false) {}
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

static bool absolute_path(const std::string &utf8, std::wstring *path)
{
    std::wstring wide;
    DWORD needed;
    wchar_t full[32768];
    if (!valid_path_text(utf8) || !utf8_to_wide(utf8, &wide)) return false;
    if ((wide.size() < 3 || wide[1] != L':' ||
         (wide[2] != L'\\' && wide[2] != L'/')) &&
        !(wide.size() >= 2 && wide[0] == L'\\' && wide[1] == L'\\'))
        return false;
    needed = GetFullPathNameW(wide.c_str(), sizeof(full) / sizeof(full[0]),
                              full, 0);
    if (!needed || needed >= sizeof(full) / sizeof(full[0])) return false;
    path->assign(full, needed);
    return true;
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

static bool parent_path(const std::wstring &path, std::wstring *parent)
{
    size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    /* Keep the root separator for paths such as C:\\name. */
    if (slash == 2 && path.size() > 1 && path[1] == L':')
        parent->assign(path.c_str(), 3);
    else if (slash == 0)
        parent->assign(path.c_str(), 1);
    else
        parent->assign(path.c_str(), slash);
    return !parent->empty();
}

/* GetFileAttributesW reports a reparse point without opening/following it.
   Check every existing ancestor so a junction cannot redirect a mutation. */
static bool path_has_reparse_ancestor(const std::wstring &path,
                                      bool includeFinal)
{
    wchar_t volume[32768];
    DWORD length;
    size_t start;
    size_t i;
    if (!GetVolumePathNameW(path.c_str(), volume,
                            sizeof(volume) / sizeof(volume[0])))
        return true;
    length = (DWORD)wcslen(volume);
    start = (size_t)length;
    for (i = start; i <= path.size(); ++i)
    {
        if (i == path.size() || path[i] == L'\\' || path[i] == L'/')
        {
            if ((i != path.size() || includeFinal) && i > start)
            {
                std::wstring prefix;
                prefix.assign(path.c_str(), i);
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
    wchar_t firstVolume[32768];
    wchar_t secondVolume[32768];
    DWORD firstSerial = 0;
    DWORD secondSerial = 0;
    if (!GetVolumePathNameW(first.c_str(), firstVolume,
                            sizeof(firstVolume) / sizeof(firstVolume[0])) ||
        !GetVolumePathNameW(second.c_str(), secondVolume,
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

static unsigned __int64 filetime_unix_us(const FILETIME &time)
{
    ULARGE_INTEGER value;
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    if (value.QuadPart < FILETIME_EPOCH) return 0;
    return (value.QuadPart - FILETIME_EPOCH) / 10;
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
            key == "directory" || key == "glob")
        {
            std::string *value = key == "path" ? &result->path :
                                 (key == "source" ? &result->source :
                                  (key == "destination" ? &result->destination :
                                   (key == "directory" ? &result->directory : &result->glob)));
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
                 key == "includeReparsePoints" || key == "overwrite")
        {
            bool value;
            if (!json_bool(cursor, end, &value)) return false;
            if (key == "recursive") result->recursive = value;
            else if (key == "includeDirectories") result->includeDirectories = value;
            else if (key == "includeReparsePoints") result->includeReparsePoints = value;
            else result->overwrite = value;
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

static bool parse_request(char *data, size_t headerLength, Request *request)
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
    if (!space || space >= end) return false;
    second = strchr(space + 1, ' ');
    if (!second || second >= end || (size_t)(space - line) >= sizeof(request->method) ||
        (size_t)(second - space - 1) >= sizeof(request->target)) return false;
    memcpy(request->method, line, (size_t)(space - line));
    request->method[space - line] = 0;
    memcpy(request->target, space + 1, (size_t)(second - space - 1));
    request->target[second - space - 1] = 0;
    cursor = strchr(second + 1, '\n');
    if (!cursor || cursor >= end) return false;
    *cursor++ = 0;
    while (cursor < end)
    {
        char *colon;
        line = cursor;
        cursor = strchr(cursor, '\n');
        if (!cursor || cursor > end) return false;
        *cursor++ = 0;
        if (line[0] == '\r' || line[0] == 0) break;
        if (line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
        colon = strchr(line, ':');
        if (!colon) return false;
        *colon++ = 0;
        line = trim(line); colon = trim(colon);
        if (ascii_equal_ci(line, "Authorization"))
            strncpy(request->authorization, colon, sizeof(request->authorization) - 1);
        else if (ascii_equal_ci(line, "Content-Length"))
        {
            char *number = colon;
            unsigned __int64 result = 0;
            if (!*number) return false;
            while (*number)
            {
                if (*number < '0' || *number > '9' ||
                    result > (((unsigned __int64)-1) - (unsigned int)(*number - '0')) / 10)
                    return false;
                result = result * 10 + (unsigned int)(*number++ - '0');
            }
            request->contentLength = result;
            request->hasContentLength = true;
        }
        else if (ascii_equal_ci(line, "Transfer-Encoding") && ascii_starts_ci(colon, "chunked"))
            request->chunked = true;
        else if (ascii_equal_ci(line, "X-Zhapp-Path"))
            strncpy(request->pathHeader, colon, sizeof(request->pathHeader) - 1);
        else if (ascii_equal_ci(line, "X-Zhapp-Write-Mode"))
            strncpy(request->writeMode, colon, sizeof(request->writeMode) - 1);
    }
    return true;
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

enum CopyFailure
{
    COPY_FAILURE_NONE,
    COPY_FAILURE_IO,
    COPY_FAILURE_REPARSE,
    COPY_FAILURE_LIMIT
};

static bool copy_directory_tree(const std::wstring &source,
                                const std::wstring &destination,
                                bool overwrite, unsigned long depth,
                                unsigned long maxEntries,
                                unsigned long *entries, DWORD *error,
                                CopyFailure *failure)
{
    std::wstring search;
    WIN32_FIND_DATAW data;
    HANDLE find;
    if (depth > MAX_MUTATION_DEPTH)
    {
        *failure = COPY_FAILURE_LIMIT;
        return false;
    }
    if (!path_join(source, L"*", &search))
    {
        *failure = COPY_FAILURE_LIMIT;
        return false;
    }
    find = FindFirstFileW(search.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
    {
        *error = GetLastError();
        if (*error == ERROR_FILE_NOT_FOUND)
        {
            *failure = COPY_FAILURE_NONE;
            return true;
        }
        *failure = COPY_FAILURE_IO;
        return false;
    }
    /* An existing directory is merged only when overwrite is explicit;
       nothing is deleted as part of a copy. */
    do
    {
        std::wstring sourceChild;
        std::wstring destinationChild;
        DWORD sourceAttributes;
        DWORD destinationAttributes;
        bool isDirectory;
        if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L".."))
            continue;
        if (++*entries > maxEntries)
        {
            FindClose(find);
            *failure = COPY_FAILURE_LIMIT;
            return false;
        }
        if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        {
            FindClose(find);
            *failure = COPY_FAILURE_REPARSE;
            return false;
        }
        if (!path_join(source, data.cFileName, &sourceChild) ||
            !path_join(destination, data.cFileName, &destinationChild))
        {
            FindClose(find);
            *failure = COPY_FAILURE_LIMIT;
            return false;
        }
        sourceAttributes = data.dwFileAttributes;
        isDirectory = (sourceAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        destinationAttributes = GetFileAttributesW(destinationChild.c_str());
        if (destinationAttributes != INVALID_FILE_ATTRIBUTES &&
            (destinationAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            FindClose(find);
            *failure = COPY_FAILURE_REPARSE;
            return false;
        }
        if (isDirectory)
        {
            if (destinationAttributes == INVALID_FILE_ATTRIBUTES)
            {
                if (!CreateDirectoryW(destinationChild.c_str(), 0))
                {
                    *error = GetLastError();
                    FindClose(find);
                    *failure = COPY_FAILURE_IO;
                    return false;
                }
            }
            else if (!(destinationAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                *error = ERROR_ALREADY_EXISTS;
                FindClose(find);
                *failure = COPY_FAILURE_IO;
                return false;
            }
            else if (!overwrite)
            {
                *error = ERROR_FILE_EXISTS;
                FindClose(find);
                *failure = COPY_FAILURE_IO;
                return false;
            }
            if (!copy_directory_tree(sourceChild, destinationChild, overwrite,
                                     depth + 1, maxEntries, entries, error,
                                     failure))
            {
                FindClose(find);
                return false;
            }
        }
        else if (!CopyFileW(sourceChild.c_str(), destinationChild.c_str(), overwrite ? FALSE : TRUE))
        {
            *error = GetLastError();
            FindClose(find);
            *failure = COPY_FAILURE_IO;
            return false;
        }
    } while (FindNextFileW(find, &data));
    *error = GetLastError();
    FindClose(find);
    if (*error != ERROR_NO_MORE_FILES)
    {
        *failure = COPY_FAILURE_IO;
        return false;
    }
    *failure = COPY_FAILURE_NONE;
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
    else if (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION)
    { *status = 403; *reason = "Forbidden"; *code = "access_denied"; *message = "Access to the file was denied."; }
    else if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
        { *status = 409; *reason = "Conflict"; *code = "destination_exists"; *message = "The destination already exists; set overwrite to true."; }
    else if (error == ERROR_NOT_SAME_DEVICE)
    { *status = 409; *reason = "Conflict"; *code = "cross_volume"; *message = "Move does not support cross-volume paths."; }
    else if (error == ERROR_INVALID_NAME || error == ERROR_BAD_PATHNAME ||
             error == ERROR_INVALID_PARAMETER)
    { *status = 400; *reason = "Bad Request"; *code = "invalid_path"; *message = "The path is invalid."; }
    return true;
}

static bool append_list_record(std::string *json, const std::string &path,
                               const std::string &name, const char *kind,
                               unsigned __int64 size, const FILETIME &mtime,
                               unsigned long maxBytes)
{
    unsigned __int64 unixMs = filetime_unix_ms(mtime);
    unsigned long millis = (unsigned long)(unixMs % 1000);
    SYSTEMTIME utc;
    std::string record;
    if (!FileTimeToSystemTime(&mtime, &utc)) return false;
    record = "{\"path\":"; append_json_string(&record, path);
    record.append(",\"name\":"); append_json_string(&record, name);
    record.append(",\"kind\":"); append_json_string(&record, kind);
    record.append(",\"size\":"); append_format(&record, "%I64u", size);
    record.append(",\"mtimeUtc\":\"");
    {
        char date[64];
        _snprintf(date, sizeof(date), "%04u-%02u-%02uT%02u:%02u:%02u.%03luZ",
                  (unsigned int)utc.wYear, (unsigned int)utc.wMonth,
                  (unsigned int)utc.wDay, (unsigned int)utc.wHour,
                  (unsigned int)utc.wMinute, (unsigned int)utc.wSecond, millis);
        record.append(date);
    }
    record.append("\",\"mtimeUnixMs\":"); append_format(&record, "%I64u", unixMs);
    record.append("}");
    if (json->size() + record.size() + 1 > maxBytes) return false;
    json->append(record);
    json->push_back('\n');
    return true;
}

} /* namespace */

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
    CRITICAL_SECTION permissionLock;
    bool permissionLockInitialized;
    CRITICAL_SECTION permissionPromptLock;
    bool permissionPromptLockInitialized;
    std::vector<PermissionRecord> permissions;
    std::wstring permissionFile;

    State() : owner(0), listenSocket(INVALID_SOCKET), acceptThread(0), noWorkers(0),
              stopping(0), workers(0), port(0), prepared(false),
              identityReady(false), permissionCallback(0),
              permissionContext(0), permissionLockInitialized(false),
              permissionPromptLockInitialized(false)
    {
        token[0] = 0; fragment[0] = 0;
        memset(identityHash, 0, sizeof(identityHash));
        InitializeCriticalSection(&permissionLock);
        permissionLockInitialized = true;
        InitializeCriticalSection(&permissionPromptLock);
        permissionPromptLockInitialized = true;
    }

    ~State()
    {
        if (permissionLockInitialized) DeleteCriticalSection(&permissionLock);
        if (permissionPromptLockInitialized) DeleteCriticalSection(&permissionPromptLock);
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
    state->permissionFile.append(L"\\fs-permissions-");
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
        if ((access & ~(ZhappFsGateway::PermissionRead | ZhappFsGateway::PermissionWrite)) ||
            !access || (scope != ZhappFsGateway::PermissionFolder &&
                        scope != ZhappFsGateway::PermissionAllFixedLocalDrives) ||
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
    wchar_t volume[32768];
    bool unc;
    if (!GetVolumePathNameW(path.c_str(), volume,
                            sizeof(volume) / sizeof(volume[0]))) return false;
    unc = volume[0] == L'\\' && volume[1] == L'\\' &&
          !(volume[2] == L'?' && volume[3] == L'\\');
    return !unc && GetDriveTypeW(volume) == DRIVE_FIXED;
}

static bool permission_record_matches(const PermissionRecord &record,
                                      const std::wstring &path,
                                      unsigned long access)
{
    if ((record.access & access) != access) return false;
    if (record.scope == ZhappFsGateway::PermissionAllFixedLocalDrives)
        return fixed_local_drive(path);
    return record.scope == ZhappFsGateway::PermissionFolder &&
           path_is_same_or_child(record.folder, path);
}

static bool permission_allowed_locked(ZhappFsGateway::State *state,
                                      const std::wstring &path,
                                      unsigned long access)
{
    size_t i;
    for (i = 0; i != state->permissions.size(); ++i)
        if (permission_record_matches(state->permissions[i], path, access)) return true;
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
        (grant.access & ~(ZhappFsGateway::PermissionRead | ZhappFsGateway::PermissionWrite)))
        return false;
    record->access = grant.access;
    record->scope = grant.scope;
    if (grant.scope == ZhappFsGateway::PermissionAllFixedLocalDrives)
        return fixed_local_drive(path) && !grant.folderUtf8;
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
    std::string pathUtf8;
    ZhappFsGateway::PermissionRequest request;
    ZhappFsGateway::PermissionGrant grant;
    PermissionRecord record;
    size_t i;
    if (!wide_to_utf8(path.c_str(), path.size(), &pathUtf8)) return false;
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

static bool require_permission(ZhappFsGateway::State *state, SOCKET socket,
                               const std::wstring &path, unsigned long access)
{
    if (request_permission(state, path, access, 0)) return true;
    send_error(socket, 403, "Forbidden", "permission_required",
               "The application has not been granted filesystem permission for this operation.");
    return false;
}

static bool handle_read(ZhappFsGateway::State *state, SOCKET socket,
                        const Request &request, const std::string &body,
                        const char *initial, size_t initialSize)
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
    if (!parse_json(body, &json) || json.path.empty() || !absolute_path(json.path, &path))
        return send_error(socket, 400, "Bad Request", "invalid_request", "A valid absolute path is required.");
    if (!require_permission(state, socket, path, ZhappFsGateway::PermissionRead)) return false;
    if (json.hasOffset) offset = json.offset;
    file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
    {
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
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
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %I64u\r\nX-Zhapp-Path: %s\r\nX-Zhapp-Size: %I64u\r\nX-Zhapp-Mtime-Us: %I64u\r\nConnection: close\r\n\r\n",
        count, encodedPath.c_str(), (unsigned __int64)fileSize.QuadPart,
        filetime_unix_us(mtime));
    header[sizeof(header) - 1] = 0;
    if (!send_all(socket, header, strlen(header))) { CloseHandle(file); return false; }
    remaining = count;
    while (remaining)
    {
        char buffer[32768];
        DWORD want = (DWORD)(remaining > sizeof(buffer) ? sizeof(buffer) : remaining);
        DWORD got = 0;
        if (!ReadFile(file, buffer, want, &got, 0) || !got || !send_all(socket, buffer, got))
        { CloseHandle(file); return false; }
        remaining -= got;
    }
    CloseHandle(file);
    (void)request; (void)initial; (void)initialSize;
    return true;
}

static bool handle_write(ZhappFsGateway::State *state, SOCKET socket,
                         const Request &request, const char *initial, size_t initialSize)
{
    std::string encodedPath;
    std::wstring path;
    std::wstring temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    unsigned __int64 written = 0;
    bool replace = !request.writeMode[0] || ascii_equal_ci(request.writeMode, "replace");
    bool append = ascii_equal_ci(request.writeMode, "append");
    char response[256];
    unsigned __int64 finalSize;
    FILETIME finalMtime;
    if (!request.hasContentLength || request.chunked || request.contentLength > state->options.maxWriteBytes)
        return send_error(socket, request.chunked ? 400 : 413, request.chunked ? "Bad Request" : "Payload Too Large",
                          request.chunked ? "chunked_unsupported" : "write_limit",
                          request.chunked ? "Chunked requests are not supported." : "The request body is too large.");
    if (!base64url_decode(request.pathHeader, strlen(request.pathHeader), &encodedPath, 32767) ||
        !valid_path_text(encodedPath) || !absolute_path(encodedPath, &path))
        return send_error(socket, 400, "Bad Request", "invalid_path", "X-Zhapp-Path must contain an absolute UTF-8 path.");
    if (!require_permission(state, socket, path, ZhappFsGateway::PermissionWrite)) return false;
    if (!replace && !append)
        return send_error(socket, 400, "Bad Request", "invalid_mode", "The write mode must be replace or append.");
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
        int status; const char *reason; const char *code; const char *message;
        if (!temporary.empty()) DeleteFileW(temporary.c_str());
        make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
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
    _snprintf(response, sizeof(response) - 1,
              "{\"bytesWritten\":%I64u,\"size\":%I64u,\"mtimeUnixMs\":%I64u}",
              written, finalSize, filetime_unix_ms(finalMtime));
    response[sizeof(response) - 1] = 0;
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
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
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(error, &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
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
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(error, &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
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
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(error, &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
        }
    }
    response = "{\"operation\":\"mkdir\",\"path\":";
    append_json_string(&response, json.path);
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

static bool handle_move_or_copy(ZhappFsGateway::State *state, SOCKET socket,
                                const std::string &body,
                                bool move)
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
    unsigned long copiedEntries;
    CopyFailure copyFailure;
    std::string response;

    if (!parse_json(body, &json) || json.source.empty() ||
        json.destination.empty() || !absolute_path(json.source, &source) ||
        !absolute_path(json.destination, &destination))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "Absolute source and destination paths are required.");
    if (!require_permission(state, socket, source,
                            move ? ZhappFsGateway::PermissionWrite : ZhappFsGateway::PermissionRead) ||
        !require_permission(state, socket, destination, ZhappFsGateway::PermissionWrite))
        return false;

    sourceAttributes = GetFileAttributesW(source.c_str());
    if (sourceAttributes == INVALID_FILE_ATTRIBUTES)
    {
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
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
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(error, &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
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
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(error, &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
        }
    }

    if (move)
    {
        if (!same_volume(source, destination))
            return send_error(socket, 409, "Conflict", "cross_volume",
                              "Move does not support cross-volume paths.");
        DWORD flags = MOVEFILE_WRITE_THROUGH;
        if (json.overwrite) flags |= MOVEFILE_REPLACE_EXISTING;
        if (!MoveFileExW(source.c_str(), destination.c_str(), flags))
        {
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
        }
    }
    else if (sourceAttributes & FILE_ATTRIBUTE_DIRECTORY)
    {
        destinationIsDirectory = destinationAttributes != INVALID_FILE_ATTRIBUTES &&
                                 (destinationAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (destinationAttributes != INVALID_FILE_ATTRIBUTES && !destinationIsDirectory)
            return send_error(socket, 409, "Conflict", "destination_exists",
                              "A file already exists at the destination.");
        if (destinationAttributes == INVALID_FILE_ATTRIBUTES &&
            !CreateDirectoryW(destination.c_str(), 0))
        {
            int status; const char *reason; const char *code; const char *message;
            make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
            return send_error(socket, status, reason, code, message);
        }
        if (destinationIsDirectory && !json.overwrite)
            return send_error(socket, 409, "Conflict", "destination_exists",
                              "The destination directory already exists; set overwrite to true.");
        copiedEntries = 0;
        error = ERROR_SUCCESS;
        copyFailure = COPY_FAILURE_NONE;
        if (!copy_directory_tree(source, destination, json.overwrite, 0,
                                 MAX_MUTATION_ENTRIES,
                                 &copiedEntries, &error, &copyFailure))
        {
            if (copyFailure == COPY_FAILURE_REPARSE)
                return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                                  "Reparse points are not copied.");
            if (copyFailure == COPY_FAILURE_LIMIT)
                return send_error(socket, 413, "Payload Too Large", "mutation_limit",
                                  "The directory copy is too large.");
            {
                int status; const char *reason; const char *code; const char *message;
                make_error_from_last_error(error, &status, &reason, &code, &message);
                return send_error(socket, status, reason, code, message);
            }
        }
    }
    else if (!CopyFileW(source.c_str(), destination.c_str(), json.overwrite ? FALSE : TRUE))
    {
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
    }

    if (!stat_item(destination, &size, &mtime, &destinationIsDirectory))
        return send_error(socket, 500, "Internal Server Error", "io_error",
                          "The operation succeeded but the destination could not be inspected.");
    response = "{\"operation\":";
    append_json_string(&response, move ? "move" : "copy");
    response.append(",\"source\":");
    append_json_string(&response, json.source);
    response.append(",\"destination\":");
    append_json_string(&response, json.destination);
    response.append(",\"metadata\":{\"size\":");
    append_format(&response, "%I64u", size);
    response.append(",\"mtimeUnixMs\":");
    append_format(&response, "%I64u", filetime_unix_ms(mtime));
    response.append("}}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

static bool handle_recycle(ZhappFsGateway::State *state, SOCKET socket,
                           const std::string &body)
{
    ParsedJson json;
    const std::string *sourceText;
    std::wstring source;
    DWORD attributes;
    std::wstring shellPath;
    SHFILEOPSTRUCTW operation;
    int result;
    std::string response;

    if (!parse_json(body, &json))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "An absolute source path is required.");
    /* Recycle follows the single-path convention used by read/write, while
       accepting source as a compatibility alias for generic mutation clients. */
    sourceText = !json.path.empty() ? &json.path : &json.source;
    if (sourceText->empty() || !absolute_path(*sourceText, &source))
        return send_error(socket, 400, "Bad Request", "invalid_request",
                          "An absolute source path is required.");
    if (!require_permission(state, socket, source, ZhappFsGateway::PermissionWrite)) return false;
    attributes = GetFileAttributesW(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        int status; const char *reason; const char *code; const char *message;
        make_error_from_last_error(GetLastError(), &status, &reason, &code, &message);
        return send_error(socket, status, reason, code, message);
    }
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT ||
        path_has_reparse_ancestor(source, false))
        return send_error(socket, 400, "Bad Request", "reparse_unsupported",
                          "Reparse points are not supported for recycle.");

    shellPath = source;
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
            status = 409; reason = "Conflict"; code = "recycle_cancelled";
            message = "The path was not recycled.";
        }
        return send_error(socket, status, reason, code, message);
    }

    response = "{\"operation\":\"recycle\",\"source\":";
    append_json_string(&response, *sourceText);
    response.append("}");
    return send_response(socket, 200, "OK", "application/json; charset=utf-8", response);
}

static bool list_directory(ZhappFsGateway::State *state, SOCKET socket,
                           const std::wstring &directory, const std::string &glob,
                           bool recursive, bool includeDirectories,
                           bool includeReparsePoints)
{
    std::string json;
    unsigned long entries = 0;
    std::vector<std::wstring> pending;
    pending.push_back(directory);
    while (!pending.empty())
    {
        std::wstring current = pending.back();
        pending.pop_back();
        std::wstring search;
        WIN32_FIND_DATAW data;
        HANDLE find;
        if (!path_join(current, L"*", &search)) return send_error(socket, 400, "Bad Request", "path_too_long", "The path is too long.");
        find = FindFirstFileW(search.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE)
        {
            if (entries == 0) return send_error(socket, 404, "Not Found", "not_found", "The directory was not found.");
            continue;
        }
        do
        {
            std::wstring child;
            std::string childUtf8;
            std::string relative;
            bool isDirectory;
            bool reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L"..")) continue;
            isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (reparse && !includeReparsePoints) continue;
            if (!path_join(current, data.cFileName, &child) || !wide_to_utf8(child.c_str(), child.size(), &childUtf8))
            { FindClose(find); return send_error(socket, 400, "Bad Request", "path_too_long", "The path is too long."); }
            if (!wide_to_utf8(data.cFileName, wcslen(data.cFileName), &relative))
            { FindClose(find); return send_error(socket, 500, "Internal Server Error", "encoding_error", "Could not encode a filename."); }
            if (current != directory)
            {
                size_t baseLength = directory.size();
                if (baseLength && directory[baseLength - 1] != L'\\' &&
                    directory[baseLength - 1] != L'/') ++baseLength;
                std::wstring relativeWide = child.substr(baseLength);
                if (!wide_to_utf8(relativeWide.c_str(), relativeWide.size(), &relative))
                { FindClose(find); return false; }
            }
            {
                size_t slash;
                for (slash = 0; slash < relative.size(); ++slash)
                    if (relative[slash] == '\\') relative[slash] = '/';
            }
            if ((!isDirectory || includeDirectories) && glob_match(glob.c_str(), relative.c_str()))
            {
                unsigned __int64 size = ((unsigned __int64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
                if (++entries > state->options.maxListEntries ||
                    !append_list_record(&json, childUtf8, relative, isDirectory ? "directory" : "file",
                                        size, data.ftLastWriteTime, state->options.maxListBytes))
                { FindClose(find); return send_error(socket, 413, "Payload Too Large", "list_limit", "The directory result is too large."); }
            }
            if (recursive && isDirectory && (!reparse || includeReparsePoints))
            {
                if (pending.size() >= state->options.maxListEntries)
                { FindClose(find); return send_error(socket, 413, "Payload Too Large", "list_limit", "The directory search is too large."); }
                pending.push_back(child);
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    {
        char endRecord[96];
        int endLength = _snprintf(endRecord, sizeof(endRecord) - 1,
                                  "{\"type\":\"end\",\"count\":%lu}\n",
                                  entries);
        if (endLength < 0 || json.size() + (size_t)endLength > state->options.maxListBytes)
            return send_error(socket, 413, "Payload Too Large", "list_limit", "The directory result is too large.");
        endRecord[sizeof(endRecord) - 1] = 0;
        json.append(endRecord, (size_t)endLength);
    }
    return send_response(socket, 200, "OK", "application/x-ndjson; charset=utf-8", json);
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
    return list_directory(state, socket, directory, glob, json.recursive,
                          json.includeDirectories, json.includeReparsePoints);
}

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
    maxListEntries(MAX_DEFAULT_ENTRIES), maxConcurrent(MAX_DEFAULT_CONCURRENT),
    ioTimeoutMs(DEFAULT_TIMEOUT) {}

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

void ZhappFsGateway::SetPermissionCallback(PermissionCallback callback,
                                            void *context)
{
    EnterCriticalSection(&state_->permissionLock);
    state_->permissionCallback = callback;
    state_->permissionContext = context;
    LeaveCriticalSection(&state_->permissionLock);
}

bool ZhappFsGateway::RequestPermission(const char *pathUtf8,
                                       unsigned long access,
                                       unsigned long scope)
{
    std::wstring path;
    if (!pathUtf8 || !absolute_path(std::string(pathUtf8), &path) ||
        (access & ~(PermissionRead | PermissionWrite)) || !access ||
        (scope != PermissionFolder && scope != PermissionAllFixedLocalDrives))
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
        !state_->options.maxListEntries || !state_->options.ioTimeoutMs) return false;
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
    if (!parse_request(buffer, headerLength, &request)) return send_error(socket, 400, "Bad Request", "malformed_request", "The HTTP request is malformed.");
    authenticated = state_->token[0] && ascii_starts_ci(request.authorization, "Bearer ") &&
                    constant_time_equal(request.authorization + 7, state_->token);
    if (!authenticated) return send_error(socket, 401, "Unauthorized", "unauthorized", "A valid bearer token is required.");
    if (request.chunked) return send_error(socket, 400, "Bad Request", "chunked_unsupported", "Chunked requests are not supported.");
    if (!request.hasContentLength) request.contentLength = 0;
    if (request.contentLength > MAX_DEFAULT_WRITE || request.bodyOffset > used ||
        request.contentLength > (unsigned __int64)(used - request.bodyOffset) + MAX_DEFAULT_WRITE)
        return send_error(socket, 413, "Payload Too Large", "body_limit", "The request body is too large.");
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/read"))
    {
        if (!ascii_equal_ci(request.method, "POST"))
            return send_error(socket, 405, "Method Not Allowed", "method_not_allowed", "Use POST for file reads.");
        if (request.contentLength > MAX_JSON_BYTES)
            return send_error(socket, 413, "Payload Too Large", "body_limit", "The JSON request is too large.");
        if (!receive_body(socket, bodyInitial, bodyInitialSize,
                          request.contentLength, &body))
            return send_error(socket, 400, "Bad Request", "invalid_body", "A JSON request body is required.");
        return handle_read(state_, socket, request, body, buffer, used);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/list"))
    {
        if (!ascii_equal_ci(request.method, "POST"))
            return send_error(socket, 405, "Method Not Allowed", "method_not_allowed", "Use POST for file listings.");
        if (request.contentLength > MAX_JSON_BYTES)
            return send_error(socket, 413, "Payload Too Large", "body_limit", "The JSON request is too large.");
        if (!receive_body(socket, bodyInitial, bodyInitialSize,
                          request.contentLength, &body))
            return send_error(socket, 400, "Bad Request", "invalid_body", "A JSON request body is required.");
        return handle_list(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/mkdir"))
    {
        if (!ascii_equal_ci(request.method, "POST"))
            return send_error(socket, 405, "Method Not Allowed", "method_not_allowed", "Use POST for directory creation.");
        if (request.contentLength > MAX_JSON_BYTES)
            return send_error(socket, 413, "Payload Too Large", "body_limit", "The JSON request is too large.");
        if (!receive_body(socket, bodyInitial, bodyInitialSize,
                          request.contentLength, &body))
            return send_error(socket, 400, "Bad Request", "invalid_body", "A JSON request body is required.");
        return handle_mkdir(state_, socket, body);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/move") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/copy") ||
        ascii_equal_ci(request.target, "/__zhapp/fs/v1/recycle"))
    {
        bool move = ascii_equal_ci(request.target, "/__zhapp/fs/v1/move");
        bool recycle = ascii_equal_ci(request.target, "/__zhapp/fs/v1/recycle");
        if (!ascii_equal_ci(request.method, "POST"))
            return send_error(socket, 405, "Method Not Allowed", "method_not_allowed", "Use POST for filesystem mutations.");
        if (request.contentLength > MAX_JSON_BYTES)
            return send_error(socket, 413, "Payload Too Large", "body_limit", "The JSON request is too large.");
        if (!receive_body(socket, bodyInitial, bodyInitialSize,
                          request.contentLength, &body))
            return send_error(socket, 400, "Bad Request", "invalid_body", "A JSON request body is required.");
        if (recycle) return handle_recycle(state_, socket, body);
        return handle_move_or_copy(state_, socket, body, move);
    }
    if (ascii_equal_ci(request.target, "/__zhapp/fs/v1/write"))
    {
        if (!ascii_equal_ci(request.method, "PUT")) return send_error(socket, 405, "Method Not Allowed", "method_not_allowed", "Use PUT for file writes.");
        return handle_write(state_, socket, request, bodyInitial, bodyInitialSize);
    }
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
