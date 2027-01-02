/*
 * Platform tests: the code that talks to Windows, its failure paths above
 * all. The release check, the download, its verification and start
 * (update.c); the atomic install, its registration, the uninstall and its
 * cleanup after exit (install.c); stopping watchers, waiting for a profile's
 * Claude, reopening it after a Claude update, a start handed to a running
 * watcher and a watcher's end (taskbar.c); late downloads and the sign-in
 * setting in the manager (gui.c); where a link goes, its delivery and
 * watchers (router.c); a click on one of Claude's notifications and the class
 * Windows gives it to (notify.c); Recycle Bin results (util.c) and profile data removal
 * (profiles.c).
 *
 * Each source is included with fixtures in place of its system calls and
 * with its exported functions renamed Tested<Name>, so that it runs on
 * private files, unnamed events and controlled callbacks: no real registry
 * value, shortcut, watcher, Claude or installer is touched.
 */
#include "../src/app.h"
#include "../src/resource.h"
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <wintrust.h>
#include <softpub.h>
#include <stdio.h>
#include <string.h>

#define FIXTURE_WAIT_MS    5000    /* the longest wait for a fixture thread or event that should answer at once */
#define CHILD_EXIT_WAIT_MS 60000   /* a child process: a scanner may hold the first run of a new exe for seconds */

static int g_checks, g_failures;
static WCHAR g_root[MAX_PATH], g_stateDir[MAX_PATH], g_downloadFile[MAX_PATH];

static void Check(const char *what, BOOL ok)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL  %s\n", what);
    }
}

/* A check made for each of several cases: a failure names the case. */
static void CheckFor(const char *what, const char *which, BOOL ok)
{
    char text[320];
    StringCchPrintfA(text, ARRAYSIZE(text), "%s (%s)", what, which);
    Check(text, ok);
}

/* A step that sets up a fixture: when it fails, the checks that need it are
 * skipped and the failure says which step and why. */
static BOOL Prepared(const char *step, BOOL done)
{
    DWORD error = GetLastError();
    g_checks++;
    if (!done) {
        g_failures++;
        printf("  FAIL  fixture setup: %s (error %lu)\n", step, error);
    }
    return done;
}

static void FixtureLog(const WCHAR *format, ...)
{
    (void)format;
}

static BOOL JoinPath(const WCHAR *dir, const WCHAR *name, WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchPrintfW(out, cch, L"%s\\%s", dir, name));
}

static BOOL WriteFixtureFile(const WCHAR *path, const char *content)
{
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD length = (DWORD)strlen(content), written = 0;
    BOOL ok;
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    ok = WriteFile(file, content, length, &written, NULL) && written == length;
    CloseHandle(file);
    return ok;
}

static BOOL FileHolds(const WCHAR *path, const char *content)
{
    DWORD length = 0;
    char *data = Util_ReadFile(path, 1024, FALSE, &length);
    BOOL same = data && length == strlen(content) && memcmp(data, content, length) == 0;
    if (data) HeapFree(GetProcessHeap(), 0, data);
    return same;
}

/* Whether another handle keeps `path` from being opened for `access`. */
static BOOL OpenRefused(const WCHAR *path, DWORD access)
{
    HANDLE file = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(file);
    return FALSE;
}

/* Whether nothing else holds `path` open. */
static BOOL OpensAlone(const WCHAR *path)
{
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    CloseHandle(file);
    return TRUE;
}

/* A file, or a folder with what it holds, under the private root only; a link
 * is never followed. */
static BOOL RemovePrivateTree(const WCHAR *path)
{
    WCHAR pattern[MAX_PATH], child[MAX_PATH];
    WIN32_FIND_DATAW found;
    HANDLE search;
    DWORD attributes;
    BOOL removed = TRUE;
    if (!g_root[0] || !Core_PathUnder(path, g_root)) return FALSE;
    attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND;
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return FALSE;
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path);
    if (!JoinPath(path, L"*", pattern, ARRAYSIZE(pattern))) return FALSE;
    search = FindFirstFileW(pattern, &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
            if (!JoinPath(path, found.cFileName, child, ARRAYSIZE(child)) || !RemovePrivateTree(child)) removed = FALSE;
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    return removed && RemoveDirectoryW(path);
}

/* --------------------------------------------------------------- update.c */

#define CACHED_RELEASE_TAG L"v99.0.0"

/* What an exe's RT_VERSION resource starts with: the VS_VERSIONINFO header,
 * then its VS_FIXEDFILEINFO on a 32-bit boundary. */
typedef struct VersionResourceFixture {
    WORD             length;
    WORD             valueLength;
    WORD             type;
    WCHAR            key[16];
    WORD             padding;
    VS_FIXEDFILEINFO fixed;
} VersionResourceFixture;

static VersionResourceFixture g_versionResource;
static BOOL g_versionResourcePresent, g_versionReadAsData;
static int g_versionImageLoads, g_versionImageFrees;

static int g_updateMessages, g_jobThreadRequests, g_spawns, g_signatureChecks;
static WPARAM g_postedUpdateResult;
static LPARAM g_postedUpdateError;
static BOOL g_failJobAllocation, g_checkTimeCached, g_spawnFails, g_spawnedToInstall;
static BOOL g_writeRefusedAtSpawn, g_deleteRefusedAtSpawn, g_signatureCheckedOnOpenFile;
static DWORD g_cachedCheckMinute;
static LONG g_signatureStatus;
static const WCHAR *g_signerName = APP_SIGNER;
static const WCHAR *g_cachedReleaseTag = CACHED_RELEASE_TAG;
static CRYPT_PROVIDER_DATA g_provider;
static CRYPT_PROVIDER_SGNR g_signer;
static CRYPT_PROVIDER_CERT g_certificate;

#define CACHE_ROOT_KEY   ((HKEY)(INT_PTR)0x41)
#define CACHE_UPDATE_KEY ((HKEY)(INT_PTR)0x42)
static BOOL g_cacheRootPresent, g_cacheRootDeletedAfterOpen, g_cacheSubkeyIsUpdate, g_cacheTagWritten, g_cacheTimeWritten;
static int g_cacheWrites, g_cacheWritesElsewhere, g_cacheRootCloses, g_cacheUpdateCloses;
static WCHAR g_writtenReleaseTag[32];

/* The fixture server: no request leaves the machine. */
#define HTTP_SESSION     ((HINTERNET)(INT_PTR)0x51)
#define HTTP_CONNECTION  ((HINTERNET)(INT_PTR)0x52)
#define HTTP_REQUEST     ((HINTERNET)(INT_PTR)0x53)
#define HTTP_CHUNK_BYTES (1024 * 1024)
static DWORD g_httpStatus, g_httpBodyBytes, g_httpBodyServed;
static const char *g_httpBody;   /* NULL: a generated body of g_httpBodyBytes */
static BOOL g_httpBodyIsProgram, g_httpSecure;
static int g_httpOpenHandles;
static WCHAR g_httpHost[64], g_httpPath[256];
/* The download's clock, which only the fixture server moves: each read takes g_httpMillisecondsPerRead. */
static DWORD g_httpChunkBytes = HTTP_CHUNK_BYTES;
static ULONGLONG g_updateClockMs, g_httpMillisecondsPerRead;

static ULONGLONG WINAPI FixtureUpdateClock(void)
{
    return g_updateClockMs;
}

static void DeclareVersion(WORD major, WORD minor, WORD patch, WORD build)
{
    ZeroMemory(&g_versionResource, sizeof g_versionResource);
    g_versionResource.length = (WORD)sizeof g_versionResource;
    g_versionResource.valueLength = (WORD)sizeof g_versionResource.fixed;
    memcpy(g_versionResource.key, L"VS_VERSION_INFO", sizeof g_versionResource.key);
    g_versionResource.fixed.dwSignature = VS_FFI_SIGNATURE;
    g_versionResource.fixed.dwStrucVersion = VS_FFI_STRUCVERSION;
    g_versionResource.fixed.dwFileVersionMS = (DWORD)MAKELONG(minor, major);
    g_versionResource.fixed.dwFileVersionLS = (DWORD)MAKELONG(build, patch);
    g_versionResourcePresent = TRUE;
}

static HMODULE WINAPI FixtureLoadVersionImage(LPCWSTR file, HANDLE reserved, DWORD flags)
{
    (void)reserved;
    g_versionImageLoads++;
    g_versionReadAsData = Core_PathEquals(file, g_downloadFile) &&
                          (flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) != 0;
    return (HMODULE)&g_versionResource;
}

static HRSRC WINAPI FixtureFindVersion(HMODULE image, LPCWSTR name, LPCWSTR type)
{
    if (image != (HMODULE)&g_versionResource || !g_versionResourcePresent || name != MAKEINTRESOURCEW(VS_VERSION_INFO) ||
        type != RT_VERSION) {
        SetLastError(ERROR_RESOURCE_TYPE_NOT_FOUND);
        return NULL;
    }
    return (HRSRC)&g_versionResource;
}

static HGLOBAL WINAPI FixtureLoadVersion(HMODULE image, HRSRC found)
{
    (void)image;
    return (HGLOBAL)found;
}

static LPVOID WINAPI FixtureLockVersion(HGLOBAL loaded)
{
    return loaded;
}

static DWORD WINAPI FixtureVersionSize(HMODULE image, HRSRC found)
{
    (void)image; (void)found;
    return sizeof g_versionResource;
}

static BOOL WINAPI FixtureFreeVersionImage(HMODULE image)
{
    if (image == (HMODULE)&g_versionResource) g_versionImageFrees++;
    return TRUE;
}

static LPVOID WINAPI FixtureAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    if (g_failJobAllocation) return NULL;
    return HeapAlloc(heap, flags, bytes);
}

/* No release check or download reaches the network: no job thread starts. */
static HANDLE WINAPI FixtureNoJobThread(LPSECURITY_ATTRIBUTES security, SIZE_T stack, LPTHREAD_START_ROUTINE routine,
                                        LPVOID argument, DWORD flags, LPDWORD id)
{
    (void)security; (void)stack; (void)routine; (void)argument; (void)flags; (void)id;
    g_jobThreadRequests++;
    SetLastError(ERROR_MAX_THRDS_REACHED);
    return NULL;
}

static BOOL WINAPI FixtureUpdateNotice(HWND window, UINT message, WPARAM result, LPARAM error)
{
    (void)window; (void)message;
    g_updateMessages++;
    g_postedUpdateResult = result;
    g_postedUpdateError = error;
    return TRUE;
}

/* What the fixture server answers next: `text`, or a generated body of
 * `generatedBytes` that starts as a program does when `program`. */
static void ServeAnswer(DWORD status, const char *text, DWORD generatedBytes, BOOL program)
{
    g_httpStatus = status;
    g_httpBody = text;
    g_httpBodyBytes = text ? (DWORD)strlen(text) : generatedBytes;
    g_httpBodyIsProgram = program;
    g_httpBodyServed = 0;
    g_httpHost[0] = g_httpPath[0] = 0;
    g_httpSecure = FALSE;
    g_httpOpenHandles = 0;
}

static HINTERNET WINAPI FixtureHttpOpen(LPCWSTR agent, DWORD accessType, LPCWSTR proxy, LPCWSTR bypass, DWORD flags)
{
    (void)agent; (void)accessType; (void)proxy; (void)bypass; (void)flags;
    g_httpOpenHandles++;
    return HTTP_SESSION;
}

static BOOL WINAPI FixtureHttpTimeouts(HINTERNET handle, int resolve, int connect, int send, int receive)
{
    (void)handle; (void)resolve; (void)connect; (void)send; (void)receive;
    return TRUE;
}

static HINTERNET WINAPI FixtureHttpConnect(HINTERNET session, LPCWSTR host, INTERNET_PORT port, DWORD reserved)
{
    (void)session; (void)port; (void)reserved;
    StringCchCopyW(g_httpHost, ARRAYSIZE(g_httpHost), host);
    g_httpOpenHandles++;
    return HTTP_CONNECTION;
}

static HINTERNET WINAPI FixtureHttpRequest(HINTERNET connection, LPCWSTR verb, LPCWSTR path, LPCWSTR version, LPCWSTR referrer,
                                           LPCWSTR *acceptTypes, DWORD flags)
{
    (void)connection; (void)verb; (void)version; (void)referrer; (void)acceptTypes;
    StringCchCopyW(g_httpPath, ARRAYSIZE(g_httpPath), path);
    g_httpSecure = (flags & WINHTTP_FLAG_SECURE) != 0;
    g_httpOpenHandles++;
    return HTTP_REQUEST;
}

static DWORD g_httpSendError;   /* the server cannot be reached: WinHTTP's error */

static BOOL WINAPI FixtureHttpSend(HINTERNET request, LPCWSTR headers, DWORD headersLength, LPVOID optional, DWORD optionalLength,
                                   DWORD totalLength, DWORD_PTR context)
{
    (void)request; (void)headers; (void)headersLength; (void)optional; (void)optionalLength; (void)totalLength; (void)context;
    if (!g_httpSendError) return TRUE;
    SetLastError(g_httpSendError);
    return FALSE;
}

static BOOL WINAPI FixtureHttpReceive(HINTERNET request, LPVOID reserved)
{
    (void)request; (void)reserved;
    return TRUE;
}

static BOOL WINAPI FixtureHttpStatus(HINTERNET request, DWORD infoLevel, LPCWSTR name, LPVOID buffer, LPDWORD bytes, LPDWORD index)
{
    (void)request; (void)infoLevel; (void)name; (void)index;
    if (*bytes < sizeof g_httpStatus) return FALSE;
    memcpy(buffer, &g_httpStatus, sizeof g_httpStatus);
    return TRUE;
}

static BOOL WINAPI FixtureHttpAvailable(HINTERNET request, LPDWORD available)
{
    (void)request;
    *available = min(g_httpBodyBytes - g_httpBodyServed, g_httpChunkBytes);
    return TRUE;
}

static BOOL WINAPI FixtureHttpRead(HINTERNET request, LPVOID buffer, DWORD wanted, LPDWORD read)
{
    BYTE *out = (BYTE *)buffer;
    DWORD served = min(wanted, g_httpBodyBytes - g_httpBodyServed);
    (void)request;
    if (g_httpBody) {
        memcpy(out, g_httpBody + g_httpBodyServed, served);
    } else {
        memset(out, 'x', served);
        if (g_httpBodyServed == 0 && served >= 2) {
            out[0] = (BYTE)(g_httpBodyIsProgram ? 'M' : 'P');
            out[1] = (BYTE)(g_httpBodyIsProgram ? 'Z' : 'K');
        }
    }
    g_httpBodyServed += served;
    g_updateClockMs += g_httpMillisecondsPerRead;
    *read = served;
    return TRUE;
}

static BOOL WINAPI FixtureHttpClose(HINTERNET handle)
{
    (void)handle;
    g_httpOpenHandles--;
    return TRUE;
}

/* Where the release check keeps what it found: update.c's REG_UPDATE and its
 * values. A read or a write anywhere else finds or keeps nothing. */
#define RELEASE_CACHE_KEY        REG_ROOT L"\\Update"
#define RELEASE_TAG_VALUE        L"LatestRelease"
#define RELEASE_CHECK_TIME_VALUE L"ReleaseCheckMinute"
#define RELEASE_TOLD_VALUE       L"ToldRelease"
static int g_cacheReadsElsewhere;
static WCHAR g_toldRelease[32];   /* "": none */

static BOOL IsReleaseCacheValue(HKEY root, const WCHAR *key, const WCHAR *value, const WCHAR *expected)
{
    if (root == HKEY_CURRENT_USER && wcscmp(key, RELEASE_CACHE_KEY) == 0 && wcscmp(value, expected) == 0) return TRUE;
    g_cacheReadsElsewhere++;
    return FALSE;
}

static BOOL FixtureCachedTag(HKEY root, const WCHAR *key, const WCHAR *value, WCHAR *out, size_t cch)
{
    if (cch) out[0] = 0;
    if (wcscmp(value, RELEASE_TOLD_VALUE) == 0)
        return IsReleaseCacheValue(root, key, value, RELEASE_TOLD_VALUE) && g_toldRelease[0] && SUCCEEDED(StringCchCopyW(out, cch, g_toldRelease));
    return IsReleaseCacheValue(root, key, value, RELEASE_TAG_VALUE) && g_cachedReleaseTag &&
           SUCCEEDED(StringCchCopyW(out, cch, g_cachedReleaseTag));
}

static BOOL FixtureKeepTold(HKEY root, const WCHAR *key, const WCHAR *value, const WCHAR *data)
{
    return IsReleaseCacheValue(root, key, value, RELEASE_TOLD_VALUE) && SUCCEEDED(StringCchCopyW(g_toldRelease, ARRAYSIZE(g_toldRelease), data));
}

static BOOL FixtureWasTold(HKEY root, const WCHAR *key, const WCHAR *value)
{
    return IsReleaseCacheValue(root, key, value, RELEASE_TOLD_VALUE) && g_toldRelease[0];
}

static BOOL FixtureCachedCheckTime(HKEY root, const WCHAR *key, const WCHAR *value, DWORD *out)
{
    if (!IsReleaseCacheValue(root, key, value, RELEASE_CHECK_TIME_VALUE) || !g_checkTimeCached) return FALSE;
    *out = g_cachedCheckMinute;
    return TRUE;
}

static LSTATUS WINAPI FixtureCacheOpen(HKEY root, LPCWSTR path, DWORD options, REGSAM access, PHKEY key)
{
    (void)options; (void)access;
    if (root != HKEY_CURRENT_USER || wcscmp(path, REG_ROOT) != 0) {
        g_cacheReadsElsewhere++;
        return ERROR_FILE_NOT_FOUND;
    }
    if (!g_cacheRootPresent) return ERROR_FILE_NOT_FOUND;
    if (g_cacheRootDeletedAfterOpen) g_cacheRootPresent = FALSE;
    *key = CACHE_ROOT_KEY;
    return ERROR_SUCCESS;
}

/* A deleted key takes no new subkey, as Windows answers. */
static LSTATUS WINAPI FixtureCacheCreate(HKEY parent, LPCWSTR subkey, DWORD reserved, LPWSTR className, DWORD options,
                                         REGSAM access, const LPSECURITY_ATTRIBUTES security, PHKEY key, LPDWORD disposition)
{
    (void)reserved; (void)className; (void)options; (void)access; (void)security; (void)disposition;
    if (parent != CACHE_ROOT_KEY || !g_cacheRootPresent) return ERROR_KEY_DELETED;
    g_cacheSubkeyIsUpdate = wcscmp(subkey, L"Update") == 0;
    *key = CACHE_UPDATE_KEY;
    return ERROR_SUCCESS;
}

static LSTATUS WINAPI FixtureCacheWrite(HKEY key, LPCWSTR value, DWORD reserved, DWORD type, const BYTE *data, DWORD bytes)
{
    (void)reserved;
    if (key != CACHE_UPDATE_KEY) {
        g_cacheWritesElsewhere++;
        return ERROR_ACCESS_DENIED;
    }
    g_cacheWrites++;
    if (wcscmp(value, RELEASE_TAG_VALUE) == 0 && type == REG_SZ && bytes >= sizeof(WCHAR) && bytes <= sizeof g_writtenReleaseTag &&
        ((const WCHAR *)data)[bytes / sizeof(WCHAR) - 1] == 0) {
        memcpy(g_writtenReleaseTag, data, bytes);
        g_cacheTagWritten = TRUE;
    } else if (wcscmp(value, RELEASE_CHECK_TIME_VALUE) == 0 && type == REG_DWORD && bytes == sizeof(DWORD)) {
        g_cacheTimeWritten = TRUE;
    } else {
        g_cacheWritesElsewhere++;
    }
    return ERROR_SUCCESS;
}

static LSTATUS WINAPI FixtureCacheClose(HKEY key)
{
    if (key == CACHE_ROOT_KEY) g_cacheRootCloses++;
    else if (key == CACHE_UPDATE_KEY) g_cacheUpdateCloses++;
    return ERROR_SUCCESS;
}

static DWORD WINAPI FixtureTemp(DWORD cch, LPWSTR out)
{
    if (FAILED(StringCchPrintfW(out, cch, L"%s\\", g_root))) return cch;
    return (DWORD)wcslen(out);
}

static int g_trustStatesOpen;
static BOOL g_trustAskedAsRequired;

/* Records how the verification is asked for; each verification opens a state
 * that must be closed. */
static LONG WINAPI FixtureTrust(HWND window, GUID *action, LPVOID data)
{
    static const GUID kGenericVerify = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA *trust = (WINTRUST_DATA *)data;
    (void)window;
    if (trust->dwStateAction == WTD_STATEACTION_CLOSE) {
        if (trust->hWVTStateData == (HANDLE)&g_provider) g_trustStatesOpen--;
        return ERROR_SUCCESS;
    }
    g_signatureChecks++;
    g_trustStatesOpen++;
    g_signatureCheckedOnOpenFile = trust->dwUnionChoice == WTD_CHOICE_FILE && trust->pFile && trust->pFile->hFile &&
                                   trust->pFile->hFile != INVALID_HANDLE_VALUE;
    g_trustAskedAsRequired = IsEqualGUID(action, &kGenericVerify) && trust->dwUIChoice == WTD_UI_NONE &&
                             trust->fdwRevocationChecks == WTD_REVOKE_WHOLECHAIN &&
                             (trust->dwProvFlags & WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT) &&
                             trust->dwStateAction == WTD_STATEACTION_VERIFY;
    trust->hWVTStateData = (HANDLE)&g_provider;
    return g_signatureStatus;
}

static CRYPT_PROVIDER_DATA *WINAPI FixtureProvider(HANDLE state)
{
    return state == (HANDLE)&g_provider ? &g_provider : NULL;
}

static CRYPT_PROVIDER_SGNR *WINAPI FixtureSigner(CRYPT_PROVIDER_DATA *provider, DWORD signer, BOOL counter, DWORD counterSigner)
{
    (void)provider; (void)signer; (void)counter; (void)counterSigner;
    return &g_signer;
}

static CRYPT_PROVIDER_CERT *WINAPI FixtureCertificate(CRYPT_PROVIDER_SGNR *signer, DWORD index)
{
    (void)signer; (void)index;
    return &g_certificate;
}

/* The signer's common name is g_signerName; any other name it is asked for
 * (its display name) is APP_SIGNER, so only a check of the common name
 * refuses another signer. */
static DWORD WINAPI FixtureCertificateName(PCCERT_CONTEXT certificate, DWORD type, DWORD flags, void *parameter,
                                           LPWSTR out, DWORD cch)
{
    BOOL commonName = type == CERT_NAME_ATTR_TYPE && parameter && strcmp((const char *)parameter, szOID_COMMON_NAME) == 0;
    (void)certificate;
    if (FAILED(StringCchCopyW(out, cch, (flags & CERT_NAME_ISSUER_FLAG) ? L"Fixture issuer" : commonName ? g_signerName : APP_SIGNER)))
        return 0;
    return (DWORD)wcslen(out) + 1;
}

/* An uninstall deletes REG_ROOT; a download that ends after it sees it gone. */
static BOOL g_uninstalledDuringDownload;

static BOOL FixtureStillInstalled(HKEY root, const WCHAR *key)
{
    if (root != HKEY_CURRENT_USER || wcscmp(key, REG_ROOT) != 0) {
        g_cacheReadsElsewhere++;
        return FALSE;
    }
    return !g_uninstalledDuringDownload;
}

/* Who may take the foreground: recorded, never granted, so that no other
 * process on the desktop can come to the front because of this test. */
static int g_foregroundGrants;
static DWORD g_foregroundGrantedTo;

static BOOL WINAPI FixtureAllowForeground(DWORD processId)
{
    g_foregroundGrants++;
    g_foregroundGrantedTo = processId;
    return TRUE;
}

static BOOL AnyProcessMayComeToFront(void)
{
    return g_foregroundGrants > 0 && g_foregroundGrantedTo == ASFW_ANY;
}

static BOOL g_frontAllowedAtSpawn;

/* Windows must still be able to start the download while it is held. The
 * child is this test's own exe, which ends at once with --install. */
static BOOL FixtureSpawn(const WCHAR *file, const WCHAR *args, DWORD *pid)
{
    WCHAR command[MAX_PATH + 64];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    DWORD exitCode = 1;
    BOOL ended;
    if (pid) *pid = 0;
    g_spawns++;
    g_frontAllowedAtSpawn = AnyProcessMayComeToFront();
    g_spawnedToInstall = wcscmp(args, L"--install") == 0;
    g_writeRefusedAtSpawn = OpenRefused(file, GENERIC_WRITE);
    g_deleteRefusedAtSpawn = OpenRefused(file, DELETE);
    if (g_spawnFails) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (FAILED(StringCchPrintfW(command, ARRAYSIZE(command), L"\"%s\" %s", file, args))) return FALSE;
    ZeroMemory(&startup, sizeof startup);
    startup.cb = sizeof startup;
    if (!CreateProcessW(file, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &startup, &process)) return FALSE;
    CloseHandle(process.hThread);
    /* A child left running would keep the download mapped for every check after. */
    if (WaitForSingleObject(process.hProcess, CHILD_EXIT_WAIT_MS) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, FIXTURE_WAIT_MS);
        CloseHandle(process.hProcess);
        printf("  note  the child started as the download did not end within %d s\n", CHILD_EXIT_WAIT_MS / 1000);
        SetLastError(ERROR_TIMEOUT);
        return FALSE;
    }
    ended = GetExitCodeProcess(process.hProcess, &exitCode) && exitCode == 0;
    if (pid) *pid = process.dwProcessId;
    CloseHandle(process.hProcess);
    if (!ended) SetLastError(ERROR_GEN_FAILURE);
    return ended;
}

#define HeapAlloc FixtureAlloc
#define CreateThread FixtureNoJobThread
#define PostMessageW FixtureUpdateNotice
#define GetTempPathW FixtureTemp
#define WinVerifyTrust FixtureTrust
#define WTHelperProvDataFromStateData FixtureProvider
#define WTHelperGetProvSignerFromChain FixtureSigner
#define WTHelperGetProvCertFromChain FixtureCertificate
#define CertGetNameStringW FixtureCertificateName
#define LoadLibraryExW FixtureLoadVersionImage
#define FindResourceW FixtureFindVersion
#define LoadResource FixtureLoadVersion
#define LockResource FixtureLockVersion
#define SizeofResource FixtureVersionSize
#define FreeLibrary FixtureFreeVersionImage
#define RegOpenKeyExW FixtureCacheOpen
#define RegCreateKeyExW FixtureCacheCreate
#define RegSetValueExW FixtureCacheWrite
#define RegCloseKey FixtureCacheClose
#define WinHttpOpen FixtureHttpOpen
#define WinHttpSetTimeouts FixtureHttpTimeouts
#define WinHttpConnect FixtureHttpConnect
#define WinHttpOpenRequest FixtureHttpRequest
#define WinHttpSendRequest FixtureHttpSend
#define WinHttpReceiveResponse FixtureHttpReceive
#define WinHttpQueryHeaders FixtureHttpStatus
#define WinHttpQueryDataAvailable FixtureHttpAvailable
#define WinHttpReadData FixtureHttpRead
#define WinHttpCloseHandle FixtureHttpClose
#define GetTickCount64 FixtureUpdateClock
#define Util_RegGetString FixtureCachedTag
#define Util_RegGetDword FixtureCachedCheckTime
#define Util_RegSetString FixtureKeepTold
#define Util_RegValueExists FixtureWasTold
#define Util_Log FixtureLog
#define Util_Spawn FixtureSpawn
#define Util_RegKeyExists FixtureStillInstalled
#define AllowSetForegroundWindow FixtureAllowForeground
#define Update_Check TestedUpdate_Check
#define Update_CheckNow TestedUpdate_CheckNow
#define Update_MarkTold TestedUpdate_MarkTold
#define Update_WasTold TestedUpdate_WasTold
#define Update_Available TestedUpdate_Available
#define Update_Download TestedUpdate_Download
#define Update_Run TestedUpdate_Run
#define Update_RemoveDownload TestedUpdate_RemoveDownload
#define Update_DownloadPath TestedUpdate_DownloadPath
#include "../src/update.c"
#undef HeapAlloc
#undef CreateThread
#undef PostMessageW
#undef GetTempPathW
#undef WinVerifyTrust
#undef WTHelperProvDataFromStateData
#undef WTHelperGetProvSignerFromChain
#undef WTHelperGetProvCertFromChain
#undef CertGetNameStringW
#undef LoadLibraryExW
#undef FindResourceW
#undef LoadResource
#undef LockResource
#undef SizeofResource
#undef FreeLibrary
#undef RegOpenKeyExW
#undef RegCreateKeyExW
#undef RegSetValueExW
#undef RegCloseKey
#undef WinHttpOpen
#undef WinHttpSetTimeouts
#undef WinHttpConnect
#undef WinHttpOpenRequest
#undef WinHttpSendRequest
#undef WinHttpReceiveResponse
#undef WinHttpQueryHeaders
#undef WinHttpQueryDataAvailable
#undef WinHttpReadData
#undef WinHttpCloseHandle
#undef GetTickCount64
#undef Util_RegGetString
#undef Util_RegGetDword
#undef Util_Log
#undef Util_Spawn
#undef Util_RegKeyExists
#undef AllowSetForegroundWindow
#undef Util_RegSetString
#undef Util_RegValueExists
#undef Update_Check
#undef Update_CheckNow
#undef Update_MarkTold
#undef Update_WasTold
#undef Update_Available
#undef Update_Download
#undef Update_Run
#undef Update_RemoveDownload
#undef Update_DownloadPath

typedef struct ReleaseTagCase {
    const char  *name;
    const WCHAR *tag;
    BOOL         accepted;
} ReleaseTagCase;

static void CheckReleaseTags(void)
{
    static const ReleaseTagCase tags[] = {
        { "v1", L"v1", TRUE }, { "1.2", L"1.2", TRUE }, { "V1.2.3", L"V1.2.3", TRUE }, { "1.2.3.4", L"1.2.3.4", TRUE },
        { "empty", L"", FALSE }, { "v", L"v", FALSE }, { "1..2", L"1..2", FALSE }, { "1.", L"1.", FALSE },
        { ".1", L".1", FALSE }, { "1.2.3.4.5", L"1.2.3.4.5", FALSE }, { "1.2-beta", L"1.2-beta", FALSE },
        { "v65536", L"v65536", FALSE },
    };
    size_t i;
    for (i = 0; i < ARRAYSIZE(tags); i++)
        CheckFor("one to four numbers of at most 65535, with or without a v, and nothing else, are a release tag", tags[i].name,
                 !IsReleaseTag(tags[i].tag) == !tags[i].accepted);
}

/* Update_Check with its last check `minutesAgo` minutes before now, made again
 * when the minute turns meanwhile: whether it asked GitHub. */
static BOOL ReleaseCheckAsks(DWORD minutesAgo)
{
    DWORD before = 0;
    int attempt;
    for (attempt = 0; attempt < 2; attempt++) {
        before = MinutesSince1601();
        g_checkTimeCached = TRUE;
        g_cachedCheckMinute = before - minutesAgo;
        g_updateMessages = g_jobThreadRequests = 0;
        TestedUpdate_Check(NULL, WM_APP);
        if (MinutesSince1601() == before) break;
    }
    g_checkTimeCached = FALSE;
    return g_jobThreadRequests > 0;
}

static void CheckUpdateJobs(void)
{
    WCHAR version[32];
    g_failJobAllocation = TRUE;
    g_updateMessages = g_jobThreadRequests = 0;
    TestedUpdate_Check(NULL, WM_APP);
    Check("a release check whose job cannot be allocated still answers once", g_updateMessages == 1 && g_jobThreadRequests == 0);
    g_updateMessages = 0;
    TestedUpdate_Download(NULL, WM_APP);
    Check("a download whose job cannot be allocated answers that nothing was downloaded, and why",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && g_postedUpdateError == ERROR_NOT_ENOUGH_MEMORY &&
          g_jobThreadRequests == 0);
    g_failJobAllocation = FALSE;
    g_updateMessages = g_jobThreadRequests = 0;
    TestedUpdate_Check(NULL, WM_APP);
    Check("a release check whose thread cannot start still answers once", g_updateMessages == 1 && g_jobThreadRequests == 1);
    g_updateMessages = g_jobThreadRequests = 0;
    TestedUpdate_Download(NULL, WM_APP);
    Check("a download whose thread cannot start answers that nothing was downloaded, and why",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && g_postedUpdateError == ERROR_MAX_THRDS_REACHED &&
          g_jobThreadRequests == 1);
    Check("a release check CHECK_MINUTES after the last one answers without asking GitHub",
          !ReleaseCheckAsks(CHECK_MINUTES) && g_updateMessages == 1);
    Check("a release check a minute later asks GitHub", ReleaseCheckAsks(CHECK_MINUTES + 1));
    Check("a clock set back before the last check asks at once", ReleaseCheckAsks((DWORD)-5));
    g_cachedReleaseTag = L"v99.0.0/../../evil";
    g_updateMessages = g_jobThreadRequests = 0;
    TestedUpdate_Download(NULL, WM_APP);
    Check("a cached tag that is not a version never reaches a download URL",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && g_postedUpdateError == ERROR_SUCCESS &&
          g_jobThreadRequests == 0);
    Check("a cached tag that is not a version offers no update", !TestedUpdate_Available(version, ARRAYSIZE(version)));
    g_cachedReleaseTag = L"v1.0.0";
    Check("a release older than this one offers no update", !TestedUpdate_Available(version, ARRAYSIZE(version)));
    g_cachedReleaseTag = L"v" APP_VERSION_WSTR;
    Check("the release this copy is offers no update", !TestedUpdate_Available(version, ARRAYSIZE(version)));
    g_cachedReleaseTag = CACHED_RELEASE_TAG;
    Check("a newer release is offered as its version without the v",
          TestedUpdate_Available(version, ARRAYSIZE(version)) && wcscmp(version, L"99.0.0") == 0);
    Check("a newer release is told once", !TestedUpdate_WasTold() && TestedUpdate_MarkTold(version, ARRAYSIZE(version)) && wcscmp(version, L"99.0.0") == 0 &&
          TestedUpdate_WasTold() && !TestedUpdate_MarkTold(version, ARRAYSIZE(version)));
    g_cachedReleaseTag = L"v99.0.1";
    Check("the one after it is told too", TestedUpdate_MarkTold(version, ARRAYSIZE(version)) && wcscmp(version, L"99.0.1") == 0);
    g_cachedReleaseTag = L"v" APP_VERSION_WSTR;
    Check("the release this copy is tells nothing", !TestedUpdate_MarkTold(version, ARRAYSIZE(version)));
    g_cachedReleaseTag = CACHED_RELEASE_TAG;
    g_toldRelease[0] = 0;
    Check("the release check's tag and time are read where it keeps them, in REG_ROOT\\Update", g_cacheReadsElsewhere == 0);
}

static void ResetCacheRecords(void)
{
    g_cacheWrites = g_cacheWritesElsewhere = g_cacheRootCloses = g_cacheUpdateCloses = 0;
    g_cacheSubkeyIsUpdate = g_cacheTagWritten = g_cacheTimeWritten = FALSE;
    g_writtenReleaseTag[0] = 0;
}

static void CheckCacheLifecycle(void)
{
    g_cacheRootPresent = TRUE;
    ResetCacheRecords();
    CacheCheckResult(CACHED_RELEASE_TAG);
    Check("a check keeps its tag and the minute it was made in REG_ROOT\\Update",
          g_cacheSubkeyIsUpdate && g_cacheWrites == 2 && wcscmp(g_writtenReleaseTag, CACHED_RELEASE_TAG) == 0 && g_cacheTimeWritten &&
          g_cacheWritesElsewhere == 0);
    Check("a check closes both keys it opened", g_cacheRootCloses == 1 && g_cacheUpdateCloses == 1);
    ResetCacheRecords();
    CacheCheckResult(L"");
    Check("a check that found no tag keeps the cached one and records its time",
          g_cacheWrites == 1 && !g_cacheTagWritten && g_cacheTimeWritten && g_cacheRootCloses == 1 && g_cacheUpdateCloses == 1);
    g_cacheRootPresent = FALSE;
    ResetCacheRecords();
    CacheCheckResult(CACHED_RELEASE_TAG);
    Check("a check that ends after an uninstall cannot recreate its state",
          g_cacheWrites == 0 && g_cacheRootCloses == 0 && g_cacheUpdateCloses == 0 && !g_cacheSubkeyIsUpdate);
    g_cacheRootPresent = TRUE;
    g_cacheRootDeletedAfterOpen = TRUE;
    ResetCacheRecords();
    CacheCheckResult(CACHED_RELEASE_TAG);
    Check("an uninstall between opening REG_ROOT and creating Update leaves nothing behind",
          !g_cacheRootPresent && g_cacheWrites == 0 && g_cacheRootCloses == 1 && g_cacheUpdateCloses == 0);
    g_cacheRootDeletedAfterOpen = FALSE;
}

/* The download as the download thread saves it: a copy of this test's exe. */
static BOOL PlaceDownload(void)
{
    WCHAR self[MAX_PATH];
    return Util_SelfExe(self, ARRAYSIZE(self)) && CopyFileW(self, g_downloadFile, FALSE);
}

static void TrustDownload(void)
{
    g_signatureStatus = ERROR_SUCCESS;
    g_signerName = APP_SIGNER;
    DeclareVersion(99, 0, 0, 0);
}

typedef struct RefusedDownload {
    const char  *name;
    LONG         signatureStatus;
    const WCHAR *signer;
    BOOL         declaresVersion;
    WORD         version[4];
    const WCHAR *tag;
    UpdateResult expected;
    DWORD        expectedError;
} RefusedDownload;

static void CheckRefusedDownloads(void)
{
    static const RefusedDownload refused[] = {
        { "unsigned", TRUST_E_NOSIGNATURE, APP_SIGNER, TRUE, { 99, 0, 0, 0 }, CACHED_RELEASE_TAG, UPDATE_NOT_SIGNED, 0 },
        { "signed by someone else", ERROR_SUCCESS, L"Another publisher", TRUE, { 99, 0, 0, 0 }, CACHED_RELEASE_TAG,
          UPDATE_NOT_SIGNED, 0 },
        { "signed by a certificate without a common name", ERROR_SUCCESS, L"", TRUE, { 99, 0, 0, 0 }, CACHED_RELEASE_TAG,
          UPDATE_NOT_SIGNED, 0 },
        { "revocation lists unreachable", CRYPT_E_REVOCATION_OFFLINE, APP_SIGNER, TRUE, { 99, 0, 0, 0 }, CACHED_RELEASE_TAG,
          UPDATE_NOT_VERIFIED, (DWORD)CRYPT_E_REVOCATION_OFFLINE },
        { "no version resource", ERROR_SUCCESS, APP_SIGNER, FALSE, { 0, 0, 0, 0 }, CACHED_RELEASE_TAG, UPDATE_WRONG_VERSION, 0 },
        { "another version than the announced one", ERROR_SUCCESS, APP_SIGNER, TRUE, { 98, 0, 0, 0 }, CACHED_RELEASE_TAG,
          UPDATE_WRONG_VERSION, 0 },
        { "the announced version, older than this one", ERROR_SUCCESS, APP_SIGNER, TRUE, { 1, 0, 0, 0 }, L"v1.0.0",
          UPDATE_WRONG_VERSION, 0 },
        { "the announced version, this copy's own", ERROR_SUCCESS, APP_SIGNER, TRUE,
          { APP_VERSION_MAJOR, APP_VERSION_MINOR, APP_VERSION_PATCH, 0 }, L"v" APP_VERSION_WSTR, UPDATE_WRONG_VERSION, 0 },
    };
    size_t i;
    DWORD error;
    UpdateResult result;
    for (i = 0; i < ARRAYSIZE(refused); i++) {
        if (!Prepared("place a download", PlaceDownload())) return;
        g_signatureStatus = refused[i].signatureStatus;
        g_signerName = refused[i].signer;
        DeclareVersion(refused[i].version[0], refused[i].version[1], refused[i].version[2], refused[i].version[3]);
        g_versionResourcePresent = refused[i].declaresVersion;
        error = ERROR_SUCCESS;
        result = PrepareDownload(g_downloadFile, refused[i].tag, &error);
        CheckFor("a download that fails verification is refused with its reason", refused[i].name,
                 result == refused[i].expected && error == refused[i].expectedError);
        CheckFor("a refused download is deleted", refused[i].name, !Util_FileExists(g_downloadFile));
        g_spawns = 0;
        CheckFor("a refused download cannot be started", refused[i].name,
                 TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED && g_spawns == 0);
    }
    Check("the version reader frees every image it loads", g_versionImageLoads == g_versionImageFrees);
    Check("every signature verification's state is closed, whatever its answer", g_trustStatesOpen == 0);
    TrustDownload();
}

static void CheckDownloadVerification(void)
{
    DWORD error = ERROR_GEN_FAILURE;
    UpdateResult result;
    HANDLE writer;
    g_spawns = g_signatureChecks = 0;
    Check("with nothing verified, Update_Run starts nothing",
          TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED && error == ERROR_SUCCESS && g_spawns == 0);
    if (!Prepared("place a download", PlaceDownload())) return;
    Check("Update_Run refuses a file that the download step did not verify",
          TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED && g_spawns == 0 && g_signatureChecks == 0);
    if (!Prepared("delete the download", DeleteFileW(g_downloadFile))) return;
    TrustDownload();
    error = ERROR_SUCCESS;
    Check("a missing download is reported with Windows' error, unchecked",
          PrepareDownload(g_downloadFile, CACHED_RELEASE_TAG, &error) == UPDATE_NOT_DOWNLOADED && error == ERROR_FILE_NOT_FOUND &&
          g_signatureChecks == 0);
    if (!Prepared("place a download", PlaceDownload())) return;
    writer = CreateFileW(g_downloadFile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, NULL);
    if (Prepared("hold the download open for writing", writer != INVALID_HANDLE_VALUE)) {
        result = PrepareDownload(g_downloadFile, CACHED_RELEASE_TAG, &error);
        CloseHandle(writer);
        Check("a download that cannot be held unchanged is refused unchecked, and deleted",
              result == UPDATE_NOT_DOWNLOADED && error == ERROR_SHARING_VIOLATION && g_signatureChecks == 0 &&
              !Util_FileExists(g_downloadFile));
    }

    CheckRefusedDownloads();

    if (!Prepared("place a download", PlaceDownload())) return;
    g_signatureChecks = 0;
    g_versionReadAsData = g_trustAskedAsRequired = FALSE;
    result = PrepareDownload(g_downloadFile, CACHED_RELEASE_TAG, &error);
    Check("a download signed by APP_SIGNER, of the announced version and newer than this one, is ready", result == UPDATE_READY);
    Check("the signature is checked on the opened download", g_signatureChecks == 1 && g_signatureCheckedOnOpenFile);
    Check("the signature is checked without any window, revocation included along the whole chain",
          g_trustAskedAsRequired && g_trustStatesOpen == 0);
    Check("the download's version is read without loading its code", g_versionReadAsData);
    Check("a ready download cannot be changed or deleted",
          OpenRefused(g_downloadFile, GENERIC_WRITE) && OpenRefused(g_downloadFile, DELETE));
    g_spawns = g_foregroundGrants = 0;
    g_frontAllowedAtSpawn = FALSE;
    error = ERROR_GEN_FAILURE;
    result = TestedUpdate_Run(&error);
    Check("Update_Run starts the ready download with --install",
          result == UPDATE_STARTED && error == ERROR_SUCCESS && g_spawns == 1 && g_spawnedToInstall);
    Check("the update the user asked for may bring its windows to the front: that is allowed before it starts",
          g_frontAllowedAtSpawn);
    Check("the download cannot be changed or deleted until Windows has opened it", g_writeRefusedAtSpawn && g_deleteRefusedAtSpawn);
    Check("a started download is let go", OpensAlone(g_downloadFile));
    Check("a download starts once", TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED && g_spawns == 1);

    if (!Prepared("make a download ready", PrepareDownload(g_downloadFile, CACHED_RELEASE_TAG, &error) == UPDATE_READY)) return;
    g_spawnFails = TRUE;
    result = TestedUpdate_Run(&error);
    g_spawnFails = FALSE;
    Check("a download Windows cannot start is reported with Windows' error",
          result == UPDATE_NOT_STARTED && error == ERROR_ACCESS_DENIED);
    Check("a download that could not start is deleted", !Util_FileExists(g_downloadFile));

    if (!Prepared("place a download", PlaceDownload()) ||
        !Prepared("make a download ready", PrepareDownload(g_downloadFile, CACHED_RELEASE_TAG, &error) == UPDATE_READY))
        return;
    TestedUpdate_RemoveDownload();
    Check("removing the download lets go of it and deletes it",
          !Util_FileExists(g_downloadFile) && TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED);
}

/* A job as StartJob gives it to its thread, which frees it. */
static UpdateJob *NewUpdateJob(const WCHAR *tag)
{
    UpdateJob *job = (UpdateJob *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *job);
    if (!job) return NULL;
    job->message = WM_APP;
    if (tag) StringCchCopyW(job->tag, ARRAYSIZE(job->tag), tag);
    return job;
}

static void RunReleaseCheck(const char *answer, DWORD status)
{
    UpdateJob *job = NewUpdateJob(NULL);
    ServeAnswer(status, answer, 0, FALSE);
    g_cacheRootPresent = TRUE;
    ResetCacheRecords();
    g_updateMessages = 0;
    if (Prepared("allocate a release check job", job != NULL)) CheckThread(job);
}

static void CheckReleaseRequests(void)
{
    RunReleaseCheck("{\"name\":\"Release\",\"tag_name\":\"v99.1.0\"}", HTTP_STATUS_OK);
    Check("the release check asks GitHub's API over HTTPS",
          wcscmp(g_httpHost, API_HOST) == 0 && wcscmp(g_httpPath, API_PATH) == 0 && g_httpSecure);
    Check("the release check keeps the tag it read and answers once",
          wcscmp(g_writtenReleaseTag, L"v99.1.0") == 0 && g_cacheTimeWritten && g_updateMessages == 1);
    Check("the release check closes every WinHTTP handle", g_httpOpenHandles == 0);
    RunReleaseCheck("{\"tag_name\":\"nightly\"}", HTTP_STATUS_OK);
    Check("a release whose tag is not a version is not kept, the time of the check is",
          !g_cacheTagWritten && g_cacheTimeWritten && g_updateMessages == 1);
    RunReleaseCheck("{\"tag_name\":\"v99.1.0\"}", HTTP_STATUS_FORBIDDEN);
    Check("a refused release check keeps no tag but records its time, so the next one waits",
          !g_cacheTagWritten && g_cacheTimeWritten && g_updateMessages == 1 && g_httpOpenHandles == 0);
}

static void RunDownload(DWORD status, DWORD bodyBytes, BOOL program)
{
    UpdateJob *job = NewUpdateJob(CACHED_RELEASE_TAG);
    ServeAnswer(status, NULL, bodyBytes, program);
    g_updateMessages = 0;
    g_postedUpdateResult = UPDATE_READY;
    g_postedUpdateError = ERROR_GEN_FAILURE;
    if (Prepared("allocate a download job", job != NULL)) DownloadThread(job);
}

static BOOL DownloadRefusedUnsaved(void)
{
    return g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && !Util_FileExists(g_downloadFile) &&
           g_httpOpenHandles == 0;
}

static void CheckDownloadRequests(void)
{
    WIN32_FILE_ATTRIBUTE_DATA saved;
    DWORD error;
    TrustDownload();
    RunDownload(HTTP_STATUS_NOT_FOUND, MIN_DOWNLOAD + 1, TRUE);
    Check("the download asks github.com over HTTPS for the release's exe",
          wcscmp(g_httpHost, DOWNLOAD_HOST) == 0 &&
          wcscmp(g_httpPath, DOWNLOAD_PATH_START CACHED_RELEASE_TAG DOWNLOAD_PATH_END) == 0 && g_httpSecure);
    Check("a download the server refuses saves nothing", DownloadRefusedUnsaved());
    RunDownload(HTTP_STATUS_OK, 0, TRUE);
    Check("an empty answer saves nothing and has no Windows error to report",
          DownloadRefusedUnsaved() && g_postedUpdateError == ERROR_SUCCESS);
    g_httpSendError = ERROR_WINHTTP_CANNOT_CONNECT;
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
    g_httpSendError = 0;
    Check("a server that cannot be reached is reported with WinHTTP's error",
          DownloadRefusedUnsaved() && g_postedUpdateError == ERROR_WINHTTP_CANNOT_CONNECT);
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, FALSE);
    Check("an answer that is not a program is not saved", DownloadRefusedUnsaved());
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD, TRUE);
    Check("a program of at most MIN_DOWNLOAD bytes is not saved", DownloadRefusedUnsaved());
    RunDownload(HTTP_STATUS_OK, MAX_DOWNLOAD + 1, TRUE);
    Check("an answer larger than MAX_DOWNLOAD is dropped before its end",
          DownloadRefusedUnsaved() && g_httpBodyServed <= MAX_DOWNLOAD && g_postedUpdateError == ERROR_FILE_TOO_LARGE);
    g_httpChunkBytes = 1024;
    g_httpMillisecondsPerRead = DOWNLOAD_DEADLINE_MS / 10;
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
    g_httpChunkBytes = HTTP_CHUNK_BYTES;
    g_httpMillisecondsPerRead = 0;
    Check("a download still arriving at its deadline is dropped, reported as timed out",
          DownloadRefusedUnsaved() && g_postedUpdateError == ERROR_TIMEOUT && g_httpBodyServed < MIN_DOWNLOAD + 1);
    if (Prepared("put a folder where the download is saved", CreateDirectoryW(g_downloadFile, NULL))) {
        RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
        Check("a download that cannot be saved is reported with Windows' error",
              g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && g_postedUpdateError == ERROR_ACCESS_DENIED);
        Prepared("remove the folder where the download is saved", RemoveDirectoryW(g_downloadFile));
    }
    g_signatureStatus = TRUST_E_NOSIGNATURE;
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
    Check("a saved download that fails verification is reported and deleted",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_SIGNED && !Util_FileExists(g_downloadFile));
    TrustDownload();
    g_uninstalledDuringDownload = TRUE;
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
    g_uninstalledDuringDownload = FALSE;
    Check("a verified download that ends after an uninstall is deleted, not kept for Update_Run",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_NOT_DOWNLOADED && !Util_FileExists(g_downloadFile) &&
          TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED);
    RunDownload(HTTP_STATUS_OK, MIN_DOWNLOAD + 1, TRUE);
    Check("a verified download is saved whole and reported ready",
          g_updateMessages == 1 && g_postedUpdateResult == UPDATE_READY && g_postedUpdateError == ERROR_SUCCESS &&
          GetFileAttributesExW(g_downloadFile, GetFileExInfoStandard, &saved) && saved.nFileSizeHigh == 0 &&
          saved.nFileSizeLow == MIN_DOWNLOAD + 1);
    Check("a ready download stays held for Update_Run", OpenRefused(g_downloadFile, GENERIC_WRITE));
    RunDownload(HTTP_STATUS_NOT_FOUND, 0, FALSE);
    Check("a new download first lets go of the one not started",
          OpensAlone(g_downloadFile) && TestedUpdate_Run(&error) == UPDATE_NOT_DOWNLOADED);
    TestedUpdate_RemoveDownload();
    Check("a download looks for REG_ROOT itself to know whether the program was uninstalled", g_cacheReadsElsewhere == 0);
}

/* ------------------------------------------------------ refused changes */

/* What the copies of install.c, taskbar.c, gui.c, util.c and profiles.c compiled
 * here could change outside the private folder, refused: no check reaches it today,
 * and none may ever reach the user's registry, profiles, icons, shortcuts, pins,
 * tray, links, language or Claude, or start a process. */
static BOOL FixtureRefuseProfileCreation(const WCHAR *name, int color, WCHAR *folder, size_t folderCch, WCHAR *error, size_t errorCch)
{
    (void)name; (void)color;
    if (folderCch) folder[0] = 0;
    StringCchCopyW(error, errorCch, L"Refused by the platform tests.");
    return FALSE;
}

static BOOL FixtureRefuseProfileChange(const WCHAR *folder, const WCHAR *label, int color)
{
    (void)folder; (void)label; (void)color;
    return FALSE;
}

static BOOL FixtureRefuseDefaultProfile(const WCHAR *folder)
{
    (void)folder;
    return FALSE;
}

static SettingsCopy FixtureNoSettingsCopy(const Profile *from, const Profile *to) { (void)from; (void)to; return SETTINGS_FAILED; }
static void FixtureNoWaitingSettings(const Profile *to) { (void)to; }

static RemoveResult FixtureRefuseProfileRemoval(HWND owner, const Profile *profile)
{
    (void)owner; (void)profile;
    return REMOVE_FAILED;
}

static HRESULT FixtureRefuseShortcut(const ClaudePackage *package, const Profile *profile, const WCHAR *lnk)
{
    (void)package; (void)profile; (void)lnk;
    return E_ACCESSDENIED;
}

static HRESULT FixtureRefuseStartMenuEntry(const ClaudePackage *package, const Profile *profile)
{
    (void)package; (void)profile;
    return E_ACCESSDENIED;
}

static HRESULT FixtureRefuseStartMenuRemoval(const Profile *profile)
{
    (void)profile;
    return E_ACCESSDENIED;
}

static BOOL FixtureNoShortcutRefresh(const Profile *before, const Profile *after, const WCHAR *icon)
{
    (void)before; (void)after; (void)icon;
    return FALSE;
}

static HRESULT FixtureRefusePin(const ClaudePackage *package, const Profile *profile)
{
    (void)package; (void)profile;
    return E_ACCESSDENIED;
}

static void FixtureNoPinRefresh(const Profile *before, const Profile *after, const WCHAR *icon) { (void)before; (void)after; (void)icon; }
static void FixtureNoPinRepair(void) { }
static void FixtureNoWatcherRefresh(const Profile *profile, BOOL linksChanged) { (void)profile; (void)linksChanged; }
static void FixtureNoLostWatcher(const ProfileList *list) { (void)list; }
static void FixtureKeepIcons(const Profile *profile, const WCHAR *keep) { (void)profile; (void)keep; }
static void FixtureKeepShortcuts(const Profile *profile) { (void)profile; }
static void FixtureNoReleaseCheck(HWND notify, UINT message) { (void)notify; (void)message; }
static void FixtureNoDownload(HWND notify, UINT message) { (void)notify; (void)message; }
static void FixtureNoRepair(void) { }
static void FixtureNoUninstallEnd(void) { }
static void FixtureNoTrayChange(const ClaudePackage *package, const Profile *profile) { (void)package; (void)profile; }
static void FixtureNoTrayGiveBack(const ClaudePackage *package, DWORD pid) { (void)package; (void)pid; }

/* What the shell is told of the profile's shortcuts. */
typedef struct ShortcutNotice {
    LONG event;
    WCHAR before[MAX_PATH], now[MAX_PATH];
} ShortcutNotice;

static ShortcutNotice g_shortcutNotices[8];
static int g_shortcutNoticeCount;

static void STDAPICALLTYPE FixtureShortcutNotice(LONG event, UINT flags, LPCVOID first, LPCVOID second)
{
    ShortcutNotice *notice = &g_shortcutNotices[g_shortcutNoticeCount];
    if (g_shortcutNoticeCount == (int)ARRAYSIZE(g_shortcutNotices) || (flags & SHCNF_TYPE) != SHCNF_PATHW) return;
    g_shortcutNoticeCount++;
    notice->event = event;
    StringCchCopyW(notice->before, MAX_PATH, (const WCHAR *)first);
    StringCchCopyW(notice->now, MAX_PATH, second ? (const WCHAR *)second : L"");
}

/* The profile's shortcuts, all with its ID: on the desktop one named after
 * it and one with a name of the user's, and one the button never shows. */
#define NAMED_NOW    L"\\Claude (Fixture 7f3a new).lnk"
#define NAMED_BEFORE L"\\Claude (Fixture 7f3a old).lnk"
#define NAMED_ALONE  L"\\Fixture 7f3a of mine.lnk"

static DWORD FixtureProfileShortcuts(const WCHAR *folder, WCHAR (*paths)[MAX_PATH], DWORD capacity)
{
    WCHAR desktop[MAX_PATH];
    (void)folder;
    if (capacity < 3 || !Util_KnownFolder(&FOLDERID_Desktop, desktop, ARRAYSIZE(desktop))) return 0;
    StringCchPrintfW(paths[0], MAX_PATH, L"%s" NAMED_NOW, desktop);
    StringCchPrintfW(paths[1], MAX_PATH, L"%s" NAMED_ALONE, desktop);
    StringCchCopyW(paths[2], MAX_PATH, L"C:\\Fixture 7f3a" NAMED_NOW);
    return 3;
}

static BOOL FixtureShortcutHasAppId(const WCHAR *path, const WCHAR *aumid) { (void)path; (void)aumid; return TRUE; }

static BOOL FixtureNoIcon(const ClaudePackage *package, const Profile *profile, WCHAR *out, size_t cch)
{
    (void)package; (void)profile;
    if (cch) out[0] = 0;
    return FALSE;
}

static BOOL FixtureRefuseHandler(const WCHAR *exe)
{
    (void)exe;
    return FALSE;
}

static BOOL FixtureRefuseLinkChooser(void) { return FALSE; }
static BOOL FixtureNotTheInstalledCopy(void) { return FALSE; }
static BOOL FixtureNotRegistered(void) { return FALSE; }

static BOOL FixtureRefuseLanguage(int language, BOOL persist)
{
    (void)language; (void)persist;
    return FALSE;
}

static void FixtureNoLanguageApplied(const ClaudePackage *package, const ProfileList *list) { (void)package; (void)list; }

static HRESULT g_refusal = E_ACCESSDENIED;
static HRESULT FixtureRefuseLaunch(const ClaudePackage *package, const Profile *profile, const WCHAR *url, DWORD *pid, BOOL *identity)
{
    (void)package; (void)profile; (void)url;
    if (pid) *pid = 0;
    if (identity) *identity = FALSE;
    return g_refusal;
}

static BOOL FixtureRefuseSpawn(const WCHAR *exe, const WCHAR *args, DWORD *pid)
{
    (void)exe; (void)args;
    if (pid) *pid = 0;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static BOOL FixtureRefuseInstall(BOOL openManager)
{
    (void)openManager;
    return FALSE;
}

static BOOL FixtureNoPendingPath(const Profile *profile, WCHAR *out, size_t cch)
{
    (void)profile;
    if (cch) out[0] = 0;
    return FALSE;
}

static BOOL FixtureRefuseRegistryString(HKEY root, const WCHAR *key, const WCHAR *value, const WCHAR *data)
{
    (void)root; (void)key; (void)value; (void)data;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static BOOL FixtureRefuseRegistryNumber(HKEY root, const WCHAR *key, const WCHAR *value, DWORD data)
{
    (void)root; (void)key; (void)value; (void)data;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static LSTATUS FixtureRefuseRegistryTreeRemoval(HKEY root, const WCHAR *key)
{
    (void)root; (void)key;
    return ERROR_ACCESS_DENIED;
}

static LSTATUS FixtureRefuseRegistryValueRemoval(HKEY root, const WCHAR *key, const WCHAR *value)
{
    (void)root; (void)key; (void)value;
    return ERROR_ACCESS_DENIED;
}

static BOOL FixtureNoRegistryKey(HKEY root, const WCHAR *key)
{
    (void)root; (void)key;
    return FALSE;
}

static LSTATUS WINAPI FixtureRefuseKeyOpen(HKEY root, LPCWSTR path, DWORD options, REGSAM access, PHKEY key)
{
    (void)root; (void)path; (void)options; (void)access;
    *key = NULL;
    return ERROR_ACCESS_DENIED;
}

static LSTATUS WINAPI FixtureRefuseKeyCreation(HKEY root, LPCWSTR path, DWORD reserved, LPWSTR className, DWORD options,
                                               REGSAM access, const LPSECURITY_ATTRIBUTES security, PHKEY key, LPDWORD disposition)
{
    (void)root; (void)path; (void)reserved; (void)className; (void)options; (void)access; (void)security; (void)disposition;
    *key = NULL;
    return ERROR_ACCESS_DENIED;
}

static LSTATUS WINAPI FixtureRefuseValueRead(HKEY root, LPCWSTR path, LPCWSTR value, DWORD flags, LPDWORD type, PVOID data,
                                             LPDWORD bytes)
{
    (void)root; (void)path; (void)value; (void)flags; (void)type; (void)data; (void)bytes;
    return ERROR_ACCESS_DENIED;
}

/* RegDeleteTreeW, RegDeleteKeyW and RegDeleteValueW alike. */
static LSTATUS WINAPI FixtureRefuseRegistryRemoval(HKEY key, LPCWSTR name)
{
    (void)key; (void)name;
    return ERROR_ACCESS_DENIED;
}

static BOOL WINAPI FixtureRefuseProcess(LPCWSTR application, LPWSTR commandLine, LPSECURITY_ATTRIBUTES processSecurity,
                                        LPSECURITY_ATTRIBUTES threadSecurity, BOOL inherit, DWORD flags, LPVOID environment,
                                        LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process)
{
    (void)application; (void)commandLine; (void)processSecurity; (void)threadSecurity; (void)inherit; (void)flags;
    (void)environment; (void)directory; (void)startup;
    ZeroMemory(process, sizeof *process);
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static HINSTANCE WINAPI FixtureRefuseShellOpen(HWND window, LPCWSTR operation, LPCWSTR file, LPCWSTR parameters, LPCWSTR directory,
                                               INT show)
{
    (void)window; (void)operation; (void)file; (void)parameters; (void)directory; (void)show;
    return (HINSTANCE)(INT_PTR)SE_ERR_ACCESSDENIED;
}

static HANDLE WINAPI FixtureNoNamedMutexCreation(LPSECURITY_ATTRIBUTES security, BOOL owner, LPCWSTR name)
{
    if (name) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
    return CreateMutexW(security, owner, NULL);
}

/* -------------------------------------------------------------- install.c */

typedef enum StagedCopy {
    STAGED_COPY_WRITTEN,     /* the new copy is written next to the installed exe */
    STAGED_COPY_READ_ONLY,   /* written and marked read-only, as a copy from a read-only medium is */
    STAGED_COPY_HELD,        /* written, then held open so that it cannot be renamed */
    STAGED_COPY_REFUSED,     /* nothing is written */
    STAGED_COPY_PARTIAL      /* a part is written, then the copy fails */
} StagedCopy;

typedef enum RegistrationFailure {
    REGISTRATION_SUCCEEDS,
    REGISTRATION_STRING_FAILS,
    REGISTRATION_NUMBER_FAILS,
    REGISTRATION_HANDLER_FAILS,
    REGISTRATION_NOTIFICATIONS_FAIL,
    REGISTRATION_MANAGER_LINK_FAILS,
    REGISTRATION_FAILURE_COUNT
} RegistrationFailure;

static const char *const kRegistrationFailureNames[REGISTRATION_FAILURE_COUNT] = {
    "nothing fails", "a string value", "a number value", "the claude:// handler", "the class for clicks on notifications", "the manager's shortcut"
};

#define ORIGINAL_IMAGE "original image"
#define NEW_IMAGE      "new image"

/* The profiles an install finds: one running with a watcher, one running
 * without, one closed. */
#define WATCHED_PROFILE    L"Claude-Watched"
#define UNWATCHED_PROFILE  L"Claude-Unwatched"
#define CLOSED_PROFILE     L"Claude-Closed"
#define KEPT_PROFILE       L"Claude-NeverOpened"
#define MANAGER_PROCESS_ID 999

static WCHAR g_installDir[MAX_PATH], g_installExe[MAX_PATH], g_installSourceFixture[MAX_PATH], g_uninstallStateDir[MAX_PATH];
static const WCHAR *g_installSource = g_installSourceFixture;   /* where this exe runs from, as Util_SelfExe says */
static WCHAR g_stagedCopyPath[MAX_PATH], g_registeredInstallPath[MAX_PATH];
static StagedCopy g_stagedCopy;
static HANDLE g_stagedCopyHolder = INVALID_HANDLE_VALUE;
static RegistrationFailure g_registrationFailure;
static int g_copies, g_retryPauses, g_watcherStops, g_watchedProfileRestarts, g_otherProfileRestarts, g_registrations;
static int g_installMessages, g_movesAside, g_movesBack;
static BOOL g_windowsTooOld, g_refuseWatcherStop, g_stopGaveBack, g_profileStillRunning = TRUE, g_profileStartsWhileStopping;
static BOOL g_profileFolderIsLink, g_listMissesRunning, g_newWatcherNeverComes;

/* What the uninstall removed, by the order it removed it in (0: not removed). */
typedef struct UninstallSteps {
    int handler, notice, notifications, pins, shortcuts, managerLink, uninstallKey, rootKey, firstMenu, download;
} UninstallSteps;
static UninstallSteps g_removedAt;
static int g_uninstallStep, g_emptyFolderRemovals, g_downloadRemovals, g_handlerRemovals, g_menusForgotten, g_noticesCleared;
static BOOL g_everyProfileShortcutRemoved;

static void ReleaseStagedCopy(void)
{
    if (g_stagedCopyHolder != INVALID_HANDLE_VALUE) CloseHandle(g_stagedCopyHolder);
    g_stagedCopyHolder = INVALID_HANDLE_VALUE;
}

static BOOL WINAPI FixtureCopyToStaged(LPCWSTR from, LPCWSTR to, BOOL failIfExists)
{
    WCHAR zone[MAX_PATH + 32];
    DWORD written = 0;
    (void)from; (void)failIfExists;
    g_copies++;
    StringCchCopyW(g_stagedCopyPath, ARRAYSIZE(g_stagedCopyPath), to);
    switch (g_stagedCopy) {
    case STAGED_COPY_WRITTEN:
        /* As a copy of a download, it carries the zone mark the installed exe must lose. */
        return WriteFixtureFile(to, NEW_IMAGE) && SUCCEEDED(StringCchPrintfW(zone, ARRAYSIZE(zone), L"%s:Zone.Identifier", to)) &&
               WriteFixtureFile(zone, "[ZoneTransfer]\r\nZoneId=3\r\n");
    case STAGED_COPY_READ_ONLY:
        return WriteFixtureFile(to, NEW_IMAGE) && SetFileAttributesW(to, FILE_ATTRIBUTE_READONLY);
    case STAGED_COPY_HELD:
        ReleaseStagedCopy();
        g_stagedCopyHolder = CreateFileW(to, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        return g_stagedCopyHolder != INVALID_HANDLE_VALUE &&
               WriteFile(g_stagedCopyHolder, NEW_IMAGE, (DWORD)strlen(NEW_IMAGE), &written, NULL);
    case STAGED_COPY_PARTIAL:
        WriteFixtureFile(to, "partial");
        SetLastError(ERROR_DISK_FULL);
        return FALSE;
    default:
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
}

/* The real move, recording the installed exe moved aside and put back. */
static BOOL WINAPI FixtureMove(LPCWSTR from, LPCWSTR to, DWORD flags)
{
    BOOL moved = MoveFileExW(from, to, flags);
    DWORD error = GetLastError();
    if (moved && Core_PathEquals(from, g_installExe)) g_movesAside++;
    if (moved && Core_PathEquals(to, g_installExe)) g_movesBack++;
    SetLastError(error);
    return moved;
}

/* A manager started during the retries removes the staged copy it finds:
 * with g_stagedCopyRemovedAtPause, the first pause does so, and lets go of
 * g_installedExeHolder. */
static BOOL g_stagedCopyRemovedAtPause;
static HANDLE g_installedExeHolder = INVALID_HANDLE_VALUE;

static void WINAPI FixtureRetryPause(DWORD milliseconds)
{
    (void)milliseconds;
    g_retryPauses++;
    if (!g_stagedCopyRemovedAtPause) return;
    g_stagedCopyRemovedAtPause = FALSE;
    DeleteFileW(g_stagedCopyPath);
    if (g_installedExeHolder != INVALID_HANDLE_VALUE) CloseHandle(g_installedExeHolder);
    g_installedExeHolder = INVALID_HANDLE_VALUE;
}

/* An open manager is a stand-in window whose process (an event) ends once it
 * is asked to close. */
#define MANAGER_WINDOW_STAND_IN ((HWND)(INT_PTR)0x61)
static BOOL g_managerOpen;
static HANDLE g_managerProcessStandIn;
static int g_managerCloseRequests, g_managerWaits;
static DWORD g_managerWaitLimit, g_managerWaitResult;

static HWND WINAPI FixtureManagerWindow(LPCWSTR className, LPCWSTR title)
{
    (void)className; (void)title;
    return g_managerOpen ? MANAGER_WINDOW_STAND_IN : NULL;
}

static DWORD WINAPI FixtureManagerProcess(HWND window, LPDWORD processId)
{
    if (processId) *processId = window == MANAGER_WINDOW_STAND_IN ? MANAGER_PROCESS_ID : 0;
    return window == MANAGER_WINDOW_STAND_IN ? 1 : 0;
}

static HANDLE WINAPI FixtureOpenManagerProcess(DWORD access, BOOL inherit, DWORD processId)
{
    HANDLE copy = NULL;
    (void)access; (void)inherit;
    if (processId != MANAGER_PROCESS_ID || !g_managerProcessStandIn) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    DuplicateHandle(GetCurrentProcess(), g_managerProcessStandIn, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return copy;
}

static BOOL WINAPI FixtureCloseManagerWindow(HWND window, UINT message, WPARAM wp, LPARAM lp)
{
    (void)wp; (void)lp;
    if (window == MANAGER_WINDOW_STAND_IN && message == WM_CLOSE) {
        g_managerCloseRequests++;
        SetEvent(g_managerProcessStandIn);
    }
    return TRUE;
}

static DWORD WINAPI FixtureWaitForManager(HANDLE process, DWORD milliseconds)
{
    g_managerWaits++;
    g_managerWaitLimit = milliseconds;
    g_managerWaitResult = WaitForSingleObject(process, min(milliseconds, FIXTURE_WAIT_MS));
    return g_managerWaitResult;
}

/* Renames over the installed name fail while g_refuseRenameAfterAside and the
 * installed exe is moved aside (FixtureMove counts it). */
static BOOL g_refuseRenameAfterAside;

static BOOL WINAPI FixtureRenameOpenFile(HANDLE file, FILE_INFO_BY_HANDLE_CLASS type, LPVOID information, DWORD bytes)
{
    if (type == FileRenameInfo && g_refuseRenameAfterAside && g_movesAside > g_movesBack) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return SetFileInformationByHandle(file, type, information, bytes);
}

/* The cleanup cmd an update's download or the uninstall starts: recorded, never
 * run. The handles given back are this process's and thread's pseudo handles,
 * which closing leaves alone. g_cleanupBreakawayRefused: the job this process
 * runs in does not let a child leave it. */
static int g_cleanupAttempts, g_cleanupStarts;
static BOOL g_cleanupWaits;   /* its input is a pipe still open: it reads until this process ends */
static DWORD g_cleanupFlags;
static BOOL g_cleanupBreakawayRefused;
static WCHAR g_cleanupCommand[4096];

static BOOL WINAPI FixtureCleanupProcess(LPCWSTR application, LPWSTR commandLine, LPSECURITY_ATTRIBUTES processSecurity,
                                         LPSECURITY_ATTRIBUTES threadSecurity, BOOL inherit, DWORD flags, LPVOID environment,
                                         LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process)
{
    DWORD waiting = 1;
    (void)application; (void)processSecurity; (void)threadSecurity; (void)environment; (void)directory;
    g_cleanupAttempts++;
    g_cleanupWaits = inherit && (startup->dwFlags & STARTF_USESTDHANDLES) && PeekNamedPipe(startup->hStdInput, NULL, 0, NULL, &waiting, NULL) && !waiting;
    if (g_cleanupBreakawayRefused && (flags & CREATE_BREAKAWAY_FROM_JOB)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    g_cleanupStarts++;
    g_cleanupFlags = flags;
    StringCchCopyW(g_cleanupCommand, ARRAYSIZE(g_cleanupCommand), commandLine);
    ZeroMemory(process, sizeof *process);
    process->hProcess = GetCurrentProcess();
    process->hThread = GetCurrentThread();
    return TRUE;
}

static BOOL FixtureDownloadPath(WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchCopyW(out, cch, g_downloadFile));
}

static int g_managerLinkRestores, g_uninstallQuestions, g_waitingSessionChanges;
static BOOL g_uninstallAnyway;

static HRESULT FixtureRestoreManagerLink(const WCHAR *exe)
{
    (void)exe;
    g_managerLinkRestores++;
    return S_FALSE;
}

static int FixtureWaitingChanges(const Profile *profile, PendingEdit *edits, int capacity)
{
    (void)profile; (void)edits; (void)capacity;
    return g_waitingSessionChanges;
}

static BOOL FixtureAskUninstall(HWND owner, LPCWSTR icon, const WCHAR *text, const WCHAR *ok, const WCHAR *cancel, BOOL defaultCancel)
{
    (void)owner; (void)icon; (void)text; (void)ok; (void)cancel; (void)defaultCancel;
    g_uninstallQuestions++;
    return g_uninstallAnyway;
}

static BOOL WINAPI FixtureWindowsVersion(LPOSVERSIONINFOEXW version, DWORD type, DWORDLONG conditions)
{
    (void)version; (void)type; (void)conditions;
    return !g_windowsTooOld;
}

static BOOL FixtureInstallSource(WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchCopyW(out, cch, g_installSource));
}

static BOOL FixtureInstallExe(WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchCopyW(out, cch, g_installExe));
}

static BOOL FixtureInstallDir(WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchCopyW(out, cch, g_installDir));
}

static BOOL FixtureUninstallStateDir(WCHAR *out, size_t cch)
{
    return g_uninstallStateDir[0] && SUCCEEDED(StringCchCopyW(out, cch, g_uninstallStateDir));
}

/* What the installer starts (the installed manager): recorded, never run. */
static int g_installSpawns;
static BOOL g_installSpawnFails;
static WCHAR g_installSpawnExe[MAX_PATH], g_installSpawnArguments[64];

static BOOL FixtureInstallSpawn(const WCHAR *exe, const WCHAR *args, DWORD *pid)
{
    if (pid) *pid = 0;
    g_installSpawns++;
    g_frontAllowedAtSpawn = AnyProcessMayComeToFront();
    StringCchCopyW(g_installSpawnExe, ARRAYSIZE(g_installSpawnExe), exe);
    StringCchCopyW(g_installSpawnArguments, ARRAYSIZE(g_installSpawnArguments), args);
    if (!g_installSpawnFails) return TRUE;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static int FixtureInstallMessage(HWND owner, UINT flags, const WCHAR *format, ...)
{
    (void)owner; (void)flags; (void)format;
    g_installMessages++;
    return IDOK;
}

static BOOL FixtureNoRegistryString(HKEY root, const WCHAR *key, const WCHAR *value, WCHAR *out, size_t cch)
{
    (void)root; (void)key; (void)value;
    if (cch) out[0] = 0;
    return FALSE;
}

static BOOL FixtureRegisterString(HKEY root, const WCHAR *key, const WCHAR *value, const WCHAR *data, BOOL *changed)
{
    (void)root; (void)key;
    if (changed) *changed = TRUE;
    g_registrations++;
    if (wcscmp(value, L"InstallPath") == 0) StringCchCopyW(g_registeredInstallPath, ARRAYSIZE(g_registeredInstallPath), data);
    return g_registrationFailure != REGISTRATION_STRING_FAILS;
}

static BOOL FixtureNoRegistryNumber(HKEY root, const WCHAR *key, const WCHAR *value, DWORD *out)
{
    (void)root; (void)key; (void)value; (void)out;
    return FALSE;
}

static BOOL FixtureRegisterNumber(HKEY root, const WCHAR *key, const WCHAR *value, DWORD data)
{
    (void)root; (void)key; (void)value; (void)data;
    g_registrations++;
    return g_registrationFailure != REGISTRATION_NUMBER_FAILS;
}

static LSTATUS FixtureEraseRegistryTree(HKEY root, const WCHAR *key)
{
    (void)root;
    if (wcscmp(key, REG_UNINSTALL) == 0) g_removedAt.uninstallKey = ++g_uninstallStep;
    if (wcscmp(key, REG_ROOT) == 0) g_removedAt.rootKey = ++g_uninstallStep;
    return ERROR_SUCCESS;
}

static void FixtureInstallProfiles(ProfileList *list, const ClaudePackage *package)
{
    static const WCHAR *const kFolders[] = { WATCHED_PROFILE, UNWATCHED_PROFILE, CLOSED_PROFILE };
    size_t i;
    (void)package;
    ZeroMemory(list, sizeof *list);
    for (i = 0; i < ARRAYSIZE(kFolders); i++) {
        Profile *profile = &list->items[list->count++];
        StringCchCopyW(profile->folder, ARRAYSIZE(profile->folder), kFolders[i]);
        StringCchCopyW(profile->name, ARRAYSIZE(profile->name), kFolders[i] + wcslen(PROFILE_PREFIX));
        JoinPath(g_root, kFolders[i], profile->dataDir, ARRAYSIZE(profile->dataDir));
        profile->running = !g_listMissesRunning && !Core_EqualsI(kFolders[i], CLOSED_PROFILE);
    }
}

static BOOL FixtureProfileFolderIsLink(const Profile *profile)
{
    (void)profile;
    return g_profileFolderIsLink;
}

static RemoveResult FixtureRecycleProfileData(HWND owner, const Profile *profile)
{
    (void)owner; (void)profile;
    return REMOVE_FAILED;
}

static BOOL FixtureProfileRunning(const Profile *profile)
{
    (void)profile;
    return g_profileStillRunning;
}

static BOOL FixtureInstalledClaude(ClaudePackage *package)
{
    ZeroMemory(package, sizeof *package);
    package->found = TRUE;
    return TRUE;
}

static BOOL FixtureProfileWatched(const Profile *profile)
{
    return Core_EqualsI(profile->folder, WATCHED_PROFILE);
}

static BOOL FixtureStopWatchersForInstall(BOOL giveBack)
{
    g_watcherStops++;
    g_stopGaveBack = giveBack;
    if (g_profileStartsWhileStopping) g_profileStillRunning = TRUE;
    return !g_refuseWatcherStop;
}

static BOOL FixtureRestartWatcher(const Profile *profile)
{
    if (Core_EqualsI(profile->folder, WATCHED_PROFILE)) g_watchedProfileRestarts++;
    else g_otherProfileRestarts++;
    return !g_newWatcherNeverComes;
}

static BOOL FixtureRegisterHandler(const WCHAR *exe)
{
    (void)exe;
    return g_registrationFailure != REGISTRATION_HANDLER_FAILS;
}

static BOOL FixtureRegisterNotifications(const WCHAR *exe)
{
    (void)exe;
    return g_registrationFailure != REGISTRATION_NOTIFICATIONS_FAIL;
}

static HRESULT FixtureCreateManagerLink(const WCHAR *exe)
{
    (void)exe;
    return g_registrationFailure == REGISTRATION_MANAGER_LINK_FAILS ? E_ACCESSDENIED : S_OK;
}

static void FixtureUnregisterHandler(void)
{
    g_handlerRemovals++;
    g_removedAt.handler = ++g_uninstallStep;
}

static void FixtureUnregisterNotifications(void)
{
    g_removedAt.notifications = ++g_uninstallStep;
}

static void FixtureRemovePins(void)
{
    g_removedAt.pins = ++g_uninstallStep;
}

static void FixtureRemoveShortcuts(const Profile *profile)
{
    g_everyProfileShortcutRemoved = profile == NULL;
    g_removedAt.shortcuts = ++g_uninstallStep;
}

static void FixtureRemoveManagerLink(void)
{
    g_removedAt.managerLink = ++g_uninstallStep;
}

static void FixtureRemoveDownload(void)
{
    g_downloadRemovals++;
    g_removedAt.download = ++g_uninstallStep;
}

/* The lock that keeps installs apart. */
#define INSTALL_LOCK_STAND_IN ((HANDLE)(INT_PTR)0x91)
static BOOL g_installLockRefused;
static int g_installLocks, g_installUnlocks, g_copiesAtLock, g_restartsAtUnlock;

static HANDLE FixtureInstallLock(const WCHAR *name, DWORD milliseconds)
{
    (void)name; (void)milliseconds;
    g_installLocks++;
    g_copiesAtLock = g_copies + g_watcherStops + g_managerCloseRequests;
    return g_installLockRefused ? NULL : INSTALL_LOCK_STAND_IN;
}

static void FixtureInstallUnlock(HANDLE lock)
{
    if (lock != INSTALL_LOCK_STAND_IN) return;
    g_installUnlocks++;
    g_restartsAtUnlock = g_watchedProfileRestarts;
}

static void FixtureClearNotice(void)
{
    g_noticesCleared++;
    g_removedAt.notice = ++g_uninstallStep;
}

/* A profile's taskbar menu. */
static void FixtureForgetMenu(const WCHAR *folder)
{
    (void)folder;
    if (!g_menusForgotten++) g_removedAt.firstMenu = ++g_uninstallStep;
}

static BOOL WINAPI FixtureEmptyFolderRemoval(LPCWSTR path)
{
    (void)path;
    g_emptyFolderRemovals++;
    return TRUE;
}

/* The refreshes a change of language makes, recorded and never made: one
 * pass for all profiles, each profile with its own icon, "<folder>.ico",
 * except the one whose icon cannot be made. */
static int g_languageIcons, g_languageShortcutPasses, g_languagePinPasses, g_languageShortcutRefreshes, g_languagePinRefreshes;
static BOOL g_languageRefreshesMatch, g_iconlessProfileRefreshed;
static const WCHAR *g_iconlessProfile;

static BOOL FixtureLanguageIcon(const ClaudePackage *package, const Profile *profile, WCHAR *out, size_t cch)
{
    (void)package;
    g_languageIcons++;
    if (g_iconlessProfile && wcscmp(profile->folder, g_iconlessProfile) == 0) return FALSE;
    return SUCCEEDED(StringCchPrintfW(out, cch, L"%s.ico", profile->folder));
}

/* How many profiles a pass refreshes; an icon that is not the profile's, or
 * a profile with an icon left out, is a mismatch. */
static int RecordLanguageRefreshes(const ProfileList *list, const WCHAR *const *icons)
{
    WCHAR expected[MAX_PATH];
    int i, refreshed = 0;
    for (i = 0; i < list->count; i++) {
        BOOL iconless = g_iconlessProfile && wcscmp(list->items[i].folder, g_iconlessProfile) == 0;
        if (!icons[i]) {
            if (!iconless) g_languageRefreshesMatch = FALSE;
            continue;
        }
        if (iconless) g_iconlessProfileRefreshed = TRUE;
        if (FAILED(StringCchPrintfW(expected, ARRAYSIZE(expected), L"%s.ico", list->items[i].folder)) || wcscmp(icons[i], expected) != 0)
            g_languageRefreshesMatch = FALSE;
        refreshed++;
    }
    return refreshed;
}

static void FixtureLanguageShortcutRefresh(const ProfileList *list, const WCHAR *const *icons)
{
    g_languageShortcutPasses++;
    g_languageShortcutRefreshes += RecordLanguageRefreshes(list, icons);
}

static void FixtureLanguagePinRefresh(const ProfileList *list, const WCHAR *const *icons)
{
    g_languagePinPasses++;
    g_languagePinRefreshes += RecordLanguageRefreshes(list, icons);
}
#define CopyFileW FixtureCopyToStaged
#define MoveFileExW FixtureMove
#define SetFileInformationByHandle FixtureRenameOpenFile
#define RemoveDirectoryW FixtureEmptyFolderRemoval
#define Sleep FixtureRetryPause
#define FindWindowW FixtureManagerWindow
#define GetWindowThreadProcessId FixtureManagerProcess
#define OpenProcess FixtureOpenManagerProcess
#define PostMessageW FixtureCloseManagerWindow
#define WaitForSingleObject FixtureWaitForManager
#define CreateProcessW FixtureCleanupProcess
#define VerifyVersionInfoW FixtureWindowsVersion
#define Util_SelfExe FixtureInstallSource
#define Util_InstallExe FixtureInstallExe
#define Util_InstallDir FixtureInstallDir
#define Util_StateDir FixtureUninstallStateDir
#define Util_Spawn FixtureInstallSpawn
#define Util_Lock FixtureInstallLock
#define Util_Unlock FixtureInstallUnlock
#define AllowSetForegroundWindow FixtureAllowForeground
#define Util_Log FixtureLog
#define Util_RegGetString FixtureNoRegistryString
#define Util_RegSetStringIfDifferent FixtureRegisterString
#define Util_RegGetDword FixtureNoRegistryNumber
#define Util_RegSetDword FixtureRegisterNumber
#define Util_RegDeleteTree FixtureEraseRegistryTree
#define Ui_Message FixtureInstallMessage
#define Profiles_Load FixtureInstallProfiles
#define Profiles_IsLinked FixtureProfileFolderIsLink
#define Profiles_RecycleData FixtureRecycleProfileData
#define Claude_IsRunning FixtureProfileRunning
#define Claude_FindPackage FixtureInstalledClaude
#define Taskbar_IsWatched FixtureProfileWatched
#define Taskbar_StopWatchers FixtureStopWatchersForInstall
#define Taskbar_WatchNow FixtureRestartWatcher
#define Handler_Register FixtureRegisterHandler
#define Handler_Unregister FixtureUnregisterHandler
#define Notify_Register FixtureRegisterNotifications
#define Notify_Unregister FixtureUnregisterNotifications
#define TaskbarPin_RemoveOurs FixtureRemovePins
#define Shortcut_RemoveOurs FixtureRemoveShortcuts
#define Shortcut_CreateManagerLink FixtureCreateManagerLink
#define Shortcut_RestoreManagerLink FixtureRestoreManagerLink
#define Shortcut_RemoveManagerLink FixtureRemoveManagerLink
#define Update_RemoveDownload FixtureRemoveDownload
#define Recent_Forget FixtureForgetMenu
#define Announce_Clear FixtureClearNotice
#define Update_DownloadPath FixtureDownloadPath
#define SessionStore_LoadPending FixtureWaitingChanges
#define Ui_Ask FixtureAskUninstall
#define Install_IsInstalledCopy TestedInstall_IsInstalledCopy
#define Install_IsRegistered TestedInstall_IsRegistered
#define Install_Run TestedInstall_Run
#define Install_Repair TestedInstall_Repair
#define Install_Uninstall TestedInstall_Uninstall
#define Install_FinishUninstall TestedInstall_FinishUninstall
#define Install_ApplyLanguage TestedInstall_ApplyLanguage
#define Icons_Ensure FixtureLanguageIcon
#define Shortcut_RefreshProfiles FixtureLanguageShortcutRefresh
#define TaskbarPin_RefreshProfiles FixtureLanguagePinRefresh
#include "../src/install.c"
#undef CopyFileW
#undef MoveFileExW
#undef SetFileInformationByHandle
#undef RemoveDirectoryW
#undef Sleep
#undef FindWindowW
#undef GetWindowThreadProcessId
#undef OpenProcess
#undef PostMessageW
#undef WaitForSingleObject
#undef CreateProcessW
#undef VerifyVersionInfoW
#undef Util_SelfExe
#undef Util_InstallExe
#undef Util_InstallDir
#undef Util_StateDir
#undef Util_Spawn
#undef Util_Lock
#undef Util_Unlock
#undef AllowSetForegroundWindow
#undef Util_Log
#undef Util_RegGetString
#undef Util_RegSetStringIfDifferent
#undef Util_RegGetDword
#undef Util_RegSetDword
#undef Util_RegDeleteTree
#undef Ui_Message
#undef Profiles_Load
#undef Profiles_IsLinked
#undef Profiles_RecycleData
#undef Claude_IsRunning
#undef Claude_FindPackage
#undef Taskbar_IsWatched
#undef Taskbar_StopWatchers
#undef Taskbar_WatchNow
#undef Handler_Register
#undef Handler_Unregister
#undef Notify_Register
#undef Notify_Unregister
#undef TaskbarPin_RemoveOurs
#undef Shortcut_RemoveOurs
#undef Shortcut_CreateManagerLink
#undef Shortcut_RestoreManagerLink
#undef Shortcut_RemoveManagerLink
#undef Update_RemoveDownload
#undef Recent_Forget
#undef Announce_Clear
#undef Update_DownloadPath
#undef SessionStore_LoadPending
#undef Ui_Ask
#undef Install_IsInstalledCopy
#undef Install_IsRegistered
#undef Install_Run
#undef Install_Repair
#undef Install_Uninstall
#undef Install_FinishUninstall
#undef Install_ApplyLanguage
#undef Icons_Ensure
#undef Shortcut_RefreshProfiles
#undef TaskbarPin_RefreshProfiles

static void ResetInstallRecords(void)
{
    g_copies = g_retryPauses = g_watcherStops = g_watchedProfileRestarts = g_otherProfileRestarts = g_registrations = 0;
    g_installMessages = g_movesAside = g_movesBack = 0;
    g_stopGaveBack = FALSE;
    g_stagedCopyPath[0] = g_registeredInstallPath[0] = 0;
    ZeroMemory(&g_removedAt, sizeof g_removedAt);
    g_uninstallStep = g_emptyFolderRemovals = g_downloadRemovals = g_handlerRemovals = g_menusForgotten = 0;
    g_everyProfileShortcutRemoved = FALSE;
    g_managerCloseRequests = g_managerWaits = 0;
    g_installLocks = g_installUnlocks = g_copiesAtLock = g_restartsAtUnlock = 0;
    g_managerWaitLimit = g_managerWaitResult = 0;
    if (g_managerProcessStandIn) ResetEvent(g_managerProcessStandIn);
    g_cleanupAttempts = g_cleanupStarts = 0;
    g_cleanupWaits = FALSE;
    g_cleanupFlags = 0;
    g_cleanupCommand[0] = 0;
    g_installSpawns = g_foregroundGrants = 0;
    g_frontAllowedAtSpawn = FALSE;
    g_installSpawnExe[0] = g_installSpawnArguments[0] = 0;
    g_managerLinkRestores = g_uninstallQuestions = 0;
}

/* The files of the private install folder whose name ends with `suffix`. */
static int CountInstallFiles(const WCHAR *suffix)
{
    WCHAR pattern[MAX_PATH];
    WIN32_FIND_DATAW found;
    HANDLE search;
    int count = 0;
    if (FAILED(StringCchPrintfW(pattern, ARRAYSIZE(pattern), L"%s\\*%s", g_installDir, suffix))) return -1;
    search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) return 0;
    do {
        count++;
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return count;
}

static BOOL PrepareInstallFixture(void)
{
    g_managerProcessStandIn = CreateEventW(NULL, TRUE, FALSE, NULL);
    return Prepared("make the private install paths",
                    JoinPath(g_root, L"install", g_installDir, ARRAYSIZE(g_installDir)) &&
                    JoinPath(g_installDir, L"installed.exe", g_installExe, ARRAYSIZE(g_installExe)) &&
                    JoinPath(g_root, L"download.exe", g_installSourceFixture, ARRAYSIZE(g_installSourceFixture))) &&
           Prepared("create the private install folder", CreateDirectoryW(g_installDir, NULL)) &&
           Prepared("write the installed exe", WriteFixtureFile(g_installExe, ORIGINAL_IMAGE)) &&
           Prepared("make a stand-in for an open manager's process", g_managerProcessStandIn != NULL);
}

static void EndInstallFixture(void)
{
    ReleaseStagedCopy();
    if (g_managerProcessStandIn) CloseHandle(g_managerProcessStandIn);
    g_managerProcessStandIn = NULL;
}

/* The one kept profile the uninstall checks use: closed, never opened. */
static void MakeUninstallList(ProfileList *list)
{
    ZeroMemory(list, sizeof *list);
    list->count = 1;
    StringCchCopyW(list->items[0].folder, ARRAYSIZE(list->items[0].folder), KEPT_PROFILE);
    StringCchCopyW(list->items[0].name, ARRAYSIZE(list->items[0].name), KEPT_PROFILE + wcslen(PROFILE_PREFIX));
    JoinPath(g_root, KEPT_PROFILE, list->items[0].dataDir, ARRAYSIZE(list->items[0].dataDir));
}

static void CheckInstallRefusals(void)
{
    ProfileList list;
    BOOL removeData[MAX_PROFILES] = { 0 };
    ResetInstallRecords();
    g_windowsTooOld = TRUE;
    Check("an unsupported Windows is refused before anything is stopped or copied",
          !TestedInstall_Run(FALSE) && g_watcherStops == 0 && g_copies == 0 && g_installMessages == 1);
    g_windowsTooOld = FALSE;
    ResetInstallRecords();
    g_refuseWatcherStop = TRUE;
    Check("the installer gives up when a watcher does not acknowledge its stop",
          !TestedInstall_Run(FALSE) && g_installMessages == 1 && g_copies == 0);
    Check("an install asks the watchers to hand over, not to give the windows back", g_watcherStops == 1 && !g_stopGaveBack);
    Check("after a failed stop, the profile that ran with a watcher gets one again, and no other profile does",
          g_watchedProfileRestarts == 1 && g_otherProfileRestarts == 0);
    MakeUninstallList(&list);
    ResetInstallRecords();
    Check("an uninstall gives up when a watcher does not acknowledge its stop, removing nothing",
          !TestedInstall_Uninstall(NULL, &list, removeData) && g_handlerRemovals == 0 && !g_removedAt.uninstallKey &&
          !g_removedAt.rootKey && !g_removedAt.download);
    Check("an uninstall asks the watchers to give the windows back to Claude", g_watcherStops == 1 && g_stopGaveBack);
    Check("an uninstall that gives up says why", g_installMessages == 1);
    FixtureInstallProfiles(&list, NULL);
    ResetInstallRecords();
    TestedInstall_Uninstall(NULL, &list, removeData);
    Check("after a failed stop, the uninstall gives the profile that ran with a watcher one again, and no other profile one",
          g_watcherStops == 1 && g_watchedProfileRestarts == 1 && g_otherProfileRestarts == 0);
    g_refuseWatcherStop = FALSE;
}

static void CheckAtomicInstall(void)
{
    WCHAR staged[MAX_PATH], interrupted[MAX_PATH], zone[MAX_PATH + 32], self[MAX_PATH];
    HANDLE holder;
    HMODULE runningImage;

    ResetInstallRecords();
    g_stagedCopy = STAGED_COPY_REFUSED;
    Check("an install whose copy keeps failing is reported once", !TestedInstall_Run(FALSE) && g_installMessages == 1);
    Check("a failing copy is tried INSTALL_ATTEMPTS times, a pause apart",
          g_copies == INSTALL_ATTEMPTS && g_retryPauses == INSTALL_ATTEMPTS - 1);
    Check("a failed copy keeps the installed exe", FileHolds(g_installExe, ORIGINAL_IMAGE));
    Check("a failed copy gives the running profile its stopped watcher back",
          g_watcherStops == 1 && g_watchedProfileRestarts == 1 && g_otherProfileRestarts == 0);
    Check("a failed copy registers nothing", g_registrations == 0);
    Check("an install keeps another one waiting, from before its first change until the watchers are back",
          g_installLocks == 1 && g_copiesAtLock == 0 && g_installUnlocks == 1 && g_restartsAtUnlock == 1);
    ResetInstallRecords();
    g_installLockRefused = TRUE;
    TestedInstall_Run(FALSE);
    Check("...and goes on when the other one never ends", g_copies == INSTALL_ATTEMPTS && g_watchedProfileRestarts == 1 && g_installUnlocks == 0);
    g_installLockRefused = FALSE;
    ResetInstallRecords();
    g_managerOpen = TRUE;
    TestedInstall_Run(FALSE);
    g_managerOpen = FALSE;
    Check("an open manager is asked to close, then waited for until it has exited",
          g_managerCloseRequests == 1 && g_managerWaits == 1 && g_managerWaitLimit == MANAGER_CLOSE_WAIT_MS &&
          g_managerWaitResult == WAIT_OBJECT_0);
    Check("a failed install opens again the manager it closed, which may come to the front",
          g_installMessages == 1 && g_installSpawns == 1 && Core_PathEquals(g_installSpawnExe, g_installExe) &&
          g_installSpawnArguments[0] == 0 && g_frontAllowedAtSpawn);

    ResetInstallRecords();
    g_stagedCopy = STAGED_COPY_PARTIAL;
    Check("an install whose copy breaks off is reported", !TestedInstall_Run(FALSE));
    Check("a copy that broke off keeps the installed exe and leaves no .new",
          FileHolds(g_installExe, ORIGINAL_IMAGE) && CountInstallFiles(STAGED_SUFFIX) == 0);

    if (!Prepared("make the staged, moved-aside and zone mark paths",
                  SUCCEEDED(StringCchPrintfW(staged, ARRAYSIZE(staged), L"%s" STAGED_SUFFIX, g_installExe)) &&
                  SUCCEEDED(StringCchPrintfW(interrupted, ARRAYSIZE(interrupted), L"%s.1234" ASIDE_SUFFIX, g_installExe)) &&
                  SUCCEEDED(StringCchPrintfW(zone, ARRAYSIZE(zone), L"%s:Zone.Identifier", g_installExe))) ||
        !Prepared("leave a .new and an .old of an interrupted install",
                  WriteFixtureFile(staged, "interrupted") && WriteFixtureFile(interrupted, "interrupted")))
        return;
    ResetInstallRecords();
    g_stagedCopy = STAGED_COPY_WRITTEN;
    g_languageShortcutPasses = g_languagePinPasses = 0;
    Check("a successful install is reported without a message", TestedInstall_Run(FALSE) && g_installMessages == 0);
    Check("an install over an older copy brings the profiles' shortcuts and pins up to date", g_languageShortcutPasses == 1 && g_languagePinPasses == 1);
    Check("the new copy is written next to the installed exe as .new", Core_PathEquals(g_stagedCopyPath, staged));
    Check("the new copy takes the installed exe's name", FileHolds(g_installExe, NEW_IMAGE));
    Check("an install leaves no .new or .old behind", CountInstallFiles(STAGED_SUFFIX) == 0 && CountInstallFiles(ASIDE_SUFFIX) == 0);
    Check("the installed exe does not keep the download's zone mark", GetFileAttributesW(zone) == INVALID_FILE_ATTRIBUTES);
    Check("a successful install registers the installed exe's path",
          g_registrations > 0 && Core_PathEquals(g_registeredInstallPath, g_installExe));
    Check("a successful install gives the running profile its watcher back, and no other profile one",
          g_watcherStops == 1 && g_watchedProfileRestarts == 1 && g_otherProfileRestarts == 0);
    Check("an install from a file other than the update's download leaves that file", g_cleanupStarts == 0);
    ResetInstallRecords();
    g_installSource = g_downloadFile;
    Check("an update installed from its download deletes it once it has exited",
          TestedInstall_Run(FALSE) && g_cleanupStarts == 1 && wcsstr(g_cleanupCommand, L"del /f /q \"") != NULL &&
          wcsstr(g_cleanupCommand, g_downloadFile) != NULL);
    g_installSource = g_installSourceFixture;
    ResetInstallRecords();
    g_stagedCopy = STAGED_COPY_READ_ONLY;
    Check("a copy marked read-only, as from a read-only medium, is still installed",
          TestedInstall_Run(FALSE) && FileHolds(g_installExe, NEW_IMAGE) &&
          !(GetFileAttributesW(g_installExe) & FILE_ATTRIBUTE_READONLY));
    g_stagedCopy = STAGED_COPY_WRITTEN;

    if (!Prepared("write the installed exe", WriteFixtureFile(g_installExe, ORIGINAL_IMAGE))) return;
    holder = CreateFileW(g_installExe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (Prepared("hold the installed exe open without sharing, as a scanner can", holder != INVALID_HANDLE_VALUE)) {
        ResetInstallRecords();
        Check("an install over a held exe is reported", !TestedInstall_Run(FALSE) && g_installMessages == 1);
        Check("over a held exe, the copy is made once and only its renaming is retried",
              g_copies == 1 && g_retryPauses == INSTALL_ATTEMPTS - 1 && g_movesAside == 0);
        CloseHandle(holder);
        Check("a held exe keeps its content, with no .new or .old left",
              FileHolds(g_installExe, ORIGINAL_IMAGE) && CountInstallFiles(STAGED_SUFFIX) == 0 && CountInstallFiles(ASIDE_SUFFIX) == 0);
    }
    g_installedExeHolder = CreateFileW(g_installExe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (Prepared("hold the installed exe open without sharing", g_installedExeHolder != INVALID_HANDLE_VALUE)) {
        ResetInstallRecords();
        g_stagedCopyRemovedAtPause = TRUE;
        Check("a staged copy that a manager started meanwhile removed is made again",
              TestedInstall_Run(FALSE) && g_copies == 2 && FileHolds(g_installExe, NEW_IMAGE));
        g_stagedCopyRemovedAtPause = FALSE;
        if (g_installedExeHolder != INVALID_HANDLE_VALUE) CloseHandle(g_installedExeHolder);
        g_installedExeHolder = INVALID_HANDLE_VALUE;
        if (!Prepared("write the installed exe", WriteFixtureFile(g_installExe, ORIGINAL_IMAGE))) return;
    }

    /* A new copy that something else holds cannot take the installed name. */
    ResetInstallRecords();
    g_stagedCopy = STAGED_COPY_HELD;
    Check("an install whose new copy cannot take the installed name is reported",
          !TestedInstall_Run(FALSE) && g_installMessages == 1 && g_copies == 1);
    Check("the installed exe stays in place while its new copy is held",
          g_movesAside == 0 && FileHolds(g_installExe, ORIGINAL_IMAGE) && CountInstallFiles(ASIDE_SUFFIX) == 0);
    ReleaseStagedCopy();
    ResetInstallRecords();
    TestedInstall_Repair();
    Check("a .new that could not be deleted goes at the next start", CountInstallFiles(STAGED_SUFFIX) == 0);
    Check("each start restores the manager's shortcut if it is missing", g_managerLinkRestores == 1);
    g_stagedCopy = STAGED_COPY_WRITTEN;

    if (!Prepared("copy an exe as the installed one", Util_SelfExe(self, ARRAYSIZE(self)) && CopyFileW(self, g_installExe, FALSE)))
        return;
    /* Mapped as an image, the file behaves as a running exe: it cannot be
     * replaced or deleted, but it can be renamed. */
    runningImage = LoadLibraryExW(g_installExe, NULL, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!Prepared("map the installed exe as Windows maps a running one", runningImage != NULL)) return;
    ResetInstallRecords();
    g_refuseRenameAfterAside = TRUE;
    Check("a running exe moved aside for a new copy that cannot take its name is put back at once",
          !TestedInstall_Run(FALSE) && g_movesAside == INSTALL_ATTEMPTS && g_movesBack == INSTALL_ATTEMPTS &&
          Util_FileExists(g_installExe) && !FileHolds(g_installExe, NEW_IMAGE) && CountInstallFiles(ASIDE_SUFFIX) == 0);
    g_refuseRenameAfterAside = FALSE;
    ResetInstallRecords();
    Check("a running installed exe is replaced", TestedInstall_Run(FALSE) && FileHolds(g_installExe, NEW_IMAGE));
    Check("the running exe is moved aside as .old until it exits",
          g_movesAside == 1 && g_movesBack == 0 && CountInstallFiles(ASIDE_SUFFIX) == 1 && CountInstallFiles(STAGED_SUFFIX) == 0);
    FreeLibrary(runningImage);
    ResetInstallRecords();
    TestedInstall_Repair();
    Check("the next start removes the exe moved aside and the update download",
          CountInstallFiles(ASIDE_SUFFIX) == 0 && g_downloadRemovals == 1);
}

static void CheckInstallRegistration(void)
{
    int failure;
    g_stagedCopy = STAGED_COPY_WRITTEN;
    for (failure = REGISTRATION_STRING_FAILS; failure < REGISTRATION_FAILURE_COUNT; failure++) {
        g_registrationFailure = (RegistrationFailure)failure;
        ResetInstallRecords();
        CheckFor("an install whose registration fails is reported as incomplete", kRegistrationFailureNames[failure],
                 !TestedInstall_Run(FALSE) && g_installMessages == 1);
        CheckFor("a failed registration gives the running profile its watcher back", kRegistrationFailureNames[failure],
                 g_watcherStops == 1 && g_watchedProfileRestarts == 1);
    }
    g_registrationFailure = REGISTRATION_HANDLER_FAILS;
    ResetInstallRecords();
    g_managerOpen = TRUE;
    g_installSource = g_downloadFile;
    Check("a failed registration opens again the manager the installer closed, and the update's download still goes",
          !TestedInstall_Run(FALSE) && g_installSpawns == 1 && g_installSpawnArguments[0] == 0 && g_cleanupStarts == 1 &&
          wcsstr(g_cleanupCommand, L"del /f /q \"") != NULL && wcsstr(g_cleanupCommand, g_downloadFile) != NULL);
    g_managerOpen = FALSE;
    g_installSource = g_installSourceFixture;
    ResetInstallRecords();
    Check("after a failed registration, the manager the user asked for opens, without asking about claude:// links",
          !TestedInstall_Run(TRUE) && g_installSpawns == 1 && g_installSpawnArguments[0] == 0 && g_installMessages == 1);
    g_registrationFailure = REGISTRATION_SUCCEEDS;
    ResetInstallRecords();
    g_profileStillRunning = FALSE;
    Check("a profile closed during the install gets no watcher",
          TestedInstall_Run(FALSE) && g_watcherStops == 1 && g_watchedProfileRestarts == 0);
    g_profileStillRunning = TRUE;
    ResetInstallRecords();
    g_listMissesRunning = TRUE;
    Check("a watcher that was stopped is started again even when the list had not seen its Claude",
          TestedInstall_Run(FALSE) && g_watcherStops == 1 && g_watchedProfileRestarts == 1 && g_otherProfileRestarts == 0);
    g_listMissesRunning = FALSE;
    ResetInstallRecords();
    g_newWatcherNeverComes = TRUE;
    Check("an install goes on without a watcher that does not come back", TestedInstall_Run(FALSE) && g_watchedProfileRestarts == 1);
    g_newWatcherNeverComes = FALSE;
}

/* Install_Run(TRUE): the manager the user installed starts at once. */
static void CheckInstalledManagerStart(void)
{
    g_stagedCopy = STAGED_COPY_WRITTEN;
    ResetInstallRecords();
    Check("an update starts the installed manager without asking about claude:// links again",
          TestedInstall_Run(TRUE) && g_installSpawns == 1 && Core_PathEquals(g_installSpawnExe, g_installExe) &&
          g_installSpawnArguments[0] == 0);
    Check("the manager the user installed may come to the front: that is allowed before it starts", g_frontAllowedAtSpawn);
    if (!Prepared("remove the installed exe, as before a first install", DeleteFileW(g_installExe))) return;
    ResetInstallRecords();
    Check("a first install starts the manager offering to set up claude:// links",
          TestedInstall_Run(TRUE) && g_installSpawns == 1 && wcscmp(g_installSpawnArguments, L"--set-up-links") == 0);
    ResetInstallRecords();
    g_installSpawnFails = TRUE;
    Check("an installed manager that cannot be started is reported",
          !TestedInstall_Run(TRUE) && g_installSpawns == 1 && g_installMessages == 1);
    g_installSpawnFails = FALSE;
}

static void ResetLanguageRecords(const WCHAR *iconlessProfile)
{
    ResetInstallRecords();
    g_languageIcons = g_languageShortcutPasses = g_languagePinPasses = g_languageShortcutRefreshes = g_languagePinRefreshes = 0;
    g_languageRefreshesMatch = TRUE;
    g_iconlessProfile = iconlessProfile;
    g_iconlessProfileRefreshed = FALSE;
}

/* After a change of the interface language, what Windows shows of the
 * program is written again in it. */
static void CheckLanguageApplied(void)
{
    ClaudePackage package;
    ProfileList list;
    ZeroMemory(&package, sizeof package);
    FixtureInstallProfiles(&list, &package);
    ResetLanguageRecords(NULL);
    TestedInstall_ApplyLanguage(&package, &list);
    Check("a change of language writes the Apps & features entry and the manager's shortcut again",
          Core_PathEquals(g_registeredInstallPath, g_installExe) && g_managerLinkRestores == 1);
    Check("a change of language refreshes every profile's shortcuts and pins in one pass each, with its own icon",
          g_languageIcons == list.count && g_languageShortcutPasses == 1 && g_languagePinPasses == 1 &&
          g_languageShortcutRefreshes == list.count && g_languagePinRefreshes == list.count && g_languageRefreshesMatch);
    ResetLanguageRecords(UNWATCHED_PROFILE);
    TestedInstall_ApplyLanguage(&package, &list);
    Check("a profile whose icon cannot be made keeps its shortcuts and pin as they are, the others are refreshed",
          g_languageIcons == list.count && g_languageShortcutRefreshes == list.count - 1 &&
          g_languagePinRefreshes == list.count - 1 && !g_iconlessProfileRefreshed && g_languageRefreshesMatch);
    ResetLanguageRecords(NULL);
}

/* The files a profile never opened may hold: the settings copied to it. */
static BOOL WriteCopiedSettings(const WCHAR *dataDir, WCHAR *desktopSettings, size_t desktopCch, WCHAR *appSettings, size_t appCch)
{
    return (Util_DirExists(dataDir) || CreateDirectoryW(dataDir, NULL)) &&
           JoinPath(dataDir, CLAUDE_DESKTOP_SETTINGS, desktopSettings, desktopCch) && WriteFixtureFile(desktopSettings, "{}") &&
           JoinPath(dataDir, CLAUDE_APP_SETTINGS, appSettings, appCch) && WriteFixtureFile(appSettings, "{}");
}

static void CheckUninstall(void)
{
    ProfileList list;
    BOOL removeData[MAX_PROFILES] = { 0 };
    WCHAR stateFile[MAX_PATH], desktopSettings[MAX_PATH], appSettings[MAX_PATH], localState[MAX_PATH] = L"", userFile[MAX_PATH] = L"";
    MakeUninstallList(&list);
    if (!Prepared("make a private state folder holding a file",
                  JoinPath(g_root, L"uninstall-state", g_uninstallStateDir, ARRAYSIZE(g_uninstallStateDir)) &&
                  CreateDirectoryW(g_uninstallStateDir, NULL) &&
                  JoinPath(g_uninstallStateDir, L"fixture.log", stateFile, ARRAYSIZE(stateFile)) && WriteFixtureFile(stateFile, "log"))) {
        g_uninstallStateDir[0] = 0;
        return;
    }
    ResetInstallRecords();
    g_profileStillRunning = FALSE;
    g_profileStartsWhileStopping = TRUE;
    Check("a kept profile that starts during the uninstall keeps its folder",
          TestedInstall_Uninstall(NULL, &list, removeData) && g_emptyFolderRemovals == 0);
    Check("an uninstall removes the claude:// handler, gives Claude its notifications back, removes the pins, every profile's shortcuts and both registry keys",
          g_handlerRemovals == 1 && g_removedAt.notifications && g_removedAt.pins && g_removedAt.shortcuts && g_everyProfileShortcutRemoved &&
          g_removedAt.uninstallKey && g_removedAt.rootKey);
    Check("the update download goes after REG_ROOT, so that a download ending meanwhile deletes itself",
          g_downloadRemovals == 1 && g_removedAt.download > g_removedAt.rootKey);
    Check("so does every profile's taskbar menu, which nothing then writes again",
          g_menusForgotten == list.count && g_removedAt.firstMenu > g_removedAt.rootKey);
    Check("the notice of a new version goes while the program still has its shortcut and its identity",
          g_removedAt.notice && g_removedAt.notice < g_removedAt.notifications && g_removedAt.notice < g_removedAt.shortcuts);
    Check("the manager's shortcut and the state folder stay until the uninstall ends: a line logged meanwhile would make it again",
          !g_removedAt.managerLink && Util_DirExists(g_uninstallStateDir));
    TestedInstall_FinishUninstall();
    Check("the end of the uninstall removes the manager's shortcut and its state folder",
          g_removedAt.managerLink && !Util_DirExists(g_uninstallStateDir));
    g_profileStartsWhileStopping = FALSE;
    g_profileStillRunning = FALSE;
    g_emptyFolderRemovals = 0;
    if (Prepared("write the settings copied to a profile never opened",
                 WriteCopiedSettings(list.items[0].dataDir, desktopSettings, ARRAYSIZE(desktopSettings), appSettings,
                                     ARRAYSIZE(appSettings))))
        Check("a closed kept profile that was never opened loses the settings copied to it, then its folder",
              TestedInstall_Uninstall(NULL, &list, removeData) && g_emptyFolderRemovals == 1 &&
              !Util_FileExists(desktopSettings) && !Util_FileExists(appSettings));
    g_emptyFolderRemovals = 0;
    if (Prepared("write the settings copied to a profile never opened, and a file of the user's",
                 WriteCopiedSettings(list.items[0].dataDir, desktopSettings, ARRAYSIZE(desktopSettings), appSettings,
                                     ARRAYSIZE(appSettings)) &&
                 JoinPath(list.items[0].dataDir, L"notes.txt", userFile, ARRAYSIZE(userFile)) && WriteFixtureFile(userFile, "mine")))
        Check("a kept profile never opened that holds anything else keeps all its files",
              TestedInstall_Uninstall(NULL, &list, removeData) && g_emptyFolderRemovals == 0 && Util_FileExists(desktopSettings) &&
              Util_FileExists(appSettings) && Util_FileExists(userFile));
    DeleteFileW(userFile);
    if (Prepared("write the files of a profile opened once",
                 WriteCopiedSettings(list.items[0].dataDir, desktopSettings, ARRAYSIZE(desktopSettings), appSettings,
                                     ARRAYSIZE(appSettings)) &&
                 JoinPath(list.items[0].dataDir, L"Local State", localState, ARRAYSIZE(localState)) &&
                 WriteFixtureFile(localState, "{}")))
        Check("a kept profile opened once keeps all its files",
              TestedInstall_Uninstall(NULL, &list, removeData) && g_emptyFolderRemovals == 0 && Util_FileExists(appSettings));
    DeleteFileW(localState);
    g_profileFolderIsLink = TRUE;
    g_emptyFolderRemovals = 0;
    if (Prepared("write the settings in the folder a kept profile's link leads to",
                 WriteCopiedSettings(list.items[0].dataDir, desktopSettings, ARRAYSIZE(desktopSettings), appSettings,
                                     ARRAYSIZE(appSettings))))
        Check("a kept profile folder that is a link is never removed, nor what it leads to",
              TestedInstall_Uninstall(NULL, &list, removeData) && g_emptyFolderRemovals == 0 &&
              Util_FileExists(desktopSettings) && Util_FileExists(appSettings));
    g_profileFolderIsLink = FALSE;
    list.items[0].running = TRUE;
    removeData[0] = TRUE;
    ResetInstallRecords();
    Check("an uninstall refuses to remove the data of a running profile, before stopping anything",
          !TestedInstall_Uninstall(NULL, &list, removeData) && g_installMessages == 1 && g_watcherStops == 0);
    removeData[0] = FALSE;
    g_waitingSessionChanges = 1;
    g_uninstallAnyway = FALSE;
    ResetInstallRecords();
    Check("session changes waiting for a running kept profile are not discarded without asking",
          !TestedInstall_Uninstall(NULL, &list, removeData) && g_uninstallQuestions == 1 && g_watcherStops == 0 &&
          g_handlerRemovals == 0);
    g_uninstallAnyway = TRUE;
    Check("the user may uninstall without them",
          TestedInstall_Uninstall(NULL, &list, removeData) && g_uninstallQuestions == 2 && g_handlerRemovals == 1);
    g_waitingSessionChanges = 0;
    g_uninstallAnyway = FALSE;
    g_profileStillRunning = TRUE;
    g_uninstallStateDir[0] = 0;
}

/* `verb "path"`, as the cleanup command removes a path. */
static BOOL CommandRemoves(const WCHAR *command, const WCHAR *verb, const WCHAR *path)
{
    WCHAR expected[MAX_PATH + 32];
    return SUCCEEDED(StringCchPrintfW(expected, ARRAYSIZE(expected), L"%s \"%s\"", verb, path)) && wcsstr(command, expected) != NULL;
}

/* The end of an uninstall by the installed copy, made for it; `aside` gets
 * where the exe went, for the cleanup to delete. */
static BOOL FinishUninstallOf(WCHAR *aside, size_t cch)
{
    WCHAR temp[MAX_PATH];
    BOOL made = (Util_DirExists(g_installDir) || CreateDirectoryW(g_installDir, NULL)) && WriteFixtureFile(g_installExe, NEW_IMAGE) &&
                GetTempPathW(ARRAYSIZE(temp), temp) && SUCCEEDED(StringCchPrintfW(aside, cch, L"%s" APP_EXE L".%lu.old", temp, GetCurrentProcessId()));
    if (!Prepared("make the installed copy of an uninstall", made)) return FALSE;
    ResetInstallRecords();
    TestedInstall_FinishUninstall();
    return TRUE;
}

/* What an uninstall run from the installed copy leaves to a hidden cmd once
 * it has exited. cmd expands a % even inside quotes: no such path is given. */
static void CheckCleanupAfterExit(void)
{
    WCHAR stateDir[MAX_PATH], aside[MAX_PATH], held[MAX_PATH];
    HANDLE icon;
    if (!Prepared("make a private state folder with an icon still shown",
                  JoinPath(g_root, L"cleanup-state", stateDir, ARRAYSIZE(stateDir)) && CreateDirectoryW(stateDir, NULL) &&
                  JoinPath(stateDir, L"held.ico", held, ARRAYSIZE(held)) && WriteFixtureFile(held, "icon")))
        return;
    StringCchCopyW(g_uninstallStateDir, ARRAYSIZE(g_uninstallStateDir), stateDir);
    g_installSource = g_installExe;
    icon = CreateFileW(held, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (FinishUninstallOf(aside, ARRAYSIZE(aside))) {
        Check("the end of an uninstall from the installed copy removes the install folder at once", !Util_DirExists(g_installDir) && Util_FileExists(aside));
        Check("it starts one hidden cleanup, which reads until this process exits", g_cleanupStarts == 1 && g_cleanupWaits &&
              (g_cleanupFlags & CREATE_NO_WINDOW) && wcsstr(g_cleanupCommand, L"\"set /p end= & ") != NULL);
        Check("the cleanup's cmd runs no AutoRun command and expands no !, whatever the registry says",
              wcsstr(g_cleanupCommand, L"cmd.exe\" /d /v:off /s /c \"") != NULL);
        Check("the cleanup removes the exe that ran, the state folder still in use and the update download",
              CommandRemoves(g_cleanupCommand, L"del /f /q", aside) && CommandRemoves(g_cleanupCommand, L"rd /s /q", stateDir) &&
              CommandRemoves(g_cleanupCommand, L"del /f /q", g_downloadFile));
        Check("what is installed again meanwhile is left", wcsstr(g_cleanupCommand, g_installDir) == NULL);
        Check("the cleanup leaves the job this process runs in", (g_cleanupFlags & CREATE_BREAKAWAY_FROM_JOB) != 0);
        DeleteFileW(aside);
    }
    if (icon != INVALID_HANDLE_VALUE) CloseHandle(icon);
    g_cleanupBreakawayRefused = TRUE;
    if (FinishUninstallOf(aside, ARRAYSIZE(aside)))
        Check("a job that keeps its children still gets the cleanup started, in the job",
              g_cleanupAttempts == 2 && g_cleanupStarts == 1 && g_cleanupFlags == CREATE_NO_WINDOW && DeleteFileW(aside));
    g_cleanupBreakawayRefused = FALSE;
    Check("a state folder already gone is left out of the cleanup", !Util_DirExists(stateDir) && wcsstr(g_cleanupCommand, stateDir) == NULL);
    if (Prepared("make a state folder whose path holds a %, still in use",
                 JoinPath(g_root, L"state%TEMP%", g_uninstallStateDir, ARRAYSIZE(g_uninstallStateDir)) && CreateDirectoryW(g_uninstallStateDir, NULL) &&
                 JoinPath(g_uninstallStateDir, L"held.ico", held, ARRAYSIZE(held)) && WriteFixtureFile(held, "icon"))) {
        icon = CreateFileW(held, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (FinishUninstallOf(aside, ARRAYSIZE(aside)))
            Check("a folder whose path holds a % is never given to cmd, the rest is",
                  g_cleanupStarts == 1 && wcsstr(g_cleanupCommand, L"%TEMP%") == NULL && CommandRemoves(g_cleanupCommand, L"del /f /q", aside) && DeleteFileW(aside));
        if (icon != INVALID_HANDLE_VALUE) CloseHandle(icon);
        DeleteFileW(held);
        RemoveDirectoryW(g_uninstallStateDir);
    }
    Prepared("the install folder is there for what follows", CreateDirectoryW(g_installDir, NULL) && WriteFixtureFile(g_installExe, ORIGINAL_IMAGE));
    g_installSource = g_installSourceFixture;
    g_uninstallStateDir[0] = 0;
}

/* -------------------------------------------------------------- taskbar.c */

#define FIRST_WATCHER_WINDOW  ((HWND)(INT_PTR)1)
#define SECOND_WATCHER_WINDOW ((HWND)(INT_PTR)2)
#define WATCHER_PROCESS_ID    777
#define WATCHER_THREAD_ID     888
#define WATCHER_WINDOW_CLASS  L"ClaudeDesktopProfilesManagerWatch"   /* taskbar.c's WATCH_CLASS */

static HANDLE g_watcherStopEvent, g_registrationMutex, g_stopReachedRegistration;
static HANDLE g_processStandIn;   /* signaled when the process it stands for has exited */
static BOOL g_noWatcherWindows, g_watcherHasTwoWindows, g_registrationLockFails, g_watcherWaitTimesOut;
static BOOL g_watcherBeingRegistered;   /* its stop events and window do not exist until its registration ends */
static BOOL g_stopEventLookedForDuringRegistration;
static WCHAR g_openedStopEvent[80];
static DWORD g_watcherOpenError;
static int g_watcherOpens;

#define WAIT_FIXTURE_FOLDER L"Claude-WaitFixture"
static WCHAR g_waitDataDir[MAX_PATH], g_waitStorageDir[MAX_PATH], g_watchedFolder[MAX_PATH];
static BOOL g_waitProfileGone, g_waitProfileIsStock, g_watchedSubtree, g_hookedWindowCreations;
static BOOL g_creationHookFails, g_folderRearmFails;
static HANDLE g_folderWatchArmed, g_creationHookSet;
static int g_folderWatches, g_folderRearms, g_folderWatchCloses, g_creationHooks, g_creationHookRemovals;
static DWORD g_watchedChanges, g_hookedProcess, g_hookFlags;

static HANDLE WINAPI FixtureOpenStopEvent(DWORD access, BOOL inherit, LPCWSTR name)
{
    HANDLE copy = NULL;
    (void)access; (void)inherit;
    StringCchCopyW(g_openedStopEvent, ARRAYSIZE(g_openedStopEvent), name);
    if (g_watcherBeingRegistered) g_stopEventLookedForDuringRegistration = TRUE;
    if (!g_watcherStopEvent || g_watcherBeingRegistered) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return NULL;
    }
    DuplicateHandle(GetCurrentProcess(), g_watcherStopEvent, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return copy;
}

static BOOL WINAPI FixtureEnumWatcherWindows(WNDENUMPROC callback, LPARAM parameter)
{
    if (g_noWatcherWindows || g_watcherBeingRegistered) return TRUE;
    if (!callback(FIRST_WATCHER_WINDOW, parameter)) return FALSE;
    return !g_watcherHasTwoWindows || callback(SECOND_WATCHER_WINDOW, parameter);
}

static BOOL IsWatcherWindowFixture(HWND window)
{
    return window == FIRST_WATCHER_WINDOW || window == SECOND_WATCHER_WINDOW;
}

static int WINAPI FixtureWindowClass(HWND window, LPWSTR out, int cch)
{
    if (!IsWatcherWindowFixture(window)) return GetClassNameW(window, out, cch);
    if (FAILED(StringCchCopyW(out, (size_t)cch, WATCHER_WINDOW_CLASS))) return 0;
    return (int)wcslen(out);
}

static DWORD WINAPI FixtureWindowProcess(HWND window, LPDWORD pid)
{
    if (!IsWatcherWindowFixture(window)) return GetWindowThreadProcessId(window, pid);
    if (pid) *pid = WATCHER_PROCESS_ID;
    return WATCHER_THREAD_ID;
}

static HANDLE WINAPI FixtureOpenProcess(DWORD access, BOOL inherit, DWORD pid)
{
    HANDLE copy = NULL;
    (void)access; (void)inherit; (void)pid;
    g_watcherOpens++;
    if (g_watcherOpenError || !g_processStandIn) {
        SetLastError(g_watcherOpenError ? g_watcherOpenError : ERROR_INVALID_PARAMETER);
        return NULL;
    }
    DuplicateHandle(GetCurrentProcess(), g_processStandIn, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return copy;
}

static DWORD WINAPI FixtureWaitForWatchers(DWORD count, const HANDLE *handles, BOOL all, DWORD milliseconds)
{
    if (g_watcherWaitTimesOut) return WAIT_TIMEOUT;
    return WaitForMultipleObjects(count, handles, all, milliseconds);
}

/* The registration lock is a private mutex, whatever its name. */
static HANDLE WINAPI FixtureRegistrationMutex(LPSECURITY_ATTRIBUTES security, BOOL owner, LPCWSTR name)
{
    HANDLE copy = NULL;
    (void)security; (void)owner; (void)name;
    if (g_registrationLockFails) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
    if (g_stopReachedRegistration) SetEvent(g_stopReachedRegistration);
    DuplicateHandle(GetCurrentProcess(), g_registrationMutex, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return copy;
}

/* No named event or mutex is ever opened or made: the program's are the
 * user's watchers'. */
static HANDLE WINAPI FixtureUnnamedEvent(LPSECURITY_ATTRIBUTES security, BOOL manualReset, BOOL initialState, LPCWSTR name)
{
    if (name) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
    return CreateEventW(security, manualReset, initialState, NULL);
}

static HANDLE WINAPI FixtureNoNamedMutex(DWORD access, BOOL inherit, LPCWSTR name)
{
    (void)access; (void)inherit; (void)name;
    SetLastError(ERROR_FILE_NOT_FOUND);
    return NULL;
}

/* Running is what claude.c finds: a Chrome_MessageWindow titled with the data folder. */
static void FixtureWaitProfiles(ProfileList *list, const ClaudePackage *package)
{
    (void)package;
    ZeroMemory(list, sizeof *list);
    if (g_waitProfileGone) return;
    list->count = 1;
    StringCchCopyW(list->items[0].folder, ARRAYSIZE(list->items[0].folder), g_waitProfileIsStock ? STOCK_FOLDER : WAIT_FIXTURE_FOLDER);
    StringCchCopyW(list->items[0].name, ARRAYSIZE(list->items[0].name), L"Wait fixture");
    StringCchCopyW(list->items[0].dataDir, ARRAYSIZE(list->items[0].dataDir), g_waitDataDir);
    StringCchCopyW(list->items[0].storageDir, ARRAYSIZE(list->items[0].storageDir), g_waitStorageDir);
    list->items[0].isStock = g_waitProfileIsStock;
    list->items[0].running = Claude_IsRunning(&list->items[0]);
}

static HANDLE WINAPI FixtureWatchFolder(LPCWSTR folder, BOOL subtree, DWORD changes)
{
    HANDLE change = FindFirstChangeNotificationW(folder, subtree, changes);
    g_folderWatches++;
    StringCchCopyW(g_watchedFolder, ARRAYSIZE(g_watchedFolder), folder);
    g_watchedSubtree = subtree;
    g_watchedChanges = changes;
    if (change != INVALID_HANDLE_VALUE && g_folderWatchArmed) SetEvent(g_folderWatchArmed);
    return change;
}

/* g_windowComesAfterChange: the profile's Claude shows its window a moment
 * after the folder changed, on the waiting thread, with no change after it. */
#define WINDOW_AFTER_CHANGE_MS 30   /* under taskbar.c's START_RECHECK_MS, checked below */
static BOOL g_windowComesAfterChange;
static UINT_PTR g_windowAfterChangeTimer;
static HWND g_windowShownAfterChange;

static void CALLBACK ShowWindowAfterChange(HWND window, UINT message, UINT_PTR timer, DWORD time)
{
    (void)window; (void)message; (void)time;
    KillTimer(NULL, timer);
    g_windowAfterChangeTimer = 0;
    g_windowShownAfterChange = CreateWindowExW(0, L"Chrome_MessageWindow", g_waitDataDir, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                               GetModuleHandleW(NULL), NULL);
}

static BOOL WINAPI FixtureRearmFolderWatch(HANDLE change)
{
    g_folderRearms++;
    if (g_folderRearmFails) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (g_windowComesAfterChange) {
        g_windowComesAfterChange = FALSE;
        g_windowAfterChangeTimer = SetTimer(NULL, 0, WINDOW_AFTER_CHANGE_MS, ShowWindowAfterChange);
    }
    return FindNextChangeNotification(change);
}

static BOOL WINAPI FixtureCloseFolderWatch(HANDLE change)
{
    g_folderWatchCloses++;
    return FindCloseChangeNotification(change);
}

/* No real hook is set: what is asked for is recorded. */
static HWINEVENTHOOK WINAPI FixtureSetCreationHook(DWORD firstEvent, DWORD lastEvent, HMODULE module, WINEVENTPROC callback,
                                                   DWORD process, DWORD thread, DWORD flags)
{
    (void)module; (void)callback; (void)thread;
    g_creationHooks++;
    g_hookedWindowCreations = firstEvent == EVENT_OBJECT_CREATE && lastEvent == EVENT_OBJECT_CREATE;
    g_hookedProcess = process;
    g_hookFlags = flags;
    if (g_creationHookFails) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
    if (g_creationHookSet) SetEvent(g_creationHookSet);
    return (HWINEVENTHOOK)(INT_PTR)(0x1000 + g_creationHooks);
}

static BOOL WINAPI FixtureRemoveCreationHook(HWINEVENTHOOK hook)
{
    (void)hook;
    g_creationHookRemovals++;
    return TRUE;
}

/* The watcher a start is handed to: a private window of this test, found by
 * the watcher's class and the profile's folder. */
static HWND g_handoverWatcher;

static HWND WINAPI FixtureFindWatcher(LPCWSTR className, LPCWSTR title)
{
    if (!g_handoverWatcher || !className || wcscmp(className, WATCHER_WINDOW_CLASS) != 0 || !title ||
        !Core_EqualsI(title, WAIT_FIXTURE_FOLDER))
        return NULL;
    return g_handoverWatcher;
}

/* The reopening after a Claude update: the package Claude ran, then the new
 * one, which the g_packageLooksBeforeUpdate first looks do not find yet. */
#define RAN_PACKAGE         L"Claude_1.0.0.0_x64__fixture"
#define UPDATED_PACKAGE     L"Claude_2.0.0.0_x64__fixture"
#define REOPENED_CLAUDE_PID 5432
static BOOL g_closedForUpdate, g_updatesGoOn;   /* g_updatesGoOn: an update ends after each look or start that came too early */
static HANDLE g_updateEnded;                    /* the event set each time Windows ends an update of Claude */
static int g_packageLooks, g_packageLooksBeforeUpdate, g_reopenLaunches, g_updateWatches;
static int g_startHolds, g_startReleases, g_launchesBeforeRelease;
static int g_reopensRefused;                    /* so many starts come before the update has ended */
static HRESULT g_reopenLaunchResult;

static HANDLE FixtureWatchUpdates(void)
{
    g_updateWatches++;
    return g_updateEnded;
}

static void FixtureHoldStarts(void)
{
    g_startHolds++;
}

static void FixtureReleaseStarts(void)
{
    g_startReleases++;
    g_launchesBeforeRelease = g_reopenLaunches;
}

static BOOL FixtureClosedForUpdate(const ClaudePackage *package, const Profile *profile)
{
    (void)package; (void)profile;
    return g_closedForUpdate;
}

static BOOL FixtureInstalledPackage(ClaudePackage *package)
{
    BOOL updated = g_packageLooks++ >= g_packageLooksBeforeUpdate;
    ZeroMemory(package, sizeof *package);
    package->found = TRUE;
    StringCchCopyW(package->fullName, ARRAYSIZE(package->fullName), updated ? UPDATED_PACKAGE : RAN_PACKAGE);
    StringCchCopyW(package->version, ARRAYSIZE(package->version), updated ? L"2.0.0.0" : L"1.0.0.0");
    if (!updated && g_updatesGoOn) SetEvent(g_updateEnded);
    return TRUE;
}

static HRESULT FixtureReopenLaunch(const ClaudePackage *package, const Profile *profile, const WCHAR *url, DWORD *pid, BOOL *identity)
{
    (void)package; (void)profile; (void)url;
    g_reopenLaunches++;
    if (g_reopensRefused && g_reopensRefused--) {
        if (g_updatesGoOn) SetEvent(g_updateEnded);
        return CLAUDE_BEING_UPDATED;
    }
    if (pid) *pid = REOPENED_CLAUDE_PID;
    if (identity) *identity = TRUE;
    return g_reopenLaunchResult;
}

/* The user's own snap groups are not read. */
static LSTATUS WINAPI FixtureNoSnapGroups(HKEY root, LPCWSTR path, DWORD options, REGSAM access, PHKEY key)
{
    (void)root; (void)path; (void)options; (void)access; (void)key;
    return ERROR_FILE_NOT_FOUND;
}

/* No watcher is ever started: the program installed here has the user's. */
static int g_watcherStarts;
static WCHAR g_watcherArguments[FOLDER_CCH + 32];

static BOOL FixtureRefuseWatcher(const WCHAR *exe, const WCHAR *args, DWORD *pid)
{
    g_watcherStarts++;
    StringCchCopyW(g_watcherArguments, ARRAYSIZE(g_watcherArguments), args);
    return FixtureRefuseSpawn(exe, args, pid);
}

/* Nothing of Explorer's is used: what it answers is this test's. */
typedef LONG (NTAPI *AnnouncementCallback)(ULONG64 state, ULONG number, void *type, void *context, const void *data, ULONG size);
typedef struct FixtureResolver FixtureResolver;
typedef struct FixtureResolverMethods {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FixtureResolver *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FixtureResolver *);
    ULONG (STDMETHODCALLTYPE *Release)(FixtureResolver *);
    void *others[5];
    HRESULT (STDMETHODCALLTYPE *GetBestShortcutForAppID)(FixtureResolver *, LPCWSTR, IShellItem **);
} FixtureResolverMethods;
struct FixtureResolver { const FixtureResolverMethods *methods; };

static HWND g_cacheTimerWindow;
static AnnouncementCallback g_announcement;   /* while the watcher listens */
static BOOL g_noAnnouncements;
static IShellItem *g_knownShortcut;
static int g_noticesBeforeRing;

/* The timer rings as soon as its window is found. */
static HWND WINAPI FixtureFindCacheTimer(HWND parent, HWND after, LPCWSTR className, LPCWSTR title)
{
    if (parent != HWND_MESSAGE || after || className || !title || wcscmp(title, L"AppResolver_NotifyWnd") != 0) return NULL;
    g_noticesBeforeRing = g_shortcutNoticeCount;
    return g_cacheTimerWindow;
}

static LONG NTAPI FixtureSubscribe(void **subscription, ULONG64 state, ULONG number, AnnouncementCallback callback, void *context,
                                   void *type, ULONG group, ULONG flags)
{
    (void)type; (void)group; (void)flags;
    g_announcement = callback;
    *subscription = &g_announcement;
    if (number == 0) callback(state, 1, NULL, context, NULL, 0);   /* the last one, at once */
    return 0;
}

static LONG NTAPI FixtureUnsubscribe(void *subscription)
{
    (void)subscription;
    g_announcement = NULL;
    return 0;
}

static FARPROC WINAPI FixtureNtdllFunction(HMODULE module, LPCSTR name)
{
    (void)module;
    if (g_noAnnouncements) return NULL;
    if (strcmp(name, "RtlSubscribeWnfStateChangeNotification") == 0) return (FARPROC)(void *)FixtureSubscribe;
    return strcmp(name, "RtlUnsubscribeWnfNotificationWaitForCompletion") == 0 ? (FARPROC)(void *)FixtureUnsubscribe : NULL;
}

static ULONG STDMETHODCALLTYPE FixtureResolverRelease(FixtureResolver *self)
{
    (void)self;
    return 1;
}

static HRESULT STDMETHODCALLTYPE FixtureKnownShortcut(FixtureResolver *self, LPCWSTR appId, IShellItem **item)
{
    (void)self; (void)appId;
    *item = g_knownShortcut;
    if (!g_knownShortcut) return E_FAIL;
    IShellItem_AddRef(g_knownShortcut);
    return S_OK;
}

static const FixtureResolverMethods kFixtureResolverMethods = { NULL, NULL, FixtureResolverRelease, { NULL }, FixtureKnownShortcut };
static FixtureResolver g_fixtureResolver = { &kFixtureResolverMethods };

/* The user's taskbar is not watched. */
static HRESULT STDAPICALLTYPE FixtureCreateObject(REFCLSID id, LPUNKNOWN outer, DWORD context, REFIID iid, LPVOID *out)
{
    static const CLSID kResolver = { 0x660b90c8, 0x73a9, 0x4b58, { 0x8c, 0xae, 0x35, 0x5b, 0x7f, 0x55, 0x34, 0x1b } };
    (void)outer; (void)context; (void)iid;
    *out = IsEqualCLSID(id, &kResolver) ? &g_fixtureResolver : NULL;
    return *out ? S_OK : REGDB_E_CLASSNOTREG;
}

#define OpenEventW FixtureOpenStopEvent
#define CreateEventW FixtureUnnamedEvent
#define FindWindowExW FixtureFindCacheTimer
#define GetProcAddress FixtureNtdllFunction
#define CoCreateInstance FixtureCreateObject
#define OpenMutexW FixtureNoNamedMutex
#define EnumWindows FixtureEnumWatcherWindows
#define GetClassNameW FixtureWindowClass
#define GetWindowThreadProcessId FixtureWindowProcess
#define OpenProcess FixtureOpenProcess
#define WaitForMultipleObjects FixtureWaitForWatchers
#define CreateMutexW FixtureRegistrationMutex
#define FindFirstChangeNotificationW FixtureWatchFolder
#define FindNextChangeNotification FixtureRearmFolderWatch
#define FindCloseChangeNotification FixtureCloseFolderWatch
#define SetWinEventHook FixtureSetCreationHook
#define UnhookWinEvent FixtureRemoveCreationHook
#define FindWindowW FixtureFindWatcher
#define RegOpenKeyExW FixtureNoSnapGroups
#define Profiles_Load FixtureWaitProfiles
#define Claude_ClosedForUpdate FixtureClosedForUpdate
#define Claude_FindPackage FixtureInstalledPackage
#define Claude_Launch FixtureReopenLaunch
#define ClaudeUpdate_Watch FixtureWatchUpdates
#define ClaudeUpdate_HoldStarts FixtureHoldStarts
#define ClaudeUpdate_ReleaseStarts FixtureReleaseStarts
#define Util_Log FixtureLog
#define Util_Spawn FixtureRefuseWatcher
#define Icons_Ensure FixtureNoIcon
#define Tray_Apply FixtureNoTrayChange
#define Tray_GiveBack FixtureNoTrayGiveBack
#define SHChangeNotify FixtureShortcutNotice
#define Shortcut_ListOurs FixtureProfileShortcuts
#define Shortcut_HasAppId FixtureShortcutHasAppId
#define Taskbar_IsWatched TestedTaskbar_IsWatched
#define Taskbar_Watch TestedTaskbar_Watch
#define Taskbar_WatchNow TestedTaskbar_WatchNow
#define Taskbar_WatchLost TestedTaskbar_WatchLost
#define Taskbar_Refresh TestedTaskbar_Refresh
#define Taskbar_StopWatchers TestedTaskbar_StopWatchers
#define Taskbar_WatchRun TestedTaskbar_WatchRun
/* The program's taskbar object defines these SDK constants once. */
#define __UIA_OtherConstants_MODULE_DEFINED__
#define __UIA_PatternIds_MODULE_DEFINED__
#define __UIA_EventIds_MODULE_DEFINED__
#define __UIA_PropertyIds_MODULE_DEFINED__
#define __UIA_TextAttributeIds_MODULE_DEFINED__
#define __UIA_ControlTypeIds_MODULE_DEFINED__
#define __UIA_AnnotationTypes_MODULE_DEFINED__
#define __UIA_StyleIds_MODULE_DEFINED__
#define __UIA_LandmarkTypeIds_MODULE_DEFINED__
#define __UIA_HeadingLevelIds_MODULE_DEFINED__
#define __UIA_ChangeIds_MODULE_DEFINED__
#define __UIA_MetadataIds_MODULE_DEFINED__
#include "../src/taskbar.c"
#undef OpenEventW
#undef CreateEventW
#undef FindWindowExW
#undef GetProcAddress
#undef CoCreateInstance
#undef OpenMutexW
#undef EnumWindows
#undef GetClassNameW
#undef GetWindowThreadProcessId
#undef OpenProcess
#undef WaitForMultipleObjects
#undef CreateMutexW
#undef FindFirstChangeNotificationW
#undef FindNextChangeNotification
#undef FindCloseChangeNotification
#undef SetWinEventHook
#undef UnhookWinEvent
#undef FindWindowW
#undef RegOpenKeyExW
#undef Profiles_Load
#undef Claude_ClosedForUpdate
#undef Claude_FindPackage
#undef Claude_Launch
#undef ClaudeUpdate_Watch
#undef ClaudeUpdate_HoldStarts
#undef ClaudeUpdate_ReleaseStarts
#undef Util_Log
#undef Util_Spawn
#undef Icons_Ensure
#undef Tray_Apply
#undef Tray_GiveBack
#undef SHChangeNotify
#undef Shortcut_ListOurs
#undef Shortcut_HasAppId
#undef Taskbar_IsWatched
#undef Taskbar_Watch
#undef Taskbar_WatchNow
#undef Taskbar_WatchLost
#undef Taskbar_Refresh
#undef Taskbar_StopWatchers
#undef Taskbar_WatchRun

#define BUSY_WATCHER_MS 200   /* how long a stopped watcher stays busy giving its windows back */
#define LAUNCHED_CLAUDE_PID  4321
#define LONG_WAIT_MS         20000   /* a wait each scenario must end long before */
#define QUICK_END_MS         3000
#define SHORT_WAIT_MS        300
#define STAND_IN_LIFETIME_MS 20000   /* a stand-in Claude's window or process lives at most this long; its scenario ends it */
#define STAND_IN_ARGUMENT    L"--stand-in"

static HANDLE g_busyWatcherRelease;
static volatile LONG g_busyWatcherSawStop, g_busyWatcherFinished, g_stopAssertedAtWatcherExit;
static BOOL g_concurrentStopResult;

/* A thread stands in for a watcher process: its handle is signaled when it
 * exits, as a process's is. Told to stop, it stays busy for a moment. */
static DWORD WINAPI BusyWatcher(void *context)
{
    HANDLE signals[2];
    (void)context;
    signals[0] = g_watcherStopEvent;
    signals[1] = g_busyWatcherRelease;
    if (WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, FIXTURE_WAIT_MS) == WAIT_OBJECT_0)
        InterlockedExchange(&g_busyWatcherSawStop, TRUE);
    WaitForSingleObject(g_busyWatcherRelease, BUSY_WATCHER_MS);
    InterlockedExchange(&g_stopAssertedAtWatcherExit, WaitForSingleObject(g_watcherStopEvent, 0) == WAIT_OBJECT_0);
    InterlockedExchange(&g_busyWatcherFinished, TRUE);
    return 0;
}

static BOOL StartBusyWatcher(void)
{
    g_watcherStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_busyWatcherRelease = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_busyWatcherSawStop = g_busyWatcherFinished = g_stopAssertedAtWatcherExit = FALSE;
    if (g_watcherStopEvent && g_busyWatcherRelease) g_processStandIn = CreateThread(NULL, 0, BusyWatcher, NULL, 0, NULL);
    return g_processStandIn != NULL;
}

static void EndBusyWatcher(void)
{
    if (g_busyWatcherRelease) SetEvent(g_busyWatcherRelease);
    if (g_processStandIn) {
        WaitForSingleObject(g_processStandIn, FIXTURE_WAIT_MS);
        CloseHandle(g_processStandIn);
    }
    if (g_watcherStopEvent) CloseHandle(g_watcherStopEvent);
    if (g_busyWatcherRelease) CloseHandle(g_busyWatcherRelease);
    g_processStandIn = g_watcherStopEvent = g_busyWatcherRelease = NULL;
}

static DWORD WINAPI ConcurrentStop(void *context)
{
    (void)context;
    g_concurrentStopResult = TestedTaskbar_StopWatchers(FALSE);
    return 0;
}

static BOOL StopSignalAsserted(void)
{
    return WaitForSingleObject(g_watcherStopEvent, 0) == WAIT_OBJECT_0;
}

/* A watcher registers its stop events and window under the lock: a stop that
 * comes meanwhile must find them once the registration is over. */
static void CheckStopDuringRegistration(void)
{
    HANDLE concurrentStop;
    if (!Prepared("start a watcher stand-in being registered", StartBusyWatcher())) {
        EndBusyWatcher();
        return;
    }
    g_stopReachedRegistration = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("create the private registration signal", g_stopReachedRegistration != NULL) &&
        Prepared("hold the private registration mutex", WaitForSingleObject(g_registrationMutex, FIXTURE_WAIT_MS) == WAIT_OBJECT_0)) {
        g_watcherBeingRegistered = TRUE;
        g_stopEventLookedForDuringRegistration = FALSE;
        concurrentStop = CreateThread(NULL, 0, ConcurrentStop, NULL, 0, NULL);
        if (Prepared("start a concurrent stop", concurrentStop != NULL)) {
            Check("a stop reaches the registration lock",
                  WaitForSingleObject(g_stopReachedRegistration, FIXTURE_WAIT_MS) == WAIT_OBJECT_0);
            /* A stop that did not wait would be over long before SHORT_WAIT_MS. */
            Check("a stop waits until the watcher's registration is complete, looking for nothing meanwhile",
                  WaitForSingleObject(concurrentStop, SHORT_WAIT_MS) == WAIT_TIMEOUT && !g_stopEventLookedForDuringRegistration);
            g_watcherBeingRegistered = FALSE;
            ReleaseMutex(g_registrationMutex);
            Check("a stop completes once the registration is",
                  WaitForSingleObject(concurrentStop, FIXTURE_WAIT_MS) == WAIT_OBJECT_0 && g_concurrentStopResult);
            Check("the watcher registered meanwhile receives the stop signal", g_busyWatcherSawStop);
            CloseHandle(concurrentStop);
        } else {
            g_watcherBeingRegistered = FALSE;
            ReleaseMutex(g_registrationMutex);
        }
    }
    if (g_stopReachedRegistration) CloseHandle(g_stopReachedRegistration);
    g_stopReachedRegistration = NULL;
    EndBusyWatcher();
}

/* The taskbar is told of the changed shortcuts. */
static void CheckShortcutNotices(void)
{
    WCHAR made[MAX_PATH], windows[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA file = { 0 };
    ShortcutPath one;
    DWORD count = 0;
    ShortcutPath *paths = ButtonShortcuts(&count);
    const ShortcutNotice *told = g_shortcutNotices;
    if (!Prepared("the profile's shortcuts a button can be made from", paths && count == 2)) return;
    StringCchCopyW(g_labelBefore, ARRAYSIZE(g_labelBefore), L"Fixture 7f3a old");
    StringCchCopyW(g_watch.label, ARRAYSIZE(g_watch.label), L"Fixture 7f3a new");
    g_shortcutNoticeCount = 0;
    NotifyShortcuts(paths, count);
    Check("a shortcut renamed with its profile is told from its old name", g_shortcutNoticeCount == 4 && told[0].event == SHCNE_RENAMEITEM &&
          wcsstr(told[0].before, NAMED_BEFORE) && wcsstr(told[0].now, NAMED_NOW));
    Check("one with a name of its own is told where it is", g_shortcutNoticeCount == 4 && told[1].event == SHCNE_RENAMEITEM &&
          wcsstr(told[1].before, NAMED_ALONE) && Core_PathEquals(told[1].before, told[1].now));
    Check("then each is told changed, the button holding any of them", g_shortcutNoticeCount == 4 && told[2].event == SHCNE_UPDATEITEM &&
          told[3].event == SHCNE_UPDATEITEM && wcsstr(told[2].before, NAMED_NOW) && wcsstr(told[3].before, NAMED_ALONE));
    StringCchCopyW(g_labelBefore, ARRAYSIZE(g_labelBefore), g_watch.label);
    g_shortcutNoticeCount = 0;
    NotifyShortcuts(paths, count);
    Check("after a new color, each is told where it is", g_shortcutNoticeCount == 4 && Core_PathEquals(told[0].before, told[0].now));
    HeapFree(GetProcessHeap(), 0, paths);

    /* Which button was made from a shortcut: this program's file stands for one. */
    if (Prepared("a file for a shortcut's time", Util_SelfExe(made, ARRAYSIZE(made)) && GetFileAttributesExW(made, GetFileExInfoStandard, &file))) {
        StringCchCopyW(one, ARRAYSIZE(one), made);
        GetSystemTimeAsFileTime(&g_buttonSince);
        Check("a button made after a shortcut is made from it", ButtonHasShortcut(&one, 1));
        g_buttonSince = file.ftCreationTime;
        Check("a button made before it has none", !ButtonHasShortcut(&one, 1) && !ButtonHasShortcut(NULL, 0));
        if (!Util_KnownFolder(&FOLDERID_ImplicitAppShortcuts, windows, ARRAYSIZE(windows))) {
            printf("  skip  Windows' own shortcut for a button: this user has none\n");
        } else {
            StringCchPrintfW(one, ARRAYSIZE(one), L"%s\\1f9e7654d6280ae9" NAMED_NOW, windows);
            Check("the one Windows made for the button is its own", ButtonHasShortcut(&one, 1));
        }
        ZeroMemory(&g_buttonSince, sizeof g_buttonSince);
    }
    ZeroMemory(&g_watch, sizeof g_watch);
    g_labelBefore[0] = 0;
}

static int g_cacheTimerRings;

static LRESULT CALLBACK CacheTimerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_TIMER && wParam == CACHE_TIMER) g_cacheTimerRings++;
    return DefWindowProcW(window, message, wParam, lParam);
}

static void PumpFixtureWindows(void)
{
    MSG message;
    while (PeekMessageW(&message, g_cacheTimerWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    while (PeekMessageW(&message, g_watchWindow, WM_WATCH_SHORTCUT, WM_WATCH_SHORTCUT, PM_REMOVE)) DispatchMessageW(&message);
}

static HWND MakeFixtureWindow(const WCHAR *className, WNDPROC procedure)
{
    WNDCLASSEXW windowClass;
    ZeroMemory(&windowClass, sizeof windowClass);
    windowClass.cbSize = sizeof windowClass;
    windowClass.lpfnWndProc = procedure;
    windowClass.hInstance = GetModuleHandleW(NULL);
    windowClass.lpszClassName = className;
    if (!RegisterClassExW(&windowClass)) return NULL;
    return CreateWindowExW(0, className, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, windowClass.hInstance, NULL);
}

static void AnswerWithShortcutAsItIs(const WCHAR *lnk)
{
    if (g_knownShortcut) IShellItem_Release(g_knownShortcut);
    if (FAILED(SHCreateItemFromParsingName(lnk, NULL, &IID_IShellItem, (void **)&g_knownShortcut))) g_knownShortcut = NULL;
}

/* A changed shortcut reaches the button once Explorer knows it as it is. */
static void CheckShortcutAnnouncement(void)
{
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ShortcutPath lnk;
    FILETIME later;
    HANDLE file = INVALID_HANDLE_VALUE;
    ULARGE_INTEGER ticks;
    g_watchWindow = MakeFixtureWindow(L"PlatformTestShortcutWatcher", WatchProc);
    g_cacheTimerWindow = MakeFixtureWindow(L"PlatformTestCacheTimer", CacheTimerProc);
    if (Prepared("private windows for the watcher and Explorer's timer", g_watchWindow && g_cacheTimerWindow) &&
        Prepared("a private file for a shortcut", JoinPath(g_root, L"Claude (Fixture).lnk", lnk, ARRAYSIZE(lnk)) &&
                 (file = CreateFileW(lnk, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)) != INVALID_HANDLE_VALUE)) {
        AnswerWithShortcutAsItIs(lnk);
        GetSystemTimeAsFileTime(&later);
        ticks.LowPart = later.dwLowDateTime;
        ticks.HighPart = later.dwHighDateTime;
        ticks.QuadPart += 4 * 10000000ULL;
        later.dwLowDateTime = ticks.LowPart;
        later.dwHighDateTime = ticks.HighPart;
        SetFileTime(file, NULL, NULL, &later);
        CloseHandle(file);

        g_shortcutNoticeCount = g_cacheTimerRings = g_noticesBeforeRing = 0;
        AwaitShortcut(&lnk, 1);
        Check("Explorer is told of a changed shortcut...",
              g_shortcutNoticeCount == 1 && g_shortcutNotices[0].event == SHCNE_UPDATEITEM && Core_PathEquals(g_shortcutNotices[0].before, lnk));
        PumpFixtureWindows();
        Check("...then the timer of its cache rings, once", g_cacheTimerRings == 1 && g_noticesBeforeRing == 1);
        Check("a cache from before the change is not taken: the button waits", g_awaitingShortcut && g_announcement && !g_retagging);
        AnswerWithShortcutAsItIs(lnk);
        if (g_announcement) g_announcement(CACHE_IN_USE, 2, NULL, NULL, NULL, 0);
        PumpFixtureWindows();
        Check("the button is updated once the cache in use has the shortcut as it is, and nothing is listened to any more",
              !g_awaitingShortcut && !g_announcement && g_retagging);
        g_retagging = FALSE;
        KillTimer(g_watchWindow, TIMER_RETAG);

        g_noAnnouncements = TRUE;
        AwaitShortcut(&lnk, 1);
        PumpFixtureWindows();
        Check("without announcements the button waits for its timer...", g_awaitingShortcut && !g_retagging);
        SendMessageW(g_watchWindow, WM_TIMER, TIMER_SHORTCUT, 0);
        Check("...which updates it", !g_awaitingShortcut && g_retagging);
        g_noAnnouncements = g_retagging = FALSE;
        KillTimer(g_watchWindow, TIMER_RETAG);

        DeleteFileW(lnk);
        AwaitShortcut(&lnk, 1);
        PumpFixtureWindows();
        Check("a shortcut that is gone is not taken for a known one", g_awaitingShortcut);
        StopAwaitingShortcut();
    }
    if (g_knownShortcut) IShellItem_Release(g_knownShortcut);
    g_knownShortcut = NULL;
    if (g_watchWindow) DestroyWindow(g_watchWindow);
    if (g_cacheTimerWindow) DestroyWindow(g_cacheTimerWindow);
    g_watchWindow = g_cacheTimerWindow = NULL;
    UnregisterClassW(L"PlatformTestShortcutWatcher", GetModuleHandleW(NULL));
    UnregisterClassW(L"PlatformTestCacheTimer", GetModuleHandleW(NULL));
    ZeroMemory(&g_watch, sizeof g_watch);
    g_shortcutNoticeCount = 0;
    if (SUCCEEDED(com)) CoUninitialize();
}

static void CheckWatcherStops(void)
{
    g_registrationMutex = CreateMutexW(NULL, FALSE, NULL);
    if (!Prepared("create the private registration mutex", g_registrationMutex != NULL)) return;
    Check("stopping watchers succeeds when no watcher ever ran", TestedTaskbar_StopWatchers(FALSE));

    if (Prepared("start a busy watcher stand-in", StartBusyWatcher())) {
        Check("a stop waits for a busy watcher to exit", TestedTaskbar_StopWatchers(FALSE) && g_busyWatcherFinished);
        Check("a busy watcher receives the stop signal", g_busyWatcherSawStop);
        Check("the stop signal is still asserted when the watcher exits, and reset after",
              g_stopAssertedAtWatcherExit && !StopSignalAsserted());
    }
    EndBusyWatcher();

    if (Prepared("start a watcher stand-in that does not exit in time", StartBusyWatcher())) {
        g_watcherWaitTimesOut = TRUE;
        Check("a watcher that does not exit in time fails the stop", !TestedTaskbar_StopWatchers(TRUE));
        Check("a stop that was not acknowledged is withdrawn", !StopSignalAsserted());
        g_watcherWaitTimesOut = FALSE;
    }
    EndBusyWatcher();

    if (Prepared("start a watcher stand-in whose process cannot be opened", StartBusyWatcher())) {
        g_watcherOpenError = ERROR_ACCESS_DENIED;
        Check("a watcher process that cannot be opened fails the stop", !TestedTaskbar_StopWatchers(FALSE));
        Check("the stop of a watcher that cannot be opened is withdrawn", !StopSignalAsserted());
        g_watcherOpenError = 0;
    }
    EndBusyWatcher();

    g_watcherStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("create a private stop event", g_watcherStopEvent != NULL)) {
        g_noWatcherWindows = TRUE;
        Check("a stop with no watcher window to wait for succeeds and is reset",
              TestedTaskbar_StopWatchers(FALSE) && !StopSignalAsserted());
        Check("a stop for an install asks the watchers to hand over", wcscmp(g_openedStopEvent, WATCH_HANDOVER_EVENT) == 0);
        g_noWatcherWindows = FALSE;
        g_watcherOpenError = ERROR_INVALID_PARAMETER;
        Check("a watcher that exits before its process is opened counts as stopped",
              TestedTaskbar_StopWatchers(FALSE) && !StopSignalAsserted());
        g_watcherOpenError = 0;
        g_registrationLockFails = TRUE;
        Check("a registration lock that cannot be taken fails the stop without asserting it",
              !TestedTaskbar_StopWatchers(FALSE) && !StopSignalAsserted());
        g_registrationLockFails = FALSE;
        g_noWatcherWindows = TRUE;
        Check("an uninstall's stop stays asserted, so that no watcher starts after it",
              TestedTaskbar_StopWatchers(TRUE) && StopSignalAsserted() && g_uninstalledQuit != NULL);
        Check("a stop for an uninstall asks the watchers to give the windows back", wcscmp(g_openedStopEvent, WATCH_QUIT_EVENT) == 0);
        g_noWatcherWindows = FALSE;
        if (g_uninstalledQuit) CloseHandle(g_uninstalledQuit);
        g_uninstalledQuit = NULL;
        CloseHandle(g_watcherStopEvent);
    }
    g_watcherStopEvent = NULL;

    if (Prepared("start a watcher stand-in with two windows", StartBusyWatcher())) {
        g_watcherHasTwoWindows = TRUE;
        g_watcherOpens = 0;
        SetEvent(g_busyWatcherRelease);
        Check("two windows of one watcher are one process to wait for", TestedTaskbar_StopWatchers(FALSE) && g_watcherOpens == 1);
        g_watcherHasTwoWindows = FALSE;
    }
    EndBusyWatcher();

    CheckStopDuringRegistration();
    CloseHandle(g_registrationMutex);
    g_registrationMutex = NULL;
}

/* C89's static assertion: the window must come before the wait looks again. */
typedef char WindowComesBeforeTheRecheck[WINDOW_AFTER_CHANGE_MS < START_RECHECK_MS ? 1 : -1];

typedef enum ClaudeStart {
    START_AFTER_FOLDER_CHANGE,   /* its lock file in the watched folder, its window, then more writes there */
    START_REPORTED_BY_HOOK,      /* its window, as the creation hook reports it */
    START_FOLDER_THEN_HOOK,      /* its lock file, then its window, which only a creation hook set after can report */
    START_LOCK_FILE_ONLY         /* its lock file; its window comes on the waiting thread (g_windowComesAfterChange) */
} ClaudeStart;

static HANDLE g_waitQuit, g_waitHandover, g_standInRelease;
static ClaudeStart g_claudeStart;
static WCHAR g_lockFile[MAX_PATH];

/* Stands in for a starting Claude of the fixture profile. Its window answers
 * the title requests of Claude_IsRunning until it is released. */
static DWORD WINAPI StartingClaude(void *context)
{
    HWND window;
    MSG message;
    ULONGLONG deadline;
    (void)context;
    if (g_claudeStart != START_REPORTED_BY_HOOK &&
        (WaitForSingleObject(g_folderWatchArmed, FIXTURE_WAIT_MS) != WAIT_OBJECT_0 || !WriteFixtureFile(g_lockFile, "")))
        return 1;
    if (g_claudeStart == START_LOCK_FILE_ONLY) return 0;
    if (g_claudeStart != START_AFTER_FOLDER_CHANGE && WaitForSingleObject(g_creationHookSet, FIXTURE_WAIT_MS) != WAIT_OBJECT_0)
        return 1;
    window = CreateWindowExW(0, L"Chrome_MessageWindow", g_waitDataDir, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                             GetModuleHandleW(NULL), NULL);
    if (!window) return 1;
    /* A starting Claude keeps writing in its folder after its window shows:
     * however late this thread runs, a change after the window comes. */
    if (g_claudeStart == START_AFTER_FOLDER_CHANGE) WriteFixtureFile(g_lockFile, "started");
    else MessageWindowCreated(NULL, EVENT_OBJECT_CREATE, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    deadline = GetTickCount64() + STAND_IN_LIFETIME_MS;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline ||
            MsgWaitForMultipleObjects(1, &g_standInRelease, FALSE, (DWORD)(deadline - now), QS_ALLINPUT) != WAIT_OBJECT_0 + 1)
            break;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    DestroyWindow(window);
    return 0;
}

static HANDLE StartClaudeStandIn(ClaudeStart start)
{
    g_claudeStart = start;
    ResetEvent(g_standInRelease);
    return CreateThread(NULL, 0, StartingClaude, NULL, 0, NULL);
}

/* Its window goes, and its lock file, so that the next start is a new change. */
static void EndClaudeStandIn(HANDLE standIn)
{
    SetEvent(g_standInRelease);
    WaitForSingleObject(standIn, FIXTURE_WAIT_MS);
    CloseHandle(standIn);
    DeleteFileW(g_lockFile);
}

static DWORD WINAPI SignalOnceFolderWatched(void *event)
{
    if (WaitForSingleObject(g_folderWatchArmed, FIXTURE_WAIT_MS) == WAIT_OBJECT_0) SetEvent((HANDLE)event);
    return 0;
}

static void ResetWaitRecords(void)
{
    g_folderWatches = g_folderRearms = g_folderWatchCloses = g_creationHooks = g_creationHookRemovals = 0;
    g_watchedFolder[0] = 0;
    g_hookedProcess = g_hookFlags = g_watchedChanges = 0;
    ResetEvent(g_folderWatchArmed);
    ResetEvent(g_creationHookSet);
}

static int WaitForFixtureProfile(DWORD pid, DWORD ms, ProfileList *list, BOOL *interrupted, ULONGLONG *elapsed)
{
    ULONGLONG start = GetTickCount64();
    int found = WaitForProfile(WAIT_FIXTURE_FOLDER, pid, list, g_waitQuit, g_waitHandover, ms, interrupted);
    *elapsed = GetTickCount64() - start;
    return found;
}

static void CheckWaitEndsAtOnce(void)
{
    ProfileList list;
    ULONGLONG elapsed;
    BOOL interrupted = TRUE;
    HANDLE exitedClaude, standIn;
    ResetWaitRecords();
    g_waitProfileGone = TRUE;
    Check("a profile that is gone ends the wait at once",
          WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed) == -1 && !interrupted && g_folderWatches == 0);
    g_waitProfileGone = FALSE;
    Check("a zero wait only looks", WaitForFixtureProfile(0, 0, &list, &interrupted, &elapsed) == -1 && !interrupted &&
                                    g_folderWatches == 0 && g_creationHooks == 0);
    g_watcherOpenError = ERROR_INVALID_PARAMETER;
    Check("a launched Claude already gone ends the wait, after a moment's look at the profile's folder",
          WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed) == -1 && !interrupted &&
          elapsed < QUICK_END_MS && g_creationHooks == 0 && g_folderWatches == 1);
    g_watcherOpenError = 0;

    exitedClaude = CreateEventW(NULL, TRUE, TRUE, NULL);
    if (!Prepared("make a stand-in for a Claude that has exited", exitedClaude != NULL)) return;
    g_processStandIn = exitedClaude;
    ResetWaitRecords();
    Check("a launched Claude that exits ends the wait",
          WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed) == -1 && !interrupted &&
          elapsed < QUICK_END_MS);
    Check("with a pid, only that process's window creations are watched, then the profile's folder once it has exited",
          g_creationHooks == 1 && g_hookedWindowCreations && g_hookedProcess == LAUNCHED_CLAUDE_PID &&
          (g_hookFlags & WINEVENT_SKIPOWNPROCESS) && g_folderWatches == 1);
    Check("the creation hook and the folder watch are removed when the wait ends", g_creationHookRemovals == 1 && g_folderWatchCloses == 1);
    ResetWaitRecords();
    standIn = StartClaudeStandIn(START_AFTER_FOLDER_CHANGE);
    if (Prepared("start a stand-in for the process a launched Claude hands over to", standIn != NULL)) {
        Check("a launched Claude that hands over to another process and exits: the profile is found with that one",
              WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed) == 0 && !interrupted &&
              list.items[0].running && elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    g_processStandIn = NULL;
    CloseHandle(exitedClaude);
}

static void CheckWaitForLaunchedClaude(void)
{
    ProfileList list;
    ULONGLONG elapsed;
    BOOL interrupted = TRUE;
    HANDLE runningClaude = CreateEventW(NULL, TRUE, FALSE, NULL), standIn;
    int found;
    if (!Prepared("make a stand-in for a running Claude process", runningClaude != NULL)) return;
    g_processStandIn = runningClaude;
    ResetWaitRecords();
    standIn = StartClaudeStandIn(START_REPORTED_BY_HOOK);
    if (Prepared("start a Claude stand-in reported by the hook", standIn != NULL)) {
        found = WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        Check("with a pid, the window that process creates ends the wait with the profile",
              found == 0 && list.items[0].running && !interrupted && elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    ResetWaitRecords();
    g_creationHookFails = TRUE;
    standIn = StartClaudeStandIn(START_AFTER_FOLDER_CHANGE);
    if (Prepared("start a Claude stand-in that writes its lock file first", standIn != NULL)) {
        found = WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        Check("a launched Claude whose window creations cannot be hooked is waited for through the profile's folder",
              found == 0 && !interrupted && g_creationHooks == 1 && g_creationHookRemovals == 0 && g_folderWatches == 1 &&
              elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    g_creationHookFails = FALSE;
    g_processStandIn = NULL;
    CloseHandle(runningClaude);
    ResetWaitRecords();
    g_watcherOpenError = ERROR_ACCESS_DENIED;
    standIn = StartClaudeStandIn(START_AFTER_FOLDER_CHANGE);
    if (Prepared("start a Claude stand-in that writes its lock file first", standIn != NULL)) {
        found = WaitForFixtureProfile(LAUNCHED_CLAUDE_PID, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        Check("a launched Claude that cannot be opened is waited for through the profile's folder",
              found == 0 && !interrupted && g_creationHooks == 0 && g_folderWatches == 1 && elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    g_watcherOpenError = 0;
}

static void CheckWaitForFolderChange(void)
{
    ProfileList list;
    ULONGLONG elapsed;
    BOOL interrupted = TRUE;
    HANDLE standIn;
    int found;
    ResetWaitRecords();
    standIn = StartClaudeStandIn(START_AFTER_FOLDER_CHANGE);
    if (!Prepared("start a Claude stand-in that writes its lock file first", standIn != NULL)) return;
    found = WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed);
    Check("without a pid, the profile's storage folder is watched with what it holds",
          g_folderWatches == 1 && Core_PathEquals(g_watchedFolder, g_waitStorageDir) && g_watchedSubtree &&
          g_watchedChanges == (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE) && g_creationHooks == 0);
    Check("a lock file, then a window titled with the data folder, end the wait with the profile",
          found == 0 && list.items[0].running && !interrupted && elapsed < QUICK_END_MS);
    Check("the folder is watched again after each change", g_folderRearms >= 1);
    Check("the folder watch is closed when the wait ends", g_folderWatchCloses == 1);
    ResetWaitRecords();
    found = WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed);
    Check("a profile already running is found without watching anything",
          found == 0 && !interrupted && g_folderWatches == 0 && g_creationHooks == 0);
    EndClaudeStandIn(standIn);

    ResetWaitRecords();
    g_windowComesAfterChange = TRUE;
    standIn = StartClaudeStandIn(START_LOCK_FILE_ONLY);
    if (Prepared("start a Claude stand-in that only writes its lock file", standIn != NULL)) {
        found = WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        Check("a window that shows a moment after the folder changed, with no change after it, is found by one more look",
              found == 0 && !interrupted && g_windowShownAfterChange != NULL && elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    g_windowComesAfterChange = FALSE;
    if (g_windowAfterChangeTimer) KillTimer(NULL, g_windowAfterChangeTimer);
    g_windowAfterChangeTimer = 0;
    if (g_windowShownAfterChange) DestroyWindow(g_windowShownAfterChange);
    g_windowShownAfterChange = NULL;

    ResetWaitRecords();
    g_folderRearmFails = TRUE;
    standIn = StartClaudeStandIn(START_FOLDER_THEN_HOOK);
    if (Prepared("start a Claude stand-in that writes its lock file, then is reported by the hook", standIn != NULL)) {
        found = WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        Check("a folder that can no longer be watched leaves the wait to every process's window creations",
              found == 0 && !interrupted && g_folderWatches == 1 && g_folderWatchCloses == 1 && g_creationHooks == 1 &&
              g_hookedProcess == 0 && g_creationHookRemovals == 1 && elapsed < QUICK_END_MS);
        EndClaudeStandIn(standIn);
    }
    g_folderRearmFails = FALSE;
}

static void CheckWaitStops(void)
{
    static const char *const kStopNames[] = { "quit", "handover" };
    HANDLE stops[2], signaller, unwaitableQuit;
    ProfileList list;
    ULONGLONG elapsed, start;
    BOOL interrupted;
    size_t i;
    int found;
    stops[0] = g_waitQuit;
    stops[1] = g_waitHandover;
    for (i = 0; i < ARRAYSIZE(stops); i++) {
        ResetWaitRecords();
        interrupted = FALSE;
        signaller = CreateThread(NULL, 0, SignalOnceFolderWatched, stops[i], 0, NULL);
        if (!Prepared("start a stop request", signaller != NULL)) return;
        found = WaitForFixtureProfile(0, LONG_WAIT_MS, &list, &interrupted, &elapsed);
        CheckFor("a stop request ends the wait at once, as interrupted", kStopNames[i],
                 found == -1 && interrupted && elapsed < QUICK_END_MS);
        WaitForSingleObject(signaller, FIXTURE_WAIT_MS);
        CloseHandle(signaller);
        ResetEvent(stops[i]);
    }

    /* A handle the wait has no right to wait on makes it fail. */
    if (Prepared("make a quit handle that cannot be waited on",
                 DuplicateHandle(GetCurrentProcess(), g_waitQuit, GetCurrentProcess(), &unwaitableQuit, EVENT_MODIFY_STATE, FALSE, 0))) {
        ResetWaitRecords();
        interrupted = FALSE;
        start = GetTickCount64();
        found = WaitForProfile(WAIT_FIXTURE_FOLDER, 0, &list, unwaitableQuit, g_waitHandover, LONG_WAIT_MS, &interrupted);
        Check("a wait that fails ends at once, as interrupted", found == -1 && interrupted && GetTickCount64() - start < QUICK_END_MS);
        CloseHandle(unwaitableQuit);
    }

    if (!Prepared("make a storage path that does not exist",
                  JoinPath(g_root, L"missing-storage", g_waitStorageDir, ARRAYSIZE(g_waitStorageDir))))
        return;
    ResetWaitRecords();
    interrupted = TRUE;
    found = WaitForFixtureProfile(0, SHORT_WAIT_MS, &list, &interrupted, &elapsed);
    Check("a profile folder that cannot be watched falls back to every process's window creations",
          g_creationHooks == 1 && g_hookedWindowCreations && g_hookedProcess == 0 && g_creationHookRemovals == 1);
    Check("without a folder to watch, the wait still lasts until its deadline",
          found == -1 && !interrupted && elapsed >= SHORT_WAIT_MS);
    StringCchCopyW(g_waitStorageDir, ARRAYSIZE(g_waitStorageDir), g_waitDataDir);
}

/* A titled Chrome_MessageWindow brings a look; only one titled with the
 * profile's data folder is its Claude. */
static void CheckStartedWindowTitle(void)
{
    WCHAR otherFolder[MAX_PATH];
    HWND window;
    ProfileList list;
    ULONGLONG elapsed;
    BOOL interrupted = TRUE;
    if (!Prepared("make another data folder path", JoinPath(g_root, L"Claude-Other", otherFolder, ARRAYSIZE(otherFolder))))
        return;
    window = CreateWindowExW(0, L"Chrome_MessageWindow", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    if (!Prepared("create a Chrome_MessageWindow", window != NULL)) return;
    ResetEvent(g_started);
    MessageWindowCreated(NULL, EVENT_OBJECT_CREATE, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Check("a window without a title is no Claude's: no look", WaitForSingleObject(g_started, 0) == WAIT_TIMEOUT);
    SetWindowTextW(window, otherFolder);
    MessageWindowCreated(NULL, EVENT_OBJECT_CREATE, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Check("the window of a Claude brings a look", WaitForSingleObject(g_started, 0) == WAIT_OBJECT_0);
    ResetWaitRecords();
    Check("the window of another profile's Claude does not end the wait",
          WaitForFixtureProfile(0, SHORT_WAIT_MS, &list, &interrupted, &elapsed) == -1 && !interrupted && elapsed >= SHORT_WAIT_MS);
    DestroyWindow(window);
}

/* The ID a window's taskbar button goes by, "" for none. */
static void ReadWindowId(HWND window, WCHAR *out, size_t cch)
{
    IPropertyStore *store = NULL;
    PROPVARIANT value;
    out[0] = 0;
    if (FAILED(SHGetPropertyStoreForWindow(window, &IID_IPropertyStore, (void **)&store))) return;
    PropVariantInit(&value);
    if (SUCCEEDED(IPropertyStore_GetValue(store, &PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR) StringCchCopyW(out, cch, value.pwszVal);
    PropVariantClear(&value);
    IPropertyStore_Release(store);
}

/* Which windows of the profile's Claude get its taskbar button. */
static void CheckWindowTags(void)
{
    static const struct { const char *name; const WCHAR *before; BOOL taken; } kWindows[] = {
        { "one of Claude's, without an ID", NULL, TRUE },
        { "one with Claude's own ID", L"Claude_fixture!Claude", TRUE },
        { "an artifact installed as an app, with its own ID", L"Anthropic.Claude.ArtifactApp.0123456789abcdef", FALSE },
    };
    WindowTag tag;
    WCHAR id[AUMID_CCH];
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    size_t i;
    ZeroMemory(&tag, sizeof tag);
    StringCchCopyW(tag.aumid, ARRAYSIZE(tag.aumid), L"PlatformTest.Profile");
    StringCchCopyW(tag.interimAumid, ARRAYSIZE(tag.interimAumid), L"PlatformTest.Profile" INTERIM_SUFFIX);
    StringCchCopyW(tag.claudeAumid, ARRAYSIZE(tag.claudeAumid), L"Claude_fixture!Claude");
    StringCchCopyW(tag.command, ARRAYSIZE(tag.command), L"fixture.exe");
    StringCchCopyW(tag.name, ARRAYSIZE(tag.name), L"Claude (Fixture)");
    StringCchCopyW(tag.icon, ARRAYSIZE(tag.icon), L"fixture.ico,0");
    for (i = 0; i < ARRAYSIZE(kWindows); i++) {
        IPropertyStore *store = NULL;
        HWND window = CreateWindowExW(0, L"STATIC", L"Platform test", WS_POPUP, 0, 0, 0, 0, NULL, NULL, GetModuleHandleW(NULL), NULL);
        if (!Prepared("create a private top-level window", window != NULL)) break;
        if (kWindows[i].before && SUCCEEDED(SHGetPropertyStoreForWindow(window, &IID_IPropertyStore, (void **)&store))) {
            SetValue(store, &PKEY_AppUserModel_ID, kWindows[i].before);
            IPropertyStore_Release(store);
        }
        TagWindow(window, &tag, TAG_IF_NEEDED);
        ReadWindowId(window, id, ARRAYSIZE(id));
        CheckFor(kWindows[i].taken ? "a window gets the profile's taskbar button" : "a window keeps its own taskbar button", kWindows[i].name,
                 wcscmp(id, kWindows[i].taken ? tag.aumid : kWindows[i].before) == 0);
        if (kWindows[i].taken) {
            TagWindow(window, &tag, TAG_REMOVE);
            ReadWindowId(window, id, ARRAYSIZE(id));
            CheckFor("the window goes back to Claude's button", kWindows[i].name, wcscmp(id, tag.claudeAumid) == 0);
        }
        DestroyWindow(window);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

static void ResetReopenRecords(int looksBeforeUpdate)
{
    g_closedForUpdate = TRUE;
    g_packageLooks = 0;
    g_packageLooksBeforeUpdate = looksBeforeUpdate;
    g_updatesGoOn = FALSE;
    g_reopenLaunches = g_reopensRefused = g_updateWatches = g_startHolds = g_startReleases = g_launchesBeforeRelease = 0;
    g_reopenLaunchResult = S_OK;
    ZeroMemory(&g_watchPkg, sizeof g_watchPkg);
    ResetEvent(g_reopened);
    ResetEvent(g_updateEnded);
    g_reopenedPid = 0;
}

static BOOL ReopenFixtureProfile(DWORD *pid)
{
    *pid = 0;
    return ReopenAfterUpdate(g_waitProfileIsStock ? STOCK_FOLDER : WAIT_FIXTURE_FOLDER, RAN_PACKAGE, g_updateEnded, g_waitQuit, g_waitHandover, pid);
}

/* After a Claude update the watcher opens the profile again once the new
 * package is installed, unless something else does it first. */
static void CheckReopenAfterUpdate(void)
{
    HANDLE liveClaude, standIn;
    ULONGLONG start;
    DWORD pid;
    ResetReopenRecords(0);
    g_closedForUpdate = FALSE;
    Check("a Claude that closed for no update has none waited for, and holds no start back",
          !WatchUpdate(WAIT_FIXTURE_FOLDER) && g_updateWatches == 0 && g_startReleases == g_startHolds);
    ResetReopenRecords(0);
    g_closedForUpdate = TRUE;
    Check("one that closed for an update has its end watched, and other starts held back at once",
          WatchUpdate(WAIT_FIXTURE_FOLDER) == g_updateEnded && g_updateWatches == 1 && g_startHolds == 1 && g_startReleases == 0);
    ResetReopenRecords(0);
    start = GetTickCount64();
    Check("the profile is opened again with the new package, at once when the update has already ended",
          ReopenFixtureProfile(&pid) && g_reopenLaunches == 1 && pid == REOPENED_CLAUDE_PID &&
          wcscmp(g_watchPkg.fullName, UPDATED_PACKAGE) == 0 && GetTickCount64() - start < QUICK_END_MS);
    ResetReopenRecords(1);
    g_updatesGoOn = TRUE;
    Check("else it is opened when the update ends, not tried before",
          ReopenFixtureProfile(&pid) && g_reopenLaunches == 1 && wcscmp(g_watchPkg.fullName, UPDATED_PACKAGE) == 0);
    Check("meanwhile, other profiles are held back, and released before this one opens",
          g_startHolds == 1 && g_startReleases == 1 && g_launchesBeforeRelease == 0);
    ResetReopenRecords(1000);
    g_updatesGoOn = TRUE;
    Check("an update that fails brings the profile back as it was",
          ReopenFixtureProfile(&pid) && g_reopenLaunches == 1 && wcscmp(g_watchPkg.fullName, RAN_PACKAGE) == 0);
    ResetReopenRecords(0);
    g_updatesGoOn = TRUE;
    g_reopensRefused = 1;
    Check("a new package listed before the update has ended is started again once it has",
          ReopenFixtureProfile(&pid) && g_reopenLaunches == 2 && pid == REOPENED_CLAUDE_PID);
    ResetReopenRecords(0);
    g_reopensRefused = 1000;
    SetEvent(g_waitQuit);
    Check("...unless the watcher is told to stop", !ReopenFixtureProfile(&pid) && g_reopenLaunches == 1);
    ResetEvent(g_waitQuit);
    ResetReopenRecords(0);
    g_reopenLaunchResult = E_ACCESSDENIED;
    Check("a profile that cannot be opened again ends the watcher", !ReopenFixtureProfile(&pid) && g_reopenLaunches == 1);
    ResetReopenRecords(1000);
    SetEvent(g_waitQuit);
    start = GetTickCount64();
    Check("a stop request during the update ends the wait at once, opening nothing and holding nothing back",
          !ReopenFixtureProfile(&pid) && g_reopenLaunches == 0 && g_startReleases == 1 && GetTickCount64() - start < QUICK_END_MS);
    ResetEvent(g_waitQuit);

    liveClaude = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("make a stand-in for the Claude the user just started", liveClaude != NULL)) {
        ResetReopenRecords(1000);
        g_processStandIn = liveClaude;
        g_reopenedPid = LAUNCHED_CLAUDE_PID;
        SetEvent(g_reopened);
        start = GetTickCount64();
        Check("a profile the user opens again during the update is left at once to that start",
              !ReopenFixtureProfile(&pid) && g_reopenLaunches == 0 && GetTickCount64() - start < QUICK_END_MS);
        g_processStandIn = NULL;
        CloseHandle(liveClaude);
    }
    ResetReopenRecords(1);
    g_updatesGoOn = TRUE;
    g_watcherOpenError = ERROR_INVALID_PARAMETER;
    g_reopenedPid = LAUNCHED_CLAUDE_PID;
    SetEvent(g_reopened);
    Check("a start of the profile that ended at once does not stop its reopening",
          ReopenFixtureProfile(&pid) && g_reopenLaunches == 1);
    g_watcherOpenError = 0;

    ResetReopenRecords(0);
    ResetWaitRecords();
    g_waitProfileIsStock = TRUE;
    standIn = StartClaudeStandIn(START_AFTER_FOLDER_CHANGE);
    if (Prepared("start a stand-in for the Claude Windows opens again", standIn != NULL)) {
        Check("the stock profile, which Windows opens again by itself, is waited for, not opened",
              ReopenFixtureProfile(&pid) && g_reopenLaunches == 0 && pid == 0);
        EndClaudeStandIn(standIn);
    }
    g_waitProfileIsStock = FALSE;
}

/* A start of a profile that already has a watcher goes to it: the watcher,
 * about to end, takes it under the registration lock. */
static void CheckStartHandover(void)
{
    WNDCLASSEXW watcherClass;
    HANDLE liveClaude;
    ATOM registered;
    DWORD pid = 0;
    ZeroMemory(&watcherClass, sizeof watcherClass);
    watcherClass.cbSize = sizeof watcherClass;
    watcherClass.lpfnWndProc = WatchProc;
    watcherClass.hInstance = GetModuleHandleW(NULL);
    watcherClass.lpszClassName = L"PlatformTestWatcher";
    registered = RegisterClassExW(&watcherClass);
    if (!Prepared("register a private class for a stand-in watcher's window", registered != 0)) return;
    g_watchWindow = CreateWindowExW(0, L"PlatformTestWatcher", WAIT_FIXTURE_FOLDER, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                    GetModuleHandleW(NULL), NULL);
    liveClaude = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("create the stand-in watcher's window", g_watchWindow != NULL) &&
        Prepared("make a stand-in for the Claude started for the profile", liveClaude != NULL)) {
        ResetEvent(g_reopened);
        g_reopenedPid = 0;
        g_handoverWatcher = g_watchWindow;
        g_processStandIn = liveClaude;
        SendMessageW(g_watchWindow, WM_CLOSE, 0, 0);
        Check("a close sent by another program leaves the watcher its window", IsWindow(g_watchWindow));
        Check("a start of a profile whose watcher has a window goes to that watcher",
              HandStartToWatcher(WAIT_FIXTURE_FOLDER, LAUNCHED_CLAUDE_PID));
        Check("the watcher, about to end, takes the start with the Claude started for it",
              TakeReopenedClaude(&pid) && pid == LAUNCHED_CLAUDE_PID);
        Check("a start handed over is taken once", !TakeReopenedClaude(&pid));
        g_processStandIn = NULL;
        Check("a start handed over is posted again", HandStartToWatcher(WAIT_FIXTURE_FOLDER, LAUNCHED_CLAUDE_PID));
        Check("a start whose Claude has already ended lets the watcher end",
              !TakeReopenedClaude(&pid));
        g_handoverWatcher = NULL;
        Check("with no watcher window, the start is not handed over: the new watcher watches the profile",
              !HandStartToWatcher(WAIT_FIXTURE_FOLDER, LAUNCHED_CLAUDE_PID));
    }
    if (g_watchWindow) DestroyWindow(g_watchWindow);
    if (liveClaude) CloseHandle(liveClaude);
    g_watchWindow = NULL;
    UnregisterClassW(L"PlatformTestWatcher", GetModuleHandleW(NULL));
}

static HANDLE g_lockHeldByStop, g_lockRelease;

/* A stop holds the registration lock while it waits for the watchers. */
static DWORD WINAPI StopHoldingRegistration(void *context)
{
    (void)context;
    if (WaitForSingleObject(g_registrationMutex, FIXTURE_WAIT_MS) != WAIT_OBJECT_0) return 1;
    SetEvent(g_waitHandover);
    SetEvent(g_lockHeldByStop);
    WaitForSingleObject(g_lockRelease, FIXTURE_WAIT_MS);
    ReleaseMutex(g_registrationMutex);
    return 0;
}

/* A watcher ends under the registration lock, unless a stop, which holds it,
 * asks it to end at once. */
static void CheckRegistrationToEnd(void)
{
    HANDLE lock, stop;
    ULONGLONG start;
    g_registrationMutex = CreateMutexW(NULL, FALSE, NULL);
    g_lockHeldByStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_lockRelease = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("create the private registration mutex and its signals", g_registrationMutex && g_lockHeldByStop && g_lockRelease)) {
        lock = LockRegistrationToEnd(g_waitQuit, g_waitHandover);
        Check("a watcher about to end takes the registration lock", lock != NULL);
        UnlockWatcherRegistration(lock);
        stop = CreateThread(NULL, 0, StopHoldingRegistration, NULL, 0, NULL);
        if (Prepared("start a stop that holds the registration lock",
                     stop != NULL && WaitForSingleObject(g_lockHeldByStop, FIXTURE_WAIT_MS) == WAIT_OBJECT_0)) {
            start = GetTickCount64();
            lock = LockRegistrationToEnd(g_waitQuit, g_waitHandover);
            Check("a watcher about to end while a stop holds the lock ends at once, without it",
                  lock == NULL && GetTickCount64() - start < QUICK_END_MS);
            UnlockWatcherRegistration(lock);
        }
        SetEvent(g_lockRelease);
        if (stop) {
            WaitForSingleObject(stop, FIXTURE_WAIT_MS);
            CloseHandle(stop);
        }
        ResetEvent(g_waitHandover);
        g_registrationLockFails = TRUE;
        Check("a registration lock that cannot be had ends the watcher without it",
              LockRegistrationToEnd(g_waitQuit, g_waitHandover) == NULL);
        g_registrationLockFails = FALSE;
    }
    if (g_lockHeldByStop) CloseHandle(g_lockHeldByStop);
    if (g_lockRelease) CloseHandle(g_lockRelease);
    if (g_registrationMutex) CloseHandle(g_registrationMutex);
    g_lockHeldByStop = g_lockRelease = g_registrationMutex = NULL;
}

/* The life of a watcher after its start: the wait for the profile's Claude,
 * its reopening after an update, a start handed to it, its end. */
/* What Chromium programs do as they start and end, without a pause: their
 * message windows come and go in front of the profile's. */
static DWORD WINAPI WindowsComeAndGo(void *stop)
{
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        HWND window = CreateWindowExW(0, L"Chrome_MessageWindow", L"C:\\Another program", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                      GetModuleHandleW(NULL), NULL);
        if (window) DestroyWindow(window);
    }
    return 0;
}

static void CheckRunningAmongOthers(void)
{
    enum { CHURN_MS = 500, FEW_LOOKS = 100 };
    static ProfileList list;
    Profile *profile = &list.items[0];
    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL), others;
    HWND window = CreateWindowExW(0, L"Chrome_MessageWindow", g_waitDataDir, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                  GetModuleHandleW(NULL), NULL);
    ULONGLONG end;
    int looks = 0, missed = 0;
    if (!Prepared("open the window of a running Claude", stop && window)) return;
    ZeroMemory(&list, sizeof list);
    list.count = 1;
    StringCchCopyW(profile->dataDir, ARRAYSIZE(profile->dataDir), g_waitDataDir);
    others = CreateThread(NULL, 0, WindowsComeAndGo, stop, 0, NULL);
    for (end = GetTickCount64() + CHURN_MS; GetTickCount64() < end; looks++) {
        Claude_UpdateRunning(&list);
        if (!profile->running || !Claude_IsRunning(profile)) missed++;
    }
    SetEvent(stop);
    if (others) WaitForSingleObject(others, FIXTURE_WAIT_MS);
    Check("a profile that runs is found while the windows of other programs come and go", others && looks > FEW_LOOKS && !missed);
    DestroyWindow(window);
    Claude_UpdateRunning(&list);
    Check("once its window is gone, it does not run", !profile->running && !Claude_IsRunning(profile));
    if (others) CloseHandle(others);
    CloseHandle(stop);
}

/* A process of Claude's, or of another program's: a copy of this test, which
 * waits to be ended (wmain). */
static HANDLE StartStandInProcess(const WCHAR *exe, const WCHAR *arguments)
{
    WCHAR line[4 * MAX_PATH];
    STARTUPINFOW startup = { sizeof startup };
    PROCESS_INFORMATION process = { 0 };
    if (FAILED(StringCchPrintfW(line, ARRAYSIZE(line), L"\"%s\" %s", exe, arguments)) ||
        !CreateProcessW(exe, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &startup, &process))
        return NULL;
    CloseHandle(process.hThread);
    return process.hProcess;
}

static void CheckStartsAgain(void)
{
    static const struct { const char *what; const WCHAR *folder, *arguments; BOOL again; } kProcesses[] = {
        { "the process Claude leaves behind to start itself again", L"app", L"--type=relauncher " STAND_IN_ARGUMENT L" --- x \"--user-data-dir=%s\"", TRUE },
        { "the Claude it has started", L"app", L"\"--user-data-dir=%s\" " STAND_IN_ARGUMENT, TRUE },
        { "a process that ends with the Claude it was for", L"app", L"--type=renderer " STAND_IN_ARGUMENT L" \"--user-data-dir=%s\"", FALSE },
        { "Claude Code, whose exe has the same name", L"cli", L"\"--user-data-dir=%s\" " STAND_IN_ARGUMENT, FALSE },
    };
    WCHAR self[MAX_PATH], folder[MAX_PATH], exe[MAX_PATH], arguments[2 * MAX_PATH];
    Profile profile;
    size_t i;
    ZeroMemory(&profile, sizeof profile);
    StringCchCopyW(profile.dataDir, ARRAYSIZE(profile.dataDir), g_waitDataDir);
    Check("a Claude that has just closed for good does not start again", !Claude_StartsAgain(&profile));
    for (i = 0; i < ARRAYSIZE(kProcesses); i++) {
        HANDLE process = NULL;
        if (JoinPath(g_root, kProcesses[i].folder, folder, ARRAYSIZE(folder)) && (CreateDirectoryW(folder, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) &&
            JoinPath(folder, L"Claude.exe", exe, ARRAYSIZE(exe)) && GetModuleFileNameW(NULL, self, ARRAYSIZE(self)) && CopyFileW(self, exe, FALSE) &&
            SUCCEEDED(StringCchPrintfW(arguments, ARRAYSIZE(arguments), kProcesses[i].arguments, g_waitDataDir)))
            process = StartStandInProcess(exe, arguments);
        if (!Prepared("start a stand-in for one of Claude's processes", process != NULL)) return;
        CheckFor(kProcesses[i].again ? "tells that the profile starts again" : "does not tell that the profile starts again", kProcesses[i].what,
                 Claude_StartsAgain(&profile) == kProcesses[i].again);
        TerminateProcess(process, 0);
        WaitForSingleObject(process, FIXTURE_WAIT_MS);
        CloseHandle(process);
        DeleteFileW(exe);
    }
}

static void CheckLostWatchers(void)
{
    static ProfileList list;
    static const WCHAR *const kFolders[] = { STOCK_FOLDER, L"Claude-Open", L"Claude-Closed" };
    int i;
    ZeroMemory(&list, sizeof list);
    for (i = 0; i < (int)ARRAYSIZE(kFolders); i++) {
        Profile *profile = &list.items[list.count++];
        StringCchCopyW(profile->folder, ARRAYSIZE(profile->folder), kFolders[i]);
        profile->isStock = i == 0;
        profile->running = i != 2;
        profile->pid = profile->running ? (DWORD)(500 + i) : 0;
    }
    g_watcherStarts = 0;
    g_watcherArguments[0] = 0;
    TestedTaskbar_WatchLost(&list);
    Check("a profile that runs without its watcher gets one; a closed one and Main, which its own icon opens without, do not",
          g_watcherStarts == 1 && wcscmp(g_watcherArguments, L"--watch \"Claude-Open\" 501") == 0);
}

static void CheckWatcherLife(void)
{
    WNDCLASSEXW messageWindowClass;
    ATOM registered;
    if (!Prepared("make the private profile folder",
                  JoinPath(g_root, WAIT_FIXTURE_FOLDER, g_waitDataDir, ARRAYSIZE(g_waitDataDir)) &&
                  SUCCEEDED(StringCchCopyW(g_waitStorageDir, ARRAYSIZE(g_waitStorageDir), g_waitDataDir)) &&
                  JoinPath(g_waitStorageDir, L"lockfile", g_lockFile, ARRAYSIZE(g_lockFile)) && CreateDirectoryW(g_waitDataDir, NULL)))
        return;
    ZeroMemory(&messageWindowClass, sizeof messageWindowClass);
    messageWindowClass.cbSize = sizeof messageWindowClass;
    messageWindowClass.lpfnWndProc = DefWindowProcW;
    messageWindowClass.hInstance = GetModuleHandleW(NULL);
    messageWindowClass.lpszClassName = L"Chrome_MessageWindow";
    registered = RegisterClassExW(&messageWindowClass);
    g_waitQuit = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_waitHandover = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_started = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_updateEnded = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_reopened = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_folderWatchArmed = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_creationHookSet = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_standInRelease = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Prepared("register a private Chrome_MessageWindow class", registered != 0) &&
        Prepared("create the private wait events", g_waitQuit && g_waitHandover && g_started && g_updateEnded && g_reopened &&
                                                   g_folderWatchArmed && g_creationHookSet && g_standInRelease)) {
        CheckRunningAmongOthers();
        CheckStartsAgain();
        CheckLostWatchers();
        CheckWaitEndsAtOnce();
        CheckWaitForLaunchedClaude();
        CheckWaitForFolderChange();
        CheckWaitStops();
        CheckStartedWindowTitle();
        CheckWindowTags();
        CheckReopenAfterUpdate();
        CheckStartHandover();
        CheckRegistrationToEnd();
    }
    if (g_waitQuit) CloseHandle(g_waitQuit);
    if (g_waitHandover) CloseHandle(g_waitHandover);
    if (g_started) CloseHandle(g_started);
    if (g_updateEnded) CloseHandle(g_updateEnded);
    if (g_reopened) CloseHandle(g_reopened);
    if (g_folderWatchArmed) CloseHandle(g_folderWatchArmed);
    if (g_creationHookSet) CloseHandle(g_creationHookSet);
    if (g_standInRelease) CloseHandle(g_standInRelease);
    g_waitQuit = g_waitHandover = g_started = g_updateEnded = g_reopened = NULL;
    g_folderWatchArmed = g_creationHookSet = g_standInRelease = NULL;
    if (registered) UnregisterClassW(L"Chrome_MessageWindow", GetModuleHandleW(NULL));
}

/* ------------------------------------------------------------------ gui.c */

static int g_downloadStarts, g_downloadDeletions, g_captionChanges, g_guiWarnings, g_guiQuestions, g_guiNotices, g_pagesOpened;
static int g_startupCalls, g_uninstallDialogs;
static UpdateResult g_downloadStartResult = UPDATE_STARTED;
static DWORD g_downloadStartError;
static int g_guiAnswer = IDNO;
static BOOL g_uninstallDialogCancelled, g_startupEnabled, g_startupFails;
static WCHAR g_footer[2048], g_openedPage[256];

static UpdateResult FixtureStartDownload(DWORD *error)
{
    g_downloadStarts++;
    *error = g_downloadStartError;
    return g_downloadStartResult;
}

static void FixtureDeleteDownload(void)
{
    g_downloadDeletions++;
}

static BOOL FixtureNoNewerRelease(WCHAR *version, size_t cch)
{
    (void)version; (void)cch;
    return FALSE;
}

static HRESULT FixtureStartupSetting(const ClaudePackage *package, const Profile *profile, BOOL enabled)
{
    (void)package; (void)profile;
    g_startupCalls++;
    g_startupEnabled = enabled;
    return g_startupFails ? E_ACCESSDENIED : S_OK;
}

static int g_guiStarts, g_guiErrors;
static BOOL FixtureGuiStart(const Profile *profile, const WCHAR *session) { (void)profile; (void)session; g_guiStarts++; return TRUE; }

static int FixtureGuiMessage(HWND owner, UINT flags, const WCHAR *format, ...)
{
    (void)owner; (void)format;
    if ((flags & MB_TYPEMASK) == MB_YESNO) g_guiQuestions++;
    else if ((flags & MB_ICONMASK) == MB_ICONWARNING) g_guiWarnings++;
    else if ((flags & MB_ICONMASK) == MB_ICONINFORMATION) g_guiNotices++;
    else g_guiErrors++;
    return g_guiAnswer;
}

static BOOL FixtureOpenPage(const WCHAR *url)
{
    g_pagesOpened++;
    return SUCCEEDED(StringCchCopyW(g_openedPage, ARRAYSIZE(g_openedPage), url));
}

static UINT WINAPI FixtureCaption(HWND window, int id, LPWSTR text, int cch)
{
    (void)window; (void)id;
    if (cch > 0) text[0] = 0;
    return 0;
}

static BOOL WINAPI FixtureSetCaption(HWND window, int id, LPCWSTR text)
{
    (void)window;
    g_captionChanges++;
    if (id == IDC_ABOUT) StringCchCopyW(g_footer, ARRAYSIZE(g_footer), text);
    return TRUE;
}

static BOOL FixtureGuiPackage(ClaudePackage *package) { ZeroMemory(package, sizeof *package); return FALSE; }
static void FixtureGuiRunning(ProfileList *profiles) { (void)profiles; }
static void FixtureGuiSetProfiles(const ProfileList *profiles) { (void)profiles; }
static void FixtureGuiReady(BOOL allowChanges) { (void)allowChanges; }
static void FixtureGuiReload(void) { }
static void FixtureNoMenuRenewal(const WCHAR *folder) { (void)folder; }
static void FixtureNoMenus(void) { }
static UserChoiceState FixtureGuiChoice(void) { return USERCHOICE_OURS; }

static void FixtureGuiProfiles(ProfileList *profiles, const ClaudePackage *package)
{
    (void)package;
    ZeroMemory(profiles, sizeof *profiles);
}

static BOOL FixtureGuiUninstall(HWND owner, const ProfileList *profiles, const BOOL *removeData)
{
    (void)owner; (void)profiles; (void)removeData;
    return FALSE;
}

static INT_PTR FixtureUninstallDialog(HWND owner, int id, DLGPROC procedure, LPARAM parameter)
{
    (void)owner; (void)id; (void)procedure; (void)parameter;
    g_uninstallDialogs++;
    return g_uninstallDialogCancelled ? IDCANCEL : IDOK;
}

#define Update_Run FixtureStartDownload
#define Update_RemoveDownload FixtureDeleteDownload
#define Update_Available FixtureNoNewerRelease
#define Update_MarkTold FixtureNoNewerRelease
#define Update_Check FixtureNoReleaseCheck
#define Update_Download FixtureNoDownload
#define Shortcut_SetStartup FixtureStartupSetting
#define Shortcut_CreateForProfile FixtureRefuseShortcut
#define Shortcut_AddToStartMenu FixtureRefuseStartMenuEntry
#define Shortcut_RemoveFromStartMenu FixtureRefuseStartMenuRemoval
#define Shortcut_Refresh FixtureNoShortcutRefresh
#define TaskbarPin_Pin FixtureRefusePin
#define TaskbarPin_Refresh FixtureNoPinRefresh
#define TaskbarPin_RepairOurs FixtureNoPinRepair
#define Taskbar_Refresh FixtureNoWatcherRefresh
#define Taskbar_WatchLost FixtureNoLostWatcher
#define Icons_Ensure FixtureNoIcon
#define Icons_DeleteStale FixtureKeepIcons
#define Recent_Renew FixtureNoMenuRenewal
#define SessionsView_KeepRecent FixtureNoMenus
#define Profiles_Create FixtureRefuseProfileCreation
#define Profiles_Update FixtureRefuseProfileChange
#define Profiles_SetDefault FixtureRefuseDefaultProfile
#define Settings_Copy FixtureNoSettingsCopy
#define Settings_ApplyWaiting FixtureNoWaitingSettings
#define Profiles_Delete FixtureRefuseProfileRemoval
#define Handler_Register FixtureRefuseHandler
#define Handler_AskUser FixtureRefuseLinkChooser
#define Localize_SetLanguage FixtureRefuseLanguage
#define Install_ApplyLanguage FixtureNoLanguageApplied
#define Launcher_Open FixtureRefuseLaunch
#define Launcher_Start FixtureGuiStart
#define Install_IsInstalledCopy FixtureNotTheInstalledCopy
#define Install_Run FixtureRefuseInstall
#define Install_Repair FixtureNoRepair
#define Install_FinishUninstall FixtureNoUninstallEnd
#define ShellExecuteW FixtureRefuseShellOpen
#define CreateEventW FixtureUnnamedEvent
#define CreateMutexW FixtureNoNamedMutexCreation
#define Ui_Message FixtureGuiMessage
#define Ui_Dialog FixtureUninstallDialog
#define Util_OpenUrl FixtureOpenPage
#define Util_Log FixtureLog
#define GetDlgItemTextW FixtureCaption
#define SetDlgItemTextW FixtureSetCaption
#define Claude_FindPackage FixtureGuiPackage
#define Claude_UpdateRunning FixtureGuiRunning
#define Profiles_Load FixtureGuiProfiles
#define SessionsView_SetProfiles FixtureGuiSetProfiles
#define SessionsView_Ready FixtureGuiReady
#define SessionsView_Reload FixtureGuiReload
#define Handler_UserChoice FixtureGuiChoice
#define Install_Uninstall FixtureGuiUninstall
#define Gui_Run TestedGui_Run
#define Gui_ShowSessions TestedGui_ShowSessions
#define Gui_TitleProfileColumns TestedGui_TitleProfileColumns
#define Gui_LayoutProfileColumns TestedGui_LayoutProfileColumns
#define Gui_MainWindowGeometry TestedGui_MainWindowGeometry
#include "../src/gui.c"
#undef Update_Run
#undef Update_RemoveDownload
#undef Update_Available
#undef Update_MarkTold
#undef Update_Check
#undef Update_Download
#undef Shortcut_SetStartup
#undef Shortcut_CreateForProfile
#undef Shortcut_AddToStartMenu
#undef Shortcut_RemoveFromStartMenu
#undef Shortcut_Refresh
#undef TaskbarPin_Pin
#undef TaskbarPin_Refresh
#undef TaskbarPin_RepairOurs
#undef Taskbar_Refresh
#undef Taskbar_WatchLost
#undef Icons_Ensure
#undef Icons_DeleteStale
#undef Recent_Renew
#undef SessionsView_KeepRecent
#undef Profiles_Create
#undef Profiles_Update
#undef Profiles_SetDefault
#undef Settings_Copy
#undef Settings_ApplyWaiting
#undef Profiles_Delete
#undef Handler_Register
#undef Handler_AskUser
#undef Localize_SetLanguage
#undef Install_ApplyLanguage
#undef Launcher_Open
#undef Launcher_Start
#undef Install_IsInstalledCopy
#undef Install_Run
#undef Install_Repair
#undef Install_FinishUninstall
#undef ShellExecuteW
#undef CreateEventW
#undef CreateMutexW
#undef Ui_Message
#undef Ui_Dialog
#undef Util_OpenUrl
#undef Util_Log
#undef GetDlgItemTextW
#undef SetDlgItemTextW
#undef Claude_FindPackage
#undef Claude_UpdateRunning
#undef Profiles_Load
#undef SessionsView_SetProfiles
#undef SessionsView_Ready
#undef SessionsView_Reload
#undef Handler_UserChoice
#undef Install_Uninstall
#undef Gui_Run
#undef Gui_ShowSessions
#undef Gui_TitleProfileColumns
#undef Gui_LayoutProfileColumns
#undef Gui_MainWindowGeometry

static void ResetManagerRecords(void)
{
    ZeroMemory(&g_manager, sizeof g_manager);
    g_downloadStarts = g_downloadDeletions = g_captionChanges = g_guiWarnings = g_guiQuestions = g_guiNotices = g_pagesOpened = 0;
    g_uninstallDialogs = g_guiStarts = g_guiErrors = 0;
    g_footer[0] = g_openedPage[0] = 0;
}

/* Opening a profile while Windows installs an update of Claude: another
 * process of the program waits for its end, the window says nothing. */
static void CheckOpenDuringUpdate(void)
{
    Profile profile;
    ZeroMemory(&profile, sizeof profile);
    ResetManagerRecords();
    g_manager.pkg.found = TRUE;
    g_refusal = CLAUDE_BEING_UPDATED;
    OpenProfile(&profile);
    Check("a profile opened during an update of Claude opens after it", g_guiStarts == 1 && g_guiErrors == 0);
    g_refusal = E_ACCESSDENIED;
    OpenProfile(&profile);
    Check("a profile that cannot be opened shows an error", g_guiStarts == 1 && g_guiErrors == 1);
}

static void CheckLateDownloads(void)
{
    static const char *const kQuietStates[] = { "uninstall in progress", "uninstalled", "closing" };
    size_t state;
    for (state = 0; state < ARRAYSIZE(kQuietStates); state++) {
        ResetManagerRecords();
        g_manager.uninstallInProgress = state == 0;
        g_manager.uninstalled = state == 1;
        g_manager.closing = state == 2;
        g_manager.updating = g_manager.installing = TRUE;
        Downloaded(UPDATE_READY, ERROR_SUCCESS);
        CheckFor("a late download is not started", kQuietStates[state], g_downloadStarts == 0);
        CheckFor("a late download is deleted without touching the window", kQuietStates[state],
                 g_downloadDeletions == 1 && g_captionChanges == 0);
        CheckFor("a late download clears the update state", kQuietStates[state], !g_manager.updating && !g_manager.installing);
    }
    ResetManagerRecords();
    g_manager.updating = TRUE;
    Downloaded(UPDATE_READY, ERROR_SUCCESS);
    Check("a ready download is started and shows that it installs", g_downloadStarts == 1 && g_manager.installing && g_manager.updating);
    ResetManagerRecords();
    g_manager.updating = TRUE;
    DoUninstall();
    Check("an uninstall asked while an update downloads or installs is refused with a note, the update going on",
          g_uninstallDialogs == 0 && g_guiNotices == 1 && g_manager.updating && !g_manager.uninstallInProgress);
    for (state = 0; state < 2; state++) {
        ResetManagerRecords();
        g_uninstallDialogCancelled = state == 0;
        DoUninstall();
        CheckFor("the window and its version footer come back after the uninstall dialog", state == 0 ? "cancelled" : "failed",
                 g_uninstallDialogs == 1 && !g_manager.uninstallInProgress && !g_manager.uninstalled &&
                 wcsstr(g_footer, APP_VERSION_WSTR) != NULL && wcsstr(g_footer, L"Freenitial") != NULL);
    }
}

typedef struct DownloadOutcome {
    UpdateResult result;
    const char  *name;
    BOOL         offersPage;   /* a question: the releases page can help */
} DownloadOutcome;

static void CheckDownloadOutcomes(void)
{
    static const DownloadOutcome outcomes[] = {
        { UPDATE_NOT_DOWNLOADED, "not downloaded", TRUE },
        { UPDATE_NOT_SIGNED, "not signed", FALSE },
        { UPDATE_NOT_VERIFIED, "signature not verified", FALSE },
        { UPDATE_WRONG_VERSION, "wrong version", FALSE },
        { UPDATE_NOT_STARTED, "not started", TRUE },
    };
    static const int answers[] = { IDNO, IDYES };
    char which[96];
    size_t i, a;
    BOOL pageExpected;
    for (i = 0; i < ARRAYSIZE(outcomes); i++) {
        for (a = 0; a < ARRAYSIZE(answers); a++) {
            ResetManagerRecords();
            g_manager.updating = TRUE;
            g_guiAnswer = answers[a];
            StringCchPrintfA(which, ARRAYSIZE(which), "%s, answered %s", outcomes[i].name, answers[a] == IDYES ? "yes" : "no");
            Downloaded(outcomes[i].result, ERROR_ACCESS_DENIED);
            CheckFor("a failed update is explained once, asking about the page only when it can help", which,
                     g_downloadStarts == 0 && (outcomes[i].offersPage ? g_guiQuestions == 1 && g_guiWarnings == 0
                                                                : g_guiWarnings == 1 && g_guiQuestions == 0));
            pageExpected = outcomes[i].offersPage && answers[a] == IDYES;
            CheckFor("the releases page opens only when asked for", which,
                     g_pagesOpened == (pageExpected ? 1 : 0) && (!pageExpected || wcscmp(g_openedPage, APP_RELEASES_URL) == 0));
            CheckFor("a failed update clears the update state", which, !g_manager.updating && !g_manager.installing);
        }
    }
    g_guiAnswer = IDNO;
    ResetManagerRecords();
    g_manager.updating = TRUE;
    g_downloadStartResult = UPDATE_NOT_STARTED;
    g_downloadStartError = ERROR_ACCESS_DENIED;
    Downloaded(UPDATE_READY, ERROR_SUCCESS);
    Check("a ready download that Windows cannot start asks about the page",
          g_downloadStarts == 1 && g_guiQuestions == 1 && !g_manager.updating && !g_manager.installing);
    g_downloadStartResult = UPDATE_STARTED;
    g_downloadStartError = ERROR_SUCCESS;
}

static void CheckStartupResults(void)
{
    Profile profile;
    ZeroMemory(&profile, sizeof profile);
    ResetManagerRecords();
    StringCchCopyW(profile.name, ARRAYSIZE(profile.name), L"Private startup fixture");
    g_startupCalls = 0;
    SetProfileStartup(&profile, TRUE);
    Check("a sign-in setting that is saved shows no warning", g_startupCalls == 1 && g_startupEnabled && g_guiWarnings == 0);
    g_startupFails = TRUE;
    SetProfileStartup(&profile, FALSE);
    Check("a sign-in setting that cannot be saved shows a warning", g_startupCalls == 2 && !g_startupEnabled && g_guiWarnings == 1);
    g_startupFails = FALSE;
}

/* --------------------------------------------------------------- router.c */

#define RUNNING_CLAUDE_PID  2468
#define ROUTE_PROFILE_COUNT 3
#define ROUTE_SESSION_ID    L"local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f"
#define ROUTE_SESSION_LINK  L"claude://claude.ai/epitaxy/" ROUTE_SESSION_ID
#define ROUTE_MAGIC_LINK    L"claude://claude.ai/magic-link#fixture:mail"
#define ROUTE_SELF_EXE      L"C:\\private-fixture\\" APP_EXE   /* never started: the manager start is recorded */
#define SIGN_IN_CODE        L"fixture-sign-in-code"

/* The profiles a link can go to, by index: whether each runs, when it last
 * started a sign-in (minutes ago, 0: never) and whether Claude starts for it. */
static const WCHAR *const kRouteFolders[ROUTE_PROFILE_COUNT] = { L"Claude-A", L"Claude-B", L"Claude-C" };
static int g_routeProfileCount, g_routeDefaultProfile, g_routeTopmostProfile;
static BOOL g_routeProfileRunning[ROUTE_PROFILE_COUNT], g_routeLaunchSucceeds[ROUTE_PROFILE_COUNT];
static ULONGLONG g_routeSignInMinutesAgo[ROUTE_PROFILE_COUNT];
static BOOL g_routeSignedOut[ROUTE_PROFILE_COUNT], g_routeHasSession[ROUTE_PROFILE_COUNT];
static int g_routeUpdatingLaunches;     /* so many starts fail while Windows installs an update */
static DWORD g_routeWaited;
static ULONGLONG g_routeClock;
static int g_routeUpdatesEnd;           /* so many waits see an update of Claude end */
static BOOL g_routeUpdatesUnknown;      /* Windows cannot tell when an update ends */
static BOOL g_routeStartsHeld, g_routeHeldForGood;   /* a watcher holds starts back, until the first wait for it or for good */
static BOOL g_routeNoneMeanwhile;                    /* no Claude is installed until then */
static HANDLE g_routeHeld;
static int g_routeWaits, g_routeUpdateWatches;
static BOOL g_routeClaudeMissing, g_routeProfileWatched;
static int g_routeAnswer = IDNO;

static int g_routeLaunches, g_routeLaunchesOf[ROUTE_PROFILE_COUNT], g_routeWatches, g_routeWatchQueries, g_routePendingApplied, g_routeSettingsApplied;
static int g_routeMessages, g_routePagesOpened, g_routeManagerStarts;
static UINT g_routeMessageFlags;
static DWORD g_routeWatchedPid;
static WCHAR g_routeLaunchedUrl[URL_CCH], g_routeMessageText[1024], g_routeOpenedPage[256], g_routeLog[4096];
static WCHAR g_routeManagerExe[MAX_PATH], g_routeManagerArguments[128];

static int RouteProfileIndex(const WCHAR *folder)
{
    int i;
    for (i = 0; i < ROUTE_PROFILE_COUNT; i++)
        if (Core_EqualsI(folder, kRouteFolders[i])) return i;
    return -1;
}

static void FixtureRouteProfiles(ProfileList *profiles, const ClaudePackage *package)
{
    int i;
    (void)package;
    ZeroMemory(profiles, sizeof *profiles);
    for (i = 0; i < g_routeProfileCount; i++) {
        Profile *profile = &profiles->items[profiles->count++];
        StringCchCopyW(profile->folder, ARRAYSIZE(profile->folder), kRouteFolders[i]);
        StringCchCopyW(profile->name, ARRAYSIZE(profile->name), kRouteFolders[i] + wcslen(PROFILE_PREFIX));
        profile->running = g_routeProfileRunning[i];
        profile->pid = g_routeProfileRunning[i] ? RUNNING_CLAUDE_PID : 0;
    }
    if (g_routeProfileCount > 0)
        StringCchCopyW(profiles->defaultFolder, ARRAYSIZE(profiles->defaultFolder), kRouteFolders[g_routeDefaultProfile]);
}

static BOOL FixtureRoutePackage(ClaudePackage *package)
{
    ZeroMemory(package, sizeof *package);
    package->found = !g_routeClaudeMissing;
    return package->found;
}

/* The window used last, among those the router still counts as running. */
static int FixtureRouteTopmost(const ProfileList *profiles)
{
    (void)profiles;
    return g_routeTopmostProfile >= 0 && profiles->items[g_routeTopmostProfile].running ? g_routeTopmostProfile : -1;
}

static BOOL FixtureRouteSignedOut(const Profile *profile)
{
    int i = RouteProfileIndex(profile->folder);
    return i >= 0 && g_routeSignedOut[i];
}

static BOOL FixtureRouteHasSession(const Profile *profile, const WCHAR *localId)
{
    int i = RouteProfileIndex(profile->folder);
    return i >= 0 && g_routeHasSession[i] && wcscmp(localId, ROUTE_SESSION_ID) == 0;
}

static ULONGLONG FixtureRouteClock(void)
{
    return g_routeClock;
}

#define ROUTE_UPDATE_ENDED ((HANDLE)(INT_PTR)0x55)

static HANDLE FixtureRouteWatchUpdates(void)
{
    if (g_routeUpdatesUnknown) return NULL;
    g_routeUpdateWatches++;
    return ROUTE_UPDATE_ENDED;
}

static void FixtureRouteStopWatchingUpdates(void)
{
    g_routeUpdateWatches--;
}

static HANDLE FixtureRouteHeldUntil(void)
{
    return g_routeHeld = g_routeStartsHeld ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
}

static DWORD WINAPI FixtureRouteWait(HANDLE event, DWORD ms)
{
    if (event != ROUTE_UPDATE_ENDED && event != g_routeHeld) return WAIT_FAILED;
    g_routeWaits++;
    if (event == ROUTE_UPDATE_ENDED ? g_routeWaits <= g_routeUpdatesEnd : !g_routeHeldForGood) {
        g_routeStartsHeld = FALSE;
        if (g_routeNoneMeanwhile) g_routeClaudeMissing = g_routeNoneMeanwhile = FALSE;
        return WAIT_OBJECT_0;
    }
    g_routeWaited += ms;
    g_routeClock += ms;
    return WAIT_TIMEOUT;
}

static BOOL FixtureRouteSignIn(const ClaudePackage *package, const Profile *profile, ULONGLONG *ticks)
{
    int i = RouteProfileIndex(profile->folder);
    (void)package;
    *ticks = i >= 0 && g_routeSignInMinutesAgo[i] ? Util_LocalNowTicks() - g_routeSignInMinutesAgo[i] * 60 * TICKS_PER_SECOND : 0;
    return *ticks != 0;
}

static int FixtureRoutePending(HWND owner, const Profile *profile)
{
    (void)owner;
    (void)profile;
    g_routePendingApplied++;
    return 0;
}

static void FixtureRouteSettings(const Profile *profile)
{
    (void)profile;
    g_routeSettingsApplied++;
}

static HRESULT FixtureRouteLaunch(const ClaudePackage *package, const Profile *profile, const WCHAR *url, DWORD *pid,
                                  BOOL *identity)
{
    int i = RouteProfileIndex(profile->folder);
    (void)package; (void)identity;
    g_routeLaunches++;
    if (i >= 0) g_routeLaunchesOf[i]++;
    StringCchCopyW(g_routeLaunchedUrl, ARRAYSIZE(g_routeLaunchedUrl), url ? url : L"");
    if (pid) *pid = LAUNCHED_CLAUDE_PID;
    if (g_routeUpdatingLaunches && g_routeUpdatingLaunches--) return CLAUDE_BEING_UPDATED;
    return i >= 0 && g_routeLaunchSucceeds[i] ? S_OK : E_ACCESSDENIED;
}

static void FixtureRouteWatch(const Profile *profile)
{
    g_routeWatches++;
    g_routeWatchedPid = profile->pid;
}

static BOOL FixtureRouteWatched(const Profile *profile)
{
    (void)profile;
    g_routeWatchQueries++;
    return g_routeProfileWatched;
}

/* Whether the profile runs now, whatever the caller's copy of it says. */
static void FixtureRouteRunningNow(Profile *profile)
{
    int i = RouteProfileIndex(profile->folder);
    profile->running = i >= 0 && g_routeProfileRunning[i];
    profile->pid = profile->running ? RUNNING_CLAUDE_PID : 0;
}

static int FixtureRouteMessage(HWND owner, UINT flags, const WCHAR *format, ...)
{
    va_list arguments;
    (void)owner;
    g_routeMessages++;
    g_routeMessageFlags = flags;
    va_start(arguments, format);
    StringCchVPrintfW(g_routeMessageText, ARRAYSIZE(g_routeMessageText), format, arguments);
    va_end(arguments);
    return g_routeAnswer;
}

/* The router's log, kept to check what it says and what it never says. */
static void FixtureRouteLog(const WCHAR *format, ...)
{
    va_list arguments;
    size_t used = wcslen(g_routeLog);
    va_start(arguments, format);
    StringCchVPrintfW(g_routeLog + used, ARRAYSIZE(g_routeLog) - used, format, arguments);
    va_end(arguments);
    StringCchCatW(g_routeLog, ARRAYSIZE(g_routeLog), L"\n");
}

static BOOL FixtureRouteOpenPage(const WCHAR *url)
{
    g_routePagesOpened++;
    return SUCCEEDED(StringCchCopyW(g_routeOpenedPage, ARRAYSIZE(g_routeOpenedPage), url));
}

static BOOL FixtureRouteSelfExe(WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchCopyW(out, cch, ROUTE_SELF_EXE));
}

static BOOL FixtureRouteSpawn(const WCHAR *exe, const WCHAR *args, DWORD *pid)
{
    if (pid) *pid = 0;
    g_routeManagerStarts++;
    StringCchCopyW(g_routeManagerExe, ARRAYSIZE(g_routeManagerExe), exe);
    StringCchCopyW(g_routeManagerArguments, ARRAYSIZE(g_routeManagerArguments), args);
    return TRUE;
}

#define Profiles_Load FixtureRouteProfiles
#define Claude_FindPackage FixtureRoutePackage
#define Claude_TopmostProfile FixtureRouteTopmost
#define Claude_LastSignInStart FixtureRouteSignIn
#define Claude_IsSignedOut FixtureRouteSignedOut
#define SessionStore_HasSession FixtureRouteHasSession
#define GetTickCount64 FixtureRouteClock
#define WaitForSingleObject FixtureRouteWait
#define Claude_RefreshRunning FixtureRouteRunningNow
#define Claude_Launch FixtureRouteLaunch
#define ClaudeUpdate_Watch FixtureRouteWatchUpdates
#define ClaudeUpdate_StopWatching FixtureRouteStopWatchingUpdates
#define ClaudeUpdate_HeldUntil FixtureRouteHeldUntil
#define SessionEdit_ApplyPending FixtureRoutePending
#define Settings_ApplyWaiting FixtureRouteSettings
#define Taskbar_Watch FixtureRouteWatch
#define Taskbar_IsWatched FixtureRouteWatched
#define Ui_Message FixtureRouteMessage
#define Util_OpenUrl FixtureRouteOpenPage
#define Util_SelfExe FixtureRouteSelfExe
#define Util_Spawn FixtureRouteSpawn
#define Util_Log FixtureRouteLog
#define Router_Run TestedRouter_Run
#define Launcher_Run TestedLauncher_Run
#define Launcher_Open TestedLauncher_Open
#define Launcher_Start TestedLauncher_Start
#define Launcher_OpenManager TestedLauncher_OpenManager
#include "../src/router.c"
#undef Profiles_Load
#undef Claude_FindPackage
#undef Claude_TopmostProfile
#undef Claude_LastSignInStart
#undef Claude_IsSignedOut
#undef SessionStore_HasSession
#undef GetTickCount64
#undef WaitForSingleObject
#undef Claude_RefreshRunning
#undef Claude_Launch
#undef ClaudeUpdate_Watch
#undef ClaudeUpdate_StopWatching
#undef ClaudeUpdate_HeldUntil
#undef SessionEdit_ApplyPending
#undef Settings_ApplyWaiting
#undef Taskbar_Watch
#undef Taskbar_IsWatched
#undef Ui_Message
#undef Util_OpenUrl
#undef Util_SelfExe
#undef Util_Spawn
#undef Util_Log
#undef Router_Run
#undef Launcher_Run
#undef Launcher_Open
#undef Launcher_OpenManager
#undef Launcher_Start

static void ResetRouteRecords(void)
{
    g_routeLaunches = g_routeWatches = g_routeWatchQueries = g_routePendingApplied = g_routeSettingsApplied = g_routeMessages = 0;
    g_routePagesOpened = g_routeManagerStarts = 0;
    g_routeWaited = 0;
    g_routeWaits = 0;
    ZeroMemory(g_routeLaunchesOf, sizeof g_routeLaunchesOf);
    g_routeMessageFlags = 0;
    g_routeWatchedPid = 0;
    g_routeLaunchedUrl[0] = g_routeMessageText[0] = g_routeOpenedPage[0] = g_routeLog[0] = 0;
    g_routeManagerExe[0] = g_routeManagerArguments[0] = 0;
}

/* `count` profiles, none running, the first the default, Claude installed and
 * starting for none of them. */
static void ResetRoute(int count)
{
    g_routeProfileCount = count;
    g_routeDefaultProfile = 0;
    g_routeTopmostProfile = -1;
    ZeroMemory(g_routeProfileRunning, sizeof g_routeProfileRunning);
    ZeroMemory(g_routeLaunchSucceeds, sizeof g_routeLaunchSucceeds);
    ZeroMemory(g_routeSignInMinutesAgo, sizeof g_routeSignInMinutesAgo);
    ZeroMemory(g_routeSignedOut, sizeof g_routeSignedOut);
    ZeroMemory(g_routeHasSession, sizeof g_routeHasSession);
    g_routeUpdatingLaunches = g_routeUpdatesEnd = 0;
    g_routeClaudeMissing = g_routeProfileWatched = g_routeUpdatesUnknown = g_routeStartsHeld = g_routeHeldForGood = g_routeNoneMeanwhile = FALSE;
    g_routeAnswer = IDNO;
    ResetRouteRecords();
}

static void CheckLauncherWatchers(void)
{
    ClaudePackage package;
    Profile profile;
    DWORD pid = 0;
    BOOL identity = FALSE;
    HRESULT result;
    ZeroMemory(&package, sizeof package);
    package.found = TRUE;
    ZeroMemory(&profile, sizeof profile);
    StringCchCopyW(profile.folder, ARRAYSIZE(profile.folder), kRouteFolders[0]);
    profile.running = TRUE;
    profile.pid = RUNNING_CLAUDE_PID;
    ResetRoute(1);
    g_routeProfileRunning[0] = TRUE;
    g_routeLaunchSucceeds[0] = TRUE;
    g_routeProfileWatched = TRUE;
    result = TestedLauncher_Open(&package, &profile, L"claude://resume?session=fixture", &pid, &identity);
    Check("a link for a running profile that has a watcher starts no second watcher",
          SUCCEEDED(result) && g_routeLaunches == 1 && g_routeWatches == 0 && pid == LAUNCHED_CLAUDE_PID);
    Check("a running profile is given no queued session changes nor settings", g_routePendingApplied == 0 && g_routeSettingsApplied == 0);
    g_routeProfileWatched = FALSE;
    profile.pid = RUNNING_CLAUDE_PID + 1;   /* a Claude of the profile that ended since its caller looked */
    ResetRouteRecords();
    result = TestedLauncher_Open(&package, &profile, L"claude://resume?session=fixture", &pid, &identity);
    Check("a running profile without a watcher gets one for the Claude running now",
          SUCCEEDED(result) && g_routeWatches == 1 && g_routeWatchedPid == RUNNING_CLAUDE_PID);
    profile.running = FALSE;
    profile.pid = 0;
    ResetRouteRecords();
    TestedLauncher_Open(&package, &profile, NULL, &pid, &identity);
    Check("a profile started since its caller looked is given no queued session changes", g_routePendingApplied == 0);
    g_routeProfileRunning[0] = FALSE;
    g_routeProfileWatched = TRUE;
    ResetRouteRecords();
    result = TestedLauncher_Open(&package, &profile, NULL, &pid, &identity);
    Check("a profile about to start first gets its queued session changes and settings", g_routePendingApplied == 1 && g_routeSettingsApplied == 1);
    Check("a profile just started is watched for the Claude launched for it, whatever watcher was registered",
          SUCCEEDED(result) && g_routeWatches == 1 && g_routeWatchedPid == LAUNCHED_CLAUDE_PID && g_routeWatchQueries == 0);
    profile.running = TRUE;   /* as its caller last saw it: its Claude was quit since, its watcher still ending */
    profile.pid = RUNNING_CLAUDE_PID;
    ResetRouteRecords();
    result = TestedLauncher_Open(&package, &profile, NULL, &pid, &identity);
    Check("a profile quit since its caller looked starts with its queued session changes and a watcher for the Claude launched",
          SUCCEEDED(result) && g_routePendingApplied == 1 && g_routeWatches == 1 && g_routeWatchedPid == LAUNCHED_CLAUDE_PID);
    profile.running = FALSE;
    profile.pid = 0;
    g_routeLaunchSucceeds[0] = FALSE;
    ResetRouteRecords();
    Check("a failed launch starts no watcher", FAILED(TestedLauncher_Open(&package, &profile, NULL, &pid, &identity)) &&
                                                   g_routeWatches == 0);
}

/* Which window a link goes to. */
static void CheckRouteTargets(void)
{
    static const WCHAR kUncleanLink[] = L"claude://resume?session=fixture\"--flag value\\end";
    WCHAR cleanLink[URL_CCH];
    ResetRoute(2);
    g_routeDefaultProfile = 1;
    g_routeLaunchSucceeds[1] = TRUE;
    Check("with nothing running, a link goes to the default profile and is delivered",
          TestedRouter_Run(L"claude://resume?session=fixture") == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[1] == 1 &&
          g_routeMessages == 0);
    ResetRoute(3);
    g_routeProfileRunning[1] = g_routeProfileRunning[2] = TRUE;
    g_routeLaunchSucceeds[0] = g_routeLaunchSucceeds[1] = g_routeLaunchSucceeds[2] = TRUE;
    g_routeTopmostProfile = 2;
    Check("any other link goes to the window used last, among the running ones",
          TestedRouter_Run(L"claude://resume?session=fixture") == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[2] == 1);
    ResetRoute(2);
    g_routeProfileRunning[0] = g_routeProfileRunning[1] = TRUE;
    g_routeLaunchSucceeds[0] = g_routeLaunchSucceeds[1] = TRUE;
    g_routeTopmostProfile = 0;
    g_routeSignInMinutesAgo[0] = 10;
    g_routeSignInMinutesAgo[1] = 2;
    Check("a sign-in link goes to the window that started the last sign-in",
          TestedRouter_Run(L"claude://login?code=" SIGN_IN_CODE) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[1] == 1);
    Check("the sign-in code stays out of the log", g_routeLog[0] && wcsstr(g_routeLog, SIGN_IN_CODE) == NULL);
    g_routeSignInMinutesAgo[0] = SIGNIN_MAX_AGE_MINUTES + 5;
    g_routeSignInMinutesAgo[1] = 0;
    ResetRouteRecords();
    Check("a sign-in started too long ago claims no link: every window gets it",
          TestedRouter_Run(L"claude://login?code=" SIGN_IN_CODE) == 0 && g_routeLaunches == 2 && g_routeLaunchesOf[0] == 1 &&
          g_routeLaunchesOf[1] == 1);
    ResetRoute(1);
    g_routeLaunchSucceeds[0] = TRUE;
    if (Prepared("clean a link holding a quote, a space and a backslash",
                 Core_SanitizeUrl(kUncleanLink, cleanLink, ARRAYSIZE(cleanLink)))) {
        TestedRouter_Run(kUncleanLink);
        Check("a link reaches Claude cleaned, without a quote, a space or a backslash",
              wcscmp(g_routeLaunchedUrl, cleanLink) == 0 && !wcspbrk(g_routeLaunchedUrl, L"\" \\"));
    }
}

/* A link only some profiles are for: one that names a session, the link of a
 * sign-in e-mail. */
static void CheckRouteNarrowed(void)
{
    ResetRoute(3);
    g_routeProfileRunning[0] = g_routeProfileRunning[1] = g_routeProfileRunning[2] = TRUE;
    g_routeLaunchSucceeds[0] = g_routeLaunchSucceeds[1] = g_routeLaunchSucceeds[2] = TRUE;
    g_routeTopmostProfile = 0;
    g_routeHasSession[2] = TRUE;
    Check("a link that names a session goes to the open profile that has it, not to the window used last",
          TestedRouter_Run(ROUTE_SESSION_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[2] == 1);
    g_routeHasSession[0] = TRUE;
    ResetRouteRecords();
    Check("...of several that have it, to the one used last",
          TestedRouter_Run(ROUTE_SESSION_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[0] == 1);
    g_routeHasSession[0] = g_routeHasSession[2] = FALSE;
    ResetRouteRecords();
    Check("a session no profile has goes to the window used last",
          TestedRouter_Run(ROUTE_SESSION_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[0] == 1);
    ResetRoute(3);
    g_routeProfileRunning[0] = TRUE;
    g_routeLaunchSucceeds[0] = g_routeLaunchSucceeds[1] = g_routeLaunchSucceeds[2] = TRUE;
    g_routeTopmostProfile = 0;
    g_routeHasSession[1] = g_routeHasSession[2] = TRUE;
    Check("a session only closed profiles have opens one of them, though another profile is open",
          TestedRouter_Run(ROUTE_SESSION_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[1] == 1);
    g_routeDefaultProfile = 2;
    ResetRouteRecords();
    Check("...the default one when it has it", TestedRouter_Run(ROUTE_SESSION_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[2] == 1);

    ResetRoute(3);
    g_routeProfileRunning[0] = g_routeProfileRunning[1] = TRUE;
    g_routeLaunchSucceeds[0] = g_routeLaunchSucceeds[1] = g_routeLaunchSucceeds[2] = TRUE;
    g_routeTopmostProfile = 0;
    g_routeSignInMinutesAgo[0] = 1;
    g_routeSignedOut[1] = g_routeSignedOut[2] = TRUE;
    Check("the link of a sign-in e-mail goes to the open window that waits for a sign-in, and to no other",
          TestedRouter_Run(ROUTE_MAGIC_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[1] == 1);
    g_routeSignedOut[1] = FALSE;
    ResetRouteRecords();
    Check("...with every open window signed in, to the one used last alone",
          TestedRouter_Run(ROUTE_MAGIC_LINK) == 0 && g_routeLaunches == 1 && g_routeLaunchesOf[0] == 1);
}

/* Windows installs an update of Claude: a start waits for it. */
static void CheckRouteDuringUpdate(void)
{
    ResetRoute(1);
    g_routeLaunchSucceeds[0] = TRUE;
    g_routeUpdatingLaunches = 2;
    g_routeUpdatesEnd = 1;
    Check("a profile opened while Claude is being updated opens when the update ends, without a message",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 0 && g_routeLaunches == 3 && g_routeMessages == 0 && g_routeWatches == 1 &&
          g_routeWaits == 1 && g_routeWaited == 0);
    Check("...and no update is watched after that", g_routeUpdateWatches == 0);
    g_routeUpdatingLaunches = 1;
    ResetRouteRecords();
    Check("a link opens at once when the update ended meanwhile",
          TestedRouter_Run(L"claude://resume?session=fixture") == 0 && g_routeLaunches == 2 && g_routeMessages == 0 && g_routeWaits == 0);
    g_routeUpdatingLaunches = 4;
    g_routeUpdatesEnd = 3;
    ResetRouteRecords();
    Check("an update followed by another is waited for as well", TestedLauncher_Run(kRouteFolders[0], NULL) == 0 && g_routeLaunches == 5 && g_routeWaits == 3);
    g_routeUpdatingLaunches = 1000;
    g_routeUpdatesEnd = 0;
    ResetRouteRecords();
    Check("an update that never ends is given up, once, and reported",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 1 && g_routeMessages == 1 && g_routeWatches == 0 && g_routeWaited == UPDATE_PATIENCE_MS);
    Check("...without a try meanwhile, which would hold it back", g_routeLaunches == 2 && g_routeWaits == 1 && g_routeUpdateWatches == 0);
    g_routeUpdatesUnknown = TRUE;
    ResetRouteRecords();
    Check("an end that Windows cannot tell is not waited for",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 1 && g_routeMessages == 1 && g_routeLaunches == 2 && g_routeWaits == 0);
    ResetRoute(1);
    g_routeLaunchSucceeds[0] = g_routeStartsHeld = TRUE;
    {
        Profile profile;
        ZeroMemory(&profile, sizeof profile);
        StringCchCopyW(profile.folder, ARRAYSIZE(profile.folder), kRouteFolders[0]);
        Check("while Windows closes every Claude for an update, a profile that is closed is not started, nor changed",
              TestedLauncher_Open(&g_manager.pkg, &profile, NULL, NULL, NULL) == CLAUDE_BEING_UPDATED && g_routeLaunches == 0 &&
              g_routePendingApplied == 0 && g_routeSettingsApplied == 0);
        g_routeProfileRunning[0] = TRUE;
        Check("...one still open is reached all the same", SUCCEEDED(TestedLauncher_Open(&g_manager.pkg, &profile, NULL, NULL, NULL)) && g_routeLaunches == 1);
        g_routeProfileRunning[0] = FALSE;
    }
    ResetRouteRecords();
    Check("a shortcut then opens its profile once the update has ended",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 0 && g_routeLaunches == 1 && g_routeWaits == 1 && g_routePendingApplied == 1 && g_routeMessages == 0);
    ResetRouteRecords();
    g_routeStartsHeld = g_routeClaudeMissing = g_routeNoneMeanwhile = TRUE;
    Check("...even when the update leaves no Claude at that moment: it is not told missing",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 0 && g_routeLaunches == 1 && g_routeWaits == 1 && g_routeMessages == 0);
    ResetRouteRecords();
    g_routeStartsHeld = g_routeClaudeMissing = g_routeNoneMeanwhile = TRUE;
    Check("so does a link", TestedRouter_Run(L"claude://resume?session=fixture") == 0 && g_routeLaunches == 1 && g_routeMessages == 0);
    ResetRouteRecords();
    g_routeStartsHeld = g_routeHeldForGood = TRUE;
    Check("starts held back for good are reported once",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 1 && g_routeLaunches == 0 && g_routeMessages == 1 && g_routeWaited == UPDATE_PATIENCE_MS);
    ResetRoute(1);
}

/* ------------------------------------------------------- claude-update.c */

static HRESULT FixtureRuntimeClass(const WCHAR *name, REFIID iid, void **out);

/* Starts held back are this test's own: under another name. */
static const WCHAR *PrivateEventName(const WCHAR *name)
{
    static WCHAR ours[64];
    return name && SUCCEEDED(StringCchPrintfW(ours, ARRAYSIZE(ours), L"Local\\PlatformTestHeld%lu", GetCurrentProcessId())) ? ours : NULL;
}

static HANDLE WINAPI FixturePrivateEvent(LPSECURITY_ATTRIBUTES security, BOOL manualReset, BOOL initialState, LPCWSTR name)
{
    return CreateEventW(security, manualReset, initialState, PrivateEventName(name));
}

static HANDLE WINAPI FixtureOpenPrivateEvent(DWORD access, BOOL inherit, LPCWSTR name)
{
    return OpenEventW(access, inherit, PrivateEventName(name));
}

static ULONGLONG g_stepClock = 1000000;
static ULONGLONG FixtureStepClock(void) { return g_stepClock; }

/* Main, as the watcher of another profile finds it when Claude is updated. */
static BOOL g_placeClosedForUpdate;
static HANDLE g_placeRestarted;         /* stands in for the Claude Windows restarted, NULL for any other */

static BOOL FixturePlaceClosedForUpdate(const ClaudePackage *package, const Profile *profile)
{
    (void)package; (void)profile;
    return g_placeClosedForUpdate;
}

static HANDLE FixturePlaceRestarted(const Profile *stock)
{
    HANDLE copy = NULL;
    (void)stock;
    if (g_placeRestarted)
        DuplicateHandle(GetCurrentProcess(), g_placeRestarted, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return copy;
}

static HANDLE WINAPI FixturePlaceMutex(LPSECURITY_ATTRIBUTES security, BOOL owner, LPCWSTR name)
{
    return CreateMutexW(security, owner, PrivateEventName(name));
}

#define Claude_ClosedForUpdate FixturePlaceClosedForUpdate
#define Claude_StartedByWindows FixturePlaceRestarted
#define CreateMutexW FixturePlaceMutex
#define ClaudeUpdate_KeepMainClosed TestedClaudeUpdate_KeepMainClosed
#define ClaudeUpdate_Watch TestedClaudeUpdate_Watch
#define ClaudeUpdate_StopWatching TestedClaudeUpdate_StopWatching
#define ClaudeUpdate_IsUnderWay TestedClaudeUpdate_IsUnderWay
#define ClaudeUpdate_HoldStarts TestedClaudeUpdate_HoldStarts
#define ClaudeUpdate_ReleaseStarts TestedClaudeUpdate_ReleaseStarts
#define ClaudeUpdate_HeldUntil TestedClaudeUpdate_HeldUntil
#define Util_RuntimeClass FixtureRuntimeClass
#define Util_Log FixtureLog
#define CreateEventW FixturePrivateEvent
#define OpenEventW FixtureOpenPrivateEvent
#define GetTickCount64 FixtureStepClock
HANDLE ClaudeUpdate_Watch(void);
void ClaudeUpdate_StopWatching(void);
BOOL ClaudeUpdate_IsUnderWay(void);
void ClaudeUpdate_HoldStarts(void);
void ClaudeUpdate_ReleaseStarts(void);
HANDLE ClaudeUpdate_HeldUntil(void);
void ClaudeUpdate_KeepMainClosed(const ClaudePackage *pkg, const Profile *stock);
#include "../src/claude-update.c"
#undef Claude_ClosedForUpdate
#undef Claude_StartedByWindows
#undef CreateMutexW
#undef ClaudeUpdate_KeepMainClosed
#undef ClaudeUpdate_Watch
#undef ClaudeUpdate_StopWatching
#undef ClaudeUpdate_IsUnderWay
#undef ClaudeUpdate_HoldStarts
#undef ClaudeUpdate_ReleaseStarts
#undef ClaudeUpdate_HeldUntil
#undef Util_RuntimeClass
#undef Util_Log
#undef CreateEventW
#undef OpenEventW
#undef GetTickCount64

/* Windows' package catalog, as claude-update.c uses it. Each object given out
 * is counted, and once more when it comes back. */
#define CATALOG_TOKEN 77

typedef __x_ABI_CWindows_CApplicationModel_CIPackageVtbl                  PackageVtbl;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageIdVtbl                PackageIdVtbl;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageCatalogVtbl           PackageCatalogVtbl;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageCatalogStaticsVtbl    PackageCatalogClassVtbl;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageUpdatingEventArgsVtbl PackageUpdateVtbl;

static int g_catalogObjects;            /* given out and not back yet */
static HRESULT g_catalogAnswer;         /* to a program that asks to be told of updates */
static UpdateHandler *g_catalogHandler;
static boolean g_stepIsLast;
static const WCHAR *g_stepPackage;      /* NULL: Windows names none */

static ULONG STDMETHODCALLTYPE FixturePackageIdBack(PackageId *This)
{
    (void)This;
    g_catalogObjects--;
    return 0;
}

static HRESULT STDMETHODCALLTYPE FixturePackageFullName(PackageId *This, HSTRING *name)
{
    (void)This;
    return WindowsCreateString(g_stepPackage, (UINT32)wcslen(g_stepPackage), name);
}

static PackageIdVtbl g_packageIdVtbl = { .Release = FixturePackageIdBack, .get_FullName = FixturePackageFullName };
static PackageId g_packageId = { &g_packageIdVtbl };

static ULONG STDMETHODCALLTYPE FixturePackageBack(Package *This)
{
    (void)This;
    g_catalogObjects--;
    return 0;
}

static HRESULT STDMETHODCALLTYPE FixturePackageId(Package *This, PackageId **id)
{
    (void)This;
    g_catalogObjects++;
    *id = &g_packageId;
    return S_OK;
}

static PackageVtbl g_packageVtbl = { .Release = FixturePackageBack, .get_Id = FixturePackageId };
static Package g_package = { &g_packageVtbl };

static HRESULT STDMETHODCALLTYPE FixtureStepIsLast(PackageUpdate *This, boolean *last)
{
    (void)This;
    *last = g_stepIsLast;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE FixtureStepPackage(PackageUpdate *This, Package **package)
{
    (void)This;
    *package = g_stepPackage ? &g_package : NULL;
    if (g_stepPackage) g_catalogObjects++;
    return S_OK;
}

static PackageUpdateVtbl g_stepVtbl = { .get_IsComplete = FixtureStepIsLast, .get_TargetPackage = FixtureStepPackage };
static PackageUpdate g_step = { &g_stepVtbl };

static ULONG STDMETHODCALLTYPE FixtureCatalogBack(PackageCatalog *This)
{
    (void)This;
    g_catalogObjects--;
    return 0;
}

/* Windows takes a handler it can call from any thread, and asks for it as one of updates. */
static HRESULT STDMETHODCALLTYPE FixtureCatalogTells(PackageCatalog *This, UpdateHandler *handler, EventRegistrationToken *token)
{
    void *same = NULL, *agile = NULL, *other = handler;
    (void)This;
    if (FAILED(g_catalogAnswer)) return g_catalogAnswer;
    if (FAILED(handler->lpVtbl->QueryInterface(handler, &kUpdateHandler, &same)) || same != handler ||
        FAILED(handler->lpVtbl->QueryInterface(handler, &IID_IAgileObject, &agile)) || agile != handler ||
        handler->lpVtbl->QueryInterface(handler, &IID_IMarshal, &other) != E_NOINTERFACE || other)
        return E_NOINTERFACE;
    g_catalogHandler = handler;
    token->value = CATALOG_TOKEN;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE FixtureCatalogTellsNoMore(PackageCatalog *This, EventRegistrationToken token)
{
    (void)This;
    if (token.value == CATALOG_TOKEN) g_catalogHandler = NULL;
    return S_OK;
}

static PackageCatalogVtbl g_catalogVtbl = {
    .Release = FixtureCatalogBack, .add_PackageUpdating = FixtureCatalogTells, .remove_PackageUpdating = FixtureCatalogTellsNoMore
};
static PackageCatalog g_standInCatalog = { &g_catalogVtbl };

static ULONG STDMETHODCALLTYPE FixtureCatalogClassBack(PackageCatalogClass *This)
{
    (void)This;
    g_catalogObjects--;
    return 0;
}

static HRESULT STDMETHODCALLTYPE FixtureCatalogOfUser(PackageCatalogClass *This, PackageCatalog **catalog)
{
    (void)This;
    g_catalogObjects++;
    *catalog = &g_standInCatalog;
    return S_OK;
}

static PackageCatalogClassVtbl g_catalogClassVtbl = { .Release = FixtureCatalogClassBack, .OpenForCurrentUser = FixtureCatalogOfUser };
static PackageCatalogClass g_catalogClass = { &g_catalogClassVtbl };

static HRESULT FixtureRuntimeClass(const WCHAR *name, REFIID iid, void **out)
{
    *out = NULL;
    if (wcscmp(name, L"Windows.ApplicationModel.PackageCatalog") != 0 || !IsEqualIID(iid, &kPackageCatalogClass)) return E_NOINTERFACE;
    g_catalogObjects++;
    *out = &g_catalogClass;
    return S_OK;
}

/* Windows tells one step of a package's update: whether it sets `ended`. */
static BOOL StepSets(HANDLE ended, const WCHAR *package, BOOL last)
{
    g_stepPackage = package;
    g_stepIsLast = (boolean)last;
    g_catalogHandler->lpVtbl->Invoke(g_catalogHandler, &g_standInCatalog, &g_step);
    return WaitForSingleObject(ended, 0) == WAIT_OBJECT_0;
}

/* A watcher whose Claude has closed holds the other starts back: whether it does. */
static BOOL HoldsStarts(void)
{
    HANDLE held;
    TestedClaudeUpdate_HoldStarts();
    held = TestedClaudeUpdate_HeldUntil();
    if (held) CloseHandle(held);
    return held != NULL;
}

static void CheckHeldStarts(HANDLE ended)
{
    HANDLE held;
    Check("with no update begun, no start is held back", !HoldsStarts());
    StepSets(ended, L"Notes_2.0.0.0_x64__fixture", FALSE);
    Check("nor for another program's update", !HoldsStarts());
    StepSets(ended, UPDATED_PACKAGE, FALSE);
    g_stepClock += STEP_RECENT_MS + 1;
    Check("nor for a download, whose steps are long gone when Claude closes", !HoldsStarts());
    StepSets(ended, UPDATED_PACKAGE, FALSE);
    StepSets(ended, UPDATED_PACKAGE, TRUE);
    Check("nor for an update that has ended", !HoldsStarts());
    StepSets(ended, UPDATED_PACKAGE, FALSE);
    g_stepClock += 5000;
    Check("once Windows has begun an update of Claude, starts are held back", HoldsStarts());
    held = TestedClaudeUpdate_HeldUntil();
    Check("...a start that waits goes on when they are released",
          held && WaitForSingleObject(held, 0) == WAIT_TIMEOUT && (TestedClaudeUpdate_ReleaseStarts(), WaitForSingleObject(held, 0) == WAIT_OBJECT_0));
    Check("...and a later one does not wait, even while another still holds the event", !TestedClaudeUpdate_HeldUntil());
    if (held) CloseHandle(held);
    StepSets(ended, UPDATED_PACKAGE, TRUE);
}

static void CheckUpdateWatch(void)
{
    HANDLE ended;
    g_catalogAnswer = S_OK;
    ended = TestedClaudeUpdate_Watch();
    if (!Prepared("watch the updates of a stand-in package catalog", ended && g_catalogHandler)) return;
    Check("a step of Claude's update before the last one sets nothing", !StepSets(ended, UPDATED_PACKAGE, FALSE));
    Check("the end of another program's update sets nothing", !StepSets(ended, L"Notes_2.0.0.0_x64__fixture", TRUE));
    Check("nor does one that names no package", !StepSets(ended, NULL, TRUE));
    Check("the end of Claude's update sets the event", StepSets(ended, UPDATED_PACKAGE, TRUE));
    Check("...once", WaitForSingleObject(ended, 0) == WAIT_TIMEOUT);
    Check("so does the Microsoft Store's Claude", StepSets(ended, L"AnthropicPBC.Claude_2.0.0.0_x64__fixture", TRUE));
    SetEvent(ended);
    Check("a watch asked for again goes on, and forgets the end before",
          TestedClaudeUpdate_Watch() == ended && WaitForSingleObject(ended, 0) == WAIT_TIMEOUT && g_catalogHandler);
    CheckHeldStarts(ended);
    TestedClaudeUpdate_StopWatching();
    Check("once the watch stops, Windows tells nothing more and has back all it gave", !g_catalogHandler && g_catalogObjects == 0);
    TestedClaudeUpdate_StopWatching();
    Check("a watch stops once", g_catalogObjects == 0);
    g_catalogAnswer = E_ACCESSDENIED;
    Check("a watch that Windows refuses leaves nothing behind", !TestedClaudeUpdate_Watch() && !g_catalogHandler && g_catalogObjects == 0);
}

/* What a Claude that starts sends the one it finds: its answer. */
static BOOL PlaceAnswers(HWND place)
{
    static WCHAR said[] = L"START";
    COPYDATASTRUCT sent = { 0 };
    sent.cbData = sizeof said;
    sent.lpData = said;
    return SendMessageW(place, WM_COPYDATA, 0, (LPARAM)&sent) == TRUE;
}

static BOOL PlaceGoesAway(HWND place)
{
    const ULONGLONG end = GetTickCount64() + FIXTURE_WAIT_MS;
    MSG message;
    while (IsWindow(place) && GetTickCount64() < end) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, SHORT_WAIT_MS, QS_ALLINPUT);
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    return !IsWindow(place);
}

static void CheckMainKeptClosed(void)
{
    static Profile stock;
    static ClaudePackage package;
    WCHAR lock[MAX_PATH];
    HWND place, running;
    if (!Prepared("name Main's private folder",
                  JoinPath(g_root, L"KeptMain", stock.dataDir, ARRAYSIZE(stock.dataDir)) &&
                  SUCCEEDED(StringCchCopyW(stock.storageDir, ARRAYSIZE(stock.storageDir), stock.dataDir)) &&
                  JoinPath(stock.dataDir, CLAUDE_LOCK_FILE, lock, ARRAYSIZE(lock))))
        return;
    StringCchCopyW(stock.folder, ARRAYSIZE(stock.folder), STOCK_FOLDER);
    stock.isStock = TRUE;
#define PLACE() FindWindowExW(HWND_MESSAGE, NULL, L"Chrome_MessageWindow", stock.dataDir)
    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    Check("a Main that never ran has no place to keep, and its folder is not made", !PLACE() && !Util_DirExists(stock.dataDir) && !g_placeMutex);
    if (!Prepared("make Main's private folder", CreateDirectoryW(stock.dataDir, NULL))) return;

    g_placeClosedForUpdate = TRUE;
    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    Check("a Main closed by the update itself comes back: its place is left", !PLACE() && !Util_FileExists(lock) && !g_placeMutex);
    g_placeClosedForUpdate = FALSE;

    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    place = PLACE();
    Check("a Main closed before it has its place kept, as a Claude that runs has one", place && Util_FileExists(lock));
    Check("...which this program does not take for a Claude", !Claude_IsRunning(&stock));
    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    Check("...once", PLACE() == place && !FindWindowExW(HWND_MESSAGE, place, L"Chrome_MessageWindow", stock.dataDir));
    g_placeRestarted = CreateEventW(NULL, TRUE, FALSE, NULL);
    Check("the Claude that Windows restarts is told that Main runs", PlaceAnswers(place));
    Check("...and still finds both marks until it ends", PLACE() == place && Util_FileExists(lock));
    SetEvent(g_placeRestarted);
    Check("then nothing is left", PlaceGoesAway(place) && !Util_FileExists(lock) && !g_placeMutex);
    CloseHandle(g_placeRestarted);
    g_placeRestarted = NULL;

    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    place = PLACE();
    Check("the place is kept again at the next update", place && Util_FileExists(lock));
    Check("a Claude the user asked for finds the place free at once", !PlaceAnswers(place) && !PLACE() && !Util_FileExists(lock));
    Check("...and the window goes away", PlaceGoesAway(place) && !g_placeMutex);

    running = CreateWindowExW(0, L"Chrome_MessageWindow", stock.dataDir, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    TestedClaudeUpdate_KeepMainClosed(&package, &stock);
    Check("the place of a Main that runs is its own", running && PLACE() == running && !Util_FileExists(lock) && !g_placeMutex);
    DestroyWindow(running);
#undef PLACE
}

static void CheckRouteFailures(void)
{
    ResetRoute(2);
    g_routeLaunchSucceeds[1] = TRUE;
    Check("a failed delivery to the default profile returns failure", TestedRouter_Run(L"claude://resume?session=fixture") == 1);
    Check("a failed default delivery tries no other profile, even one that would start, and starts no watcher",
          g_routeLaunches == 1 && g_routeLaunchesOf[0] == 1 && g_routeLaunchesOf[1] == 0 && g_routeWatches == 0);
    Check("a link no window received is reported, with Windows' error in the log",
          g_routeMessages == 1 && (g_routeMessageFlags & MB_ICONMASK) == MB_ICONERROR && wcsstr(g_routeLog, L"0x80070005") != NULL);
    ResetRoute(2);
    g_routeProfileRunning[0] = g_routeProfileRunning[1] = TRUE;
    Check("a sign-in broadcast that reaches no window returns failure, once reported",
          TestedRouter_Run(L"claude://login?code=fixture") == 1 && g_routeMessages == 1);
    Check("a failed broadcast tries each running window once", g_routeLaunches == 2 && g_routeWatches == 0);
    g_routeLaunchSucceeds[1] = TRUE;
    ResetRouteRecords();
    Check("a sign-in broadcast that reaches one window returns success, without a message",
          TestedRouter_Run(L"claude://login?code=fixture") == 0 && g_routeMessages == 0);
    Check("a partial broadcast watches only the window it reached", g_routeLaunches == 2 && g_routeWatches == 1);

    ResetRoute(1);
    g_routeClaudeMissing = TRUE;
    Check("a link without Claude Desktop returns failure after one question",
          TestedRouter_Run(L"claude://resume?session=fixture") == 1 && g_routeMessages == 1 &&
          (g_routeMessageFlags & MB_TYPEMASK) == MB_YESNO && g_routeLaunches == 0);
    Check("declining opens no download page", g_routePagesOpened == 0);
    g_routeAnswer = IDYES;
    ResetRouteRecords();
    TestedRouter_Run(L"claude://resume?session=fixture");
    Check("accepting opens Claude's download page", g_routePagesOpened == 1 && wcscmp(g_routeOpenedPage, APP_DOWNLOAD_URL) == 0);

    ResetRoute(0);
    Check("a link with no profile found returns failure without launching",
          TestedRouter_Run(L"claude://resume?session=fixture") == 1 && g_routeLaunches == 0);
    ResetRoute(1);
    Check("a link that is not a claude:// link is ignored",
          TestedRouter_Run(L"https://example.com/") == 1 && g_routeLaunches == 0 && g_routeMessages == 0);
}

static void CheckLauncherRun(void)
{
    ResetRoute(1);
    Check("a shortcut to a profile that no longer exists says so, by the name it had, and launches nothing",
          TestedLauncher_Run(L"Claude-Gone", NULL) == 1 && g_routeMessages == 1 && g_routeLaunches == 0 &&
          wcsstr(g_routeMessageText, L"Gone") != NULL && wcsstr(g_routeMessageText, L"Claude-Gone") == NULL);
    Check("declining to open the manager starts nothing", g_routeManagerStarts == 0);
    g_routeAnswer = IDYES;
    ResetRouteRecords();
    TestedLauncher_Run(L"Claude-Gone", NULL);
    Check("accepting starts the manager, this same program, with no argument",
          g_routeManagerStarts == 1 && wcscmp(g_routeManagerExe, ROUTE_SELF_EXE) == 0 && g_routeManagerArguments[0] == 0);
    ResetRoute(1);
    g_routeClaudeMissing = TRUE;
    Check("a shortcut opened without Claude Desktop asks about its download page and launches nothing",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 1 && g_routeLaunches == 0 && g_routeMessages == 1 &&
          (g_routeMessageFlags & MB_TYPEMASK) == MB_YESNO);
    ResetRoute(1);
    Check("a shortcut whose Claude does not start says so",
          TestedLauncher_Run(kRouteFolders[0], NULL) == 1 && g_routeLaunches == 1 && g_routeMessages == 1 &&
          (g_routeMessageFlags & MB_ICONMASK) == MB_ICONERROR);
    g_routeLaunchSucceeds[0] = TRUE;
    ResetRouteRecords();
    Check("a shortcut opens its profile", TestedLauncher_Run(kRouteFolders[0], NULL) == 0 && g_routeLaunchesOf[0] == 1 && g_routeMessages == 0 &&
          !g_routeLaunchedUrl[0]);
    ResetRouteRecords();
    Check("a session of its taskbar menu opens the profile on it",
          TestedLauncher_Run(kRouteFolders[0], L"0a1b2c3d-1111-4222-8333-444455556666") == 0 && g_routeLaunchesOf[0] == 1 &&
          wcscmp(g_routeLaunchedUrl, L"claude://resume?session=0a1b2c3d-1111-4222-8333-444455556666") == 0);
    ResetRouteRecords();
    Check("anything else there only opens the profile",
          TestedLauncher_Run(kRouteFolders[0], L"\" --remote-debugging-port=1") == 0 && g_routeLaunchesOf[0] == 1 && !g_routeLaunchedUrl[0]);
    ResetRouteRecords();
    {
        Profile profile;
        ZeroMemory(&profile, sizeof profile);
        StringCchCopyW(profile.folder, ARRAYSIZE(profile.folder), L"Claude-With Space");
        Check("a profile opened by a process of its own is opened like by its shortcuts", TestedLauncher_Start(&profile, NULL) &&
              g_routeManagerStarts == 1 && wcscmp(g_routeManagerExe, ROUTE_SELF_EXE) == 0 &&
              wcscmp(g_routeManagerArguments, L"--launch \"Claude-With Space\"") == 0 && g_routeLaunches == 0);
        Check("...on a session, like by its taskbar menu", TestedLauncher_Start(&profile, L"0a1b2c3d-1111-4222-8333-444455556666") &&
              wcscmp(g_routeManagerArguments, L"--launch \"Claude-With Space\" 0a1b2c3d-1111-4222-8333-444455556666") == 0);
    }
}

/* --------------------------------------------------------------- notify.c */

#define NOTIFY_PROFILE_COUNT 3
#define NOTIFY_FIRST_PID     100    /* profile i's Claude: process NOTIFY_FIRST_PID + i, its window that number too */
#define NOTIFY_ITSELF        ((HWND)(INT_PTR)7)   /* the notification clicked: in front when Windows calls */
#define NOTIFY_OURS          ((HWND)(INT_PTR)8)   /* the window this program puts in front */
#define NOTIFY_MANAGER       ((HWND)(INT_PTR)9)
#define NOTIFY_OTHER_CLASS   L"{11111111-2222-3333-4444-555555555555}"

static BOOL g_notifyRunning[NOTIFY_PROFILE_COUNT];
static int g_notifyTopmost, g_notifyComes, g_notifyComesAfterMs;   /* profiles, -1: none */
static int g_notifyHooks, g_notifyUnhooks, g_notifyAllowed, g_notifyMade, g_notifyGone;
static HWND g_notifyFront, g_notifyAnnounced;   /* in front, and on its way there */
static BOOL g_notifyMayCome, g_notifyNeedsHelp;
static BOOL g_notifyRealTime;
static ULONGLONG g_notifyClock;
static WINEVENTPROC g_notifyEvent;
static WCHAR g_notifyOpened[FOLDER_CCH];
static CLSID g_notifyClass;

static HWND NotifyWindow(int profile)
{
    return (HWND)(INT_PTR)(NOTIFY_FIRST_PID + profile);
}

static void FixtureNotifyProfiles(ProfileList *list, const ClaudePackage *package)
{
    int i;
    (void)package;
    ZeroMemory(list, sizeof *list);
    for (i = 0; i < NOTIFY_PROFILE_COUNT; i++) {
        Profile *profile = &list->items[list->count++];
        StringCchPrintfW(profile->folder, ARRAYSIZE(profile->folder), L"Claude-Notify%d", i);
        profile->running = g_notifyRunning[i];
        profile->pid = profile->running ? (DWORD)(NOTIFY_FIRST_PID + i) : 0;
    }
    StringCchCopyW(list->defaultFolder, ARRAYSIZE(list->defaultFolder), list->items[2].folder);
}

static BOOL FixtureNotifyPackage(ClaudePackage *package) { ZeroMemory(package, sizeof *package); return TRUE; }
static int FixtureNotifyTopmost(const ProfileList *list) { (void)list; return g_notifyTopmost; }
static void FixtureNotifyTheme(void) { }

/* Who is in front. A window that comes is announced first and has its place
 * a moment later (never without help, when it needs some), unless the one in
 * front leaves first. */
static HWND WINAPI FixtureNotifyFront(void) { return g_notifyFront; }

static BOOL WINAPI FixtureNotifyAllow(DWORD processId)
{
    g_notifyAllowed += processId == ASFW_ANY;
    g_notifyMayCome = g_notifyFront == NOTIFY_OURS;
    return TRUE;
}

static BOOL WINAPI FixtureNotifySetFront(HWND window)
{
    if (window != NOTIFY_OURS && g_notifyFront != NOTIFY_OURS) return FALSE;
    g_notifyFront = window;
    return TRUE;
}

static HWND WINAPI FixtureNotifyMake(DWORD exStyle, LPCWSTR name, LPCWSTR title, DWORD style, int x, int y, int width, int height, HWND parent,
                                     HMENU menu, HINSTANCE instance, LPVOID param)
{
    (void)exStyle; (void)name; (void)title; (void)x; (void)y; (void)width; (void)height; (void)parent; (void)menu; (void)instance; (void)param;
    g_notifyMade += !(style & WS_VISIBLE);
    return NOTIFY_OURS;
}

static BOOL WINAPI FixtureNotifyDestroy(HWND window)
{
    g_notifyGone += window == NOTIFY_OURS;
    g_notifyMayCome = FALSE;
    g_notifyAnnounced = NULL;
    if (g_notifyFront == NOTIFY_OURS) g_notifyFront = NOTIFY_ITSELF;
    return TRUE;
}

static DWORD WINAPI FixtureNotifyOwner(HWND window, LPDWORD processId)
{
    *processId = (DWORD)(INT_PTR)window;
    return 1;
}

static int g_notifyLostLooks;
static void FixtureNotifyWatchLost(const ProfileList *list) { g_notifyLostLooks += list->count == NOTIFY_PROFILE_COUNT; }

/* The manager opens, and its window comes to the front. */
static BOOL FixtureNotifyManager(void)
{
    StringCchCopyW(g_notifyOpened, ARRAYSIZE(g_notifyOpened), L"the manager");
    if (g_notifyEvent) g_notifyEvent(NULL, EVENT_SYSTEM_FOREGROUND, NOTIFY_MANAGER, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    return TRUE;
}

static int FixtureNotifyOpen(const WCHAR *folder, const WCHAR *session)
{
    if (session) return 1;
    int i;
    StringCchCopyW(g_notifyOpened, ARRAYSIZE(g_notifyOpened), folder);
    if (g_notifyRealTime) return 0;
    for (i = 0; i < NOTIFY_PROFILE_COUNT; i++) if (folder[wcslen(folder) - 1] == L'0' + i) g_notifyComes = i;
    g_notifyComesAfterMs = (int)g_notifyClock + 2000;   /* a Claude that starts */
    return 0;
}

static HWINEVENTHOOK WINAPI FixtureNotifyHook(DWORD first, DWORD last, HMODULE module, WINEVENTPROC callback, DWORD process, DWORD thread, DWORD flags)
{
    (void)first; (void)last; (void)module; (void)process; (void)thread; (void)flags;
    g_notifyHooks++;
    g_notifyEvent = callback;
    return (HWINEVENTHOOK)(INT_PTR)1;
}

static BOOL WINAPI FixtureNotifyUnhook(HWINEVENTHOOK hook)
{
    (void)hook;
    g_notifyUnhooks++;
    g_notifyEvent = NULL;
    return TRUE;
}

static ULONGLONG WINAPI FixtureNotifyClock(void) { return g_notifyRealTime ? GetTickCount64() : g_notifyClock; }

static void NotifyAnnounce(int profile)
{
    if (!g_notifyMayCome) return;
    g_notifyAnnounced = NotifyWindow(profile);
    if (g_notifyEvent) g_notifyEvent(NULL, EVENT_SYSTEM_FOREGROUND, g_notifyAnnounced, OBJID_WINDOW, CHILDID_SELF, 0, 0);
}

/* Time goes by, 100 ms at most; the window expected comes to the front at its time. */
static DWORD WINAPI FixtureNotifyWait(DWORD count, const HANDLE *handles, DWORD milliseconds, DWORD mask, DWORD flags)
{
    if (g_notifyRealTime) return MsgWaitForMultipleObjectsEx(count, handles, milliseconds, mask, flags);
    g_notifyClock += min(milliseconds, 100);
    if (g_notifyAnnounced && !g_notifyNeedsHelp) {
        g_notifyFront = g_notifyAnnounced;
        g_notifyAnnounced = NULL;
    }
    if (g_notifyComes >= 0 && g_notifyClock >= (ULONGLONG)g_notifyComesAfterMs) {
        NotifyAnnounce(g_notifyComes);
        g_notifyComes = -1;
    }
    return WAIT_TIMEOUT;
}

/* The class under an ID of the test's own: the program installed here keeps its clicks. */
static HRESULT WINAPI FixtureNotifyServe(REFCLSID classId, LPUNKNOWN object, DWORD context, DWORD flags, LPDWORD registration)
{
    (void)classId;
    return CoRegisterClassObject(&g_notifyClass, object, context, flags, registration);
}

#define Profiles_Load FixtureNotifyProfiles
#define Claude_FindPackage FixtureNotifyPackage
#define Claude_TopmostProfile FixtureNotifyTopmost
#define Launcher_Run FixtureNotifyOpen
#define Launcher_OpenManager FixtureNotifyManager
#define Taskbar_WatchLost FixtureNotifyWatchLost
#define Theme_Init FixtureNotifyTheme
#define GetForegroundWindow FixtureNotifyFront
#define GetWindowThreadProcessId FixtureNotifyOwner
#define AllowSetForegroundWindow FixtureNotifyAllow
#define SetForegroundWindow FixtureNotifySetFront
#define CreateWindowExW FixtureNotifyMake
#define DestroyWindow FixtureNotifyDestroy
#define SetWinEventHook FixtureNotifyHook
#define UnhookWinEvent FixtureNotifyUnhook
#define GetTickCount64 FixtureNotifyClock
#define MsgWaitForMultipleObjectsEx FixtureNotifyWait
#define CoRegisterClassObject FixtureNotifyServe
#define Util_Log FixtureLog
#define Notify_Register TestedNotify_Register
#define Notify_Unregister TestedNotify_Unregister
#define Notify_Serve TestedNotify_Serve
#include "../src/notify.c"
#undef Profiles_Load
#undef Claude_FindPackage
#undef Claude_TopmostProfile
#undef Launcher_OpenManager
#undef Launcher_Run
#undef Taskbar_WatchLost
#undef Theme_Init
#undef GetForegroundWindow
#undef GetWindowThreadProcessId
#undef AllowSetForegroundWindow
#undef SetForegroundWindow
#undef CreateWindowExW
#undef DestroyWindow
#undef SetWinEventHook
#undef UnhookWinEvent
#undef GetTickCount64
#undef MsgWaitForMultipleObjectsEx
#undef CoRegisterClassObject
#undef Util_Log
#undef Notify_Register
#undef Notify_Unregister
#undef Notify_Serve

typedef struct NotifyCase {
    const char    *name;
    BOOL           running[NOTIFY_PROFILE_COUNT];
    const WCHAR   *arguments;
    int            comes, comesAfterMs;   /* 0 ms: before the profiles are read */
    BOOL           needsHelp;
    int            topmost;
    const WCHAR   *opened;                /* NULL: no profile is opened */
    int            inFront;               /* whose window the user ends with, -1: the one they were in */
} NotifyCase;

static void CheckNotificationClicks(void)
{
    static const WCHAR kButton[] = L"type=action&action=0&tag=permission-1";
    static const NotifyCase kCases[] = {
        { "the window that was told comes at once", { TRUE, TRUE, FALSE }, L"", 1, 0, FALSE, 0, NULL, 1 },
        { "the window that was told comes a moment later", { TRUE, TRUE, FALSE }, L"", 1, 800, FALSE, 0, NULL, 1 },
        { "the window that was told does not get its place alone", { TRUE, TRUE, FALSE }, L"", 1, 300, TRUE, 0, NULL, 1 },
        { "a Claude too slow to come: the one used last opens", { TRUE, TRUE, FALSE }, L"", 1, 9000, FALSE, 1, L"Claude-Notify1", 1 },
        { "none was told: the Claude used last opens", { TRUE, TRUE, FALSE }, L"", -1, 0, FALSE, 0, L"Claude-Notify0", 0 },
        { "none was told, no window of any shows", { FALSE, TRUE, FALSE }, L"", -1, 0, FALSE, -1, L"Claude-Notify1", 1 },
        { "every Claude is closed: the default profile opens", { FALSE, FALSE, FALSE }, L"", -1, 0, FALSE, -1, L"Claude-Notify2", 2 },
        { "the profile opened does not get its place alone", { FALSE, FALSE, FALSE }, L"", -1, 0, TRUE, -1, L"Claude-Notify2", 2 },
        { "a button's answer leaves the user where they were", { TRUE, TRUE, FALSE }, kButton, -1, 0, FALSE, 0, NULL, -1 },
        { "a button's answer that brings its window forward", { TRUE, TRUE, FALSE }, kButton, 1, 200, TRUE, 0, NULL, 1 },
        { "a button of a notification whose Claude is closed", { FALSE, FALSE, FALSE }, kButton, -1, 0, FALSE, -1, L"Claude-Notify2", 2 },
    };
    size_t i;
    for (i = 0; i < ARRAYSIZE(kCases); i++) {
        const NotifyCase *one = &kCases[i];
        const BOOL running = one->running[0] || one->running[1] || one->running[2];
        DWORD longest = !running ? 0 : one->arguments[0] ? ANSWER_WAIT_MS : FRONT_WAIT_MS;
        int result;
        CopyMemory(g_notifyRunning, one->running, sizeof g_notifyRunning);
        g_notifyFront = NOTIFY_ITSELF;
        g_notifyAnnounced = NULL;
        g_notifyNeedsHelp = one->needsHelp;
        g_notifyComes = one->comesAfterMs ? one->comes : -1;
        g_notifyComesAfterMs = one->comesAfterMs;
        g_notifyTopmost = one->topmost;
        g_notifyHooks = g_notifyUnhooks = g_notifyMade = g_notifyGone = g_notifyAllowed = g_notifyLostLooks = 0;
        g_notifyClock = 0;
        g_notifyOpened[0] = 0;
        ActivatorClicked(&g_activator, L"Fixture!Claude", one->arguments, NULL, 0);
        if (one->comes >= 0 && !one->comesAfterMs) NotifyAnnounce(one->comes);
        result = FollowClick(g_arguments);
        LeaveFront();
        if (one->opened) longest += OPEN_WAIT_MS;
        CheckFor("a click on a notification", one->name, result == 0 && wcscmp(g_notifyOpened, one->opened ? one->opened : L"") == 0);
        CheckFor("the user ends in the right window", one->name, g_notifyFront == (one->inFront < 0 ? NOTIFY_ITSELF : NotifyWindow(one->inFront)));
        CheckFor("the wait for a window is bounded", one->name, g_notifyClock <= longest + PLACE_TRIES * PLACE_TRY_MS);
        CheckFor("the windows let come are let from the front, by one never shown that goes, with its events", one->name,
                 g_notifyAllowed == 1 && g_notifyMade == 1 && g_notifyGone == 1 && g_notifyHooks == 1 && g_notifyUnhooks == 1);
        CheckFor("a click gives a lost watcher back", one->name, g_notifyLostLooks == 1);
    }
}

typedef struct NotifyCall { HRESULT made, called; } NotifyCall;

/* What Windows does on a click: another apartment's call. */
static DWORD WINAPI CallActivator(void *param)
{
    NotifyCall *call = (NotifyCall *)param;
    INotificationActivationCallback *activator = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int attempt;
    call->made = E_FAIL;
    for (attempt = 0; attempt < 50 && FAILED(call->made); attempt++) {
        call->made = CoCreateInstance(&g_notifyClass, NULL, CLSCTX_LOCAL_SERVER, &IID_INotificationActivationCallback, (void **)&activator);
        if (FAILED(call->made)) Sleep(20);   /* the class is not served yet */
    }
    if (SUCCEEDED(call->made)) {
        call->called = activator->lpVtbl->Activate(activator, L"Fixture!Claude", L"type=action&action=1&tag=a", NULL, 0);
        activator->lpVtbl->Release(activator);
    }
    if (SUCCEEDED(hr)) CoUninitialize();
    return 0;
}

static void CheckNotificationClass(void)
{
    NotifyCall call = { E_FAIL, E_FAIL };
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HANDLE thread;
    int served;
    if (!Prepared("COM for the notification class", SUCCEEDED(hr) && SUCCEEDED(CoCreateGuid(&g_notifyClass)))) return;
    g_notifyRealTime = TRUE;
    g_notifyRunning[0] = TRUE;
    g_notifyFront = NOTIFY_ITSELF;
    g_notifyAllowed = 0;
    g_notifyOpened[0] = 0;
    g_clicked = FALSE;
    thread = CreateThread(NULL, 0, CallActivator, &call, 0, NULL);
    if (Prepared("a caller for the notification class", thread != NULL)) {
        served = TestedNotify_Serve();
        WaitForSingleObject(thread, FIXTURE_WAIT_MS);
        CloseHandle(thread);
        Check("Windows' call reaches the class, with what was clicked", served == 0 && call.made == S_OK && call.called == S_OK &&
              wcscmp(g_arguments, L"type=action&action=1&tag=a") == 0);
        Check("a click lets the window that was told come to the front", g_notifyAllowed == 1 && !g_notifyOpened[0]);
    }
    ActivatorClicked(&g_activator, APP_MANAGER_AUMID, L"", NULL, 0);
    Check("a click on the manager's own notification opens the manager, in front, and no profile", g_clickedOurs && OpenManager() == 0 &&
          wcscmp(g_notifyOpened, L"the manager") == 0 && g_front.came && g_front.latest == NOTIFY_MANAGER);
    LeaveFront();
    ActivatorClicked(&g_activator, L"Fixture!Claude", L"", NULL, 0);
    Check("the next one, on Claude's, is Claude's", !g_clickedOurs);
    LeaveFront();
    g_notifyRealTime = FALSE;
    CoUninitialize();
}

static BOOL ActivatorOf(const WCHAR *identity, WCHAR *activator, size_t cch)
{
    WCHAR key[MAX_PATH];
    activator[0] = 0;
    return SUCCEEDED(StringCchPrintfW(key, ARRAYSIZE(key), L"Software\\Classes\\AppUserModelId\\%s", identity)) &&
           Util_RegGetString(HKEY_CURRENT_USER, key, L"CustomActivator", activator, cch);
}

/* Under a private HKEY_CURRENT_USER. */
static void CheckNotificationRegistration(void)
{
    static const WCHAR kIdentity[] = L"Claude_pzs8sxrjxfjjc!Claude", kStore[] = L"AnthropicPBC.Claude_fnn82j28hfe8t!Claude";
    static const WCHAR kTaken[] = L"Claude_pzs8sxrjxfjjc!ClaudeDirect", kNamed[] = L"AnthropicPBC.Claude_fnn82j28hfe8t!ClaudeDirect";
    WCHAR keyPath[128], activator[64], command[MAX_PATH + 32];
    HKEY user = NULL;
    BOOL ready = SUCCEEDED(StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"Software\\ClaudeProfiles.Notify.%lu.%llu", GetCurrentProcessId(), GetTickCount64())) &&
                 RegCreateKeyExW(HKEY_CURRENT_USER, keyPath, 0, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &user, NULL) == ERROR_SUCCESS;
    if (!Prepared("a private key for the notification class", ready)) return;   /* a volatile one takes no key of the program's */
    if (Prepared("the private key stands for HKEY_CURRENT_USER", RegOverridePredefKey(HKEY_CURRENT_USER, user) == ERROR_SUCCESS)) {
        ready = Util_RegSetString(HKEY_CURRENT_USER, REG_IDENTITIES L"Claude_pzs8sxrjxfjjc!ClaudeDirect", ACTIVATOR_VALUE, NOTIFY_OTHER_CLASS) &&
                Util_RegSetString(HKEY_CURRENT_USER, REG_IDENTITIES L"AnthropicPBC.Claude_fnn82j28hfe8t!ClaudeDirect", L"DisplayName", L"Kept");
        Check("notifications: registered", ready && TestedNotify_Register(L"C:\\Program folder\\app.exe") && TestedNotify_Register(L"C:\\Program folder\\app.exe"));
        Check("notifications: Windows starts this program for a click",
              Util_RegGetString(HKEY_CURRENT_USER, REG_ACTIVATOR L"\\LocalServer32", NULL, command, ARRAYSIZE(command)) &&
              wcscmp(command, L"\"C:\\Program folder\\app.exe\" --notification") == 0);
        Check("notifications: Claude's identities name the class", ActivatorOf(kIdentity, activator, ARRAYSIZE(activator)) &&
              Core_EqualsI(activator, ACTIVATOR_TEXT) && ActivatorOf(kStore, activator, ARRAYSIZE(activator)) && Core_EqualsI(activator, ACTIVATOR_TEXT) &&
              ActivatorOf(kNamed, activator, ARRAYSIZE(activator)) && Core_EqualsI(activator, ACTIVATOR_TEXT));
        Check("notifications: so does the manager's own", ActivatorOf(APP_MANAGER_AUMID, activator, ARRAYSIZE(activator)) && Core_EqualsI(activator, ACTIVATOR_TEXT));
        Check("notifications: an identity that names another class keeps it", ActivatorOf(kTaken, activator, ARRAYSIZE(activator)) &&
              Core_EqualsI(activator, NOTIFY_OTHER_CLASS));
        TestedNotify_Unregister();
        Check("notifications: they go back to Claude, nothing left of the class", !Util_RegKeyExists(HKEY_CURRENT_USER, REG_ACTIVATOR) &&
              !Util_RegKeyExists(HKEY_CURRENT_USER, REG_IDENTITIES APP_MANAGER_AUMID) &&
              !Util_RegKeyExists(HKEY_CURRENT_USER, REG_IDENTITIES L"Claude_pzs8sxrjxfjjc!Claude") &&
              !Util_RegKeyExists(HKEY_CURRENT_USER, REG_IDENTITIES L"AnthropicPBC.Claude_fnn82j28hfe8t!Claude"));
        Check("notifications: what others wrote stays", ActivatorOf(kTaken, activator, ARRAYSIZE(activator)) && Core_EqualsI(activator, NOTIFY_OTHER_CLASS) &&
              !ActivatorOf(kNamed, activator, ARRAYSIZE(activator)) &&
              Util_RegValueExists(HKEY_CURRENT_USER, REG_IDENTITIES L"AnthropicPBC.Claude_fnn82j28hfe8t!ClaudeDirect", L"DisplayName"));
        RegOverridePredefKey(HKEY_CURRENT_USER, NULL);
    }
    RegCloseKey(user);
    Check("the private key is removed", RegDeleteTreeW(HKEY_CURRENT_USER, keyPath) == ERROR_SUCCESS);
}

/* ----------------------------------------------------------------- util.c */

#define REMOVED_PATH        L"C:\\private-fixture\\removed-file"
#define SECOND_REMOVED_PATH L"C:\\private-fixture\\second-file"

#define REMOVAL_LISTING ((HANDLE)(INT_PTR)0x61)

static DWORD g_removalErrorBefore, g_removalErrorAfter, g_secondRemovalErrorBefore;
static DWORD g_removalAttributes = FILE_ATTRIBUTE_NORMAL, g_removalReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
static int g_removalShellCode, g_removalShellCalls, g_linkRemovals;
static BOOL g_removalShellRan, g_removalAborted, g_linkRemovalFails;

/* Removal results come from simulated metadata and shell calls: nothing
 * reaches the Recycle Bin. The second path, when there, is a file. */
static DWORD WINAPI FixtureRemovalAttributes(LPCWSTR path)
{
    DWORD error;
    BOOL second = wcscmp(path, SECOND_REMOVED_PATH) == 0;
    if (second) error = g_removalShellRan ? ERROR_FILE_NOT_FOUND : g_secondRemovalErrorBefore;
    else error = g_removalShellRan ? g_removalErrorAfter : g_removalErrorBefore;
    if (!error) return second ? FILE_ATTRIBUTE_NORMAL : g_removalAttributes;
    SetLastError(error);
    return INVALID_FILE_ATTRIBUTES;
}

/* The listing of a path's own entry: its reparse tag tells a link from, say, a cloud placeholder. */
static HANDLE WINAPI FixtureRemovalListing(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS search,
                                           LPVOID filter, DWORD flags)
{
    WIN32_FIND_DATAW *entry = (WIN32_FIND_DATAW *)data;
    DWORD attributes = FixtureRemovalAttributes(path);
    (void)level; (void)search; (void)filter; (void)flags;
    if (attributes == INVALID_FILE_ATTRIBUTES) return INVALID_HANDLE_VALUE;
    ZeroMemory(entry, sizeof *entry);
    entry->dwFileAttributes = attributes;
    entry->dwReserved0 = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ? g_removalReparseTag : 0;
    return REMOVAL_LISTING;
}

static BOOL WINAPI FixtureRemovalListingClose(HANDLE listing)
{
    return listing == REMOVAL_LISTING;
}

static int WINAPI FixtureRemovalShell(LPSHFILEOPSTRUCTW operation)
{
    g_removalShellCalls++;
    g_removalShellRan = TRUE;
    operation->fAnyOperationsAborted = g_removalAborted;
    return g_removalShellCode;
}

static BOOL WINAPI FixtureLinkRemoval(LPCWSTR path)
{
    (void)path;
    g_linkRemovals++;
    if (!g_linkRemovalFails) return TRUE;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

/* The taskbar, after a window of another program that looks like it. */
#define OTHER_PROGRAM_BAR ((HWND)(INT_PTR)0x71)
#define REAL_TASKBAR      ((HWND)(INT_PTR)0x72)
static BOOL g_taskbarRuns;

static HWND WINAPI FixtureTaskbarWindows(HWND parent, HWND after, LPCWSTR className, LPCWSTR title)
{
    (void)title;
    if (parent) return parent == REAL_TASKBAR && wcscmp(className, TASKBAR_BANDS_CLASS) == 0 ? (HWND)(INT_PTR)0x73 : NULL;
    if (wcscmp(className, TASKBAR_WINDOW_CLASS) != 0) return NULL;
    if (!after) return OTHER_PROGRAM_BAR;
    return after == OTHER_PROGRAM_BAR && g_taskbarRuns ? REAL_TASKBAR : NULL;
}

/* The copy of util.c compiled here finds no real folder: its log has nowhere to go. */
static HRESULT WINAPI FixtureNoKnownFolder(REFKNOWNFOLDERID folder, DWORD flags, HANDLE token, PWSTR *path)
{
    (void)folder; (void)flags; (void)token;
    *path = NULL;
    return E_FAIL;
}

/* Nor does it ever share the program's log lock. */
static HANDLE WINAPI FixtureUnnamedLogMutex(LPSECURITY_ATTRIBUTES security, BOOL owner, LPCWSTR name)
{
    (void)name;
    return CreateMutexW(security, owner, NULL);
}

#define CreateMutexW FixtureUnnamedLogMutex
#define RegCreateKeyExW FixtureRefuseKeyCreation
#define RegOpenKeyExW FixtureRefuseKeyOpen
#define RegGetValueW FixtureRefuseValueRead
#define RegDeleteTreeW FixtureRefuseRegistryRemoval
#define RegDeleteKeyW FixtureRefuseRegistryRemoval
#define RegDeleteValueW FixtureRefuseRegistryRemoval
#define CreateProcessW FixtureRefuseProcess
#define ShellExecuteW FixtureRefuseShellOpen
#define GetFileAttributesW FixtureRemovalAttributes
#define FindFirstFileExW FixtureRemovalListing
#define FindClose FixtureRemovalListingClose
#define SHFileOperationW FixtureRemovalShell
#define RemoveDirectoryW FixtureLinkRemoval
#define SHGetKnownFolderPath FixtureNoKnownFolder
#define g_hInst TestedUtil_Instance
#define Util_KnownFolder TestedUtil_KnownFolder
#define Util_AppData TestedUtil_AppData
#define Util_LocalAppData TestedUtil_LocalAppData
#define Util_SelfExe TestedUtil_SelfExe
#define Util_InstallDir TestedUtil_InstallDir
#define Util_InstallExe TestedUtil_InstallExe
#define Util_SetStateDir TestedUtil_SetStateDir
#define Util_StateDir TestedUtil_StateDir
#define Util_FileExists TestedUtil_FileExists
#define Util_DirExists TestedUtil_DirExists
#define Util_QueryPath TestedUtil_QueryPath
#define Util_ExistingDir TestedUtil_ExistingDir
#define Util_EnsureDir TestedUtil_EnsureDir
#define Util_RegGetString TestedUtil_RegGetString
#define Util_RegSetString TestedUtil_RegSetString
#define Util_RegSetStringIfDifferent TestedUtil_RegSetStringIfDifferent
#define Util_RegGetDword TestedUtil_RegGetDword
#define Util_RegSetDword TestedUtil_RegSetDword
#define Util_RegKeyExists TestedUtil_RegKeyExists
#define Util_RegValueExists TestedUtil_RegValueExists
#define Util_RegDeleteValue TestedUtil_RegDeleteValue
#define Util_RegDeleteTree TestedUtil_RegDeleteTree
#define Util_LocalNowTicks TestedUtil_LocalNowTicks
#define Util_UnixTimeMs TestedUtil_UnixTimeMs
#define Util_Log TestedUtil_Log
#define Util_OpenUrl TestedUtil_OpenUrl
#define Util_Spawn TestedUtil_Spawn
#define Util_RuntimeClass TestedUtil_RuntimeClass
#define Util_IsDirectoryLink TestedUtil_IsDirectoryLink
#define Util_FitsRecycleBin TestedUtil_FitsRecycleBin
#define Util_Recycle TestedUtil_Recycle
#define Util_ReadFile TestedUtil_ReadFile
#define Util_ReadStart TestedUtil_ReadStart
#define Util_SaveFile TestedUtil_SaveFile
#define Util_WriteWhole TestedUtil_WriteWhole
#define FindWindowExW FixtureTaskbarWindows
#define Util_Taskbar TestedUtil_Taskbar
#define Util_Lock TestedUtil_Lock
#define Util_Unlock TestedUtil_Unlock
#define Util_FileTimeMs TestedUtil_FileTimeMs
#define Util_ExtendedPath TestedUtil_ExtendedPath
#define Util_FindFiles TestedUtil_FindFiles
#include "../src/util.c"
#undef CreateMutexW
#undef RegCreateKeyExW
#undef RegOpenKeyExW
#undef RegGetValueW
#undef RegDeleteTreeW
#undef RegDeleteKeyW
#undef RegDeleteValueW
#undef CreateProcessW
#undef ShellExecuteW
#undef GetFileAttributesW
#undef FindFirstFileExW
#undef FindClose
#undef SHFileOperationW
#undef RemoveDirectoryW
#undef SHGetKnownFolderPath
#undef g_hInst
#undef Util_KnownFolder
#undef Util_AppData
#undef Util_LocalAppData
#undef Util_SelfExe
#undef Util_InstallDir
#undef Util_InstallExe
#undef Util_SetStateDir
#undef Util_StateDir
#undef Util_FileExists
#undef Util_DirExists
#undef Util_QueryPath
#undef Util_ExistingDir
#undef Util_EnsureDir
#undef Util_RegGetString
#undef Util_RegSetString
#undef Util_RegSetStringIfDifferent
#undef Util_RegGetDword
#undef Util_RegSetDword
#undef Util_RegKeyExists
#undef Util_RegValueExists
#undef Util_RegDeleteValue
#undef Util_RegDeleteTree
#undef Util_LocalNowTicks
#undef Util_UnixTimeMs
#undef Util_Log
#undef Util_OpenUrl
#undef Util_Spawn
#undef Util_RuntimeClass
#undef Util_IsDirectoryLink
#undef Util_FitsRecycleBin
#undef Util_Recycle
#undef Util_ReadFile
#undef Util_ReadStart
#undef Util_SaveFile
#undef Util_WriteWhole
#undef FindWindowExW
#undef Util_Taskbar
#undef Util_Lock
#undef Util_Unlock
#undef Util_FileTimeMs
#undef Util_ExtendedPath
#undef Util_FindFiles

static void CheckTaskbarWindow(void)
{
    g_taskbarRuns = TRUE;
    Check("another program's window of the taskbar's class is not taken for the taskbar", TestedUtil_Taskbar() == REAL_TASKBAR);
    g_taskbarRuns = FALSE;
    Check("nor when there is no taskbar", TestedUtil_Taskbar() == NULL);
}

/* The program's own Util_EnsureDir, linked from util.c. */
static void CheckEnsureDir(void)
{
    WCHAR path[MAX_PATH];
    HANDLE file;
    if (!Prepared("make a private folder path", JoinPath(g_root, L"directory", path, ARRAYSIZE(path)))) return;
    Check("EnsureDir creates a missing folder", Util_EnsureDir(path) && Util_DirExists(path));
    Check("EnsureDir accepts an existing folder", Util_EnsureDir(path));
    if (!Prepared("remove the private folder", RemoveDirectoryW(path))) return;
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (!Prepared("create a file where the folder was", file != INVALID_HANDLE_VALUE)) return;
    CloseHandle(file);
    Check("EnsureDir refuses an existing file", !Util_EnsureDir(path));
}

static void ResetRemoval(DWORD errorBefore, DWORD errorAfter, int shellCode, BOOL aborted)
{
    g_removalErrorBefore = errorBefore;
    g_removalErrorAfter = errorAfter;
    g_removalShellCode = shellCode;
    g_removalAborted = aborted;
    g_secondRemovalErrorBefore = ERROR_FILE_NOT_FOUND;
    g_removalAttributes = FILE_ATTRIBUTE_NORMAL;
    g_removalReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    g_removalShellRan = g_linkRemovalFails = FALSE;
    g_removalShellCalls = g_linkRemovals = 0;
}

/* A path of exactly `length` characters (less than `cch`) under the made-up removal folder. */
static void MakePathOfLength(WCHAR *out, size_t cch, size_t length)
{
    size_t prefix;
    StringCchCopyW(out, cch, L"C:\\private-fixture\\");
    prefix = wcslen(out);
    wmemset(out + prefix, L'x', length - prefix);
    out[length] = 0;
}

/* The Recycle Bin takes no path of MAX_PATH characters or more, nor the \\?\
 * form: such a path fails the whole removal before anything is removed. */
static void CheckRecycleBinPaths(void)
{
    WCHAR tooLong[MAX_PATH + 1], longest[MAX_PATH];
    const WCHAR *withTooLong[2], *withExtended[2], *alone[1];
    MakePathOfLength(tooLong, ARRAYSIZE(tooLong), MAX_PATH);
    MakePathOfLength(longest, ARRAYSIZE(longest), MAX_PATH - 1);
    withTooLong[0] = withExtended[0] = REMOVED_PATH;
    withTooLong[1] = tooLong;
    withExtended[1] = L"\\\\?\\C:\\private-fixture\\extended";
    ResetRemoval(0, ERROR_FILE_NOT_FOUND, 0, FALSE);
    g_removalAttributes = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
    Check("a path of MAX_PATH characters fails the removal before any link or file is removed",
          TestedUtil_Recycle(NULL, withTooLong, ARRAYSIZE(withTooLong)) == REMOVE_FAILED && g_linkRemovals == 0 &&
          g_removalShellCalls == 0);
    Check("a \\\\?\\ path fails the removal before any link or file is removed",
          TestedUtil_Recycle(NULL, withExtended, ARRAYSIZE(withExtended)) == REMOVE_FAILED && g_linkRemovals == 0 &&
          g_removalShellCalls == 0);
    ResetRemoval(0, ERROR_FILE_NOT_FOUND, 0, FALSE);
    alone[0] = longest;
    Check("a path of MAX_PATH - 1 characters still goes to the Recycle Bin",
          TestedUtil_Recycle(NULL, alone, ARRAYSIZE(alone)) == REMOVE_DONE && g_removalShellCalls == 1);
}

typedef struct RemovalCase {
    const char  *name;
    DWORD        errorBefore, errorAfter;
    int          shellCode;
    BOOL         aborted;
    RemoveResult expected;
    int          shellCalls;
} RemovalCase;

static void CheckRecycleResults(void)
{
    static const RemovalCase cases[] = {
        { "already gone", ERROR_FILE_NOT_FOUND, 0, 0, FALSE, REMOVE_DONE, 0 },
        { "denied before", ERROR_ACCESS_DENIED, 0, 0, FALSE, REMOVE_FAILED, 0 },
        { "share unreachable before", ERROR_BAD_NETPATH, 0, 0, FALSE, REMOVE_FAILED, 0 },
        { "shell error, file gone", 0, ERROR_FILE_NOT_FOUND, ERROR_ACCESS_DENIED, FALSE, REMOVE_FAILED, 1 },
        { "denied after", 0, ERROR_ACCESS_DENIED, 0, FALSE, REMOVE_FAILED, 1 },
        { "share unreachable after", 0, ERROR_BAD_NETPATH, 0, FALSE, REMOVE_FAILED, 1 },
        { "removed", 0, ERROR_FILE_NOT_FOUND, 0, FALSE, REMOVE_DONE, 1 },
        { "removed with its folder", 0, ERROR_PATH_NOT_FOUND, 0, FALSE, REMOVE_DONE, 1 },
        { "still there", 0, 0, 0, FALSE, REMOVE_FAILED, 1 },
        { "cancelled", 0, ERROR_FILE_NOT_FOUND, ERROR_CANCELLED, FALSE, REMOVE_CANCELLED, 1 },
        { "aborted", 0, ERROR_FILE_NOT_FOUND, 0, TRUE, REMOVE_CANCELLED, 1 }
    };
    static const DWORD kLinkTags[] = { IO_REPARSE_TAG_MOUNT_POINT, IO_REPARSE_TAG_SYMLINK };
    static const char *const kLinkTagNames[] = { "junction", "directory symlink" };
    static const struct { const char *name; int shellCode; RemoveResult expected; } kLinkWithFile[] = {
        { "cancelled", ERROR_CANCELLED, REMOVE_CANCELLED },
        { "failed", ERROR_ACCESS_DENIED, REMOVE_FAILED },
        { "done", 0, REMOVE_DONE }
    };
    const WCHAR *path = REMOVED_PATH;
    const WCHAR *const both[] = { REMOVED_PATH, SECOND_REMOVED_PATH };
    size_t i;
    for (i = 0; i < ARRAYSIZE(cases); i++) {
        ResetRemoval(cases[i].errorBefore, cases[i].errorAfter, cases[i].shellCode, cases[i].aborted);
        CheckFor("a removal reports what is left, never success over a failure", cases[i].name,
                 TestedUtil_Recycle(NULL, &path, 1) == cases[i].expected && g_removalShellCalls == cases[i].shellCalls);
    }
    ResetRemoval(0, ERROR_FILE_NOT_FOUND, 0, FALSE);
    g_removalAttributes = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
    g_secondRemovalErrorBefore = ERROR_BAD_NETPATH;
    Check("one unreachable path stops a removal before any link or file is removed",
          TestedUtil_Recycle(NULL, both, ARRAYSIZE(both)) == REMOVE_FAILED && g_linkRemovals == 0 && g_removalShellCalls == 0);
    for (i = 0; i < ARRAYSIZE(kLinkTags); i++) {
        ResetRemoval(0, ERROR_FILE_NOT_FOUND, 0, FALSE);
        g_removalAttributes = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
        g_removalReparseTag = kLinkTags[i];
        CheckFor("a folder link is removed as a link, never through the shell", kLinkTagNames[i],
                 TestedUtil_Recycle(NULL, &path, 1) == REMOVE_DONE && g_linkRemovals == 1 && g_removalShellCalls == 0);
        g_linkRemovalFails = TRUE;
        CheckFor("a folder link that cannot be removed fails the removal", kLinkTagNames[i],
                 TestedUtil_Recycle(NULL, &path, 1) == REMOVE_FAILED && g_removalShellCalls == 0);
    }
    ResetRemoval(0, ERROR_FILE_NOT_FOUND, 0, FALSE);
    g_removalAttributes = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
    g_removalReparseTag = IO_REPARSE_TAG_CLOUD;
    Check("a cloud placeholder folder goes to the Recycle Bin as a folder",
          TestedUtil_Recycle(NULL, &path, 1) == REMOVE_DONE && g_linkRemovals == 0 && g_removalShellCalls == 1);
    /* A folder link and a file at once: the link goes once the file is in the bin. */
    for (i = 0; i < ARRAYSIZE(kLinkWithFile); i++) {
        ResetRemoval(0, 0, kLinkWithFile[i].shellCode, FALSE);
        g_removalAttributes = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
        g_secondRemovalErrorBefore = 0;
        CheckFor("a folder link is removed only once the rest of its removal is in the Recycle Bin", kLinkWithFile[i].name,
                 TestedUtil_Recycle(NULL, both, ARRAYSIZE(both)) == kLinkWithFile[i].expected && g_removalShellCalls == 1 &&
                 g_linkRemovals == (kLinkWithFile[i].expected == REMOVE_DONE ? 1 : 0));
    }
    CheckRecycleBinPaths();
    ResetRemoval(0, 0, 0, FALSE);
}

/* ------------------------------------------------------------- profiles.c */

static RemoveResult g_failingLocationResult;
static int g_locationRemovals, g_failingLocation, g_localAppDataLength;
static int g_profileStartsAfterLocations = -1;
static BOOL g_claudePackageInstalled, g_roamingMissing, g_localMissing;

static BOOL FixtureProfileStartsRunning(const Profile *profile)
{
    (void)profile;
    return g_profileStartsAfterLocations >= 0 && g_locationRemovals >= g_profileStartsAfterLocations;
}

static PathState FixtureProfilePathPresent(const WCHAR *path, DWORD *attributes)
{
    (void)path;
    if (attributes) *attributes = FILE_ATTRIBUTE_DIRECTORY;
    return PATH_PRESENT;
}

static BOOL FixtureProfileRoaming(WCHAR *out, size_t cch)
{
    return !g_roamingMissing && SUCCEEDED(StringCchCopyW(out, cch, L"C:\\private-fixture\\roaming"));
}

/* g_localAppDataLength: a path of that many characters, to overflow what is built on it. */
static BOOL FixtureProfileLocal(WCHAR *out, size_t cch)
{
    if (g_localMissing) return FALSE;
    if (g_localAppDataLength) {
        if ((size_t)g_localAppDataLength >= cch) return FALSE;
        wmemset(out, L'x', (size_t)g_localAppDataLength);
        out[g_localAppDataLength] = 0;
        return TRUE;
    }
    return SUCCEEDED(StringCchCopyW(out, cch, L"C:\\private-fixture\\local"));
}

static BOOL FixtureProfileFolderExists(const WCHAR *path)
{
    (void)path;
    return TRUE;
}

static BOOL FixtureProfilePackage(ClaudePackage *package)
{
    ZeroMemory(package, sizeof *package);
    StringCchCopyW(package->family, ARRAYSIZE(package->family), L"Fixture_package");
    return g_claudePackageInstalled;
}

static void FixtureForgetProfileMenu(const WCHAR *folder) { (void)folder; }

static RemoveResult FixtureRecycleLocation(HWND owner, const WCHAR *const *paths, int count)
{
    (void)owner; (void)paths; (void)count;
    return ++g_locationRemovals == g_failingLocation ? g_failingLocationResult : REMOVE_DONE;
}

#define Util_QueryPath FixtureProfilePathPresent
#define Util_AppData FixtureProfileRoaming
#define Util_LocalAppData FixtureProfileLocal
#define Util_DirExists FixtureProfileFolderExists
#define Util_Recycle FixtureRecycleLocation
#define Util_Log FixtureLog
#define Claude_FindPackage FixtureProfilePackage
#define Claude_IsRunning FixtureProfileStartsRunning
#define Util_RegGetString FixtureNoRegistryString
#define Util_RegGetDword FixtureNoRegistryNumber
#define Util_RegSetString FixtureRefuseRegistryString
#define Util_RegSetDword FixtureRefuseRegistryNumber
#define Util_RegDeleteTree FixtureRefuseRegistryTreeRemoval
#define Util_RegDeleteValue FixtureRefuseRegistryValueRemoval
#define Util_RegKeyExists FixtureNoRegistryKey
#define RegOpenKeyExW FixtureRefuseKeyOpen
#define Install_IsRegistered FixtureNotRegistered
#define Shortcut_RemoveOurs FixtureKeepShortcuts
#define Icons_DeleteStale FixtureKeepIcons
#define Recent_Forget FixtureForgetProfileMenu
#define SessionStore_PendingPath FixtureNoPendingPath
#define Profiles_ResolveStorage TestedProfiles_ResolveStorage
#define Profiles_Load TestedProfiles_Load
#define Profiles_Find TestedProfiles_Find
#define Profiles_Names TestedProfiles_Names
#define Profiles_DefaultIndex TestedProfiles_DefaultIndex
#define Profiles_Create TestedProfiles_Create
#define Profiles_Update TestedProfiles_Update
#define Profiles_SetDefault TestedProfiles_SetDefault
#define Profiles_IsLinked TestedProfiles_IsLinked
#define Profiles_LinkTarget TestedProfiles_LinkTarget
#define Profiles_ShownFolder TestedProfiles_ShownFolder
#define Profiles_RecycleData TestedProfiles_RecycleData
#define Profiles_Delete TestedProfiles_Delete
/* Profiles_Load calls it before its definition. */
int TestedProfiles_Find(const ProfileList *list, const WCHAR *folder);
#include "../src/profiles.c"
#undef Util_QueryPath
#undef Util_AppData
#undef Util_LocalAppData
#undef Util_DirExists
#undef Util_Recycle
#undef Util_Log
#undef Claude_FindPackage
#undef Claude_IsRunning
#undef Util_RegGetString
#undef Util_RegGetDword
#undef Util_RegSetString
#undef Util_RegSetDword
#undef Util_RegDeleteTree
#undef Util_RegDeleteValue
#undef Util_RegKeyExists
#undef RegOpenKeyExW
#undef Install_IsRegistered
#undef Shortcut_RemoveOurs
#undef Icons_DeleteStale
#undef Recent_Forget
#undef SessionStore_PendingPath
#undef Profiles_ResolveStorage
#undef Profiles_Load
#undef Profiles_Find
#undef Profiles_Names
#undef Profiles_DefaultIndex
#undef Profiles_Create
#undef Profiles_Update
#undef Profiles_SetDefault
#undef Profiles_IsLinked
#undef Profiles_LinkTarget
#undef Profiles_ShownFolder
#undef Profiles_RecycleData
#undef Profiles_Delete

/* The locations of a profile's data, removed in turn: its folder and "<folder>-Data" in
 * %LOCALAPPDATA%, then the data folder; with Claude installed, each of the first two
 * also in the package's LocalCache\\Local, and its LocalCache\\Roaming copy before
 * the data folder. */
#define LOCATIONS_WITHOUT_PACKAGE 3
#define LOCATIONS_WITH_PACKAGE    6
/* A %LOCALAPPDATA% of this many characters leaves room for "\\<folder>-Data", not
 * for the package cache paths built on it. */
#define LOCAL_PATH_ROOM_FOR_LOCAL_COPIES_ONLY 220

static RemoveResult RecycleFixtureProfile(const Profile *profile)
{
    g_locationRemovals = 0;
    return TestedProfiles_RecycleData(NULL, profile);
}

static void CheckProfileRemovalErrors(void)
{
    static const RemoveResult failures[] = { REMOVE_FAILED, REMOVE_CANCELLED };
    Profile profile;
    char which[96];
    int package, locations, failing;
    size_t failure;
    ZeroMemory(&profile, sizeof profile);
    StringCchCopyW(profile.folder, ARRAYSIZE(profile.folder), L"Claude-private-fixture");
    StringCchCopyW(profile.dataDir, ARRAYSIZE(profile.dataDir), L"C:\\private-fixture\\roaming\\Claude-private-fixture");
    for (package = 0; package < 2; package++) {
        g_claudePackageInstalled = package != 0;
        locations = g_claudePackageInstalled ? LOCATIONS_WITH_PACKAGE : LOCATIONS_WITHOUT_PACKAGE;
        g_failingLocation = 0;
        CheckFor("a complete removal visits every location of the profile", package ? "Claude installed" : "Claude missing",
                 RecycleFixtureProfile(&profile) == REMOVE_DONE && g_locationRemovals == locations);
        for (failing = 1; failing <= locations; failing++) {
            for (failure = 0; failure < ARRAYSIZE(failures); failure++) {
                g_failingLocationResult = failures[failure];
                g_failingLocation = failing;
                StringCchPrintfA(which, ARRAYSIZE(which), "%s, location %d of %d %s", package ? "Claude installed" : "Claude missing",
                                 failing, locations, failures[failure] == REMOVE_FAILED ? "failed" : "cancelled");
                CheckFor("a location that fails or is cancelled stops the removal and is reported", which,
                         RecycleFixtureProfile(&profile) == failures[failure] && g_locationRemovals == failing);
            }
        }
    }
    g_failingLocation = 0;
    g_roamingMissing = TRUE;
    Check("an unavailable Roaming folder fails before anything is removed",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 0);
    g_roamingMissing = FALSE;
    g_localMissing = TRUE;
    Check("an unavailable Local folder cannot report a complete removal",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 0);
    g_localMissing = FALSE;
    g_localAppDataLength = MAX_PATH - 1;
    Check("a Local path too long to build cannot be skipped silently",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 0);
    g_claudePackageInstalled = TRUE;
    g_localAppDataLength = LOCAL_PATH_ROOM_FOR_LOCAL_COPIES_ONLY;
    Check("a package cache path too long to build is reported",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 1);
    g_localAppDataLength = 0;
    g_profileStartsAfterLocations = 0;
    Check("a profile found running is refused before any of its data is removed",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 0);
    g_profileStartsAfterLocations = 1;
    Check("a profile that starts during its removal keeps the locations not yet removed",
          RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 1);
    g_profileStartsAfterLocations = -1;
    profile.isStock = TRUE;
    Check("the stock profile's data is never removed", RecycleFixtureProfile(&profile) == REMOVE_FAILED && g_locationRemovals == 0);
}

/* ------------------------------------------------------------------- main */

static BOOL CreatePrivateRoot(void)
{
    WCHAR temp[MAX_PATH];
    DWORD length = GetTempPathW(ARRAYSIZE(temp), temp);
    return length && length < ARRAYSIZE(temp) &&
           SUCCEEDED(StringCchPrintfW(g_root, ARRAYSIZE(g_root), L"%sProfilesPlatform-%lu-%llu", temp, GetCurrentProcessId(),
                                      GetTickCount64())) &&
           CreateDirectoryW(g_root, NULL);
}

int wmain(int argc, WCHAR **argv)
{
    const char *setupFailure = NULL;
    DWORD setupError;
    BOOL rootCreated;
    /* The update checks start a copy of this exe as the downloaded release. */
    if (argc == 2 && wcscmp(argv[1], L"--install") == 0) return 0;
    /* Others are stand-ins for a process of Claude's (CheckStartsAgain), until the check ends them. */
    if (argc > 2 && (wcscmp(argv[1], STAND_IN_ARGUMENT) == 0 || wcscmp(argv[2], STAND_IN_ARGUMENT) == 0)) {
        Sleep(STAND_IN_LIFETIME_MS);
        return 0;
    }
    rootCreated = CreatePrivateRoot();
    if (!rootCreated)
        setupFailure = "no private folder could be created in %TEMP%";
    else if (!JoinPath(g_root, L"state", g_stateDir, ARRAYSIZE(g_stateDir)) || !CreateDirectoryW(g_stateDir, NULL))
        setupFailure = "the private state folder could not be created";
    else if (!TestedUpdate_DownloadPath(g_downloadFile, ARRAYSIZE(g_downloadFile)))
        setupFailure = "the private download path could not be made";
    if (setupFailure) {
        setupError = GetLastError();
        printf("Platform tests could not start: %s (error %lu).\n", setupFailure, setupError);
        if (rootCreated) RemovePrivateTree(g_root);
        return 1;
    }
    /* Whatever the program's own code logs goes to the private folder. */
    Util_SetStateDir(g_stateDir);

    CheckReleaseTags();
    CheckUpdateJobs();
    CheckCacheLifecycle();
    CheckDownloadVerification();
    CheckReleaseRequests();
    CheckDownloadRequests();
    if (PrepareInstallFixture()) {
        CheckInstallRefusals();
        CheckAtomicInstall();
        CheckInstallRegistration();
        CheckInstalledManagerStart();
        CheckLanguageApplied();
        CheckUninstall();
        CheckCleanupAfterExit();
    }
    EndInstallFixture();
    CheckShortcutNotices();
    CheckShortcutAnnouncement();
    CheckWatcherStops();
    CheckWatcherLife();
    CheckLateDownloads();
    CheckDownloadOutcomes();
    CheckStartupResults();
    CheckOpenDuringUpdate();
    CheckLauncherWatchers();
    CheckRouteTargets();
    CheckRouteNarrowed();
    CheckRouteDuringUpdate();
    CheckUpdateWatch();
    CheckMainKeptClosed();
    CheckRouteFailures();
    CheckLauncherRun();
    CheckNotificationClicks();
    CheckNotificationClass();
    CheckNotificationRegistration();
    CheckTaskbarWindow();
    CheckEnsureDir();
    CheckRecycleResults();
    CheckProfileRemovalErrors();

    Check("the private folder is removed", RemovePrivateTree(g_root));
    printf("Platform tests: %d checks, %d failure(s).\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
