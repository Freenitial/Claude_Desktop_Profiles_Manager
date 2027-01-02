/*
 * What the conversations say, searched: sessions.c gives the sessions and
 * the words, and shows what is found.
 *
 * A session's conversation is its transcript, and the ones it went on from:
 * most of what they hold is in them only, and the messages copied from one
 * to the next are found once. A transcript is mostly its tools' results and
 * pictures: the words of both sides are about a hundredth of it, so a first
 * search reads gigabytes to keep a few megabytes. Threads share the
 * transcripts, cut in pieces at whole lines, in the order of the sessions
 * given. What a transcript says stays in memory (Spoken): the next search
 * reads only what was added since.
 *
 * Results come in the order of the sessions, each once every session before
 * it has its answer, so that a list of them only grows at its end. Each new
 * one, and the progress, is told to the window by WM_APP_SESSIONS_TEXT, one
 * message at a time.
 *
 * Transcripts are read with ReadFile and every sharing mode: Claude Code goes
 * on writing them, and nothing of ours keeps one from being moved or deleted.
 */
#include "app.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

#define TEXT_THREADS     6                       /* reading at once, at most; never more than half of the processors */
#define PIECE_BYTES      (32u * 1024u * 1024u)   /* of a transcript, for one thread */
#define READ_BYTES       (1024u * 1024u)
#define LINE_BYTES       (256u * 1024u * 1024u)  /* a longer line is not read: it can only be a tool's result */

typedef struct SpokenMessage {
    DWORD       start;                  /* in SpokenText.text */
    CoreMessage about;
} SpokenMessage;

/* Messages one after the other, each followed by a line end: words, which
 * have none, are never found across two. */
typedef struct SpokenText {
    char          *text;
    SpokenMessage *messages;
    size_t         length, capacity;
    int            messageCount, messageCapacity;
} SpokenText;

typedef struct Spoken {                 /* what a transcript says, as far as it was read */
    SpokenText said;
    ULONGLONG  read;                    /* the end of its last whole line */
    WCHAR      path[LONG_PATH_CCH];
} Spoken;

typedef struct TextPiece {
    SpokenText said;
    ULONGLONG  from, to;                /* the lines that start there */
    ULONGLONG  read;                    /* the end of the last one, 0: none starts there */
    BOOL       midLine;                 /* `from` can be inside a line, which the piece before has */
    BOOL       failed;
    int        source;
} TextPiece;

typedef struct TextSource {             /* one of the transcripts of a session searched */
    int     item;
    Spoken *spoken;                     /* NULL: it is not on disk */
    int     firstPiece, pieceCount;
} TextSource;

typedef struct TextPlace {              /* where the words are */
    ULONGLONG time;                     /* its message's */
    DWORD     start, inMessage;         /* in what its transcript says, and in the message */
    int       source, index;            /* the transcript, and the message there */
} TextPlace;

typedef struct TextItem {               /* a session searched */
    WCHAR         key[SESSION_ID_CCH];
    TextPlace    *places;               /* the oldest first */
    int           placeCount, placeCapacity;
    int           shown;                /* the one the window shows */
    int           firstSource, sourceCount;
    volatile LONG piecesLeft;
    BOOL          answered;
} TextItem;

static struct {
    HWND          window;
    HANDLE        thread;               /* makes the pieces, starts the others, then reads too */
    SRWLOCK       lock;                 /* `answered` of the items, `known` */
    CoreWords     words;
    TextItem     *items;
    TextSource   *sources;
    TranscriptPlace *transcripts;       /* by source, for the thread */
    TextPiece    *pieces;
    Spoken      **spoken;
    ULONGLONG     started, toRead;
    volatile LONG64 read;
    volatile LONG stop, nextPiece, told;
    int           itemCount, sourceCount, sourceCapacity, pieceCount, spokenCount, spokenCapacity;
    int           known;                /* the sessions that have their answer, from the first one */
    BOOL          over;
} g_text;

/* ---------------------------------------------------------------- memory */

/* Room for `need` items of `size` bytes, twice as many as before at least. */
static BOOL Reserve(void **items, size_t *capacity, size_t need, size_t size)
{
    size_t room = max(*capacity * 2, need);
    void *grown;
    if (need <= *capacity) return TRUE;
    if (room > SIZE_MAX / size) return FALSE;
    grown = *items ? HeapReAlloc(GetProcessHeap(), 0, *items, room * size) : HeapAlloc(GetProcessHeap(), 0, room * size);
    if (!grown) return FALSE;
    *items = grown;
    *capacity = room;
    return TRUE;
}

static BOOL ReserveInts(void **items, int *capacity, int need, size_t size)
{
    size_t room = (size_t)*capacity;
    if (!Reserve(items, &room, (size_t)need, size) || room > INT_MAX) return FALSE;
    *capacity = (int)room;
    return TRUE;
}

static void Free(void *memory)
{
    if (memory) HeapFree(GetProcessHeap(), 0, memory);
}

static void FreeSaid(SpokenText *said)
{
    Free(said->text);
    Free(said->messages);
    ZeroMemory(said, sizeof *said);
}

/* A message, or several that were one after the other in `from`, added. */
static BOOL AddSaid(SpokenText *said, const char *text, size_t length, const SpokenMessage *messages, int count)
{
    int i;
    if (said->length + length > MAXDWORD || !Reserve((void **)&said->text, &said->capacity, said->length + length, 1) ||
        !ReserveInts((void **)&said->messages, &said->messageCapacity, said->messageCount + count, sizeof *said->messages))
        return FALSE;
    for (i = 0; i < count; i++) {
        said->messages[said->messageCount] = messages[i];
        said->messages[said->messageCount].start += (DWORD)said->length;
        if (!messages[i].about.time && said->messageCount) said->messages[said->messageCount].about.time = said->messages[said->messageCount - 1].about.time;
        said->messageCount++;
    }
    CopyMemory(said->text + said->length, text, length);
    said->length += length;
    return TRUE;
}

/* --------------------------------------------------------------- threads */

static BOOL Stopped(void)
{
    return InterlockedCompareExchange(&g_text.stop, 0, 0) != 0;
}

/* One message at a time: the window answers it with SessionText_Known. */
static void Tell(void)
{
    if (!Stopped() && InterlockedExchange(&g_text.told, 1) == 0 && !PostMessageW(g_text.window, WM_APP_SESSIONS_TEXT, 0, 0))
        InterlockedExchange(&g_text.told, 0);
}

typedef struct Reader {                 /* a thread's buffers */
    char  *lines, *message;
    size_t linesCapacity, messageCapacity;
} Reader;

static HANDLE OpenTranscript(const WCHAR *path)
{
    WCHAR extended[LONG_PATH_CCH];
    if (!Util_ExtendedPath(path, extended, ARRAYSIZE(extended))) return INVALID_HANDLE_VALUE;
    return CreateFileW(extended, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
}

/* What a line says goes to its piece, with the line end that parts it from
 * the next message. */
static BOOL TakeLine(TextPiece *piece, Reader *reader, const char *line, size_t length)
{
    SpokenMessage spoken;
    size_t said;
    if (!Reserve((void **)&reader->message, &reader->messageCapacity, length + 3, 1)) return FALSE;
    if ((said = Core_MessageText(line, length, reader->message, reader->messageCapacity - 1, &spoken.about)) == 0) return TRUE;
    reader->message[said++] = '\n';
    spoken.start = 0;
    return AddSaid(&piece->said, reader->message, said, &spoken, 1);
}

/* The whole lines that start in the piece, the last one to its end; a line
 * still being written is left for the next search. */
static void ReadPiece(TextPiece *piece, Reader *reader)
{
    HANDLE file;
    LARGE_INTEGER at;
    ULONGLONG position = piece->from - (piece->midLine ? 1 : 0);   /* of lines[0] in the file */
    size_t kept = 0, searched = 0, start;
    BOOL skip = piece->midLine;         /* up to the first line end */
    const char *end;
    DWORD got;
    piece->read = piece->midLine ? 0 : piece->from;
    if (piece->from >= piece->to) return;
    piece->failed = TRUE;
    if ((file = OpenTranscript(g_text.sources[piece->source].spoken->path)) == INVALID_HANDLE_VALUE) return;
    at.QuadPart = (LONGLONG)position;
    if (!SetFilePointerEx(file, at, NULL, FILE_BEGIN)) goto done;
    for (;;) {
        if (Stopped()) goto done;
        if (kept + READ_BYTES / 2 > reader->linesCapacity &&
            (kept > LINE_BYTES || !Reserve((void **)&reader->lines, &reader->linesCapacity, kept + READ_BYTES, 1)))
            goto done;
        if (!ReadFile(file, reader->lines + kept, (DWORD)min(reader->linesCapacity - kept, 64u * 1024u * 1024u), &got, NULL)) goto done;
        if (!got) break;
        kept += got;
        start = 0;
        while ((skip || position + start < piece->to) &&
               (end = (const char *)memchr(reader->lines + max(start, searched), '\n', kept - max(start, searched))) != NULL) {
            if (!skip && !TakeLine(piece, reader, reader->lines + start, (size_t)(end - reader->lines) - start)) goto done;
            skip = FALSE;
            start = (size_t)(end - reader->lines) + 1;
            searched = 0;
        }
        if (skip) start = kept;
        else piece->read = position + start;
        if (position + start >= piece->to) break;
        MoveMemory(reader->lines, reader->lines + start, kept - start);
        kept -= start;
        position += start;
        searched = kept;
    }
    piece->failed = FALSE;
done:
    CloseHandle(file);
}

/* Once all its pieces are read: what the transcript says, whole. A piece that
 * failed ends what is known of it. */
static void JoinPieces(TextSource *source)
{
    SpokenText *said = &source->spoken->said;
    size_t total = said->length;
    int i, messages = said->messageCount;
    for (i = 0; i < source->pieceCount; i++) {
        total += g_text.pieces[source->firstPiece + i].said.length;
        messages += g_text.pieces[source->firstPiece + i].said.messageCount;
    }
    if (total > said->capacity) {       /* its whole room at once, no more than it needs */
        char *text = (char *)HeapAlloc(GetProcessHeap(), 0, total);
        if (text) {
            if (said->length) CopyMemory(text, said->text, said->length);
            Free(said->text);
            said->text = text;
            said->capacity = total;
        }
    }
    ReserveInts((void **)&said->messages, &said->messageCapacity, messages, sizeof *said->messages);
    for (i = 0; i < source->pieceCount; i++) {
        TextPiece *piece = &g_text.pieces[source->firstPiece + i];
        if (piece->said.length && !AddSaid(said, piece->said.text, piece->said.length, piece->said.messages, piece->said.messageCount)) break;
        if (piece->read > source->spoken->read) source->spoken->read = piece->read;
        if (piece->failed) break;
        FreeSaid(&piece->said);
    }
}

/* Every place of the words in what a transcript says, added to `item`'s. */
static void FindPlaces(TextItem *item, int source)
{
    const SpokenText *said = &g_text.sources[source].spoken->said;
    size_t at = 0, length;
    int index = 0;
    while (!Stopped() && (at = Core_FindWords(said->text, said->length, at, &g_text.words, &length)) < said->length) {
        TextPlace *place;
        while (index + 1 < said->messageCount && said->messages[index + 1].start <= at) index++;
        if (!ReserveInts((void **)&item->places, &item->placeCapacity, item->placeCount + 1, sizeof *item->places)) return;
        place = &item->places[item->placeCount++];
        place->time = said->messages[index].about.time;
        place->start = (DWORD)at;
        place->inMessage = (DWORD)at - said->messages[index].start;
        place->source = source;
        place->index = index;
        at += length;
    }
}

static const GUID *MessageOf(const TextPlace *place)
{
    return &g_text.sources[place->source].spoken->said.messages[place->index].about.id;
}

/* In the order they were said; the copies of a message side by side. */
static int __cdecl ComparePlaces(const void *a, const void *b)
{
    const TextPlace *one = (const TextPlace *)a, *other = (const TextPlace *)b;
    int order;
    if (one->time != other->time) return one->time < other->time ? -1 : 1;
    if ((order = memcmp(MessageOf(one), MessageOf(other), sizeof(GUID))) != 0) return order;
    if (one->inMessage != other->inMessage) return one->inMessage < other->inMessage ? -1 : 1;
    return one->source != other->source ? one->source - other->source : one->start < other->start ? -1 : 1;
}

/* All its transcripts are read: where the words are in the session, in the
 * order they were said, a message copied to several transcripts once. */
static void AnswerItem(TextItem *item)
{
    static const GUID none = { 0 };
    int i, kept = 0;
    for (i = 0; i < item->sourceCount; i++) {
        TextSource *source = &g_text.sources[item->firstSource + i];
        if (!source->spoken) continue;
        JoinPieces(source);
        FindPlaces(item, item->firstSource + i);
    }
    if (item->sourceCount > 1 && item->placeCount > 1) {
        qsort(item->places, (size_t)item->placeCount, sizeof *item->places, ComparePlaces);
        for (i = 0; i < item->placeCount; i++) {
            const TextPlace *place = &item->places[i], *last = kept ? &item->places[kept - 1] : NULL;
            if (last && place->inMessage == last->inMessage && memcmp(MessageOf(place), MessageOf(last), sizeof(GUID)) == 0 &&
                memcmp(MessageOf(place), &none, sizeof none) != 0)
                continue;
            item->places[kept++] = *place;
        }
        item->placeCount = kept;
    }
    item->shown = item->placeCount - 1;   /* the last one: the most recent */
}

static void ReadPieces(void)
{
    Reader reader = { 0 };
    for (;;) {
        const LONG next = InterlockedIncrement(&g_text.nextPiece) - 1;
        TextPiece *piece;
        TextItem *item;
        if (next >= g_text.pieceCount || Stopped()) break;
        piece = &g_text.pieces[next];
        item = &g_text.items[g_text.sources[piece->source].item];
        ReadPiece(piece, &reader);
        InterlockedAdd64(&g_text.read, (LONG64)(piece->to - piece->from));
        if (InterlockedDecrement(&item->piecesLeft) == 0 && !Stopped()) {
            AnswerItem(item);
            AcquireSRWLockExclusive(&g_text.lock);
            item->answered = TRUE;
            while (g_text.known < g_text.itemCount && g_text.items[g_text.known].answered) g_text.known++;
            ReleaseSRWLockExclusive(&g_text.lock);
        }
        Tell();
    }
    Free(reader.lines);
    Free(reader.message);
}

static DWORD WINAPI ReadProc(void *unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    ReadPieces();
    return 0;
}

/* What transcript `path` is known to say, from an earlier search or nothing
 * yet; NULL without memory. */
static Spoken *SpokenOf(const WCHAR *path)
{
    Spoken *spoken;
    int i;
    for (i = 0; i < g_text.spokenCount; i++)
        if (Core_EqualsI(g_text.spoken[i]->path, path)) return g_text.spoken[i];
    if (!ReserveInts((void **)&g_text.spoken, &g_text.spokenCapacity, g_text.spokenCount + 1, sizeof *g_text.spoken) ||
        (spoken = (Spoken *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *spoken)) == NULL)
        return NULL;
    StringCchCopyW(spoken->path, ARRAYSIZE(spoken->path), path);
    g_text.spoken[g_text.spokenCount++] = spoken;
    return spoken;
}

/* The size of a transcript; 0 when it cannot be read. */
static ULONGLONG SizeOf(const WCHAR *path)
{
    HANDLE file = OpenTranscript(path);
    LARGE_INTEGER size;
    size.QuadPart = 0;
    if (file != INVALID_HANDLE_VALUE) {
        if (!GetFileSizeEx(file, &size)) size.QuadPart = 0;
        CloseHandle(file);
    }
    return (ULONGLONG)size.QuadPart;
}

/* The pieces of what each transcript has more than at the last search; one
 * that got shorter is another transcript, read again. A transcript with
 * nothing new has an empty piece: its session still needs its answer. */
static BOOL MakePieces(void)
{
    int i, capacity = 0;
    SessionStore_PlaceTranscripts(g_text.transcripts, g_text.sourceCount);
    for (i = 0; i < g_text.sourceCount && !Stopped(); i++) {
        TextSource *source = &g_text.sources[i];
        Spoken *spoken = source->spoken = g_text.transcripts[i].path[0] ? SpokenOf(g_text.transcripts[i].path) : NULL;
        const ULONGLONG size = spoken ? SizeOf(spoken->path) : 0;
        ULONGLONG from;
        if (spoken && size < spoken->read) {
            FreeSaid(&spoken->said);
            spoken->read = 0;
        }
        from = spoken ? spoken->read : 0;
        source->firstPiece = g_text.pieceCount;
        do {
            TextPiece *piece;
            if (!ReserveInts((void **)&g_text.pieces, &capacity, g_text.pieceCount + 1, sizeof *g_text.pieces)) return FALSE;
            piece = &g_text.pieces[g_text.pieceCount++];
            ZeroMemory(piece, sizeof *piece);
            piece->source = i;
            piece->from = from;
            piece->to = max(from, min(from + PIECE_BYTES, size));
            piece->midLine = spoken && from > spoken->read;
            g_text.toRead += piece->to - piece->from;
            from = piece->to;
        } while (from < size);
        source->pieceCount = g_text.pieceCount - source->firstPiece;
        g_text.items[source->item].piecesLeft += source->pieceCount;
    }
    return !Stopped();
}

static DWORD WINAPI SearchProc(void *unused)
{
    HANDLE others[TEXT_THREADS] = { 0 };
    SYSTEM_INFO system;
    int count = 0, wanted, i, found = 0, places = 0;
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (MakePieces()) {
        GetSystemInfo(&system);
        wanted = min(min(TEXT_THREADS, (int)system.dwNumberOfProcessors / 2), g_text.pieceCount);
        for (; count < wanted - 1; count++)
            if ((others[count] = CreateThread(NULL, 0, ReadProc, NULL, 0, NULL)) == NULL) break;
        ReadPieces();
        if (count) WaitForMultipleObjects((DWORD)count, others, TRUE, INFINITE);
        for (i = 0; i < count; i++) CloseHandle(others[i]);
    }
    if (Stopped()) return 0;
    for (i = 0; i < g_text.itemCount; i++)
        if (g_text.items[i].placeCount) {
            found++;
            places += g_text.items[i].placeCount;
        }
    Util_Log(L"sessions: %d conversations searched in %llu ms, %llu MB read: %d places in %d of them", g_text.itemCount, GetTickCount64() - g_text.started,
             g_text.toRead / (1024 * 1024), places, found);
    AcquireSRWLockExclusive(&g_text.lock);
    g_text.known = g_text.itemCount;
    g_text.over = TRUE;
    ReleaseSRWLockExclusive(&g_text.lock);
    Tell();
    return 0;
}

/* ------------------------------------------------------------------- API */

/* The search ends and what it found is forgotten; what was read stays. */
void SessionText_Stop(void)
{
    int i;
    if (g_text.thread) {
        InterlockedExchange(&g_text.stop, 1);
        WaitForSingleObject(g_text.thread, INFINITE);   /* a read of a megabyte, at most */
        CloseHandle(g_text.thread);
        g_text.thread = NULL;
    }
    for (i = 0; i < g_text.pieceCount; i++) FreeSaid(&g_text.pieces[i].said);
    for (i = 0; i < g_text.itemCount; i++) Free(g_text.items[i].places);
    Free(g_text.pieces);
    Free(g_text.transcripts);
    Free(g_text.sources);
    Free(g_text.items);
    g_text.pieces = NULL;
    g_text.transcripts = NULL;
    g_text.sources = NULL;
    g_text.items = NULL;
    g_text.pieceCount = g_text.sourceCount = g_text.sourceCapacity = g_text.itemCount = g_text.known = 0;
    g_text.read = g_text.toRead = 0;
    g_text.stop = g_text.nextPiece = g_text.told = 0;
    g_text.over = FALSE;
}

/* A transcript of the session given last; `path` may be "" (looked for
 * then). FALSE without memory. */
static BOOL AddSource(const WCHAR *id, const WCHAR *path, int *placeCapacity)
{
    if (!ReserveInts((void **)&g_text.sources, &g_text.sourceCapacity, g_text.sourceCount + 1, sizeof *g_text.sources) ||
        !ReserveInts((void **)&g_text.transcripts, placeCapacity, g_text.sourceCount + 1, sizeof *g_text.transcripts))
        return FALSE;
    ZeroMemory(&g_text.sources[g_text.sourceCount], sizeof *g_text.sources);
    g_text.sources[g_text.sourceCount].item = g_text.itemCount;
    StringCchCopyW(g_text.transcripts[g_text.sourceCount].id, SESSION_ID_CCH, id);
    StringCchCopyW(g_text.transcripts[g_text.sourceCount].path, LONG_PATH_CCH, path);
    g_text.sourceCount++;
    return TRUE;
}

/* Transcript `id` is for another session to find: its own one, or one that
 * is among those of a session given before. So each is read once. */
static BOOL IsForAnother(const SessionSet *set, const WCHAR *id)
{
    int i;
    for (i = 0; i < set->rowCount; i++)
        if (Core_EqualsI(set->rows[i].key, id)) return TRUE;
    for (i = 0; i < g_text.sourceCount; i++)
        if (Core_EqualsI(g_text.transcripts[i].id, id)) return TRUE;
    return FALSE;
}

/* Looks for `typed` in what the sessions `rows` of `set` say, in that order;
 * `window` is told by WM_APP_SESSIONS_TEXT. FALSE when nothing is looked for. */
BOOL SessionText_Start(HWND window, const WCHAR *typed, const SessionSet *set, const int *rows, int count)
{
    int i, j, idCount, placeCapacity = 0;
    SessionText_Stop();
    if (count <= 0 || !Core_MakeWords(typed, &g_text.words) ||
        (g_text.items = (TextItem *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)count * sizeof *g_text.items)) == NULL)
        return FALSE;
    for (i = 0; i < count; i++) {
        const SessionRow *row = &set->rows[rows[i]];
        TextItem *item = &g_text.items[g_text.itemCount];
        const WCHAR **ids = SessionStore_TranscriptIds(set, rows[i], &idCount);
        item->firstSource = g_text.sourceCount;
        for (j = 0; ids && j < idCount; j++)
            if (!IsForAnother(set, ids[j])) AddSource(ids[j], L"", &placeCapacity);
        if (ids) HeapFree(GetProcessHeap(), 0, (void *)ids);
        if (row->transcript) AddSource(row->key, row->transcriptPath, &placeCapacity);
        item->sourceCount = g_text.sourceCount - item->firstSource;
        if (!item->sourceCount) continue;
        StringCchCopyW(item->key, ARRAYSIZE(item->key), row->key);
        g_text.itemCount++;
    }
    g_text.window = window;
    g_text.started = GetTickCount64();
    g_text.thread = CreateThread(NULL, 0, SearchProc, NULL, 0, NULL);
    if (!g_text.thread) {
        Util_Log(L"sessions: the search in the conversations cannot start (error %lu)", GetLastError());
        SessionText_Stop();
        return FALSE;
    }
    return TRUE;
}

/* How many sessions have their answer, from the first one given, and how far
 * the reading is, in thousandths (1000 once it is over). The window calls it
 * for each WM_APP_SESSIONS_TEXT: the next one comes after. */
int SessionText_Known(int *progress)
{
    int known;
    InterlockedExchange(&g_text.told, 0);
    AcquireSRWLockShared(&g_text.lock);
    known = g_text.known;
    *progress = g_text.over ? 1000 : g_text.toRead ? (int)min(999, (ULONGLONG)g_text.read * 1000 / g_text.toRead) : 0;
    ReleaseSRWLockShared(&g_text.lock);
    return known;
}

/* A session that has its answer: how many times the words are in it. Its key
 * is `key` (SESSION_ID_CCH). */
int SessionText_Places(int known, const WCHAR **key)
{
    *key = g_text.items[known].key;
    return g_text.items[known].placeCount;
}

static TextItem *KnownItem(const WCHAR *key)
{
    int i, known;
    AcquireSRWLockShared(&g_text.lock);
    known = g_text.known;
    ReleaseSRWLockShared(&g_text.lock);
    for (i = 0; i < known; i++)
        if (Core_EqualsI(g_text.items[i].key, key)) return g_text.items[i].placeCount ? &g_text.items[i] : NULL;
    return NULL;
}

/* Which of its places session `key` shows, from 1, and how many it has;
 * FALSE when the words were not found there. */
BOOL SessionText_Place(const WCHAR *key, int *place, int *places)
{
    const TextItem *item = KnownItem(key);
    if (!item) return FALSE;
    *place = item->shown + 1;
    *places = item->placeCount;
    return TRUE;
}

/* The place session `key` shows: the piece of its message around the words,
 * and that message. */
BOOL SessionText_Shown(const WCHAR *key, CoreExcerpt *excerpt, CoreMessage *message)
{
    const TextItem *item = KnownItem(key);
    const TextPlace *shown;
    const SpokenText *said;
    size_t start, end, length;
    if (!item) return FALSE;
    shown = &item->places[item->shown];
    said = &g_text.sources[shown->source].spoken->said;
    start = said->messages[shown->index].start;
    end = (shown->index + 1 < said->messageCount ? said->messages[shown->index + 1].start : said->length) - 1;   /* before its line end */
    Core_FindWords(said->text, end, shown->start, &g_text.words, &length);
    Core_Excerpt(said->text + start, end - start, shown->inMessage, length, excerpt);
    *message = said->messages[shown->index].about;
    return TRUE;
}

/* Shows the next place (`step` 1) or the one before (-1); FALSE when there is none. */
BOOL SessionText_Step(const WCHAR *key, int step)
{
    TextItem *item = KnownItem(key);
    if (!item || item->shown + step < 0 || item->shown + step >= item->placeCount) return FALSE;
    item->shown += step;
    return TRUE;
}

void SessionText_Free(void)
{
    int i;
    SessionText_Stop();
    for (i = 0; i < g_text.spokenCount; i++) {
        FreeSaid(&g_text.spoken[i]->said);
        Free(g_text.spoken[i]);
    }
    Free(g_text.spoken);
    g_text.spoken = NULL;
    g_text.spokenCount = g_text.spokenCapacity = 0;
}
