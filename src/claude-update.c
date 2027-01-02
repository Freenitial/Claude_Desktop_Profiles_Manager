/*
 * An update of Claude, step by step.
 *
 * Windows begins it, closes every Claude (up to 45 s: Cowork's service takes
 * its time), replaces the package, then lets the new version start, and tells
 * programs each step (PackageCatalog). A start in between does harm: until
 * the last Claude has closed it brings the old version back, which Windows
 * ends by force 30 s later; after that it fails, and holds the update back by
 * some 2 s (all measured). So a start waits for the end.
 *
 * Then Windows starts Claude once, as Claude's updater asked it to, without
 * saying for which profile: that is Main, even when it was closed.
 */
#include "app.h"
#include <roapi.h>
#include <winstring.h>
#include <windows.applicationmodel.h>

typedef __x_ABI_CWindows_CApplicationModel_CIPackage                   Package;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageId                 PackageId;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageCatalog            PackageCatalog;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageCatalogStatics     PackageCatalogClass;
typedef __x_ABI_CWindows_CApplicationModel_CIPackageUpdatingEventArgs  PackageUpdate;
typedef __FITypedEventHandler_2_Windows__CApplicationModel__CPackageCatalog_Windows__CApplicationModel__CPackageUpdatingEventArgs     UpdateHandler;
typedef __FITypedEventHandler_2_Windows__CApplicationModel__CPackageCatalog_Windows__CApplicationModel__CPackageUpdatingEventArgsVtbl UpdateHandlerVtbl;

/* The SDK only declares these interfaces' ids for C. */
static const IID kPackageCatalogClass = { 0xa18c9696, 0xe65b, 0x4634, { 0xba, 0x21, 0x5e, 0x63, 0xeb, 0x72, 0x44, 0xa7 } };
static const IID kUpdateHandler = { 0xc23e15f6, 0xc618, 0x522a, { 0x82, 0xab, 0x4f, 0xab, 0x36, 0x66, 0x5c, 0xe5 } };

/* There while a watcher holds starts back, set when it no longer does. */
#define HELD_EVENT     L"Local\\ClaudeDesktopProfilesManager.HeldForClaudeUpdate"
/* Claude is closed within seconds of an update's first step. A step older than
 * this is a download's, which has no end. */
#define STEP_RECENT_MS 60000

static HANDLE g_ended;                       /* set each time an update of Claude ends; kept, as a call can still be under way */
static volatile LONGLONG g_lastStep;         /* when Windows told the last step of an update that has not ended, 0 for none */
static PackageCatalog *g_catalog;            /* while updates are watched */
static EventRegistrationToken g_registration;
static HANDLE g_held;                        /* in the watcher that holds starts back */

static BOOL IsOfClaude(PackageUpdate *update)
{
    Package *package = NULL;
    PackageId *id = NULL;
    HSTRING name = NULL;
    const BOOL isClaude = SUCCEEDED(update->lpVtbl->get_TargetPackage(update, &package)) && package &&
                          SUCCEEDED(package->lpVtbl->get_Id(package, &id)) && id && SUCCEEDED(id->lpVtbl->get_FullName(id, &name)) &&
                          Core_NamesClaudePackage(WindowsGetStringRawBuffer(name, NULL));
    WindowsDeleteString(name);
    if (id) id->lpVtbl->Release(id);
    if (package) package->lpVtbl->Release(package);
    return isClaude;
}

/* Agile: Windows calls it on a thread of its own, whatever this one does. */
static HRESULT STDMETHODCALLTYPE UpdateQuery(UpdateHandler *This, REFIID iid, void **out)
{
    const BOOL known = IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IAgileObject) || IsEqualIID(iid, &kUpdateHandler);
    *out = known ? This : NULL;
    return known ? S_OK : E_NOINTERFACE;
}

/* The handler is static. */
static ULONG STDMETHODCALLTYPE UpdateReference(UpdateHandler *This)
{
    (void)This;
    return 1;
}

/* Windows tells the steps of every package's update; the last one comes when
 * it is done, or has failed. */
static HRESULT STDMETHODCALLTYPE UpdateStep(UpdateHandler *This, PackageCatalog *catalog, PackageUpdate *update)
{
    boolean last = FALSE;
    (void)This; (void)catalog;
    if (!IsOfClaude(update)) return S_OK;
    if (FAILED(update->lpVtbl->get_IsComplete(update, &last))) last = FALSE;
    InterlockedExchange64(&g_lastStep, last ? 0 : (LONGLONG)GetTickCount64());
    if (last) SetEvent(g_ended);
    return S_OK;
}

static UpdateHandlerVtbl g_updateVtbl = { UpdateQuery, UpdateReference, UpdateReference, UpdateStep };
static UpdateHandler g_updateHandler = { &g_updateVtbl };

static HRESULT WatchCatalog(void)
{
    PackageCatalogClass *catalogs = NULL;
    HRESULT hr = Util_RuntimeClass(RuntimeClass_Windows_ApplicationModel_PackageCatalog, &kPackageCatalogClass, (void **)&catalogs);
    if (SUCCEEDED(hr)) hr = catalogs->lpVtbl->OpenForCurrentUser(catalogs, &g_catalog);
    if (SUCCEEDED(hr) && FAILED(hr = g_catalog->lpVtbl->add_PackageUpdating(g_catalog, &g_updateHandler, &g_registration))) {
        g_catalog->lpVtbl->Release(g_catalog);
        g_catalog = NULL;
    }
    if (catalogs) catalogs->lpVtbl->Release(catalogs);
    return hr;
}

/* An event set each time Windows ends an update of Claude from now on, until
 * ClaudeUpdate_StopWatching; the caller does not close it. NULL when Windows
 * cannot tell. Asked for again, it forgets the ends before. */
HANDLE ClaudeUpdate_Watch(void)
{
    HRESULT hr = S_OK;
    if (!g_ended && (g_ended = CreateEventW(NULL, FALSE, FALSE, NULL)) == NULL) hr = HRESULT_FROM_WIN32(GetLastError());
    if (SUCCEEDED(hr)) {
        ResetEvent(g_ended);
        if (!g_catalog) hr = WatchCatalog();
    }
    if (SUCCEEDED(hr)) return g_ended;
    Util_Log(L"the updates of Claude cannot be followed (0x%08lX)", (unsigned long)hr);
    return NULL;
}

void ClaudeUpdate_StopWatching(void)
{
    if (!g_catalog) return;
    g_catalog->lpVtbl->remove_PackageUpdating(g_catalog, g_registration);
    g_catalog->lpVtbl->Release(g_catalog);
    g_catalog = NULL;
}

/* Windows has begun an update of Claude and not ended it, as far as a process
 * that watches them knows. */
BOOL ClaudeUpdate_IsUnderWay(void)
{
    const LONGLONG step = InterlockedCompareExchange64(&g_lastStep, 0, 0);
    return step && GetTickCount64() - (ULONGLONG)step <= STEP_RECENT_MS;
}

/* In the watcher of a profile that has closed for an update: while Windows
 * does one, a profile opened from now on (Launcher_Open) waits... */
void ClaudeUpdate_HoldStarts(void)
{
    if (!g_held && ClaudeUpdate_IsUnderWay()) g_held = CreateEventW(NULL, TRUE, FALSE, HELD_EVENT);
}

/* ...until this. */
void ClaudeUpdate_ReleaseStarts(void)
{
    if (!g_held) return;
    SetEvent(g_held);
    CloseHandle(g_held);
    g_held = NULL;
}

/* What a start waits for, NULL when none is held back. The caller closes it. */
HANDLE ClaudeUpdate_HeldUntil(void)
{
    HANDLE held = OpenEventW(SYNCHRONIZE, FALSE, HELD_EVENT);
    if (held && WaitForSingleObject(held, 0) == WAIT_OBJECT_0) {
        CloseHandle(held);
        held = NULL;
    }
    return held;
}

/* ------------------------------------------- Main, closed before an update */

#define PLACE_MUTEX   L"Local\\ClaudeDesktopProfilesManager.MainKeptClosed"
#define PLACE_KEPT_MS 180000   /* the update ends within 2 min, and Windows starts Claude within one more */

/* The place of a Claude that runs, as a second one looks for it: a window
 * named after its data folder, and a lock file in it. The second one sends the
 * window its command line and ends when the answer is TRUE. Refused, it looks
 * again, finds neither and starts. */
static Profile g_stock;                                /* Main, while its place is kept */
static HANDLE g_placeMutex, g_placeLock = INVALID_HANDLE_VALUE;   /* one process keeps it */
static HANDLE g_sentAway, g_sentAwayWait;              /* the Claude it was kept from, looked at until it ends */

static void GiveLockBack(void)
{
    if (g_placeLock != INVALID_HANDLE_VALUE) CloseHandle(g_placeLock);   /* Windows deletes the file */
    g_placeLock = INVALID_HANDLE_VALUE;
}

static void ForgetSentAway(void)
{
    if (g_sentAwayWait) UnregisterWaitEx(g_sentAwayWait, INVALID_HANDLE_VALUE);
    if (g_sentAway) CloseHandle(g_sentAway);
    g_sentAway = g_sentAwayWait = NULL;
}

static void CALLBACK SentAwayEnded(void *window, BOOLEAN timedOut)
{
    (void)timedOut;
    PostMessageW((HWND)window, WM_CLOSE, 0, 0);
}

static LRESULT CALLBACK PlaceProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_COPYDATA:
        ForgetSentAway();
        if ((g_sentAway = Claude_StartedByWindows(&g_stock)) != NULL) {
            Util_Log(L"%s stays closed: Windows was opening it after the Claude update", g_stock.folder);
            /* It still looks at the lock file before it ends. */
            RegisterWaitForSingleObject(&g_sentAwayWait, g_sentAway, SentAwayEnded, window, INFINITE, WT_EXECUTEONLYONCE);
            return TRUE;
        }
        Util_Log(L"%s opens: it was asked for", g_stock.folder);
        GiveLockBack();
        SetWindowTextW(window, L"");   /* at once, as it looks again */
        PostMessageW(window, WM_CLOSE, 0, 0);
        return FALSE;
    case WM_TIMER:
        DestroyWindow(window);
        return 0;
    case WM_NCDESTROY:
        RemovePropW(window, CLAUDE_PLACE_KEPT);
        ForgetSentAway();
        GiveLockBack();
        CloseHandle(g_placeMutex);
        g_placeMutex = NULL;
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

static HWND TakePlace(const Profile *stock)
{
    WCHAR path[MAX_PATH];
    WNDCLASSW windowClass = { 0 };
    HWND window;
    if (!stock->storageDir[0] || FAILED(StringCchPrintfW(path, ARRAYSIZE(path), L"%s\\" CLAUDE_LOCK_FILE, stock->storageDir))) return NULL;
    windowClass.lpfnWndProc = PlaceProc;
    windowClass.hInstance = GetModuleHandleW(NULL);
    windowClass.lpszClassName = L"Chrome_MessageWindow";
    RegisterClassW(&windowClass);   /* it stays from one update to the next */
    window = CreateWindowExW(0, windowClass.lpszClassName, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, windowClass.hInstance, NULL);
    if (!window) return NULL;
    /* Opened as Claude does, which a Claude that runs refuses; the folder is
     * never made. The window is marked before it is named: this program does
     * not take it for a Claude. Run as administrator, it would not hear the
     * Claude that asks. */
    g_placeLock = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (g_placeLock != INVALID_HANDLE_VALUE && SetPropW(window, CLAUDE_PLACE_KEPT, window) &&
        ChangeWindowMessageFilterEx(window, WM_COPYDATA, MSGFLT_ALLOW, NULL) && SetTimer(window, 1, PLACE_KEPT_MS, NULL) &&
        SetWindowTextW(window, stock->dataDir))
        return window;
    DestroyWindow(window);
    return NULL;
}

/* In the watcher of another profile, closed for an update that Main was not
 * open for: the Claude that Windows alone starts for Main ends before it shows
 * anything. Any other opens as usual. The caller pumps messages. */
void ClaudeUpdate_KeepMainClosed(const ClaudePackage *pkg, const Profile *stock)
{
    if (g_placeMutex || Claude_IsRunning(stock) || Claude_ClosedForUpdate(pkg, stock)) return;
    g_placeMutex = CreateMutexW(NULL, FALSE, PLACE_MUTEX);
    if (g_placeMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_placeMutex);
        g_placeMutex = NULL;
    }
    if (!g_placeMutex) return;
    g_stock = *stock;
    if (TakePlace(stock)) return;
    Util_Log(L"%s cannot be kept closed after the Claude update", stock->folder);
    if (g_placeMutex) CloseHandle(g_placeMutex);
    g_placeMutex = NULL;
}
