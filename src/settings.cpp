// An in-game settings screen, so tuning this does not mean alt-tabbing to a
// text file and reloading.
//
// Everything here is a view onto the same Config the .ini fills in -- there is
// no second copy of the truth. A change writes straight into g_cfg and is
// applied immediately, which matters because most of these are things you can
// only judge by ear while the game is running: how far a radio carries, how
// hard the music ducks, whether the jitter buffer is long enough.
//
// Saving writes back through WritePrivateProfileString, so hand-edited comments
// in the .ini survive -- it rewrites values in place rather than regenerating
// the file.

#include "common.h"
#include <stdio.h>
#include <string.h>

// SET_TEXT is a line of prose rather than a setting: no value, nothing to
// change, and the cursor steps over it exactly as it does a header.
enum SettingType { SET_BOOL, SET_INT, SET_FLOAT, SET_KEY, SET_HEADER, SET_TEXT };

struct Setting {
    const char* section;
    const char* key;
    const char* label;
    SettingType type;
    void*       target;
    float       lo, hi, step;
};

// Applied after any change. Most settings are read live every tick, but the
// spatialiser holds its own copies and the encoder has to be told.
static void ApplyChanges()
{
    Audio_ConfigureSpatial(g_cfg.spatialize != 0, g_cfg.minDistance,
                           g_cfg.maxDistance, g_cfg.rolloff, g_cfg.dopplerFactor);
}

#define B(sec,key,label,field)              { sec, key, label, SET_BOOL,  &g_cfg.field, 0,0,0 }
#define I(sec,key,label,field,lo,hi,st)     { sec, key, label, SET_INT,   &g_cfg.field, lo,hi,st }
#define F(sec,key,label,field,lo,hi,st)     { sec, key, label, SET_FLOAT, &g_cfg.field, lo,hi,st }
#define K(sec,key,label,field)              { sec, key, label, SET_KEY,   &g_cfg.field, 0,0,0 }
#define H(label)                            { NULL, NULL, label, SET_HEADER, NULL, 0,0,0 }
#define T(label)                            { NULL, NULL, label, SET_TEXT,   NULL, 0,0,0 }

static Setting g_set[] = {
    H("RADIO"),
    B("Radio", "AutoStart",          "Start on entering a vehicle", autoStart),
    B("Radio", "AutoShutOff",        "Stop on leaving",             autoShutOff),
    B("Radio", "Shuffle",            "Shuffle",                     shuffle),
    B("Radio", "DriverOnly",         "Driver only",                 driverOnly),
    B("Radio", "KeepStationRunning", "Station keeps running",       keepStationRunning),
    F("Radio", "Volume",             "Volume",                      volume, 0.0f, 1.0f, 0.05f),
    I("Radio", "FadeMs",             "Fade (ms)",                   fadeMs, 0, 3000, 50),
    B("Radio", "Normalise",          "Even out track volume",       normalise),
    B("Radio", "WatchMusicFolder",   "Notice new music files",      watchMusic),
    F("Radio", "NormaliseTargetDb",  "Target level (dB)",           normaliseTargetDb,
      -30.0f, -10.0f, 1.0f),

    H("3D AUDIO"),
    B("Audio", "Spatialize",     "Position in the world", spatialize),
    F("Audio", "MinDistance",    "Full volume within",    minDistance,  1.0f, 190.0f, 5.0f),
    // Capped at 200 on purpose -- see the clamp in config.cpp. Past it the
    // relay has already stopped forwarding and the music dies oddly.
    F("Audio", "MaxDistance",    "Silent beyond",         maxDistance, 10.0f, 200.0f, 10.0f),
    F("Audio", "Rolloff",        "Rolloff",               rolloff,      0.0f,   4.0f, 0.1f),
    F("Audio", "DopplerFactor",  "Doppler",               dopplerFactor,0.0f,   4.0f, 0.1f),
    B("Audio", "FlipHandedness", "Swap left/right",       flipHandedness),
    B("Audio", "DistanceFilter", "Muffle with distance",  distanceFilter),
    F("Audio", "DistanceFilterHz", "  Muffled to (Hz)",   distanceFilterHz,
      200.0f, 8000.0f, 100.0f),

    H("NETWORK"),
    B("Network", "Enabled",      "Hear other players",  netEnabled),
    F("Network", "RemoteVolume", "Their radio volume",  netVolume, 0.0f, 1.0f, 0.05f),
    I("Network", "SendHz",       "Position updates/sec", netSendHz, 1, 20, 1),

    H("STREAMING"),
    B("Stream", "Enabled",    "Stream songs others lack", streamEnabled),
    I("Stream", "Bitrate",    "Bitrate",                  streamBitrate, 16000, 256000, 8000),
    B("Stream", "Adaptive",   "Drop bitrate under loss",  streamAdaptive),
    I("Stream", "PrerollMs",  "Buffer before playing",    streamPrerollMs, 60, 2000, 10),
    B("Stream", "SendAlways", "Always stream (testing)",  streamSendAlways),

    // Ordered by how often you would touch it: the things people actually
    // adjust first, the technical ones last.
    H("VOICE"),
    B("Voice", "Enabled",     "Voice chat",                voiceEnabled),
    F("Voice", "Volume",      "Their voice volume",        voiceVolume, 0.0f, 1.0f, 0.05f),
    F("Voice", "MusicDuck",   "Music level while talking", voiceDuck,   0.0f, 1.0f, 0.05f),
    B("Voice", "OpenMic",     "Voice activated (no key)",  voiceOpenMic),
    F("Voice", "ActivationLevel",  "  Opens above",         voiceActivation, 0.005f, 0.50f, 0.005f),
    I("Voice", "ActivationHoldMs", "  Stays open for (ms)", voiceHoldMs, 100, 3000, 50),
    B("Voice", "TalkKeyCtrl", "Talk key needs Ctrl",       voiceKeyNeedsCtrl),
    I("Voice", "Bitrate",     "Bitrate",                   voiceBitrate, 8000, 64000, 4000),
    I("Voice", "PrerollMs",   "Buffer before playing",     voicePrerollMs, 20, 500, 10),

    // Key bindings ONLY. Anything that is not a binding belongs in the section
    // it actually concerns -- three voice settings ended up down here once,
    // purely because this header was inserted above them.
    H("CONTROLS"),
    K("Voice",   "TalkKey",     "Push to talk",     voiceKey),
    K("Hotkeys", "ToggleKey",   "Radio on/off",     keyToggle),
    K("Hotkeys", "NextKey",     "Next track",       keyNext),
    K("Hotkeys", "PrevKey",     "Previous track",   keyPrev),
    K("Hotkeys", "VolUpKey",    "Volume up",        keyVolUp),
    K("Hotkeys", "VolDownKey",  "Volume down",      keyVolDown),
    K("Hotkeys", "ReloadKey",   "Reload config",    keyReload),
    K("UI",      "ListKey",     "Music list",       uiListKey),
    K("UI",      "SettingsKey", "Settings",         uiSettingsKey),
    K("UI",      "PlayersKey",  "Players / mute",   uiPlayersKey),

    H("TRANSFER"),
    B("Transfer", "Enabled", "Send files, not just streams", transferEnabled),
    I("Transfer", "Kbps",    "Transfer rate (kbps)",         transferKbps, 32, 4000, 32),
    I("Transfer", "CacheMB", "Cache limit (MB)",             transferCacheMb, 16, 8192, 64),

    H("MUMBLE"),
    B("Discord", "Enabled",   "Show track on Discord",   discordEnabled),
    B("Mumble", "Enabled", "Publish position to Mumble", mumbleEnabled),

    H("DISPLAY"),
    I("UI", "NowPlaying",  "Now playing (0/1/2)", uiNowPlaying, 0, 2, 1),
    F("UI", "MaxWidth",    "Panel width",         uiMaxWidth, 160.0f, 1200.0f, 20.0f),
    I("UI", "OnAirRows",   "On-air rows",         uiOnAirRows, 1, 20, 1),
    F("UI", "OnAirLift",   "On-air height",       uiOnAirLift, 0.0f, 800.0f, 10.0f),
    // 24 is the ceiling because the panels are laid out around the text: past
    // it the ON THE AIR box stops being able to hold its own longest line.
    I("UI", "FontSize",    "Font size",           uiFontSize, 8, 24, 1),

    H("CREDITS"),
    T("BF42Radio -- an in-vehicle radio, proximity voice"),
    T("chat and positional audio for Battlefield 1942."),
    T(""),
    T("Created by LuccaWulf"),
    T(""),
    T("Modelled on the radio built into Battlefield"),
    T("Vietnam, reverse engineered from BfVietnam.exe:"),
    T("its MusicPlayer / MusicManager object templates,"),
    T("and the 0 key its music list has always used."),
    T(""),
    // Opus is BSD-3-clause, which asks for the notice to travel with binary
    // distributions. miniaudio asks for nothing, but it earned the line.
    T("Audio by miniaudio (public domain) and Opus"),
    T("(BSD-3-Clause, (c) Xiph.Org / Broadcom / others)."),
    T("Position published to Mumble via MumbleLink."),
};
#undef T
#undef B
#undef I
#undef F
#undef K
#undef H

static const int g_setCount = (int)(sizeof(g_set) / sizeof(g_set[0]));

int Settings_Count() { return g_setCount; }

bool Settings_IsHeader(int i)
{
    return i >= 0 && i < g_setCount && g_set[i].type == SET_HEADER;
}

// Prose, not a setting. Drawn dim and stepped over by the cursor.
bool Settings_IsText(int i)
{
    return i >= 0 && i < g_setCount && g_set[i].type == SET_TEXT;
}

const char* Settings_Label(int i)
{
    return (i >= 0 && i < g_setCount) ? g_set[i].label : "";
}

// A virtual key as something a person can read. Broad enough that anything you
// could bind shows up as itself rather than as hex.
static const char* KeyName(int vk, char* buf, int cap)
{
    if (vk >= 'A' && vk <= 'Z') { _snprintf_s(buf, cap, _TRUNCATE, "%c", (char)vk); return buf; }
    if (vk >= '0' && vk <= '9') { _snprintf_s(buf, cap, _TRUNCATE, "%c", (char)vk); return buf; }
    if (vk >= VK_F1 && vk <= VK_F24) {
        _snprintf_s(buf, cap, _TRUNCATE, "F%d", vk - VK_F1 + 1);
        return buf;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        _snprintf_s(buf, cap, _TRUNCATE, "Num%d", vk - VK_NUMPAD0);
        return buf;
    }

    switch (vk) {
        case VK_SPACE:      return "Space";
        case VK_TAB:        return "Tab";
        case VK_RETURN:     return "Enter";
        case VK_BACK:       return "Backspace";
        case VK_CAPITAL:    return "CapsLock";
        case VK_INSERT:     return "Insert";
        case VK_DELETE:     return "Delete";
        case VK_HOME:       return "Home";
        case VK_END:        return "End";
        case VK_PRIOR:      return "PageUp";
        case VK_NEXT:       return "PageDown";
        case VK_UP:         return "Up";
        case VK_DOWN:       return "Down";
        case VK_LEFT:       return "Left";
        case VK_RIGHT:      return "Right";
        case VK_OEM_3:      return "`";
        case VK_OEM_PLUS:   return "+";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_1:      return ";";
        case VK_OEM_2:      return "/";
        case VK_OEM_4:      return "[";
        case VK_OEM_5:      return "\\";
        case VK_OEM_6:      return "]";
        case VK_OEM_7:      return "'";
        case VK_MULTIPLY:   return "Num*";
        case VK_ADD:        return "Num+";
        case VK_SUBTRACT:   return "Num-";
        case VK_DIVIDE:     return "Num/";
        case VK_DECIMAL:    return "Num.";
        // Mouse 3/4/5 are worth allowing: a side button is what a lot of people
        // actually want push-to-talk on.
        case VK_MBUTTON:    return "Mouse3";
        case VK_XBUTTON1:   return "Mouse4";
        case VK_XBUTTON2:   return "Mouse5";
        default: break;
    }
    _snprintf_s(buf, cap, _TRUNCATE, "0x%02X", vk);
    return buf;
}

// ------------------------------------------------------------ key capture
//
// Cycling A..Z with the arrows could not reach a function key, a side mouse
// button or anything punctuation-shaped. Capture is the obvious answer: say
// which binding, then press the key you want.

static int  g_capIndex       = -1;
static bool g_capWaitRelease = true;

static bool IsModifierKey(int vk)
{
    switch (vk) {
        case VK_SHIFT: case VK_CONTROL: case VK_MENU:
        case VK_LSHIFT: case VK_RSHIFT:
        case VK_LCONTROL: case VK_RCONTROL:
        case VK_LMENU: case VK_RMENU:
        case VK_LWIN: case VK_RWIN:
            return true;
        default:
            return false;
    }
}

bool Settings_IsKeyRow(int i)
{
    return i >= 0 && i < g_setCount && g_set[i].type == SET_KEY;
}

// Is holding left or right on this row sensible?
//
// Only for numbers. A held arrow on a BOOL would toggle it twenty times a
// second and leave it wherever the release happened to land, and on a key row
// it would cycle bindings -- both far worse than having to press twice.
bool Settings_IsRanged(int i)
{
    return i >= 0 && i < g_setCount &&
           (g_set[i].type == SET_INT || g_set[i].type == SET_FLOAT);
}

bool Settings_IsCapturing()      { return g_capIndex >= 0; }
int  Settings_CapturingIndex()   { return g_capIndex; }
void Settings_CancelCapture()    { g_capIndex = -1; }

void Settings_BeginCapture(int i)
{
    if (!Settings_IsKeyRow(i)) return;
    g_capIndex = i;
    // You arrived here by pressing Ctrl+Enter, and capturing that would be
    // absurd -- so nothing is taken until every key is up.
    g_capWaitRelease = true;
}

// Called every frame while the settings screen is open.
void Settings_PollCapture()
{
    if (g_capIndex < 0) return;

    if (g_capWaitRelease) {
        for (int vk = 1; vk < 255; vk++)
            if (GetAsyncKeyState(vk) & 0x8000) return;
        g_capWaitRelease = false;
        return;
    }

    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
        Log("settings: rebind cancelled");
        g_capIndex = -1;
        return;
    }

    for (int vk = 1; vk < 255; vk++) {
        if (vk == VK_ESCAPE) continue;
        if (IsModifierKey(vk)) continue;
        // Left and right mouse are the game's fire and aim; binding either
        // would make this unusable the moment you closed the screen.
        if (vk == VK_LBUTTON || vk == VK_RBUTTON) continue;
        if (!(GetAsyncKeyState(vk) & 0x8000)) continue;

        *(int*)g_set[g_capIndex].target = vk;
        char kb[16];
        Log("settings: %s bound to %s", g_set[g_capIndex].label,
            KeyName(vk, kb, sizeof(kb)));
        g_capIndex = -1;
        return;
    }
}

// The index of another binding using the same key, or -1. Two things on one key
// is not fatal, but it is always a mistake, and it is invisible without this.
int Settings_ConflictWith(int i)
{
    if (!Settings_IsKeyRow(i)) return -1;
    const int mine = *(int*)g_set[i].target;

    for (int j = 0; j < g_setCount; j++) {
        if (j == i || !Settings_IsKeyRow(j)) continue;
        if (*(int*)g_set[j].target == mine) return j;
    }
    return -1;
}

void Settings_ValueText(int i, char* out, int cap)
{
    if (i < 0 || i >= g_setCount || cap <= 0) { if (cap) out[0] = 0; return; }
    const Setting& s = g_set[i];
    out[0] = 0;

    switch (s.type) {
        case SET_HEADER:
        case SET_TEXT: break;
        case SET_BOOL:
            _snprintf_s(out, cap, _TRUNCATE, "%s", *(int*)s.target ? "on" : "off");
            break;
        case SET_INT: {
            const int v = *(int*)s.target;
            // Bitrates read better in kbps than as six digits.
            if (v >= 8000 && strstr(s.key, "Bitrate"))
                _snprintf_s(out, cap, _TRUNCATE, "%d kbps", v / 1000);
            else
                _snprintf_s(out, cap, _TRUNCATE, "%d", v);
            break;
        }
        case SET_FLOAT:
            _snprintf_s(out, cap, _TRUNCATE, "%.2f", *(float*)s.target);
            break;
        case SET_KEY: {
            if (i == g_capIndex) {
                _snprintf_s(out, cap, _TRUNCATE, "press a key...");
                break;
            }
            char kb[16];
            const char* nm = KeyName(*(int*)s.target, kb, sizeof(kb));
            // Nearly everything is Ctrl-gated, because we cannot swallow a
            // keystroke the way the engine can and a bare key would still reach
            // the game underneath. Showing the modifier makes that visible.
            const bool ctrl = (strcmp(s.key, "TalkKey") != 0) || g_cfg.voiceKeyNeedsCtrl;
            if (Settings_ConflictWith(i) >= 0)
                _snprintf_s(out, cap, _TRUNCATE, "%s%s  !", ctrl ? "Ctrl+" : "", nm);
            else
                _snprintf_s(out, cap, _TRUNCATE, "%s%s", ctrl ? "Ctrl+" : "", nm);
            break;
        }
    }
}

// direction is -1 or +1. Booleans flip, numbers step and clamp, keys walk
// through the alphabet because a full key-capture mode is more UI than this
// screen deserves.
void Settings_Adjust(int i, int direction)
{
    if (i < 0 || i >= g_setCount) return;
    const Setting& s = g_set[i];

    switch (s.type) {
        case SET_HEADER:
        case SET_TEXT: return;
        case SET_BOOL:
            *(int*)s.target = *(int*)s.target ? 0 : 1;
            break;
        case SET_INT: {
            int v = *(int*)s.target + direction * (int)s.step;
            if (v < (int)s.lo) v = (int)s.lo;
            if (v > (int)s.hi) v = (int)s.hi;
            *(int*)s.target = v;
            break;
        }
        case SET_FLOAT: {
            float v = *(float*)s.target + direction * s.step;
            // Snap to the step grid FIRST, anchored at the minimum, then clamp.
            // Rounding after clamping can push the value back out of range --
            // a low of 1.0 with a step of 5.0 rounds straight down to 0.
            v = s.lo + (float)((int)((v - s.lo) / s.step + 0.5f)) * s.step;
            if (v < s.lo) v = s.lo;
            if (v > s.hi) v = s.hi;
            *(float*)s.target = v;
            break;
        }
        case SET_KEY:
            // Left/right does nothing on a binding -- there is no meaningful
            // order to step through. Ctrl+Enter starts a capture instead.
            return;
    }
    ApplyChanges();
}

// Writes every value back. WritePrivateProfileString edits in place, so the
// comments explaining all of this survive the round trip.
int Settings_Save()
{
    int written = 0;
    for (int i = 0; i < g_setCount; i++) {
        const Setting& s = g_set[i];
        if (s.type == SET_HEADER || s.type == SET_TEXT) continue;

        char val[64];
        switch (s.type) {
            case SET_BOOL:
            case SET_INT:
                _snprintf_s(val, sizeof(val), _TRUNCATE, "%d", *(int*)s.target);
                break;
            case SET_KEY:
                _snprintf_s(val, sizeof(val), _TRUNCATE, "0x%02X", *(int*)s.target);
                break;
            case SET_FLOAT:
                _snprintf_s(val, sizeof(val), _TRUNCATE, "%.3f", *(float*)s.target);
                break;
            default: continue;
        }
        if (WritePrivateProfileStringA(s.section, s.key, val, ConfigIniPath()))
            written++;
    }
    Log("settings: saved %d value(s) to %s", written, ConfigIniPath());
    return written;
}

// ---------------------------------------------------------------- self-test

extern "C" __declspec(dllexport) int BF42Radio_SelfTestSettingsCount()
{
    return g_setCount;
}

// Walks every setting to both ends of its range and checks it clamps, that a
// bool really toggles, and that the value text is never empty for a real row.
// Every row must sit under a header it actually belongs to.
//
// The invariant that is checkable mechanically: CONTROLS holds key bindings and
// nothing else, and no binding lives anywhere else. That is exactly the mistake
// that happened -- inserting the CONTROLS header above three voice settings
// silently reparented them -- and it is invisible reading the source, because
// the rows themselves never changed.
//
// Returns 1, or -(index + 1) of the first row in the wrong place.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestSectionSanity()
{
    const char* section = "";
    for (int i = 0; i < g_setCount; i++) {
        if (g_set[i].type == SET_HEADER) { section = g_set[i].label; continue; }
        if (g_set[i].type == SET_TEXT) continue;

        const bool inControls = (strcmp(section, "CONTROLS") == 0);
        const bool isKey      = (g_set[i].type == SET_KEY);
        if (isKey != inControls) return -(i + 1);
    }
    return 1;
}

// Reports which header a row sits under, so a failure can name the row rather
// than just its index.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestSectionOf(
    int index, char* sectionOut, int sectionCap, char* labelOut, int labelCap)
{
    if (index < 0 || index >= g_setCount) return 0;
    const char* section = "";
    for (int i = 0; i <= index; i++)
        if (g_set[i].type == SET_HEADER) section = g_set[i].label;
    if (sectionOut && sectionCap > 0)
        strncpy_s(sectionOut, sectionCap, section, _TRUNCATE);
    if (labelOut && labelCap > 0)
        strncpy_s(labelOut, labelCap, g_set[index].label, _TRUNCATE);
    return 1;
}

// The row's kind, so a test can tell a credit line from a setting.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestRowKind(int index)
{
    if (index < 0 || index >= g_setCount) return -1;
    return (int)g_set[index].type;
}

// Key rows, conflicts and capture -- all testable without a keyboard except the
// keystroke itself, which is the one part a person has to do.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestKeyRows(
    int* outKeyRows, int* outConflicts, char* firstName, int nameCap)
{
    int keys = 0, clashes = 0, firstKeyIdx = -1;
    for (int i = 0; i < g_setCount; i++) {
        if (!Settings_IsKeyRow(i)) continue;
        if (firstKeyIdx < 0) firstKeyIdx = i;
        keys++;
        if (Settings_ConflictWith(i) >= 0) clashes++;
    }
    if (outKeyRows)   *outKeyRows = keys;
    if (outConflicts) *outConflicts = clashes;
    if (firstName && nameCap > 0 && firstKeyIdx >= 0)
        Settings_ValueText(firstKeyIdx, firstName, nameCap);
    return firstKeyIdx;
}

// Forces a binding and reads back how it renders, which is how the name table
// gets checked across the ranges (letters, function keys, numpad, mouse).
extern "C" __declspec(dllexport) int BF42Radio_SelfTestBindKey(
    int index, int vk, char* out, int cap)
{
    if (!Settings_IsKeyRow(index)) return 0;
    *(int*)g_set[index].target = vk;
    Settings_ValueText(index, out, cap);
    return 1;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestSettingsSweep()
{
    for (int i = 0; i < g_setCount; i++) {
        const Setting& s = g_set[i];
        if (s.type == SET_HEADER || s.type == SET_TEXT) continue;

        char text[64];
        Settings_ValueText(i, text, sizeof(text));
        if (!text[0]) return -(i + 1000);

        if (s.type == SET_BOOL) {
            const int before = *(int*)s.target;
            Settings_Adjust(i, +1);
            if (*(int*)s.target == before) return -(i + 2000);
            Settings_Adjust(i, +1);
            if (*(int*)s.target != before) return -(i + 3000);
            continue;
        }

        if (s.type == SET_INT) {
            const int before = *(int*)s.target;
            for (int n = 0; n < 400; n++) Settings_Adjust(i, +1);
            if (*(int*)s.target > (int)s.hi) return -(i + 4000);
            for (int n = 0; n < 800; n++) Settings_Adjust(i, -1);
            if (*(int*)s.target < (int)s.lo) return -(i + 5000);
            *(int*)s.target = before;
            continue;
        }

        if (s.type == SET_FLOAT) {
            const float before = *(float*)s.target;
            for (int n = 0; n < 400; n++) Settings_Adjust(i, +1);
            if (*(float*)s.target > s.hi + 0.001f) return -(i + 6000);
            for (int n = 0; n < 800; n++) Settings_Adjust(i, -1);
            if (*(float*)s.target < s.lo - 0.001f) return -(i + 7000);
            *(float*)s.target = before;
            continue;
        }
    }
    return g_setCount;
}
