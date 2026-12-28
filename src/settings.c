/*
 * The settings a profile can take from another one: those tied to no
 * account. From claude_desktop_config.json, the MCP servers, hardware
 * acceleration and the notification-area icon (preferences.menuBarEnabled);
 * from config.json, the language and the theme. Never the sign-in, nor
 * anything else of an account.
 *
 * A new profile starts with them. A profile that has settings takes the ones
 * the other one has set; its own MCP servers stay, also when the other one
 * has a server of the same name.
 *
 * Claude keeps its settings in memory and writes them back: while the profile
 * runs, the copy waits (the other profile's folder, under this one's registry
 * key). It is made once the profile has closed: by its watcher (main.c),
 * before it opens through us (Launcher_Open), or when the manager finds it
 * closed.
 */
#include "app.h"

#define SETTINGS_MAX          (1024 * 1024)
#define SETTINGS_COPY_SLACK   256   /* what a copy adds to the members it takes: names, braces, commas, a line end */
#define SETTINGS_LOCK         L"Local\\ClaudeDesktopProfilesManager.Settings"
#define SETTINGS_LOCK_WAIT_MS 5000
#define VALUE_WAITING         L"SettingsFrom"   /* under the profile's key: the folder of the one whose settings it takes once closed */

typedef struct Setting {
    const char *inside;    /* the object that holds it; NULL: the file's own */
    const char *key;
    BOOL        add;       /* an object: the members the profile does not have are added to its own */
} Setting;

static const Setting kDesktopSettings[] = {
    { NULL, "mcpServers", TRUE }, { NULL, "isHardwareAccelerationDisabled", FALSE }, { "preferences", "menuBarEnabled", FALSE }
};
static const Setting kAppSettings[] = { { NULL, "locale", FALSE }, { NULL, "userThemeMode", FALSE } };

/* A JSON object while it is edited: two buffers of the same size, the text in the first. */
typedef struct Draft {
    char  *text, *next;
    size_t length, capacity;
} Draft;

static BOOL OpenDraft(Draft *draft, const char *text, size_t length, size_t capacity)
{
    draft->capacity = capacity;
    draft->length = length;
    draft->text = (char *)HeapAlloc(GetProcessHeap(), 0, capacity + 1);
    draft->next = (char *)HeapAlloc(GetProcessHeap(), 0, capacity + 1);
    if (!draft->text || !draft->next || length > capacity) return FALSE;
    memcpy(draft->text, text, length);
    draft->text[length] = 0;
    return TRUE;
}

static void CloseDraft(Draft *draft)
{
    if (draft->text) HeapFree(GetProcessHeap(), 0, draft->text);
    if (draft->next) HeapFree(GetProcessHeap(), 0, draft->next);
}

/* The `length` bytes an edit wrote in the second buffer become the text. */
static void Turn(Draft *draft, size_t length)
{
    char *text = draft->next;
    draft->next = draft->text;
    draft->text = text;
    draft->text[length] = 0;
    draft->length = length;
}

/* Member `key` set to the JSON value `raw` (zero-terminated). */
static BOOL SetMember(Draft *draft, const char *key, const char *raw)
{
    size_t length;
    if (!Core_JsonSetMember(draft->text, draft->length, key, raw, draft->next, draft->capacity, &length)) return FALSE;
    Turn(draft, length);
    return TRUE;
}

/* The members of the object `from` that the draft does not have, added. */
static BOOL AddMembers(Draft *draft, const char *from, size_t fromLength)
{
    size_t length;
    if (!Core_JsonAddMembers(draft->text, draft->length, from, fromLength, draft->next, draft->capacity, &length)) return FALSE;
    Turn(draft, length);
    return TRUE;
}

/* The object that member `key` of `json` is, "{}" when there is none. */
static void ObjectIn(const char *json, size_t length, const char *key, const char **object, size_t *objectLength)
{
    if (Core_JsonMember(json, length, key, object, objectLength) && **object == '{') return;
    *object = "{}";
    *objectLength = 2;
}

/* `setting` as `source` has it, in `draft`; nothing when `source` has none. */
static BOOL TakeSetting(Draft *draft, const char *source, size_t sourceLength, const Setting *setting)
{
    const char *holder = source, *value, *own;
    size_t holderLength = sourceLength, valueLength, ownLength;
    Draft part;
    BOOL taken;
    if (setting->inside) ObjectIn(source, sourceLength, setting->inside, &holder, &holderLength);
    if (!Core_JsonMember(holder, holderLength, setting->key, &value, &valueLength) || (setting->add && *value != '{')) return TRUE;
    ZeroMemory(&part, sizeof part);
    if (setting->add) {
        ObjectIn(draft->text, draft->length, setting->key, &own, &ownLength);
        taken = OpenDraft(&part, own, ownLength, draft->capacity) && AddMembers(&part, value, valueLength) && SetMember(draft, setting->key, part.text);
    } else if (setting->inside) {
        Draft member;
        ObjectIn(draft->text, draft->length, setting->inside, &own, &ownLength);
        ZeroMemory(&member, sizeof member);
        taken = OpenDraft(&member, value, valueLength, valueLength) && OpenDraft(&part, own, ownLength, draft->capacity) &&
                SetMember(&part, setting->key, member.text) && SetMember(draft, setting->inside, part.text);
        CloseDraft(&member);
    } else {
        taken = OpenDraft(&part, value, valueLength, valueLength) && SetMember(draft, setting->key, part.text);
    }
    CloseDraft(&part);
    return taken;
}

/* A settings file whole; "{}" for one that is missing or empty. NULL when it
 * cannot be read (logged). Free it with HeapFree. */
static char *ReadSettings(const Profile *profile, const WCHAR *name, WCHAR *path, size_t cch, DWORD *length)
{
    WIN32_FILE_ATTRIBUTE_DATA file;
    char *json;
    *length = 0;
    if (!profile->storageDir[0] || FAILED(StringCchPrintfW(path, cch, L"%s\\%s", profile->storageDir, name))) {
        Util_Log(L"settings not copied: no path to %s in %s", name, profile->folder);
        return NULL;
    }
    if ((json = Util_ReadFile(path, SETTINGS_MAX, FALSE, length)) != NULL) return json;
    if (Util_QueryPath(path, NULL) != PATH_MISSING &&
        (!GetFileAttributesExW(path, GetFileExInfoStandard, &file) || file.nFileSizeHigh || file.nFileSizeLow)) {
        Util_Log(L"settings not copied: %s cannot be read whole", path);
        return NULL;
    }
    if ((json = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof "{}\n")) == NULL) return NULL;
    memcpy(json, "{}\n", sizeof "{}\n");
    *length = sizeof "{}\n" - 1;
    return json;
}

/* The settings `settings` of one of the files, written only when that
 * changes something. FALSE when they could not be copied (logged). */
static BOOL CopyFileSettings(const Profile *from, const Profile *to, const WCHAR *name, const Setting *settings, int count)
{
    WCHAR sourcePath[MAX_PATH], path[MAX_PATH];
    DWORD sourceLength = 0, ownLength = 0;
    char *source = ReadSettings(from, name, sourcePath, ARRAYSIZE(sourcePath), &sourceLength), *own = NULL;
    Draft draft;
    BOOL copied;
    int i;
    ZeroMemory(&draft, sizeof draft);
    copied = source && (own = ReadSettings(to, name, path, ARRAYSIZE(path), &ownLength)) != NULL &&
             OpenDraft(&draft, own, ownLength, (size_t)sourceLength + ownLength + SETTINGS_COPY_SLACK);
    for (i = 0; copied && i < count; i++)
        if (!(copied = TakeSetting(&draft, source, sourceLength, &settings[i]))) Util_Log(L"settings not copied: %s is no JSON object", path);
    if (copied && (draft.length != ownLength || memcmp(draft.text, own, ownLength) != 0)) copied = Util_SaveFile(path, draft.text, draft.length, to, FALSE);
    CloseDraft(&draft);
    if (source) HeapFree(GetProcessHeap(), 0, source);
    if (own) HeapFree(GetProcessHeap(), 0, own);
    return copied;
}

static BOOL CopyNow(const Profile *from, const Profile *to)
{
    BOOL desktop = CopyFileSettings(from, to, CLAUDE_DESKTOP_SETTINGS, kDesktopSettings, ARRAYSIZE(kDesktopSettings));
    BOOL app = CopyFileSettings(from, to, CLAUDE_APP_SETTINGS, kAppSettings, ARRAYSIZE(kAppSettings));
    Util_Log(L"settings of %s for %s: %s", from->folder, to->folder, desktop && app ? L"copied" : L"FAILED");
    return desktop && app;
}

static BOOL ProfileKey(const Profile *profile, WCHAR *out, size_t cch)
{
    return SUCCEEDED(StringCchPrintfW(out, cch, REG_PROFILES L"\\%s", profile->folder));
}

/* `to` takes the settings of `from`: now, or once it closes when it runs. */
SettingsCopy Settings_Copy(const Profile *from, const Profile *to)
{
    WCHAR key[MAX_PATH];
    HANDLE lock;
    BOOL copied;
    if (!ProfileKey(to, key, ARRAYSIZE(key))) return SETTINGS_FAILED;
    if (Claude_IsRunning(to)) {
        if (!Util_RegSetString(HKEY_CURRENT_USER, key, VALUE_WAITING, from->folder)) return SETTINGS_FAILED;
        Util_Log(L"%s takes the settings of %s once it closes", to->folder, from->folder);
        return SETTINGS_WAIT;
    }
    if ((lock = Util_Lock(SETTINGS_LOCK, SETTINGS_LOCK_WAIT_MS)) == NULL) return SETTINGS_FAILED;
    copied = CopyNow(from, to);
    Util_RegDeleteValue(HKEY_CURRENT_USER, key, VALUE_WAITING);   /* an older copy that waited */
    Util_Unlock(lock);
    return copied ? SETTINGS_COPIED : SETTINGS_FAILED;
}

/* The settings `to` waits for, taken now that it is closed. A copy that
 * fails then is dropped (logged), not tried at every look; one that a Claude
 * just started overtakes waits on. */
void Settings_ApplyWaiting(const Profile *to)
{
    WCHAR key[MAX_PATH], folder[FOLDER_CCH];
    ProfileList list;
    HANDLE lock;
    int from;
    if (!ProfileKey(to, key, ARRAYSIZE(key)) || !Util_RegGetString(HKEY_CURRENT_USER, key, VALUE_WAITING, folder, ARRAYSIZE(folder)) ||
        Claude_IsRunning(to) || (lock = Util_Lock(SETTINGS_LOCK, SETTINGS_LOCK_WAIT_MS)) == NULL)
        return;
    /* Another process may have taken them meanwhile. */
    if (Util_RegGetString(HKEY_CURRENT_USER, key, VALUE_WAITING, folder, ARRAYSIZE(folder))) {
        Profiles_Load(&list, NULL);
        if ((from = Profiles_Find(&list, folder)) < 0) Util_Log(L"settings of %s for %s: that profile is gone", folder, to->folder);
        if (from < 0 || CopyNow(&list.items[from], to) || !Claude_IsRunning(to)) Util_RegDeleteValue(HKEY_CURRENT_USER, key, VALUE_WAITING);
    }
    Util_Unlock(lock);
}
