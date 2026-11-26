// Text, via GDI baked into textures.
//
// BF42Gauges renders PNG art and never needs a glyph; a song list is nothing
// but glyphs, so the radio needs its own way to draw them. d3dx8 is not present
// on a modern machine and shipping a font atlas means authoring one, so instead
// each distinct string is rendered once by GDI into a DIB and uploaded as a
// texture through the gfx layer, so this file never names a Direct3D version. Track titles are few and change rarely, which is exactly the shape a
// cache likes.
//
// The trick that makes it composable: GDI will not write an alpha channel, so
// the text is drawn white-on-black and the resulting grey level is copied into
// alpha with RGB forced to white. Modulated against the vertex colour by the
// backend, that yields correctly antialiased text in any tint the caller
// wants, from one texture.

#include "common.h"
#include "gfx.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define TEXT_CACHE_SIZE 128
#define TEXT_MAX_KEY    160

struct TextEntry {
    char  key[TEXT_MAX_KEY];
    GfxTexture* tex;
    int   w, h;         // pixels of glyph actually used
    int   texW, texH;   // the power-of-two texture behind them
    DWORD lastUsed;
    bool  used;
};

static TextEntry g_cache[TEXT_CACHE_SIZE];
static HFONT     g_font    = NULL;
static HDC       g_measure = NULL;
static int       g_lineHeight = 0;
static bool      g_ready   = false;

static int NextPow2(int v)
{
    int p = 1;
    while (p < v) p <<= 1;
    return p;
}

bool Text_Init(const char* face, int size, int weight)
{
    Text_Shutdown();

    g_font = CreateFontA(
        -size, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
    if (!g_font) {
        Log("text: CreateFontA(\"%s\", %d) failed", face, size);
        return false;
    }

    g_measure = CreateCompatibleDC(NULL);
    if (!g_measure) {
        DeleteObject(g_font);
        g_font = NULL;
        Log("text: CreateCompatibleDC failed");
        return false;
    }
    SelectObject(g_measure, g_font);

    TEXTMETRICA tm;
    GetTextMetricsA(g_measure, &tm);
    g_lineHeight = tm.tmHeight;

    memset(g_cache, 0, sizeof(g_cache));
    g_ready = true;
    Log("text: font \"%s\" size %d weight %d, line height %d", face, size, weight, g_lineHeight);
    return true;
}

void Text_Shutdown()
{
    Text_ReleaseTextures();
    if (g_measure) { DeleteDC(g_measure); g_measure = NULL; }
    if (g_font)    { DeleteObject(g_font); g_font = NULL; }
    g_ready = false;
}

void Text_ReleaseTextures()
{
    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        if (g_cache[i].tex) Gfx_ReleaseTexture(g_cache[i].tex);
        g_cache[i].tex  = NULL;
        g_cache[i].used = false;
    }
}

int Text_LineHeight() { return g_lineHeight; }

bool Text_Measure(const char* s, int* w, int* h)
{
    if (!g_ready || !s) return false;
    SIZE sz = {0, 0};
    if (!GetTextExtentPoint32A(g_measure, s, (int)strlen(s), &sz)) return false;
    if (w) *w = sz.cx;
    if (h) *h = sz.cy;
    return true;
}

// Renders one string into a fresh texture. White RGB throughout, with the
// antialiased coverage carried entirely in alpha.
static bool RenderToTexture(GfxDevice* dev, const char* s, TextEntry* e)
{
    SIZE sz = {0, 0};
    if (!GetTextExtentPoint32A(g_measure, s, (int)strlen(s), &sz)) return false;
    if (sz.cx <= 0 || sz.cy <= 0) return false;
    if (sz.cx > 1024) sz.cx = 1024;

    const int texW = NextPow2(sz.cx);
    const int texH = NextPow2(sz.cy);

    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return false;

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = texW;
    bi.bmiHeader.biHeight      = -texH;          // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) {
        DeleteDC(dc);
        return false;
    }

    HGDIOBJ oldBmp  = SelectObject(dc, bmp);
    HGDIOBJ oldFont = SelectObject(dc, g_font);

    memset(bits, 0, (size_t)texW * texH * 4);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutA(dc, 0, 0, s, (int)strlen(s));
    GdiFlush();

    // GDI left alpha at zero; the grey level it did write is the coverage we
    // want, so promote it and force the colour to white. Done here rather than
    // in the backend because it is a property of how GDI draws, not of D3D.
    DWORD* argb = (DWORD*)malloc((size_t)texW * texH * 4);
    if (!argb) {
        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        return false;
    }
    const DWORD* src = (const DWORD*)bits;
    for (int i = 0; i < texW * texH; i++) {
        const DWORD a = src[i] & 0xFF;      // blue channel; the text is greyscale
        argb[i] = (a << 24) | 0x00FFFFFF;
    }

    GfxTexture* tex = Gfx_CreateTexture(dev, argb, texW, texH);
    free(argb);

    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);

    if (!tex) return false;

    e->tex  = tex;
    e->w    = sz.cx;
    e->h    = sz.cy;
    e->texW = texW;
    e->texH = texH;
    return true;
}

// Cache lookup, with least-recently-used eviction once it is full.
static TextEntry* Acquire(GfxDevice* dev, const char* s)
{
    if (!g_ready || !s || !*s) return NULL;

    char key[TEXT_MAX_KEY];
    strncpy_s(key, sizeof(key), s, _TRUNCATE);

    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        if (g_cache[i].used && strcmp(g_cache[i].key, key) == 0) {
            g_cache[i].lastUsed = GetTickCount();
            return &g_cache[i];
        }
    }

    int slot = -1;
    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        if (!g_cache[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        DWORD oldest = 0xFFFFFFFF;
        slot = 0;
        for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
            if (g_cache[i].lastUsed < oldest) { oldest = g_cache[i].lastUsed; slot = i; }
        }
        if (g_cache[slot].tex) Gfx_ReleaseTexture(g_cache[slot].tex);
        memset(&g_cache[slot], 0, sizeof(g_cache[slot]));
    }

    TextEntry* e = &g_cache[slot];
    if (!RenderToTexture(dev, key, e)) return NULL;

    strncpy_s(e->key, sizeof(e->key), key, _TRUNCATE);
    e->lastUsed = GetTickCount();
    e->used = true;
    return e;
}

// ---------------------------------------------------------------- self-test
// The GDI half of text rendering needs no device, so font creation, metrics and
// measurement can all be asserted on a build machine. Only the upload to a
// texture needs a live D3D8 device, and that is left to the game.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestTextMeasure(
    const char* face, int size, int weight, const char* s, int* outW, int* outH, int* outLine)
{
    if (!Text_Init(face, size, weight)) return 0;

    int w = 0, h = 0;
    const bool ok = Text_Measure(s, &w, &h);
    if (outW)    *outW = w;
    if (outH)    *outH = h;
    if (outLine) *outLine = Text_LineHeight();

    Text_Shutdown();
    return ok ? 1 : 0;
}

// Hands back the texture and its extents; the overlay does the drawing so that
// quad emission stays in one place.
bool Text_Get(GfxDevice* dev, const char* s,
              GfxTexture** outTex, int* outW, int* outH,
              float* outU, float* outV)
{
    TextEntry* e = Acquire(dev, s);
    if (!e || !e->tex) return false;

    *outTex = e->tex;
    *outW   = e->w;
    *outH   = e->h;
    *outU   = (float)e->w / (float)e->texW;
    *outV   = (float)e->h / (float)e->texH;
    return true;
}
