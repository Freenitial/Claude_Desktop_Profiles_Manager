/*
 * --launch and --url.
 *
 * A sign-in started in one Claude window finishes in the browser, which hands a
 * claude:// link back to Windows. Claude only accepts that link in the window
 * that opened the browser; any other window logs "Google sign-in code does not
 * answer a sign-in this app started; ignoring". So a sign-in link goes to the
 * window whose main.log most recently says "[Auth] Using system browser for:";
 * when no window claims it, every window gets it and each checks it against its
 * own pending sign-in. The link of a sign-in e-mail is different: any window
 * takes it, and changes account. It goes to one window only, among those that
 * wait for a sign-in when some do. A link that names a session goes to a
 * profile that has it, opened for it when none of them is. Any other link goes
 * to the Claude window used last.
 */
#include "app.h"
#include <wchar.h>

#define REDACTED_URL_CCH   160     /* the start of a link, enough to tell it in the log */
#define UPDATE_PATIENCE_MS 120000  /* an update takes 1 to 45 s to install (measured) */

/* The link without its query or fragment, which can hold a sign-in code. */
static void Redact(const WCHAR *url, WCHAR *out, size_t cch)
{
    const WCHAR *cut = wcspbrk(url, L"?#");
    if (cut)
        StringCchPrintfW(out, cch, L"%.*s%c...", (int)(cut - url), url, *cut);
    else
        StringCchCopyW(out, cch, url);
}

static const WCHAR *RouteReasonText(RouteReason reason)
{
    switch (reason) {
    case ROUTE_NOTHING_RUNNING: return L"no Claude window open: default profile";
    case ROUTE_ONLY_ONE:        return L"only open window";
    case ROUTE_SESSION:         return L"profile that has the session";
    case ROUTE_SIGNED_OUT:      return L"window waiting for a sign-in";
    case ROUTE_SIGNIN:          return L"window that started the sign-in";
    case ROUTE_BROADCAST:       return L"sign-in link claimed by no window: sent to every window";
    case ROUTE_LAST_USED:       return L"last used window";
    case ROUTE_DEFAULT:         return L"default profile";
    default:                    return L"first open window";
    }
}

static BOOL StartSelf(const WCHAR *args)
{
    WCHAR exe[MAX_PATH];
    return Util_SelfExe(exe, ARRAYSIZE(exe)) && Util_Spawn(exe, args, NULL);
}

BOOL Launcher_OpenManager(void)
{
    if (StartSelf(L"")) return TRUE;
    Util_Log(L"could not open the manager (error %lu)", GetLastError());
    return FALSE;
}

/* Opens the profile, on `session` (NULL for none), from a process of its own,
 * as its shortcuts do: that one can wait for the end of a Claude update. */
BOOL Launcher_Start(const Profile *p, const WCHAR *session)
{
    WCHAR args[FOLDER_CCH + 80];
    return SUCCEEDED(StringCchPrintfW(args, ARRAYSIZE(args), L"--launch \"%s\"%s%s", p->folder, session ? L" " : L"", session ? session : L"")) &&
           StartSelf(args);
}

/* The installed Claude; when an update leaves none for a moment, the one it
 * ends with. */
static BOOL FindClaude(ClaudePackage *pkg)
{
    HANDLE held;
    if (Claude_FindPackage(pkg)) return TRUE;
    if ((held = ClaudeUpdate_HeldUntil()) == NULL) return FALSE;
    WaitForSingleObject(held, UPDATE_PATIENCE_MS);
    CloseHandle(held);
    return Claude_FindPackage(pkg);
}

static void ReportMissingClaude(void)
{
    Util_Log(L"Claude Desktop is not installed");
    if (Ui_Message(NULL, MB_ICONWARNING | MB_YESNO, TR(L"Claude Desktop is not installed.\n\nOpen the download page?")) == IDYES)
        Util_OpenUrl(APP_DOWNLOAD_URL);
}

/* Opens a profile, with a claude:// link or without, and watches it. Whether
 * its Claude runs is looked at again: the caller's profile can be older, and
 * one quit a moment ago must start with a watcher of its own. A profile about
 * to start first gets the session changes (sessionedit.c) and the settings
 * (settings.c) waiting for it: its Claude reads them as it starts. During an
 * update of Claude it fails with CLAUDE_BEING_UPDATED. */
HRESULT Launcher_Open(const ClaudePackage *pkg, const Profile *p, const WCHAR *url, DWORD *pid, BOOL *identity)
{
    Profile watched = *p;
    DWORD launched = 0;
    HANDLE held;
    HRESULT hr;
    if (pid) *pid = 0;
    Claude_RefreshRunning(&watched);
    if (!watched.running) {
        if ((held = ClaudeUpdate_HeldUntil()) != NULL) {
            CloseHandle(held);
            return CLAUDE_BEING_UPDATED;
        }
        SessionEdit_ApplyPending(NULL, p);
        Settings_ApplyWaiting(p);
    }
    hr = Claude_Launch(pkg, p, url, &launched, identity);
    if (pid) *pid = launched;
    if (SUCCEEDED(hr)) {
        if (!watched.running) watched.pid = launched;   /* the watcher waits for this process only */
        if (!watched.running || !Taskbar_IsWatched(&watched)) Taskbar_Watch(&watched);
    }
    return hr;
}

/* Launcher_Open, once the update of Claude that keeps the profile from
 * starting has ended. This process has no window to keep waiting. */
static HRESULT OpenAfterUpdate(const ClaudePackage *pkg, const Profile *p, const WCHAR *url, DWORD *pid, BOOL *identity)
{
    const ULONGLONG deadline = GetTickCount64() + UPDATE_PATIENCE_MS;
    HRESULT hr = Launcher_Open(pkg, p, url, pid, identity);
    ClaudePackage installed;
    HANDLE held, ended;
    ULONGLONG now;
    if (hr != CLAUDE_BEING_UPDATED) return hr;
    Util_Log(L"%s waits for the end of a Claude update", p->folder);
    if ((held = ClaudeUpdate_HeldUntil()) != NULL) {
        WaitForSingleObject(held, UPDATE_PATIENCE_MS);
        CloseHandle(held);
    }
    /* Windows can still refuse the start, or be the only one to: tried at
     * once first, as the update can have ended before the watch. */
    ended = ClaudeUpdate_Watch();
    for (;;) {
        if (!Claude_FindPackage(&installed)) installed = *pkg;   /* an update leaves none for a moment */
        hr = Launcher_Open(&installed, p, url, pid, identity);
        if (hr != CLAUDE_BEING_UPDATED || !ended || (now = GetTickCount64()) >= deadline ||
            WaitForSingleObject(ended, (DWORD)(deadline - now)) != WAIT_OBJECT_0)
            break;
    }
    ClaudeUpdate_StopWatching();
    return hr;
}

/* `session` (NULL for none): one of the profile's, opened there. */
int Launcher_Run(const WCHAR *folder, const WCHAR *session)
{
    WCHAR link[URL_CCH];
    ProfileList list;
    ClaudePackage pkg;
    BOOL identity = FALSE, havePackage = FindClaude(&pkg);
    DWORD pid = 0;
    HRESULT hr;
    int i;

    Profiles_Load(&list, &pkg);
    i = Profiles_Find(&list, folder);
    if (i < 0) {
        /* Its name went with it: the folder, without the prefix, is the name it had by default. */
        const WCHAR *name = Core_IsProfileFolder(folder) ? folder + wcslen(PROFILE_PREFIX) : folder;
        Util_Log(L"shortcut for %s, which no longer exists", folder);
        if (Ui_Message(NULL, MB_ICONWARNING | MB_YESNO,
                       TR(L"This shortcut opens the Claude profile \x201C%s\x201D, which no longer exists.\n\nOpen " APP_NAME L"?"),
                       name) == IDYES)
            Launcher_OpenManager();
        return 1;
    }
    if (!havePackage) {
        ReportMissingClaude();
        return 1;
    }
    if (session && !Core_ResumeLink(session, link, ARRAYSIZE(link))) session = NULL;
    hr = OpenAfterUpdate(&pkg, &list.items[i], session ? link : NULL, &pid, &identity);
    if (FAILED(hr)) {
        Util_Log(L"could not open %s (0x%08lX)", list.items[i].folder, (unsigned long)hr);
        Ui_Message(NULL, MB_ICONERROR, TR(L"Claude could not be started (error 0x%08lX)."), (unsigned long)hr);
        return 1;
    }
    Util_Log(L"opened %s (pid %lu)%s%s%s", list.items[i].folder, pid, session ? L" on session " : L"", session ? session : L"",
             identity ? L"" : L" without package identity");
    return 0;
}

static BOOL WaitsForSignIn(const Profile *p, const WCHAR *unused)
{
    (void)unused;
    return Claude_IsSignedOut(p);
}

/* The profiles a link is for, when `accepts` takes one: from here on only
 * those running count as running. Without one of them running, `*start` gets
 * the one to open, the default profile rather than another. FALSE, with
 * nothing changed, when it takes none (`runningOnly`: none that runs). */
static BOOL KeepProfiles(ProfileList *list, BOOL (*accepts)(const Profile *, const WCHAR *), const WCHAR *subject, BOOL runningOnly, int *start)
{
    BOOL accepted[MAX_PROFILES], anyRunning = FALSE;
    int i, first = -1;
    for (i = 0; i < list->count; i++) {
        accepted[i] = (list->items[i].running || !runningOnly) && accepts(&list->items[i], subject);
        if (accepted[i] && (first < 0 || i == *start)) first = i;
        if (accepted[i] && list->items[i].running) anyRunning = TRUE;
    }
    if (first < 0) return FALSE;
    for (i = 0; i < list->count; i++)
        if (!accepted[i]) list->items[i].running = FALSE;
    if (!anyRunning) *start = first;
    return TRUE;
}

int Router_Run(const WCHAR *rawUrl)
{
    WCHAR url[URL_CCH], redactedUrl[REDACTED_URL_CCH], session[SESSION_ID_CCH];
    ProfileList list;
    ClaudePackage pkg;
    ULONGLONG signIn[MAX_PROFILES];
    int running[MAX_PROFILES], targets[MAX_PROFILES];
    int runningCount = 0, targetCount, i, topmostIndex, defaultIndex, topmostPosition = -1, defaultPosition = -1;
    LinkKind kind;
    BOOL delivered = FALSE, kept = FALSE;
    HRESULT lastFailure = S_OK;
    RouteReason reason, keptReason = ROUTE_SESSION;

    if (!Core_SanitizeUrl(rawUrl, url, ARRAYSIZE(url))) {
        Util_Log(L"ignored a link that is not a claude:// link");
        return 1;
    }
    Redact(url, redactedUrl, ARRAYSIZE(redactedUrl));
    if (!FindClaude(&pkg)) {
        ReportMissingClaude();
        return 1;
    }

    Profiles_Load(&list, &pkg);
    kind = Core_LinkKind(url);
    defaultIndex = Profiles_DefaultIndex(&list);
    if (defaultIndex < 0) {
        Util_Log(L"link %s: no profile found", redactedUrl);
        return 1;
    }
    if (kind == LINK_PAGE && Core_LinkSession(url, session, ARRAYSIZE(session))) {
        kept = KeepProfiles(&list, SessionStore_HasSession, session, FALSE, &defaultIndex);
    } else if (kind == LINK_EMAILED_SIGN_IN) {
        kept = KeepProfiles(&list, WaitsForSignIn, NULL, TRUE, &defaultIndex);
        keptReason = ROUTE_SIGNED_OUT;
    }
    topmostIndex = Claude_TopmostProfile(&list);
    for (i = 0; i < list.count; i++) {
        if (!list.items[i].running) continue;
        if (i == topmostIndex) topmostPosition = runningCount;
        if (i == defaultIndex) defaultPosition = runningCount;
        running[runningCount++] = i;
    }
    /* Reading the logs matters only when several windows could claim the link. */
    for (i = 0; i < runningCount; i++) {
        signIn[i] = 0;
        if (kind == LINK_BROWSER_SIGN_IN && runningCount > 1) Claude_LastSignInStart(&pkg, &list.items[running[i]], &signIn[i]);
    }

    targetCount = Core_SelectTargets(runningCount, signIn, Util_LocalNowTicks(), SIGNIN_MAX_AGE_MINUTES * 60 * TICKS_PER_SECOND,
                                     kind == LINK_BROWSER_SIGN_IN, topmostPosition, defaultPosition, targets, &reason);
    if (kept) reason = keptReason;
    if (targetCount == 0) {
        running[0] = defaultIndex;
        targets[0] = 0;
        targetCount = 1;
    }
    for (i = 0; i < targetCount; i++) {
        const Profile *p = &list.items[running[targets[i]]];
        BOOL identity = FALSE;
        lastFailure = OpenAfterUpdate(&pkg, p, url, NULL, &identity);
        if (SUCCEEDED(lastFailure)) {
            delivered = TRUE;
            Util_Log(L"link %s -> %s (%s)%s", redactedUrl, p->folder, RouteReasonText(reason),
                     identity ? L"" : L" without package identity");
        } else {
            Util_Log(L"link %s -> %s (%s) FAILED (0x%08lX)", redactedUrl, p->folder, RouteReasonText(reason),
                     (unsigned long)lastFailure);
        }
    }
    if (delivered) return 0;
    Ui_Message(NULL, MB_ICONERROR, TR(L"Claude could not be started (error 0x%08lX)."), (unsigned long)lastFailure);
    return 1;
}
