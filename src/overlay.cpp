// The radio's on-screen furniture: a "now playing" panel and the song list.
//
// Modelled on what BFV actually has, which is not a menu. Its music list is a
// HUD element -- `ShowMusicList` sits in the property table beside
// `ShowDebriefing` and `DebriefingList` -- toggled by a keybind:
//
//   ControlMap.addKeyToTriggerMapping c_GIMusicList IDFKeyboard IDKey_0 c_CMNonRepetive
//
// so the default key here is 0, same as BFV. It is Ctrl-gated by default only
// because we cannot swallow the keystroke the way the engine can, and a bare 0
// would still reach the game underneath.
//
// State handling is BF42Gauges' proven save/restore: everything we touch is
// read back before we start and put back afterwards, so the device is handed to
// the game exactly as we found it.

#include "common.h"
#include "gfx.h"
#include <stdio.h>
#include <string.h>

// ---------------------------------------------------------------- palette
#define C_PANEL      GFX_ARGB(210,  12,  14,  10)
#define C_PANEL_EDGE GFX_ARGB(255,  92, 100,  68)
#define C_ACCENT     GFX_ARGB(255, 206, 170,  72)
#define C_TEXT       GFX_ARGB(255, 228, 228, 214)
#define C_TEXT_DIM   GFX_ARGB(255, 148, 154, 130)
#define C_SEL        GFX_ARGB(150, 206, 170,  72)
#define C_BAR_BG     GFX_ARGB(180,  40,  44,  32)
#define C_SHADOW     GFX_ARGB(190,   0,   0,   0)

static bool  g_listOpen   = false;
static int   g_selection  = 0;
static int   g_scroll     = 0;
static bool  g_keyDown[10] = {false};
static char  g_lastTrack[128] = {0};
static DWORD g_lastChange = 0;
static bool  g_texturesUp = false;
static float g_scale      = 1.0f;
static DWORD* g_beginFails = NULL;   // diagnostic, see Overlay_OnEndScene
// Declared up here rather than beside the rest of the settings state because
// DrawOnAir needs it: the on-air panel previews itself while the menu is open.
static bool  g_setOpen    = false;

// Covers currently uploaded to the GPU, keyed by track hash. Uploading per
// frame would be madness, so a texture is built once and kept until something
// else needs the slot -- and all of them are dropped on a device reset,
// alongside the glyph cache.
//
// Several, not one, because the ON THE AIR panel now draws a cover per row.
// With a single slot every row would evict the previous row's texture and the
// panel would re-upload every cover, every frame, forever.
#define ART_TEX_SLOTS 8

struct ArtTexSlot {
    GfxTexture*      tex;
    unsigned __int64 hash;
    DWORD            used;      // frame counter, for eviction
};
static ArtTexSlot g_artTex[ART_TEX_SLOTS];
static DWORD      g_artClock = 0;

static void ReleaseArtTexture()
{
    for (int i = 0; i < ART_TEX_SLOTS; i++) {
        if (g_artTex[i].tex) Gfx_ReleaseTexture(g_artTex[i].tex);
        g_artTex[i].tex  = NULL;
        g_artTex[i].hash = 0;
        g_artTex[i].used = 0;
    }
}

// Where a cover lives, or where it should go. Marks the slot used either way,
// so the caller only has to compare the hash to know whether it must upload.
//
// Split out from the upload because the whole point of having several slots is
// that drawing a cover per row does not evict the row before it -- and that is
// exactly the kind of property that is invisible on screen. It looks perfect
// and quietly re-uploads every texture, every frame.
static int ArtSlotFind(unsigned __int64 hash)
{
    for (int i = 0; i < ART_TEX_SLOTS; i++)
        if (g_artTex[i].tex && g_artTex[i].hash == hash) return i;
    return -1;
}

static void ArtSlotTouch(int i)
{
    if (i >= 0 && i < ART_TEX_SLOTS) g_artTex[i].used = ++g_artClock;
}

static int ArtSlotFor(unsigned __int64 hash)
{
    const int hit = ArtSlotFind(hash);
    if (hit >= 0) { ArtSlotTouch(hit); return hit; }

    g_artClock++;
    int victim = 0;
    for (int i = 0; i < ART_TEX_SLOTS; i++) {
        // Prefer an empty slot; failing that, the one used longest ago.
        if (!g_artTex[i].tex) { if (g_artTex[victim].tex) victim = i; }
        else if (g_artTex[victim].tex && g_artTex[i].used < g_artTex[victim].used)
            victim = i;
    }
    g_artTex[victim].used = g_artClock;
    return victim;
}

// The cover for `hash`, uploaded on demand. Returns NULL when there is no art
// for that track, which is the normal case for a file with no embedded cover
// and no cover.jpg beside it -- and for a remote radio whose cover has not
// finished arriving.
static GfxTexture* ArtTextureFor(GfxDevice* d, unsigned __int64 hash, int* outW, int* outH)
{
    if (!g_cfg.uiArtEnabled || !hash) return NULL;

    // Already on the GPU: nothing but the size is wanted, and even that is a
    // locked read -- the art worker can replace a cached cover with one of
    // different dimensions at any moment.
    int w = 0, h = 0;
    const int have = ArtSlotFind(hash);
    if (have >= 0) {
        if (!Art_Size(hash, &w, &h)) return NULL;
        ArtSlotTouch(have);
        if (outW) *outW = w;
        if (outH) *outH = h;
        return g_artTex[have].tex;
    }

    // Otherwise take a private copy, already swizzled into Direct3D's channel
    // order. Not a pointer into the cache: this used to be Art_Get, which
    // returned one after dropping the lock, and the art worker was free to free
    // that buffer and swap in a different size while this thread was mid-copy.
    unsigned char* bgra = NULL;
    if (!Art_CopyForTexture(hash, &bgra, &w, &h)) return NULL;
    GfxTexture* tex = Gfx_CreateTexture(d, bgra, w, h);
    Art_FreeEncoded(bgra);
    if (!tex) return NULL;

    const int slot = ArtSlotFor(hash);
    if (g_artTex[slot].tex) Gfx_ReleaseTexture(g_artTex[slot].tex);
    g_artTex[slot].tex  = tex;
    g_artTex[slot].hash = hash;
    if (outW) *outW = w;
    if (outH) *outH = h;
    return tex;
}

// ---------------------------------------------------------------- drawing

// One cached string, tinted by the vertex colour. Drawn twice -- once offset in
// near-black -- because HUD text over a bright sky is unreadable without it.
static float DrawText(GfxDevice* d, float x, float y, DWORD c, const char* s)
{
    if (!s || !*s) return 0.0f;

    GfxTexture* tex = NULL;
    int tw = 0, th = 0;
    float u = 1.0f, v = 1.0f;
    if (!Text_Get(d, s, &tex, &tw, &th, &u, &v)) return 0.0f;

    const float w = tw * g_scale;
    const float h = th * g_scale;

    for (int pass = 0; pass < 2; pass++) {
        const float o   = (pass == 0) ? 1.0f * g_scale : 0.0f;
        const DWORD col = (pass == 0) ? C_SHADOW : c;
        Gfx_DrawQuad(d, tex, x + o, y + o, w, h, col, u, v);
    }
    return w;
}

static float TextWidth(const char* s)
{
    int w = 0, h = 0;
    if (!Text_Measure(s, &w, &h)) return 0.0f;
    return w * g_scale;
}

// Shortens a string with an ellipsis until it fits maxW screen pixels. Song
// titles are arbitrary text off someone's disk and some of them are enormous,
// so a panel that simply grew to fit would run off the screen. Binary search
// rather than trimming a character at a time: measuring is a GDI call and the
// cache is keyed on the whole string, so each distinct probe costs a texture.
static void FitText(const char* s, float maxW, char* out, int cap)
{
    if (!s) { if (cap) out[0] = 0; return; }
    strncpy_s(out, cap, s, _TRUNCATE);
    if (maxW <= 0.0f || TextWidth(out) <= maxW) return;

    const int len = (int)strlen(s);
    int lo = 0, hi = len;
    char probe[256];

    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        _snprintf_s(probe, sizeof(probe), _TRUNCATE, "%.*s...", mid, s);
        if (TextWidth(probe) <= maxW) lo = mid; else hi = mid - 1;
    }
    _snprintf_s(out, cap, _TRUNCATE, "%.*s...", lo, s);
}

// How much wider a panel has to be because the text in it grew.
//
// g_scale is resolution only -- screen height over the reference height -- so
// raising Font size made the letters bigger and left every panel exactly the
// same width. The ON THE AIR box was the visible casualty: at 24pt its longest
// line no longer fitted the box that was supposed to contain it.
//
// 16 is the size the layout was authored at, so that is the divisor. It only
// ever grows a panel: at a small font the text simply sits a little loose,
// which is fine, whereas shrinking would start clipping rows that used to fit.
static float FontScale()
{
    const float base = 16.0f;
    float f = (g_cfg.uiFontSize > 0 ? (float)g_cfg.uiFontSize : base) / base;
    if (f < 1.0f) f = 1.0f;
    if (f > 2.0f) f = 2.0f;
    return f;
}

static void FormatTime(char* out, size_t cap, double seconds)
{
    if (seconds < 0.0) seconds = 0.0;
    const int total = (int)seconds;
    _snprintf_s(out, cap, _TRUNCATE, "%d:%02d", total / 60, total % 60);
}

// ---------------------------------------------------------------- panels

static void DrawNowPlaying(GfxDevice* d, const RadioStatus& st,
                           float screenW, float screenH)
{
    if (!st.playing && !st.inVehicle) return;
    if (g_cfg.uiNowPlaying == 0) return;

    // Auto-hide: only show for a while after the track or vehicle changed.
    if (g_cfg.uiNowPlaying == 1) {
        const DWORD age = GetTickCount() - g_lastChange;
        if (age > (DWORD)(g_cfg.uiNowPlayingSeconds * 1000)) return;
    }

    const float pad  = 10.0f * g_scale;
    const float lh   = Text_LineHeight() * g_scale;
    const float barH = 3.0f * g_scale;

    char raw1[256];
    _snprintf_s(raw1, sizeof(raw1), _TRUNCATE, "%s",
                st.track[0] ? st.track : (st.muted ? "Radio off" : "No track"));

    char pos[16], len[16], raw2[256];
    FormatTime(pos, sizeof(pos), st.positionSec);
    FormatTime(len, sizeof(len), st.lengthSec);
    _snprintf_s(raw2, sizeof(raw2), _TRUNCATE, "%s   %s / %s",
                st.group[0] ? st.group : "Default", pos, len);

    // Size to the text, but never past MaxWidth -- then shorten the text to
    // whatever that leaves. Growing without a limit is how a long title walks
    // off the edge of the screen.
    const float maxW = g_cfg.uiMaxWidth * g_scale;
    const float minW = 220.0f * g_scale;

    float w = TextWidth(raw1);
    const float w2 = TextWidth(raw2);
    if (w2 > w) w = w2;
    w += pad * 2.0f + 6.0f * g_scale;
    if (w < minW) w = minW;
    if (w > maxW) w = maxW;

    const float h = pad * 2.0f + lh * 2.0f + barH + 4.0f * g_scale;

    // The cover is square and as tall as the panel's inner height, so the panel
    // keeps the size it always had and the art fills it rather than dictating
    // it. Text is inset past the thumbnail and shortened to what is left, which
    // is why the width has to be worked out before the strings are fitted.
    int aw = 0, ah = 0;
    GfxTexture* art = ArtTextureFor(d, st.trackHash, &aw, &ah);
    const float artH = h - pad;
    const float artW = art ? artH : 0.0f;
    const float gap  = art ? pad * 0.6f : 0.0f;

    if (art) w += artW + gap;
    if (w > maxW + artW + gap) w = maxW + artW + gap;

    const float inner = w - pad * 2.0f - artW - gap;
    char line1[256], line2[256];
    FitText(raw1, inner, line1, sizeof(line1));
    FitText(raw2, inner, line2, sizeof(line2));

    float x = g_cfg.uiNowPlayingX * g_scale;
    float y = g_cfg.uiNowPlayingY * g_scale;
    if (g_cfg.uiNowPlayingX < 0) x = screenW + x - w;
    if (g_cfg.uiNowPlayingY < 0) y = screenH + y - h;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);
    // The accent stripe doubles as the on-air light: amber playing, dim if not.
    Gfx_FillRect(d, x, y, 3.0f * g_scale, h, st.playing ? C_ACCENT : C_TEXT_DIM);

    float tx = x + pad;
    if (art) {
        const float ax = tx;
        const float ay = y + pad * 0.5f;
        // A hairline under the cover so it reads as part of the panel rather
        // than a picture floating on it.
        Gfx_FrameRect(d, ax - 1.0f, ay - 1.0f, artW + 2.0f, artH + 2.0f,
                      1.0f, C_PANEL_EDGE);
        Gfx_DrawQuad(d, art, ax, ay, artW, artH, C_TEXT, 1.0f, 1.0f);
        tx += artW + gap;
    }

    DrawText(d, tx, y + pad, C_TEXT, line1);
    DrawText(d, tx, y + pad + lh, C_TEXT_DIM, line2);

    const float by = y + h - pad * 0.5f - barH;
    // Inside the text column: tx has already been pushed past the cover, so a
    // full-panel width here would run the bar out through the right edge.
    const float bw = w - pad * 2.0f - artW - gap;
    Gfx_FillRect(d, tx, by, bw, barH, C_BAR_BG);
    if (st.lengthSec > 0.1) {
        float frac = (float)(st.positionSec / st.lengthSec);
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        Gfx_FillRect(d, tx, by, bw * frac, barH, C_ACCENT);
    }
}

// You are transmitting. Small, always drawn, and independent of every other
// panel -- the whole point is that you should not have to open anything to know
// whether push-to-talk is working. Without it the only feedback is the mic
// meter buried in the settings screen, which is no use mid-firefight.
static void DrawMicIndicator(GfxDevice* d, float screenW, float screenH)
{
    if (!Voice_IsUp() || !Voice_IsTalking()) return;

    const float pad = 8.0f * g_scale;
    const float lh  = Text_LineHeight() * g_scale;
    const float dot = 8.0f * g_scale;

    const char* label = "MIC";
    const float w = pad * 2.0f + dot + 6.0f * g_scale + TextWidth(label);
    const float h = pad + lh;

    // Bottom right, away from the left-hand stack of radio panels.
    const float x = screenW - w - 24.0f * g_scale;
    const float y = screenH - h - 40.0f * g_scale;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);
    Gfx_FillRect(d, x + pad, y + (h - dot) * 0.5f, dot, dot, C_ACCENT);
    DrawText(d, x + pad + dot + 6.0f * g_scale, y + pad * 0.4f, C_TEXT, label);
}

// Something is wrong that the player cannot otherwise see. A version mismatch
// is the case this exists for: the relay logs it loudly, but the client used to
// just silently never connect, which looks identical to the feature being off.
static void DrawAlert(GfxDevice* d, float screenW, float screenH)
{
    const char* alert = Net_AlertText();
    if (!alert || !*alert) return;

    const float pad = 10.0f * g_scale;
    const float lh  = Text_LineHeight() * g_scale;

    char fitted[224];
    FitText(alert, g_cfg.uiMaxWidth * g_scale, fitted, sizeof(fitted));

    const float w = TextWidth(fitted) + pad * 2.0f + 4.0f * g_scale;
    const float h = pad * 2.0f + lh;
    const float x = (screenW - w) * 0.5f;
    const float y = screenH * 0.12f;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale,
              GFX_ARGB(255, 224, 108, 84));
    Gfx_FillRect(d, x, y, 3.0f * g_scale, h, GFX_ARGB(255, 224, 108, 84));
    DrawText(d, x + pad, y + pad, C_TEXT, fitted);
}

// Who else is on the air. A remote radio we cannot resolve locally is still
// listed, dimmed and marked -- knowing that someone is playing something you do
// not have is more useful than silence, and it is the nudge to share the folder.
static void DrawOnAir(GfxDevice* d, float screenW, float screenH)
{
    if (!g_cfg.uiNowPlaying) return;

    const int n = Net_RemoteCount();

    // The panel grows a row per radio, up to OnAirRows; anything beyond that is
    // summarised on a final line rather than silently dropped.
    int listed = 0;
    for (int i = 0; i < n; i++) if (Net_RemoteAt(i)) listed++;

    // With nobody else on air there is nothing to list -- which is exactly when
    // you cannot see where the panel sits, and so cannot position it. So while
    // the settings menu is open it draws itself with a placeholder row.
    //
    // Tied to the menu rather than given its own switch on purpose: it appears
    // when it is useful and vanishes when it is not, with nothing to remember
    // to turn off afterwards.
    const bool preview = (listed == 0) && g_setOpen;
    if (listed == 0 && !preview) return;

    const float pad = 8.0f * g_scale;
    const float lh  = Text_LineHeight() * g_scale;

    const int rows = preview ? 1
                   : (listed > g_cfg.uiOnAirRows) ? g_cfg.uiOnAirRows : listed;
    const int overflow = listed - rows;

    // Covers arriving over the wire were being cached and then never shown.
    // A row with one gets two lines -- name above, title below -- with the
    // thumbnail beside them; without one it stays a single line as before.
    //
    // The taller layout is all-or-nothing across the panel rather than per row,
    // because a list of mixed heights reads as broken rather than as detail.
    // So the question is whether ANY listed radio has art, and it has to be
    // answered before the panel's height can be worked out.
    bool anyArt = false;
    if (g_cfg.uiArtEnabled && !preview) {
        int seen = 0;
        for (int i = 0; i < n && seen < rows; i++) {
            const RemoteRadio* r = Net_RemoteAt(i);
            if (!r) continue;
            seen++;
            if (r->hash && Art_Have(r->hash)) { anyArt = true; break; }
        }
    }
    const float rowH = anyArt ? lh * 2.0f + 2.0f * g_scale : lh;

    float w = g_cfg.uiMaxWidth * g_scale * FontScale();
    if (w > screenW - pad * 2.0f) w = screenW - pad * 2.0f;
    const float h = pad * 2.0f + lh + rowH * rows
                  + (overflow > 0 ? lh : 0.0f);

    float x = g_cfg.uiNowPlayingX * g_scale;
    if (g_cfg.uiNowPlayingX < 0) x = screenW + x - w;

    // Sits above the now-playing panel, plus OnAirLift to clear whatever the
    // game itself is drawing down there -- BF1942's own HUD occupies that
    // corner, and the two were overlapping.
    float y = g_cfg.uiNowPlayingY * g_scale;
    if (g_cfg.uiNowPlayingY < 0) y = screenH + y;
    y -= h + (6.0f + g_cfg.uiOnAirLift) * g_scale;
    if (y < 0.0f) y = 0.0f;             // never push it off the top

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);

    DrawText(d, x + pad, y + pad, C_ACCENT, "ON THE AIR");

    if (preview) {
        // The placeholder row doubles as the one place the relay state is
        // visible. Nothing is sent until the relay answers a HELLO, and on a
        // server that runs none that is permanent and otherwise completely
        // silent -- the menu is exactly where somebody wondering why nobody
        // hears them will be looking.
        const char* why = !Net_IsStarted()  ? "(networking is off)"
                        : !Net_HasServer()  ? "(not on a server yet)"
                        : !Net_RelayAcked() ? "(no relay on this server -- music stays local)"
                        : "(nobody else on air -- adjusting position)";
        // Fitted like every other row. It never was, so at a large font it ran
        // straight out through the side of the panel.
        char line[192];
        FitText(why, w - pad * 2.0f, line, sizeof(line));
        DrawText(d, x + pad, y + pad + lh, C_TEXT_DIM, line);
        return;
    }

    // A square cover the height of a two-line row, so the art sets the row's
    // proportions and never the panel's width.
    const float artSide = anyArt ? rowH - 2.0f * g_scale : 0.0f;
    const float artGap  = anyArt ? pad * 0.6f : 0.0f;

    int row = 0;
    for (int i = 0; i < n && row < rows; i++) {
        const RemoteRadio* r = Net_RemoteAt(i);
        if (!r) continue;

        const float ry = y + pad + lh + rowH * row;
        const DWORD tint = (r->resolved || r->streaming) ? C_TEXT : C_TEXT_DIM;

        float tx = x + pad;
        if (anyArt) {
            int aw = 0, ah = 0;
            GfxTexture* art = ArtTextureFor(d, r->hash, &aw, &ah);
            if (art) {
                Gfx_FrameRect(d, tx - 1.0f, ry - 1.0f,
                              artSide + 2.0f, artSide + 2.0f, 1.0f, C_PANEL_EDGE);
                Gfx_DrawQuad(d, art, tx, ry, artSide, artSide, C_TEXT, 1.0f, 1.0f);
            } else {
                // An empty frame where a cover would be. Holding the column
                // keeps the names aligned whether or not a given radio has
                // sent one yet -- and covers arrive a few seconds late, so
                // rows would otherwise shuffle sideways while you watched.
                Gfx_FrameRect(d, tx - 1.0f, ry - 1.0f,
                              artSide + 2.0f, artSide + 2.0f, 1.0f, C_PANEL_EDGE);
            }
            tx += artSide + artGap;
        }

        const float textW = w - (tx - x) - pad;

        char raw[256], line[256];
        if (!anyArt) {
            // The original single-line form, unchanged.
            if (!r->playing) {
                _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  --", r->name);
            } else if (r->streaming) {
                StreamStats st;
                if (r->voice >= 0 && Stream_RecvStats(r->voice, &st) && st.kbps > 0.0f)
                    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  %s  [%.0fk]",
                                r->name, r->title, st.kbps);
                else
                    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  %s  [stream]",
                                r->name, r->title);
            } else {
                _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  %s%s",
                            r->name, r->title, r->resolved ? "" : "  (not held)");
            }
            FitText(raw, textW, line, sizeof(line));
            DrawText(d, tx, ry, tint, line);
        } else {
            FitText(r->name, textW, line, sizeof(line));
            DrawText(d, tx, ry, C_TEXT, line);

            if (!r->playing) {
                _snprintf_s(raw, sizeof(raw), _TRUNCATE, "--");
            } else if (r->streaming) {
                // Measured, so a stream that is struggling shows it on screen
                // rather than only in the log.
                StreamStats st;
                if (r->voice >= 0 && Stream_RecvStats(r->voice, &st) && st.kbps > 0.0f)
                    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  [%.0fk]",
                                r->title, st.kbps);
                else
                    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s  [stream]", r->title);
            } else {
                _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s%s",
                            r->title, r->resolved ? "" : "  (not held)");
            }
            FitText(raw, textW, line, sizeof(line));
            DrawText(d, tx, ry + lh, tint, line);
        }
        row++;
    }

    if (overflow > 0) {
        char more[64];
        _snprintf_s(more, sizeof(more), _TRUNCATE, "...and %d more", overflow);
        DrawText(d, x + pad, y + pad + lh + rowH * rows, C_TEXT_DIM, more);
    }
}

static void DrawMusicList(GfxDevice* d, const RadioStatus& st,
                          float screenW, float screenH)
{
    if (!g_listOpen) return;

    const int groupIndex = Radio_CurrentGroupIndex();
    const Playlist* pl = Radio_GroupAt(groupIndex);
    if (!pl) return;

    const float pad = 14.0f * g_scale;
    const float lh  = (Text_LineHeight() + 4) * g_scale;

    int rows = g_cfg.uiListRows;
    if (rows > pl->count) rows = pl->count;
    if (rows < 1) rows = 1;

    const float w = 460.0f * g_scale;
    const float h = pad * 2.0f + lh * (rows + 3);
    const float x = (screenW - w) * 0.5f;
    const float y = (screenH - h) * 0.5f;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);
    Gfx_FillRect(d, x, y, w, 2.0f * g_scale, C_ACCENT);

    float cy = y + pad;
    DrawText(d, x + pad, cy, C_ACCENT, "MUSIC LIST");

    char hdr[128];
    _snprintf_s(hdr, sizeof(hdr), _TRUNCATE, "%s  (%d)", pl->name, pl->count);
    const float hw = TextWidth(hdr);
    DrawText(d, x + w - pad - hw, cy, C_TEXT_DIM, hdr);
    cy += lh;

    Gfx_FillRect(d, x + pad, cy, w - pad * 2.0f, 1.0f * g_scale, C_PANEL_EDGE);
    cy += lh * 0.5f;

    // Keep the selection on screen.
    if (g_selection < g_scroll)             g_scroll = g_selection;
    if (g_selection >= g_scroll + rows)     g_scroll = g_selection - rows + 1;
    if (g_scroll > pl->count - rows)        g_scroll = pl->count - rows;
    if (g_scroll < 0)                       g_scroll = 0;

    for (int i = 0; i < rows; i++) {
        const int idx = g_scroll + i;
        if (idx >= pl->count) break;

        const float ry = cy + i * lh;
        if (idx == g_selection)
            Gfx_FillRect(d, x + pad * 0.5f, ry - 2.0f * g_scale,
                     w - pad, lh, C_SEL);

        const bool isCurrent = (idx == st.trackIndex);
        char raw[192], row[192];
        _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s %s",
                    isCurrent ? ">" : " ", pl->display[idx]);
        FitText(raw, w - pad * 2.0f, row, sizeof(row));

        DrawText(d, x + pad, ry,
                 isCurrent ? C_ACCENT : (idx == g_selection ? C_TEXT : C_TEXT_DIM),
                 row);
    }

    char help[192];
    _snprintf_s(help, sizeof(help), _TRUNCATE,
                "Ctrl+Up/Down select   Ctrl+Enter play   Ctrl+%c close",
                (char)(g_cfg.uiListKey >= 32 && g_cfg.uiListKey < 127
                       ? g_cfg.uiListKey : '0'));
    DrawText(d, x + pad, y + h - pad - Text_LineHeight() * g_scale, C_TEXT_DIM, help);
}

// Where the settings list should be scrolled to.
//
// Normally the view just follows the cursor. The wrinkle is that the cursor
// only ever lands on settings, so anything after the LAST selectable row --
// the credits, which are all prose -- could never be scrolled into view at all.
// It was in the table and simply unreachable. So once the selection reaches the
// bottom-most setting, the view jumps to the end of the table instead, provided
// that still leaves the selected row on screen.
int Settings_ScrollFor(int sel, int scroll, int rows, int total)
{
    if (rows <= 0 || total <= 0) return 0;

    int lastSelectable = total - 1;
    while (lastSelectable > 0 &&
           (Settings_IsHeader(lastSelectable) || Settings_IsText(lastSelectable)))
        lastSelectable--;

    if (sel < scroll)         scroll = sel;
    if (sel >= scroll + rows) scroll = sel - rows + 1;

    if (sel >= lastSelectable) {
        const int tail = total - rows;
        if (tail <= sel) scroll = tail;      // never scroll the cursor off screen
    }

    if (scroll > total - rows) scroll = total - rows;
    if (scroll < 0)            scroll = 0;
    return scroll;
}

// The settings screen. Wider than the song list because every row is a label
// and a value, and it scrolls the same way -- headers are skipped by the
// cursor, since there is nothing to change on them.
static int  g_setSel    = 1;      // 0 is a header
static int  g_setScroll = 0;
static DWORD g_savedAt  = 0;

static void DrawSettings(GfxDevice* d, float screenW, float screenH)
{
    if (!g_setOpen) return;

    const int total = Settings_Count();
    if (total <= 0) return;

    const float pad = 14.0f * g_scale;
    const float lh  = (Text_LineHeight() + 4) * g_scale;

    int rows = g_cfg.uiSettingsRows;
    if (rows > total) rows = total;
    if (rows < 4) rows = 4;

    const float w = (g_cfg.uiMaxWidth + 180.0f) * g_scale;
    const float h = pad * 2.0f + lh * (rows + 4);
    const float x = (screenW - w) * 0.5f;
    const float y = (screenH - h) * 0.5f;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);
    Gfx_FillRect(d, x, y, w, 2.0f * g_scale, C_ACCENT);

    float cy = y + pad;
    DrawText(d, x + pad, cy, C_ACCENT, "SETTINGS");

    // A brief confirmation after a save, rather than a permanent line.
    if (g_savedAt && (GetTickCount() - g_savedAt) < 2500) {
        const char* msg = "saved to BF42Radio.ini";
        DrawText(d, x + w - pad - TextWidth(msg), cy, C_TEXT, msg);
    }
    cy += lh;
    Gfx_FillRect(d, x + pad, cy, w - pad * 2.0f, 1.0f * g_scale, C_PANEL_EDGE);
    cy += lh * 0.5f;

    g_setScroll = Settings_ScrollFor(g_setSel, g_setScroll, rows, total);

    const float valueX = x + w - pad - 150.0f * g_scale;

    for (int i = 0; i < rows; i++) {
        const int idx = g_setScroll + i;
        if (idx >= total) break;

        const float ry = cy + i * lh;
        const bool  sel = (idx == g_setSel);

        if (Settings_IsHeader(idx)) {
            DrawText(d, x + pad, ry, C_ACCENT, Settings_Label(idx));
            continue;
        }
        if (Settings_IsText(idx)) {
            DrawText(d, x + pad * 2.0f, ry, C_TEXT_DIM, Settings_Label(idx));
            continue;
        }

        if (sel) Gfx_FillRect(d, x + pad * 0.5f, ry - 2.0f * g_scale, w - pad, lh, C_SEL);

        char label[192];
        FitText(Settings_Label(idx), valueX - (x + pad * 2.0f), label, sizeof(label));
        DrawText(d, x + pad * 2.0f, ry, sel ? C_TEXT : C_TEXT_DIM, label);

        char value[64];
        Settings_ValueText(idx, value, sizeof(value));

        // A binding that clashes with another is marked, and a capture in
        // progress is unmistakable -- both are things you want to see at a
        // glance rather than discover later.
        DWORD vcol = sel ? C_ACCENT : C_TEXT;
        if (Settings_IsKeyRow(idx)) {
            if (Settings_IsCapturing() && Settings_CapturingIndex() == idx)
                vcol = C_ACCENT;
            else if (Settings_ConflictWith(idx) >= 0)
                vcol = GFX_ARGB(255, 224, 108, 84);   // clash
        }
        DrawText(d, valueX, ry, vcol, value);

        // A live meter on the activation row. Setting a threshold by typing
        // numbers is guesswork; setting it by talking and watching where the
        // bar lands is not. The marker is the threshold, so you want it just
        // above where the bar sits when you are quiet.
        if (Voice_IsUp() && strstr(Settings_Label(idx), "Opens above")) {
            // Starts after the label as MEASURED, not at a hardcoded offset.
            // It used to begin 110 scaled pixels in, which quietly assumed a
            // font size -- at 24pt the label is wider than that and the bar
            // was drawn straight through the middle of the words.
            const float bx = x + pad * 2.0f + TextWidth(label) + pad;
            const float bw = valueX - bx - 14.0f * g_scale;
            const float bh = 7.0f * g_scale;
            const float by = ry + (lh - bh) * 0.4f;

            if (bw > 20.0f * g_scale) {
                Gfx_FillRect(d, bx, by, bw, bh, C_BAR_BG);

                float lvl = Voice_InputLevel() / 0.5f;      // meter spans 0..0.5
                if (lvl > 1.0f) lvl = 1.0f;
                Gfx_FillRect(d, bx, by, bw * lvl, bh,
                         Voice_IsTalking() ? C_ACCENT : C_TEXT_DIM);

                float thr = Voice_ActivationLevel() / 0.5f;
                if (thr > 1.0f) thr = 1.0f;
                Gfx_FillRect(d, bx + bw * thr, by - 2.0f * g_scale,
                         1.5f * g_scale, bh + 4.0f * g_scale, C_TEXT);
            }
        }
    }

    const char* help;
    if (Settings_IsCapturing())
        help = "press any key to bind it   Esc cancels   "
               "(mouse 3/4/5 work too)";
    else if (Settings_IsKeyRow(g_setSel))
        help = "Ctrl+Enter rebind   Ctrl+Up/Down select   Ctrl+S save   Ctrl+Esc close";
    else
        help = "Ctrl+Up/Down select   Ctrl+Left/Right change   "
               "Ctrl+S save   Ctrl+Esc close";

    char fitted[224];
    FitText(help, w - pad * 2.0f, fitted, sizeof(fitted));
    DrawText(d, x + pad, y + h - pad - Text_LineHeight() * g_scale,
             Settings_IsCapturing() ? C_ACCENT : C_TEXT_DIM, fitted);
}

// Moves the cursor, stepping over headers in whichever direction we are going.
static void SettingsMove(int dir)
{
    const int total = Settings_Count();
    for (int n = 0; n < total; n++) {
        g_setSel += dir;
        if (g_setSel < 0)      g_setSel = total - 1;
        if (g_setSel >= total) g_setSel = 0;
        // Headers and credit lines have nothing to change, so the cursor walks
        // straight past both.
        if (!Settings_IsHeader(g_setSel) && !Settings_IsText(g_setSel)) return;
    }
}

// The players panel: everyone audible right now, and whether they are muted.
// A separate screen rather than a mode on the ON THE AIR panel, because muting
// wants a cursor and that panel is meant to be glanceable.
static bool g_playersOpen = false;
static int  g_playersSel  = 0;

// Everyone we could mute: whoever is on a radio, plus whoever is talking, plus
// anyone already muted who is not currently here -- otherwise unmuting someone
// would mean waiting for them to come back and start again.
static int PlayerRow(int index, char* out, int cap, float* outLevel)
{
    const int radios = Net_RemoteCount();
    int n = 0;

    for (int i = 0; i < radios; i++) {
        const RemoteRadio* r = Net_RemoteAt(i);
        if (!r) continue;
        if (n == index) {
            _snprintf_s(out, cap, _TRUNCATE, "%s", r->name);
            *outLevel = Mute_Level(r->name);
            return 1;
        }
        n++;
    }

    const int speakers = Voice_SpeakerCount();
    for (int i = 0; i < speakers; i++) {
        const char* nm = Voice_SpeakerName(i);
        if (!nm) continue;
        // Skip anyone already listed above as a radio.
        bool dup = false;
        for (int j = 0; j < radios; j++) {
            const RemoteRadio* r = Net_RemoteAt(j);
            if (r && _stricmp(r->name, nm) == 0) { dup = true; break; }
        }
        if (dup) continue;
        if (n == index) {
            _snprintf_s(out, cap, _TRUNCATE, "%s", nm);
            *outLevel = Mute_Level(nm);
            return 1;
        }
        n++;
    }

    for (int i = 0; i < Mute_Count(); i++) {
        const char* nm = Mute_At(i);
        if (!nm) continue;
        bool present = false;
        for (int j = 0; j < radios; j++) {
            const RemoteRadio* r = Net_RemoteAt(j);
            if (r && _stricmp(r->name, nm) == 0) { present = true; break; }
        }
        if (present) continue;
        if (n == index) {
            _snprintf_s(out, cap, _TRUNCATE, "%s", nm);
            *outLevel = Mute_Level(nm);
            return 1;
        }
        n++;
    }
    return 0;
}

static int PlayerCount()
{
    char name[64]; float level = 1.0f;
    int n = 0;
    while (n < 64 && PlayerRow(n, name, sizeof(name), &level)) n++;
    return n;
}

static void DrawPlayers(GfxDevice* d, float screenW, float screenH)
{
    if (!g_playersOpen) return;

    const float pad = 14.0f * g_scale;
    const float lh  = (Text_LineHeight() + 4) * g_scale;
    const int   total = PlayerCount();

    int rows = total > 0 ? total : 1;
    if (rows > 12) rows = 12;

    const float w = g_cfg.uiMaxWidth * g_scale;
    const float h = pad * 2.0f + lh * (rows + 3);
    const float x = (screenW - w) * 0.5f;
    const float y = (screenH - h) * 0.5f;

    Gfx_FillRect(d, x, y, w, h, C_PANEL);
    Gfx_FrameRect(d, x, y, w, h, 1.0f * g_scale, C_PANEL_EDGE);
    Gfx_FillRect(d, x, y, w, 2.0f * g_scale, C_ACCENT);

    float cy = y + pad;
    DrawText(d, x + pad, cy, C_ACCENT, "PLAYERS");
    cy += lh;
    Gfx_FillRect(d, x + pad, cy, w - pad * 2.0f, 1.0f * g_scale, C_PANEL_EDGE);
    cy += lh * 0.5f;

    if (total == 0) {
        DrawText(d, x + pad, cy, C_TEXT_DIM, "nobody in earshot");
    } else {
        if (g_playersSel >= total) g_playersSel = total - 1;
        if (g_playersSel < 0)      g_playersSel = 0;

        for (int i = 0; i < rows; i++) {
            char name[64]; float level = 1.0f;
            if (!PlayerRow(i, name, sizeof(name), &level)) break;

            const float ry = cy + i * lh;
            const bool sel = (i == g_playersSel);
            if (sel) Gfx_FillRect(d, x + pad * 0.5f, ry - 2.0f * g_scale, w - pad, lh, C_SEL);

            char row[192];
            if (level <= 0.001f)
                _snprintf_s(row, sizeof(row), _TRUNCATE, "[muted]  %s", name);
            else if (level < 0.999f)
                _snprintf_s(row, sizeof(row), _TRUNCATE, "[%3.0f%%]   %s",
                            level * 100.0f, name);
            else
                _snprintf_s(row, sizeof(row), _TRUNCATE, "         %s", name);

            char fitted[192];
            FitText(row, w - pad * 2.5f, fitted, sizeof(fitted));
            DrawText(d, x + pad, ry, level <= 0.001f ? C_TEXT_DIM : C_TEXT, fitted);
        }
    }

    const char* help = "Ctrl+Up/Down select   Ctrl+Left/Right volume   "
                       "Ctrl+Enter mute   Ctrl+S save";
    char fitted[224];
    FitText(help, w - pad * 2.0f, fitted, sizeof(fitted));
    DrawText(d, x + pad, y + h - pad - Text_LineHeight() * g_scale, C_TEXT_DIM, fitted);
}

// ---------------------------------------------------------------- input

static bool GameHasFocus()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static bool KeyHeld(int vk)
{
    return GameHasFocus()
        && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0
        && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static bool Pressed(int slot, int vk)
{
    const bool down = KeyHeld(vk);
    const bool edge = down && !g_keyDown[slot];
    g_keyDown[slot] = down;
    return edge;
}

// The same, but a held key keeps firing -- so crossing a long settings list is
// one press rather than twenty.
//
// Timed like a keyboard's own repeat rather than invented: a pause first, so a
// deliberate single press never doubles, then a steady stream. Much faster is
// unusable on a list where overshooting means going back.
#define KEY_REPEAT_DELAY_MS 400
#define KEY_REPEAT_RATE_MS   60

static DWORD g_keyRepeatAt[10] = {0};

static bool PressedRepeat(int slot, int vk)
{
    const bool down = KeyHeld(vk);
    const DWORD now = GetTickCount();
    bool fire = false;

    if (down && !g_keyDown[slot]) {
        fire = true;
        g_keyRepeatAt[slot] = now + KEY_REPEAT_DELAY_MS;
    } else if (down) {
        // Signed difference, so this still behaves across the tick counter's
        // 49.7-day wrap instead of holding the key down for a month.
        if ((long)(now - g_keyRepeatAt[slot]) >= 0) {
            fire = true;
            g_keyRepeatAt[slot] = now + KEY_REPEAT_RATE_MS;
        }
    }
    g_keyDown[slot] = down;
    return fire;
}

static void PollInput(const RadioStatus& st)
{
    // Settings takes the arrow keys while it is open, so it is handled first
    // and swallows them -- otherwise both panels would move at once.
    if (Pressed(5, g_cfg.uiSettingsKey)) {
        Settings_CancelCapture();
        g_setOpen = !g_setOpen;
        if (g_setOpen) {
            g_listOpen = false;              // one panel at a time
            if (Settings_IsHeader(g_setSel) || Settings_IsText(g_setSel))
                SettingsMove(+1);
        }
        Log("ui: settings %s", g_setOpen ? "open" : "closed");
    }

    if (Pressed(8, g_cfg.uiPlayersKey)) {
        g_playersOpen = !g_playersOpen;
        if (g_playersOpen) { g_setOpen = false; g_listOpen = false; g_playersSel = 0; }
        Log("ui: players %s", g_playersOpen ? "open" : "closed");
    }

    if (g_playersOpen) {
        const int total = PlayerCount();
        if (PressedRepeat(1, VK_DOWN) && total) g_playersSel = (g_playersSel + 1) % total;
        if (PressedRepeat(2, VK_UP)   && total) g_playersSel = (g_playersSel + total - 1) % total;
        char selName[64]; float selLevel = 1.0f;
        const bool haveSel = total && PlayerRow(g_playersSel, selName,
                                                sizeof(selName), &selLevel) != 0;

        if (Pressed(9, VK_RETURN) && haveSel) Mute_Toggle(selName);

        // Left and right trim the level, because "a bit quieter" is a far more
        // common wish than "silence them completely".
        if (PressedRepeat(6, VK_RIGHT) && haveSel)
            Mute_SetLevel(selName, selLevel + 0.1f);
        if (PressedRepeat(7, VK_LEFT) && haveSel)
            Mute_SetLevel(selName, selLevel - 0.1f);

        if (Pressed(3, 'S')) { Mute_Save(); g_savedAt = GetTickCount(); }
        if (Pressed(4, VK_ESCAPE)) g_playersOpen = false;
        return;
    }

    if (g_setOpen) {
        // While capturing, the whole keyboard belongs to the capture -- nothing
        // else may act on a keystroke, or binding "Down" would also scroll.
        if (Settings_IsCapturing()) {
            Settings_PollCapture();
            return;
        }

        if (PressedRepeat(1, VK_DOWN))  SettingsMove(+1);
        if (PressedRepeat(2, VK_UP))    SettingsMove(-1);
        // Left and right repeat only on a NUMBER. Held on a switch they
        // would flip it twenty times a second and leave it wherever the
        // release happened to fall; on a key row they would cycle the
        // binding past the one you wanted.
        const bool ranged = Settings_IsRanged(g_setSel);
        if (ranged ? PressedRepeat(6, VK_RIGHT) : Pressed(6, VK_RIGHT))
            Settings_Adjust(g_setSel, +1);
        if (ranged ? PressedRepeat(7, VK_LEFT) : Pressed(7, VK_LEFT))
            Settings_Adjust(g_setSel, -1);
        if (Pressed(9, VK_RETURN) && Settings_IsKeyRow(g_setSel))
            Settings_BeginCapture(g_setSel);
        if (Pressed(3, 'S'))    { Settings_Save(); g_savedAt = GetTickCount(); }
        if (Pressed(4, VK_ESCAPE)) g_setOpen = false;
        return;
    }

    if (Pressed(0, g_cfg.uiListKey)) {
        g_listOpen = !g_listOpen;
        if (g_listOpen) {
            g_selection = (st.trackIndex >= 0) ? st.trackIndex : 0;
            g_scroll = 0;
        }
        Log("ui: music list %s", g_listOpen ? "open" : "closed");
    }

    if (!g_listOpen) return;

    const Playlist* pl = Radio_GroupAt(Radio_CurrentGroupIndex());
    if (!pl || pl->count <= 0) return;

    if (PressedRepeat(1, VK_DOWN)) g_selection++;
    if (PressedRepeat(2, VK_UP))   g_selection--;
    if (g_selection < 0)            g_selection = pl->count - 1;
    if (g_selection >= pl->count)   g_selection = 0;

    if (Pressed(3, VK_RETURN)) {
        Log("ui: play track %d (%s)", g_selection, pl->track[g_selection]);
        Radio_PlayTrackIndex(g_selection);
    }
    if (Pressed(4, VK_ESCAPE)) g_listOpen = false;
}

// ---------------------------------------------------------------- lifecycle

// The cover cache's slot choice, which needs no device either -- it only picks
// an index. Worth pinning because the failure mode is silent: the panel looks
// exactly right while re-uploading a texture per row per frame.
//
// Slots are faked by writing a sentinel into `tex`. Nothing here goes near the
// GPU, and everything is put back before returning.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestArtSlots()
{
    ArtTexSlot saved[ART_TEX_SLOTS];
    const DWORD savedClock = g_artClock;
    memcpy(saved, g_artTex, sizeof(saved));
    memset(g_artTex, 0, sizeof(g_artTex));
    g_artClock = 0;

    GfxTexture* const fake = (GfxTexture*)(void*)&g_artClock;   // never dereferenced
    int bad = 0;

    // Fill every slot, as drawing one cover per row does.
    for (int i = 0; i < ART_TEX_SLOTS; i++) {
        const int slot = ArtSlotFor((unsigned __int64)(1000 + i));
        if (g_artTex[slot].tex) { bad |= 1; break; }      // reused an occupied slot
        g_artTex[slot].tex  = fake;
        g_artTex[slot].hash = (unsigned __int64)(1000 + i);
    }

    // The point of the whole exercise: asking for the same set again, in the
    // same order, hits every time. One slot would miss on every single one.
    for (int i = 0; i < ART_TEX_SLOTS; i++) {
        const int slot = ArtSlotFor((unsigned __int64)(1000 + i));
        if (g_artTex[slot].hash != (unsigned __int64)(1000 + i)) bad |= 2;
        if (!g_artTex[slot].tex) bad |= 4;
    }

    // A ninth cover has to evict something, and it must be the one nobody has
    // asked for in the longest -- which after the sweep above is the first.
    {
        const int slot = ArtSlotFor(9999);
        if (g_artTex[slot].hash != 1000) bad |= 8;
        g_artTex[slot].hash = 9999;
    }

    // ...and now the SECOND-oldest is the oldest. An eviction policy that just
    // kept picking slot 0 would pass the check above and fail this one.
    {
        const int slot = ArtSlotFor(8888);
        if (g_artTex[slot].hash != 1001) bad |= 16;
    }

    // An empty slot is always preferred to evicting a live one.
    memset(g_artTex, 0, sizeof(g_artTex));
    g_artTex[0].tex = fake; g_artTex[0].hash = 77; g_artTex[0].used = 1;
    {
        const int slot = ArtSlotFor(78);
        if (slot == 0) bad |= 32;
    }

    memcpy(g_artTex, saved, sizeof(saved));
    g_artClock = savedClock;
    return bad;
}

// The scroll maths needs no device, so "can you actually reach the credits" is
// answerable on a build machine rather than by squinting at the game.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestScrollFor(
    int sel, int scroll, int rows, int total)
{
    return Settings_ScrollFor(sel, scroll, rows, total);
}

// Ellipsising needs no device -- only GDI metrics -- so the thing that keeps a
// long song title inside its panel can be asserted on a build machine.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestFitText(
    const char* s, float maxW, char* out, int cap, float* outWidth)
{
    if (!Text_Init(g_cfg.uiFontFace[0] ? g_cfg.uiFontFace : "Arial",
                   g_cfg.uiFontSize ? g_cfg.uiFontSize : 16, 700))
        return 0;

    g_scale = 1.0f;
    FitText(s, maxW, out, cap);
    if (outWidth) *outWidth = TextWidth(out);

    Text_Shutdown();
    return 1;
}

void Overlay_OnDeviceLost()
{
    ReleaseArtTexture();
    Text_ReleaseTextures();
    g_texturesUp = false;
}


void Overlay_OnEndScene(GfxDevice* dev)
{
    if (!g_cfg.uiEnabled || !dev) return;

    // Rebuild the font when the settings screen changes it. The cache is keyed
    // on the string alone, so every existing texture is the wrong size the
    // moment the point size moves -- Text_Init releases them.
    static int  s_fontSize = 0, s_fontWeight = 0;
    static char s_fontFace[64] = {0};
    const bool fontChanged = g_texturesUp &&
        (s_fontSize != g_cfg.uiFontSize || s_fontWeight != g_cfg.uiFontWeight ||
         strcmp(s_fontFace, g_cfg.uiFontFace) != 0);

    if (!g_texturesUp || fontChanged) {
        if (!Text_Init(g_cfg.uiFontFace, g_cfg.uiFontSize, g_cfg.uiFontWeight))
            { g_cfg.uiEnabled = 0; return; }
        s_fontSize   = g_cfg.uiFontSize;
        s_fontWeight = g_cfg.uiFontWeight;
        strncpy_s(s_fontFace, sizeof(s_fontFace), g_cfg.uiFontFace, _TRUNCATE);
        g_texturesUp = true;
    }

    RadioStatus st;
    Radio_GetStatus(&st);

    // Track changes drive the auto-hide timer.
    if (strcmp(st.track, g_lastTrack) != 0) {
        strncpy_s(g_lastTrack, sizeof(g_lastTrack), st.track, _TRUNCATE);
        g_lastChange = GetTickCount();
    }

    // Before Gfx_Begin, deliberately. Hotkeys are not a drawing concern, and
    // putting them after the state capture meant that if capture ever failed
    // the keys went dead too -- so the one way to change a setting, including
    // the one that turns the overlay off, would be gone exactly when the
    // overlay was misbehaving.
    PollInput(st);

    // "The menu does not open" has too many possible causes to tell apart from
    // the outside: no frames, no focus, the key never seen, or drawing that
    // silently fails. Count all four and say so a few times early on, then stop.
    {
        static DWORD s_next = 0, s_frames = 0, s_focus = 0, s_ctrl = 0, s_key = 0, s_fail = 0;
        static int   s_said = 0;
        s_frames++;
        if (GameHasFocus()) s_focus++;
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) s_ctrl++;
        if (GetAsyncKeyState(g_cfg.uiSettingsKey) & 0x8000) s_key++;

        const DWORD now = GetTickCount();
        if (!s_next) s_next = now + 15000;
        if (s_said < 4 && now >= s_next) {
            s_next = now + 15000;
            s_said++;
            Log("overlay: %u frames, focus %u, ctrl %u, key 0x%02X %u, gfxBegin fails %u",
                s_frames, s_focus, s_ctrl, g_cfg.uiSettingsKey, s_key, s_fail);
        }
        g_beginFails = &s_fail;
    }

    // Gfx_Begin hands back the back-buffer size, so the layout scales rather
    // than sitting in a corner of a 4K screen at 1080p proportions. From here
    // on the device state is ours, so every path out must reach Gfx_End.
    unsigned bbW = 0, bbH = 0;
    if (!Gfx_Begin(dev, &bbW, &bbH)) { if (g_beginFails) (*g_beginFails)++; return; }

    const float screenW = (float)bbW;
    const float screenH = (float)bbH;
    g_scale = screenH / g_cfg.uiReferenceHeight;
    if (g_scale < 0.5f) g_scale = 0.5f;
    if (g_scale > 4.0f) g_scale = 4.0f;

    DrawNowPlaying(dev, st, screenW, screenH);
    DrawOnAir(dev, screenW, screenH);
    DrawMusicList(dev, st, screenW, screenH);
    DrawSettings(dev, screenW, screenH);
    DrawPlayers(dev, screenW, screenH);
    DrawMicIndicator(dev, screenW, screenH);
    DrawAlert(dev, screenW, screenH);

    Gfx_End(dev);
}
