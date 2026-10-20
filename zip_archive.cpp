#include "zip_archive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool bytes_equal(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static char ascii_lower(char ch)
{
    if ((ch >= 'A') && (ch <= 'Z'))
        return (char)(ch + ('a' - 'A'));
    return ch;
}

static bool bytes_equal_ci(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (ascii_lower(*a) != ascii_lower(*b))
            return false;
        ++a;
        ++b;
    }
    return (*a == 0) && (*b == 0);
}

static bool starts_with(const char *value, const char *prefix)
{
    while (*prefix)
    {
        if (*value++ != *prefix++)
            return false;
    }
    return true;
}

static bool canonical_name(const char *source, char *destination,
                           size_t capacity)
{
    size_t i = 0;
    while (source[i])
    {
        if (i + 1 >= capacity)
            return false;
        destination[i] = source[i] == '\\' ? '/' : source[i];
        ++i;
    }
    destination[i] = 0;
    return true;
}

static bool seen_name(const ByteBuffer &seen, const char *name)
{
    size_t offset = 0;
    size_t nameLength = strlen(name);
    while (offset < seen.Size())
    {
        const char *entry = seen.Data() + offset;
        size_t entryLength = strlen(entry);
        if (entryLength == nameLength && memcmp(entry, name, nameLength) == 0)
            return true;
        offset += entryLength + 1;
    }
    return false;
}

static bool leaf_is_index(const char *name)
{
    const char *leaf = strrchr(name, '/');
    leaf = leaf ? leaf + 1 : name;
    return bytes_equal_ci(leaf, "index.html") ||
           bytes_equal_ci(leaf, "index.htm");
}

static size_t slash_count(const char *name)
{
    size_t count = 0;
    while (*name)
    {
        if (*name++ == '/')
            ++count;
    }
    return count;
}

static bool append_manifest_u32(ByteBuffer *buffer, unsigned long value)
{
    unsigned char bytes[4];
    bytes[0] = (unsigned char)(value & 0xFF);
    bytes[1] = (unsigned char)((value >> 8) & 0xFF);
    bytes[2] = (unsigned char)((value >> 16) & 0xFF);
    bytes[3] = (unsigned char)((value >> 24) & 0xFF);
    return buffer->Append(bytes, sizeof(bytes));
}

static bool append_manifest_u64(ByteBuffer *buffer, unsigned __int64 value)
{
    unsigned char bytes[8];
    unsigned int i;
    for (i = 0; i != sizeof(bytes); ++i)
        bytes[i] = (unsigned char)((value >> (i * 8)) & 0xFF);
    return buffer->Append(bytes, sizeof(bytes));
}

static bool append_hex(ByteBuffer *buffer, unsigned char value)
{
    static const char hex[] = "0123456789ABCDEF";
    return buffer->AppendChar('%') &&
           buffer->AppendChar(hex[(value >> 4) & 0x0F]) &&
           buffer->AppendChar(hex[value & 0x0F]);
}

static bool append_html(ByteBuffer *buffer, const char *value)
{
    while (*value)
    {
        switch (*value)
        {
        case '&':
            if (!buffer->AppendText("&amp;")) return false;
            break;
        case '<':
            if (!buffer->AppendText("&lt;")) return false;
            break;
        case '>':
            if (!buffer->AppendText("&gt;")) return false;
            break;
        case '"':
            if (!buffer->AppendText("&quot;")) return false;
            break;
        case '\'':
            if (!buffer->AppendText("&#39;")) return false;
            break;
        default:
            if (!buffer->AppendChar(*value)) return false;
            break;
        }
        ++value;
    }
    return true;
}

struct BoundedBufferOutput
{
    ByteBuffer *buffer;
    size_t maximumBytes;
    bool ok;
};

static size_t append_bounded_buffer(void *opaque, mz_uint64 offset,
                                    const void *data, size_t size)
{
    BoundedBufferOutput *output = (BoundedBufferOutput *)opaque;
    offset = offset;
    if (!output->ok || size > output->maximumBytes ||
        !output->buffer->Append(data, size))
    {
        output->ok = false;
        return 0;
    }
    output->maximumBytes -= size;
    return size;
}

static bool append_url_component(ByteBuffer *buffer, const char *value)
{
    while (*value)
    {
        unsigned char ch = (unsigned char)*value++;
        bool safe = ((ch >= 'a') && (ch <= 'z')) ||
                    ((ch >= 'A') && (ch <= 'Z')) ||
                    ((ch >= '0') && (ch <= '9')) ||
                    ch == '-' || ch == '_' || ch == '.' || ch == '~';
        if (safe)
        {
            if (!buffer->AppendChar((char)ch)) return false;
        }
        else if (!append_hex(buffer, ch))
        {
            return false;
        }
    }
    return true;
}

ByteBuffer::ByteBuffer() : data_(0), size_(0), capacity_(0)
{
}

ByteBuffer::~ByteBuffer()
{
    if (data_)
        HeapFree(GetProcessHeap(), 0, data_);
}

void ByteBuffer::Clear()
{
    size_ = 0;
}

bool ByteBuffer::Append(const void *data, size_t size)
{
    size_t needed;
    size_t next;
    char *replacement;

    if (!size)
        return true;
    if (size > ((size_t)-1) - size_)
        return false;
    needed = size_ + size;
    if (needed > capacity_)
    {
        next = capacity_ ? capacity_ : 4096;
        while (next < needed)
        {
            if (next > ((size_t)-1) / 2)
            {
                next = needed;
                break;
            }
            next *= 2;
        }
        replacement = (char *)HeapReAlloc(GetProcessHeap(), 0, data_, next);
        if (!replacement)
        {
            replacement = (char *)HeapAlloc(GetProcessHeap(), 0, next);
            if (!replacement)
                return false;
            if (data_ && size_)
                CopyMemory(replacement, data_, size_);
            if (data_)
                HeapFree(GetProcessHeap(), 0, data_);
        }
        data_ = replacement;
        capacity_ = next;
    }
    CopyMemory(data_ + size_, data, size);
    size_ = needed;
    return true;
}

bool ByteBuffer::AppendText(const char *text)
{
    return Append(text, strlen(text));
}

bool ByteBuffer::AppendChar(char ch)
{
    return Append(&ch, 1);
}

const char *ByteBuffer::Data() const
{
    return data_ ? data_ : "";
}

size_t ByteBuffer::Size() const
{
    return size_;
}

ZipArchive::ZipArchive() : lockInitialized_(false), open_(false),
                           fileHandle_(INVALID_HANDLE_VALUE)
{
    ZeroMemory(&archive_, sizeof(archive_));
    rootPrefix_[0] = 0;
    rootIndex_[0] = 0;
    InitializeCriticalSection(&lock_);
    lockInitialized_ = true;
}

ZipArchive::~ZipArchive()
{
    Close();
    if (lockInitialized_)
        DeleteCriticalSection(&lock_);
}

bool ZipArchive::Open(LPCWSTR path)
{
    bool ok;
    LARGE_INTEGER fileSize;

    Close();
    fileHandle_ = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ,
                              0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (fileHandle_ == INVALID_HANDLE_VALUE)
        return false;
    if (!GetFileSizeEx(fileHandle_, &fileSize) || fileSize.QuadPart < 0)
    {
        CloseHandle(fileHandle_);
        fileHandle_ = INVALID_HANDLE_VALUE;
        return false;
    }

    EnterCriticalSection(&lock_);
    ZeroMemory(&archive_, sizeof(archive_));
    archive_.m_pRead = ReadFileData;
    archive_.m_pIO_opaque = this;
    ok = mz_zip_reader_init(&archive_, (mz_uint64)fileSize.QuadPart, 0) != 0;
    if (ok)
    {
        open_ = true;
        ok = ComputeRootLocked();
    }
    LeaveCriticalSection(&lock_);

    if (!ok)
    {
        if (open_)
            mz_zip_reader_end(&archive_);
        open_ = false;
        if (fileHandle_ != INVALID_HANDLE_VALUE)
            CloseHandle(fileHandle_);
        fileHandle_ = INVALID_HANDLE_VALUE;
    }
    return ok;
}

void ZipArchive::Close()
{
    if (!lockInitialized_)
        return;
    EnterCriticalSection(&lock_);
    if (open_)
        mz_zip_reader_end(&archive_);
    open_ = false;
    if (fileHandle_ != INVALID_HANDLE_VALUE)
        CloseHandle(fileHandle_);
    fileHandle_ = INVALID_HANDLE_VALUE;
    rootPrefix_[0] = 0;
    rootIndex_[0] = 0;
    LeaveCriticalSection(&lock_);
}

size_t ZipArchive::ReadFileData(void *opaque, mz_uint64 offset,
                                void *buffer, size_t size)
{
    ZipArchive *archive = (ZipArchive *)opaque;
    LARGE_INTEGER position;
    DWORD requested;
    DWORD read = 0;

    if (archive->fileHandle_ == INVALID_HANDLE_VALUE ||
        offset > 0x7FFFFFFFFFFFFFFFULL)
        return 0;
    position.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(archive->fileHandle_, position, 0, FILE_BEGIN))
        return 0;
    requested = (DWORD)(size > 0x7FFFFFFFUL ? 0x7FFFFFFFUL : size);
    if (!ReadFile(archive->fileHandle_, buffer, requested, &read, 0))
        return 0;
    return (size_t)read;
}

bool ZipArchive::IsOpen() const
{
    return open_;
}

const char *ZipArchive::RootPrefix() const
{
    return rootPrefix_;
}

const char *ZipArchive::RootIndex() const
{
    return rootIndex_;
}

bool ZipArchive::BuildCrcManifest(ByteBuffer *manifest) const
{
    mz_uint total;
    mz_uint i;

    if (!manifest)
        return false;
    manifest->Clear();
    if (!manifest->AppendText("ZHAPP-ZIP-CRC-MANIFEST-1"))
        return false;

    EnterCriticalSection(&lock_);
    if (!open_)
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    total = mz_zip_reader_get_num_files((mz_zip_archive *)&archive_);
    if (!append_manifest_u32(manifest, (unsigned long)total))
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    for (i = 0; i != total; ++i)
    {
        mz_zip_archive_file_stat stat;
        char name[260];
        size_t nameLength;
        bool directory;

        if (!mz_zip_reader_file_stat((mz_zip_archive *)&archive_, i, &stat) ||
            !canonical_name(stat.m_filename, name, sizeof(name)))
        {
            LeaveCriticalSection(&lock_);
            return false;
        }
        nameLength = strlen(name);
        directory = mz_zip_reader_is_file_a_directory(
            (mz_zip_archive *)&archive_, i) != 0;
        if (nameLength > 0xFFFFFFFFUL ||
            !append_manifest_u32(manifest, (unsigned long)nameLength) ||
            !manifest->Append(name, nameLength) ||
            !append_manifest_u32(manifest, directory ? 1 : 0) ||
            !append_manifest_u64(manifest, (unsigned __int64)stat.m_uncomp_size) ||
            !append_manifest_u32(manifest, (unsigned long)stat.m_crc32))
        {
            LeaveCriticalSection(&lock_);
            return false;
        }
    }
    LeaveCriticalSection(&lock_);
    return true;
}

bool ZipArchive::ComputeRootLocked()
{
    mz_uint total;
    mz_uint i;
    size_t bestDepth = (size_t)-1;
    char bestName[260];

    bestName[0] = 0;
    rootPrefix_[0] = 0;
    rootIndex_[0] = 0;
    total = mz_zip_reader_get_num_files(&archive_);
    for (i = 0; i < total; ++i)
    {
        mz_zip_archive_file_stat stat;
        char name[260];
        size_t depth;
        if (!mz_zip_reader_file_stat(&archive_, i, &stat))
            return false;
        if (!canonical_name(stat.m_filename, name, sizeof(name)))
            return false;
        if (mz_zip_reader_is_file_a_directory(&archive_, i))
            continue;
        if (!leaf_is_index(name))
            continue;
        depth = slash_count(name);
        if ((depth < bestDepth) ||
            ((depth == bestDepth) && strcmp(name, bestName) < 0))
        {
            strncpy(bestName, name, sizeof(bestName) - 1);
            bestName[sizeof(bestName) - 1] = 0;
            bestDepth = depth;
        }
    }
    if (!bestName[0])
        return true;

    {
        const char *slash = strrchr(bestName, '/');
        size_t prefixLength = slash ? (size_t)(slash - bestName + 1) : 0;
        if (prefixLength >= sizeof(rootPrefix_))
            return false;
        if (prefixLength)
            CopyMemory(rootPrefix_, bestName, prefixLength);
        rootPrefix_[prefixLength] = 0;
        strncpy(rootIndex_, bestName, sizeof(rootIndex_) - 1);
        rootIndex_[sizeof(rootIndex_) - 1] = 0;
    }
    return true;
}

bool ZipArchive::FindFileLocked(const char *name, bool caseInsensitive,
                                mz_zip_archive_file_stat *stat) const
{
    {
        mz_uint i;
        mz_uint total = mz_zip_reader_get_num_files((mz_zip_archive *)&archive_);
        for (i = 0; i < total; ++i)
        {
            char canonical[260];
            if (!mz_zip_reader_file_stat((mz_zip_archive *)&archive_, i, stat))
                return false;
            if (!canonical_name(stat->m_filename, canonical, sizeof(canonical)))
                return false;
            if ((caseInsensitive && bytes_equal_ci(canonical, name)) ||
                (!caseInsensitive && bytes_equal(canonical, name)))
                return true;
        }
    }
    return false;
}

bool ZipArchive::FindFile(const char *name, bool caseInsensitive,
                          mz_zip_archive_file_stat *stat) const
{
    bool found;
    EnterCriticalSection(&lock_);
    found = open_ && FindFileLocked(name, caseInsensitive, stat);
    LeaveCriticalSection(&lock_);
    return found;
}

bool ZipArchive::IsDirectoryLocked(const char *name) const
{
    char prefix[260];
    size_t length = strlen(name);
    mz_uint i;
    mz_uint total;

    if (length >= sizeof(prefix) - 2)
        return false;
    CopyMemory(prefix, name, length);
    if (length && prefix[length - 1] != '/')
        prefix[length++] = '/';
    prefix[length] = 0;
    total = mz_zip_reader_get_num_files((mz_zip_archive *)&archive_);
    for (i = 0; i < total; ++i)
    {
        mz_zip_archive_file_stat stat;
        char canonical[260];
        if (!mz_zip_reader_file_stat((mz_zip_archive *)&archive_, i, &stat) ||
            !canonical_name(stat.m_filename, canonical, sizeof(canonical)))
            return false;
        if (starts_with(canonical, prefix))
            return true;
    }
    return false;
}

bool ZipArchive::IsDirectory(const char *name) const
{
    bool result;
    EnterCriticalSection(&lock_);
    result = open_ && IsDirectoryLocked(name);
    LeaveCriticalSection(&lock_);
    return result;
}

bool ZipArchive::FindIndexLocked(const char *directory, char *result,
                                 size_t resultCapacity) const
{
    char candidate[260];
    const char *names[] = { "index.html", "index.htm" };
    size_t i;
    mz_zip_archive_file_stat stat;
    char canonical[260];

    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        if (strlen(directory) + strlen(names[i]) >= sizeof(candidate))
            continue;
        strcpy(candidate, directory);
        strcat(candidate, names[i]);
        if (FindFileLocked(candidate, true, &stat) &&
            !mz_zip_reader_is_file_a_directory((mz_zip_archive *)&archive_,
                                                stat.m_file_index))
        {
            if (!canonical_name(stat.m_filename, canonical, sizeof(canonical)) ||
                strlen(canonical) >= resultCapacity)
                return false;
            strcpy(result, canonical);
            return true;
        }
    }
    return false;
}

bool ZipArchive::FindIndex(const char *directory, char *result,
                           size_t resultCapacity) const
{
    bool found;
    EnterCriticalSection(&lock_);
    found = open_ && FindIndexLocked(directory, result, resultCapacity);
    LeaveCriticalSection(&lock_);
    return found;
}

bool ZipArchive::BuildListing(const char *directory, ByteBuffer *html) const
{
    ByteBuffer seen;
    mz_uint i;
    mz_uint total;
    bool ok = true;

    html->Clear();
    ok = ok && html->AppendText("<!DOCTYPE html><html><head><meta charset=\"utf-8\">");
    ok = ok && html->AppendText("<title>Directory listing</title></head><body>");
    ok = ok && html->AppendText("<h1>Directory listing</h1><ul>");
    if (!ok)
        return false;

    EnterCriticalSection(&lock_);
    if (!open_)
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    total = mz_zip_reader_get_num_files((mz_zip_archive *)&archive_);
    for (i = 0; i < total && ok; ++i)
    {
        mz_zip_archive_file_stat stat;
        const char *rest;
        const char *slash;
        size_t nameLength;
        char entry[260];
        char canonical[260];
        const char *directoryEntry;
        bool isDirectory;

        if (!mz_zip_reader_file_stat((mz_zip_archive *)&archive_, i, &stat))
        {
            ok = false;
            break;
        }
        if (!canonical_name(stat.m_filename, canonical, sizeof(canonical)))
        {
            ok = false;
            break;
        }
        if (!starts_with(canonical, directory))
            continue;
        directoryEntry = canonical + strlen(directory);
        rest = directoryEntry;
        if (!*rest)
            continue;
        slash = strchr(rest, '/');
        nameLength = slash ? (size_t)(slash - rest) : strlen(rest);
        if (!nameLength || nameLength >= sizeof(entry))
            continue;
        CopyMemory(entry, rest, nameLength);
        entry[nameLength] = 0;
        if (seen_name(seen, entry))
            continue;
        if (!seen.Append(entry, nameLength + 1))
        {
            ok = false;
            break;
        }
        isDirectory = (slash != 0) ||
                      (mz_zip_reader_is_file_a_directory((mz_zip_archive *)&archive_, i) != 0);
        ok = ok && html->AppendText("<li><a href=\"");
        ok = ok && append_url_component(html, entry);
        if (isDirectory)
            ok = ok && html->AppendChar('/');
        ok = ok && html->AppendText("\">");
        ok = ok && append_html(html, entry);
        if (isDirectory)
            ok = ok && html->AppendChar('/');
        ok = ok && html->AppendText("</a>");
        if (!isDirectory)
        {
            char sizeText[64];
            _ui64toa(stat.m_uncomp_size, sizeText, 10);
            ok = ok && html->AppendText(" (") && html->AppendText(sizeText) &&
                 html->AppendText(" bytes)");
        }
        ok = ok && html->AppendText("</li>");
    }
    LeaveCriticalSection(&lock_);

    if (ok)
        ok = html->AppendText("</ul></body></html>");
    return ok;
}

bool ZipArchive::ReadEntry(const char *name, bool caseInsensitive,
                           ByteBuffer *contents, size_t maximumBytes,
                           bool *present) const
{
    mz_zip_archive_file_stat located;
    BoundedBufferOutput output;
    bool result;

    if (!name || !contents || !present)
        return false;
    *present = false;
    contents->Clear();
    EnterCriticalSection(&lock_);
    if (!open_)
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    if (!FindFileLocked(name, caseInsensitive, &located))
    {
        LeaveCriticalSection(&lock_);
        return true;
    }
    *present = true;
    if (!mz_zip_reader_file_stat((mz_zip_archive *)&archive_,
                                 located.m_file_index, &located) ||
        located.m_uncomp_size > (mz_uint64)maximumBytes ||
        mz_zip_reader_is_file_a_directory((mz_zip_archive *)&archive_,
                                          located.m_file_index) ||
        mz_zip_reader_is_file_encrypted((mz_zip_archive *)&archive_,
                                        located.m_file_index))
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    output.buffer = contents;
    output.maximumBytes = maximumBytes;
    output.ok = true;
    result = mz_zip_reader_extract_to_callback((mz_zip_archive *)&archive_,
                                               located.m_file_index,
                                               (mz_file_write_func)append_bounded_buffer,
                                               &output, 0) != 0 && output.ok;
    LeaveCriticalSection(&lock_);
    return result;
}

bool ZipArchive::Extract(const char *name, ZipOutputCallback callback,
                         void *opaque, mz_zip_archive_file_stat *stat) const
{
    mz_zip_archive_file_stat located;
    bool result;

    EnterCriticalSection(&lock_);
    if (!open_)
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    if (!FindFileLocked(name, false, &located) ||
        !mz_zip_reader_file_stat((mz_zip_archive *)&archive_,
                                 located.m_file_index, stat) ||
        mz_zip_reader_is_file_a_directory((mz_zip_archive *)&archive_,
                                          located.m_file_index) ||
        mz_zip_reader_is_file_encrypted((mz_zip_archive *)&archive_,
                                        located.m_file_index))
    {
        LeaveCriticalSection(&lock_);
        return false;
    }
    result = mz_zip_reader_extract_to_callback((mz_zip_archive *)&archive_,
                                               located.m_file_index,
                                               (mz_file_write_func)callback,
                                               opaque, 0) != 0;
    LeaveCriticalSection(&lock_);
    return result;
}
