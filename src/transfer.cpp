// Sending the actual file, so a song only ever has to be streamed once.
//
// Opus covers the gap the moment someone starts playing something you do not
// have. Meanwhile the real file arrives in the background at a throttled rate,
// and once it lands and its hash checks out it joins the local library -- so
// every later play of that song costs nothing and is in perfect sync, because
// it is the hash path again rather than a stream.
//
// Reliability without an ack per chunk: the sender pushes the whole file once
// at a fixed rate, the receiver notes what is missing, and asks again for just
// the gaps. UDP loses a few percent, so this normally settles in one extra
// round rather than thousands of round-trips.
//
// The cache is deliberately NOT a library. It lives in its own folder, it is
// only ever consulted by hash, and it never feeds the shuffle -- you should not
// find strangers' music in your own rotation. It is wiped between rounds and
// capped, because holding other people's files indefinitely is not something to
// do quietly.
//
// SECURITY NOTE, because this is the first thing here that writes
// network-supplied bytes to disk:
//   - the filename is built from OUR hash of the content plus an extension
//     picked from a fixed table by a format enum. Nothing a sender says is ever
//     part of a path.
//   - the content is hashed on arrival and discarded unless it matches what was
//     offered, so a chunk stream cannot quietly become a different file.
//   - size is capped before a byte is allocated.
// It remains true that decoding audio from strangers is a wider attack surface
// than accepting an identifier. That is the trade this feature makes.

#include "common.h"
#include "protocol.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define CACHE_MAX_ENTRIES 512
#define UPLOAD_SLOTS      4

static const char* kExt[BFR_FMT_COUNT] = { ".mp3", ".wav", ".flac" };

// ---------------------------------------------------------------- cache

struct CacheEntry {
    unsigned __int64 hash;
    char     file[MAX_PATH];
    unsigned size;
    DWORD    lastUsed;
};

static CacheEntry g_cache[CACHE_MAX_ENTRIES];
static int        g_cacheCount = 0;
static char       g_cacheDir[MAX_PATH] = {0};
static bool       g_cacheReady = false;

static void CachePath(unsigned __int64 hash, int format, char* out, int cap)
{
    // Named after the hash we computed, with an extension from our own table.
    _snprintf_s(out, cap, _TRUNCATE, "%s\\%016llX%s",
                g_cacheDir, hash, kExt[format < BFR_FMT_COUNT ? format : 0]);
}

unsigned Cache_Bytes()
{
    unsigned total = 0;
    for (int i = 0; i < g_cacheCount; i++) total += g_cache[i].size;
    return total;
}

int Cache_Count() { return g_cacheCount; }

// Is this one of ours? A cache file is named for the 16 hex digits of its hash
// plus an extension from our own table, and nothing else in the world looks
// like that.
//
// This check exists because "delete every file in a directory" is a dangerous
// primitive to own, and the first version of this had exactly the accident it
// invites: the folder was called Cache, Windows paths are case-insensitive, and
// BF1942 already keeps a cache\ of its own next to the exe -- so clearing the
// round cache was deleting the game's files. The folder is now named something
// nobody else will pick, AND we only ever remove files we can prove we wrote.
static bool IsOurCacheFile(const char* name)
{
    int i = 0;
    for (; i < 16; i++) {
        const char c = name[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')
                                                || (c >= 'a' && c <= 'f');
        if (!hex) return false;
    }
    for (int f = 0; f < BFR_FMT_COUNT; f++)
        if (_stricmp(name + 16, kExt[f]) == 0) return true;
    return false;
}

// Removes our cached files. Called at load and whenever a round ends -- people
// change what they are playing between games, and nobody asked us to keep a
// pile of it on their disk.
void Cache_Clear()
{
    if (!g_cacheDir[0]) return;

    char pattern[MAX_PATH];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.*", g_cacheDir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int removed = 0, skipped = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!IsOurCacheFile(fd.cFileName)) { skipped++; continue; }

            char full[MAX_PATH];
            _snprintf_s(full, sizeof(full), _TRUNCATE, "%s\\%s", g_cacheDir, fd.cFileName);
            if (DeleteFileA(full)) removed++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    g_cacheCount = 0;
    memset(g_cache, 0, sizeof(g_cache));
    if (removed || skipped)
        Log("cache: cleared %d file(s), left %d that were not ours alone",
            removed, skipped);
}

bool Cache_Init()
{
    // NOT "Cache": BF1942 keeps its own cache\ beside the exe, and Windows
    // paths are case-insensitive, so that name collides with the game's.
    _snprintf_s(g_cacheDir, sizeof(g_cacheDir), _TRUNCATE, "%s\\RadioCache", g_dllDir);
    CreateDirectoryA(g_cacheDir, NULL);

    // Start every session empty. Anything left behind is from a previous run
    // and by the round-scoped rule has no business surviving.
    g_cacheCount = 0;
    memset(g_cache, 0, sizeof(g_cache));
    Cache_Clear();

    g_cacheReady = true;
    Log("cache: %s (limit %d MB)", g_cacheDir, g_cfg.transferCacheMb);
    return true;
}

bool Cache_Find(unsigned __int64 hash, char* pathOut, int cap)
{
    for (int i = 0; i < g_cacheCount; i++) {
        if (g_cache[i].hash != hash) continue;
        g_cache[i].lastUsed = GetTickCount();
        if (pathOut) strncpy_s(pathOut, cap, g_cache[i].file, _TRUNCATE);
        return true;
    }
    return false;
}

// Throws out least-recently-used entries until `need` more bytes will fit.
static void CacheEvictFor(unsigned need)
{
    const unsigned cap = (unsigned)g_cfg.transferCacheMb * 1024u * 1024u;

    while (g_cacheCount > 0 && Cache_Bytes() + need > cap) {
        int oldest = 0;
        for (int i = 1; i < g_cacheCount; i++)
            if (g_cache[i].lastUsed < g_cache[oldest].lastUsed) oldest = i;

        DeleteFileA(g_cache[oldest].file);
        Log("cache: evicted %s to make room", g_cache[oldest].file);
        g_cache[oldest] = g_cache[--g_cacheCount];
    }
}

// ---------------------------------------------------------------- receiving

struct Download {
    bool  active;
    unsigned clientId;
    unsigned __int64 hash;
    unsigned size, chunks, format;
    unsigned char* buf;
    unsigned char* got;        // one byte per chunk; simpler than a bitmap and
    unsigned received;         // the counts here are in the thousands, not millions
    DWORD lastChunk, lastRequest;
    int   rounds;
};

static Download g_dl;

static void DownloadReset()
{
    if (g_dl.buf) free(g_dl.buf);
    if (g_dl.got) free(g_dl.got);
    memset(&g_dl, 0, sizeof(g_dl));
}

bool Transfer_Busy() { return g_dl.active; }

unsigned __int64 Transfer_ActiveHash() { return g_dl.active ? g_dl.hash : 0; }

int Transfer_ProgressPct()
{
    if (!g_dl.active || g_dl.chunks == 0) return 0;
    return (int)(g_dl.received * 100 / g_dl.chunks);
}

// Someone is offering a file. We want it if we do not already have it, are not
// already fetching something, and it is not absurdly large.
void Transfer_HandleOffer(unsigned clientId, unsigned __int64 hash,
                          unsigned size, unsigned chunks, unsigned format)
{
    if (!g_cfg.transferEnabled || !g_cacheReady) return;
    if (g_dl.active) return;                       // one at a time, on purpose
    if (size == 0 || size > BFR_MAX_FILE) return;
    if (format >= BFR_FMT_COUNT) return;
    if (Radio_FindByHash(hash, NULL, NULL)) return;   // already in the library
    if (Cache_Find(hash, NULL, 0)) return;            // already cached

    DownloadReset();
    g_dl.buf = (unsigned char*)malloc(size);
    g_dl.got = (unsigned char*)calloc(chunks, 1);
    if (!g_dl.buf || !g_dl.got) { DownloadReset(); return; }

    g_dl.active   = true;
    g_dl.clientId = clientId;
    g_dl.hash     = hash;
    g_dl.size     = size;
    g_dl.chunks   = chunks;
    g_dl.format   = format;
    g_dl.lastChunk = g_dl.lastRequest = GetTickCount();

    Log("transfer: fetching %016llX (%u KB, %u chunks)", hash, size / 1024, chunks);
    Net_SendRequest(clientId, hash, 0, (unsigned short)(chunks > 65535 ? 65535 : chunks));
}

void Transfer_HandleChunk(unsigned __int64 hash, unsigned index,
                          const void* data, unsigned bytes)
{
    if (!g_dl.active || hash != g_dl.hash) return;
    if (index >= g_dl.chunks) return;
    if (g_dl.got[index]) return;                    // duplicate

    const unsigned off = index * BFR_CHUNK_BYTES;
    if (off >= g_dl.size) return;

    // Never write past the buffer even if the sender miscounts the tail.
    unsigned room = g_dl.size - off;
    if (bytes > room) bytes = room;
    if (bytes > BFR_CHUNK_BYTES) return;

    memcpy(g_dl.buf + off, data, bytes);
    g_dl.got[index] = 1;
    g_dl.received++;
    g_dl.lastChunk = GetTickCount();
}

// The file arrived. Hash it ourselves and only keep it if it is what was
// advertised -- this is the step that stops a chunk stream quietly becoming a
// different file than the one whose identity everyone agreed on.
static void DownloadComplete()
{
    char path[MAX_PATH];
    CachePath(g_dl.hash, g_dl.format, path, sizeof(path));

    CacheEvictFor(g_dl.size);

    FILE* f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) {
        Log("transfer: could not write %s", path);
        DownloadReset();
        return;
    }
    fwrite(g_dl.buf, 1, g_dl.size, f);
    fclose(f);

    const unsigned __int64 actual = Radio_HashFile(path);
    if (actual != g_dl.hash) {
        Log("transfer: %016llX hashed as %016llX on arrival -- discarded",
            g_dl.hash, actual);
        DeleteFileA(path);
        DownloadReset();
        return;
    }

    if (g_cacheCount < CACHE_MAX_ENTRIES) {
        CacheEntry* e = &g_cache[g_cacheCount++];
        e->hash = g_dl.hash;
        e->size = g_dl.size;
        e->lastUsed = GetTickCount();
        strncpy_s(e->file, sizeof(e->file), path, _TRUNCATE);
    }

    Log("transfer: %016llX complete and verified (%u KB, cache now %u MB)",
        g_dl.hash, g_dl.size / 1024, Cache_Bytes() / (1024 * 1024));
    DownloadReset();
}

// Chases whatever did not arrive. Called from the tick.
void Transfer_Tick()
{
    if (!g_dl.active) return;

    const DWORD now = GetTickCount();

    if (g_dl.received >= g_dl.chunks) { DownloadComplete(); return; }

    // Give up if the far end has gone quiet for good.
    if (now - g_dl.lastChunk > 20000) {
        Log("transfer: %016llX stalled at %d%% -- giving up",
            g_dl.hash, Transfer_ProgressPct());
        DownloadReset();
        return;
    }

    // Once the push has gone quiet for a moment, ask again for the gaps.
    if (now - g_dl.lastChunk < 1200) return;
    if (now - g_dl.lastRequest < 1500) return;
    g_dl.lastRequest = now;

    if (++g_dl.rounds > 12) {
        Log("transfer: %016llX still incomplete after %d rounds -- giving up",
            g_dl.hash, g_dl.rounds);
        DownloadReset();
        return;
    }

    // Ask for runs of missing chunks rather than one message each.
    int asked = 0;
    unsigned i = 0;
    while (i < g_dl.chunks && asked < 16) {
        if (g_dl.got[i]) { i++; continue; }
        unsigned start = i;
        while (i < g_dl.chunks && !g_dl.got[i]) i++;
        Net_SendRequest(g_dl.clientId, g_dl.hash, start,
                        (unsigned short)((i - start) > 65535 ? 65535 : (i - start)));
        asked++;
    }
    Log("transfer: %016llX at %d%%, re-requested %d gap(s)",
        g_dl.hash, Transfer_ProgressPct(), asked);
}

// ---------------------------------------------------------------- sending

struct Upload {
    bool  active;
    unsigned clientId;
    unsigned __int64 hash;
    unsigned next, end;
};

static Upload g_up[UPLOAD_SLOTS];
static char   g_offerPath[MAX_PATH] = {0};
static unsigned __int64 g_offerHash = 0;
static unsigned g_offerSize = 0;
static int      g_offerFormat = 0;
static DWORD    g_lastOffer = 0;
static DWORD    g_lastChunkSend = 0;

static int FormatFromPath(const char* path)
{
    const char* dot = strrchr(path, '.');
    if (!dot) return -1;
    if (_stricmp(dot, ".mp3")  == 0) return BFR_FMT_MP3;
    if (_stricmp(dot, ".wav")  == 0) return BFR_FMT_WAV;
    if (_stricmp(dot, ".flac") == 0) return BFR_FMT_FLAC;
    return -1;
}

// Called when we start playing something, so listeners who lack it can ask.
void Transfer_SetCurrent(unsigned __int64 hash, const char* path)
{
    g_offerHash = 0;
    g_offerPath[0] = 0;
    if (!g_cfg.transferEnabled || !path || !hash) return;

    const int fmt = FormatFromPath(path);
    if (fmt < 0) return;

    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size;
    const bool ok = GetFileSizeEx(h, &size) != 0;
    CloseHandle(h);
    if (!ok || size.QuadPart <= 0 || size.QuadPart > (LONGLONG)BFR_MAX_FILE) return;

    g_offerHash   = hash;
    g_offerSize   = (unsigned)size.QuadPart;
    g_offerFormat = fmt;
    g_lastOffer   = 0;                 // offer promptly
    strncpy_s(g_offerPath, sizeof(g_offerPath), path, _TRUNCATE);

    for (int i = 0; i < UPLOAD_SLOTS; i++) g_up[i].active = false;
}

unsigned Transfer_OfferChunks()
{
    return g_offerSize ? (g_offerSize + BFR_CHUNK_BYTES - 1) / BFR_CHUNK_BYTES : 0;
}

void Transfer_HandleRequest(unsigned clientId, unsigned __int64 hash,
                            unsigned first, unsigned count)
{
    if (!g_offerHash || hash != g_offerHash) return;

    const unsigned total = Transfer_OfferChunks();
    if (first >= total) return;
    if (count == 0 || first + count > total) count = total - first;

    // One slot per requester; a repeat request replaces the old range.
    Upload* slot = NULL;
    for (int i = 0; i < UPLOAD_SLOTS; i++)
        if (g_up[i].active && g_up[i].clientId == clientId) { slot = &g_up[i]; break; }
    if (!slot)
        for (int i = 0; i < UPLOAD_SLOTS; i++)
            if (!g_up[i].active) { slot = &g_up[i]; break; }
    if (!slot) return;

    slot->active   = true;
    slot->clientId = clientId;
    slot->hash     = hash;
    slot->next     = first;
    slot->end      = first + count;
}

// Pushes chunks at the configured rate. Throttled by wall clock rather than by
// however often the game happens to render, so the transfer takes the same time
// whatever the frame rate is doing.
void Transfer_Pump(void (*emit)(unsigned targetClientId, const void* pkt, int len))
{
    if (!g_offerHash || !emit) return;

    const DWORD now = GetTickCount();

    // Re-offer periodically: people arrive mid-song, and an offer they never
    // heard is a transfer that never starts.
    if (now - g_lastOffer > 4000) {
        g_lastOffer = now;
        Net_SendOffer(g_offerHash, g_offerSize, Transfer_OfferChunks(), g_offerFormat);
    }

    const int bytesPerSec = g_cfg.transferKbps * 1000 / 8;
    const int chunksPerSec = bytesPerSec / BFR_CHUNK_BYTES;
    if (chunksPerSec <= 0) return;

    if (!g_lastChunkSend) g_lastChunkSend = now;
    const DWORD elapsed = now - g_lastChunkSend;
    int budget = (int)((elapsed * chunksPerSec) / 1000);
    if (budget <= 0) return;
    if (budget > 64) budget = 64;              // a frame hitch must not burst
    g_lastChunkSend = now;

    FILE* f = NULL;
    if (fopen_s(&f, g_offerPath, "rb") != 0 || !f) return;

    while (budget > 0) {
        Upload* slot = NULL;
        for (int i = 0; i < UPLOAD_SLOTS; i++)
            if (g_up[i].active && g_up[i].next < g_up[i].end) { slot = &g_up[i]; break; }
        if (!slot) break;

        unsigned char pkt[sizeof(bfr_file_chunk) + BFR_CHUNK_BYTES];
        bfr_file_chunk* c = (bfr_file_chunk*)pkt;
        memset(c, 0, sizeof(*c));

        const unsigned off = slot->next * BFR_CHUNK_BYTES;
        unsigned want = g_offerSize - off;
        if (want > BFR_CHUNK_BYTES) want = BFR_CHUNK_BYTES;

        if (fseek(f, (long)off, SEEK_SET) != 0) break;
        const size_t got = fread(pkt + sizeof(bfr_file_chunk), 1, want, f);
        if (got == 0) break;

        c->hdr.magic   = BFR_MAGIC;
        c->hdr.version = BFR_VERSION;
        c->hdr.type    = BFR_MSG_CHUNK;
        c->hdr.length  = (bfr_u16)(sizeof(bfr_file_chunk) + got);
        c->targetClientId = slot->clientId;
        c->hash  = g_offerHash;
        c->index = slot->next;
        c->bytes = (bfr_u16)got;

        emit(slot->clientId, pkt, (int)c->hdr.length);

        slot->next++;
        if (slot->next >= slot->end) slot->active = false;
        budget--;
    }
    fclose(f);
}

// ---------------------------------------------------------------- self-test

extern "C" __declspec(dllexport) int BF42Radio_SelfTestCache(
    const char* srcPath, unsigned __int64* outHash, int* outCount, unsigned* outBytes)
{
    if (!g_cacheReady && !Cache_Init()) return -1;
    Cache_Clear();

    // Push a real file through the store-and-verify path.
    FILE* f = NULL;
    if (fopen_s(&f, srcPath, "rb") != 0 || !f) return -2;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || (unsigned)size > BFR_MAX_FILE) { fclose(f); return -3; }

    unsigned char* buf = (unsigned char*)malloc(size);
    if (!buf) { fclose(f); return -4; }
    fread(buf, 1, size, f);
    fclose(f);

    const unsigned __int64 hash = Radio_HashFile(srcPath);
    if (outHash) *outHash = hash;

    DownloadReset();
    g_dl.active = true;
    g_dl.hash = hash;
    g_dl.size = (unsigned)size;
    g_dl.chunks = 1;
    g_dl.format = (unsigned)FormatFromPath(srcPath);
    g_dl.buf = buf;
    g_dl.got = (unsigned char*)calloc(1, 1);
    g_dl.received = 1;
    DownloadComplete();

    if (outCount) *outCount = Cache_Count();
    if (outBytes) *outBytes = Cache_Bytes();

    char found[MAX_PATH];
    return Cache_Find(hash, found, sizeof(found)) ? 1 : 0;
}

// Stores a file under a hash that does NOT match its contents, which must be
// rejected -- that check is the only thing keeping a chunk stream honest.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestCacheReject(const char* srcPath)
{
    if (!g_cacheReady && !Cache_Init()) return -1;
    Cache_Clear();

    FILE* f = NULL;
    if (fopen_s(&f, srcPath, "rb") != 0 || !f) return -2;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* buf = (unsigned char*)malloc(size > 0 ? size : 1);
    if (!buf) { fclose(f); return -3; }
    fread(buf, 1, size, f);
    fclose(f);

    DownloadReset();
    g_dl.active = true;
    g_dl.hash = 0xBADC0FFEE0DDF00DULL;      // a lie
    g_dl.size = (unsigned)size;
    g_dl.chunks = 1;
    g_dl.format = BFR_FMT_MP3;
    g_dl.buf = buf;
    g_dl.got = (unsigned char*)calloc(1, 1);
    g_dl.received = 1;
    DownloadComplete();

    return Cache_Count() == 0 ? 1 : 0;      // must have been thrown away
}

extern "C" __declspec(dllexport) void BF42Radio_SelfTestCacheClear() { Cache_Clear(); }
