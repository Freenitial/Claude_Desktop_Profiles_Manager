/*
 * A profile's latest sessions in the menu Windows opens at a right click on
 * its taskbar button or its pinned icon: the jump list of the profile's
 * AppUserModelID, which any program of the user may write. Choosing a session
 * opens it in that profile (--launch "<folder>" <session>).
 *
 * Windows keeps the list while nothing here runs. While the profile's Claude
 * runs, its watcher writes it: a thread of its own follows the profile's
 * session entries, without polling (Recent_Follow). Otherwise the manager
 * does, from what it read for its sessions view (Recent_Collect,
 * Recent_Write). It is written only when what it shows changed: a mark of
 * what it last showed is kept under REG_RECENT.
 *
 * A session the user takes off (Remove from this list) comes back once it is
 * used again. With Windows' recently opened items turned off, there is no
 * list.
 */
#include "app.h"
#include <objbase.h>
#include <shlobj.h>
#include <propsys.h>
#include <propkey.h>

#define RECENT_SUBKEY       L"Recent"   /* a value per profile, its mark; a key per profile, the sessions taken off */
#define REG_RECENT          REG_ROOT L"\\" RECENT_SUBKEY
#define RECENT_MUTEX        L"Local\\ClaudeDesktopProfilesManager.Recent"
#define FOLLOWER_EVENT      RECENT_MUTEX L"."   /* and the profile's folder, hashed: asks its follower to write the list again */
#define MARK_FORMAT         1        /* in every mark: another one writes every list again */
#define MARK_CCH            17       /* a 64-bit hash in hexadecimal digits */
#define TIME_CCH            21       /* a 64-bit number in decimal digits */
#define LISTS_LOCK_WAIT_MS  5000

/* A follower reads as soon as Claude runs, then once each burst of changes
 * has ended. While Claude works it changes its entries all the time: reading
 * and writing then take a hundredth of the time at most, once a second. */
#define FOLLOW_SETTLE_MS    250
#define REST_FACTOR         100
#define REST_MIN_MS         1000
#define REST_MAX_MS         30000
#define FOLLOW_STOP_MS      5000

typedef struct RecentSession {
    WCHAR id[SESSION_ID_CCH];
    WCHAR title[SESSION_TITLE_CCH];     /* "": untitled */
    WCHAR cwd[MAX_PATH];                /* "": without a folder */
} RecentSession;

typedef struct RecentList {
    WCHAR         folder[FOLDER_CCH];   /* the profile's */
    RecentSession session[RECENT_SESSIONS];   /* the latest first */
    int           count;
} RecentList;

struct RecentBatch {
    int        count;
    RecentList list[1];                 /* `count` of them */
};

/* ------------------------------------------------------- what a list shows */

static BOOL TakenOffKey(const WCHAR *folder, WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchPrintfW(out, cch, RECENT_SUBKEY L"\\%s", folder));
}

/* When the user took session `id` off the list of `folder` (ms since 1970),
 * 0 when they did not. */
static ULONGLONG TakenOffAt(const WCHAR *folder, const WCHAR *id)
{
    WCHAR key[MAX_PATH], time[TIME_CCH];
    if (FAILED(StringCchPrintfW(key, ARRAYSIZE(key), REG_RECENT L"\\%s", folder)) ||
        !Util_RegGetString(HKEY_CURRENT_USER, key, id, time, ARRAYSIZE(time)))
        return 0;
    return _wcstoui64(time, NULL, 10);
}

static const SessionEntry *EntryOf(const SessionSet *set, int row, int profile)
{
    int entry = set->rows[row].entry[profile];
    return entry >= 0 ? &set->entries[entry] : NULL;
}

typedef struct LatestFirst {
    const SessionSet *set;
    int               profile;
} LatestFirst;

static int __cdecl CompareActivity(void *context, const void *a, const void *b)
{
    const LatestFirst *order = (const LatestFirst *)context;
    const int x = *(const int *)a, y = *(const int *)b;
    const ULONGLONG first = EntryOf(order->set, x, order->profile)->lastActivity, second = EntryOf(order->set, y, order->profile)->lastActivity;
    if (first != second) return first > second ? -1 : 1;
    return CompareStringOrdinal(order->set->rows[x].key, -1, order->set->rows[y].key, -1, TRUE) - CSTR_EQUAL;
}

/* Session `row` has a conversation to open: `set` knows it, or (`latest`
 * given: a set without transcripts) it was in the list last read, or it is
 * looked for on disk. */
static BOOL HasConversation(const SessionRow *row, const RecentList *latest)
{
    int i;
    if (!latest) return row->transcript;
    for (i = 0; i < latest->count; i++)
        if (Core_EqualsI(latest->session[i].id, row->key)) return TRUE;
    return SessionStore_HasTranscript(row->key);
}

/* The latest sessions profile `profile` of `set` lists: not archived, not
 * about to be removed, not taken off since they were used, and with a
 * conversation (asked of the latest ones only). */
static void Pick(const SessionSet *set, int profile, const RecentList *latest, RecentList *list)
{
    const Profile *owner = &set->profiles.items[profile];
    LatestFirst order = { set, profile };
    int *rows = (int *)HeapAlloc(GetProcessHeap(), 0, (size_t)max(set->rowCount, 1) * sizeof *rows), count = 0, r, i;
    ZeroMemory(list, sizeof *list);
    StringCchCopyW(list->folder, ARRAYSIZE(list->folder), owner->folder);
    if (!rows) return;
    for (r = 0; r < set->rowCount; r++) {
        const SessionEntry *entry = EntryOf(set, r, profile);
        if (entry && !entry->archived && !entry->pendingRemove && Core_IsUuid(set->rows[r].key)) rows[count++] = r;
    }
    if (count > 1) qsort_s(rows, (size_t)count, sizeof *rows, CompareActivity, &order);
    for (i = 0; i < count && list->count < RECENT_SESSIONS; i++) {
        const SessionRow *row = &set->rows[rows[i]];
        const SessionEntry *entry = EntryOf(set, rows[i], profile);
        RecentSession *session = &list->session[list->count];
        if (TakenOffAt(list->folder, row->key) >= max(entry->lastActivity, 1) || !HasConversation(row, latest)) continue;
        StringCchCopyW(session->id, ARRAYSIZE(session->id), row->key);
        StringCchCopyW(session->title, ARRAYSIZE(session->title), entry->pendingTitle[0] ? entry->pendingTitle : entry->title);
        if (!Core_InScratchArea(owner, row->cwd)) StringCchCopyW(session->cwd, ARRAYSIZE(session->cwd), row->cwd);
        list->count++;
    }
    HeapFree(GetProcessHeap(), 0, rows);
}

/* The mark of a list: what it shows, in the current language. */
static void Mark(const RecentList *list, WCHAR *out, size_t cch)
{
    const int form[] = { MARK_FORMAT, Localize_EffectiveLanguage(), list->count };
    ULONGLONG hash = Core_HashBytes(CORE_HASH_START, form, sizeof form);
    int i;
    for (i = 0; i < list->count; i++) {
        hash = Core_HashText(hash, list->session[i].id);
        hash = Core_HashText(hash, list->session[i].title);
        hash = Core_HashText(hash, list->session[i].cwd);
    }
    StringCchPrintfW(out, cch, L"%016I64x", hash);
}

/* The profile's list shows `list` already. */
static BOOL IsShown(const RecentList *list)
{
    WCHAR mark[MARK_CCH], shown[MARK_CCH];
    Mark(list, mark, ARRAYSIZE(mark));
    return Util_RegGetString(HKEY_CURRENT_USER, REG_RECENT, list->folder, shown, ARRAYSIZE(shown)) && wcscmp(mark, shown) == 0;
}

/* Keeps a value in key `subkey` of REG_ROOT, which is opened, not created:
 * once the program is uninstalled nothing is kept, and a deleted key takes no
 * new subkey. */
static void Keep(const WCHAR *subkey, const WCHAR *value, const WCHAR *data)
{
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_ROOT, 0, KEY_CREATE_SUB_KEY, &root) != ERROR_SUCCESS) return;
    if (!Util_RegSetString(root, subkey, value, data) && GetLastError() != ERROR_KEY_DELETED)
        Util_Log(L"could not keep %s under %s (error %lu)", value, subkey, GetLastError());
    RegCloseKey(root);
}

/* ------------------------------------------------------------ Windows' list */

static HRESULT SetTitle(IShellLinkW *link, const WCHAR *title)
{
    IPropertyStore *store = NULL;
    PROPVARIANT value;
    HRESULT hr = IShellLinkW_QueryInterface(link, &IID_IPropertyStore, (void **)&store);
    if (FAILED(hr)) return hr;
    PropVariantInit(&value);
    value.vt = VT_LPWSTR;
    value.pwszVal = (WCHAR *)title;   /* copied by the store */
    hr = IPropertyStore_SetValue(store, &PKEY_Title, &value);
    if (SUCCEEDED(hr)) hr = IPropertyStore_Commit(store);
    IPropertyStore_Release(store);
    return hr;
}

static HRESULT AddSession(IObjectCollection *items, const WCHAR *exe, const WCHAR *icon, const WCHAR *folder, const RecentSession *session)
{
    IShellLinkW *link = NULL;
    WCHAR args[FOLDER_CCH + SESSION_ID_CCH + 16];
    HRESULT hr = StringCchPrintfW(args, ARRAYSIZE(args), L"--launch \"%s\" %s", folder, session->id);
    if (SUCCEEDED(hr)) hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link);
    if (FAILED(hr)) return hr;
    hr = IShellLinkW_SetPath(link, exe);
    if (SUCCEEDED(hr)) hr = IShellLinkW_SetArguments(link, args);
    if (SUCCEEDED(hr)) hr = IShellLinkW_SetIconLocation(link, icon, 0);
    if (SUCCEEDED(hr)) hr = IShellLinkW_SetDescription(link, session->cwd);   /* its tooltip */
    if (SUCCEEDED(hr)) hr = SetTitle(link, session->title[0] ? session->title : TR(L"Untitled session"));
    if (SUCCEEDED(hr)) hr = IObjectCollection_AddObject(items, (IUnknown *)link);
    IShellLinkW_Release(link);
    return hr;
}

/* The session an item of ours opens: the end of its arguments. */
static BOOL SessionOfItem(IShellLinkW *link, WCHAR *id, size_t cch)
{
    WCHAR args[FOLDER_CCH + SESSION_ID_CCH + 16], *last;
    return SUCCEEDED(IShellLinkW_GetArguments(link, args, ARRAYSIZE(args))) && (last = wcsrchr(args, L' ')) != NULL &&
           SUCCEEDED(StringCchCopyW(id, cch, last + 1)) && Core_IsUuid(id);
}

/* The sessions the user took off since the list was last written, kept and
 * left out of `list`: Windows refuses a list that brings one back. */
static void LeaveOutTakenOff(RecentList *list, IObjectArray *removed)
{
    WCHAR key[MAX_PATH], id[SESSION_ID_CCH], now[TIME_CCH];
    UINT count = 0, i;
    int s;
    if (!removed || FAILED(IObjectArray_GetCount(removed, &count)) || !TakenOffKey(list->folder, key, ARRAYSIZE(key))) return;
    StringCchPrintfW(now, ARRAYSIZE(now), L"%I64u", Util_UnixTimeMs());
    for (i = 0; i < count; i++) {
        IShellLinkW *link = NULL;
        BOOL named;
        if (FAILED(IObjectArray_GetAt(removed, i, &IID_IShellLinkW, (void **)&link))) continue;
        named = SessionOfItem(link, id, ARRAYSIZE(id));
        IShellLinkW_Release(link);
        if (!named) continue;
        Keep(key, id, now);
        for (s = 0; s < list->count && !Core_EqualsI(list->session[s].id, id); s++) {}
        if (s == list->count) continue;
        for (list->count--; s < list->count; s++) list->session[s] = list->session[s + 1];
    }
}

/* The first `count` sessions of `list` in the list begun. */
static HRESULT AddCategory(ICustomDestinationList *destinations, const Profile *profile, const WCHAR *exe, const RecentList *list, int count)
{
    IObjectCollection *items = NULL;
    IObjectArray *shown = NULL;
    ClaudePackage pkg;
    WCHAR icon[MAX_PATH];
    HRESULT hr = CoCreateInstance(&CLSID_EnumerableObjectCollection, NULL, CLSCTX_INPROC_SERVER, &IID_IObjectCollection, (void **)&items);
    int i;
    if (FAILED(hr)) return hr;
    Claude_FindPackage(&pkg);
    if (!Icons_Ensure(&pkg, profile, icon, ARRAYSIZE(icon))) hr = StringCchCopyW(icon, ARRAYSIZE(icon), exe);
    for (i = 0; SUCCEEDED(hr) && i < count; i++) hr = AddSession(items, exe, icon, list->folder, &list->session[i]);
    if (SUCCEEDED(hr)) hr = IObjectCollection_QueryInterface(items, &IID_IObjectArray, (void **)&shown);
    if (SUCCEEDED(hr)) {
        hr = ICustomDestinationList_AppendCategory(destinations, TR(L"Recent sessions"), shown);
        IObjectArray_Release(shown);
    }
    IObjectCollection_Release(items);
    return hr;
}

/* `list`, without what the user took off, in the place of the list Windows
 * has for the profile. No list is left when it is empty, or when Windows'
 * recently opened items are turned off (it then takes none). */
static HRESULT ReplaceList(const Profile *profile, const WCHAR *exe, RecentList *list)
{
    ICustomDestinationList *destinations = NULL;
    IObjectArray *removed = NULL;
    WCHAR aumid[AUMID_CCH];
    UINT slots = 0;
    HRESULT hr;
    int count;
    Core_ProfileAumid(profile->folder, aumid, ARRAYSIZE(aumid));
    hr = CoCreateInstance(&CLSID_DestinationList, NULL, CLSCTX_INPROC_SERVER, &IID_ICustomDestinationList, (void **)&destinations);
    if (FAILED(hr)) return hr;
    hr = ICustomDestinationList_SetAppID(destinations, aumid);
    if (SUCCEEDED(hr)) hr = ICustomDestinationList_BeginList(destinations, &slots, &IID_IObjectArray, (void **)&removed);
    if (SUCCEEDED(hr)) {
        LeaveOutTakenOff(list, removed);
        if (removed) IObjectArray_Release(removed);
        count = (int)min((UINT)list->count, slots);
        if (count > 0) hr = AddCategory(destinations, profile, exe, list, count);
        if (SUCCEEDED(hr) && count > 0) {
            hr = ICustomDestinationList_CommitList(destinations);
        } else {
            ICustomDestinationList_AbortList(destinations);
            if (hr == E_ACCESSDENIED || count == 0) hr = ICustomDestinationList_DeleteList(destinations, aumid);
        }
    }
    ICustomDestinationList_Release(destinations);
    return hr;
}

/* The lists have one writer at a time, and none once the program is
 * uninstalled: the last one to take the lock then deletes them
 * (Recent_Forget), and REG_ROOT is gone. */
static HANDLE LockLists(void)
{
    return Util_Lock(RECENT_MUTEX, LISTS_LOCK_WAIT_MS);
}

/* `list` in its profile's menu, unless the menu shows it already (`always`:
 * also then). The profile is read again: its name and color, which the icons
 * show, can have changed, and it can be gone. TRUE when it was written; a
 * list Windows refused counts, and is tried again once it changes. */
static BOOL WriteList(RecentList *list, BOOL always)
{
    ProfileList profiles;
    WCHAR exe[MAX_PATH], mark[MARK_CCH];
    HANDLE mutex;
    HRESULT hr, com;
    BOOL written = FALSE;
    int p;
    if ((!always && IsShown(list)) || !Util_InstallExe(exe, ARRAYSIZE(exe)) || !Util_FileExists(exe) || (mutex = LockLists()) == NULL) return FALSE;
    if (Util_RegKeyExists(HKEY_CURRENT_USER, REG_ROOT) && (always || !IsShown(list))) {
        Profiles_Load(&profiles, NULL);
        if ((p = Profiles_Find(&profiles, list->folder)) >= 0) {
            com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            hr = ReplaceList(&profiles.items[p], exe, list);
            if (SUCCEEDED(com)) CoUninitialize();
            if (FAILED(hr)) Util_Log(L"the latest sessions of %s could not be put in its taskbar menu (0x%08lX)", list->folder, (unsigned long)hr);
            Mark(list, mark, ARRAYSIZE(mark));
            Keep(RECENT_SUBKEY, list->folder, mark);
            written = TRUE;
        }
    }
    Util_Unlock(mutex);
    return written;
}

/* The profile is gone, or the program is being uninstalled: its list goes,
 * and what is kept about it. */
void Recent_Forget(const WCHAR *folder)
{
    ICustomDestinationList *destinations = NULL;
    WCHAR aumid[AUMID_CCH], key[MAX_PATH];
    HANDLE mutex = LockLists();
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE), hr;
    Core_ProfileAumid(folder, aumid, ARRAYSIZE(aumid));
    hr = CoCreateInstance(&CLSID_DestinationList, NULL, CLSCTX_INPROC_SERVER, &IID_ICustomDestinationList, (void **)&destinations);
    if (SUCCEEDED(hr)) {
        hr = ICustomDestinationList_DeleteList(destinations, aumid);
        ICustomDestinationList_Release(destinations);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    if (FAILED(hr)) Util_Log(L"the taskbar menu of %s could not be emptied (0x%08lX)", folder, (unsigned long)hr);
    Util_RegDeleteValue(HKEY_CURRENT_USER, REG_RECENT, folder);
    if (SUCCEEDED(StringCchPrintfW(key, ARRAYSIZE(key), REG_RECENT L"\\%s", folder))) Util_RegDeleteTree(HKEY_CURRENT_USER, key);
    Util_Unlock(mutex);
}

/* How long to rest after what began at `start` (QueryPerformanceCounter). */
static DWORD RestAfter(LARGE_INTEGER start)
{
    LARGE_INTEGER now, rate;
    LONGLONG rest;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&rate);
    rest = (now.QuadPart - start.QuadPart) * 1000 * REST_FACTOR / rate.QuadPart;
    return (DWORD)min(max(rest, REST_MIN_MS), REST_MAX_MS);
}

/* ------------------------------------------------------------- a watcher's */

typedef struct Follower {
    HANDLE thread, stop, renew;
    WCHAR  folder[FOLDER_CCH];
} Follower;

static Follower *g_follower;

static BOOL FollowerEventName(const WCHAR *folder, WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchPrintfW(out, cch, FOLLOWER_EVENT L"%08lX", (unsigned long)Core_HashIgnoringCase(folder)));
}

/* The profile's list has a follower, asked to read again when `renew`. */
static BOOL IsFollowed(const WCHAR *folder, BOOL renew)
{
    WCHAR name[80];
    HANDLE event = FollowerEventName(folder, name, ARRAYSIZE(name)) ? OpenEventW(EVENT_MODIFY_STATE, FALSE, name) : NULL;
    if (!event) return FALSE;
    if (renew) SetEvent(event);
    CloseHandle(event);
    return TRUE;
}

/* The profile's session entries, watched with all they hold; until they
 * exist, their nearest existing parent alone, for the next folder down (the
 * profile's folder holds Chromium's caches, written all the time). `watched`
 * gets the folder watched. */
static HANDLE WatchEntries(const Profile *profile, WCHAR *watched, size_t cch)
{
    WCHAR entries[MAX_PATH], nearest[MAX_PATH];
    HANDLE change = INVALID_HANDLE_VALUE;
    BOOL there;
    if (!SessionStore_SessionsDir(profile, entries, ARRAYSIZE(entries))) return change;
    /* Again when the next folder down came before its parent was watched. */
    do {
        if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
        if (!SessionStore_WatchDir(profile, watched, cch)) return INVALID_HANDLE_VALUE;
        there = Core_PathEquals(entries, watched);
        change = FindFirstChangeNotificationW(watched, there, there ? FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE
                                                                    : FILE_NOTIFY_CHANGE_DIR_NAME);
    } while (change != INVALID_HANDLE_VALUE && SessionStore_WatchDir(profile, nearest, ARRAYSIZE(nearest)) && !Core_PathEquals(nearest, watched));
    return change;
}

/* The same after a change, on the entries themselves once they exist. */
static HANDLE WatchAgain(const Profile *profile, HANDLE change, WCHAR *watched, size_t cch)
{
    WCHAR nearest[MAX_PATH];
    if (SessionStore_WatchDir(profile, nearest, ARRAYSIZE(nearest)) && Core_PathEquals(nearest, watched) && FindNextChangeNotification(change)) return change;
    FindCloseChangeNotification(change);
    return WatchEntries(profile, watched, cch);
}

/* What ends a follower's wait, by index. */
enum { WAKE_STOP, WAKE_RENEW, WAKE_CHANGE, WAKE_COUNT };

/* A stop, a request or, with `change`, a change of the entries. */
static DWORD WaitForWake(const Follower *follower, HANDLE change, DWORD milliseconds)
{
    HANDLE events[WAKE_COUNT];
    events[WAKE_STOP] = follower->stop;
    events[WAKE_RENEW] = follower->renew;
    events[WAKE_CHANGE] = change;
    return WaitForMultipleObjects(change ? WAKE_COUNT : WAKE_CHANGE, events, FALSE, milliseconds);
}

/* The profile's entries read again, and its list written when it changed, in
 * the language chosen meanwhile. Entries that are not found leave the list as
 * it is. */
static void Reread(const Profile *profile, RecentList *latest, BOOL always)
{
    SessionSet *set = (SessionSet *)HeapAlloc(GetProcessHeap(), 0, sizeof *set);
    RecentList *list = (RecentList *)HeapAlloc(GetProcessHeap(), 0, sizeof *list);
    if (set && list) {
        Localize_Init();
        SessionStore_LoadEntries(set, profile);
        if (set->source[0].entriesDir[0]) {
            Pick(set, 0, latest, list);
            WriteList(list, always);
            *latest = *list;
        }
        SessionStore_Free(set);
    }
    if (set) HeapFree(GetProcessHeap(), 0, set);
    if (list) HeapFree(GetProcessHeap(), 0, list);
}

/* Reads once, whatever the list shows (Windows can have dropped it), then
 * after each change; a last time at the end when something changed since. */
static void Follow(const Follower *follower, const Profile *profile)
{
    WCHAR watched[MAX_PATH];
    RecentList *latest = (RecentList *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *latest);
    HANDLE change = latest ? WatchEntries(profile, watched, ARRAYSIZE(watched)) : INVALID_HANDLE_VALUE;
    BOOL always = TRUE;
    DWORD wake = WAIT_TIMEOUT;
    while (change != INVALID_HANDLE_VALUE && wake != WAIT_FAILED) {
        LARGE_INTEGER start;
        QueryPerformanceCounter(&start);
        Reread(profile, latest, always);
        always = FALSE;
        if (wake == WAKE_STOP) break;
        wake = WaitForWake(follower, NULL, RestAfter(start));
        if (wake == WAIT_TIMEOUT) wake = WaitForWake(follower, change, INFINITE);
        if (wake == WAKE_CHANGE) wake = WaitForWake(follower, NULL, FOLLOW_SETTLE_MS);
        /* Watched again before the read: a change during it is not lost. */
        if (WaitForSingleObject(change, 0) == WAIT_OBJECT_0) change = WatchAgain(profile, change, watched, ARRAYSIZE(watched));
        else if (wake == WAKE_STOP) break;
    }
    if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
    if (latest) HeapFree(GetProcessHeap(), 0, latest);
}

static DWORD WINAPI FollowProc(void *param)
{
    const Follower *follower = (const Follower *)param;
    ProfileList profiles;
    int p;
    Profiles_Load(&profiles, NULL);
    if ((p = Profiles_Find(&profiles, follower->folder)) >= 0) Follow(follower, &profiles.items[p]);
    return 0;
}

static void FreeFollower(Follower *follower)
{
    if (follower->thread) CloseHandle(follower->thread);
    if (follower->stop) CloseHandle(follower->stop);
    if (follower->renew) CloseHandle(follower->renew);
    HeapFree(GetProcessHeap(), 0, follower);
}

/* The list of `folder` follows its session entries, until
 * Recent_StopFollowing: while its Claude runs. Nothing holds a folder of the
 * profile open after that: a Claude just updated may move Main's data. */
void Recent_Follow(const WCHAR *folder)
{
    WCHAR name[80];
    Follower *follower;
    Recent_StopFollowing();
    follower = (Follower *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *follower);
    if (!follower) return;
    if (SUCCEEDED(StringCchCopyW(follower->folder, ARRAYSIZE(follower->folder), folder)) &&
        FollowerEventName(folder, name, ARRAYSIZE(name)) &&
        (follower->stop = CreateEventW(NULL, TRUE, FALSE, NULL)) != NULL &&
        (follower->renew = CreateEventW(NULL, FALSE, FALSE, name)) != NULL)
        follower->thread = CreateThread(NULL, 0, FollowProc, follower, 0, NULL);
    if (follower->thread) {
        g_follower = follower;
        return;
    }
    Util_Log(L"the taskbar menu of %s does not follow its sessions (error %lu)", folder, GetLastError());
    FreeFollower(follower);
}

void Recent_StopFollowing(void)
{
    Follower *follower = g_follower;
    if (!follower) return;
    g_follower = NULL;
    SetEvent(follower->stop);
    if (WaitForSingleObject(follower->thread, FOLLOW_STOP_MS) == WAIT_OBJECT_0) FreeFollower(follower);
    else Util_Log(L"the taskbar menu of %s is still being written", follower->folder);   /* the thread keeps what it uses */
}

/* The profile's icon or the interface's language changed: its list is
 * written again whatever it shows, by its follower, else at the manager's
 * next read. */
void Recent_Renew(const WCHAR *folder)
{
    Util_RegDeleteValue(HKEY_CURRENT_USER, REG_RECENT, folder);
    IsFollowed(folder, TRUE);
}

/* ------------------------------------------------------------- the manager's */

static ULONGLONG g_batchRests;          /* until when no list of a running profile is written (GetTickCount64), on the reader's thread */

/* From a read of every profile's sessions, the lists no follower writes (for
 * Recent_Write); NULL without memory. A profile whose entries were not found
 * keeps the list it has. Main opened with the regular Claude icon has no
 * watcher: while it runs, its list rests as a follower does. */
RecentBatch *Recent_Collect(const SessionSet *set)
{
    size_t bytes = sizeof(RecentBatch) + (size_t)max(set->profiles.count - 1, 0) * sizeof(RecentList);
    RecentBatch *batch = (RecentBatch *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
    BOOL rests = GetTickCount64() < g_batchRests;
    int p;
    if (!batch) return NULL;
    for (p = 0; p < set->profiles.count; p++) {
        const Profile *profile = &set->profiles.items[p];
        if (!set->source[p].entriesDir[0] || (profile->running && rests) || IsFollowed(profile->folder, FALSE)) continue;
        Pick(set, p, NULL, &batch->list[batch->count++]);
    }
    return batch;
}

void Recent_Write(RecentBatch *batch)
{
    LARGE_INTEGER start;
    BOOL written = FALSE;
    int i;
    if (!batch) return;
    QueryPerformanceCounter(&start);
    for (i = 0; i < batch->count; i++) written = WriteList(&batch->list[i], FALSE) || written;
    if (written) g_batchRests = GetTickCount64() + RestAfter(start);
    HeapFree(GetProcessHeap(), 0, batch);
}
