#ifndef ZHAPP_ZIP_ARCHIVE_H_INCLUDED
#define ZHAPP_ZIP_ARCHIVE_H_INCLUDED

#include <windows.h>
#include "vendor/miniz.h"

/* A small heap-backed byte buffer used for generated HTTP responses. */
class ByteBuffer
{
public:
    ByteBuffer();
    ~ByteBuffer();

    void Clear();
    bool Append(const void *data, size_t size);
    bool AppendText(const char *text);
    bool AppendChar(char ch);
    const char *Data() const;
    size_t Size() const;

private:
    char *data_;
    size_t size_;
    size_t capacity_;

    ByteBuffer(const ByteBuffer &);
    ByteBuffer &operator=(const ByteBuffer &);
};

typedef size_t (*ZipOutputCallback)(void *opaque, mz_uint64 offset,
                                    const void *data, size_t size);

class ZipArchive
{
public:
    ZipArchive();
    ~ZipArchive();

    bool Open(LPCWSTR path);
    void Close();
    bool IsOpen() const;

    const char *RootPrefix() const;
    const char *RootIndex() const;

    /* Builds a fast, stable identity manifest from central-directory data.
       It does not read or decompress archive payloads. */
    bool BuildCrcManifest(ByteBuffer *manifest) const;

    /* Paths passed here are UTF-8 archive names, with '/' separators. */
    bool FindFile(const char *name, bool caseInsensitive,
                  mz_zip_archive_file_stat *stat) const;
    bool IsDirectory(const char *name) const;
    bool FindIndex(const char *directory, char *result,
                   size_t resultCapacity) const;
    bool BuildListing(const char *directory, ByteBuffer *html) const;
    /* Reads a bounded non-directory entry.  A case-insensitive lookup is
       useful for package metadata whose spelling is convention-based. */
    bool ReadEntry(const char *name, bool caseInsensitive,
                   ByteBuffer *contents, size_t maximumBytes,
                   bool *present) const;
    bool Extract(const char *name, ZipOutputCallback callback, void *opaque,
                 mz_zip_archive_file_stat *stat) const;

private:
    mutable CRITICAL_SECTION lock_;
    bool lockInitialized_;
    bool open_;
    mz_zip_archive archive_;
    HANDLE fileHandle_;
    char rootPrefix_[260];
    char rootIndex_[260];

    bool FindFileLocked(const char *name, bool caseInsensitive,
                        mz_zip_archive_file_stat *stat) const;
    bool IsDirectoryLocked(const char *name) const;
    bool FindIndexLocked(const char *directory, char *result,
                         size_t resultCapacity) const;
    bool ComputeRootLocked();
    static size_t ReadFileData(void *opaque, mz_uint64 offset,
                               void *buffer, size_t size);

    ZipArchive(const ZipArchive &);
    ZipArchive &operator=(const ZipArchive &);
};

#endif
