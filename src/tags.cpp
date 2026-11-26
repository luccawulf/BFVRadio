// Reading a song's real name out of the file, rather than showing a filename.
//
// "Initial D - Crazy Little Love (Instrumental).mp3" is what the disk calls it;
// ID3 usually knows it as an artist and a title, which is both shorter and more
// useful on a HUD panel that has to ellipsise anything long.
//
// ID3v2 first (it is what modern taggers write), then ID3v1 as a fallback, then
// the filename with its extension trimmed. Everything ends up forced to
// printable ASCII: the overlay renders through GDI into a fixed-width texture
// cache, and more importantly these strings go on the wire and onto other
// people's screens, so this is the same rule the network path follows.

#include "common.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// ID3v2 sizes are "syncsafe": 7 bits per byte, so the length can never contain
// a byte that looks like an MPEG frame sync.
static unsigned SyncSafe(const unsigned char* p)
{
    return ((unsigned)(p[0] & 0x7F) << 21) | ((unsigned)(p[1] & 0x7F) << 14)
         | ((unsigned)(p[2] & 0x7F) << 7)  |  (unsigned)(p[3] & 0x7F);
}

static unsigned BE32(const unsigned char* p)
{
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16)
         | ((unsigned)p[2] << 8)  |  (unsigned)p[3];
}

static void ToAscii(char* s, int cap)
{
    if (cap <= 0) return;
    s[cap - 1] = 0;
    for (int i = 0; i < cap - 1 && s[i]; i++)
        if (s[i] < 0x20 || (unsigned char)s[i] > 0x7E) s[i] = '?';

    // Trim trailing space, which taggers leave behind constantly.
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '?')) s[--n] = 0;
}

// One ID3v2 text frame. The first byte is an encoding marker, and the two
// UTF-16 forms are common enough that ignoring them would mean showing mojibake
// for a good share of real libraries.
static void CopyTextFrame(const unsigned char* data, unsigned len, char* out, int cap)
{
    if (cap <= 0) return;
    out[0] = 0;
    if (len < 1) return;

    const unsigned char enc = data[0];
    const unsigned char* p = data + 1;
    unsigned n = len - 1;

    if (enc == 1 || enc == 2) {
        // UTF-16, optionally with a BOM. We only want the ASCII range anyway,
        // so take every other byte from whichever end the BOM indicates.
        unsigned start = 0, stride = 2, hi = 1;
        if (enc == 1 && n >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE) { start = 2; hi = 1; }        // LE
            else if (p[0] == 0xFE && p[1] == 0xFF) { start = 3; hi = 0; }   // BE
            else start = 0;
        } else if (enc == 2) {
            start = 1;   // UTF-16BE without BOM: low byte is second
        }
        (void)hi;
        int o = 0;
        for (unsigned i = start; i < n && o < cap - 1; i += stride)
            out[o++] = (char)p[i];
        out[o] = 0;
    } else {
        // 0 = ISO-8859-1, 3 = UTF-8. Both are byte streams we can copy and
        // then flatten; anything outside ASCII becomes '?'.
        unsigned copy = (n < (unsigned)(cap - 1)) ? n : (unsigned)(cap - 1);
        memcpy(out, p, copy);
        out[copy] = 0;
    }
    ToAscii(out, cap);
}

// Returns true if it found anything usable.
static bool ReadId3v2(FILE* f, char* artist, int artistCap, char* title, int titleCap)
{
    unsigned char hdr[10];
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    if (fread(hdr, 1, 10, f) != 10) return false;
    if (memcmp(hdr, "ID3", 3) != 0) return false;

    const int major = hdr[3];
    if (major < 2 || major > 4) return false;

    unsigned tagSize = SyncSafe(hdr + 6);
    if (tagSize == 0 || tagSize > 4 * 1024 * 1024) return false;   // sanity

    unsigned char* buf = (unsigned char*)malloc(tagSize);
    if (!buf) return false;
    const size_t got = fread(buf, 1, tagSize, f);
    if (got == 0) { free(buf); return false; }
    tagSize = (unsigned)got;

    const int idLen   = (major == 2) ? 3 : 4;
    const int sizeLen = (major == 2) ? 3 : 4;
    const int frameHdr = idLen + sizeLen + ((major == 2) ? 0 : 2);

    bool found = false;
    unsigned off = 0;
    while (off + (unsigned)frameHdr <= tagSize) {
        const unsigned char* fr = buf + off;
        if (fr[0] == 0) break;                      // padding

        unsigned fsize;
        if (major == 2)      fsize = ((unsigned)fr[3] << 16) | ((unsigned)fr[4] << 8) | fr[5];
        else if (major == 4) fsize = SyncSafe(fr + 4);
        else                 fsize = BE32(fr + 4);

        // A frame that claims to run past the end of the tag is corrupt; stop
        // rather than reading into whatever follows.
        if (fsize == 0 || off + frameHdr + fsize > tagSize) break;

        const unsigned char* data = fr + frameHdr;
        if ((major == 2 && memcmp(fr, "TT2", 3) == 0) ||
            (major >= 3 && memcmp(fr, "TIT2", 4) == 0)) {
            CopyTextFrame(data, fsize, title, titleCap);
            if (title[0]) found = true;
        } else if ((major == 2 && memcmp(fr, "TP1", 3) == 0) ||
                   (major >= 3 && memcmp(fr, "TPE1", 4) == 0)) {
            CopyTextFrame(data, fsize, artist, artistCap);
            if (artist[0]) found = true;
        }

        off += frameHdr + fsize;
    }

    free(buf);
    return found;
}

// The original 128-byte trailer. Fixed-width fields, space or NUL padded.
static bool ReadId3v1(FILE* f, char* artist, int artistCap, char* title, int titleCap)
{
    unsigned char tag[128];
    if (fseek(f, -128, SEEK_END) != 0) return false;
    if (fread(tag, 1, 128, f) != 128) return false;
    if (memcmp(tag, "TAG", 3) != 0) return false;

    char t[31], a[31];
    memcpy(t, tag + 3,  30); t[30] = 0;
    memcpy(a, tag + 33, 30); a[30] = 0;
    ToAscii(t, sizeof(t));
    ToAscii(a, sizeof(a));

    if (t[0]) strncpy_s(title,  titleCap,  t, _TRUNCATE);
    if (a[0]) strncpy_s(artist, artistCap, a, _TRUNCATE);
    return t[0] || a[0];
}

// FLAC keeps its tags as Vorbis comments, not ID3, so an otherwise perfectly
// tagged FLAC would fall back to its filename without this.
//
//   "fLaC", then a chain of metadata blocks: one byte holding a last-block flag
//   and a 7-bit type, three bytes of big-endian length, then the payload. Type
//   4 is VORBIS_COMMENT, whose lengths are little-endian (the one place FLAC
//   switches endianness) and whose entries are "KEY=value".
static bool ReadFlacTags(FILE* f, char* artist, int artistCap, char* title, int titleCap)
{
    unsigned char magic[4];
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    if (fread(magic, 1, 4, f) != 4) return false;
    if (memcmp(magic, "fLaC", 4) != 0) return false;

    for (int block = 0; block < 32; block++) {
        unsigned char bh[4];
        if (fread(bh, 1, 4, f) != 4) return false;

        const bool last = (bh[0] & 0x80) != 0;
        const int  type = bh[0] & 0x7F;
        const unsigned len = ((unsigned)bh[1] << 16) | ((unsigned)bh[2] << 8) | bh[3];

        if (type != 4) {
            if (last) return false;
            if (fseek(f, (long)len, SEEK_CUR) != 0) return false;
            continue;
        }
        if (len < 8 || len > 1024 * 1024) return false;

        unsigned char* buf = (unsigned char*)malloc(len);
        if (!buf) return false;
        if (fread(buf, 1, len, f) != len) { free(buf); return false; }

        unsigned off = 0;
        const unsigned vendor = (unsigned)buf[0] | ((unsigned)buf[1] << 8)
                              | ((unsigned)buf[2] << 16) | ((unsigned)buf[3] << 24);
        off = 4 + vendor;
        if (off + 4 > len) { free(buf); return false; }

        unsigned count = (unsigned)buf[off] | ((unsigned)buf[off+1] << 8)
                       | ((unsigned)buf[off+2] << 16) | ((unsigned)buf[off+3] << 24);
        off += 4;
        if (count > 1024) count = 1024;          // a corrupt count is not a reason to spin

        bool found = false;
        for (unsigned i = 0; i < count && off + 4 <= len; i++) {
            const unsigned n = (unsigned)buf[off] | ((unsigned)buf[off+1] << 8)
                             | ((unsigned)buf[off+2] << 16) | ((unsigned)buf[off+3] << 24);
            off += 4;
            if (n > len - off) break;            // claims to run past the block

            const char* entry = (const char*)(buf + off);
            const char* eq = (const char*)memchr(entry, '=', n);
            if (eq) {
                const size_t klen = (size_t)(eq - entry);
                const char*  val  = eq + 1;
                const size_t vlen = n - klen - 1;

                char* dst = NULL; int cap = 0;
                if (klen == 5 && _strnicmp(entry, "TITLE", 5) == 0)  { dst = title;  cap = titleCap; }
                if (klen == 6 && _strnicmp(entry, "ARTIST", 6) == 0) { dst = artist; cap = artistCap; }

                if (dst && cap > 1) {
                    const size_t copy = (vlen < (size_t)(cap - 1)) ? vlen : (size_t)(cap - 1);
                    memcpy(dst, val, copy);
                    dst[copy] = 0;
                    ToAscii(dst, cap);
                    if (dst[0]) found = true;
                }
            }
            off += n;
        }

        free(buf);
        return found;
    }
    return false;
}

// Filename with the extension trimmed -- the fallback when a file has no tags
// at all, which is most .wav files and plenty of .mp3s.
static void FromFilename(const char* path, char* out, int cap)
{
    const char* slash = strrchr(path, '\\');
    const char* name  = slash ? slash + 1 : path;
    strncpy_s(out, cap, name, _TRUNCATE);

    char* dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
    ToAscii(out, cap);
}

// "Artist - Title", or whichever half exists, or the filename.
void Tags_DisplayName(const char* path, char* out, int cap)
{
    if (!path || !out || cap <= 0) return;
    out[0] = 0;

    char artist[96] = {0}, title[96] = {0};

    // Try each container's own convention. They are cheap and mutually
    // exclusive in practice -- a file is either FLAC or it is not -- so the
    // order is just "most likely first".
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") == 0 && f) {
        if (!ReadId3v2(f, artist, sizeof(artist), title, sizeof(title)))
            if (!ReadFlacTags(f, artist, sizeof(artist), title, sizeof(title)))
                ReadId3v1(f, artist, sizeof(artist), title, sizeof(title));
        fclose(f);
    }

    if (artist[0] && title[0])
        _snprintf_s(out, cap, _TRUNCATE, "%s - %s", artist, title);
    else if (title[0])
        strncpy_s(out, cap, title, _TRUNCATE);
    else if (artist[0])
        strncpy_s(out, cap, artist, _TRUNCATE);
    else
        FromFilename(path, out, cap);
}

// ---------------------------------------------------------------- self-test

extern "C" __declspec(dllexport) void BF42Radio_SelfTestTags(
    const char* path, char* out, int cap)
{
    Tags_DisplayName(path, out, cap);
}

// ---------------------------------------------------------------- artwork
//
// The compressed image bytes exactly as the file stores them -- JPEG or PNG,
// undecoded. Decoding belongs to art.cpp, which is the only place that should
// know what a pixel is; this layer only finds the blob.
//
// Its own pass over the file rather than a branch inside the text readers: art
// is read lazily, on a track change and only when it will be shown, whereas the
// tags are read for every file at scan time.

#define ART_MAX_BYTES (8u * 1024u * 1024u)

// Where a null-terminated string ends inside an ID3 frame. The terminator is
// one byte for latin1/UTF-8 and two for the UTF-16 encodings -- the detail that
// makes a naive scan land in the middle of the picture data.
static unsigned Id3StrEnd(const unsigned char* p, unsigned len, int encoding)
{
    const bool wide = (encoding == 1 || encoding == 2);
    if (wide) {
        for (unsigned i = 0; i + 1 < len; i += 2)
            if (p[i] == 0 && p[i + 1] == 0) return i + 2;
        return len;
    }
    for (unsigned i = 0; i < len; i++)
        if (p[i] == 0) return i + 1;
    return len;
}

static bool ExtractId3v2Art(FILE* f, unsigned char** out, unsigned* outLen)
{
    unsigned char hdr[10];
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    if (fread(hdr, 1, 10, f) != 10) return false;
    if (memcmp(hdr, "ID3", 3) != 0) return false;

    const int major = hdr[3];
    if (major < 2 || major > 4) return false;

    unsigned tagSize = SyncSafe(hdr + 6);
    if (tagSize == 0 || tagSize > ART_MAX_BYTES) return false;

    unsigned char* buf = (unsigned char*)malloc(tagSize);
    if (!buf) return false;
    const size_t got = fread(buf, 1, tagSize, f);
    if (got == 0) { free(buf); return false; }
    tagSize = (unsigned)got;

    const int idLen    = (major == 2) ? 3 : 4;
    const int sizeLen  = (major == 2) ? 3 : 4;
    const int frameHdr = idLen + sizeLen + ((major == 2) ? 0 : 2);

    // Picture type 3 is "cover (front)". Anything else is taken only if no
    // front cover turns up: files often carry a back cover or an artist photo
    // alongside, and showing one of those instead would just look wrong.
    const unsigned char* best = NULL;
    unsigned bestLen = 0;
    bool bestIsFront = false;

    unsigned off = 0;
    while (off + (unsigned)frameHdr <= tagSize) {
        const unsigned char* fr = buf + off;
        if (fr[0] == 0) break;                      // padding

        unsigned fsize;
        if (major == 2)      fsize = ((unsigned)fr[3] << 16) | ((unsigned)fr[4] << 8) | fr[5];
        else if (major == 4) fsize = SyncSafe(fr + 4);
        else                 fsize = BE32(fr + 4);
        if (fsize == 0 || off + frameHdr + fsize > tagSize) break;

        const bool isArt = (major == 2 && memcmp(fr, "PIC", 3) == 0)
                        || (major >= 3 && memcmp(fr, "APIC", 4) == 0);
        if (isArt && fsize > 4) {
            const unsigned char* d = fr + frameHdr;
            const unsigned rem = fsize;
            const int enc = d[0];
            unsigned p = 1;

            if (major == 2) p += 3;                          // "JPG" / "PNG"
            else            p += Id3StrEnd(d + p, rem - p, 0);  // MIME is latin1

            if (p < rem) {
                const int picType = d[p];
                p += 1;
                if (p < rem) {
                    p += Id3StrEnd(d + p, rem - p, enc);     // description
                    if (p < rem) {
                        const unsigned n = rem - p;
                        const bool front = (picType == 3);
                        if (!best || (front && !bestIsFront)) {
                            best = d + p;
                            bestLen = n;
                            bestIsFront = front;
                        }
                    }
                }
            }
        }
        off += frameHdr + fsize;
    }

    bool ok = false;
    if (best && bestLen > 0 && bestLen <= ART_MAX_BYTES) {
        unsigned char* copy = (unsigned char*)malloc(bestLen);
        if (copy) {
            memcpy(copy, best, bestLen);
            *out = copy;
            *outLen = bestLen;
            ok = true;
        }
    }
    free(buf);
    return ok;
}

// FLAC block type 6 is PICTURE. Unlike VORBIS_COMMENT its lengths are
// big-endian, like the rest of the format.
static bool ExtractFlacArt(FILE* f, unsigned char** out, unsigned* outLen)
{
    unsigned char magic[4];
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    if (fread(magic, 1, 4, f) != 4) return false;
    if (memcmp(magic, "fLaC", 4) != 0) return false;

    for (int block = 0; block < 32; block++) {
        unsigned char bh[4];
        if (fread(bh, 1, 4, f) != 4) return false;

        const bool last = (bh[0] & 0x80) != 0;
        const int  type = bh[0] & 0x7F;
        const unsigned len = ((unsigned)bh[1] << 16) | ((unsigned)bh[2] << 8) | bh[3];

        if (type != 6) {
            if (last) return false;
            if (fseek(f, (long)len, SEEK_CUR) != 0) return false;
            continue;
        }
        if (len < 32 || len > ART_MAX_BYTES) return false;

        unsigned char* buf = (unsigned char*)malloc(len);
        if (!buf) return false;
        if (fread(buf, 1, len, f) != len) { free(buf); return false; }

        // type, MIME, description, four fixed fields, then the data.
        unsigned p = 4;
        if (p + 4 > len) { free(buf); return false; }
        const unsigned mimeLen = BE32(buf + p); p += 4 + mimeLen;
        if (p + 4 > len) { free(buf); return false; }
        const unsigned descLen = BE32(buf + p); p += 4 + descLen;
        p += 16;                                   // width, height, depth, colours
        if (p + 4 > len) { free(buf); return false; }
        const unsigned dataLen = BE32(buf + p); p += 4;
        if (dataLen == 0 || p + dataLen > len) { free(buf); return false; }

        unsigned char* copy = (unsigned char*)malloc(dataLen);
        if (!copy) { free(buf); return false; }
        memcpy(copy, buf + p, dataLen);
        free(buf);
        *out = copy;
        *outLen = dataLen;
        return true;
    }
    return false;
}

static bool ReadArtFile(const char* path, unsigned char** out, unsigned* outLen)
{
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (unsigned long)n > ART_MAX_BYTES) { fclose(f); return false; }

    unsigned char* buf = (unsigned char*)malloc((size_t)n);
    if (!buf) { fclose(f); return false; }
    const size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return false; }

    *out = buf;
    *outLen = (unsigned)n;
    return true;
}

bool Tags_ReadArtwork(const char* path, unsigned char** out, unsigned* outLen)
{
    if (!path || !out || !outLen) return false;
    *out = NULL;
    *outLen = 0;

    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") == 0 && f) {
        const bool ok = ExtractId3v2Art(f, out, outLen) || ExtractFlacArt(f, out, outLen);
        fclose(f);
        if (ok) return true;
    }

    // Nothing embedded. Look for the usual loose names beside the track -- a
    // per-album cover.jpg is how a great many libraries store art.
    char dir[MAX_PATH];
    strncpy_s(dir, sizeof(dir), path, _TRUNCATE);
    char* slash = strrchr(dir, '\\');
    if (!slash) return false;
    *slash = 0;

    static const char* kNames[] = { "cover.jpg", "cover.png", "folder.jpg",
                                    "folder.png", "front.jpg", "album.jpg" };
    char probe[MAX_PATH];
    for (int i = 0; i < (int)(sizeof(kNames) / sizeof(kNames[0])); i++) {
        _snprintf_s(probe, sizeof(probe), _TRUNCATE, "%s\\%s", dir, kNames[i]);
        if (ReadArtFile(probe, out, outLen)) return true;
    }

    // ...and finally one named after the track itself.
    strncpy_s(probe, sizeof(probe), path, _TRUNCATE);
    char* dot = strrchr(probe, '.');
    if (dot && (size_t)(dot - probe) + 5 < sizeof(probe)) {
        const size_t left = sizeof(probe) - (size_t)(dot - probe);
        strcpy_s(dot, left, ".jpg");
        if (ReadArtFile(probe, out, outLen)) return true;
        strcpy_s(dot, left, ".png");
        if (ReadArtFile(probe, out, outLen)) return true;
    }
    return false;
}

void Tags_FreeArtwork(unsigned char* p) { free(p); }
