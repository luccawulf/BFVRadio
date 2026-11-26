#include "common.h"
#include "gfx.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

char   g_dllDir[MAX_PATH] = {0};
Config g_cfg;

static char g_iniPath[MAX_PATH];
static char g_logPath[MAX_PATH];
static CRITICAL_SECTION g_logLock;
static bool g_logReady = false;

const char* ConfigIniPath() { return g_iniPath; }

void Log(const char* fmt, ...)
{
    if (!g_logReady) return;

    char line[1024];
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%02d:%02d:%02d.%03d] ",
                        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(line + n, sizeof(line) - n, _TRUNCATE, fmt, ap);
    va_end(ap);

    EnterCriticalSection(&g_logLock);
    FILE* f = NULL;
    if (fopen_s(&f, g_logPath, "a") == 0 && f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
    LeaveCriticalSection(&g_logLock);
}

static float IniFloat(const char* section, const char* key, float def)
{
    char buf[64], defbuf[64];
    _snprintf_s(defbuf, sizeof(defbuf), _TRUNCATE, "%.6f", def);
    GetPrivateProfileStringA(section, key, defbuf, buf, sizeof(buf), g_iniPath);
    return (float)atof(buf);
}

static int IniInt(const char* section, const char* key, int def)
{
    return (int)GetPrivateProfileIntA(section, key, def, g_iniPath);
}

// Accepts either a decimal or a 0x-prefixed hex address.
static unsigned int IniAddr(const char* section, const char* key, unsigned int def)
{
    char buf[64], defbuf[64];
    _snprintf_s(defbuf, sizeof(defbuf), _TRUNCATE, "0x%08X", def);
    GetPrivateProfileStringA(section, key, defbuf, buf, sizeof(buf), g_iniPath);
    return (unsigned int)strtoul(buf, NULL, 0);
}

// Pulls the value out of a line like:  game.setPlayerName "SiMPLE | LuccaWulf"
// Returns false if the key is not in the file at all.
static bool ConValue(const char* path, const char* key, char* out, int cap)
{
    FILE* f = NULL;
    if (fopen_s(&f, path, "r") != 0 || !f) return false;

    bool found = false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        const char* k = strstr(line, key);
        if (!k) continue;
        const char* q = strchr(k, '"');
        if (!q) continue;
        const char* e = strchr(q + 1, '"');
        if (!e || e <= q + 1) continue;

        int n = (int)(e - q - 1);
        if (n >= cap) n = cap - 1;
        memcpy(out, q + 1, n);
        out[n] = 0;
        found = true;
        break;
    }
    fclose(f);
    return found;
}

// The name the player actually uses in game, so other people see that rather
// than "Player". Both games keep it two files deep, under their own mod name:
//
//   Mods/<mod>/Settings/Profile.con         -> game.setProfile "LW"
//   Mods/<mod>/Settings/Profiles/LW/GeneralOptions.con
//                                           -> game.setPlayerName "..."
//
// Read from disk rather than memory because it needs no offsets and cannot
// break on a different build. It is resolved once at load, so renaming yourself
// mid-session will not follow until you restart -- an acceptable trade for not
// having another version-specific pointer chain to maintain.
static bool ResolvePlayerName(char* out, int cap)
{
    static const char* kMods[] = GAME_MODS;

    for (int m = 0; m < GAME_MOD_COUNT; m++) {
        char profilePath[MAX_PATH], profile[64];
        _snprintf_s(profilePath, sizeof(profilePath), _TRUNCATE,
                    "%s\\Mods\\%s\\Settings\\Profile.con", g_dllDir, kMods[m]);
        if (!ConValue(profilePath, "setProfile", profile, sizeof(profile))) continue;

        char optionsPath[MAX_PATH];
        _snprintf_s(optionsPath, sizeof(optionsPath), _TRUNCATE,
                    "%s\\Mods\\%s\\Settings\\Profiles\\%s\\GeneralOptions.con",
                    g_dllDir, kMods[m], profile);
        if (ConValue(optionsPath, "setPlayerName", out, cap) && out[0]) {
            Log("config: player name \"%s\" (profile \"%s\", mod %s)",
                out, profile, kMods[m]);
            return true;
        }
    }
    return false;
}

void LoadConfig()
{
    g_cfg.enabled            = IniInt  ("Radio", "Enabled",            1);
    g_cfg.autoStart          = IniInt  ("Radio", "AutoStart",          1);
    g_cfg.autoShutOff        = IniInt  ("Radio", "AutoShutOff",        1);
    g_cfg.shuffle            = IniInt  ("Radio", "Shuffle",            1);
    g_cfg.driverOnly         = IniInt  ("Radio", "DriverOnly",         0);
    g_cfg.keepStationRunning = IniInt  ("Radio", "KeepStationRunning", 1);
    g_cfg.volume             = IniFloat("Radio", "Volume",             0.55f);
    g_cfg.fadeMs             = IniInt  ("Radio", "FadeMs",             350);
    g_cfg.startMuted         = IniInt  ("Radio", "StartMuted",         0);
    g_cfg.normalise          = IniInt  ("Radio", "Normalise",          1);
    g_cfg.normaliseTargetDb  = IniFloat("Radio", "NormaliseTargetDb", -18.0f);
    g_cfg.watchMusic         = IniInt  ("Radio", "WatchMusicFolder",   1);

    g_cfg.spatialize      = IniInt  ("Audio", "Spatialize",     1);
    g_cfg.minDistance     = IniFloat("Audio", "MinDistance",    20.0f);
    g_cfg.maxDistance     = IniFloat("Audio", "MaxDistance",    160.0f);

    // How far WE keep playing has to stay inside how far the RELAY is willing
    // to forward. Those are two independent numbers -- attenuation here,
    // BFR_DEFAULT_RANGE (220) on the daemon -- and the defaults only agree
    // because 160 is comfortably under it.
    //
    // Raise this past the relay's range and you open a band where the client
    // still expects audible music that will never arrive: the stream simply
    // stops mid-song and what you hear is whatever had already been buffered.
    // 200 leaves a margin under 220 for a listener drifting across the edge.
    if (g_cfg.maxDistance > 200.0f) g_cfg.maxDistance = 200.0f;
    if (g_cfg.maxDistance < 10.0f)  g_cfg.maxDistance = 10.0f;
    // Full volume can never extend past the point we are supposed to be silent.
    if (g_cfg.minDistance > g_cfg.maxDistance - 10.0f)
        g_cfg.minDistance = g_cfg.maxDistance - 10.0f;
    if (g_cfg.minDistance < 1.0f) g_cfg.minDistance = 1.0f;
    g_cfg.rolloff         = IniFloat("Audio", "Rolloff",        1.0f);
    g_cfg.dopplerFactor   = IniFloat("Audio", "DopplerFactor",  1.0f);
    g_cfg.flipHandedness  = IniInt  ("Audio", "FlipHandedness", 1);
    g_cfg.distanceFilter  = IniInt  ("Audio", "DistanceFilter",   1);
    g_cfg.distanceFilterHz= IniFloat("Audio", "DistanceFilterHz", 700.0f);
    // Below a few hundred Hz there is nothing left but rumble; above a few
    // thousand the effect stops being audible at all.
    if (g_cfg.distanceFilterHz < 200.0f)   g_cfg.distanceFilterHz = 200.0f;
    if (g_cfg.distanceFilterHz > 8000.0f)  g_cfg.distanceFilterHz = 8000.0f;
    GetPrivateProfileStringA("Audio", "Backend", "",
                             g_cfg.audioBackend, sizeof(g_cfg.audioBackend),
                             g_iniPath);

    g_cfg.useVehicleChain    = IniInt ("Vehicle", "UseVehicleChain",     GAME_USE_CHAIN_DEFAULT);
    g_cfg.playerMgrAddress   = IniAddr("Vehicle", "PlayerMgrAddress",    GAME_PLAYERMGR_ADDR);
    g_cfg.entityMgrAddress   = IniAddr("Vehicle", "EntityMgrAddress",    GAME_ENTITYMGR_ADDR);
    g_cfg.getNameThunkAddress= IniAddr("Vehicle", "GetNameThunkAddress", GAME_GETNAME_THUNK);
    g_cfg.localIdVecOffset   = IniAddr("Vehicle", "LocalIdVecOffset",    GAME_LOCAL_ID_VEC);
    g_cfg.tickMs             = IniInt ("Vehicle", "TickMs",              100);
    g_cfg.exitGraceTicks     = IniInt ("Vehicle", "ExitGraceTicks",      3);
    if (g_cfg.exitGraceTicks < 1)  g_cfg.exitGraceTicks = 1;
    if (g_cfg.exitGraceTicks > 20) g_cfg.exitGraceTicks = 20;
    g_cfg.abandonedTimeoutSec = IniInt("Vehicle", "AbandonedTimeoutSec", 180);
    if (g_cfg.abandonedTimeoutSec < 10)   g_cfg.abandonedTimeoutSec = 10;
    if (g_cfg.abandonedTimeoutSec > 3600) g_cfg.abandonedTimeoutSec = 3600;

    g_cfg.uiEnabled           = IniInt  ("UI", "Enabled",           1);
    GetPrivateProfileStringA("UI", "FontFace", "Arial",
                             g_cfg.uiFontFace, sizeof(g_cfg.uiFontFace), g_iniPath);
    g_cfg.uiFontSize          = IniInt  ("UI", "FontSize",          16);
    g_cfg.uiFontWeight        = IniInt  ("UI", "FontWeight",        700);
    g_cfg.uiReferenceHeight   = IniFloat("UI", "ReferenceHeight",   1080.0f);
    g_cfg.uiNowPlaying        = IniInt  ("UI", "NowPlaying",        1);
    g_cfg.uiNowPlayingSeconds = IniFloat("UI", "NowPlayingSeconds", 6.0f);
    g_cfg.uiNowPlayingX       = IniFloat("UI", "NowPlayingX",       24.0f);
    // Negative counts back from the bottom of the screen, so a bigger magnitude
    // sits higher. 140 rather than 110 to clear BF1942's own bottom-left HUD --
    // the health and repair icons live exactly where the panel used to.
    g_cfg.uiNowPlayingY       = IniFloat("UI", "NowPlayingY",       -140.0f);
    g_cfg.uiListKey           = IniInt  ("UI", "ListKey",           '0');
    g_cfg.uiListRows          = IniInt  ("UI", "ListRows",          12);
    g_cfg.uiMaxWidth          = IniFloat("UI", "MaxWidth",          420.0f);
    g_cfg.uiOnAirRows         = IniInt  ("UI", "OnAirRows",         8);
    // Extra gap above the now-playing panel. The two are anchored to the same
    // baseline, so raising NowPlayingY above already carries this up with it --
    // this is the separation between them, not an absolute position.
    g_cfg.uiOnAirLift         = IniFloat("UI", "OnAirLift",         90.0f);
    g_cfg.uiArtEnabled        = IniInt  ("UI", "Artwork",           1);
    g_cfg.uiArtSize           = IniInt  ("UI", "ArtSize",           256);
    // 64 / 128 / 256 only: anything else is snapped down to the next one so a
    // hand-edited value cannot produce an odd texture size.
    if (g_cfg.uiArtSize >= 256)     g_cfg.uiArtSize = 256;
    else if (g_cfg.uiArtSize >= 128) g_cfg.uiArtSize = 128;
    else                             g_cfg.uiArtSize = 64;
    g_cfg.mumbleEnabled       = IniInt  ("Mumble", "Enabled",       1);
    // Off by default: broadcasting what you are listening to is a choice,
    // not something a mod should start doing on your behalf.
    g_cfg.discordEnabled      = IniInt  ("Discord", "Enabled",      0);
    // The KEY of an art asset uploaded to the Discord application, not a file
    // or a URL -- Discord only shows images it is already hosting. Blank means
    // text with no icon, which is also what you get if the key does not exist.
    GetPrivateProfileStringA("Discord", "ImageKey", "logo",
                             g_cfg.discordImage, sizeof(g_cfg.discordImage), g_iniPath);
    g_cfg.uiSettingsKey       = IniInt  ("UI", "SettingsKey",       'P');
    g_cfg.uiSettingsRows      = IniInt  ("UI", "SettingsRows",      16);
    g_cfg.uiPlayersKey        = IniInt  ("UI", "PlayersKey",        'M');
    if (g_cfg.uiSettingsRows < 6)  g_cfg.uiSettingsRows = 6;
    if (g_cfg.uiSettingsRows > 30) g_cfg.uiSettingsRows = 30;

    g_cfg.netEnabled     = IniInt  ("Network", "Enabled",     1);
    GetPrivateProfileStringA("Network", "RelayHost", "",
                             g_cfg.netRelayHost, sizeof(g_cfg.netRelayHost), g_iniPath);
    g_cfg.netRelayPort   = IniInt  ("Network", "RelayPort",   0);
    g_cfg.netPortOffset  = IniInt  ("Network", "PortOffset",  GAME_PORT_OFFSET);
    GetPrivateProfileStringA("Network", "FallbackHost", "",
                             g_cfg.netFallbackHost,
                             sizeof(g_cfg.netFallbackHost), g_iniPath);
    g_cfg.netFallbackPort = IniInt("Network", "FallbackPort", GAME_FALLBACK_PORT);
    // Blank means "use my in-game name", which is what almost everyone wants.
    // Anything set here wins, for when you would rather not be identifiable.
    GetPrivateProfileStringA("Network", "Name", "",
                             g_cfg.netName, sizeof(g_cfg.netName), g_iniPath);
    if (!g_cfg.netName[0] && !ResolvePlayerName(g_cfg.netName, sizeof(g_cfg.netName)))
        strncpy_s(g_cfg.netName, sizeof(g_cfg.netName), "Player", _TRUNCATE);
    g_cfg.netSendHz      = IniInt  ("Network", "SendHz",      5);
    g_cfg.netTimeoutMs   = IniInt  ("Network", "TimeoutMs",   8000);
    g_cfg.netVolume      = IniFloat("Network", "RemoteVolume", 0.55f);
    g_cfg.netResyncTolerance = IniFloat("Network", "ResyncTolerance", 0.30f);

    g_cfg.streamEnabled    = IniInt("Stream", "Enabled",     1);
    g_cfg.streamBitrate    = IniInt("Stream", "Bitrate",     128000);
    g_cfg.streamPrerollMs  = IniInt("Stream", "PrerollMs",   250);
    g_cfg.streamSendAlways = IniInt("Stream", "SendAlways",  0);
    g_cfg.streamStatsSeconds = IniInt("Stream", "StatsSeconds", 10);
    g_cfg.streamAdaptive     = IniInt("Stream", "Adaptive",     1);

    g_cfg.voiceEnabled      = IniInt  ("Voice", "Enabled",      1);
    g_cfg.voiceBitrate      = IniInt  ("Voice", "Bitrate",      24000);
    g_cfg.voiceKey          = IniInt  ("Voice", "TalkKey",      'V');
    g_cfg.voiceKeyNeedsCtrl = IniInt  ("Voice", "TalkKeyCtrl",  1);
    g_cfg.voiceOpenMic      = IniInt  ("Voice", "OpenMic",      0);
    g_cfg.voiceActivation   = IniFloat("Voice", "ActivationLevel", 0.06f);
    g_cfg.voiceHoldMs       = IniInt  ("Voice", "ActivationHoldMs", 400);
    if (g_cfg.voiceActivation < 0.005f) g_cfg.voiceActivation = 0.005f;
    if (g_cfg.voiceActivation > 0.50f)  g_cfg.voiceActivation = 0.50f;
    if (g_cfg.voiceHoldMs < 100)  g_cfg.voiceHoldMs = 100;
    if (g_cfg.voiceHoldMs > 3000) g_cfg.voiceHoldMs = 3000;
    g_cfg.voicePrerollMs    = IniInt  ("Voice", "PrerollMs",    60);
    g_cfg.voiceVolume       = IniFloat("Voice", "Volume",       0.9f);
    g_cfg.voiceDuck         = IniFloat("Voice", "MusicDuck",    0.30f);
    if (g_cfg.voiceBitrate < 8000)   g_cfg.voiceBitrate = 8000;
    if (g_cfg.voiceBitrate > 64000)  g_cfg.voiceBitrate = 64000;
    if (g_cfg.voicePrerollMs < 20)   g_cfg.voicePrerollMs = 20;
    if (g_cfg.voicePrerollMs > 500)  g_cfg.voicePrerollMs = 500;
    if (g_cfg.voiceDuck < 0.0f)      g_cfg.voiceDuck = 0.0f;
    if (g_cfg.voiceDuck > 1.0f)      g_cfg.voiceDuck = 1.0f;

    g_cfg.transferEnabled = IniInt("Transfer", "Enabled",   1);
    g_cfg.transferKbps    = IniInt("Transfer", "Kbps",      256);
    g_cfg.transferCacheMb = IniInt("Transfer", "CacheMB",   1024);
    if (g_cfg.transferKbps < 32)      g_cfg.transferKbps = 32;
    if (g_cfg.transferKbps > 4000)    g_cfg.transferKbps = 4000;
    if (g_cfg.transferCacheMb < 16)   g_cfg.transferCacheMb = 16;
    if (g_cfg.transferCacheMb > 8192) g_cfg.transferCacheMb = 8192;

    // The ceiling is where a 40 ms packet stops fitting in one MTU; see
    // BFR_OPUS_MAX_FRAME. Above it every datagram fragments and a single lost
    // fragment costs the whole packet.
    if (g_cfg.streamBitrate < 16000)  g_cfg.streamBitrate = 16000;
    if (g_cfg.streamBitrate > 256000) g_cfg.streamBitrate = 256000;
    if (g_cfg.streamPrerollMs < 60)   g_cfg.streamPrerollMs = 60;
    if (g_cfg.streamPrerollMs > 2000) g_cfg.streamPrerollMs = 2000;

    g_cfg.keyToggle          = IniInt  ("Hotkeys", "ToggleKey",  'R');
    g_cfg.keyNext            = IniInt  ("Hotkeys", "NextKey",    'N');
    g_cfg.keyPrev            = IniInt  ("Hotkeys", "PrevKey",    'B');
    g_cfg.keyVolUp           = IniInt  ("Hotkeys", "VolUpKey",   VK_OEM_PLUS);
    g_cfg.keyVolDown         = IniInt  ("Hotkeys", "VolDownKey", VK_OEM_MINUS);
    g_cfg.keyReload          = IniInt  ("Hotkeys", "ReloadKey",  'J');

    if (g_cfg.volume < 0.0f) g_cfg.volume = 0.0f;
    if (g_cfg.volume > 1.0f) g_cfg.volume = 1.0f;
    if (g_cfg.fadeMs < 0)    g_cfg.fadeMs = 0;
    if (g_cfg.fadeMs > 5000) g_cfg.fadeMs = 5000;
    if (g_cfg.tickMs < 16)   g_cfg.tickMs = 16;
    if (g_cfg.tickMs > 2000) g_cfg.tickMs = 2000;

    if (g_cfg.minDistance < 0.1f) g_cfg.minDistance = 0.1f;
    if (g_cfg.maxDistance < g_cfg.minDistance + 1.0f)
        g_cfg.maxDistance = g_cfg.minDistance + 1.0f;
    if (g_cfg.rolloff < 0.0f)       g_cfg.rolloff = 0.0f;
    if (g_cfg.dopplerFactor < 0.0f) g_cfg.dopplerFactor = 0.0f;

    if (g_cfg.uiFontSize < 8)   g_cfg.uiFontSize = 8;
    // Same ceiling the settings menu offers. They have to agree, or a value
    // typed into the .ini would be one the menu could neither show nor undo.
    if (g_cfg.uiFontSize > 24)  g_cfg.uiFontSize = 24;
    if (g_cfg.uiOnAirLift < 0.0f)   g_cfg.uiOnAirLift = 0.0f;
    if (g_cfg.uiOnAirLift > 800.0f) g_cfg.uiOnAirLift = 800.0f;
    if (g_cfg.uiListRows < 3)   g_cfg.uiListRows = 3;
    if (g_cfg.uiListRows > 30)  g_cfg.uiListRows = 30;
    if (g_cfg.uiMaxWidth < 160.0f)  g_cfg.uiMaxWidth = 160.0f;
    if (g_cfg.uiMaxWidth > 1200.0f) g_cfg.uiMaxWidth = 1200.0f;
    // Outside this the correction stops being a correction: above about
    // -10 dBFS almost everything would be cut to the floor, and below -30
    // almost everything boosted into its own noise.
    if (g_cfg.normaliseTargetDb > -10.0f) g_cfg.normaliseTargetDb = -10.0f;
    if (g_cfg.normaliseTargetDb < -30.0f) g_cfg.normaliseTargetDb = -30.0f;
    if (g_cfg.uiOnAirRows < 1)  g_cfg.uiOnAirRows = 1;
    if (g_cfg.uiOnAirRows > 20) g_cfg.uiOnAirRows = 20;
    if (g_cfg.uiReferenceHeight < 240.0f) g_cfg.uiReferenceHeight = 1080.0f;

    Log("config: enabled=%d autoStart=%d autoShutOff=%d shuffle=%d driverOnly=%d "
        "keepRunning=%d vol=%.2f fade=%dms tick=%dms",
        g_cfg.enabled, g_cfg.autoStart, g_cfg.autoShutOff, g_cfg.shuffle,
        g_cfg.driverOnly, g_cfg.keepStationRunning, g_cfg.volume,
        g_cfg.fadeMs, g_cfg.tickMs);
}

// The .con parser is worth testing on its own: it is the thing standing between
// a slightly odd profile file and everyone on the server seeing "Player".
extern "C" __declspec(dllexport) int BF42Radio_SelfTestConValue(
    const char* path, const char* key, char* out, int cap)
{
    return ConValue(path, key, out, cap) ? 1 : 0;
}

// Called once from DllMain -- resolves paths and opens a fresh log.
void InitPaths(HMODULE self)
{
    GetModuleFileNameA(self, g_dllDir, MAX_PATH);
    char* slash = strrchr(g_dllDir, '\\');
    if (slash) *slash = 0;

    // Named per game so the two radios can share a folder without fighting over
    // each other's settings -- which matters because some people keep BF1942 and
    // BFV installed side by side.
    _snprintf_s(g_iniPath, sizeof(g_iniPath), _TRUNCATE, "%s\\" GAME_INI_NAME, g_dllDir);
    _snprintf_s(g_logPath, sizeof(g_logPath), _TRUNCATE, "%s\\" GAME_LOG_NAME, g_dllDir);

    InitializeCriticalSection(&g_logLock);
    g_logReady = true;

    FILE* f = NULL;
    if (fopen_s(&f, g_logPath, "w") == 0 && f) fclose(f);   // truncate

    Log("Radio attached: %s build (%s). dir=%s", GAME_NAME, Gfx_BackendName(), g_dllDir);
}

// The clamped spatial ranges, so the harness can prove the relationship between
// our attenuation and the relay's forwarding range still holds. Getting these
// out of step does not fail loudly -- it produces music that stops mid-song at
// a particular distance and replays whatever was already buffered, which is a
// miserable thing to diagnose from a bug report.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestSpatialRange(float* mn, float* mx)
{
    if (mn) *mn = g_cfg.minDistance;
    if (mx) *mx = g_cfg.maxDistance;
}
