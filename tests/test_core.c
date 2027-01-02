/*
 * Unit tests for src/core.c (the pure helpers). Built and run by build.cmd;
 * exits non-zero when a check fails.
 */
#include "../src/app.h"
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int g_failures, g_checks;

static void Check(const char *name, BOOL ok)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL  %s\n", name);
    }
}

static void CheckStr(const char *name, const WCHAR *expected, const WCHAR *actual)
{
    BOOL ok = wcscmp(expected, actual) == 0;
    Check(name, ok);
    if (!ok) wprintf(L"        expected: [%s]\n        actual:   [%s]\n", expected, actual);
}

static ULONGLONG TimeOnTestDay(WORD h, WORD m, WORD s)
{
    SYSTEMTIME st;
    ZeroMemory(&st, sizeof st);
    st.wYear = 2026; st.wMonth = 9; st.wDay = 21;
    st.wHour = h; st.wMinute = m; st.wSecond = s;
    return Core_SystemTimeTicks(&st);
}

static void TestLaunchArgs(void)
{
    WCHAR out[URL_CCH + 2 * MAX_PATH];
    const WCHAR *url = L"claude://login/google-auth?code=abc";
    const WCHAR *spacey = L"C:\\Users\\John Doe\\AppData\\Roaming\\Claude-Client A";

    Check("stock, no link -> no argument", Core_BuildLaunchArgs(NULL, NULL, out, ARRAYSIZE(out)));
    CheckStr("stock, no link", L"", out);
    Check("stock + link built", Core_BuildLaunchArgs(NULL, url, out, ARRAYSIZE(out)));
    CheckStr("stock + link -> the link alone, quoted, after --", L"-- \"claude://login/google-auth?code=abc\"", out);
    Check("path with spaces built", Core_BuildLaunchArgs(spacey, NULL, out, ARRAYSIZE(out)));
    CheckStr("path with spaces stays one quoted token",
             L"--user-data-dir=\"C:\\Users\\John Doe\\AppData\\Roaming\\Claude-Client A\"", out);
    Check("path + link built", Core_BuildLaunchArgs(spacey, url, out, ARRAYSIZE(out)));
    CheckStr("path + link",
             L"--user-data-dir=\"C:\\Users\\John Doe\\AppData\\Roaming\\Claude-Client A\" -- \"claude://login/google-auth?code=abc\"", out);
    Check("path with a trailing backslash built",
          Core_BuildLaunchArgs(L"C:\\Users\\me\\AppData\\Roaming\\Claude-Work\\", NULL, out, ARRAYSIZE(out)));
    CheckStr("trailing backslash cannot escape the closing quote",
             L"--user-data-dir=\"C:\\Users\\me\\AppData\\Roaming\\Claude-Work\"", out);
    Check("a quote in the link is refused", !Core_BuildLaunchArgs(NULL, L"claude://x\" --inspect \"", out, ARRAYSIZE(out)));
    Check("a backslash in the link is refused", !Core_BuildLaunchArgs(NULL, L"claude://x\\", out, ARRAYSIZE(out)));
    Check("a link that is not a claude: link (a switch) is refused", !Core_BuildLaunchArgs(NULL, L"--inspect=9229", out, ARRAYSIZE(out)) &&
                                                                      !Core_BuildLaunchArgs(NULL, L"clau", out, ARRAYSIZE(out)));
    Check("a quote in the data folder is refused", !Core_BuildLaunchArgs(L"C:\\x\" --inspect \"", NULL, out, ARRAYSIZE(out)));
    Check("too small a buffer fails", !Core_BuildLaunchArgs(spacey, url, out, 20));
}

static void TestSanitizeUrl(void)
{
    WCHAR out[URL_CCH], big[URL_CCH + 16];
    int i;

    Check("claude:// accepted", Core_SanitizeUrl(L"claude://login/google-auth?code=4%2F0A&x=1", out, ARRAYSIZE(out)));
    CheckStr("claude:// untouched", L"claude://login/google-auth?code=4%2F0A&x=1", out);
    Check("scheme is case-insensitive", Core_SanitizeUrl(L"CLAUDE://x", out, ARRAYSIZE(out)));
    Check("surrounding spaces trimmed", Core_SanitizeUrl(L"  claude://x  ", out, ARRAYSIZE(out)) && wcscmp(out, L"claude://x") == 0);
    Check("http refused", !Core_SanitizeUrl(L"https://claude.ai", out, ARRAYSIZE(out)));
    Check("look-alike scheme refused", !Core_SanitizeUrl(L"claudex://x", out, ARRAYSIZE(out)));
    Check("bare scheme refused", !Core_SanitizeUrl(L"claude:", out, ARRAYSIZE(out)));
    Check("empty refused", !Core_SanitizeUrl(L"", out, ARRAYSIZE(out)));
    Core_SanitizeUrl(L"claude://a\" --inspect=9229 \"b", out, ARRAYSIZE(out));
    CheckStr("quotes and spaces are percent-encoded", L"claude://a%22%20--inspect=9229%20%22b", out);
    Core_SanitizeUrl(L"claude://a\\b\\", out, ARRAYSIZE(out));
    CheckStr("backslashes are percent-encoded", L"claude://a%5Cb%5C", out);
    Core_SanitizeUrl(L"claude://a\tb", out, ARRAYSIZE(out));
    CheckStr("control characters are percent-encoded", L"claude://a%09b", out);
    Core_SanitizeUrl(L"claude://a\x007F" L"b", out, ARRAYSIZE(out));
    CheckStr("DEL is percent-encoded", L"claude://a%7Fb", out);
    Check("non-breaking space refused", !Core_SanitizeUrl(L"claude://a\x00A0" L"b", out, ARRAYSIZE(out)));
    Check("ideographic space refused", !Core_SanitizeUrl(L"claude://a\x3000" L"b", out, ARRAYSIZE(out)));
    {
        static const WCHAR kOtherSpaces[] = { 0x0085, 0x1680, 0x2000, 0x2003, 0x200A, 0x2028, 0x2029, 0x202F, 0x205F };
        WCHAR spaced[16];
        size_t space;
        BOOL allRefused = TRUE;
        for (space = 0; space < ARRAYSIZE(kOtherSpaces); space++) {
            StringCchPrintfW(spaced, ARRAYSIZE(spaced), L"claude://a%cb", kOtherSpaces[space]);
            if (Core_SanitizeUrl(spaced, out, ARRAYSIZE(out))) {
                printf("        U+%04X accepted\n", (unsigned)kOtherSpaces[space]);
                allRefused = FALSE;
            }
        }
        Check("every other Unicode space refused", allRefused);
    }
    Check("Unicode spaces around the link are trimmed",
          Core_SanitizeUrl(L"\x2003" L"claude://x\x202F", out, ARRAYSIZE(out)) && wcscmp(out, L"claude://x") == 0);
    Core_SanitizeUrl(L"claude://caf\x00E9", out, ARRAYSIZE(out));
    CheckStr("non-ASCII kept", L"claude://caf\x00E9", out);
    for (i = 0; i < URL_CCH + 8; i++) big[i] = L'a';
    memcpy(big, L"claude://", 9 * sizeof(WCHAR));
    big[URL_CCH + 8] = 0;
    Check("overlong link refused", !Core_SanitizeUrl(big, out, ARRAYSIZE(out)));

    Check("google callback is a browser sign-in", Core_LinkKind(L"claude://login/google-auth?code=x") == LINK_BROWSER_SIGN_IN);
    Check("SSO callback is a browser sign-in", Core_LinkKind(L"claude://claude.ai/sso-callback?x") == LINK_BROWSER_SIGN_IN);
    /* Each marker alone, so none can be dropped unnoticed. */
    Check("\"login\" alone makes a browser sign-in", Core_LinkKind(L"claude://login") == LINK_BROWSER_SIGN_IN);
    Check("\"auth\" alone makes a browser sign-in", Core_LinkKind(L"claude://oauth2/x") == LINK_BROWSER_SIGN_IN);
    Check("\"sso\" alone makes a browser sign-in", Core_LinkKind(L"claude://sso") == LINK_BROWSER_SIGN_IN);
    Check("\"callback\" alone makes a browser sign-in", Core_LinkKind(L"claude://x/callback") == LINK_BROWSER_SIGN_IN);
    Check("the link of a sign-in e-mail is told apart", Core_LinkKind(L"claude://claude.ai/magic-link#abc:def") == LINK_EMAILED_SIGN_IN);
    Check("the return of a connector's sign-in is a page", Core_LinkKind(L"claude://claude.ai/mcp-auth-callback/sdk?code=x&state=y") == LINK_PAGE);
    Check("a chat link is a page", Core_LinkKind(L"claude://claude.ai/new?q=hello") == LINK_PAGE);
    Check("sign-in words in the query do not count", Core_LinkKind(L"claude://claude.ai/new?q=espresso+author+login+magic-link") == LINK_PAGE);
    Check("sign-in words in the fragment do not count", Core_LinkKind(L"claude://claude.ai/chat/1#oauth") == LINK_PAGE);
    Check("no link is a page", Core_LinkKind(NULL) == LINK_PAGE);
}

static void CheckLinkSession(const char *name, const WCHAR *url, const WCHAR *expected)
{
    WCHAR id[SESSION_ID_CCH] = L"";
    BOOL found = Core_LinkSession(url, id, ARRAYSIZE(id));
    Check(name, expected ? found && wcscmp(id, expected) == 0 : !found);
}

static void TestLinkSessions(void)
{
    static const WCHAR kId[] = L"local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f";
    CheckLinkSession("session of a page link", L"claude://claude.ai/epitaxy/local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f", kId);
    CheckLinkSession("session of a page link with a query", L"claude://claude.ai/epitaxy/local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f?source=x", kId);
    CheckLinkSession("session of a code link", L"claude://code/local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f/diff", kId);
    CheckLinkSession("session given as the parameter", L"claude://code/continue?session=local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f&source=x", kId);
    CheckLinkSession("session given as a later parameter", L"claude://code/continue?source=x&session=local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f", kId);
    CheckLinkSession("\"last\" is no session", L"claude://code/continue?session=last", NULL);
    CheckLinkSession("a conversation to take in is no session of this PC", L"claude://resume?session=5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f", NULL);
    CheckLinkSession("a session named in a prompt does not count", L"claude://code/new?q=local_5e8d2c71-9a3b-4f60-8d15-7c6b5a4e3d2f", NULL);
    CheckLinkSession("a session named in the fragment does not count", L"claude://claude.ai/new#session=local_1", NULL);
    CheckLinkSession("an id with another character is none", L"claude://claude.ai/epitaxy/local_3901..%2Fx", NULL);
    CheckLinkSession("the prefix alone is no id", L"claude://claude.ai/epitaxy/local_", NULL);
    CheckLinkSession("an id too long to be one is none", L"claude://code/local_aaaaaaaaaabbbbbbbbbbccccccccccddddddddddeeeeeeeeeeffffffffffgggggggggg", NULL);
    CheckLinkSession("a link without a session", L"claude://claude.ai/new", NULL);
    CheckLinkSession("no link", NULL, NULL);
}

static void TestNames(void)
{
    WCHAR name[LABEL_CCH], folder[FOLDER_CCH], label[LABEL_CCH];
    const WCHAR *err = NULL;

    Check("simple name", Core_ValidateNewName(L"Work", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    CheckStr("simple name -> folder", L"Claude-Work", folder);
    Check("trimmed", Core_ValidateNewName(L"  Client A  ", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err) &&
                         wcscmp(name, L"Client A") == 0 && wcscmp(folder, L"Claude-Client A") == 0);
    Check("accents allowed", Core_ValidateNewName(L"Zo\x00EB perso", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("digits, dash, dot, underscore allowed", Core_ValidateNewName(L"team_2.0-b", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("empty refused", !Core_ValidateNewName(L"   ", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err) && err);
    Check("33 characters refused", !Core_ValidateNewName(L"abcdefghijabcdefghijabcdefghijabc", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("32 characters accepted", Core_ValidateNewName(L"abcdefghijabcdefghijabcdefghijab", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("slash refused", !Core_ValidateNewName(L"a/b", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("backslash refused", !Core_ValidateNewName(L"a\\b", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("colon refused", !Core_ValidateNewName(L"a:b", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("quote refused", !Core_ValidateNewName(L"a\"b", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("leading dot refused", !Core_ValidateNewName(L".work", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("trailing dot refused", !Core_ValidateNewName(L"work.", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("3p reserved", !Core_ValidateNewName(L"3P", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("Data reserved", !Core_ValidateNewName(L"data", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("<x>-Data reserved", !Core_ValidateNewName(L"Work-Data", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("<x>-3p reserved", !Core_ValidateNewName(L"Work-3p", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("Database allowed", Core_ValidateNewName(L"Database", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err));
    Check("a character outside the BMP refused", !Core_ValidateNewName(L"a\xD83D\xDE00", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err) && err);
    Check("Unicode spaces around a name trimmed", Core_ValidateNewName(L"\x2003Work\x00A0", name, ARRAYSIZE(name), folder, ARRAYSIZE(folder), &err) &&
                                                  wcscmp(name, L"Work") == 0);

    Check("label: anything printable", Core_ValidateLabel(L"  Perso (Zo\x00EB) \x2022 2026 ", label, ARRAYSIZE(label), &err) &&
                                           wcscmp(label, L"Perso (Zo\x00EB) \x2022 2026") == 0);
    Check("label: a no-break space inside kept", Core_ValidateLabel(L"a\x00A0" L"b", label, ARRAYSIZE(label), &err) &&
                                                 wcscmp(label, L"a\x00A0" L"b") == 0);
    Check("label: empty refused", !Core_ValidateLabel(L"", label, ARRAYSIZE(label), &err));
    Check("label: control char refused", !Core_ValidateLabel(L"a\nb", label, ARRAYSIZE(label), &err));
    Check("label: DEL refused", !Core_ValidateLabel(L"a\x007F" L"b", label, ARRAYSIZE(label), &err) && err);
    Check("label: C1 controls refused", !Core_ValidateLabel(L"a\x0080" L"b", label, ARRAYSIZE(label), &err) &&
                                        !Core_ValidateLabel(L"a\x009F" L"b", label, ARRAYSIZE(label), &err));
    Check("label: 48 characters accepted", Core_ValidateLabel(L"abcdefghijabcdefghijabcdefghijabcdefghijabcdefgh", label, ARRAYSIZE(label), &err));
    Check("label: 49 characters refused", !Core_ValidateLabel(L"abcdefghijabcdefghijabcdefghijabcdefghijabcdefghi", label, ARRAYSIZE(label), &err));

    Check("folder Claude-Work", Core_IsProfileFolder(L"Claude-Work"));
    Check("folder case-insensitive prefix", Core_IsProfileFolder(L"claude-work"));
    Check("folder with spaces", Core_IsProfileFolder(L"Claude-Client A"));
    Check("folder Claude-3p is Claude's own", !Core_IsProfileFolder(L"Claude-3p"));
    Check("folder Claude-Work-Data is Claude's own", !Core_IsProfileFolder(L"Claude-Work-Data"));
    Check("folder Claude is the stock one", !Core_IsProfileFolder(L"Claude"));
    Check("folder Claude- is empty", !Core_IsProfileFolder(L"Claude-"));
    Check("folder Codex is unrelated", !Core_IsProfileFolder(L"Codex"));
    Check("folder with a control character is not a profile", !Core_IsProfileFolder(L"Claude-a\tb"));
    Check("folder with DEL or a C1 control is not a profile", !Core_IsProfileFolder(L"Claude-a\x007F" L"b") &&
                                                              !Core_IsProfileFolder(L"Claude-a\x0090" L"b"));
    {
        WCHAR longFolder[FOLDER_CCH + 1];
        wmemset(longFolder, L'a', FOLDER_CCH);
        longFolder[FOLDER_CCH] = 0;
        memcpy(longFolder, PROFILE_PREFIX, wcslen(PROFILE_PREFIX) * sizeof(WCHAR));
        Check("folder too long to keep is not a profile", !Core_IsProfileFolder(longFolder));
    }
}

/* `*st` starts as no log line could set it, so a value left over cannot pass. */
static void ResetTime(SYSTEMTIME *st)
{
    FillMemory(st, sizeof *st, 0xFF);
}

static BOOL LatestSignIn(const char *log, SYSTEMTIME *st)
{
    ResetTime(st);
    return Core_LatestSignInStart(log, strlen(log), st);
}

static BOOL IsTime(const SYSTEMTIME *st, WORD day, WORD hour, WORD minute, WORD second)
{
    return st->wYear == 2026 && st->wMonth == 9 && st->wDay == day && st->wHour == hour && st->wMinute == minute &&
           st->wSecond == second;
}

static void TestLogParsing(void)
{
    static const char log[] =
        "ogin/app-google-auth\n"
        "2026-09-21 07:01:06 [info] Starting app {\n"
        "2026-09-21 07:01:24 [info] [Auth] Using system browser for: /login/app-google-auth\r\n"
        "2026-09-21 07:02:54 [info] [Auth] Using system browser for: /login/app-google-auth\r\n"
        "2026-09-21 07:02:31 [info] [account] User is logged out\n"
        "  [Auth] Using system browser for: continuation line without a timestamp\n"
        "2026-09-21 07:03:08 [info] second-instance: suppressing duplicate argv";
    static const char started[] = "2026-09-21 07:01:06 [info] Starting app {\n";
    static const char invalid[] = "2026-13-21 07:01:06 [info] [Auth] Using system browser for: /x\n";
    static const char validThenInvalid[] =
        "2026-09-21 07:02:54 [info] [Auth] Using system browser for: /login/app-google-auth\n"
        "2026-09-31 99:99:99 [info] [Auth] Using system browser for: /login/app-google-auth\n";
    static const char validThenMissingDay[] =
        "2026-09-21 07:02:54 [info] [Auth] Using system browser for: /login/app-google-auth\n"
        "2026-09-31 07:05:00 [info] [Auth] Using system browser for: /login/app-google-auth\n";
    SYSTEMTIME st;

    Check("latest sign-in start found", LatestSignIn(log, &st));
    Check("latest sign-in start is 07:02:54", IsTime(&st, 21, 7, 2, 54));
    Check("no sign-in start", !LatestSignIn(started, &st));
    Check("empty log", !LatestSignIn("", &st));
    Check("missing log", !Core_LatestSignInStart(NULL, 0, &st));
    Check("invalid date refused", !LatestSignIn(invalid, &st));
    Check("a later invalid time does not hide a valid sign-in", LatestSignIn(validThenInvalid, &st) && IsTime(&st, 21, 7, 2, 54));
    Check("a day that does not exist (September 31) is not a sign-in",
          LatestSignIn(validThenMissingDay, &st) && IsTime(&st, 21, 7, 2, 54));
}

/* `*forUpdate` starts the other way round, and `*st` as no line could set
 * it, so a value left over cannot pass. */
static BOOL LastQuit(const char *log, BOOL *forUpdate, SYSTEMTIME *st, BOOL expectedForUpdate)
{
    *forUpdate = !expectedForUpdate;
    ResetTime(st);
    return Core_LastQuit(log, strlen(log), st, forUpdate);
}

static void TestQuitParsing(void)
{
    /* The window whose updater installs the update. */
    static const char updater[] =
        "2026-09-28 20:48:10 [info] [stealth-relaunch] Saved navigation history (14 entries, active=12)\n"
        "2026-09-28 20:48:10 [info] [CCD] Stopping 4 active session(s) on quit\n"
        "2026-09-28 20:48:12 [info] Session stop before update took 1460ms\n"
        "2026-09-28 20:48:12 [info] beforeQuitForUpdate handler fired, going down for update\n"
        "2026-09-28 20:48:13 [info] Windows session ending (close-app) - quitting the app\n";
    /* Another window, closed by Windows for the same update; the new version
     * already logs its start. */
    static const char closed[] =
        "2026-09-22 20:36:32 [info] willQuit: handler is ready for quit, so quitting\n"
        "2026-09-28 20:48:01 [info] [process-memory] trigger=interval\n"
        "2026-09-28 20:48:13 [info] Windows session ending (close-app) - quitting the app\r\n"
        "2026-09-28 20:48:14 [info] Starting app {\n"
        "  appVersion: '2.16120.0',\n"
        "2026-09-28 20:48:14 [info] [quit-cleanup] previous quit: {\n"
        "  for_update: false,\n";
    static const char userQuit[] =
        "2026-09-23 01:35:53 [info] Windows session ending (close-app) - quitting the app\n"
        "2026-09-24 12:38:15 [info] Quitting app on main window close since tray is disabled\n"
        "2026-09-24 12:38:36 [info] beforeQuit: handler fired, going down\n"
        "2026-09-24 12:38:36 [info] beforeQuit: handler is ready for quit, so quitting\n"
        "2026-09-24 12:38:36 [info] willQuit: handler is ready for quit, so quitting\n";
    static const char shutdown[] =
        "2026-09-28 20:48:13 [info] Windows session ending (close-app) - quitting the app\n"
        "2026-09-29 09:40:15 [info] Windows session ending (shutdown) - quitting the app\n";
    static const char noQuit[] =
        "2026-09-28 20:48:14 [info] Starting app {\n"
        "2026-09-28 20:48:14 [info] [quit-cleanup] previous quit: {\n"
        "  Windows session ending (close-app) in a continuation line\n"
        "2026-09-28 20:48:21 [info] [CCD] Removing old version: 2.1.280\n";
    /* Each marker alone as the last quit line, after one saying the opposite,
     * so none can be dropped unnoticed. */
    static const struct { const char *name, *log; BOOL forUpdate; } kMarkers[] = {
        { "beforeQuitForUpdate",
          "2026-09-27 08:00:00 [info] willQuit: handler is ready for quit, so quitting\n"
          "2026-09-28 20:48:12 [info] beforeQuitForUpdate handler fired, going down for update\n", TRUE },
        { "Quitting app",
          "2026-09-27 08:00:00 [info] Windows session ending (close-app) - quitting the app\n"
          "2026-09-28 20:48:12 [info] Quitting app on main window close since tray is disabled\n", FALSE },
        { "beforeQuit:",
          "2026-09-27 08:00:00 [info] Windows session ending (close-app) - quitting the app\n"
          "2026-09-28 20:48:12 [info] beforeQuit: handler fired, going down\n", FALSE },
        { "willQuit:",
          "2026-09-27 08:00:00 [info] Windows session ending (close-app) - quitting the app\n"
          "2026-09-28 20:48:12 [info] willQuit: handler is ready for quit, so quitting\n", FALSE },
    };
    BOOL forUpdate = FALSE;
    SYSTEMTIME st;
    size_t marker;

    Check("updater: quit found", LastQuit(updater, &forUpdate, &st, TRUE));
    Check("updater: for an update", forUpdate);
    Check("updater: time of the last quit line", IsTime(&st, 28, 20, 48, 13));
    Check("closed by Windows: for an update", LastQuit(closed, &forUpdate, &st, TRUE) && forUpdate && IsTime(&st, 28, 20, 48, 13));
    Check("quit from the window: not an update", LastQuit(userQuit, &forUpdate, &st, FALSE) && !forUpdate && IsTime(&st, 24, 12, 38, 36));
    Check("Windows shutdown: not an update", LastQuit(shutdown, &forUpdate, &st, FALSE) && !forUpdate && IsTime(&st, 29, 9, 40, 15));
    for (marker = 0; marker < ARRAYSIZE(kMarkers); marker++) {
        BOOL ok = LastQuit(kMarkers[marker].log, &forUpdate, &st, kMarkers[marker].forUpdate) &&
                  forUpdate == kMarkers[marker].forUpdate && IsTime(&st, 28, 20, 48, 12);
        Check("a quit marker alone decides", ok);
        if (!ok) printf("        marker %s\n", kMarkers[marker].name);
    }
    Check("no quit line", !LastQuit(noQuit, &forUpdate, &st, FALSE));
    Check("empty log", !LastQuit("", &forUpdate, &st, FALSE));
    Check("missing quit log", !Core_LastQuit(NULL, 0, &st, &forUpdate));
    Check("a quit line dated a day that does not exist is not used",
          !LastQuit("2026-02-30 10:00:00 [info] Quitting app\n", &forUpdate, &st, FALSE));
}

static void TestRouting(void)
{
    const ULONGLONG window = SIGNIN_MAX_AGE_MINUTES * 60 * TICKS_PER_SECOND;
    ULONGLONG ticks[3];
    int targets[3], n;
    RouteReason why;

    n = Core_SelectTargets(0, NULL, TimeOnTestDay(7, 3, 0), window, TRUE, -1, -1, targets, &why);
    Check("nothing running -> default profile", n == 0 && why == ROUTE_NOTHING_RUNNING);

    n = Core_SelectTargets(1, NULL, TimeOnTestDay(7, 3, 0), window, TRUE, -1, -1, targets, &why);
    Check("one window -> it", n == 1 && targets[0] == 0 && why == ROUTE_ONLY_ONE);

    ticks[0] = TimeOnTestDay(7, 2, 54); ticks[1] = 0;
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 2, 59), window, TRUE, 1, 1, targets, &why);
    Check("sign-in -> the window that opened the browser, not the last used", n == 1 && targets[0] == 0 && why == ROUTE_SIGNIN);

    ticks[0] = TimeOnTestDay(7, 2, 54); ticks[1] = TimeOnTestDay(7, 3, 2);
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 7), window, TRUE, 0, 0, targets, &why);
    Check("sign-in -> the most recent browser opening", n == 1 && targets[0] == 1);

    ticks[0] = TimeOnTestDay(6, 30, 0); ticks[1] = TimeOnTestDay(6, 40, 0);
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, TRUE, 0, 0, targets, &why);
    Check("stale sign-ins -> every window checks the link", n == 2 && why == ROUTE_BROADCAST);

    ticks[0] = TimeOnTestDay(7, 5, 0); ticks[1] = 0;
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, TRUE, 1, 1, targets, &why);
    Check("a sign-in stamped two minutes ahead is ignored", n == 2 && why == ROUTE_BROADCAST);

    ticks[0] = TimeOnTestDay(7, 3, 30); ticks[1] = 0;
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, TRUE, 1, 1, targets, &why);
    Check("a sign-in stamped seconds ahead (clock skew) still counts", n == 1 && targets[0] == 0 && why == ROUTE_SIGNIN);

    n = Core_SelectTargets(3, NULL, TimeOnTestDay(7, 3, 0), window, TRUE, 2, 0, targets, &why);
    Check("sign-in link, no log -> every window", n == 3 && why == ROUTE_BROADCAST);

    ticks[0] = TimeOnTestDay(7, 2, 54); ticks[1] = 0;
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, FALSE, 1, 0, targets, &why);
    Check("other link -> last used window, whatever the sign-ins", n == 1 && targets[0] == 1 && why == ROUTE_LAST_USED);

    n = Core_SelectTargets(2, NULL, TimeOnTestDay(7, 3, 0), window, FALSE, -1, 1, targets, &why);
    Check("other link, no window in front -> default profile", n == 1 && targets[0] == 1 && why == ROUTE_DEFAULT);

    n = Core_SelectTargets(2, NULL, TimeOnTestDay(7, 3, 0), window, FALSE, -1, -1, targets, &why);
    Check("other link, default not running -> first window", n == 1 && targets[0] == 0 && why == ROUTE_FIRST);

    n = Core_SelectTargets(2, NULL, TimeOnTestDay(7, 3, 0), window, FALSE, 2, 5, targets, &why);
    Check("out-of-range last used and default -> first window", n == 1 && targets[0] == 0 && why == ROUTE_FIRST);

    ticks[0] = TimeOnTestDay(6, 48, 0); ticks[1] = 0;
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, TRUE, 1, 1, targets, &why);
    Check("a sign-in exactly at the age limit still counts", n == 1 && targets[0] == 0 && why == ROUTE_SIGNIN);
    ticks[0] = TimeOnTestDay(6, 47, 59);
    n = Core_SelectTargets(2, ticks, TimeOnTestDay(7, 3, 0), window, TRUE, 1, 1, targets, &why);
    Check("a sign-in a second past the age limit does not", n == 2 && why == ROUTE_BROADCAST);
}

static void TestShortcuts(void)
{
    const WCHAR *work = L"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work";
    const WCHAR *stock = L"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude";
    LinkInfo li;
    Profile stockProfile, workProfile;
    WCHAR out[MAX_PATH];

    ZeroMemory(&stockProfile, sizeof stockProfile);
    StringCchCopyW(stockProfile.folder, ARRAYSIZE(stockProfile.folder), L"Claude");
    StringCchCopyW(stockProfile.dataDir, ARRAYSIZE(stockProfile.dataDir), stock);
    stockProfile.isStock = TRUE;
    ZeroMemory(&workProfile, sizeof workProfile);
    StringCchCopyW(workProfile.folder, ARRAYSIZE(workProfile.folder), L"Claude-Work");
    StringCchCopyW(workProfile.dataDir, ARRAYSIZE(workProfile.dataDir), work);

    Check("--launch quoted", Core_ArgsSelectProfile(L"--launch \"Claude-Work\"", L"Claude-Work"));
    Check("--launch unquoted", Core_ArgsSelectProfile(L"--launch Claude-Work", L"claude-work"));
    Check("--launch with spaces", Core_ArgsSelectProfile(L"--launch \"Claude-Client A\"", L"Claude-Client A"));
    Check("--launch another profile", !Core_ArgsSelectProfile(L"--launch \"Claude-Work\"", L"Claude"));
    Check("no --launch", !Core_ArgsSelectProfile(L"\"Claude-Work\"", L"Claude-Work"));
    Check("--launch without value", !Core_ArgsSelectProfile(L"--launch", L"Claude-Work"));

    Check("quoted dir argument", Core_ArgsReferenceDir(L"\"C:\\Tools\\start.cmd\" \"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", work));
    Check("--user-data-dir=\"dir\"", Core_ArgsReferenceDir(L"--user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude\"", stock));
    Check("dir with trailing backslash", Core_ArgsReferenceDir(L"--user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude\\\"", stock));
    Check("stock dir is not a prefix match of Claude-Work", !Core_ArgsReferenceDir(L"\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", stock));
    Check("dir inside a longer path is not a match", !Core_ArgsReferenceDir(L"\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude\\sub\"", stock));
    Check("--user-data-dir=dir unquoted", Core_ArgsReferenceDir(L"--user-data-dir=C:\\Data\\Claude-Work --x", L"C:\\Data\\Claude-Work"));
    Check("dir with a longer name after a space is not a match",
          !Core_ArgsReferenceDir(L"--user-data-dir=\"C:\\Data\\Claude-Work 2\"", L"C:\\Data\\Claude-Work") &&
          !Core_ArgsReferenceDir(L"\"C:\\A b\\claude.exe\" \"--user-data-dir=C:\\Data\\Claude-Work 2\" --y", L"C:\\Data\\Claude-Work") &&
          Core_ArgsReferenceDir(L"--x \"--user-data-dir=C:\\Data\\Claude-Work 2\" --y", L"C:\\Data\\Claude-Work 2"));
    Check("dir in a command quoted whole", Core_ArgsReferenceDir(L"/c \"claude.exe --user-data-dir=C:\\Data\\Claude-Work --x\"", L"C:\\Data\\Claude-Work"));
    Check("a folder of three characters or fewer (a root) never matches", !Core_ArgsReferenceDir(L"\"C:\\\"", L"C:\\"));

    /* The command lines of Claude's processes, when it starts and when it starts itself again. */
    Check("a profile's Claude is told by its command line",
          Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\" ", &workProfile) &&
          Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" \"--user-data-dir=C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\" --restarted-by-app", &workProfile));
    Check("...and Main's, which names no folder",
          Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" ", &stockProfile) && Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --restarted-by-app", &stockProfile));
    Check("the process that starts it again too",
          Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=relauncher --no-sandbox --- \"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" \"--user-data-dir=C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", &workProfile) &&
          Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=relauncher --no-sandbox --- \"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\"", &stockProfile));
    Check("another profile's are not taken for it",
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", &stockProfile) &&
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=relauncher --no-sandbox --- \"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" \"--user-data-dir=C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", &stockProfile) &&
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work 2\"", &workProfile) && !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" ", &workProfile));
    Check("a program started with nothing after it, as Windows restarts one",
          !Core_CommandHasArguments(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" ") && !Core_CommandHasArguments(L"Claude.exe") &&
          !Core_CommandHasArguments(L"") && !Core_CommandHasArguments(NULL));
    Check("...and with something",
          Core_CommandHasArguments(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --startup") &&
          Core_CommandHasArguments(L"C:\\Claude.exe\tclaude://login"));
    Check("nor are the processes a running Claude has for itself",
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=crashpad-handler \"--user-data-dir=C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"", &workProfile) &&
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=renderer", &stockProfile) && !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=relauncher", &stockProfile) &&
          !Core_CommandOpensProfile(L"\"C:\\Program Files\\WindowsApps\\Claude_1\\app\\Claude.exe\" --type=relauncherish --- x", &stockProfile) && !Core_CommandOpensProfile(NULL, &stockProfile));

    ZeroMemory(&li, sizeof li);
    StringCchCopyW(li.target, ARRAYSIZE(li.target), L"C:\\Users\\x\\AppData\\Local\\Programs\\Claude Desktop Profiles Manager\\ClaudeDesktopProfilesManager.exe");
    StringCchCopyW(li.args, ARRAYSIZE(li.args), L"--launch \"Claude-Work\"");
    Check("our shortcut opens Work", Core_LinkOpensProfile(&li, &workProfile));
    Check("our Work shortcut does not open stock", !Core_LinkOpensProfile(&li, &stockProfile));
    li.args[0] = 0;
    Check("our manager shortcut opens no profile", !Core_LinkOpensProfile(&li, &stockProfile));

    ZeroMemory(&li, sizeof li);
    StringCchCopyW(li.target, ARRAYSIZE(li.target), L"C:\\Program Files\\WindowsApps\\Claude_2.16120.0.0_x64__pzs8sxrjxfjjc\\app\\Claude.exe");
    Check("plain Claude.exe shortcut opens stock", Core_LinkOpensProfile(&li, &stockProfile));
    Check("plain Claude.exe shortcut does not open Work", !Core_LinkOpensProfile(&li, &workProfile));
    StringCchCopyW(li.args, ARRAYSIZE(li.args), L"--user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\"");
    Check("Claude.exe --user-data-dir=Work opens Work", Core_LinkOpensProfile(&li, &workProfile));
    Check("Claude.exe --user-data-dir=Work does not open stock", !Core_LinkOpensProfile(&li, &stockProfile));
    StringCchCopyW(li.args, ARRAYSIZE(li.args), L"--user-data-dir=\"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude\"");
    Check("Claude.exe --user-data-dir=stock opens stock", Core_LinkOpensProfile(&li, &stockProfile));
    StringCchCopyW(stockProfile.movedFrom, ARRAYSIZE(stockProfile.movedFrom), stock);
    StringCchCopyW(stockProfile.dataDir, ARRAYSIZE(stockProfile.dataDir), L"C:\\Users\\Zo\x00EB Martin\\AppData\\Local\\Claude-Data\\claude_pzs8sxrjxfjjc");
    Check("...also once its data has moved", Core_LinkOpensProfile(&li, &stockProfile));
    Check("...and it still does not open Work", !Core_LinkOpensProfile(&li, &workProfile));

    ZeroMemory(&li, sizeof li);
    StringCchCopyW(li.parsing, ARRAYSIZE(li.parsing), L"::{4234D49B-0245-4DF3-B780-3893943456E1}\\Claude_pzs8sxrjxfjjc!Claude");
    Check("Start-menu style Claude shortcut opens stock", Core_LinkOpensProfile(&li, &stockProfile));
    StringCchCopyW(li.parsing, ARRAYSIZE(li.parsing), L"::{4234D49B-0245-4DF3-B780-3893943456E1}\\Claude_pzs8sxrjxfjjc!SshAskpass");
    Check("another app of the package is not Claude", !Core_LinkOpensProfile(&li, &stockProfile));
    StringCchCopyW(li.parsing, ARRAYSIZE(li.parsing), L"shell:AppsFolder\\AnthropicPBC.Claude_fnn82j28hfe8t!Claude");
    Check("the Microsoft Store package's Claude opens stock", Core_LinkOpensProfile(&li, &stockProfile));
    Check("the Store package's Claude does not open Work", !Core_LinkOpensProfile(&li, &workProfile));
    StringCchCopyW(li.parsing, ARRAYSIZE(li.parsing), L"shell:AppsFolder\\Contoso.NotClaude_abc!Claude");
    Check("a package whose name only ends in Claude is not Claude's", !Core_LinkOpensProfile(&li, &stockProfile));

    Check("package name: sideloaded Claude", Core_NamesClaudePackage(L"Claude_1.2.3.0_x64__pzs8sxrjxfjjc"));
    Check("package name: Claude of a publisher", Core_NamesClaudePackage(L"AnthropicPBC.Claude_2.0.0.0_x64__fnn82j28hfe8t"));
    Check("package name: case does not count", Core_NamesClaudePackage(L"claude_1_x64__a"));
    Check("package name: in a parsing name", Core_NamesClaudePackage(L"::{4234D49B-0245-4DF3-B780-3893943456E1}\\Claude_x!Claude"));
    Check("package name: other packages", !Core_NamesClaudePackage(L"ClaudeHelper_1_x64__a") && !Core_NamesClaudePackage(L"MyClaude_1_x64__a") &&
                                          !Core_NamesClaudePackage(L"Claude") && !Core_NamesClaudePackage(NULL));

    Core_ShortcutFileName(L"Work", 1, out, ARRAYSIZE(out));
    CheckStr("shortcut file name", L"Claude (Work).lnk", out);
    Core_ShortcutFileName(L"A/B:C*", 2, out, ARRAYSIZE(out));
    CheckStr("shortcut file name, sanitized, second copy", L"Claude (A_B_C_) (2).lnk", out);
    Core_ShortcutFileName(L"a\tb", 1, out, ARRAYSIZE(out));
    CheckStr("shortcut file name, control character replaced", L"Claude (a_b).lnk", out);
    Core_ShortcutFileName(L"a\x007F" L"b\x0085" L"c\x009F", 1, out, ARRAYSIZE(out));
    CheckStr("shortcut file name, DEL and C1 controls replaced", L"Claude (a_b_c_).lnk", out);
    Core_ShortcutFileName(NULL, 1, out, ARRAYSIZE(out));
    CheckStr("shortcut file name without a label", L"Claude ().lnk", out);
}

static void TestMisc(void)
{
    WCHAR a[64], b[64];
    Check("path equals ignores case and trailing slash", Core_PathEquals(L"C:\\Users\\X\\Claude\\", L"c:\\users\\x\\claude"));
    Check("path equals is not a prefix test", !Core_PathEquals(L"C:\\Users\\X\\Claude", L"C:\\Users\\X\\Claude-Work"));
    Check("ends with", Core_EndsWithI(L"x\\APP\\claude.EXE", L"\\app\\Claude.exe"));
    Check("contains", Core_ContainsI(L"abc --User-Data-Dir=x", L"--user-data-dir"));
    Check("our exe by name", Core_IsOurExe(L"D:\\portable\\claudedesktopprofilesmanager.exe"));
    Check("not our exe", !Core_IsOurExe(L"C:\\x\\Claude.exe"));
    Check("hash is case-insensitive", Core_HashIgnoringCase(L"Claude-Work") == Core_HashIgnoringCase(L"CLAUDE-WORK"));
    Check("hash differs", Core_HashIgnoringCase(L"Claude-Work") != Core_HashIgnoringCase(L"Claude-Perso"));
    Check("hash never changes (it names stored files and IDs)", Core_HashIgnoringCase(L"Claude-Work") == 0xC8C85B73u &&
                                                                 Core_HashIgnoringCase(L"") == 2166136261u);
    Core_ProfileAumid(L"Claude-Work", a, ARRAYSIZE(a));
    Core_ProfileAumid(L"claude-work", b, ARRAYSIZE(b));
    Check("AUMID stable and without spaces", wcscmp(a, b) == 0 && !wcschr(a, L' ') &&
          wcsncmp(a, APP_AUMID_PREFIX L"Profile.", wcslen(APP_AUMID_PREFIX L"Profile.")) == 0);
    Check("AUMID text never changes (pins and shortcuts carry it)", wcscmp(a, L"ClaudeDesktopProfilesManager.Profile.C8C85B73") == 0);
    Check("hash ignores the case of accented letters too", Core_HashIgnoringCase(L"Claude-\x00E9t\x00E9") ==
                                                            Core_HashIgnoringCase(L"CLAUDE-\x00C9T\x00C9"));
    {
        WCHAR longText[513];
        wmemset(longText, L'a', 511);
        longText[511] = 0;
        Check("hash: 511 characters are hashed", Core_HashIgnoringCase(longText) != 2166136261u);
        longText[511] = L'a';
        longText[512] = 0;
        Check("hash: 512 characters or more hash as an empty text", Core_HashIgnoringCase(longText) == 2166136261u);
    }
    Check("text hash: the bytes and the terminator", Core_HashText(CORE_HASH_START, L"ab") ==
                                                     Core_HashBytes(CORE_HASH_START, L"ab", 3 * sizeof(WCHAR)));
    Check("text hash: texts one after another never run together",
          Core_HashText(Core_HashText(CORE_HASH_START, L"ab"), L"c") != Core_HashText(Core_HashText(CORE_HASH_START, L"a"), L"bc"));
    Check("text hash: case counts", Core_HashText(CORE_HASH_START, L"a") != Core_HashText(CORE_HASH_START, L"A"));
    Check("path length without trailing separators", Core_TrimmedPathLength(L"C:\\a\\/") == 4 && Core_TrimmedPathLength(L"C:\\") == 3);
    Check("equals ignoring case", Core_EqualsI(L"ProgId", L"PROGID") && !Core_EqualsI(L"a", L"ab") && !Core_EqualsI(NULL, L"a"));
    Check("path order: equal paths", Core_PathCompare(L"C:\\Build\\", L"c:\\build") == 0);
    Check("path order: an empty path first", Core_PathCompare(L"", L"C:\\a") < 0 && Core_PathCompare(L"C:\\a", L"") > 0 &&
                                             Core_PathCompare(L"", L"") == 0);
    Check("path order: by name", Core_PathCompare(L"C:\\a", L"C:\\b") < 0 && Core_PathCompare(L"C:\\b", L"C:\\a") > 0);
    Check("package cache path", Core_PackageCachePath(L"C:\\L", L"Claude_x", L"Roaming", L"Claude", a, ARRAYSIZE(a)) &&
                                wcscmp(a, L"C:\\L\\Packages\\Claude_x\\LocalCache\\Roaming\\Claude") == 0);
    Check("package cache path needs a package", !Core_PackageCachePath(L"C:\\L", L"", L"Local", L"Claude", a, ARRAYSIZE(a)));
}

static void TestPathsAndTimes(void)
{
    SYSTEMTIME st;
    FILETIME t0, t1, t2, t3;
    Check("file inside the folder", Core_PathUnder(L"C:\\Users\\X\\Desktop\\a.lnk", L"C:\\Users\\X\\Desktop"));
    Check("folder with trailing slash", Core_PathUnder(L"c:\\users\\x\\desktop\\sub\\a.lnk", L"C:\\Users\\X\\Desktop\\"));
    Check("the folder itself", Core_PathUnder(L"C:\\Users\\X\\Desktop", L"C:\\Users\\X\\Desktop"));
    Check("a sibling with the same prefix is outside", !Core_PathUnder(L"C:\\Users\\X\\Desktop2\\a.lnk", L"C:\\Users\\X\\Desktop"));
    Check("another folder", !Core_PathUnder(L"D:\\a.lnk", L"C:\\Users\\X\\Desktop"));
    Check("a file under a drive root", Core_PathUnder(L"C:\\a.lnk", L"C:\\"));
    Check("a drive root is inside itself", Core_PathUnder(L"C:\\", L"C:\\"));
    Check("a forward slash separates folders too", Core_PathUnder(L"C:\\a/b", L"C:\\a") && !Core_PathUnder(L"C:\\ab/c", L"C:\\a"));
    Check("a different drive is outside a root", !Core_PathUnder(L"D:\\a.lnk", L"C:\\"));

    ZeroMemory(&st, sizeof st);
    st.wYear = 2026; st.wMonth = 9; st.wDay = 27; st.wHour = 8; st.wMinute = 15; st.wSecond = 40; st.wMilliseconds = 500;
    SystemTimeToFileTime(&st, &t0);
    st.wSecond = 41;
    SystemTimeToFileTime(&st, &t1);
    st.wSecond = 42;
    SystemTimeToFileTime(&st, &t2);
    st.wMinute = 16; st.wSecond = 40;
    SystemTimeToFileTime(&st, &t3);
    Check("same FAT time within a second", Core_SameFatTime(&t0, &t1));
    Check("2 seconds later is another FAT time", !Core_SameFatTime(&t0, &t2));
    Check("another minute", !Core_SameFatTime(&t0, &t3));
}

static void TestProfileFilePaths(void)
{
    Profile p;
    WCHAR out[MAX_PATH], physical[MAX_PATH], large[MAX_PATH];
    const WCHAR *logical = L"C:\\Users\\X\\AppData\\Roaming\\Claude";
    const WCHAR *storage = L"C:\\Users\\X\\AppData\\Local\\Packages\\Claude_test\\LocalCache\\Roaming\\Claude";
    ZeroMemory(&p, sizeof p);
    StringCchCopyW(p.dataDir, ARRAYSIZE(p.dataDir), logical);
    StringCchCopyW(p.storageDir, ARRAYSIZE(p.storageDir), storage);
    StringCchPrintfW(physical, ARRAYSIZE(physical), L"%s\\scratch-workspaces\\a\\b\\work", storage);
    Check("profile path: logical root resolves", Core_ProfileFilePath(&p, logical, out, ARRAYSIZE(out)) &&
          wcscmp(out, storage) == 0);
    Check("profile path: logical descendant resolves", Core_ProfileFilePath(&p,
          L"C:\\Users\\X\\AppData\\Roaming\\Claude\\scratch-workspaces\\a\\b\\work", out, ARRAYSIZE(out)) &&
          wcscmp(out, physical) == 0);
    Check("profile path: case does not affect ownership", Core_ProfileFilePath(&p,
          L"c:\\users\\x\\appdata\\roaming\\claude\\scratch-workspaces\\a\\b\\work", out, ARRAYSIZE(out)) &&
          wcscmp(out, physical) == 0);
    Check("profile path: physical descendant stays physical", Core_ProfileFilePath(&p, physical, out, ARRAYSIZE(out)) &&
          wcscmp(out, physical) == 0);
    Check("profile path: an external project stays external", Core_ProfileFilePath(&p, L"D:\\Project", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"D:\\Project") == 0);
    Check("profile path: similarly named sibling stays separate", Core_ProfileFilePath(&p,
          L"C:\\Users\\X\\AppData\\Roaming\\Claude-Work\\project", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"C:\\Users\\X\\AppData\\Roaming\\Claude-Work\\project") == 0);
    StringCchCatW(p.dataDir, ARRAYSIZE(p.dataDir), L"\\");
    StringCchCatW(p.storageDir, ARRAYSIZE(p.storageDir), L"\\");
    Check("profile path: trailing root separators are bounded", Core_ProfileFilePath(&p,
          L"C:\\Users\\X\\AppData\\Roaming\\Claude\\scratch-workspaces\\a\\b\\work", out, ARRAYSIZE(out)) &&
          wcscmp(out, physical) == 0);
    StringCchCopyW(out, ARRAYSIZE(out), logical);
    Check("profile path: in-place logical root resolves", Core_ProfileFilePath(&p, out, out, ARRAYSIZE(out)) &&
          wcscmp(out, storage) == 0);
    StringCchCopyW(out, ARRAYSIZE(out), physical);
    Check("profile path: in-place physical path is preserved", Core_ProfileFilePath(&p, out, out, ARRAYSIZE(out)) &&
          wcscmp(out, physical) == 0);
    Check("profile path: a small output fails empty", !Core_ProfileFilePath(&p, logical, out, 8) && !out[0]);
    Check("profile path: a small external output fails empty", !Core_ProfileFilePath(&p, L"D:\\Project", out, 8) && !out[0]);
    wmemset(large, L'x', ARRAYSIZE(large) - 1);
    large[ARRAYSIZE(large) - 1] = 0;
    StringCchCopyW(p.storageDir, ARRAYSIZE(p.storageDir), large);
    Check("profile path: a long mapped path fails empty", !Core_ProfileFilePath(&p,
          L"C:\\Users\\X\\AppData\\Roaming\\Claude\\project", out, ARRAYSIZE(out)) && !out[0]);
    p.storageDir[0] = 0;
    Check("profile path: unresolved storage refuses logical I/O", !Core_ProfileFilePath(&p, logical, out, ARRAYSIZE(out)) && !out[0]);
    Check("profile path: unresolved storage permits external I/O", Core_ProfileFilePath(&p, L"D:\\Project", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"D:\\Project") == 0);
    Check("profile path: a missing input fails empty", !Core_ProfileFilePath(&p, NULL, out, ARRAYSIZE(out)) && !out[0]);
    Check("profile path: an empty input fails empty", !Core_ProfileFilePath(&p, L"", out, ARRAYSIZE(out)) && !out[0]);
    Check("profile path: a missing profile fails empty", !Core_ProfileFilePath(NULL, logical, out, ARRAYSIZE(out)) && !out[0]);
    Check("profile path: a missing output is refused", !Core_ProfileFilePath(&p, logical, NULL, ARRAYSIZE(out)));
    Check("profile path: an empty output buffer is refused", !Core_ProfileFilePath(&p, logical, out, 0));
    StringCchCopyW(p.storageDir, ARRAYSIZE(p.storageDir), p.dataDir);
    Check("profile path: a physical profile preserves its path", Core_ProfileFilePath(&p,
          L"C:\\Users\\X\\AppData\\Roaming\\Claude\\project", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"C:\\Users\\X\\AppData\\Roaming\\Claude\\project") == 0);
}

/* Main once Claude keeps its data in Claude-Data: paths of before name the
 * folder it left. */
static void TestMovedProfilePaths(void)
{
    Profile p;
    WCHAR out[MAX_PATH];
    ZeroMemory(&p, sizeof p);
    p.isStock = TRUE;
    StringCchCopyW(p.dataDir, ARRAYSIZE(p.dataDir), L"C:\\L\\Claude-Data\\claude_x");
    StringCchCopyW(p.storageDir, ARRAYSIZE(p.storageDir), p.dataDir);
    StringCchCopyW(p.movedFrom, ARRAYSIZE(p.movedFrom), L"C:\\R\\Claude");
    Check("moved profile: a path of before is found in the new folder",
          Core_ProfileFilePath(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b\\w", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"C:\\L\\Claude-Data\\claude_x\\scratch-workspaces\\a\\b\\w") == 0);
    Check("moved profile: a path of now stays",
          Core_ProfileFilePath(&p, L"C:\\L\\Claude-Data\\claude_x\\config.json", out, ARRAYSIZE(out)) &&
          wcscmp(out, L"C:\\L\\Claude-Data\\claude_x\\config.json") == 0);
    Check("moved profile: both folders are its own", Core_InProfile(&p, L"c:\\r\\claude\\x") && Core_InProfile(&p, L"C:\\L\\Claude-Data\\claude_x"));
    Check("moved profile: another profile's is not", !Core_InProfile(&p, L"C:\\R\\Claude-Work\\x") && !Core_InProfile(&p, L"") && !Core_InProfile(&p, NULL));
    Check("\"no folder\" area: of now and of before", Core_InScratchArea(&p, L"C:\\L\\Claude-Data\\claude_x\\scratch-workspaces\\a\\b\\w") &&
          Core_InScratchArea(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b\\w"));
    Check("a \"no folder\" session's own folder: right in an account's area, now or before", Core_IsScratchFolder(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b\\w") &&
          Core_IsScratchFolder(&p, L"C:\\L\\Claude-Data\\claude_x\\scratch-workspaces\\a\\b\\w\\"));
    Check("...neither the area, nor a folder in it, nor one elsewhere", !Core_IsScratchFolder(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b") &&
          !Core_IsScratchFolder(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b\\") && !Core_IsScratchFolder(&p, L"C:\\R\\Claude\\scratch-workspaces\\a\\b\\w\\x") &&
          !Core_IsScratchFolder(&p, L"D:\\a\\b\\w"));
    Check("\"no folder\" area: not the data folder nor a look-alike", !Core_InScratchArea(&p, L"C:\\R\\Claude") &&
          !Core_InScratchArea(&p, L"C:\\R\\Claude\\scratch-workspaces-old\\w") && !Core_InScratchArea(&p, L"D:\\scratch-workspaces\\w"));
    p.movedFrom[0] = 0;
    Check("a profile that never moved has one folder", !Core_InProfile(&p, L"C:\\R\\Claude\\x"));
}

static void TestShortTempNames(void)
{
    WCHAR out[SESSION_ID_CCH];
    Check("short temporary name", Core_ShortTempName(L"3f6c1a92-5d0e-4b7a-9c84-1e2d3f4a5b6c", out, ARRAYSIZE(out)) && wcscmp(out, L"867660039506") == 0);
    Check("short temporary name: the id's case does not count",
          Core_ShortTempName(L"5E8D2C71-9A3B-4F60-8D15-7C6B5A4E3D2F", out, ARRAYSIZE(out)) && wcscmp(out, L"264922013459") == 0);
    Check("short temporary name: twelve digits, zeros included",
          Core_ShortTempName(L"00000000-0000-0000-0000-000000000162", out, ARRAYSIZE(out)) && wcscmp(out, L"001439239195") == 0);
    Check("short temporary name: only of an id", !Core_ShortTempName(L"3f6c1a92", out, ARRAYSIZE(out)));
}

static BOOL MemberIs(const char *json, const char *key, const char *expect)
{
    const char *v = NULL;
    size_t n = 0;
    if (!Core_JsonMember(json, strlen(json), key, &v, &n)) return expect == NULL;
    return expect && n == strlen(expect) && memcmp(v, expect, n) == 0;
}

static void TestJsonAndVersions(void)
{
    const char *cfg = "\xEF\xBB\xBF{ \"preferences\": {\"menuBarEnabled\": true, \"x\": [1, \"]\"]},\n"
                      "  \"mcpServers\": {\"a\": {\"command\": \"c:\\\\t\\\"x.exe\", \"args\": []}}, \"n\": 12 }";
    DWORD a[4], b[4];

    Check("json: object member", MemberIs(cfg, "mcpServers", "{\"a\": {\"command\": \"c:\\\\t\\\"x.exe\", \"args\": []}}"));
    Check("json: nested object kept whole", MemberIs(cfg, "preferences", "{\"menuBarEnabled\": true, \"x\": [1, \"]\"]}"));
    Check("json: number", MemberIs(cfg, "n", "12"));
    Check("json: nested key is not a member", MemberIs(cfg, "menuBarEnabled", NULL));
    Check("json: missing key", MemberIs(cfg, "locale", NULL));
    Check("json: string with its quotes", MemberIs("{\"tag_name\":\"v1.2.3\",\"x\":1}", "tag_name", "\"v1.2.3\""));
    Check("json: not an object", MemberIs("[1]", "a", NULL));
    Check("json: truncated", MemberIs("{\"a\": {\"b\": 1", "a", NULL));

    {
        /* A session record as Claude Desktop writes it. */
        static const char rec[] = "{\"sessionId\":\"local_1\",\"title\":\"Revue du d\xC3\xA9ploiement\","
                                  "\"cwd\":\"C:\\\\Users\\\\Zo\\u00eb\\\\a \\\"b\\\"\",\"isStarred\":true,\"isArchived\":false,"
                                  "\"lastActivityAt\":1790639580461,\"emoji\":\"\\ud83d\\ude00\",\"bad\":\"\\x\"}";
        const char *v;
        size_t n;
        WCHAR s[64];
        ULONGLONG t;
        Check("json string: UTF-8 kept", Core_JsonMember(rec, strlen(rec), "title", &v, &n) &&
                                          Core_JsonString(v, n, s, ARRAYSIZE(s)) && wcscmp(s, L"Revue du d\x00E9ploiement") == 0);
        Check("json string: escapes", Core_JsonMember(rec, strlen(rec), "cwd", &v, &n) &&
                                      Core_JsonString(v, n, s, ARRAYSIZE(s)) && wcscmp(s, L"C:\\Users\\Zo\x00EB\\a \"b\"") == 0);
        Check("json string: surrogate pair", Core_JsonMember(rec, strlen(rec), "emoji", &v, &n) &&
                                             Core_JsonString(v, n, s, ARRAYSIZE(s)) && s[0] == 0xD83D && s[1] == 0xDE00 && s[2] == 0);
        Check("json string: bad escape refused", Core_JsonMember(rec, strlen(rec), "bad", &v, &n) && !Core_JsonString(v, n, s, ARRAYSIZE(s)));
        Check("json string: a lone surrogate escape becomes U+FFFD", Core_JsonString("\"a\\ud83db\"", 10, s, ARRAYSIZE(s)) &&
              s[0] == L'a' && s[1] == 0xFFFD && s[2] == L'b' && s[3] == 0);
        Check("json string: too small a buffer fails", Core_JsonMember(rec, strlen(rec), "title", &v, &n) && !Core_JsonString(v, n, s, 8));
        Check("json string: not a string", Core_JsonMember(rec, strlen(rec), "isStarred", &v, &n) && !Core_JsonString(v, n, s, ARRAYSIZE(s)));
        Check("json string: empty", Core_JsonString("\"\"", 2, s, ARRAYSIZE(s)) && s[0] == 0);
        Check("json string: incomplete escape refused", !Core_JsonString("\"\\\"", 3, s, ARRAYSIZE(s)));
        Check("json string: unescaped quote refused", !Core_JsonString("\"a\"b\"", 5, s, ARRAYSIZE(s)));
        Check("json string: unescaped control refused", !Core_JsonString("\"a\nb\"", 5, s, ARRAYSIZE(s)));
        Check("json string: malformed UTF-8 refused", !Core_JsonString("\"\xC3\"", 3, s, ARRAYSIZE(s)));
        Check("json string: direct UTF-8 exact buffer", Core_JsonString("\"\xC3\xA9\"", 4, s, 2) && s[0] == 0xE9 && s[1] == 0);
        Check("json string: direct surrogate pair", Core_JsonString("\"\xF0\x9F\x98\x80\"", 6, s, 3) &&
              s[0] == 0xD83D && s[1] == 0xDE00 && s[2] == 0);
        Check("json string: escaped and direct text agree", Core_JsonString("\"\xC3\xA9\\u00e9\"", 10, s, 3) &&
              wcscmp(s, L"\xE9\xE9") == 0);
        Check("json string: empty fits terminator only", Core_JsonString("\"\"", 2, s, 1) && s[0] == 0);
        Check("json string: nonempty needs space beyond terminator", !Core_JsonString("\"x\"", 3, s, 1) && s[0] == 0);
        {
            WCHAR tiny[2] = { 0x1234, 0x5678 };
            Check("json string: direct conversion preserves buffer boundary", !Core_JsonString("\"x\"", 3, tiny, 1) &&
                  tiny[0] == 0 && tiny[1] == 0x5678);
            tiny[0] = 0x1234;
            Check("json string: escaped conversion preserves buffer boundary", !Core_JsonString("\"\\u0078\"", 8, tiny, 1) &&
                  tiny[0] == 0 && tiny[1] == 0x5678);
        }
        Check("json text: a text too long for the buffer keeps its beginning", Core_JsonText("\"abcdef\"", 8, s, 4) && wcscmp(s, L"abc") == 0);
        Check("json text: never half a surrogate pair", Core_JsonText("\"ab\xF0\x9F\x98\x80\"", 8, s, 4) && wcscmp(s, L"ab") == 0);
        Check("json text: malformed refused", !Core_JsonText("\"ab\\x\"", 6, s, 3) && !Core_JsonText("12", 2, s, ARRAYSIZE(s)));
        {
            static const char lines[] = "e\":\"cut\"}\n{\"title\":\"one\",\"cwd\":\"C:\\\\A\"}\n{\"text\":\"say \\\"title\\\":\\\"no\\\"\"}\n{\"title\":\"two\"}\n{\"title\":\"thr";
            const size_t whole = sizeof lines - 1;
            Check("json find: the first string of a name", Core_JsonFindString(lines, whole, "title", FALSE, s, ARRAYSIZE(s)) && wcscmp(s, L"one") == 0);
            Check("json find: the last whole one, never one inside another string", Core_JsonFindString(lines, whole, "title", TRUE, s, ARRAYSIZE(s)) && wcscmp(s, L"two") == 0);
            Check("json find: decoded", Core_JsonFindString(lines, whole, "cwd", TRUE, s, ARRAYSIZE(s)) && wcscmp(s, L"C:\\A") == 0);
            Check("json find: none", !Core_JsonFindString(lines, whole, "summary", FALSE, s, ARRAYSIZE(s)) && !s[0] && !Core_JsonFindString(lines, whole, "summary", TRUE, s, ARRAYSIZE(s)) &&
                  !Core_JsonFindString("\"title", 6, "title", TRUE, s, ARRAYSIZE(s)));
            Check("json find: right at the start and at the end", Core_JsonFindString("\"a\":\"b\"", 7, "a", FALSE, s, ARRAYSIZE(s)) && s[0] == L'b' &&
                  Core_JsonFindString("\"a\":\"b\"", 7, "a", TRUE, s, ARRAYSIZE(s)) && s[0] == L'b');
        }
        Check("iso time", Core_IsoTimeMs(L"1970-01-01T00:00:01.000Z") == 1000 && Core_IsoTimeMs(L"2026-09-28T23:13:00.461Z") == 1790637180000ULL &&
              Core_IsoTimeMs(L"2026-09-28T23:13:00Z") == 1790637180000ULL);
        Check("iso time: anything else is none", !Core_IsoTimeMs(L"") && !Core_IsoTimeMs(L"2026-13-28T23:13:00Z") && !Core_IsoTimeMs(L"2026-09-28 23:13:00") &&
              !Core_IsoTimeMs(L"2026-09-28T23:13:00+02:00") && !Core_IsoTimeMs(L"1969-12-31T23:59:59Z"));
        Check("json number", Core_JsonMember(rec, strlen(rec), "lastActivityAt", &v, &n) && Core_JsonNumber(v, n, &t) && t == 1790639580461ULL);
        Check("json number: not a number", !Core_JsonNumber("12a", 3, &t) && !Core_JsonNumber("", 0, &t));
        Check("json number: no sign or fraction", !Core_JsonNumber("-1", 2, &t) && !Core_JsonNumber("1.5", 3, &t));
        Check("json number: largest unsigned value", Core_JsonNumber("18446744073709551615", 20, &t) && t == ~0ULL);
        Check("json number: unsigned overflow refused", !Core_JsonNumber("18446744073709551616", 20, &t));
        Check("json true", Core_JsonMember(rec, strlen(rec), "isStarred", &v, &n) && Core_JsonTrue(v, n));
        Check("json false", Core_JsonMember(rec, strlen(rec), "isArchived", &v, &n) && !Core_JsonTrue(v, n));
    }

    Check("version: v1.2.3", Core_ParseVersion(L"v1.2.3", a) && a[0] == 1 && a[1] == 2 && a[2] == 3 && a[3] == 0);
    Check("version: 2.1 and 2.1.0 are equal", Core_ParseVersion(L"2.1", a) && Core_ParseVersion(L"2.1.0", b) && Core_CompareVersions(a, b) == 0);
    Check("version: 1.10 is newer than 1.9", Core_ParseVersion(L"1.10", a) && Core_ParseVersion(L"1.9", b) && Core_CompareVersions(a, b) > 0);
    Check("version: 1.0.0 is older than 1.0.1", Core_ParseVersion(L"v1.0.0", a) && Core_ParseVersion(L"v1.0.1", b) && Core_CompareVersions(a, b) < 0);
    Check("version: suffix ignored", Core_ParseVersion(L"v3.4-beta", a) && a[0] == 3 && a[1] == 4);
    Check("version: not a version", !Core_ParseVersion(L"latest", a) && !Core_ParseVersion(NULL, a));
    Check("version: a number above 65535 refused", !Core_ParseVersion(L"1.65536", a));
    Check("version: four numbers at most", Core_ParseVersion(L"1.2.3.4.5", a) && a[0] == 1 && a[3] == 4);
    Check("version: this program's numbers and text agree",
          Core_ParseVersion(APP_VERSION_WSTR, a) && a[0] == APP_VERSION_MAJOR && a[1] == APP_VERSION_MINOR &&
          a[2] == APP_VERSION_PATCH && a[3] == 0);
}

static BOOL EntryKindIs(const char *json, SessionEntryKind expected)
{
    return Core_SessionEntryKind(json, strlen(json)) == expected;
}

static void TestSessionEntries(void)
{
    Check("entry: a session of this PC", EntryKindIs("{\"sessionId\":\"local_1\",\"cwd\":\"C:\\\\x\",\"sshConfig\":null}", ENTRY_LOCAL));
    Check("entry: over SSH", EntryKindIs("{\"sessionId\":\"local_2\",\"sshConfig\":{\"host\":\"box\"}}", ENTRY_ELSEWHERE));
    Check("entry: in WSL", EntryKindIs("{\"sessionId\":\"local_3\",\"wslConfig\":{\"distro\":\"Ubuntu\"}}", ENTRY_ELSEWHERE));
    Check("entry: in the cloud", EntryKindIs("{\"sessionId\":\"local_4\",\"cloudSessionId\":\"session_01\"}", ENTRY_ELSEWHERE));
    Check("entry: moved to the cloud", EntryKindIs("{\"sessionId\":\"local_5\",\"movedToCloud\":true}", ENTRY_ELSEWHERE));
    Check("entry: not moved", EntryKindIs("{\"sessionId\":\"local_6\",\"movedToCloud\":false,\"cloudSessionId\":null}", ENTRY_LOCAL));
    Check("entry: moved to the cloud, as an object", EntryKindIs("{\"sessionId\":\"local_8\",\"movedToCloud\":{\"cloudSessionId\":\"session_02\"}}",
                                                                 ENTRY_ELSEWHERE));
    Check("entry: moved to nowhere", EntryKindIs("{\"sessionId\":\"local_9\",\"movedToCloud\":null}", ENTRY_LOCAL));
    Check("entry: a nested sshConfig is not the entry's",
          EntryKindIs("{\"sessionId\":\"local_7\",\"meta\":{\"sshConfig\":{\"host\":\"box\"}}}", ENTRY_LOCAL));
    Check("entry: no sessionId", EntryKindIs("{\"title\":\"x\"}", ENTRY_NOT_SESSION));
    Check("entry: sessionId not a string", EntryKindIs("{\"sessionId\":12}", ENTRY_NOT_SESSION));
    Check("entry: empty sessionId", EntryKindIs("{\"sessionId\":\"\"}", ENTRY_NOT_SESSION));
    Check("entry: not JSON", EntryKindIs("local_1", ENTRY_NOT_SESSION) && Core_SessionEntryKind(NULL, 0) == ENTRY_NOT_SESSION);
}

static BOOL SetMemberGives(const char *json, const char *key, const char *raw, const char *expected)
{
    char out[256];
    size_t n = 0;
    BOOL ok = Core_JsonSetMember(json, strlen(json), key, raw, out, sizeof out, &n);
    if (!expected) return !ok;
    return ok && n == strlen(expected) && memcmp(out, expected, n) == 0;
}

static BOOL QuotesAs(const WCHAR *s, const char *expected)
{
    char out[64];
    return Core_JsonQuote(s, out, sizeof out) && strcmp(out, expected) == 0;
}

/* Runs `in` through Core_ReplaceChunk cut in two at `cut`, as a file read in
 * two chunks, and compares with `expected`. */
static BOOL ReplaceCut(const char *in, size_t cut, const CoreSwap *swaps, int count, const char *expected)
{
    char buf[256], out[512];
    size_t len = strlen(in), held, used = 0, n = 0;
    memcpy(buf, in, cut);
    n += Core_ReplaceChunk(buf, cut, swaps, count, FALSE, out + n, &used);
    held = cut - used;
    memmove(buf, buf + used, held);
    memcpy(buf + held, in + cut, len - cut);
    n += Core_ReplaceChunk(buf, held + len - cut, swaps, count, TRUE, out + n, &used);
    return n == strlen(expected) && memcmp(out, expected, n) == 0;
}

static void TestSessionEdits(void)
{
    static const CoreSwap swaps[] = {
        { "\"sessionId\":\"a1\"", "\"sessionId\":\"b2\"" },
        { "\"cwd\":\"C:\\\\old\"", "\"cwd\":\"D:\\\\newer\"" },
    };
    const char *line = "{\"sessionId\":\"a1\",\"cwd\":\"C:\\\\old\",\"x\":\"\\\"sessionId\\\":\\\"a1\\\"\"}\n{\"sessionId\":\"a1\"}";
    const char *swapped = "{\"sessionId\":\"b2\",\"cwd\":\"D:\\\\newer\",\"x\":\"\\\"sessionId\\\":\\\"a1\\\"\"}\n{\"sessionId\":\"b2\"}";
    PendingEdit e, back;
    WCHAR text[400], name[64];
    SYSTEMTIME day;
    size_t cut;
    BOOL allCuts = TRUE;

    Check("json set: a member is replaced in place", SetMemberGives("{\"title\":\"a\",\"n\":1}", "title", "\"b\"", "{\"title\":\"b\",\"n\":1}"));
    Check("json set: a missing member is added last", SetMemberGives("{\"n\":1}\n", "isStarred", "true", "{\"n\":1,\"isStarred\":true}\n"));
    Check("json set: into an empty object", SetMemberGives("{ }", "k", "1", "{\"k\":1 }"));
    Check("json set: a nested member of that name is not the one",
          SetMemberGives("{\"x\":{\"title\":\"n\"}}", "title", "\"t\"", "{\"x\":{\"title\":\"n\"},\"title\":\"t\"}"));
    Check("json set: the BOM stays", SetMemberGives("\xEF\xBB\xBF{\"a\":0}", "a", "2", "\xEF\xBB\xBF{\"a\":2}"));
    Check("json set: not an object", SetMemberGives("[1]", "a", "1", NULL) && SetMemberGives("", "a", "1", NULL));
    {
        char small[8];
        size_t n;
        Check("json set: too small a buffer fails", !Core_JsonSetMember("{\"a\":1}", 7, "title", "\"long\"", small, sizeof small, &n));
    }

    Check("json quote: plain", QuotesAs(L"Trading", "\"Trading\""));
    Check("json quote: quotes and backslashes", QuotesAs(L"C:\\a \"b\"", "\"C:\\\\a \\\"b\\\"\""));
    Check("json quote: a control character", QuotesAs(L"a\nb", "\"a\\u000ab\""));
    Check("json quote: UTF-8", QuotesAs(L"red\x00E9marrage", "\"red\xC3\xA9marrage\""));
    Check("json quote: a surrogate pair", QuotesAs(L"\xD83D\xDE00", "\"\xF0\x9F\x98\x80\""));
    Check("json quote: a lone surrogate becomes U+FFFD", QuotesAs(L"a\xD800", "\"a\xEF\xBF\xBD\""));
    {
        char small[7];
        {
            static const char own[] = "{ \"a\" : 1 ,\"b\":{\"x\":2}\n}", other[] = "{\"b\":{\"x\":9},\"c\":[1,2],\"\\u00e9\":\"d\"}";
            static const char both[] = "{ \"a\" : 1 ,\"b\":{\"x\":2},\"c\":[1,2],\"\\u00e9\":\"d\"\n}";
            char joined[80];
            size_t n;
            Check("json add: only the members it lacks, last, its own untouched",
                  Core_JsonAddMembers(own, sizeof own - 1, other, sizeof other - 1, joined, sizeof joined, &n) && n == sizeof both - 1 && memcmp(joined, both, n) == 0);
            Check("json add: to an empty object, from an empty one", Core_JsonAddMembers("{}", 2, "{\"a\":1}", 7, joined, sizeof joined, &n) && n == 7 && memcmp(joined, "{\"a\":1}", 7) == 0 &&
                  Core_JsonAddMembers("{\"a\":1}", 7, "{ }", 3, joined, sizeof joined, &n) && n == 7);
            Check("json add: too small a buffer or no object fails", !Core_JsonAddMembers("{}", 2, "{\"a\":1}", 7, joined, 6, &n) && !Core_JsonAddMembers("[]", 2, "{\"a\":1}", 7, joined, sizeof joined, &n));
        }
        Check("json quote: too small a buffer fails", !Core_JsonQuote(L"abcdef", small, 4));
        Check("json quote: a character of four bytes and the terminator fit exactly", Core_JsonQuote(L"\xD83D\xDE00", small, 7));
        Check("json quote: a character of four bytes needs room for all of them", !Core_JsonQuote(L"\xD83D\xDE00", small, 6));
    }

    Check("project folder: as Claude Code names it", Core_ProjectDirName(L"C:\\Users\\Zo\x00EB Martin\\Desktop\\my-project", name, ARRAYSIZE(name)) &&
                                                     wcscmp(name, L"C--Users-Zo--Martin-Desktop-my-project") == 0);
    {
        WCHAR longPath[CORE_PROJECT_NAME_MAX + 2], big[CORE_PROJECT_NAME_MAX + 8];
        wmemset(longPath, L'a', CORE_PROJECT_NAME_MAX);
        longPath[CORE_PROJECT_NAME_MAX] = 0;
        Check("project folder: 200 characters are kept", Core_ProjectDirName(longPath, big, ARRAYSIZE(big)) && wcslen(big) == CORE_PROJECT_NAME_MAX);
        longPath[CORE_PROJECT_NAME_MAX] = L'a';
        longPath[CORE_PROJECT_NAME_MAX + 1] = 0;
        Check("project folder: longer ones get a hash we do not make", !Core_ProjectDirName(longPath, big, ARRAYSIZE(big)));
        Check("project folder: none for an empty folder", !Core_ProjectDirName(L"", big, ARRAYSIZE(big)));
        Check("project folder: a long working folder fits its own buffer",
              Core_ProjectDirName(L"C:\\Users\\Zo\x00EB Martin\\AppData\\Roaming\\Claude-Work\\scratch-workspaces\\"
                                  L"0f0f0f0f-0f0f-4f0f-8f0f-0f0f0f0f0f0f\\1e1e1e1e-1e1e-4e1e-8e1e-1e1e1e1e1e1e\\scratch-2026-10-01-abcdef",
                                  big, ARRAYSIZE(big)));
    }
    {
        WCHAR scratchDir[MAX_PATH];
        Check("scratch area of an entries folder", Core_ScratchDirFor(L"C:\\R\\Claude-Work", L"C:\\S\\claude-code-sessions\\acc\\org",
                                                                      scratchDir, ARRAYSIZE(scratchDir)) &&
              wcscmp(scratchDir, L"C:\\R\\Claude-Work\\scratch-workspaces\\acc\\org") == 0);
        Check("scratch area needs an account and an organization", !Core_ScratchDirFor(L"C:\\R", L"org", scratchDir, ARRAYSIZE(scratchDir)) &&
              !Core_ScratchDirFor(L"C:\\R", L"C:\\S\\\\org", scratchDir, ARRAYSIZE(scratchDir)));
    }

    Check("session id: valid", Core_IsUuid(L"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d"));
    Check("session id: wrong length or character", !Core_IsUuid(L"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4") &&
                                                  !Core_IsUuid(L"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3g4d") &&
                                                  !Core_IsUuid(L"0a1b2c3d04e5f-4a6b-8c7d-9e0f1a2b3c4d") && !Core_IsUuid(NULL));
    Check("resume link", Core_ResumeLink(L"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d", text, ARRAYSIZE(text)) &&
                         wcscmp(text, L"claude://resume?session=0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d") == 0);
    Check("resume link: never with something else", !Core_ResumeLink(L"x&evil=1", text, ARRAYSIZE(text)));

    ZeroMemory(&day, sizeof day);
    day.wYear = 2026;
    day.wMonth = 9;
    day.wDay = 15;
    Core_ScratchName(&day, 0x1242EDE0, name, ARRAYSIZE(name));
    CheckStr("scratch folder: as Claude Desktop names them", L"scratch-2026-09-15-42ede0", name);

    for (cut = 0; cut <= strlen(line); cut++)
        if (!ReplaceCut(line, cut, swaps, 2, swapped)) {
            printf("        cut at %u\n", (unsigned)cut);
            allCuts = FALSE;
        }
    Check("replace: the same wherever the file is cut into chunks", allCuts);
    {
        /* Swaps whose `from` starts another one's: the first that matches wins, wherever the cut. */
        static const CoreSwap longerFirst[] = { { "abcdef", "X" }, { "abc", "Y" } };
        static const CoreSwap shorterFirst[] = { { "abc", "Y" }, { "abcdef", "X" } };
        static const struct { const CoreSwap *swaps; const char *in, *expected; } kPrefixCases[] = {
            { longerFirst, "abcdef", "X" },
            { longerFirst, "abcdeZ", "YdeZ" },
            { longerFirst, "abcabcdef", "YX" },
            { shorterFirst, "abcdef", "Ydef" },
        };
        size_t prefixCase;
        allCuts = TRUE;
        for (prefixCase = 0; prefixCase < ARRAYSIZE(kPrefixCases); prefixCase++)
            for (cut = 0; cut <= strlen(kPrefixCases[prefixCase].in); cut++)
                if (!ReplaceCut(kPrefixCases[prefixCase].in, cut, kPrefixCases[prefixCase].swaps, 2, kPrefixCases[prefixCase].expected)) {
                    printf("        %s cut at %u\n", kPrefixCases[prefixCase].in, (unsigned)cut);
                    allCuts = FALSE;
                }
        Check("replace: swaps sharing a start give the same result wherever the cut", allCuts);
    }
    Check("replace: nothing to swap", ReplaceCut("{\"x\":1}", 3, swaps, 2, "{\"x\":1}"));
    Check("replace: the start of a swap at the very end stays", ReplaceCut("ab\"sessionId\":\"a", 5, swaps, 1, "ab\"sessionId\":\"a"));

    ZeroMemory(&e, sizeof e);
    e.op = PENDING_TITLE;
    StringCchCopyW(e.key, ARRAYSIZE(e.key), L"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d");
    StringCchCopyW(e.value, ARRAYSIZE(e.value), L"Weekly\treview\n");
    Check("pending: written", Core_PendingFormat(&e, text, ARRAYSIZE(text)) &&
                             wcscmp(text, L"title\t0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d\tWeekly review ") == 0);
    Check("pending: read back", Core_PendingParse(text, &back) && back.op == PENDING_TITLE &&
                               wcscmp(back.key, e.key) == 0 && wcscmp(back.value, L"Weekly review ") == 0);
    Check("pending: a star", Core_PendingParse(L"star\tk\t1", &back) && back.op == PENDING_STAR && back.value[0] == L'1');
    Check("pending: a removal", Core_PendingParse(L"remove\tk\t", &back) && back.op == PENDING_REMOVE && back.value[0] == 0);
    Check("pending: an unknown change or a missing field is skipped",
          !Core_PendingParse(L"rename\tk\tx", &back) && !Core_PendingParse(L"title\tk", &back) && !Core_PendingParse(L"title\t\tx", &back));
    StringCchCopyW(e.key, ARRAYSIZE(e.key), L"a\tb");
    Check("pending: a key with a tab is refused", !Core_PendingFormat(&e, text, ARRAYSIZE(text)));
    StringCchCopyW(e.key, ARRAYSIZE(e.key), L"k");
    e.op = PENDING_STAR;
    StringCchCopyW(e.value, ARRAYSIZE(e.value), L"1");
    Check("pending: a star written", Core_PendingFormat(&e, text, ARRAYSIZE(text)) && wcscmp(text, L"star\tk\t1") == 0);
    e.op = PENDING_REMOVE;
    e.value[0] = 0;
    Check("pending: a removal written", Core_PendingFormat(&e, text, ARRAYSIZE(text)) && wcscmp(text, L"remove\tk\t") == 0);
    e.op = (PendingOp)7;
    Check("pending: an unknown change is not written", !Core_PendingFormat(&e, text, ARRAYSIZE(text)));
    {
        PendingEdit queued, added;
        ZeroMemory(&queued, sizeof queued);
        ZeroMemory(&added, sizeof added);
        StringCchCopyW(queued.key, ARRAYSIZE(queued.key), L"Session");
        StringCchCopyW(added.key, ARRAYSIZE(added.key), L"SESSION");
        queued.op = PENDING_TITLE;
        added.op = PENDING_TITLE;
        Check("pending: a newer title replaces the older one", Core_PendingReplaces(&queued, &added));
        added.op = PENDING_STAR;
        Check("pending: a star leaves a title queued", !Core_PendingReplaces(&queued, &added));
        added.op = PENDING_REMOVE;
        Check("pending: a removal replaces every change", Core_PendingReplaces(&queued, &added));
        queued.op = PENDING_REMOVE;
        added.op = PENDING_STAR;
        Check("pending: any change cancels a queued removal", Core_PendingReplaces(&queued, &added));
        StringCchCopyW(added.key, ARRAYSIZE(added.key), L"Other");
        Check("pending: another session's change replaces nothing", !Core_PendingReplaces(&queued, &added));
    }
}

static void TestDrawingMath(void)
{
    int pending, frames, units, moved, movedAfterSixFrames = 0;

    Check("scroll: nothing left, nothing to do", Core_ScrollStep(0, 16) == 0);
    Check("scroll: the first frame covers a good part at once", Core_ScrollStep(90, 16) >= 30 && Core_ScrollStep(-90, 16) <= -30);
    Check("scroll: a late frame covers more, so the pace holds", Core_ScrollStep(90, 48) > Core_ScrollStep(90, 16));
    Check("scroll: never past the end", Core_ScrollStep(90, 1000) == 90 && Core_ScrollStep(-90, 1000) == -90);
    Check("scroll: at least a pixel, so it ends", Core_ScrollStep(1, 1) == 1 && Core_ScrollStep(-1, 1) == -1);
    /* A notch of three 30 px lines at 16 ms a frame: most of it within 100
     * ms, all of it within 250, the whole way exactly. */
    for (pending = 90, moved = 0, frames = 0; (units = Core_ScrollStep(pending, 16)) != 0 && frames < 100; frames++) {
        pending -= units;
        moved += units;
        if (frames == 5) movedAfterSixFrames = moved;
    }
    Check("scroll: most of a notch within 100 ms", movedAfterSixFrames >= 80 || (frames <= 5 && moved == 90));
    Check("scroll: all of it within 250 ms", frames * 16 <= 250);
    Check("scroll: the whole way exactly", moved == 90);
    Check("scroll: more notches start faster", Core_ScrollStep(270, 16) > Core_ScrollStep(90, 16));
    Check("breath: full at both ends, dark in the middle", Core_Breath(0, 2800) == 255 && Core_Breath(1400, 2800) == 0 && Core_Breath(2800, 2800) == 255);
    Check("breath: it goes down, then up, the same way", abs(Core_Breath(700, 2800) - 128) <= 1 && abs(Core_Breath(2100, 2800) - 128) <= 1 && Core_Breath(300, 2800) > Core_Breath(600, 2800));
    Check("breath: every one is alike", Core_Breath(2800 * 3 + 500, 2800) == Core_Breath(500, 2800));

    Check("hash: FNV-1a start", CORE_HASH_START == 0xCBF29CE484222325ULL);
    Check("hash: FNV-1a of \"a\"", Core_HashBytes(CORE_HASH_START, "a", 1) == 0xAF63DC4C8601EC8CULL);
    Check("hash: FNV-1a of \"foobar\"", Core_HashBytes(CORE_HASH_START, "foobar", 6) == 0x85944171F73967E8ULL);
    Check("hash: goes on piece by piece", Core_HashBytes(Core_HashBytes(CORE_HASH_START, "foo", 3), "bar", 3) ==
                                          Core_HashBytes(CORE_HASH_START, "foobar", 6));
    {
        RECT work = { 0, 0, 1920, 1040 }, owner = { 100, 100, 900, 700 }, edge = { 1500, 800, 1900, 1000 }, got;
        Core_CenterRect(&owner, 400, 200, &work, &got);
        Check("center: on its owner", got.left == 300 && got.top == 300 && got.right == 700 && got.bottom == 500);
        Core_CenterRect(&edge, 600, 400, &work, &got);
        Check("center: kept inside the work area", got.right == 1920 && got.bottom == 1040 && got.left == 1320 && got.top == 640);
        Core_CenterRect(&owner, 2000, 1200, &work, &got);
        Check("center: bigger than the work area, its top left corner inside", got.left == 0 && got.top == 0);
        Core_CenterRect(&work, 400, 200, &work, &got);
        Check("center: on the work area itself (owner hidden)", got.left == 760 && got.top == 420);
    }
}

/* What `line` of a transcript says: `expected` ("": nothing). */
static void CheckSaid(const char *name, const char *line, const char *expected, BOOL fromUser)
{
    char out[2048];
    CoreMessage message;
    size_t length = strlen(line), said = Core_MessageText(line, length, out, length + 2, &message);
    const BOOL ok = said == strlen(expected) && memcmp(out, expected, said) == 0 && (!said || message.fromUser == fromUser);
    Check(name, ok);
    if (!ok) printf("        said \"%.*s\", expected \"%s\"\n", (int)said, out, expected);
}

/* Where `typed` is in `text`, at `expected` ("-": nowhere), each place's length after it. */
static void CheckFound(const char *name, const char *text, const WCHAR *typed, const char *expected)
{
    char found[256] = "";
    CoreWords words;
    size_t length = strlen(text), at = 0, n = 0;
    if (Core_MakeWords(typed, &words))
        while ((at = Core_FindWords(text, length, at, &words, &n)) < length) {
            StringCchPrintfA(found + strlen(found), ARRAYSIZE(found) - strlen(found), "%s%u:%u", found[0] ? " " : "", (unsigned)at, (unsigned)n);
            at += n;
        }
    Check(name, strcmp(found[0] ? found : "-", expected) == 0);
    if (strcmp(found[0] ? found : "-", expected) != 0) printf("        found %s, expected %s\n", found, expected);
}

/* The piece shown around `typed` in `message`, the words between [ ], with "..." where it is cut. */
static void CheckExcerpt(const char *name, const char *message, const WCHAR *typed, const WCHAR *expected)
{
    WCHAR shown[1400];
    CoreExcerpt excerpt;
    CoreWords words;
    size_t length = strlen(message), n = 0, at = Core_MakeWords(typed, &words) ? Core_FindWords(message, length, 0, &words, &n) : length;
    if (at == length) {
        Check(name, FALSE);
        return;
    }
    Core_Excerpt(message, length, at, n, &excerpt);
    StringCchPrintfW(shown, ARRAYSIZE(shown), L"%s%.*s[%.*s]%s%s", excerpt.cutBefore ? L"..." : L"", excerpt.words, excerpt.text, excerpt.wordsLength,
                     excerpt.text + excerpt.words, excerpt.text + excerpt.words + excerpt.wordsLength, excerpt.cutAfter ? L"..." : L"");
    CheckStr(name, expected, shown);
}

static void TestConversationText(void)
{
    static char longText[3000];
    CoreMessage message;
    CoreWords words;
    CoreExcerpt excerpt;
    char out[256];
    size_t i, n = 0;
    CheckSaid("said: the user's message", "{\"parentUuid\":null,\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"Fix the invoice\"},\"uuid\":\"u\"}", "Fix the invoice", TRUE);
    CheckSaid("said: Claude's answer, its type after it", "{\"message\":{\"model\":\"m\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"It is done.\"}]},\"type\":\"assistant\"}", "It is done.", FALSE);
    CheckSaid("said: several parts of one message", "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"one\"},{\"type\":\"image\",\"source\":{\"data\":\"AAAA\"}},{\"type\":\"text\",\"text\":\"two\"}]}}", "one two", TRUE);
    CheckSaid("said: a message sent while Claude works", "{\"type\":\"attachment\",\"attachment\":{\"type\":\"queued_command\",\"prompt\":\"wait\",\"commandMode\":\"prompt\"}}", "wait", TRUE);
    CheckSaid("said: one with a picture", "{\"type\":\"attachment\",\"attachment\":{\"type\":\"queued_command\",\"commandMode\":\"prompt\",\"prompt\":[{\"type\":\"text\",\"text\":\"see\"}]}}", "see", TRUE);
    CheckSaid("said: not Claude Code's own notice", "{\"type\":\"attachment\",\"attachment\":{\"type\":\"queued_command\",\"prompt\":\"x\",\"commandMode\":\"task-notification\"}}", "", TRUE);
    CheckSaid("said: not another one's message", "{\"type\":\"attachment\",\"attachment\":{\"prompt\":\"x\",\"commandMode\":\"prompt\",\"isMeta\":true}}", "", TRUE);
    CheckSaid("said: not a tool's result", "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"tool_use_id\":\"t\",\"type\":\"tool_result\",\"content\":\"Fix\"}]}}", "", TRUE);
    CheckSaid("said: nor one written the other way", "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"content\":[{\"type\":\"text\",\"text\":\"Fix\"}]}]}}", "", TRUE);
    CheckSaid("said: not a tool's call nor a thought", "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"thinking\",\"thinking\":\"hm\"},{\"type\":\"tool_use\",\"input\":{\"text\":\"no\"}},{\"type\":\"text\",\"text\":\"yes\"}]}}", "yes", FALSE);
    CheckSaid("said: not what Claude Code adds by itself", "{\"type\":\"user\",\"isMeta\":true,\"message\":{\"content\":\"x\"}}", "", TRUE);
    CheckSaid("said: nor its summary of what came before", "{\"type\":\"user\",\"message\":{\"content\":\"x\"},\"isVisibleInTranscriptOnly\":true,\"isCompactSummary\":true}", "", TRUE);
    CheckSaid("said: nor an error", "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"API Error\"}]},\"isApiErrorMessage\":true}", "", FALSE);
    CheckSaid("said: a flag that is off changes nothing", "{\"isSidechain\":false,\"type\":\"user\",\"message\":{\"content\":\"x\"},\"isMeta\":false}", "x", TRUE);
    CheckSaid("said: not another record", "{\"type\":\"summary\",\"message\":{\"content\":\"x\"}}", "", TRUE);
    CheckSaid("said: notes between tags are not the user's", "{\"type\":\"user\",\"message\":{\"content\":\"<task-notification>done</task-notification>\"}}", "", TRUE);
    CheckSaid("said: nor commands", "{\"type\":\"user\",\"message\":{\"content\":\"\\n<command-name>/clear</command-name>\"}}", "", TRUE);
    CheckSaid("said: nor an interruption", "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"[Request interrupted by user for tool use]\"}]}}", "", TRUE);
    CheckSaid("said: HTML is", "{\"type\":\"user\",\"message\":{\"content\":\"<div>why?</div>\"}}", "<div>why?</div>", TRUE);
    CheckSaid("said: in Claude's answer, any tag is", "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"<my-tag>\"}]}}", "<my-tag>", FALSE);
    CheckSaid("said: a reminder goes, the words stay", "{\"type\":\"user\",\"message\":{\"content\":\"<system-reminder>\\nx\\n</system-reminder>\\nhello <system-reminder>y</system-reminder>there\"}}", "hello there", TRUE);
    CheckSaid("said: pasted words without their tags", "{\"type\":\"user\",\"message\":{\"content\":\"<pasted_content id=\\\"1\\\">abc</pasted_content> why\"}}", "abc why", TRUE);
    CheckSaid("said: on one line, without what lays it out", "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"## The **plan**\\n\\n| a | b |\\n|---|---|\\n- run `npm test`\\n---\\n\\tend  \"}]}}", "The plan | a | b | - run npm test end", FALSE);
    CheckSaid("said: a # or a * that means something stays", "{\"type\":\"user\",\"message\":{\"content\":\"#include C# a * b #1\"}}", "#include C# a * b #1", TRUE);
    CheckSaid("said: escapes, and French's no-break spaces", "{\"type\":\"user\",\"message\":{\"content\":\"C:\\\\a \\\"b\\\" \\u00e9t\\u00e9 3\\u202f000 \xC2\xAB\xC2\xA0oui\xC2\xA0\xC2\xBB\"}}", "C:\\a \"b\" \xC3\xA9t\xC3\xA9 3 000 \xC2\xAB oui \xC2\xBB", TRUE);
    CheckSaid("said: a string that looks like a member is not one", "{\"type\":\"user\",\"message\":{\"content\":\"\\\"content\\\":[{\\\"tool_use_id\\\"\"}}", "\"content\":[{\"tool_use_id\"", TRUE);
    CheckSaid("said: nothing in a cut line", "{\"type\":\"user\",\"message\":{\"content\":\"Fix the", "", TRUE);
    CheckSaid("said: nothing in an empty one", "", "", TRUE);
    Check("said: when", Core_MessageText("{\"type\":\"user\",\"timestamp\":\"1970-01-01T00:00:02.500Z\",\"message\":{\"content\":\"x\"}}", 82, out, sizeof out, &message) == 1 && message.time == 2000);
    {
        static const char line[] = "{\"type\":\"user\",\"uuid\":\"0cc19ef1-a672-4Fab-800b-0e8d0c72f42c\",\"message\":{\"content\":\"x\"}}";
        static const char odd[] = "{\"type\":\"user\",\"uuid\":\"0cc19ef1-a672-4fab-800b-0e8d0c72f42z\",\"message\":{\"content\":\"x\"}}";
        static const GUID expected = { 0x0cc19ef1, 0xa672, 0x4fab, { 0x80, 0x0b, 0x0e, 0x8d, 0x0c, 0x72, 0xf4, 0x2c } }, none = { 0 };
        Check("said: which message", Core_MessageText(line, sizeof line - 1, out, sizeof out, &message) == 1 && memcmp(&message.id, &expected, sizeof expected) == 0);
        Check("said: an id that is none", Core_MessageText(odd, sizeof odd - 1, out, sizeof out, &message) == 1 && memcmp(&message.id, &none, sizeof none) == 0);
    }

    CheckFound("words: in capitals or not", "Invoice, INVOICE and invoices", L"invoice", "0:7 9:7 21:7");
    CheckFound("words: accents too", "\xC3\x89t\xC3\xA9 et \xC3\xA9T\xC3\x89", L"\x00C9t\x00E9", "0:5 9:5");
    CheckFound("words: an accent is another letter", "ete", L"\x00E9t\x00E9", "-");
    CheckFound("words: typed on several spaces", "the invoice total", L"  invoice \t total ", "4:13");
    CheckFound("words: a French number", "about 3 000 files", L"3\x202F" L"000", "6:5");
    CheckFound("words: without their marks", "the plan", L"**plan**", "4:4");
    CheckFound("words: Cyrillic in capitals", "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", L"\x043F\x0440\x0438\x0432\x0435\x0442", "0:12");
    CheckFound("words: Chinese", "\xE5\x8F\x91\xE7\xA5\xA8\xE5\x92\x8C\xE5\x8F\x91\xE7\xA5\xA8", L"\x53D1\x7968", "0:6 9:6");
    CheckFound("words: a symbol of two units", "a \xF0\x9F\x98\x80 b", L"\xD83D\xDE00", "2:4");
    CheckFound("words: one after the other, never one over the other", "aaaa", L"aa", "0:2 2:2");
    CheckFound("words: a path", "in C:\\Users\\Me", L"c:\\users", "3:8");
    CheckFound("words: longer than the text", "ab", L"abc", "-");
    Check("words: nothing typed", !Core_MakeWords(L"", &words) && !Core_MakeWords(L"  \t ", &words) && !Core_MakeWords(L"**", &words));
    for (i = 0; i < sizeof out - 1; i++) out[i] = 'x';
    {
        WCHAR typed[200];
        for (i = 0; i < ARRAYSIZE(typed) - 1; i++) typed[i] = 0x4E00;
        typed[i] = 0;
        Check("words: more than can be looked for: their beginning", Core_MakeWords(typed, &words) && words.count == CORE_WORDS_MAX);
    }

    CheckExcerpt("excerpt: a short message, whole", "so the invoice shows it", L"INVOICE", L"so the [invoice] shows it");
    CheckExcerpt("excerpt: from the start of the sentence", "First one. Then the invoice. And more", L"invoice", L"Then the [invoice]. And more");
    CheckExcerpt("excerpt: a point inside a name ends nothing", "see app.exe then", L"then", L"see app.exe [then]");
    CheckExcerpt("excerpt: a Chinese sentence", "\xE5\xA5\xBD\xE3\x80\x82\xE5\x8F\x91\xE7\xA5\xA8", L"\x53D1\x7968", L"[\x53D1\x7968]");
    for (i = 0; i + 5 <= sizeof longText - 1; i += 5) CopyMemory(longText + i, "word ", 5);
    CopyMemory(longText + 1500, "invoice ", 8);
    Check("excerpt: of a long message, a piece cut at whole words",
          Core_MakeWords(L"invoice", &words) && (i = Core_FindWords(longText, sizeof longText - 1, 0, &words, &n)) == 1500 &&
          (Core_Excerpt(longText, sizeof longText - 1, i, n, &excerpt), excerpt.cutBefore && excerpt.cutAfter && wcsncmp(excerpt.text, L"word word", 9) == 0 &&
           excerpt.words > 60 && excerpt.words <= 120 && excerpt.wordsLength == 7 && wcsncmp(excerpt.text + excerpt.words, L"invoice ", 8) == 0 &&
           wcslen(excerpt.text) < (size_t)excerpt.words + 7 + 301));
    for (i = 0; i + 4 <= sizeof longText - 1; i += 4) CopyMemory(longText + i, "\xF0\x9F\x98\x80", 4);
    CopyMemory(longText + 1500, "!abc", 4);
    Check("excerpt: of two-unit symbols, nothing cut in half nor too long",
          Core_MakeWords(L"abc", &words) && (i = Core_FindWords(longText, sizeof longText / 4 * 4, 0, &words, &n)) == 1501 &&
          (Core_Excerpt(longText, sizeof longText / 4 * 4, i, n, &excerpt), excerpt.text[0] == 0xD83D && IS_LOW_SURROGATE(excerpt.text[wcslen(excerpt.text) - 1]) &&
           wcslen(excerpt.text) == 119 * 2 + 1 + 3 + 300 * 2));
}

int wmain(void)
{
    TestConversationText();
    TestSessionEntries();
    TestSessionEdits();
    TestDrawingMath();
    TestLaunchArgs();
    TestSanitizeUrl();
    TestLinkSessions();
    TestNames();
    TestLogParsing();
    TestQuitParsing();
    TestRouting();
    TestShortcuts();
    TestMisc();
    TestPathsAndTimes();
    TestProfileFilePaths();
    TestMovedProfilePaths();
    TestShortTempNames();
    TestJsonAndVersions();
    printf("Core tests: %d checks, %d failure(s).\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
