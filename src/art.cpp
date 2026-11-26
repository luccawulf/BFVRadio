// Album art: decode it, shrink it, and hand it round.
//
// The pipeline is deliberately lopsided. The player whose track it is does all
// the expensive work exactly once -- decode whatever the file had (a 1000x1000
// JPEG is normal), box-filter it down to ArtSize, re-encode it small -- and
// what goes on the wire and into everyone else's decoder is a few kilobytes.
// Listeners never touch the original, so the cost does not grow with how many
// radios are within earshot.
//
// None of it happens on the render thread. Decoding a full-size cover is tens
// of milliseconds, and a track change is exactly the moment a dropped frame
// would be noticed, so the work is queued to a worker and picked up whenever it
// is ready.
//
// stb is vendored beside miniaudio and libopus, and only the two decoders we
// actually need are compiled in -- JPEG and PNG are what tagging software
// writes, and pulling in the rest would be a few hundred kilobytes of decoder
// for formats no one embeds.

#include "common.h"
#include "protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO           // we always have the bytes in memory already
#define STBI_NO_FAILURE_STRINGS
#define STBI_ASSERT(x)          ((void)0)
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#define STBIW_ASSERT(x)         ((void)0)
#include "stb_image_write.h"

// ---------------------------------------------------------------- scaling

// Box filter. Bilinear would be marginally sharper on photographic covers, but
// album art is full of text and hard edges and a box average is what keeps a
// 1000px cover legible at 256 -- point sampling turns small lettering to mush.
static unsigned char* Downscale(const unsigned char* src, int sw, int sh,
                                int dw, int dh)
{
    unsigned char* dst = (unsigned char*)malloc((size_t)dw * dh * 4);
    if (!dst) return NULL;

    for (int y = 0; y < dh; y++) {
        const int y0 = (int)((long long)y       * sh / dh);
        int       y1 = (int)((long long)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;

        for (int x = 0; x < dw; x++) {
            const int x0 = (int)((long long)x       * sw / dw);
            int       x1 = (int)((long long)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;

            unsigned r = 0, g = 0, b = 0, a = 0, n = 0;
            for (int sy = y0; sy < y1 && sy < sh; sy++) {
                const unsigned char* row = src + ((size_t)sy * sw + x0) * 4;
                for (int sx = x0; sx < x1 && sx < sw; sx++) {
                    r += row[0]; g += row[1]; b += row[2]; a += row[3];
                    row += 4;
                    n++;
                }
            }
            if (!n) n = 1;
            unsigned char* o = dst + ((size_t)y * dw + x) * 4;
            o[0] = (unsigned char)(r / n);
            o[1] = (unsigned char)(g / n);
            o[2] = (unsigned char)(b / n);
            o[3] = (unsigned char)(a / n);
        }
    }
    return dst;
}

// ---------------------------------------------------------------- decode

bool Art_Decode(const unsigned char* bytes, unsigned len, int maxEdge,
                ArtImage* out)
{
    if (!bytes || !len || !out) return false;
    memset(out, 0, sizeof(*out));
    if (maxEdge < 16)  maxEdge = 16;
    if (maxEdge > ART_MAX_EDGE) maxEdge = ART_MAX_EDGE;

    int w = 0, h = 0, comp = 0;
    unsigned char* rgba = stbi_load_from_memory(bytes, (int)len, &w, &h, &comp, 4);
    if (!rgba) return false;
    if (w <= 0 || h <= 0) { stbi_image_free(rgba); return false; }

    // Square it off by the longest edge so a non-square cover keeps its aspect
    // ratio rather than being stretched into the panel.
    int dw = w, dh = h;
    if (w > maxEdge || h > maxEdge) {
        if (w >= h) { dw = maxEdge; dh = (int)((long long)h * maxEdge / w); }
        else        { dh = maxEdge; dw = (int)((long long)w * maxEdge / h); }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }

    unsigned char* pixels;
    if (dw == w && dh == h) {
        pixels = (unsigned char*)malloc((size_t)w * h * 4);
        if (pixels) memcpy(pixels, rgba, (size_t)w * h * 4);
    } else {
        pixels = Downscale(rgba, w, h, dw, dh);
    }
    stbi_image_free(rgba);
    if (!pixels) return false;

    out->pixels = pixels;
    out->w = dw;
    out->h = dh;
    return true;
}

void Art_Free(ArtImage* img)
{
    if (!img) return;
    if (img->pixels) free(img->pixels);
    memset(img, 0, sizeof(*img));
}

// ---------------------------------------------------------------- encode

struct WriteCtx { unsigned char* buf; unsigned len; unsigned cap; bool failed; };

static void WriteChunk(void* ctx, void* data, int size)
{
    WriteCtx* w = (WriteCtx*)ctx;
    if (w->failed || size <= 0) return;
    if (w->len + (unsigned)size > w->cap) { w->failed = true; return; }
    memcpy(w->buf + w->len, data, (size_t)size);
    w->len += (unsigned)size;
}

// RGBA in, JPEG out. JPEG rather than PNG because these are photographs of
// album covers, where PNG is several times larger for no visible gain -- and
// the whole point of the exercise is that this fits in a handful of datagrams.
bool Art_EncodeJpeg(const ArtImage* img, int quality,
                    unsigned char** out, unsigned* outLen)
{
    if (!img || !img->pixels || !out || !outLen) return false;
    if (quality < 30)  quality = 30;
    if (quality > 95)  quality = 95;

    // Generous: a 256x256 cover at q85 lands around 14 KB, and the cap below
    // is what stops a pathological image being sent at all.
    const unsigned cap = ART_MAX_WIRE_BYTES;
    WriteCtx ctx;
    ctx.buf = (unsigned char*)malloc(cap);
    ctx.len = 0;
    ctx.cap = cap;
    ctx.failed = false;
    if (!ctx.buf) return false;

    // stb wants RGB or RGBA; alpha is dropped by the JPEG writer, which is
    // correct -- album art has no transparency worth keeping.
    const int ok = stbi_write_jpg_to_func(WriteChunk, &ctx, img->w, img->h, 4,
                                          img->pixels, quality);
    if (!ok || ctx.failed || ctx.len == 0) {
        free(ctx.buf);
        return false;
    }

    *out = ctx.buf;
    *outLen = ctx.len;
    return true;
}

void Art_FreeEncoded(unsigned char* p) { if (p) free(p); }

// ---------------------------------------------------------------- upload order
//
// stb decodes to bytes in R,G,B,A order. Direct3D's A8R8G8B8 is a DWORD
// 0xAARRGGBB, which on a little-endian machine is B,G,R,A in memory -- so a
// straight upload swaps red and blue.
//
// The glyph cache never showed this because text is pure white and the swap is
// invisible when R, G and B are equal. Album art shows it at once, and only on
// covers where red and blue actually differ, which is why it looked
// intermittent rather than broken.
//
// The swap is done HERE rather than in Art_Decode because ArtImage is also what
// gets handed to the JPEG encoder, and stb_image_write expects the same R,G,B,A
// order it decodes to. Swapping earlier would put wrong colours on the wire and
// leave a receiver to swap them back by luck.
bool Art_ToTexturePixels(const ArtImage* img, unsigned char** out)
{
    if (!img || !img->pixels || !out) return false;
    const size_t n = (size_t)img->w * img->h;
    unsigned char* dst = (unsigned char*)malloc(n * 4);
    if (!dst) return false;

    const unsigned char* src = img->pixels;
    for (size_t i = 0; i < n; i++) {
        dst[i * 4 + 0] = src[i * 4 + 2];   // B
        dst[i * 4 + 1] = src[i * 4 + 1];   // G
        dst[i * 4 + 2] = src[i * 4 + 0];   // R
        dst[i * 4 + 3] = src[i * 4 + 3];   // A
    }
    *out = dst;
    return true;
}


// ---------------------------------------------------------------- transport
//
// Sending: the file's cover is read, decoded, shrunk and re-encoded ONCE per
// track, on a worker thread -- a full-size JPEG is tens of milliseconds and a
// track change is exactly when a dropped frame would be noticed. The small
// result is then broadcast in 1024-byte pieces, repeated slowly for as long as
// the track plays.
//
// Repeating rather than answering requests is deliberate. At ~16 KB a cover the
// whole image costs less than a second of Opus, so re-sending it every few
// seconds is cheaper than the machinery to track who has what and retransmit
// the pieces they missed. It also means someone who drives into earshot midway
// through a song gets the art without having to ask for it.
//
// Receiving: pieces are reassembled per sender, and a completed image is
// decoded once and kept in a small cache keyed by TRACK HASH -- not by sender.
// Two people playing the same song share one entry, and driving out of range
// and back does not re-fetch anything.

#define ART_SEND_REPEAT_MS   6000    // re-broadcast interval while playing
#define ART_CACHE_SLOTS      8
#define ART_RECV_SLOTS       4

// -------- outgoing

static CRITICAL_SECTION g_artLock;
static bool             g_artLockReady = false;

static unsigned __int64 g_sendHash = 0;      // track the blob belongs to
static unsigned char*   g_sendBlob = NULL;   // encoded JPEG, ready to chunk
static unsigned         g_sendLen  = 0;
static volatile LONG    g_sendReady = 0;

// What the worker was last asked to prepare. Compared under the lock so a
// second track change while the first is still decoding simply supersedes it.
static char             g_wantPath[MAX_PATH] = {0};
static unsigned __int64 g_wantHash = 0;
static volatile LONG    g_workerBusy = 0;

static DWORD g_lastArtSend = 0;

// Defined with the receive cache below. Our own cover goes in it too -- the
// panel reads from one place regardless of whether the art came off our disk
// or off the wire.
static void CacheStore(unsigned __int64 hash, ArtImage* img);

// Created on first use rather than on first SEND.
//
// It used to be initialised only inside Art_SetCurrent, so until this client
// played a track of its own every lock here was a silent no-op -- including the
// ones guarding the cache that INCOMING covers are written into. Nothing raced
// in that window today, because the only other thread is started by the very
// function that created the lock, but the whole point of a lock that quietly
// does nothing is that you cannot see when that stops being true. One reordered
// call and it becomes a free-while-reading with no symptom until later.
static INIT_ONCE g_artLockOnce = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK ArtLockInit(PINIT_ONCE, PVOID, PVOID*)
{
    InitializeCriticalSection(&g_artLock);
    g_artLockReady = true;
    return TRUE;
}

static void ArtLock()
{
    InitOnceExecuteOnce(&g_artLockOnce, ArtLockInit, NULL, NULL);
    EnterCriticalSection(&g_artLock);
}
static void ArtUnlock() { LeaveCriticalSection(&g_artLock); }

// Worker threads carry their own handler.
//
// The frame tick and the overlay have been guarded for a long time, so a fault
// in either says so in the log and the game carries on. Nothing else did. A
// fault on one of these threads takes the process out instantly and writes
// nothing at all -- which is precisely the shape of a crash we could not
// diagnose: a log that simply stops mid-sentence, on a machine we cannot reach.
//
// Catching it does not make the bug go away. It turns "it just closed" into a
// line naming the thread and the fault code, which is the difference between
// guessing and knowing.
static DWORD ArtWorkerBody();

static DWORD WINAPI ArtWorker(LPVOID)
{
    __try { return ArtWorkerBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("EXCEPTION 0x%08X on the album-art worker thread -- covers may stop "
            "updating; everything else keeps running", GetExceptionCode());
        InterlockedExchange(&g_workerBusy, 0);
    }
    return 0;
}

static DWORD ArtWorkerBody()
{
    for (;;) {
        char path[MAX_PATH];
        unsigned __int64 hash;

        ArtLock();
        strncpy_s(path, sizeof(path), g_wantPath, _TRUNCATE);
        hash = g_wantHash;
        ArtUnlock();

        if (!hash || !path[0]) break;

        unsigned char* raw = NULL;
        unsigned rawLen = 0;
        unsigned char* jpg = NULL;
        unsigned jpgLen = 0;

        // Say where we got to, not just that we arrived.
        //
        // This used to log only on success, so a worker that died partway
        // through left NO line at all -- indistinguishable from one that never
        // started. That is precisely the hole a crash report fell into: two
        // logs ending right after a track began, with nothing to say whether
        // the cover had been read, decoded, re-encoded, or never touched.
        //
        // Three stages, one line each, because they fail for completely
        // different reasons: reading tags is OUR parser on a file of unknown
        // provenance, decoding is stb on bytes somebody else embedded, and
        // encoding is stb again on a bitmap whose size we chose.
        Log("art: reading cover from %s", path);

        ArtImage mine;
        memset(&mine, 0, sizeof(mine));
        if (Tags_ReadArtwork(path, &raw, &rawLen)) {
            Log("art: got %u tagged byte(s), decoding", rawLen);
            if (Art_Decode(raw, rawLen, g_cfg.uiArtSize, &mine)) {
                Log("art: decoded %dx%d, encoding for the wire", mine.w, mine.h);
                if (!Art_EncodeJpeg(&mine, 85, &jpg, &jpgLen)) { jpg = NULL; jpgLen = 0; }
            } else {
                Log("art: no usable image in that file's tags");
            }
            Tags_FreeArtwork(raw);
        } else {
            Log("art: no cover embedded in that file");
        }

        ArtLock();
        // Cache our own before anything else, so the panel shows it whether or
        // not the encode for the wire succeeded.
        if (mine.pixels && hash == g_wantHash) CacheStore(hash, &mine);
        Art_Free(&mine);
        // Only publish if the track has not moved on while we were working.
        if (hash == g_wantHash) {
            if (g_sendBlob) free(g_sendBlob);
            g_sendBlob = jpg;
            g_sendLen  = jpgLen;
            g_sendHash = jpg ? hash : 0;
            InterlockedExchange(&g_sendReady, jpg ? 1 : 0);
            g_lastArtSend = 0;                 // send the first copy immediately
            jpg = NULL;
            if (g_sendBlob)
                Log("art: %u bytes ready for %016llX", g_sendLen, hash);
        }
        ArtUnlock();
        if (jpg) Art_FreeEncoded(jpg);
        break;
    }
    InterlockedExchange(&g_workerBusy, 0);
    return 0;
}

void Art_SetCurrent(unsigned __int64 hash, const char* path)
{
    if (!g_artLockReady) {
        ArtLock();                 // creates it if nobody has yet
        ArtUnlock();
    }

    ArtLock();
    if (hash == g_wantHash) { ArtUnlock(); return; }     // same track, nothing to do
    g_wantHash = hash;
    strncpy_s(g_wantPath, sizeof(g_wantPath), path ? path : "", _TRUNCATE);
    if (g_sendBlob) { free(g_sendBlob); g_sendBlob = NULL; }
    g_sendLen = 0;
    g_sendHash = 0;
    InterlockedExchange(&g_sendReady, 0);
    ArtUnlock();

    if (!hash || !path || !*path) return;
    if (InterlockedCompareExchange(&g_workerBusy, 1, 0) != 0) return;   // one at a time

    DWORD tid = 0;
    HANDLE t = CreateThread(NULL, 0, ArtWorker, NULL, 0, &tid);
    if (t) CloseHandle(t);
    else   InterlockedExchange(&g_workerBusy, 0);
}

void Art_Pump(const float* pos)
{
    if (!g_cfg.uiArtEnabled || !g_sendReady) return;

    const DWORD now = GetTickCount();
    if (g_lastArtSend && (now - g_lastArtSend) < ART_SEND_REPEAT_MS) return;
    g_lastArtSend = now;

    ArtLock();
    if (g_sendBlob && g_sendLen) {
        const unsigned chunks = (g_sendLen + BFR_CHUNK_BYTES - 1) / BFR_CHUNK_BYTES;
        for (unsigned i = 0; i < chunks; i++) {
            const unsigned off = i * BFR_CHUNK_BYTES;
            unsigned n = g_sendLen - off;
            if (n > BFR_CHUNK_BYTES) n = BFR_CHUNK_BYTES;
            Net_SendArtChunk(g_sendHash, (unsigned char)i, (unsigned char)chunks,
                             (unsigned short)g_sendLen, g_sendBlob + off,
                             (unsigned short)n, pos);
        }
    }
    ArtUnlock();
}

// -------- incoming

struct RecvSlot {
    bool             busy;
    unsigned         clientId;
    unsigned __int64 hash;
    unsigned         total;
    unsigned char    chunks;
    unsigned char    got[BFR_ART_MAX_CHUNKS];
    unsigned         gotCount;
    unsigned char*   buf;
    DWORD            started;
};

struct CacheSlot {
    bool             used;
    unsigned __int64 hash;
    ArtImage         img;
    DWORD            lastUsed;
};

static RecvSlot  g_recv[ART_RECV_SLOTS];
static CacheSlot g_cache[ART_CACHE_SLOTS];

// Both the worker thread and the receive path write here, and the render thread
// reads through Art_CopyForTexture, so every entry point takes the same lock.
// Without it an
// eviction could free pixels the overlay is uploading.
static CacheSlot* CacheFind(unsigned __int64 hash)
{
    for (int i = 0; i < ART_CACHE_SLOTS; i++)
        if (g_cache[i].used && g_cache[i].hash == hash) return &g_cache[i];
    return NULL;
}

static void CacheStore(unsigned __int64 hash, ArtImage* img)
{
    CacheSlot* slot = CacheFind(hash);
    if (!slot) {
        for (int i = 0; i < ART_CACHE_SLOTS; i++)
            if (!g_cache[i].used) { slot = &g_cache[i]; break; }
    }
    if (!slot) {
        // Evict the least recently looked at. Eight covers is plenty: the panel
        // shows one at a time and a round rarely cycles more than a handful.
        DWORD oldest = 0xFFFFFFFF;
        slot = &g_cache[0];
        for (int i = 0; i < ART_CACHE_SLOTS; i++)
            if (g_cache[i].lastUsed < oldest) { oldest = g_cache[i].lastUsed; slot = &g_cache[i]; }
    }
    if (slot->used) Art_Free(&slot->img);
    slot->used = true;
    slot->hash = hash;
    slot->img = *img;
    slot->lastUsed = GetTickCount();
    memset(img, 0, sizeof(*img));      // the cache owns the pixels now
}

bool Art_Have(unsigned __int64 hash)
{
    if (!hash) return false;
    ArtLock();
    const bool have = CacheFind(hash) != NULL;
    ArtUnlock();
    return have;
}

// A cover, copied out for upload, in the caller's own buffer.
//
// This used to hand back a pointer INTO the cache -- "safe because eviction only
// happens under the lock" -- which was the wrong invariant. The lock protected
// finding the slot, not using its contents: the caller then read w, h and
// w*h*4 bytes of pixels with no lock at all, while the art worker thread was
// free to Art_Free that very buffer and swap in a different one with different
// dimensions. Two threads, one non-atomic three-field handover, and a memcpy in
// the middle of it.
//
// It is not exotic to hit. Play a song a nearby player is already playing: their
// cover arrives over the wire and lands in a slot, then your own worker finishes
// decoding your local copy of the same cover at a different size and overwrites
// that slot -- while the overlay is uploading it.
//
// So the copy happens here, under the lock, and the caller owns what it gets
// back. One extra memcpy of at most 256 KB, once per cover per device reset,
// against a use-after-free on the render thread.
//
// Returns false when there is no art for that hash. Free with Art_FreeEncoded.
bool Art_CopyForTexture(unsigned __int64 hash, unsigned char** outBgra,
                        int* outW, int* outH)
{
    if (outBgra) *outBgra = NULL;
    if (outW) *outW = 0;
    if (outH) *outH = 0;
    if (!hash || !outBgra) return false;

    ArtLock();
    CacheSlot* s = CacheFind(hash);
    bool ok = false;
    if (s && s->img.pixels) {
        s->lastUsed = GetTickCount();
        ok = Art_ToTexturePixels(&s->img, outBgra);
        if (ok) {
            if (outW) *outW = s->img.w;
            if (outH) *outH = s->img.h;
        }
    }
    ArtUnlock();
    return ok;
}

// Just the dimensions, for a caller that already holds the uploaded texture.
bool Art_Size(unsigned __int64 hash, int* outW, int* outH)
{
    if (!hash) return false;
    ArtLock();
    const CacheSlot* s = CacheFind(hash);
    if (s) {
        if (outW) *outW = s->img.w;
        if (outH) *outH = s->img.h;
    }
    const bool have = s != NULL;
    ArtUnlock();
    return have;
}

static void RecvReset(RecvSlot* r)
{
    if (r->buf) free(r->buf);
    memset(r, 0, sizeof(*r));
}

void Art_OnChunk(unsigned clientId, unsigned __int64 hash, unsigned char index,
                 unsigned char chunks, unsigned short total,
                 const void* data, unsigned short bytes)
{
    if (!g_cfg.uiArtEnabled) return;
    if (!hash || !chunks || chunks > BFR_ART_MAX_CHUNKS) return;
    if (index >= chunks || !bytes || bytes > BFR_CHUNK_BYTES) return;
    if (!total || total > BFR_ART_MAX_BYTES) return;
    if (Art_Have(hash)) return;                  // already decoded and cached

    RecvSlot* r = NULL;
    for (int i = 0; i < ART_RECV_SLOTS; i++)
        if (g_recv[i].busy && g_recv[i].hash == hash) { r = &g_recv[i]; break; }

    if (!r) {
        for (int i = 0; i < ART_RECV_SLOTS; i++)
            if (!g_recv[i].busy) { r = &g_recv[i]; break; }
        if (!r) {
            // All busy: drop the stalest, since a repeat is coming anyway.
            DWORD oldest = 0xFFFFFFFF;
            r = &g_recv[0];
            for (int i = 0; i < ART_RECV_SLOTS; i++)
                if (g_recv[i].started < oldest) { oldest = g_recv[i].started; r = &g_recv[i]; }
            RecvReset(r);
        }
        r->busy = true;
        r->clientId = clientId;
        r->hash = hash;
        r->total = total;
        r->chunks = chunks;
        r->started = GetTickCount();
        r->buf = (unsigned char*)malloc(total);
        if (!r->buf) { RecvReset(r); return; }
    }

    // A sender that changes its mind mid-image starts the reassembly over
    // rather than mixing two covers together.
    if (r->total != total || r->chunks != chunks) {
        const unsigned __int64 h = hash;
        RecvReset(r);
        r->busy = true; r->clientId = clientId; r->hash = h;
        r->total = total; r->chunks = chunks; r->started = GetTickCount();
        r->buf = (unsigned char*)malloc(total);
        if (!r->buf) { RecvReset(r); return; }
    }

    const unsigned off = (unsigned)index * BFR_CHUNK_BYTES;
    if (off >= r->total) return;
    unsigned n = bytes;
    if (off + n > r->total) n = r->total - off;
    if (r->got[index]) return;                   // duplicate from a repeat

    memcpy(r->buf + off, data, n);
    r->got[index] = 1;
    r->gotCount++;

    if (r->gotCount < r->chunks) return;

    ArtImage img;
    if (Art_Decode(r->buf, r->total, g_cfg.uiArtSize, &img)) {
        ArtLock();
        CacheStore(r->hash, &img);
        ArtUnlock();
        Log("art: received %u bytes for %016llX", r->total, r->hash);
    }
    RecvReset(r);
}

void Art_Reset()
{
    ArtLock();
    for (int i = 0; i < ART_RECV_SLOTS; i++) RecvReset(&g_recv[i]);
    // Under the lock. This freed every cached image while the render thread was
    // free to be copying one of them.
    for (int i = 0; i < ART_CACHE_SLOTS; i++) {
        if (g_cache[i].used) Art_Free(&g_cache[i].img);
        memset(&g_cache[i], 0, sizeof(g_cache[i]));
    }
    if (g_sendBlob) { free(g_sendBlob); g_sendBlob = NULL; }
    g_sendLen = 0;
    g_sendHash = 0;
    g_wantHash = 0;
    g_wantPath[0] = 0;
    InterlockedExchange(&g_sendReady, 0);
    ArtUnlock();
}

// Channel order, on a colour where getting it wrong is unmissable.
//
// The round-trip test above uses a gradient and passed happily while red and
// blue were swapped on upload -- a symmetric test cannot see an asymmetric bug.
// This one asks for pure red and checks the byte that reaches the texture is
// the one D3D reads as red.
//
// Returns 0 on success, or the offending byte layout as a negative code.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestArtChannels()
{
    ArtImage img;
    memset(&img, 0, sizeof(img));
    img.w = 2; img.h = 2;
    img.pixels = (unsigned char*)malloc(2 * 2 * 4);
    if (!img.pixels) return -1;

    for (int i = 0; i < 4; i++) {
        img.pixels[i * 4 + 0] = 200;   // R
        img.pixels[i * 4 + 1] = 60;    // G
        img.pixels[i * 4 + 2] = 10;    // B
        img.pixels[i * 4 + 3] = 255;   // A
    }

    unsigned char* bgra = NULL;
    const bool ok = Art_ToTexturePixels(&img, &bgra);
    Art_Free(&img);
    if (!ok || !bgra) return -2;

    // A8R8G8B8 is 0xAARRGGBB, so in memory: B, G, R, A.
    const int b = bgra[0], g = bgra[1], r = bgra[2], a = bgra[3];
    Art_FreeEncoded(bgra);

    if (b != 10)  return -3;    // blue is not where D3D expects blue
    if (g != 60)  return -4;
    if (r != 200) return -5;    // the swap this test exists for
    if (a != 255) return -6;
    return 0;
}

// ---------------------------------------------------------------- self-test

// Encode a gradient, decode it back, and check it survived at the size asked
// for. Proves the whole round trip -- stb compiled in with the right defines,
// the scaler, and the JPEG writer's callback plumbing -- without needing a
// real album cover in the repo.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestArtRoundTrip(int srcEdge,
                                                                    int maxEdge,
                                                                    int* outW,
                                                                    int* outH,
                                                                    int* outBytes)
{
    if (srcEdge < 8 || srcEdge > 2048) return -1;

    ArtImage src;
    memset(&src, 0, sizeof(src));
    src.w = srcEdge;
    src.h = srcEdge;
    src.pixels = (unsigned char*)malloc((size_t)srcEdge * srcEdge * 4);
    if (!src.pixels) return -2;
    for (int y = 0; y < srcEdge; y++) {
        for (int x = 0; x < srcEdge; x++) {
            unsigned char* p = src.pixels + ((size_t)y * srcEdge + x) * 4;
            p[0] = (unsigned char)(x * 255 / srcEdge);
            p[1] = (unsigned char)(y * 255 / srcEdge);
            p[2] = 128;
            p[3] = 255;
        }
    }

    unsigned char* jpg = NULL;
    unsigned jpgLen = 0;
    if (!Art_EncodeJpeg(&src, 85, &jpg, &jpgLen)) { Art_Free(&src); return -3; }
    Art_Free(&src);

    ArtImage back;
    const bool ok = Art_Decode(jpg, jpgLen, maxEdge, &back);
    if (outBytes) *outBytes = (int)jpgLen;
    Art_FreeEncoded(jpg);
    if (!ok) return -4;

    if (outW) *outW = back.w;
    if (outH) *outH = back.h;
    const int w = back.w, h = back.h;
    Art_Free(&back);

    if (w > maxEdge || h > maxEdge) return -5;      // scaler ignored the cap
    return 0;
}
