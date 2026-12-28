/*
 * Per-profile taskbar buttons (part of the Taskbar Module: see LICENSE).
 *
 * Every Claude window carries Claude's package identity, so the taskbar puts
 * all profiles under one Claude button. The watcher (--watch <folder>), started
 * when Claude Desktop Profiles Manager opens a profile, gives that profile's
 * windows, through their shell property store, the AppUserModelID its
 * shortcuts carry with a relaunch command, name and badged icon: they get their
 * own button, and pinning it pins the profile. It colors the profile's
 * notification-area icon (tray.c), acts only on events, exits with Claude, and
 * after a Claude update opens the profile again (docs/HOW-IT-WORKS.md). A
 * profile opened again while its watcher is ending goes to that watcher. At
 * uninstall it gives the windows and the icon back to Claude.
 *
 * After a new badge, a pinned profile's button follows its pin
 * (taskbar-pin.c); a button made from one of the profile's shortcuts, with
 * none of its windows in a snap group, is told the shortcut changed; otherwise
 * the windows go through a temporary ID, which moves the button to the end.
 * Either way, once Explorer knows the changed shortcut.
 */
#include "app.h"
#include <appmodel.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <propsys.h>
#include <propkey.h>
#include <uiautomation.h>

#define WATCH_CLASS       L"ClaudeDesktopProfilesManagerWatch"   /* the watcher's window, titled with its folder */
#define WM_WATCH_REFRESH  (WM_APP + 1)   /* the badge or the windows' relaunch values changed (wParam: the shortcuts too) */
#define WM_WATCH_APPS     (WM_APP + 2)   /* the Apps folder changed */
#define WM_WATCH_TRAY     (WM_APP + 3)   /* the notification-area icon needs its color */
#define WM_WATCH_RETAGGED (WM_APP + 4)   /* the taskbar shows the temporary ID's button */
#define WM_WATCH_REOPENED (WM_APP + 5)   /* from a newer watcher: the profile opened again (wParam: its Claude's pid) */
#define WM_WATCH_CACHES   (WM_APP + 6)   /* a file came or went where Explorer keeps its caches */
#define TIMER_RETAG       1
#define TIMER_APPS        2
#define TIMER_APPS_LOOK   3
#define RETAG_MS          1500   /* without UI Automation: time for the taskbar to show the temporary ID's button */
#define RETAG_SAFETY_MS   5000   /* with it: in case its event never comes (it takes about 20 ms) */
#define APPS_SAFETY_MS    5000   /* in case Explorer never says that it knows the changed shortcut (it takes about 2.6 s) */
#define APPS_LOOK_MS      15     /* Explorer uses its new cache 2 to 30 ms after writing it (measured)... */
#define APPS_LOOKS        20     /* ...with no event then: so many more looks */
#define START_WAIT_MS     90000  /* Claude takes a moment to start */
#define START_RECHECK_MS  100    /* one more look after its folder changed: its window follows at once */
#define START_HANDOVER_MS 2000   /* on Windows 10, the Claude started can hand over to another process and exit */
#define UPDATE_WAIT_MS    120000 /* Windows installs the new package after closing Claude (measured: 1 to 45 s) */
#define REOPEN_WAIT_MS    60000  /* Windows opens Claude again by itself (measured: 1 to 33 s) */
#define WATCH_READY_MS    5000   /* a new watcher waits for its events within some 0.1 s */
#define WATCH_STOP_MS     10000  /* includes a watcher's bounded notification-area calls */
#define WATCH_REGISTRATION_MUTEX L"Local\\ClaudeDesktopProfilesManager.WatcherRegistration"
#define MAX_LINKS         64
#define REG_ADVANCED      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced"
#define INTERIM_SUFFIX    L".refresh"
#define BUTTON_ID_PREFIX  L"Appid: "   /* before the ID, in the UI Automation identifier of a Windows 11 button; a Windows 10 one is the ID alone */

typedef struct WindowTag {
    WCHAR folder[FOLDER_CCH];
    WCHAR label[LABEL_CCH];                                      /* the profile's name */
    WCHAR aumid[AUMID_CCH];
    WCHAR interimAumid[AUMID_CCH + ARRAYSIZE(INTERIM_SUFFIX)];   /* the temporary ID a new badge goes through */
    WCHAR claudeAumid[RTL_FIELD_SIZE(ClaudePackage, aumid) / sizeof(WCHAR)];   /* Claude's own package ID: where the window goes back */
    WCHAR command[MAX_PATH + FOLDER_CCH + 32];
    WCHAR name[LABEL_CCH + 16];
    WCHAR icon[MAX_PATH + 4];
    DWORD pid;
} WindowTag;

typedef WCHAR ShortcutPath[MAX_PATH];

/* The watcher's state: the WinEvent callbacks have no context parameter.
 * g_watch.pid is 0 while no Claude of the profile is watched. */
static WindowTag g_watch;
static ClaudePackage g_watchPkg;
static HWND g_watchWindow;
static UINT g_taskbarCreated;
static BOOL g_waitingForApps, g_trayScheduled;
static WCHAR g_labelBefore[LABEL_CCH];  /* the profile's name when the taskbar last took its shortcuts */
static FILETIME g_buttonSince;          /* the taskbar made the profile's button then, or later */
static HANDLE g_started;                /* a Claude has started: the profile's, perhaps */
static HANDLE g_reopened;               /* set while a newer start of the profile waits for this watcher... */
static DWORD g_reopenedPid;             /* ...with the Claude process started for it (0: unknown) */
/* In the manager, once an uninstall has stopped the watchers: their quit
 * request, asserted until this process exits so that no watcher starts after it. */
static HANDLE g_uninstalledQuit;

/* ------------------------------------------- the temporary ID's button */

/* A new taskbar button shows in UI Automation with an identifier naming its
 * ID: the temporary ID's button means the windows took that ID. */
static IUIAutomation *g_uia;
static IUIAutomationElement *g_taskbarElements[4];
static int g_taskbarElementCount;
static BOOL g_retagging;
static WCHAR g_retagButton[AUMID_CCH + ARRAYSIZE(INTERIM_SUFFIX)];   /* the temporary ID */
static SRWLOCK g_retagButtonLock = SRWLOCK_INIT;   /* read on a UI Automation thread */

static HRESULT STDMETHODCALLTYPE HandlerQueryInterface(IUIAutomationStructureChangedEventHandler *self, REFIID riid, void **out)
{
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IUIAutomationStructureChangedEventHandler)) {
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE HandlerAddRef(IUIAutomationStructureChangedEventHandler *self)
{
    (void)self;
    return 2;   /* a static object */
}

static ULONG STDMETHODCALLTYPE HandlerRelease(IUIAutomationStructureChangedEventHandler *self)
{
    (void)self;
    return 1;
}

/* Called on a UI Automation thread: it only posts to the watcher. */
static HRESULT STDMETHODCALLTYPE HandlerEvent(IUIAutomationStructureChangedEventHandler *self, IUIAutomationElement *sender,
                                              enum StructureChangeType change, SAFEARRAY *runtimeId)
{
    const size_t prefix = ARRAYSIZE(BUTTON_ID_PREFIX) - 1;
    BSTR id = NULL;
    BOOL retagged;
    (void)self;
    (void)runtimeId;
    if (change == StructureChangeType_ChildAdded && sender &&
        SUCCEEDED(IUIAutomationElement_get_CurrentAutomationId(sender, &id)) && id) {
        const WCHAR *appId = _wcsnicmp(id, BUTTON_ID_PREFIX, prefix) == 0 ? id + prefix : id;
        AcquireSRWLockShared(&g_retagButtonLock);
        retagged = g_retagButton[0] && Core_EqualsI(appId, g_retagButton);
        ReleaseSRWLockShared(&g_retagButtonLock);
        if (retagged) PostMessageW(g_watchWindow, WM_WATCH_RETAGGED, 0, 0);
        SysFreeString(id);
    }
    return S_OK;
}

static IUIAutomationStructureChangedEventHandlerVtbl g_handlerVtbl = { HandlerQueryInterface, HandlerAddRef, HandlerRelease, HandlerEvent };
static IUIAutomationStructureChangedEventHandler g_handler = { &g_handlerVtbl };

static void SetRetagButton(const WCHAR *appId)
{
    AcquireSRWLockExclusive(&g_retagButtonLock);
    if (FAILED(StringCchCopyW(g_retagButton, ARRAYSIZE(g_retagButton), appId))) g_retagButton[0] = 0;
    ReleaseSRWLockExclusive(&g_retagButtonLock);
}

static void StopWatchingButtons(void)
{
    while (g_taskbarElementCount > 0) {
        IUIAutomationElement *taskbar = g_taskbarElements[--g_taskbarElementCount];
        IUIAutomation_RemoveStructureChangedEventHandler(g_uia, taskbar, &g_handler);
        IUIAutomationElement_Release(taskbar);
    }
    SetRetagButton(L"");
}

/* Watches every taskbar (one per monitor) for the temporary ID's button.
 * FALSE when UI Automation cannot. */
static BOOL WatchForButton(const WCHAR *interim)
{
    const WCHAR *classes[] = { L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd" };
    HWND taskbar;
    size_t c;
    StopWatchingButtons();
    SetRetagButton(interim);
    if (!g_uia && FAILED(CoCreateInstance(&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, &IID_IUIAutomation, (void **)&g_uia)))
        return FALSE;
    for (c = 0; c < ARRAYSIZE(classes); c++) {
        for (taskbar = NULL;
             g_taskbarElementCount < (int)ARRAYSIZE(g_taskbarElements) && (taskbar = FindWindowExW(NULL, taskbar, classes[c], NULL)) != NULL;) {
            IUIAutomationElement *element = NULL;
            if (FAILED(IUIAutomation_ElementFromHandle(g_uia, taskbar, &element)) || !element) continue;
            if (SUCCEEDED(IUIAutomation_AddStructureChangedEventHandler(g_uia, element, TreeScope_Subtree, NULL, &g_handler)))
                g_taskbarElements[g_taskbarElementCount++] = element;
            else
                IUIAutomationElement_Release(element);
        }
    }
    return g_taskbarElementCount > 0;
}

static void SetValue(IPropertyStore *store, REFPROPERTYKEY key, const WCHAR *value)
{
    PROPVARIANT variant;
    PropVariantInit(&variant);
    if (value) {
        size_t bytes = (wcslen(value) + 1) * sizeof(WCHAR);
        variant.vt = VT_LPWSTR;
        variant.pwszVal = (LPWSTR)CoTaskMemAlloc(bytes);
        if (!variant.pwszVal) return;
        memcpy(variant.pwszVal, value, bytes);
    }
    IPropertyStore_SetValue(store, key, &variant);   /* VT_EMPTY empties it (and reports an error) */
    PropVariantClear(&variant);
}

/* The window's `key` is `value`: `exactly` for text the user reads, ignoring
 * case for IDs and paths. */
static BOOL HasValue(IPropertyStore *store, REFPROPERTYKEY key, const WCHAR *value, BOOL exactly)
{
    PROPVARIANT variant;
    BOOL same;
    PropVariantInit(&variant);
    if (FAILED(IPropertyStore_GetValue(store, key, &variant))) return FALSE;
    same = variant.vt == VT_LPWSTR && variant.pwszVal &&
           (exactly ? wcscmp(variant.pwszVal, value) == 0 : Core_EqualsI(variant.pwszVal, value));
    PropVariantClear(&variant);
    return same;
}

static BOOL HasId(IPropertyStore *store, const WCHAR *aumid)
{
    return HasValue(store, &PKEY_AppUserModel_ID, aumid, FALSE);
}

/* The window shows under Claude's own taskbar button: it has no ID of its
 * own, or Claude's. An artifact installed as an app has another, with an
 * icon and a pin of its own. */
static BOOL ShowsAsClaude(IPropertyStore *store)
{
    PROPVARIANT variant;
    BOOL claude;
    PropVariantInit(&variant);
    if (FAILED(IPropertyStore_GetValue(store, &PKEY_AppUserModel_ID, &variant))) return FALSE;
    claude = variant.vt != VT_LPWSTR || !variant.pwszVal || !variant.pwszVal[0] || Core_EndsWithI(variant.pwszVal, L"!Claude");
    PropVariantClear(&variant);
    return claude;
}

/* The window shows the tag's relaunch icon and name (a rename may change only
 * the name's case). */
static BOOL RelaunchCurrent(IPropertyStore *store, const WindowTag *tag)
{
    return HasValue(store, &PKEY_AppUserModel_RelaunchIconResource, tag->icon, FALSE) &&
           HasValue(store, &PKEY_AppUserModel_RelaunchDisplayNameResource, tag->name, TRUE);
}

/* The windows that get a taskbar button: top level, no owner, not a tool window. */
static BOOL IsButtonWindow(HWND window)
{
    return IsWindow(window) && GetAncestor(window, GA_ROOT) == window && GetWindow(window, GW_OWNER) == NULL &&
           !(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW);
}

typedef enum TagMode {
    TAG_IF_NEEDED,   /* a window under Claude's button gets the profile's ID */
    TAG_RELAUNCH,    /* a window with the profile's ID gets the current relaunch values */
    TAG_REFRESH,     /* new relaunch values under a temporary ID... */
    TAG_FINISH,      /* ...then, once the taskbar shows it, the profile's ID again */
    TAG_REMOVE       /* back to Claude */
} TagMode;

static void SetRelaunch(IPropertyStore *store, const WindowTag *tag)
{
    /* Read by the taskbar when the ID changes: they go first. */
    SetValue(store, &PKEY_AppUserModel_RelaunchIconResource, tag->icon);
    SetValue(store, &PKEY_AppUserModel_RelaunchDisplayNameResource, tag->name);
    SetValue(store, &PKEY_AppUserModel_RelaunchCommand, tag->command);
}

/* TRUE when the window carries the profile's ID, or the temporary one while
 * it goes through it, with relaunch values other than the current ones
 * (TAG_RELAUNCH: then gets them): the taskbar does not read them by itself. */
static BOOL TagWindow(HWND window, const WindowTag *tag, TagMode mode)
{
    IPropertyStore *store = NULL;
    const WCHAR *interim = tag->interimAumid;
    BOOL stale = FALSE;
    if (!IsButtonWindow(window)) return FALSE;
    if (FAILED(SHGetPropertyStoreForWindow(window, &IID_IPropertyStore, (void **)&store))) return FALSE;
    switch (mode) {
    case TAG_REMOVE:
        if (HasId(store, tag->aumid) || HasId(store, interim)) {
            SetValue(store, &PKEY_AppUserModel_RelaunchCommand, NULL);
            SetValue(store, &PKEY_AppUserModel_RelaunchDisplayNameResource, NULL);
            SetValue(store, &PKEY_AppUserModel_RelaunchIconResource, NULL);
            if (tag->claudeAumid[0]) SetValue(store, &PKEY_AppUserModel_ID, tag->claudeAumid);
        }
        break;
    case TAG_REFRESH:
        SetRelaunch(store, tag);
        SetValue(store, &PKEY_AppUserModel_ID, interim);
        break;
    case TAG_FINISH:
        if (HasId(store, interim)) SetValue(store, &PKEY_AppUserModel_ID, tag->aumid);
        break;
    case TAG_RELAUNCH:
        if ((HasId(store, tag->aumid) || (g_retagging && HasId(store, interim))) && !RelaunchCurrent(store, tag)) {
            SetRelaunch(store, tag);
            stale = TRUE;
        }
        break;
    default:
        if (HasId(store, tag->aumid)) {
            stale = !RelaunchCurrent(store, tag);
        } else if (HasId(store, interim) ? !g_retagging : ShowsAsClaude(store)) {
            /* A temporary ID left by a watcher stopped mid-way ends here too. */
            SetRelaunch(store, tag);
            SetValue(store, &PKEY_AppUserModel_ID, tag->aumid);
        }
        break;
    }
    IPropertyStore_Release(store);
    return stale;
}

typedef struct TagAllContext {
    const WindowTag *tag;
    TagMode mode;
    BOOL stale;
} TagAllContext;

static BOOL CALLBACK TagAllProc(HWND window, LPARAM parameter)
{
    TagAllContext *context = (TagAllContext *)parameter;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == context->tag->pid && TagWindow(window, context->tag, context->mode)) context->stale = TRUE;
    return TRUE;
}

static BOOL TagProcessWindows(const WindowTag *tag, TagMode mode)
{
    TagAllContext context;
    context.tag = tag;
    context.mode = mode;
    context.stale = FALSE;
    EnumWindows(TagAllProc, (LPARAM)&context);
    return context.stale;
}

/* The installed copy, which shortcuts and pins start; this exe when there is none. */
static void ProgramExe(WCHAR *out, size_t cch)
{
    if (!Util_InstallExe(out, cch) || !Util_FileExists(out)) Util_SelfExe(out, cch);
}

/* The tag of the profile's windows: its current name, color and icon. */
static BOOL PrepareTag(const ClaudePackage *pkg, const Profile *p, WindowTag *tag)
{
    WCHAR exe[MAX_PATH], icon[MAX_PATH];
    ZeroMemory(tag, sizeof *tag);
    StringCchCopyW(tag->folder, ARRAYSIZE(tag->folder), p->folder);
    StringCchCopyW(tag->label, ARRAYSIZE(tag->label), p->name);
    Core_ProfileAumid(p->folder, tag->aumid, ARRAYSIZE(tag->aumid));
    StringCchPrintfW(tag->interimAumid, ARRAYSIZE(tag->interimAumid), L"%s" INTERIM_SUFFIX, tag->aumid);
    StringCchCopyW(tag->claudeAumid, ARRAYSIZE(tag->claudeAumid), pkg->aumid);
    ProgramExe(exe, ARRAYSIZE(exe));
    StringCchPrintfW(tag->command, ARRAYSIZE(tag->command), L"\"%s\" --launch \"%s\"", exe, p->folder);
    StringCchPrintfW(tag->name, ARRAYSIZE(tag->name), L"Claude (%s)", p->name);
    if (!Icons_Ensure(pkg, p, icon, ARRAYSIZE(icon))) return FALSE;
    StringCchPrintfW(tag->icon, ARRAYSIZE(tag->icon), L"%s,0", icon);
    tag->pid = p->pid;
    return TRUE;
}

/* A new name, color or badge: the profile's watcher, if it has one, updates
 * its windows and icon (it ignores the notice while no Claude of the profile
 * runs). `linksChanged`: its shortcuts changed too. */
void Taskbar_Refresh(const Profile *profile, BOOL linksChanged)
{
    HWND watcher = FindWindowW(WATCH_CLASS, profile->folder);
    if (watcher) PostMessageW(watcher, WM_WATCH_REFRESH, (WPARAM)linksChanged, 0);
}

static BOOL WatchMutexName(const WCHAR *folder, WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchPrintfW(out, cch, WATCH_MUTEX_PREFIX L"%08lX", (unsigned long)Core_HashIgnoringCase(folder)));
}

BOOL Taskbar_IsWatched(const Profile *profile)
{
    WCHAR name[80];
    HANDLE mutex;
    if (!WatchMutexName(profile->folder, name, ARRAYSIZE(name))) return FALSE;
    mutex = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (mutex) CloseHandle(mutex);
    return mutex != NULL;
}

/* The new watcher's process, 0 when it could not be started. */
static DWORD StartWatcher(const Profile *profile)
{
    WCHAR exe[MAX_PATH], args[FOLDER_CCH + 32];
    DWORD pid = 0;
    ProgramExe(exe, ARRAYSIZE(exe));
    if (FAILED(StringCchPrintfW(args, ARRAYSIZE(args), L"--watch \"%s\" %lu", profile->folder, (unsigned long)profile->pid))) return 0;
    if (Util_Spawn(exe, args, &pid)) return pid;
    Util_Log(L"could not start the taskbar watcher for %s (error %lu)", profile->folder, GetLastError());
    return 0;
}

/* Starts the watcher for a profile just opened; `profile->pid` is its Claude
 * process. A watcher already running for it takes this start over. */
void Taskbar_Watch(const Profile *profile)
{
    StartWatcher(profile);
}

/* The same, back once the new watcher waits for its events. FALSE when the
 * profile has none then. */
BOOL Taskbar_WatchNow(const Profile *profile)
{
    const DWORD pid = StartWatcher(profile);
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE, pid) : NULL;
    if (process) {
        WaitForInputIdle(process, WATCH_READY_MS);
        CloseHandle(process);
    }
    return Taskbar_IsWatched(profile);
}

/* A profile that runs without its watcher, ended by another program, gets one
 * again. Main is left: the regular Claude icon opens it without one. */
void Taskbar_WatchLost(const ProfileList *list)
{
    int i;
    for (i = 0; i < list->count; i++) {
        const Profile *p = &list->items[i];
        if (p->isStock || !p->running || Taskbar_IsWatched(p)) continue;
        Util_Log(L"%s runs without its watcher: it gets one", p->folder);
        Taskbar_Watch(p);
    }
}

typedef struct WatcherStops {
    HANDLE process[MAX_PROFILES];
    DWORD pid[MAX_PROFILES];
    DWORD count;
    DWORD error;
} WatcherStops;

/* Registration exposes the stop events and watcher window together, so an
 * initializing watcher cannot be omitted from a stop operation; a watcher
 * ends under it too, so a newer watcher of its profile is never lost. */
static HANDLE LockWatcherRegistration(void)
{
    HANDLE mutex = CreateMutexW(NULL, FALSE, WATCH_REGISTRATION_MUTEX);
    DWORD wait, error;
    if (!mutex) return NULL;
    wait = WaitForSingleObject(mutex, WATCH_STOP_MS);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) return mutex;
    error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    CloseHandle(mutex);
    SetLastError(error);
    return NULL;
}

static void UnlockWatcherRegistration(HANDLE mutex)
{
    if (!mutex) return;
    ReleaseMutex(mutex);
    CloseHandle(mutex);
}

/* Handles of a watcher's wait for the registration lock before it ends, by index. */
enum { ENDING_QUIT, ENDING_HANDOVER, ENDING_REGISTRATION, ENDING_HANDLE_COUNT };

/* The registration lock for a watcher about to end. NULL when a stop request
 * comes first (whoever stops the watchers holds the lock) or the lock cannot
 * be had. */
static HANDLE LockRegistrationToEnd(HANDLE quit, HANDLE handover)
{
    HANDLE handles[ENDING_HANDLE_COUNT];
    DWORD wait;
    handles[ENDING_QUIT] = quit;
    handles[ENDING_HANDOVER] = handover;
    handles[ENDING_REGISTRATION] = CreateMutexW(NULL, FALSE, WATCH_REGISTRATION_MUTEX);
    if (!handles[ENDING_REGISTRATION]) {
        Util_Log(L"taskbar watcher for %s: could not lock watcher registration to end (error %lu)", g_watch.folder, GetLastError());
        return NULL;
    }
    wait = WaitForMultipleObjects(ENDING_HANDLE_COUNT, handles, FALSE, WATCH_STOP_MS);
    if (wait == WAIT_OBJECT_0 + ENDING_REGISTRATION || wait == WAIT_ABANDONED_0 + ENDING_REGISTRATION)
        return handles[ENDING_REGISTRATION];
    if (wait == WAIT_TIMEOUT || wait == WAIT_FAILED)
        Util_Log(L"taskbar watcher for %s: could not lock watcher registration to end (error %lu)", g_watch.folder,
                 wait == WAIT_FAILED ? GetLastError() : (DWORD)ERROR_TIMEOUT);
    CloseHandle(handles[ENDING_REGISTRATION]);
    return NULL;
}

static BOOL CALLBACK CollectWatcher(HWND window, LPARAM context)
{
    WatcherStops *stops = (WatcherStops *)context;
    WCHAR name[80];
    DWORD pid = 0, i;
    HANDLE process;
    if (!GetClassNameW(window, name, ARRAYSIZE(name)) ||
        CompareStringOrdinal(name, -1, WATCH_CLASS, -1, FALSE) != CSTR_EQUAL) return TRUE;
    GetWindowThreadProcessId(window, &pid);
    if (!pid) return TRUE;
    for (i = 0; i < stops->count; i++)
        if (stops->pid[i] == pid) return TRUE;
    if (stops->count == ARRAYSIZE(stops->process)) {
        stops->error = ERROR_TOO_MANY_OPEN_FILES;
        return FALSE;
    }
    process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) {
        DWORD error = GetLastError();
        if (error != ERROR_INVALID_PARAMETER) stops->error = error;   /* gone meanwhile */
        return TRUE;
    }
    stops->pid[stops->count] = pid;
    stops->process[stops->count++] = process;
    return TRUE;
}

/* On success the stop request stays asserted until the watchers' processes
 * have exited: a busy watcher finishes giving its windows and icon back
 * before the caller removes their shortcuts. An uninstall's stays asserted
 * until this process exits, made when no watcher runs, so that none starts
 * after it. A stop that fails is withdrawn, or never made when the watchers
 * cannot all be found: the caller gives up, and a watcher started later must
 * not see it. */
BOOL Taskbar_StopWatchers(BOOL giveBack)
{
    WatcherStops stops;
    HANDLE registration = LockWatcherRegistration(), stopEvent;
    DWORD i, wait, openError;
    BOOL ok;
    if (!registration) {
        Util_Log(L"could not lock watcher registration to stop the watchers (error %lu)", GetLastError());
        return FALSE;
    }
    stopEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, giveBack ? WATCH_QUIT_EVENT : WATCH_HANDOVER_EVENT);
    openError = stopEvent ? ERROR_SUCCESS : GetLastError();
    if (!stopEvent && openError == ERROR_FILE_NOT_FOUND && giveBack) {
        stopEvent = CreateEventW(NULL, TRUE, FALSE, WATCH_QUIT_EVENT);
        if (!stopEvent) {
            Util_Log(L"no watcher runs, but none can be kept from starting after the uninstall (error %lu)", GetLastError());
            UnlockWatcherRegistration(registration);
            return TRUE;
        }
    }
    if (!stopEvent) {
        UnlockWatcherRegistration(registration);
        if (openError == ERROR_FILE_NOT_FOUND) return TRUE;
        Util_Log(L"could not open the watcher stop event (error %lu)", openError);
        return FALSE;
    }
    ZeroMemory(&stops, sizeof stops);
    if (!EnumWindows(CollectWatcher, (LPARAM)&stops) && !stops.error) {
        DWORD error = GetLastError();
        stops.error = error ? error : ERROR_GEN_FAILURE;
    }
    ok = !stops.error && SetEvent(stopEvent);
    if (!ok && !stops.error) stops.error = GetLastError();
    if (ok && stops.count) {
        wait = WaitForMultipleObjects(stops.count, stops.process, TRUE, WATCH_STOP_MS);
        if (wait >= WAIT_OBJECT_0 + stops.count) stops.error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    }
    ok = ok && !stops.error;
    if (ok && giveBack) {
        if (g_uninstalledQuit) CloseHandle(g_uninstalledQuit);
        g_uninstalledQuit = stopEvent;
        stopEvent = NULL;
    } else if (!ResetEvent(stopEvent) && ok) {
        stops.error = GetLastError();
        ok = FALSE;
    }
    for (i = 0; i < stops.count; i++) CloseHandle(stops.process[i]);
    if (stopEvent) CloseHandle(stopEvent);
    UnlockWatcherRegistration(registration);
    if (!ok) Util_Log(L"watchers did not finish stopping (error %lu)", stops.error);
    return ok;
}

/* The notification-area icon after an event, painted once Claude has drawn
 * its own (Tray_Apply waits for Claude's thread). Events in a burst paint it once. */
static void ScheduleTray(void)
{
    if (g_watchWindow && !g_trayScheduled) g_trayScheduled = PostMessageW(g_watchWindow, WM_WATCH_TRAY, 0, 0);
}

static void PaintTray(void)
{
    ProfileList list;
    int i;
    g_trayScheduled = FALSE;
    Profiles_Load(&list, &g_watchPkg);
    i = Profiles_Find(&list, g_watch.folder);
    if (i < 0) return;
    list.items[i].running = TRUE;
    list.items[i].pid = g_watch.pid;
    Tray_Apply(&g_watchPkg, &list.items[i]);
}

/* The profile's tag and Claude's package, read again: the name, color or
 * badge may have changed while it runs. */
static void ReloadTag(void)
{
    ProfileList list;
    ClaudePackage pkg;
    int i;
    if (!Claude_FindPackage(&pkg)) return;
    Profiles_Load(&list, &pkg);
    if ((i = Profiles_Find(&list, g_watch.folder)) >= 0) {
        WindowTag fresh;
        list.items[i].pid = g_watch.pid;
        if (PrepareTag(&pkg, &list.items[i], &fresh)) g_watch = fresh;
        g_watchPkg = pkg;
    }
}

/* The taskbar shows snap groups on its buttons (on by default). */
static BOOL SnapGroupsShown(void)
{
    BOOL arranging = FALSE;
    DWORD shown = 1;
    if (!SystemParametersInfoW(SPI_GETWINARRANGING, 0, &arranging, 0) || !arranging) return FALSE;
    return !Util_RegGetDword(HKEY_CURRENT_USER, REG_ADVANCED, L"EnableTaskGroups", &shown) || shown != 0;
}

/* The window belongs to a snap group. */
static BOOL InSnapGroup(HWND window)
{
    WCHAR path[160], group[64], windowName[16];
    DWORD session = 0, i, cch;
    HKEY key, sub;
    LSTATUS rc;
    BOOL hit = FALSE;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
        FAILED(StringCchPrintfW(path, ARRAYSIZE(path), L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SessionInfo\\%lu\\TaskGroups", session)) ||
        FAILED(StringCchPrintfW(windowName, ARRAYSIZE(windowName), L"%lu", (unsigned long)(ULONG_PTR)window)) ||
        RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return FALSE;
    for (i = 0; !hit; i++) {
        cch = ARRAYSIZE(group);
        rc = RegEnumKeyExW(key, i, group, &cch, NULL, NULL, NULL, NULL);
        if (rc == ERROR_MORE_DATA) continue;   /* too long for a group's name */
        if (rc != ERROR_SUCCESS) break;
        if (RegOpenKeyExW(key, group, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;
        hit = Util_RegKeyExists(sub, windowName);
        RegCloseKey(sub);
    }
    RegCloseKey(key);
    return hit;
}

static BOOL CALLBACK SnappedProc(HWND window, LPARAM parameter)
{
    BOOL *snapped = (BOOL *)parameter;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == g_watch.pid && IsButtonWindow(window) && InSnapGroup(window)) *snapped = TRUE;
    return !*snapped;
}

static BOOL AnyWindowSnapped(void)
{
    BOOL snapped = FALSE;
    if (SnapGroupsShown()) EnumWindows(SnappedProc, (LPARAM)&snapped);
    return snapped;
}

/* The profile's shortcuts a button can be made from: on a desktop, in a Start
 * menu or by Windows for the button itself, carrying the profile's ID. A list
 * to free with HeapFree, or NULL. */
static ShortcutPath *ButtonShortcuts(DWORD *count)
{
    const GUID *roots[] = { &FOLDERID_Desktop, &FOLDERID_PublicDesktop, &FOLDERID_StartMenu, &FOLDERID_CommonStartMenu, &FOLDERID_ImplicitAppShortcuts };
    WCHAR rootDirs[ARRAYSIZE(roots)][MAX_PATH];
    ShortcutPath *paths;
    DWORD i, n, kept = 0;
    size_t r;
    *count = 0;
    paths = (ShortcutPath *)HeapAlloc(GetProcessHeap(), 0, MAX_LINKS * sizeof *paths);
    if (!paths) return NULL;
    for (r = 0; r < ARRAYSIZE(roots); r++)
        if (!Util_KnownFolder(roots[r], rootDirs[r], ARRAYSIZE(rootDirs[r]))) rootDirs[r][0] = 0;
    n = Shortcut_ListOurs(g_watch.folder, paths, MAX_LINKS);
    for (i = 0; i < n; i++) {
        BOOL inRoot = FALSE;
        for (r = 0; r < ARRAYSIZE(roots) && !inRoot; r++) inRoot = rootDirs[r][0] && Core_PathUnder(paths[i], rootDirs[r]);
        if (inRoot && Shortcut_HasAppId(paths[i], g_watch.aumid)) {
            if (kept != i) StringCchCopyW(paths[kept], MAX_PATH, paths[i]);
            kept++;
        }
    }
    *count = kept;
    return paths;
}

/* Where shortcut `path` was when the taskbar last took it: a new name of the
 * profile renamed the ones named after it. */
static const WCHAR *PathBefore(const WCHAR *path, WCHAR *out, size_t cch)
{
    Profile now, before;
    ZeroMemory(&now, sizeof now);
    ZeroMemory(&before, sizeof before);
    StringCchCopyW(now.name, ARRAYSIZE(now.name), g_watch.label);
    StringCchCopyW(before.name, ARRAYSIZE(before.name), g_labelBefore);
    return Shortcut_RenamedPath(path, &now, &before, out, cch) ? out : path;
}

/* The taskbar takes the changed shortcuts: the button's fresh ID list, which
 * can now be another one's, then its icon. */
static void NotifyShortcuts(const ShortcutPath *paths, DWORD count)
{
    WCHAR before[MAX_PATH];
    DWORD i;
    for (i = 0; i < count; i++) SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW | SHCNF_FLUSH, PathBefore(paths[i], before, ARRAYSIZE(before)), paths[i]);
    for (i = 0; i < count; i++) SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, paths[i], NULL);
}

static BOOL HasButtonShortcut(void)
{
    DWORD count;
    ShortcutPath *paths = ButtonShortcuts(&count);
    if (paths) HeapFree(GetProcessHeap(), 0, paths);
    return count > 0;
}

/* The taskbar made the button from one of `paths`: from one that was there
 * already, or from the one Windows made for the button itself. It takes no
 * other later. */
static BOOL ButtonHasShortcut(const ShortcutPath *paths, DWORD count)
{
    WCHAR windows[MAX_PATH];
    DWORD i;
    if (!Util_KnownFolder(&FOLDERID_ImplicitAppShortcuts, windows, ARRAYSIZE(windows))) windows[0] = 0;
    for (i = 0; i < count; i++) {
        WIN32_FILE_ATTRIBUTE_DATA file;
        if (windows[0] && Core_PathUnder(paths[i], windows)) return TRUE;
        if (GetFileAttributesExW(paths[i], GetFileExInfoStandard, &file) && CompareFileTime(&file.ftCreationTime, &g_buttonSince) < 0) return TRUE;
    }
    return FALSE;
}

static void FinishRetag(BOOL shown)
{
    KillTimer(g_watchWindow, TIMER_RETAG);
    if (!g_retagging) return;
    g_retagging = FALSE;
    StopWatchingButtons();
    TagProcessWindows(&g_watch, TAG_FINISH);
    GetSystemTimeAsFileTime(&g_buttonSince);
    Util_Log(L"%s has its own taskbar button again (%s)", g_watch.folder, shown ? L"its button was shown" : L"after a delay");
}

/* Explorer knows every shortcut through a cache, made again some 2 s after one
 * changes: a new file among its caches, then the new cache in use. Its
 * application resolver answers from the cache in use, here as in Explorer;
 * its interface is not documented. */
typedef struct AppResolver AppResolver;
typedef struct AppResolverMethods {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(AppResolver *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(AppResolver *);
    ULONG (STDMETHODCALLTYPE *Release)(AppResolver *);
    void *others[5];   /* the ID of a shortcut, a window or a process, a process's shortcut */
    HRESULT (STDMETHODCALLTYPE *GetBestShortcutForAppID)(AppResolver *, LPCWSTR, IShellItem **);
} AppResolverMethods;
struct AppResolver { const AppResolverMethods *methods; };

static const CLSID kAppResolver = { 0x660b90c8, 0x73a9, 0x4b58, { 0x8c, 0xae, 0x35, 0x5b, 0x7f, 0x55, 0x34, 0x1b } };
static const IID kAppResolverInterface = { 0xde25675a, 0x72de, 0x44b4, { 0x93, 0x73, 0x05, 0x17, 0x04, 0x50, 0xc1, 0x40 } };

/* While g_waitingForApps: what the shortcut's change is known by. */
static AppResolver *g_resolver;
static PIDLIST_ABSOLUTE g_shortcutBefore;
static HANDLE g_cacheChanges, g_cacheWait;
static int g_appsLooks;

/* The button's shortcut as Explorer knows it now, with its time (ILFree it);
 * NULL for none. */
static PIDLIST_ABSOLUTE KnownShortcut(void)
{
    PIDLIST_ABSOLUTE shortcut = NULL;
    IShellItem *item = NULL;
    if (g_resolver && SUCCEEDED(g_resolver->methods->GetBestShortcutForAppID(g_resolver, g_watch.aumid, &item)) && item) {
        SHGetIDListFromObject((IUnknown *)item, &shortcut);
        IShellItem_Release(item);
    }
    return shortcut;
}

static BOOL IsShortcutKnown(void)
{
    PIDLIST_ABSOLUTE now = KnownShortcut();
    const UINT size = now ? ILGetSize(now) : 0, before = g_shortcutBefore ? ILGetSize(g_shortcutBefore) : 0;
    const BOOL changed = size != before || (size && memcmp(now, g_shortcutBefore, size) != 0);
    ILFree(now);
    return changed || !g_resolver;
}

/* On a thread of Windows': it only posts to the watcher. */
static VOID CALLBACK CachesChanged(PVOID unused, BOOLEAN timedOut)
{
    (void)unused; (void)timedOut;
    PostMessageW(g_watchWindow, WM_WATCH_CACHES, 0, 0);
    FindNextChangeNotification(g_cacheChanges);
}

static void StopAwaitingShortcut(void)
{
    g_waitingForApps = FALSE;
    KillTimer(g_watchWindow, TIMER_APPS);
    KillTimer(g_watchWindow, TIMER_APPS_LOOK);
    if (g_cacheWait) UnregisterWaitEx(g_cacheWait, INVALID_HANDLE_VALUE);   /* once its thread is done */
    if (g_cacheChanges) FindCloseChangeNotification(g_cacheChanges);
    if (g_resolver) g_resolver->methods->Release(g_resolver);
    ILFree(g_shortcutBefore);
    g_cacheWait = g_cacheChanges = NULL;
    g_resolver = NULL;
    g_shortcutBefore = NULL;
}

/* The profile's shortcuts have changed: UpdateButton once Explorer knows it. */
static void AwaitShortcut(void)
{
    WCHAR local[MAX_PATH], caches[MAX_PATH];
    StopAwaitingShortcut();
    g_waitingForApps = TRUE;
    if (FAILED(CoCreateInstance(&kAppResolver, NULL, CLSCTX_INPROC_SERVER, &kAppResolverInterface, (void **)&g_resolver))) g_resolver = NULL;
    g_shortcutBefore = KnownShortcut();
    if (Util_LocalAppData(local, ARRAYSIZE(local)) && SUCCEEDED(StringCchPrintfW(caches, ARRAYSIZE(caches), L"%s\\Microsoft\\Windows\\Caches", local))) {
        g_cacheChanges = FindFirstChangeNotificationW(caches, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
        if (g_cacheChanges == INVALID_HANDLE_VALUE) g_cacheChanges = NULL;
    }
    if (g_cacheChanges && !RegisterWaitForSingleObject(&g_cacheWait, g_cacheChanges, CachesChanged, NULL, INFINITE, WT_EXECUTEDEFAULT)) g_cacheWait = NULL;
    SetTimer(g_watchWindow, TIMER_APPS, APPS_SAFETY_MS, NULL);
}

/* The windows leave the profile's button for a temporary one and come back:
 * the taskbar makes the button again, at the end. The profile's ID comes back
 * once the taskbar shows the temporary ID's button, watched before the
 * windows take that ID. */
static void StartRetag(void)
{
    StopAwaitingShortcut();
    g_retagging = TRUE;
    SetTimer(g_watchWindow, TIMER_RETAG, WatchForButton(g_watch.interimAumid) ? RETAG_SAFETY_MS : RETAG_MS, NULL);
    TagProcessWindows(&g_watch, TAG_REFRESH);
}

/* The button shows the profile as it is now. One made from a shortcut keeps
 * its place: the taskbar reloads the shortcut. A snapped window's button would
 * lose it then: it is made again, as one made without a shortcut is. */
static void UpdateButton(void)
{
    DWORD count;
    ShortcutPath *paths = ButtonShortcuts(&count);
    StopAwaitingShortcut();
    if (ButtonHasShortcut(paths, count) && !AnyWindowSnapped()) NotifyShortcuts(paths, count);
    else StartRetag();
    if (paths) HeapFree(GetProcessHeap(), 0, paths);
}

/* A new badge or name (`linksChanged`: the profile's shortcuts have it too). */
static void StartRefresh(BOOL linksChanged)
{
    BOOL stale;
    if (!g_waitingForApps) StringCchCopyW(g_labelBefore, ARRAYSIZE(g_labelBefore), g_watch.label);
    ReloadTag();
    stale = TagProcessWindows(&g_watch, TAG_RELAUNCH);
    ScheduleTray();
    /* A retag under way ends with the profile's ID again: the taskbar reads
     * the new values then. */
    if (g_retagging || (!stale && !linksChanged)) return;
    if (TaskbarPin_HasAppId(g_watch.aumid)) return;
    if (linksChanged && HasButtonShortcut()) AwaitShortcut();
    else if (!g_waitingForApps) UpdateButton();
}

/* Something happened that can be Explorer learning of the shortcut: a new
 * cache is in use a moment after its file is there. */
static void LookForShortcut(BOOL again)
{
    if (!g_waitingForApps) return;
    if (!again) g_appsLooks = APPS_LOOKS;
    if (IsShortcutKnown()) UpdateButton();
    else if (g_appsLooks-- > 0) SetTimer(g_watchWindow, TIMER_APPS_LOOK, APPS_LOOK_MS, NULL);
    else KillTimer(g_watchWindow, TIMER_APPS_LOOK);
}

static LRESULT CALLBACK WatchProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_WATCH_REOPENED) {
        g_reopenedPid = (DWORD)wParam;
        if (g_reopened) SetEvent(g_reopened);
        return 0;
    }
    if (!g_watch.pid && (message == WM_WATCH_TRAY || message == WM_WATCH_REFRESH)) {   /* no Claude to paint */
        if (message == WM_WATCH_TRAY) g_trayScheduled = FALSE;
        return 0;
    }
    if (message == WM_WATCH_TRAY) {
        PaintTray();
        return 0;
    }
    if ((message == WM_TIMER && wParam == TIMER_RETAG) || message == WM_WATCH_RETAGGED) {
        FinishRetag(message == WM_WATCH_RETAGGED);
        return 0;
    }
    if (message == WM_WATCH_APPS) {
        PIDLIST_ABSOLUTE *pidls = NULL;
        LONG event = 0;
        HANDLE lock = SHChangeNotification_Lock((HANDLE)wParam, (DWORD)lParam, &pidls, &event);
        if (lock) SHChangeNotification_Unlock(lock);
    }
    if (message == WM_WATCH_APPS || message == WM_WATCH_CACHES || (message == WM_TIMER && wParam == TIMER_APPS_LOOK)) {
        LookForShortcut(message == WM_TIMER);
        return 0;
    }
    if (message == WM_TIMER && wParam == TIMER_APPS) {
        if (g_waitingForApps) UpdateButton();
        return 0;
    }
    if (message == WM_WATCH_REFRESH) {
        StartRefresh((BOOL)wParam);
        return 0;
    }
    /* A new display scale changes the notification area's icon size. This
     * hidden window gets no WM_DPICHANGED for it (measured), but
     * WM_DISPLAYCHANGE; the size is read from the taskbar's scale. */
    if ((g_taskbarCreated && message == g_taskbarCreated) || message == WM_DISPLAYCHANGE ||
        (message == WM_SETTINGCHANGE && lParam && Core_EqualsI((const WCHAR *)lParam, L"ImmersiveColorSet"))) {
        ScheduleTray();
        return 0;
    }
    /* Some programs send a close to every window of another one (taskkill):
     * the watcher would live on without its window, deaf to the manager. */
    if (message == WM_CLOSE) return 0;
    return DefWindowProcW(window, message, wParam, lParam);
}

/* A hidden top-level window: broadcasts only reach those. NULL, with the
 * error set, when it cannot be made. */
static HWND CreateWatchWindow(const WCHAR *folder)
{
    WNDCLASSEXW windowClass;
    ZeroMemory(&windowClass, sizeof windowClass);
    windowClass.cbSize = sizeof windowClass;
    windowClass.lpfnWndProc = WatchProc;
    windowClass.hInstance = g_hInst;
    windowClass.lpszClassName = WATCH_CLASS;
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return NULL;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    return CreateWindowExW(WS_EX_TOOLWINDOW, WATCH_CLASS, folder, WS_POPUP, 0, 0, 0, 0, NULL, NULL, g_hInst, NULL);
}

/* Claude created its notification-area icon (the window that holds it). */
static void CALLBACK TrayHostCreated(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object, LONG child, DWORD thread, DWORD time)
{
    (void)hook; (void)event; (void)thread; (void)time;
    if (object == OBJID_WINDOW && child == CHILDID_SELF && window && Tray_IsHost(window)) ScheduleTray();
}

static BOOL CALLBACK OtherButtonWindow(HWND window, LPARAM shown)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    return pid != g_watch.pid || window == (HWND)shown || !IsWindowVisible(window) || !IsButtonWindow(window);
}

/* `window` is alone under the profile's button, which the taskbar makes for it. */
static BOOL OnlyButtonWindow(HWND window)
{
    return EnumWindows(OtherButtonWindow, (LPARAM)window);
}

/* A window of the profile's Claude was shown: it gets the profile's ID (the
 * tag is kept current by refresh notices). */
static void CALLBACK WindowShown(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object, LONG child, DWORD thread, DWORD time)
{
    (void)hook; (void)event; (void)thread; (void)time;
    if (object != OBJID_WINDOW || child != CHILDID_SELF || !IsButtonWindow(window)) return;
    if (OnlyButtonWindow(window)) GetSystemTimeAsFileTime(&g_buttonSince);
    if (TagWindow(window, &g_watch, TAG_IF_NEEDED)) PostMessageW(g_watchWindow, WM_WATCH_REFRESH, 0, 0);
}

/* Waits for one of `handles`, at most `ms`, handling the watcher's messages
 * and WinEvents meanwhile: the index of the handle signaled, WAIT_TIMEOUT or
 * WAIT_FAILED. */
static DWORD PumpUntil(const HANDLE *handles, DWORD count, DWORD ms)
{
    ULONGLONG deadline = GetTickCount64() + ms;
    for (;;) {
        DWORD left = INFINITE, wait;
        MSG msg;
        if (ms != INFINITE) {
            ULONGLONG now = GetTickCount64();
            if (now >= deadline) return WAIT_TIMEOUT;
            left = (DWORD)(deadline - now);
        }
        wait = MsgWaitForMultipleObjects(count, handles, FALSE, left, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0 + count) {
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }
        if (wait < WAIT_OBJECT_0 + count) return wait - WAIT_OBJECT_0;
        return wait == WAIT_TIMEOUT ? WAIT_TIMEOUT : WAIT_FAILED;
    }
}

/* A process created its Chrome_MessageWindow (see Claude_UpdateRunning): a
 * look tells whether it is the profile's Claude. */
static void CALLBACK MessageWindowCreated(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object, LONG child, DWORD thread, DWORD time)
{
    WCHAR windowClass[32];
    (void)hook; (void)event; (void)thread; (void)time;
    if (object == OBJID_WINDOW && child == CHILDID_SELF && window && GetClassNameW(window, windowClass, ARRAYSIZE(windowClass)) &&
        CompareStringOrdinal(windowClass, -1, L"Chrome_MessageWindow", -1, FALSE) == CSTR_EQUAL && GetWindowTextLengthW(window) > 0)
        SetEvent(g_started);
}

/* Every process's window creations, where the profile's Claude shows its
 * start when nothing narrower can be watched. */
static HWINEVENTHOOK WatchEveryWindowCreation(const WCHAR *folder)
{
    HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, NULL, MessageWindowCreated, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!hook) Util_Log(L"taskbar watcher for %s: window creations cannot be watched (error %lu)", folder, GetLastError());
    return hook;
}

/* The profile's folder, where a starting Claude writes; one that cannot be
 * watched leaves every process's window creations. `*look` gets the handle
 * that tells when to look, `*change` the folder's. */
static void WatchForStart(const WCHAR *folder, const Profile *profile, HANDLE *look, HANDLE *change, HWINEVENTHOOK *hook)
{
    if (*hook) UnhookWinEvent(*hook);
    *hook = NULL;
    *change = FindFirstChangeNotificationW(profile->storageDir, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
    *look = *change != INVALID_HANDLE_VALUE ? *change : g_started;
    if (*change != INVALID_HANDLE_VALUE) return;
    Util_Log(L"taskbar watcher for %s: its folder cannot be watched (error %lu)", folder, GetLastError());
    *hook = WatchEveryWindowCreation(folder);
}

/* The profile's Claude runs now. Main's may just have moved its data: its
 * window is then named after the new folder. */
static BOOL HasStarted(Profile *profile)
{
    WCHAR local[MAX_PATH];
    if (Claude_IsRunning(profile)) return TRUE;
    return profile->isStock && !profile->movedFrom[0] && Util_LocalAppData(local, ARRAYSIZE(local)) &&
           Profiles_ResolveStorage(profile, local, g_watchPkg.family) && profile->movedFrom[0] && Claude_IsRunning(profile);
}

/* Handles of the wait for the profile's start, by index. */
enum { STARTUP_LOOK, STARTUP_QUIT, STARTUP_HANDOVER, STARTUP_LAUNCHED_EXIT, STARTUP_HANDLE_COUNT };

/* Waits, at most `ms`, for the profile's Claude to run: its index in `list`,
 * or -1 when it does not run in time or the profile is gone (logged unless
 * `ms` is 0, a single look); -1 with `interrupted` when the watcher is told to
 * stop or the wait fails (logged).
 * With the `pid` of the Claude just started, the window creations of that
 * process are watched. Without it (Windows opened Claude itself), or when that
 * process cannot be watched, the profile's folder is: a starting Claude
 * creates its lock file there right before its window and keeps writing under
 * it, and each change brings a look, then one more a moment later. So it is
 * for a moment once that process has exited: it handed over to another one
 * (on Windows 10, for Main), or gave up. Only a folder that cannot be watched
 * leaves every process's window creations to watch. */
static int WaitForProfile(const WCHAR *folder, DWORD pid, ProfileList *list, HANDLE quit, HANDLE handover, DWORD ms,
                          BOOL *interrupted)
{
    HANDLE handles[STARTUP_HANDLE_COUNT], process = NULL, change = INVALID_HANDLE_VALUE;
    HWINEVENTHOOK hook = NULL;
    ULONGLONG deadline = GetTickCount64() + ms;
    DWORD count = STARTUP_LAUNCHED_EXIT, recheckMs = INFINITE, openError;
    BOOL exited = FALSE;
    int i;
    if (interrupted) *interrupted = FALSE;
    Profiles_Load(list, &g_watchPkg);
    i = Profiles_Find(list, folder);
    if (i < 0) Util_Log(L"taskbar watcher for %s: the profile no longer exists", folder);
    if (i < 0 || list->items[i].running) return i;
    if (!ms) return -1;
    handles[STARTUP_LOOK] = g_started;
    handles[STARTUP_QUIT] = quit;
    handles[STARTUP_HANDOVER] = handover;
    ResetEvent(g_started);
    if (pid) {
        process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        openError = process ? ERROR_SUCCESS : GetLastError();
        if (process) {
            handles[count++] = process;
            hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, NULL, MessageWindowCreated, pid, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            if (!hook)
                Util_Log(L"taskbar watcher for %s: the windows of Claude pid %lu cannot be watched (error %lu): its folder is watched instead",
                         folder, pid, GetLastError());
        } else if (openError == ERROR_INVALID_PARAMETER) {
            exited = TRUE;                  /* already gone */
        } else {
            Util_Log(L"taskbar watcher for %s: Claude pid %lu cannot be waited for (error %lu): its folder is watched instead",
                     folder, pid, openError);
        }
    }
    if (exited) deadline = min(deadline, GetTickCount64() + START_HANDOVER_MS);
    if (!hook) WatchForStart(folder, &list->items[i], &handles[STARTUP_LOOK], &change, &hook);
    /* Armed before looking, so a start in between still counts. */
    for (;;) {
        ULONGLONG now;
        DWORD wait;
        if (HasStarted(&list->items[i])) break;
        now = GetTickCount64();
        if (now >= deadline) {
            if (exited) Util_Log(L"taskbar watcher for %s: Claude pid %lu ended without starting the profile", folder, pid);
            else Util_Log(L"taskbar watcher for %s: its Claude did not start within %lu s", folder, ms / 1000);
            i = -1;
            break;
        }
        wait = PumpUntil(handles, count, (DWORD)min(deadline - now, (ULONGLONG)recheckMs));
        recheckMs = INFINITE;
        if (wait == STARTUP_LOOK && change != INVALID_HANDLE_VALUE) {
            if (FindNextChangeNotification(change)) {
                recheckMs = START_RECHECK_MS;
            } else {
                Util_Log(L"taskbar watcher for %s: its folder can no longer be watched (error %lu)", folder, GetLastError());
                FindCloseChangeNotification(change);
                change = INVALID_HANDLE_VALUE;
                handles[STARTUP_LOOK] = g_started;
                hook = WatchEveryWindowCreation(folder);
            }
        } else if (wait == STARTUP_LAUNCHED_EXIT) {
            exited = TRUE;
            count = STARTUP_LAUNCHED_EXIT;   /* its handle, the last one, stays signaled */
            deadline = min(deadline, GetTickCount64() + START_HANDOVER_MS);
            WatchForStart(folder, &list->items[i], &handles[STARTUP_LOOK], &change, &hook);
        } else if (wait == STARTUP_QUIT || wait == STARTUP_HANDOVER || wait == WAIT_FAILED) {
            if (wait == WAIT_FAILED) Util_Log(L"taskbar watcher for %s: waiting for Claude to start failed (error %lu)", folder, GetLastError());
            if (interrupted) *interrupted = TRUE;
            i = -1;
            break;
        }
    }
    if (hook) UnhookWinEvent(hook);
    if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
    if (process) CloseHandle(process);
    if (i < 0) return -1;
    Profiles_Load(list, &g_watchPkg);
    i = Profiles_Find(list, folder);
    if (i >= 0 && list->items[i].running) return i;
    Util_Log(L"taskbar watcher for %s: its Claude was gone again at once", folder);
    return -1;
}

/* Handles of the watch of the profile's running Claude, by index. */
enum { RUNNING_CLAUDE_EXIT, RUNNING_QUIT, RUNNING_HANDOVER, RUNNING_HANDLE_COUNT };

/* Starts handed to this watcher and still queued are recorded. */
static void TakeQueuedStarts(void)
{
    MSG message;
    while (PeekMessageW(&message, g_watchWindow, WM_WATCH_REOPENED, WM_WATCH_REOPENED, PM_REMOVE)) DispatchMessageW(&message);
}

/* Watches the profile's running Claude (g_watch) until it exits: TRUE then,
 * also when it exited before it could be watched; FALSE when the watcher is
 * told to stop or cannot watch it. `ran` gets the package that Claude runs. */
static BOOL WatchClaude(HANDLE quit, HANDLE handover, WCHAR *ran, UINT32 ranCch)
{
    HANDLE process, handles[RUNNING_HANDLE_COUNT];
    FILETIME exited, kernel, user;
    HWINEVENTHOOK show, create;
    UINT32 cch = ranCch;
    DWORD wait, waitError;

    process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, g_watch.pid);
    if (!process) process = OpenProcess(SYNCHRONIZE, FALSE, g_watch.pid);
    if (!process) {
        DWORD error = GetLastError();
        if (error == ERROR_INVALID_PARAMETER) {
            Util_Log(L"taskbar watcher for %s: Claude pid %lu exited before it could be watched", g_watch.folder, g_watch.pid);
            StringCchCopyW(ran, ranCch, g_watchPkg.fullName);
        } else {
            Util_Log(L"taskbar watcher for %s: Claude pid %lu cannot be watched (error %lu)", g_watch.folder, g_watch.pid, error);
        }
        g_watch.pid = 0;
        return error == ERROR_INVALID_PARAMETER;
    }
    /* What was there before this Claude was there before its button. */
    if (!GetProcessTimes(process, &g_buttonSince, &exited, &kernel, &user)) ZeroMemory(&g_buttonSince, sizeof g_buttonSince);
    /* The starts that came to this watcher until now started this Claude or reached it. */
    TakeQueuedStarts();
    ResetEvent(g_reopened);
    if (GetPackageFullName(process, &cch, ran) != ERROR_SUCCESS) StringCchCopyW(ran, ranCch, g_watchPkg.fullName);
    show = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, WindowShown, g_watch.pid, 0, WINEVENT_OUTOFCONTEXT);
    if (!show) Util_Log(L"taskbar watcher for %s: Claude's windows cannot be watched (error %lu)", g_watch.folder, GetLastError());
    create = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, NULL, TrayHostCreated, g_watch.pid, 0, WINEVENT_OUTOFCONTEXT);
    if (!create)
        Util_Log(L"taskbar watcher for %s: Claude's notification-area icon cannot be watched (error %lu)", g_watch.folder, GetLastError());
    /* A window tagged by an earlier watcher (before an update) may show an
     * older badge. */
    if (TagProcessWindows(&g_watch, TAG_IF_NEEDED)) PostMessageW(g_watchWindow, WM_WATCH_REFRESH, 0, 0);
    ScheduleTray();                                    /* its icon may be there already */
    Util_Log(L"taskbar watcher for %s (Claude pid %lu)", g_watch.folder, g_watch.pid);

    handles[RUNNING_CLAUDE_EXIT] = process;
    handles[RUNNING_QUIT] = quit;
    handles[RUNNING_HANDOVER] = handover;
    wait = PumpUntil(handles, RUNNING_HANDLE_COUNT, INFINITE);
    waitError = wait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    /* What was under way for those windows ends with them; nothing tags them
     * again while they go back to Claude. */
    if (show) UnhookWinEvent(show);
    if (create) UnhookWinEvent(create);
    StopAwaitingShortcut();
    if (wait == RUNNING_QUIT) {                                 /* uninstall */
        TagProcessWindows(&g_watch, TAG_REMOVE);
        Tray_GiveBack(&g_watchPkg, g_watch.pid);
    } else if (wait != RUNNING_CLAUDE_EXIT && g_retagging) {   /* handover: the new watcher takes over */
        TagProcessWindows(&g_watch, TAG_FINISH);
    }
    KillTimer(g_watchWindow, TIMER_RETAG);
    g_retagging = FALSE;
    StopWatchingButtons();
    if (wait == WAIT_FAILED) Util_Log(L"taskbar watcher for %s: waiting for Claude failed (error %lu)", g_watch.folder, waitError);
    else if (wait != RUNNING_CLAUDE_EXIT)
        Util_Log(L"taskbar watcher for %s: ended for an %s", g_watch.folder, wait == RUNNING_QUIT ? L"uninstall" : L"install");
    g_watch.pid = 0;
    CloseHandle(process);
    return wait == RUNNING_CLAUDE_EXIT;
}

/* A newer start of the profile, come to this watcher, is still under way:
 * the profile runs (when `profile` is given), or the Claude started for it
 * lives on. */
static BOOL ReopenedClaudeLives(const Profile *profile)
{
    HANDLE process;
    BOOL alive;
    if (!g_reopenedPid || (profile && Claude_IsRunning(profile))) return TRUE;
    process = OpenProcess(SYNCHRONIZE, FALSE, g_reopenedPid);
    if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;   /* only a process gone is known to have ended */
    alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}

/* Handles of the wait for the end of a Claude update, by index. */
enum { UPDATE_ENDED, UPDATE_QUIT, UPDATE_HANDOVER, UPDATE_REOPENED, UPDATE_HANDLE_COUNT };

/* The profile's Claude has just exited. When it closed for an update, the
 * event set at the end of that update, waited for from now on, with other
 * starts held back; NULL otherwise. */
static HANDLE WatchUpdate(const WCHAR *folder)
{
    ProfileList list;
    HANDLE ended = NULL;
    int i;
    ClaudeUpdate_HoldStarts();   /* before its log is read: a click can come at once */
    Profiles_Load(&list, &g_watchPkg);
    i = Profiles_Find(&list, folder);
    if (i >= 0 && Claude_ClosedForUpdate(&g_watchPkg, &list.items[i])) {
        Util_Log(L"%s closed for a Claude update", folder);
        ended = ClaudeUpdate_Watch();
    }
    if (!ended) ClaudeUpdate_ReleaseStarts();
    return ended;
}

/* The profile's Claude, which has just exited, starts again: by itself, or the
 * user was quick. */
static BOOL StartsAgain(const WCHAR *folder)
{
    ProfileList list;
    int i;
    Profiles_Load(&list, &g_watchPkg);
    i = Profiles_Find(&list, folder);
    if (i < 0 || !(list.items[i].running || Claude_StartsAgain(&list.items[i]))) return FALSE;
    Util_Log(L"%s starts again", folder);
    return TRUE;
}

/* FALSE when the update has not ended at `deadline`, the watcher is told to
 * stop, or the user opened the profile meanwhile. */
static BOOL WaitForUpdate(const Profile *profile, const HANDLE *handles, ULONGLONG deadline)
{
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const DWORD wait = PumpUntil(handles, UPDATE_HANDLE_COUNT, now < deadline ? (DWORD)(deadline - now) : 0);
        if (wait == UPDATE_ENDED) return TRUE;
        if (wait == UPDATE_REOPENED && !ReopenedClaudeLives(profile)) {
            ResetEvent(g_reopened);
            continue;
        }
        if (wait == UPDATE_REOPENED) Util_Log(L"%s was opened again during the Claude update", profile->folder);
        else if (wait == UPDATE_QUIT || wait == UPDATE_HANDOVER) Util_Log(L"the watcher for %s was stopped during a Claude update", profile->folder);
        else if (wait == WAIT_TIMEOUT) Util_Log(L"no end of the Claude update that closed %s", profile->folder);
        else Util_Log(L"taskbar watcher for %s: waiting for the Claude update failed (error %lu)", profile->folder, GetLastError());
        return FALSE;
    }
}

/* The profile's Claude, which ran package `ran`, has closed for an update,
 * whose end sets `ended`. The profile opens again then: TRUE, with `pid` the
 * Claude started for it (0 when Windows started it). Windows itself opens the
 * stock profile again: that one is given a moment first. */
static BOOL ReopenAfterUpdate(const WCHAR *folder, const WCHAR *ran, HANDLE ended, HANDLE quit, HANDLE handover, DWORD *pid)
{
    const ULONGLONG deadline = GetTickCount64() + UPDATE_WAIT_MS;
    ProfileList list;
    ClaudePackage pkg;
    HANDLE handles[UPDATE_HANDLE_COUNT];
    BOOL over, interrupted = FALSE, identity = FALSE;
    HRESULT hr;
    int i;

    *pid = 0;
    Profiles_Load(&list, &g_watchPkg);
    if ((i = Profiles_Find(&list, folder)) < 0) {
        ClaudeUpdate_ReleaseStarts();
        return FALSE;
    }
    handles[UPDATE_ENDED] = ended;
    handles[UPDATE_QUIT] = quit;
    handles[UPDATE_HANDOVER] = handover;
    handles[UPDATE_REOPENED] = g_reopened;
    ClaudeUpdate_HoldStarts();   /* unless they are: the first steps of the update can be told late */
    /* The end can have come before the wait for it: the new package is there then. */
    over = (Claude_FindPackage(&pkg) && !Core_EqualsI(pkg.fullName, ran)) || WaitForUpdate(&list.items[i], handles, deadline);
    ClaudeUpdate_ReleaseStarts();
    if (!over) return FALSE;
    if (Claude_FindPackage(&pkg)) g_watchPkg = pkg;
    Util_Log(L"taskbar watcher for %s: the Claude update has ended, version %s is installed", folder, g_watchPkg.version);

    if (WaitForProfile(folder, 0, &list, quit, handover, list.items[i].isStock ? REOPEN_WAIT_MS : 0, &interrupted) >= 0) {
        Util_Log(L"%s is open again", folder);
        return TRUE;
    }
    if (interrupted || (i = Profiles_Find(&list, folder)) < 0) return FALSE;
    /* Listed a moment before the end, the new package can be refused until then. */
    while ((hr = Claude_Launch(&g_watchPkg, &list.items[i], NULL, pid, &identity)) == CLAUDE_BEING_UPDATED)
        if (!WaitForUpdate(&list.items[i], handles, deadline)) return FALSE;
    if (FAILED(hr)) {
        Util_Log(L"could not open %s again after the Claude update (0x%08lX)", folder, (unsigned long)hr);
        return FALSE;
    }
    Util_Log(L"opened %s again after the Claude update (pid %lu)%s", folder, *pid, identity ? L"" : L" without package identity");
    return TRUE;
}

/* The profile's mutex exists: this start goes to its watcher, which may be
 * about to end. The caller holds the registration lock, under which a
 * watcher's window and mutex come and go together: without a window, only a
 * passing look at the profile holds the mutex, and FALSE lets this watcher go
 * on. */
static BOOL HandStartToWatcher(const WCHAR *folder, DWORD pid)
{
    HWND watcher = FindWindowW(WATCH_CLASS, folder);
    if (!watcher) {
        Util_Log(L"taskbar watcher for %s: no watcher of the profile answers, this one watches it", folder);
        return FALSE;
    }
    if (PostMessageW(watcher, WM_WATCH_REOPENED, (WPARAM)pid, 0)) return TRUE;
    Util_Log(L"taskbar watcher for %s: Claude pid %lu could not go to the profile's watcher (error %lu), this one watches it",
             folder, pid, GetLastError());
    return FALSE;
}

/* Under the registration lock, before the watcher ends: a newer start of the
 * profile came to it and is still under way (`*pid` its Claude, 0 when
 * unknown). */
static BOOL TakeReopenedClaude(DWORD *pid)
{
    ProfileList list;
    int i;
    TakeQueuedStarts();
    if (WaitForSingleObject(g_reopened, 0) != WAIT_OBJECT_0) return FALSE;
    ResetEvent(g_reopened);
    if (!ReopenedClaudeLives(NULL)) {
        Profiles_Load(&list, &g_watchPkg);
        i = Profiles_Find(&list, g_watch.folder);
        if (i < 0 || !Claude_IsRunning(&list.items[i])) {
            Util_Log(L"taskbar watcher for %s: the start it was given (Claude pid %lu) has already ended", g_watch.folder, g_reopenedPid);
            return FALSE;
        }
    }
    *pid = g_reopenedPid;
    return TRUE;
}

/* `pid`: the Claude process just started for the profile, 0 when unknown.
 * `claudeRuns` is called each time the profile's Claude is found running,
 * `claudeClosed` each time it has closed. */
int Taskbar_WatchRun(const WCHAR *folder, DWORD pid, void (*claudeRuns)(const WCHAR *folder), void (*claudeClosed)(const WCHAR *folder))
{
    WCHAR name[80], ran[ARRAYSIZE(g_watchPkg.fullName)];
    ProfileList list;
    HANDLE mutex = NULL, quit = NULL, handover = NULL, registration;
    PIDLIST_ABSOLUTE apps = NULL;
    ULONG appsNotify = 0;
    HRESULT hr;
    int i, rc = 1;

    StringCchCopyW(g_watch.folder, ARRAYSIZE(g_watch.folder), folder);   /* the log names it */
    if (!Claude_FindPackage(&g_watchPkg)) {
        Util_Log(L"taskbar watcher for %s: Claude Desktop is not installed", folder);
        return 1;
    }
    registration = LockWatcherRegistration();
    if (!registration) {
        Util_Log(L"taskbar watcher for %s: could not lock watcher registration to start (error %lu)", folder, GetLastError());
        return 1;
    }
    if (!WatchMutexName(folder, name, ARRAYSIZE(name))) {
        Util_Log(L"taskbar watcher for %s could not start: no name for its mutex", folder);
        goto done;
    }
    mutex = CreateMutexW(NULL, FALSE, name);
    if (!mutex) {
        Util_Log(L"taskbar watcher for %s could not start: no mutex (error %lu)", folder, GetLastError());
        goto done;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS && HandStartToWatcher(folder, pid)) {
        rc = 0;
        goto done;
    }
    /* Asserted while no stop holds the registration lock: the program was uninstalled. */
    quit = CreateEventW(NULL, TRUE, FALSE, WATCH_QUIT_EVENT);
    if (!quit) {
        Util_Log(L"taskbar watcher for %s could not start: no quit request (error %lu)", folder, GetLastError());
        goto done;
    }
    if (WaitForSingleObject(quit, 0) == WAIT_OBJECT_0) {
        Util_Log(L"taskbar watcher for %s: not started after the uninstall", folder);
        rc = 0;
        goto done;
    }
    if ((handover = CreateEventW(NULL, TRUE, FALSE, WATCH_HANDOVER_EVENT)) == NULL ||
        (g_started = CreateEventW(NULL, FALSE, FALSE, NULL)) == NULL ||
        (g_reopened = CreateEventW(NULL, TRUE, FALSE, NULL)) == NULL ||
        (g_watchWindow = CreateWatchWindow(folder)) == NULL) {
        Util_Log(L"taskbar watcher for %s could not start: no events or window (error %lu)", folder, GetLastError());
        goto done;
    }
    UnlockWatcherRegistration(registration);
    registration = NULL;
    rc = 0;
    ClaudeUpdate_Watch();   /* the first steps of an update come before it closes Claude */
    hr = SHGetKnownFolderIDList(&FOLDERID_AppsFolder, 0, NULL, &apps);
    if (SUCCEEDED(hr)) {
        SHChangeNotifyEntry entry;
        entry.pidl = apps;
        entry.fRecursive = FALSE;
        appsNotify = SHChangeNotifyRegister(g_watchWindow, SHCNRF_ShellLevel | SHCNRF_NewDelivery, SHCNE_UPDATEDIR,
                                            WM_WATCH_APPS, 1, &entry);
        if (!appsNotify) Util_Log(L"taskbar watcher for %s: the Apps folder's changes cannot be followed", folder);
    } else {
        Util_Log(L"taskbar watcher for %s: the Apps folder cannot be found (0x%08lX)", folder, (unsigned long)hr);
    }
    for (;;) {
        i = WaitForProfile(folder, pid, &list, quit, handover, START_WAIT_MS, NULL);
        if (i >= 0 && !PrepareTag(&g_watchPkg, &list.items[i], &g_watch)) {
            Util_Log(L"taskbar watcher for %s: its badged icon could not be made", folder);
        } else if (i >= 0) {
            claudeRuns(folder);
            if (WatchClaude(quit, handover, ran, ARRAYSIZE(ran))) {
                HANDLE ended = WatchUpdate(folder);   /* first: an update can end 0.2 s after Claude */
                claudeClosed(folder);
                pid = 0;
                if (ended ? ReopenAfterUpdate(folder, ran, ended, quit, handover, &pid) : StartsAgain(folder)) continue;
            }
        }
        /* The watcher ends, unless the profile was opened again meanwhile; a
         * stop request ends it at once. */
        registration = LockRegistrationToEnd(quit, handover);
        if (!registration || !TakeReopenedClaude(&pid)) break;
        UnlockWatcherRegistration(registration);
        registration = NULL;
        Util_Log(L"taskbar watcher for %s goes on: the profile was opened again (Claude pid %lu)", folder, pid);
    }
    ClaudeUpdate_StopWatching();
    if (appsNotify) SHChangeNotifyDeregister(appsNotify);
    if (apps) CoTaskMemFree(apps);
    if (g_uia) IUIAutomation_Release(g_uia);

done:
    if (g_watchWindow) DestroyWindow(g_watchWindow);
    if (g_started) CloseHandle(g_started);
    if (g_reopened) CloseHandle(g_reopened);
    if (quit) CloseHandle(quit);
    if (handover) CloseHandle(handover);
    if (mutex) CloseHandle(mutex);
    UnlockWatcherRegistration(registration);
    return rc;
}
