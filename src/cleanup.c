/*
 * The clean-up window: every Claude Code conversation of this PC in a table,
 * the largest first, with those of a profile's other accounts and those no
 * profile lists. The ticked ones go to the Recycle Bin in one operation, with
 * their entries and all their files (SessionEdit_Delete). One a Claude Code
 * runs now has no check box.
 *
 * They are read and measured on a thread of their own (SessionStore_LoadAll,
 * SessionEdit_Measure), when the window opens and after each deletion.
 */
#include "app.h"
#include "resource.h"
#include <commctrl.h>
#include <windowsx.h>

#define WM_APP_READ (WM_APP + 1)   /* the thread has ended: what it found is there */
#define WM_APP_FIT  (WM_APP + 2)   /* the dialog has its size: its columns take theirs */

enum { COLUMN_TITLE, COLUMN_FOLDER, COLUMN_PROFILES, COLUMN_WHEN, COLUMN_SIZE, COLUMN_COUNT };

/* `share`: percents of the width that the columns as wide as their texts (0) leave. */
static const struct { const WCHAR *title; int share, format; } kColumns[COLUMN_COUNT] = {
    { L"Conversation", 48, LVCFMT_LEFT }, { L"Folder", 24, LVCFMT_LEFT }, { L"Profile", 28, LVCFMT_LEFT },
    { L"Last used", 0, LVCFMT_LEFT }, { L"Size", 0, LVCFMT_RIGHT }
};

#define TEXT_ROOM_DIPS 18                       /* around a text in its column */
#define SAMPLE_BYTES   (1000ULL * 1024 * 1024 - 60000)   /* "999.9 MB" */

typedef struct Conversation {          /* what the table shows of a row of the set, besides its title */
    WCHAR     folder[MAX_PATH], profiles[512], when[112], size[32];
    ULONGLONG bytes;
} Conversation;

typedef struct Conversations {
    SessionSet    set;
    Conversation *item;                /* by row of the set */
    ULONGLONG     bytes;               /* of all of them */
} Conversations;

typedef struct Cleanup {
    HWND           dialog, table;      /* the table itself: the view it scrolls in has its id */
    ProfileList    profiles;
    HANDLE         thread, cancel;     /* the read under way */
    Conversations *found;              /* what it found (NULL: nothing could be read), the thread's until it has ended */
    Conversations *shown;
    int            sortColumn;
    BOOL           descending;
    BOOL           filling;            /* the rows' own changes are not the user's */
    int            ticked;
    ULONGLONG      tickedBytes;
    BOOL           deleted;
} Cleanup;

/* --------------------------------------------------------------- reading */

static void Free(Conversations *conversations)
{
    if (!conversations) return;
    SessionStore_Free(&conversations->set);
    if (conversations->item) HeapFree(GetProcessHeap(), 0, conversations->item);
    HeapFree(GetProcessHeap(), 0, conversations);
}

static BOOL InUse(const SessionRow *row)
{
    return row->live || row->liveOutside;
}

/* The profiles that list a session: "Personal \x00B7 in use, Work \x00B7 archived". */
static void ProfilesOf(const SessionSet *set, const SessionRow *row, WCHAR *out, size_t cch)
{
    int p;
    out[0] = 0;
    for (p = 0; p < set->profiles.count; p++) {
        const SessionEntry *entry = row->entry[p] >= 0 ? &set->entries[row->entry[p]] : NULL;
        const BOOL runs = (row->live & (1u << p)) != 0;
        if (!entry && !runs) continue;
        if (out[0]) StringCchCatW(out, cch, TR(L", "));
        StringCchCatW(out, cch, set->profiles.items[p].name);
        if (runs) StringCchCatW(out, cch, TR(L" \x00B7 in use"));
        else if (entry->otherAccount) StringCchCatW(out, cch, TR(L" \x00B7 another account"));
        else if (entry->archived) StringCchCatW(out, cch, TR(L" \x00B7 archived"));
    }
    if (!out[0]) StringCchCopyW(out, cch, TR(L"In no profile"));
    if (row->liveOutside) StringCchCatW(out, cch, TR(L" \x00B7 in use"));
}

static void Describe(Conversations *conversations, int r, ULONGLONG bytes)
{
    const SessionSet *set = &conversations->set;
    const SessionRow *row = &set->rows[r];
    Conversation *item = &conversations->item[r];
    WCHAR date[64], time[32];
    item->bytes = bytes;
    conversations->bytes += bytes;
    SessionStore_GroupName(set, row->group, item->folder, ARRAYSIZE(item->folder));
    ProfilesOf(set, row, item->profiles, ARRAYSIZE(item->profiles));
    if (Localize_When(row->lastActivity, date, ARRAYSIZE(date), time, ARRAYSIZE(time)))
        StringCchPrintfW(item->when, ARRAYSIZE(item->when), L"%s %s", date, time);
    Localize_Size(bytes, item->size, ARRAYSIZE(item->size));
}

/* Every conversation, described and measured; NULL when it was cancelled or
 * memory ran out. */
static Conversations *Read(const ProfileList *profiles, HANDLE cancel)
{
    Conversations *read = (Conversations *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *read);
    ULONGLONG *bytes = NULL;
    int r;
    BOOL whole = read && SessionStore_LoadAll(&read->set, profiles, cancel);
    if (whole) {
        const size_t rows = (size_t)max(read->set.rowCount, 1);
        read->item = (Conversation *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rows * sizeof *read->item);
        bytes = (ULONGLONG *)HeapAlloc(GetProcessHeap(), 0, rows * sizeof *bytes);
        whole = read->item && bytes && SessionEdit_Measure(&read->set, bytes, cancel);
        for (r = 0; whole && r < read->set.rowCount; r++) Describe(read, r, bytes[r]);
    }
    if (bytes) HeapFree(GetProcessHeap(), 0, bytes);
    if (whole) return read;
    Free(read);
    return NULL;
}

static DWORD WINAPI ReadProc(void *param)
{
    Cleanup *state = (Cleanup *)param;
    ULONGLONG start = GetTickCount64();
    state->found = Read(&state->profiles, state->cancel);
    if (state->found) Util_Log(L"clean-up: %d conversation(s) measured in %llu ms", state->found->set.rowCount, GetTickCount64() - start);
    PostMessageW(state->dialog, WM_APP_READ, 0, 0);
    return 0;
}

/* ----------------------------------------------------------------- table */

static const WCHAR *TitleOf(const Conversations *shown, int r)
{
    const WCHAR *title = SessionStore_RowTitle(&shown->set, &shown->set.rows[r]);
    return title[0] ? title : TR(L"Untitled session");
}

static const WCHAR *TextOf(const Conversations *shown, int r, int column)
{
    const Conversation *item = &shown->item[r];
    switch (column) {
    case COLUMN_TITLE:    return TitleOf(shown, r);
    case COLUMN_FOLDER:   return item->folder;
    case COLUMN_PROFILES: return item->profiles;
    case COLUMN_WHEN:     return item->when;
    default:              return item->size;
    }
}

static int CALLBACK CompareConversations(LPARAM a, LPARAM b, LPARAM param)
{
    const Cleanup *state = (const Cleanup *)param;
    const Conversations *shown = state->shown;
    const int x = (int)a, y = (int)b;
    ULONGLONG first = shown->item[x].bytes, second = shown->item[y].bytes;
    int order = 0;
    if (state->sortColumn == COLUMN_WHEN) {
        first = shown->set.rows[x].lastActivity;
        second = shown->set.rows[y].lastActivity;
    } else if (state->sortColumn != COLUMN_SIZE) {
        order = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS, TextOf(shown, x, state->sortColumn), -1,
                                TextOf(shown, y, state->sortColumn), -1, NULL, NULL, 0) - CSTR_EQUAL;
        if (order) return state->descending ? -order : order;
        return first != second ? (first > second ? -1 : 1) : x - y;   /* alike: the largest first */
    }
    order = first < second ? -1 : first > second;
    if (state->descending) order = -order;
    return order ? order : x - y;
}

static void SortTable(Cleanup *state)
{
    if (state->shown) ListView_SortItems(state->table, CompareConversations, (LPARAM)state);
    Theme_ShowSort(state->table, state->sortColumn, state->descending);
}

/* A click on a column's title sorts by it, a second one the other way
 * round. The largest and the latest come first, names from A to Z. */
static void SortBy(Cleanup *state, int column)
{
    state->descending = column == state->sortColumn ? !state->descending : column == COLUMN_WHEN || column == COLUMN_SIZE;
    state->sortColumn = column;
    SortTable(state);
}

static void ShowStatus(const Cleanup *state)
{
    WCHAR text[256], size[32];
    if (state->thread) {
        StringCchCopyW(text, ARRAYSIZE(text), TR(L"Reading the conversations\x2026"));
    } else if (!state->shown) {
        StringCchCopyW(text, ARRAYSIZE(text), TR(L"The conversations could not be read."));
    } else {
        Localize_Size(state->ticked ? state->tickedBytes : state->shown->bytes, size, ARRAYSIZE(size));
        StringCchPrintfW(text, ARRAYSIZE(text), state->ticked ? TR(L"Ticked: %d (%s)") : TR(L"Conversations: %d (%s)"),
                         state->ticked ? state->ticked : ListView_GetItemCount(state->table), size);
    }
    SetDlgItemTextW(state->dialog, IDC_C_STATUS, text);
    EnableWindow(GetDlgItem(state->dialog, IDOK), state->ticked && !state->thread);
}

/* The width a column's texts need: its title, the rows, and a text of the
 * usual length (the columns stay in place when the rows come). */
static int TextsWidth(const Cleanup *state, int column)
{
    WCHAR sample[112], date[64], time[32];
    int width = ListView_GetStringWidth(state->table, TR(kColumns[column].title)), r;
    if (column == COLUMN_SIZE) Localize_Size(SAMPLE_BYTES, sample, ARRAYSIZE(sample));
    else if (Localize_When(Util_UnixTimeMs(), date, ARRAYSIZE(date), time, ARRAYSIZE(time))) StringCchPrintfW(sample, ARRAYSIZE(sample), L"%s %s", date, time);
    else sample[0] = 0;
    width = max(width, ListView_GetStringWidth(state->table, sample));
    for (r = 0; state->shown && r < state->shown->set.rowCount; r++) width = max(width, ListView_GetStringWidth(state->table, TextOf(state->shown, r, column)));
    return width + MulDiv(TEXT_ROOM_DIPS, (int)GetDpiForWindow(state->table), 96);
}

static void FitColumns(const Cleanup *state)
{
    int width[COLUMN_COUNT], room, i;
    RECT client;
    GetClientRect(state->table, &client);
    room = client.right;
    for (i = 0; i < COLUMN_COUNT; i++)
        if (!kColumns[i].share) room -= width[i] = TextsWidth(state, i);
    for (i = 0; i < COLUMN_COUNT; i++)
        if (kColumns[i].share) width[i] = max(room, 0) * kColumns[i].share / 100;
    for (i = 0; i < COLUMN_COUNT - 1; i++)
        if (!Theme_ColumnResizeIsManual(state->table, i)) Theme_SetColumnWidth(state->table, i, width[i]);
    Theme_FitLastColumn(state->table, 0);
}

static void AddColumns(HWND table)
{
    int i;
    for (i = 0; i < COLUMN_COUNT; i++) {
        LVCOLUMNW column;
        ZeroMemory(&column, sizeof column);
        column.mask = LVCF_TEXT | LVCF_FMT | LVCF_SUBITEM;
        column.fmt = kColumns[i].format;
        column.iSubItem = i;
        column.pszText = (WCHAR *)TR(kColumns[i].title);
        ListView_InsertColumn(table, i, &column);
    }
}

/* The conversations of `shown`, their texts asked for as they show
 * (LVN_GETDISPINFO). A session with nothing left on disk is none: only its
 * entry is there, until its profile's Claude closes say. */
static void FillTable(Cleanup *state)
{
    int r, column, items = 0;
    state->filling = TRUE;
    SendMessageW(state->table, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(state->table);
    state->ticked = 0;
    state->tickedBytes = 0;
    for (r = 0; state->shown && r < state->shown->set.rowCount; r++) {
        LVITEMW item;
        if (!state->shown->set.rows[r].transcript && !state->shown->item[r].bytes) continue;
        ZeroMemory(&item, sizeof item);
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = items;
        item.lParam = r;
        item.pszText = LPSTR_TEXTCALLBACKW;
        if (ListView_InsertItem(state->table, &item) < 0) break;
        for (column = 1; column < COLUMN_COUNT; column++) ListView_SetItemText(state->table, items, column, LPSTR_TEXTCALLBACKW);
        if (InUse(&state->shown->set.rows[r])) ListView_SetItemState(state->table, items, 0, LVIS_STATEIMAGEMASK);   /* no check box */
        items++;
    }
    SortTable(state);
    ListView_SetItemState(state->table, 0, LVIS_FOCUSED, LVIS_FOCUSED);
    SendMessageW(state->table, WM_SETREDRAW, TRUE, 0);
    FitColumns(state);
    InvalidateRect(state->table, NULL, TRUE);
    state->filling = FALSE;
}

static int RowOf(HWND table, int index)
{
    LVITEMW item;
    ZeroMemory(&item, sizeof item);
    item.mask = LVIF_PARAM;
    item.iItem = index;
    return ListView_GetItem(table, &item) ? (int)item.lParam : -1;
}

/* A row ticked or cleared: a state image is its check box's (0: none). */
static void CountTick(Cleanup *state, const NMLISTVIEW *change)
{
    const UINT before = (change->uOldState & LVIS_STATEIMAGEMASK) >> 12, now = (change->uNewState & LVIS_STATEIMAGEMASK) >> 12;
    if (state->filling || !state->shown || !(change->uChanged & LVIF_STATE) || before == now || !before || !now) return;
    state->ticked += now == 2 ? 1 : -1;
    if (now == 2) state->tickedBytes += state->shown->item[change->lParam].bytes;
    else state->tickedBytes -= state->shown->item[change->lParam].bytes;
    ShowStatus(state);
}

/* --------------------------------------------------------------- actions */

static void StartReading(Cleanup *state)
{
    ResetEvent(state->cancel);
    state->thread = CreateThread(NULL, 0, ReadProc, state, 0, NULL);
    if (!state->thread) Util_Log(L"clean-up: the conversations cannot be read (error %lu)", GetLastError());
    ShowStatus(state);
}

/* What the thread found replaces what the table shows. */
static void TakeRead(Cleanup *state)
{
    if (!state->thread) return;
    WaitForSingleObject(state->thread, INFINITE);
    CloseHandle(state->thread);
    state->thread = NULL;
    Free(state->shown);
    state->shown = state->found;
    state->found = NULL;
    FillTable(state);
    ShowStatus(state);
}

/* The rows ticked (a heap array of state->ticked at most, `*count` of them). */
static int *TickedRows(const Cleanup *state, int *count)
{
    int *rows = (int *)HeapAlloc(GetProcessHeap(), 0, (size_t)max(state->ticked, 1) * sizeof *rows), i, items = ListView_GetItemCount(state->table);
    *count = 0;
    for (i = 0; rows && i < items && *count < state->ticked; i++)
        if (ListView_GetCheckState(state->table, i)) rows[(*count)++] = RowOf(state->table, i);
    return rows;
}

static BOOL AskToDelete(const Cleanup *state, const int *rows, int count)
{
    const SessionSet *set = &state->shown->set;
    WCHAR text[2048], more[1024], size[32], working[MAX_PATH];
    DWORD open = 0;
    int i, p, folders = 0;
    for (i = 0; i < count; i++) {
        const SessionRow *row = &set->rows[rows[i]];
        if (SessionEdit_RemovesWorkingFolder(set, rows[i], working, ARRAYSIZE(working))) folders++;
        for (p = 0; p < set->profiles.count; p++)
            if (set->profiles.items[p].running && row->entry[p] >= 0 && !set->entries[row->entry[p]].otherAccount) open |= 1u << p;
    }
    Localize_Size(state->tickedBytes, size, ARRAYSIZE(size));
    StringCchPrintfW(text, ARRAYSIZE(text),
                     TR(L"Move the ticked conversations to the Recycle Bin?\n\nTicked: %d (%s). The space is free once the Recycle Bin is emptied."), count, size);
    if (folders) {
        StringCchPrintfW(more, ARRAYSIZE(more), TR(L"\n\nWithout a folder: %d. Their own working folder goes too, with what was made there."), folders);
        StringCchCatW(text, ARRAYSIZE(text), more);
    }
    if (open) {
        WCHAR names[768];
        Profiles_Names(&set->profiles, open, names, ARRAYSIZE(names));
        StringCchPrintfW(more, ARRAYSIZE(more), TR(L"\n\nOpen now: %s. The list there changes once Claude closes."), names);
        StringCchCatW(text, ARRAYSIZE(text), more);
    }
    return Ui_Ask(state->dialog, IDI_WARNING, text, TR(L"Delete"), TR(L"Cancel"), TRUE);
}

static void DeleteTicked(Cleanup *state)
{
    DeletionReport report;
    RemoveResult result = REMOVE_CANCELLED;
    int count, *rows;
    if (!state->shown || state->thread || !state->ticked || (rows = TickedRows(state, &count)) == NULL) return;
    if (count && AskToDelete(state, rows, count)) {
        HCURSOR before = SetCursor(LoadCursorW(NULL, IDC_WAIT));
        result = SessionEdit_Delete(state->dialog, &state->shown->set, rows, count, &report);
        SetCursor(before);
        if (result == REMOVE_FAILED)
            Ui_Message(state->dialog, MB_ICONWARNING, TR(L"The conversations could not be moved to the Recycle Bin. %s"), report.reason);
        else if (result == REMOVE_DONE && report.left)
            Ui_Message(state->dialog, MB_ICONINFORMATION, TR(L"Left in place: %d. \x201C%s\x201D: %s"), report.left,
                       TitleOf(state->shown, report.firstLeft), report.reason);
    }
    HeapFree(GetProcessHeap(), 0, rows);
    if (result == REMOVE_CANCELLED) return;
    state->deleted = TRUE;
    StartReading(state);
}

/* ---------------------------------------------------------------- dialog */

static LRESULT TableNotify(Cleanup *state, NMHDR *header)
{
    switch (header->code) {
    case LVN_GETDISPINFOW: {
        LVITEMW *item = &((NMLVDISPINFOW *)header)->item;
        if ((item->mask & LVIF_TEXT) && state->shown && item->lParam >= 0 && item->lParam < state->shown->set.rowCount)
            item->pszText = (WCHAR *)TextOf(state->shown, (int)item->lParam, item->iSubItem);
        break;
    }
    case LVN_ITEMCHANGED:
        CountTick(state, (const NMLISTVIEW *)header);
        break;
    case LVN_COLUMNCLICK:
        SortBy(state, ((const NMLISTVIEW *)header)->iSubItem);
        break;
    case LVN_KEYDOWN:
        if (((const NMLVKEYDOWN *)header)->wVKey == 'A' && GetKeyState(VK_CONTROL) < 0) ListView_SetItemState(state->table, -1, LVIS_SELECTED, LVIS_SELECTED);
        break;
    }
    return 0;
}

static INT_PTR CALLBACK CleanupProc(HWND dialog, UINT message, WPARAM wp, LPARAM lp)
{
    Cleanup *state = (Cleanup *)GetWindowLongPtrW(dialog, DWLP_USER);
    switch (message) {
    case WM_INITDIALOG:
        state = (Cleanup *)lp;
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        state->dialog = dialog;
        state->table = GetDlgItem(dialog, IDC_C_LIST);
        ListView_SetExtendedListViewStyle(state->table, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        AddColumns(state->table);
        Theme_SmoothView(state->table);
        Theme_ShowSort(state->table, state->sortColumn, state->descending);
        PostMessageW(dialog, WM_APP_FIT, 0, 0);   /* Ui_Dialog fits the dialog after this message */
        StartReading(state);
        SetFocus(state->table);
        return FALSE;

    case WM_DPICHANGED:
        PostMessageW(dialog, WM_APP_FIT, 0, 0);
        break;

    case WM_APP_FIT:
        if (state) FitColumns(state);
        return TRUE;

    case WM_APP_READ:
        if (state) TakeRead(state);
        return TRUE;

    case WM_NOTIFY:
        if (state && ((const NMHDR *)lp)->idFrom == IDC_C_LIST) TableNotify(state, (NMHDR *)lp);
        break;

    case WM_COMMAND:
        if (!state) break;
        if (LOWORD(wp) == IDOK) {
            DeleteTicked(state);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;

    case WM_DESTROY:
        if (!state || !state->thread) break;
        SetEvent(state->cancel);
        WaitForSingleObject(state->thread, INFINITE);
        CloseHandle(state->thread);
        state->thread = NULL;
        break;
    }
    return FALSE;
}

BOOL Cleanup_Run(HWND owner, const ProfileList *profiles)
{
    BOOL deleted = FALSE;
    Cleanup *state = (Cleanup *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *state);
    if (!state) return FALSE;
    state->profiles = *profiles;
    state->sortColumn = COLUMN_SIZE;
    state->descending = TRUE;
    if ((state->cancel = CreateEventW(NULL, TRUE, FALSE, NULL)) != NULL) {
        Ui_Dialog(owner, IDD_CLEANUP, CleanupProc, (LPARAM)state);
        deleted = state->deleted;
        CloseHandle(state->cancel);
    }
    Free(state->found);
    Free(state->shown);
    HeapFree(GetProcessHeap(), 0, state);
    return deleted;
}
