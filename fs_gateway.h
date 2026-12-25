#ifndef ZHAPP_FS_GATEWAY_H
#define ZHAPP_FS_GATEWAY_H

#include <winsock2.h>

/*
 * Optional localhost filesystem capability for zhapp.
 *
 * The class owns the listener created by Start().  HandleConnection() is
 * also public so an existing accept/worker loop can dispatch a socket to the
 * gateway without using the listener.  In that form the caller retains
 * ownership of the socket and closes it after HandleConnection returns.
 */
class ZhappFsGateway
{
public:
    enum PermissionAccess
    {
        PermissionRead = 1,
        PermissionWrite = 2,
        /* Launching programs.  Only granted in ZHAPP_FILE_MANAGER builds. */
        PermissionExec = 4
    };

    enum PermissionScope
    {
        PermissionFolder = 1,
        PermissionAllFixedLocalDrives = 2,
        /* Every volume, including removable and network.  Only granted in
           ZHAPP_FILE_MANAGER builds; older grants keep their fixed-only
           meaning. */
        PermissionAllDrives = 3
    };

    /*
     * The owner supplies the stable, versioned ZIP CRC manifest used to
     * identify this application.  The manifest is normally a canonical UTF-8
     * list of archive names and CRC32 values; the gateway hashes the version
     * and bytes and never persists the archive path itself.
     */
    struct ApplicationIdentity
    {
        unsigned long manifestVersion;
        const unsigned char *zipCrcManifest;
        size_t zipCrcManifestSize;

        ApplicationIdentity() : manifestVersion(0), zipCrcManifest(0),
                                zipCrcManifestSize(0) {}
    };

    struct PermissionRequest
    {
        const char *pathUtf8;
        unsigned long access;
        /* Zero means a normal request-time prompt.  A non-zero value is the
           scope declared by an entrypoint permission manifest. */
        unsigned long scope;
    };

    struct PermissionGrant
    {
        unsigned long access;
        unsigned long scope;
        /* Required for PermissionFolder; valid only during the callback. */
        const char *folderUtf8;

        PermissionGrant() : access(0), scope(0), folderUtf8(0) {}
    };

    enum NativeDialogKind
    {
        NativeDialogOpenFile = 1,
        NativeDialogSaveFile = 2,
        NativeDialogPickFolder = 3
    };

    struct NativeDialogRequest
    {
        unsigned long kind;
        const char *initialDirectoryUtf8;
        const char *suggestedNameUtf8;
        /* Optional NUL-separated UTF-8 label/pattern pairs.  The callback
           owns no part of this buffer and may use it only during the call. */
        const char *filterUtf8;
        size_t filterUtf8Length;
    };

    /* Return true after copying one absolute UTF-8 selection into the caller's
       buffer.  Return false for a normal user cancellation. */
    typedef bool (*NativeDialogCallback)(void *context,
                                         const NativeDialogRequest *request,
                                         char *selectedPathUtf8,
                                         size_t selectedPathCapacity);

    /* Return true only after filling grant.  A folder grant may cover the
       requested folder and its descendants; an all-fixed-drives grant is
       limited to local DRIVE_FIXED volumes.  Grants are persisted per user
       and application identity. */
    typedef bool (*PermissionCallback)(void *context,
                                       const PermissionRequest *request,
                                       PermissionGrant *grant);

    struct Options
    {
        unsigned short port;
        unsigned long maxReadBytes;
        unsigned long maxWriteBytes;
        unsigned long maxListBytes;
        unsigned long maxConcurrent;
        unsigned long ioTimeoutMs;

        Options();
    };

    ZhappFsGateway();
    ~ZhappFsGateway();

    /* Must be called before Prepare/Start.  Every application needs an
       explicit identity so permissions cannot be shared accidentally. */
    bool SetApplicationIdentity(const ApplicationIdentity *identity);
    /* The callback is made synchronously for a denied operation. */
    void SetPermissionCallback(PermissionCallback callback, void *context);
    void SetNativeDialogCallback(NativeDialogCallback callback, void *context);
    /* Absolute UTF-8 path of the one per-application storage file served
       without a permission prompt at /__zhapp/storage.  The client never
       supplies this path; the bearer token is still required. */
    bool SetStoragePath(const char *pathUtf8);
    /* Checks or obtains a startup-declared grant for an absolute UTF-8 path. */
    bool RequestPermission(const char *pathUtf8, unsigned long access,
                           unsigned long scope);
    /* Intersects every grant consulted this run with the mask; requests
       outside it refuse without reaching the callback. A zero mask denies
       everything; never calling this leaves grants unfiltered. */
    void SetAllowedAccess(unsigned long access);

    /* Starts a 127.0.0.1 listener.  port == 0 requests an ephemeral port. */
    bool Start(const Options *options = 0);
    /* Prepares the capability token without opening a second listener. */
    bool Prepare(const Options *options = 0, const char *resumeToken = 0);
    /* Removes all persisted grants for this application identity immediately. */
    void RevokePermissions();
    void Stop();

    /* Handles exactly one HTTP request and does not close socket. */
    bool HandleConnection(SOCKET socket);
    /* Handles one request whose initial bytes were read by another listener. */
    bool HandleRequest(SOCKET socket, const char *initial, size_t initialSize);

    unsigned short Port() const;
    const char *Token() const;
    const char *UrlFragment() const;

    struct State;

private:
    ZhappFsGateway(const ZhappFsGateway &);
    ZhappFsGateway &operator=(const ZhappFsGateway &);

    State *state_;
};

#endif /* ZHAPP_FS_GATEWAY_H */
