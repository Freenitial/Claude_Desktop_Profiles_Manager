/*
 * Clicks on notifications: Claude's, and the manager's own.
 *
 * Every Claude window shows its notifications under the one identity of
 * Claude's package. On a click, the window that showed the notification is
 * told, and comes forward on what it was about; but Windows also starts the
 * package's entry, without --user-data-dir: the main profile, whose window
 * then covers the right one, or which opens when it was closed.
 *
 * Windows starts nothing when the identity names an activator, a COM class
 * that gets the click instead: CustomActivator under
 * HKCU\Software\Classes\AppUserModelId\<identity>, which it reads before the
 * package's manifest. That class is here: Windows starts this program for the
 * click (--notification). It lets the window that was told come forward, and
 * opens a profile itself only when none does: the notification was left by a
 * Claude closed since.
 *
 * The manager's own notification tells of a new version (announce.c): a click
 * on it opens the manager.
 */
#include "app.h"
#include <NotificationActivationCallback.h>
#include <commctrl.h>
#include <objbase.h>

#define CLICK_WAIT_MS  20000   /* Windows calls right after it started this process */
#define FRONT_WAIT_MS  1500    /* the window that was told shows within a few tenths of a second */
#define ANSWER_WAIT_MS 500     /* the same after a button: most answers bring no window forward, and the user goes on where they were */
#define OPEN_WAIT_MS   15000   /* a Claude that starts shows its window within a few seconds */
#define MANAGER_WAIT_MS 5000
#define PLACE_TRIES    20      /* PLACE_TRY_MS apart: a window announced in front gets there at once, or not without help */
#define PLACE_TRY_MS   25

/* {880CC9B1-FC81-4D97-BFB7-D39EDF598CFE} */
#define ACTIVATOR_TEXT L"{880CC9B1-FC81-4D97-BFB7-D39EDF598CFE}"
static const CLSID kActivator = { 0x880CC9B1, 0xFC81, 0x4D97, { 0xBF, 0xB7, 0xD3, 0x9E, 0xDF, 0x59, 0x8C, 0xFE } };

#define REG_ACTIVATOR    L"Software\\Classes\\CLSID\\" ACTIVATOR_TEXT
#define REG_IDENTITIES   L"Software\\Classes\\AppUserModelId\\"
#define ACTIVATOR_VALUE  L"CustomActivator"

/* ----------------------------------------------------------- registration */

/* The identities whose clicks come here: the manager's own, then Claude's. */
static BOOL IdentityKey(int index, WCHAR *key, size_t cch)
{
    WCHAR identity[CLAUDE_IDENTITY_CCH];
    if (!index) return SUCCEEDED(StringCchCopyW(key, cch, REG_IDENTITIES APP_MANAGER_AUMID));
    return Claude_Identity(index - 1, identity, ARRAYSIZE(identity)) && SUCCEEDED(StringCchPrintfW(key, cch, REG_IDENTITIES L"%s", identity));
}

/* Whose the clicks on this identity's notifications are. */
static BOOL ReadActivator(const WCHAR *key, WCHAR *activator, size_t cch)
{
    return Util_RegGetString(HKEY_CURRENT_USER, key, ACTIVATOR_VALUE, activator, cch) && activator[0];
}

/* Windows gives the clicks on Claude's notifications to this program. The
 * class comes first: an identity never names one that is not there. An
 * activator of someone else's is left. */
BOOL Notify_Register(const WCHAR *exe)
{
    WCHAR command[MAX_PATH + 32], key[MAX_PATH], activator[64];
    BOOL ok;
    int i;
    ok = SUCCEEDED(StringCchPrintfW(command, ARRAYSIZE(command), L"\"%s\" --notification", exe)) &&
         Util_RegSetStringIfDifferent(HKEY_CURRENT_USER, REG_ACTIVATOR, NULL, APP_NAME, NULL) &&
         Util_RegSetStringIfDifferent(HKEY_CURRENT_USER, REG_ACTIVATOR L"\\LocalServer32", NULL, command, NULL);
    for (i = 0; ok && IdentityKey(i, key, ARRAYSIZE(key)); i++) {
        if (!ReadActivator(key, activator, ARRAYSIZE(activator)))
            ok = Util_RegSetString(HKEY_CURRENT_USER, key, ACTIVATOR_VALUE, ACTIVATOR_TEXT);
        else if (!Core_EqualsI(activator, ACTIVATOR_TEXT))
            Util_Log(L"left the notifications of %s to %s", key, activator);
    }
    return ok;
}

/* The key goes when nothing is left in it. */
static void RemoveIfEmpty(const WCHAR *path)
{
    HKEY key;
    DWORD subkeys = 1, values = 1;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return;
    RegQueryInfoKeyW(key, NULL, NULL, NULL, &subkeys, NULL, NULL, &values, NULL, NULL, NULL, NULL);
    RegCloseKey(key);
    if (!subkeys && !values) RegDeleteKeyW(HKEY_CURRENT_USER, path);
}

/* At uninstall: clicks go back to Claude. */
void Notify_Unregister(void)
{
    WCHAR key[MAX_PATH], activator[64];
    LSTATUS status;
    int i;
    for (i = 0; IdentityKey(i, key, ARRAYSIZE(key)); i++) {
        if (!ReadActivator(key, activator, ARRAYSIZE(activator)) || !Core_EqualsI(activator, ACTIVATOR_TEXT)) continue;
        if ((status = Util_RegDeleteValue(HKEY_CURRENT_USER, key, ACTIVATOR_VALUE)) != ERROR_SUCCESS)
            Util_Log(L"could not give the notifications of %s back (error %ld)", key, status);
        RemoveIfEmpty(key);
    }
    if ((status = Util_RegDeleteTree(HKEY_CURRENT_USER, REG_ACTIVATOR)) != ERROR_SUCCESS)
        Util_Log(L"could not remove the key %s (error %ld)", REG_ACTIVATOR, status);
}

/* ------------------------------------------------------- windows in front */

static struct {
    HWINEVENTHOOK      events;    /* each window that comes to the front */
    HWND               ours;      /* in front from the click until this process ends, never shown */
    HWND               latest;    /* the last one that came... */
    BOOL               came;      /* ...since this was last cleared */
    const ProfileList *list;      /* whose windows count, once it is read */
    const Profile     *profile;   /* the one whose window came... */
    HWND               window;    /* ...and that window */
    BOOL               found;
} g_front;

static void LookInFront(HWND window)
{
    DWORD pid = 0;
    int i;
    if (window) GetWindowThreadProcessId(window, &pid);
    for (i = 0; pid && g_front.list && i < g_front.list->count && !g_front.found; i++) {
        const Profile *p = &g_front.list->items[i];
        if (!p->running || p->pid != pid) continue;
        g_front.profile = p;
        g_front.window = window;
        g_front.found = TRUE;
    }
}

static void CALLBACK FrontChanged(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object, LONG child, DWORD thread, DWORD time)
{
    (void)hook; (void)event; (void)object; (void)child; (void)thread; (void)time;
    if (window == g_front.ours) return;
    g_front.latest = window;
    g_front.came = TRUE;
    LookInFront(window);
}

/* Any window may come to the front: Windows tells the one that showed the
 * notification once this program has answered. Windows 10 takes that leave
 * only from the program in front, not from one it merely lets come there
 * (the call then answers yes, and nobody can come): a window of ours goes in
 * front first, and stays there as long as the leave must last. What comes is
 * followed from before: a window already on its way is not missed. */
static void LetWindowsComeForward(void)
{
    if (!g_front.events)
        g_front.events = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, FrontChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (!g_front.ours) g_front.ours = CreateWindowExW(WS_EX_TOOLWINDOW, WC_STATICW, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, g_hInst, NULL);
    if (g_front.ours) SetForegroundWindow(g_front.ours);
    AllowSetForegroundWindow(ASFW_ANY);
}

/* The window the user goes on with has the focus again. */
static void LeaveFront(void)
{
    if (g_front.events) UnhookWinEvent(g_front.events);
    if (g_front.ours) DestroyWindow(g_front.ours);
    ZeroMemory(&g_front, sizeof g_front);
}

/* ---------------------------------------------------------------- the class */

static BOOL g_clicked;           /* Windows gave a click... */
static BOOL g_clickedOurs;       /* ...on the manager's own notification... */
static WCHAR g_arguments[256];   /* ...with what the notification says of it: "" for the notification itself, else its button */

static HRESULT STDMETHODCALLTYPE ActivatorQuery(INotificationActivationCallback *This, REFIID iid, void **out)
{
    const BOOL known = IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_INotificationActivationCallback);
    *out = known ? This : NULL;
    return known ? S_OK : E_NOINTERFACE;
}

/* Both objects are static: this process ends with its click. */
static ULONG STDMETHODCALLTYPE ActivatorReference(INotificationActivationCallback *This)
{
    (void)This;
    return 1;
}

static HRESULT STDMETHODCALLTYPE ActivatorClicked(INotificationActivationCallback *This, LPCWSTR identity, LPCWSTR arguments,
                                                  const NOTIFICATION_USER_INPUT_DATA *input, ULONG inputCount)
{
    (void)This; (void)input; (void)inputCount;
    LetWindowsComeForward();
    g_clickedOurs = identity && Core_EqualsI(identity, APP_MANAGER_AUMID);
    (void)StringCchCopyW(g_arguments, ARRAYSIZE(g_arguments), arguments ? arguments : L"");   /* truncates if longer */
    g_clicked = TRUE;
    return S_OK;
}

static INotificationActivationCallbackVtbl g_activatorVtbl = { ActivatorQuery, ActivatorReference, ActivatorReference, ActivatorClicked };
static INotificationActivationCallback g_activator = { &g_activatorVtbl };

static HRESULT STDMETHODCALLTYPE FactoryQuery(IClassFactory *This, REFIID iid, void **out)
{
    const BOOL known = IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IClassFactory);
    *out = known ? This : NULL;
    return known ? S_OK : E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE FactoryReference(IClassFactory *This)
{
    (void)This;
    return 1;
}

static HRESULT STDMETHODCALLTYPE FactoryCreate(IClassFactory *This, IUnknown *outer, REFIID iid, void **out)
{
    (void)This;
    *out = NULL;
    return outer ? CLASS_E_NOAGGREGATION : ActivatorQuery(&g_activator, iid, out);
}

static HRESULT STDMETHODCALLTYPE FactoryLock(IClassFactory *This, BOOL lock)
{
    (void)This; (void)lock;
    return S_OK;
}

static IClassFactoryVtbl g_factoryVtbl = { FactoryQuery, FactoryReference, FactoryReference, FactoryCreate, FactoryLock };
static IClassFactory g_factory = { &g_factoryVtbl };

/* Messages handled (COM's calls and window events come with them) until
 * `*done` (NULL: nothing to wait for) or the time is up. */
static BOOL PumpUntilSet(const BOOL *done, DWORD milliseconds)
{
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    ULONGLONG now;
    MSG message;
    while (!(done && *done) && (now = GetTickCount64()) < deadline) {
        MsgWaitForMultipleObjectsEx(0, NULL, (DWORD)(deadline - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    return done && *done;
}

/* ---------------------------------------------------------- after a click */

/* `window` was announced in front, before it has its place there: this
 * program, in front until then, must not leave meanwhile, and gives it. */
static void GivePlace(HWND window)
{
    int i;
    for (i = 0; i < PLACE_TRIES && GetForegroundWindow() != window; i++) {
        SetForegroundWindow(window);
        PumpUntilSet(NULL, PLACE_TRY_MS);
    }
}

/* The profile whose Claude is in front, or comes there in time: the one that
 * was told. */
static const Profile *ProfileInFront(const ProfileList *list, DWORD milliseconds)
{
    g_front.list = list;
    LookInFront(g_front.latest);
    LookInFront(GetForegroundWindow());
    if (!PumpUntilSet(&g_front.found, milliseconds)) return NULL;
    GivePlace(g_front.window);
    return g_front.profile;
}

/* A button's answer is for the window that showed it alone, and may leave it
 * behind (Allow, Deny): this process then ends, and the window the user was
 * in has the focus again. For the notification itself, no window in front
 * means that none was told: the Claude used last opens, else the default
 * profile. */
static int FollowClick(const WCHAR *arguments)
{
    ProfileList list;
    ClaudePackage pkg;
    const Profile *front;
    int i, running = 0, target, result;
    Claude_FindPackage(&pkg);
    Profiles_Load(&list, &pkg);
    Taskbar_WatchLost(&list);
    for (i = 0; i < list.count; i++) running += list.items[i].running != FALSE;
    front = running ? ProfileInFront(&list, arguments[0] ? ANSWER_WAIT_MS : FRONT_WAIT_MS) : NULL;
    if (front) Util_Log(L"notification clicked: %s is in front", front->folder);
    if (front || (running && arguments[0])) return 0;
    target = running ? Claude_TopmostProfile(&list) : -1;
    for (i = 0; target < 0 && running && i < list.count; i++) if (list.items[i].running) target = i;   /* only in the notification area */
    if (target < 0) target = Profiles_DefaultIndex(&list);
    if (target < 0) return 1;
    Util_Log(L"notification clicked: no window came forward, opening %s", list.items[target].folder);
    Theme_Init();   /* Launcher_Run may have something to say */
    g_front.came = FALSE;
    result = Launcher_Run(list.items[target].folder, NULL);
    if (result == 0 && PumpUntilSet(&g_front.came, OPEN_WAIT_MS)) GivePlace(g_front.latest);   /* its window, once it shows */
    return result;
}

/* A click on the manager's own notification. */
static int OpenManager(void)
{
    g_front.came = FALSE;
    if (!Launcher_OpenManager()) return 1;
    if (PumpUntilSet(&g_front.came, MANAGER_WAIT_MS)) GivePlace(g_front.latest);
    return 0;
}

/* --notification: started by Windows for a click. */
int Notify_Serve(void)
{
    DWORD registration = 0;
    HRESULT hr = CoRegisterClassObject(&kActivator, (IUnknown *)&g_factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &registration);
    BOOL clicked;
    int result;
    if (FAILED(hr)) {
        Util_Log(L"could not take the click on a notification (0x%08lX)", (unsigned long)hr);
        return 1;
    }
    clicked = PumpUntilSet(&g_clicked, CLICK_WAIT_MS);
    CoRevokeClassObject(registration);   /* the next click starts another process */
    if (!clicked) {
        Util_Log(L"no click on a notification came");
        return 1;
    }
    result = g_clickedOurs ? OpenManager() : FollowClick(g_arguments);
    LeaveFront();
    return result;
}
