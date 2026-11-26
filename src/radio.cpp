// The radio itself: what is on the dial, and when it plays.
//
// Modelled on what BFV's MusicManager/MusicPlayer pair actually does, as read
// out of BfVietnam.exe's property table:
//
//   registerDirectory / registerSong / createGroup   -> Music\ and its subfolders
//   groupId                                          -> [Groups] in the .ini
//   autoStart / autoShutOff                          -> [Radio] in the .ini
//   playlist / songId / songTitle                    -> the per-group track list
//
// Other players' radios are relayed by a side channel rather than through the
// game's own protocol -- see net.cpp -- and what travels is a content hash and
// a world position, never audio. That is BFV's model too: its dedicated server
// carries the whole MusicPlayerNetworkable hierarchy and not one byte of audio
// code, because all it ever replicates is which song and how far into it.

#include "common.h"
#include "miniaudio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define RADIO_MAX_GROUPS 32
#define RADIO_MAX_RULES  64

struct GroupRule {
    char match[64];    // substring of the vehicle template name
    char group[64];    // folder under Music\ .
};

static Playlist  g_group[RADIO_MAX_GROUPS];
static int       g_groupCount = 0;
static GroupRule g_rule[RADIO_MAX_RULES];
static int       g_ruleCount = 0;

// Shuffle bag per group: a permutation we walk through, reshuffled when it runs
// out, so every song plays once before any repeats -- which is what people
// actually mean by shuffle.
static int g_bag[RADIO_MAX_GROUPS][RADIO_MAX_TRACKS];
static int g_bagPos[RADIO_MAX_GROUPS];

static bool  g_initialised = false;
static bool  g_audioTried  = false;

static bool  g_inVehicle   = false;
static void* g_vehicleId   = NULL;
static char  g_vehicleName[64] = {0};
static int   g_curGroup    = 0;
static int   g_curTrack    = -1;
static bool  g_playing     = false;
static bool  g_powerOff    = false;      // the radio's own on/off switch
// How many times playback has been (re)started. The number that exposed the
// encoder-restart thrash: it should rise when you get into a vehicle, and not
// otherwise.
static int   g_startCount  = 0;

// "The station kept playing while you were on foot." We do not burn a decoder
// on an empty cabin -- we note where the needle was and how long ago, and skip
// forward by that much on the way back in.
static double g_stationPos      = 0.0;
static DWORD  g_stationStopTick = 0;

static bool  g_keyDown[8] = {false};

// 3D bookkeeping. The listener is the player -- the vehicle chain resolves a
// transform whether you are seated or on foot, and rows 1 and 2 of it are the
// up and forward axes. The emitter is the vehicle, which is why it is tracked
// separately: with AutoShutOff = 0 you can get out and walk away from a truck
// that is still playing, and that only sounds right if the music stays put.
static float g_emitterPos[3]  = {0, 0, 0};
static float g_emitterVel[3]  = {0, 0, 0};
static float g_listenerVel[3] = {0, 0, 0};
static float g_prevListener[3] = {0, 0, 0};
static float g_prevEmitter[3]  = {0, 0, 0};
static bool  g_haveEmitter    = false;
static bool  g_warnedOrigin   = false;   // one-shot "emitter still at 0,0,0" gripe
static bool  g_havePrev       = false;
static DWORD g_prevSpatialTick = 0;
// Where the player is, kept for the voice path -- speech comes from the person,
// not from whatever they happen to be driving.
static float g_lastListenerPos[3] = {0, 0, 0};

// The vehicle we got out of while it was still playing (AutoShutOff = 0).
// BF1942 despawns unoccupied vehicles on a timer, and without watching for that
// the music outlived the vehicle -- still coming from a patch of empty ground.
static void* g_abandonedVehicle   = NULL;
static char  g_abandonedName[64]  = {0};
static DWORD g_abandonedSince     = 0;
static DWORD g_abandonedLastCheck = 0;

// ---------------------------------------------------------------- helpers

static bool ContainsNoCase(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !*needle) return false;
    const size_t nl = strlen(needle);
    for (const char* p = haystack; *p; p++)
        if (_strnicmp(p, needle, nl) == 0) return true;
    return false;
}

static bool HasAudioExtension(const char* name)
{
    const char* dot = strrchr(name, '.');
    if (!dot) return false;
    return _stricmp(dot, ".mp3")  == 0
        || _stricmp(dot, ".wav")  == 0
        || _stricmp(dot, ".flac") == 0;
}

static int CompareTrack(const void* a, const void* b)
{
    return _stricmp((const char*)a, (const char*)b);
}

// ---------------------------------------------------------------- hashing

// A content fingerprint, used as the song's identity on the wire. FNV-1a over
// the file size plus the first and last 64 KB -- reading whole files would make
// startup crawl on a large library, and this is more than enough to tell one
// song from another. It is deliberately NOT a security hash: nothing is trusted
// on the strength of it, it only ever indexes into our own scanned library.
unsigned __int64 Radio_HashFile(const char* path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0) {
        CloseHandle(h);
        return 0;
    }

    unsigned __int64 hash = 1469598103934665603ULL;
    const unsigned __int64 prime = 1099511628211ULL;

    for (int i = 0; i < 8; i++) {
        hash ^= (unsigned __int64)((size.QuadPart >> (i * 8)) & 0xFF);
        hash *= prime;
    }

    static const DWORD kChunk = 64 * 1024;
    BYTE* buf = (BYTE*)malloc(kChunk);
    if (!buf) { CloseHandle(h); return 0; }

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            if (size.QuadPart <= (LONGLONG)kChunk) break;   // one pass covered it
            LARGE_INTEGER tail;
            tail.QuadPart = size.QuadPart - kChunk;
            SetFilePointerEx(h, tail, NULL, FILE_BEGIN);
        }
        DWORD got = 0;
        if (ReadFile(h, buf, kChunk, &got, NULL) && got) {
            for (DWORD i = 0; i < got; i++) { hash ^= buf[i]; hash *= prime; }
        }
    }

    free(buf);
    CloseHandle(h);
    return hash ? hash : 1;   // 0 is reserved for "not playing"
}

// ---------------------------------------------------------------- scanning

static void ScanFolder(Playlist* pl)
{
    pl->count = 0;

    char pattern[MAX_PATH];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.*", pl->dir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!HasAudioExtension(fd.cFileName)) continue;
        if (pl->count >= RADIO_MAX_TRACKS) break;
        strncpy_s(pl->track[pl->count], sizeof(pl->track[0]), fd.cFileName, _TRUNCATE);
        pl->count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    // Alphabetical, so the sequential order matches what the folder looks like.
    if (pl->count > 1)
        qsort(pl->track, pl->count, sizeof(pl->track[0]), CompareTrack);

    // Fingerprint and read tags after sorting, so hash[i] and display[i] both
    // belong to track[i].
    for (int i = 0; i < pl->count; i++) {
        char full[MAX_PATH];
        _snprintf_s(full, sizeof(full), _TRUNCATE, "%s\\%s", pl->dir, pl->track[i]);
        pl->hash[i] = Radio_HashFile(full);
        Tags_DisplayName(full, pl->display[i], sizeof(pl->display[0]));
    }
}

// Hand the whole library to the loudness worker. Anything already measured is
// skipped inside, so calling this after every scan costs a walk of the table.
static void QueueLoudness()
{
    if (!g_cfg.normalise) return;

    static char paths[RADIO_MAX_TRACKS][MAX_PATH];
    static const char* ptr[RADIO_MAX_TRACKS];
    static unsigned __int64 hashes[RADIO_MAX_TRACKS];
    int n = 0;

    for (int g = 0; g < g_groupCount && n < RADIO_MAX_TRACKS; g++) {
        for (int t = 0; t < g_group[g].count && n < RADIO_MAX_TRACKS; t++) {
            _snprintf_s(paths[n], sizeof(paths[0]), _TRUNCATE, "%s\\%s",
                        g_group[g].dir, g_group[g].track[t]);
            ptr[n]    = paths[n];
            hashes[n] = g_group[g].hash[t];
            n++;
        }
    }
    if (n) Loudness_Enqueue(ptr, hashes, n);
}

// Music\ is group 0; every subdirectory of it becomes a group of its own. That
// is BFV's createGroup + registerDirectory, expressed as folders on disk.
static void ScanGroups()
{
    g_groupCount = 0;
    memset(g_group, 0, sizeof(g_group));

    Playlist* root = &g_group[g_groupCount++];
    strncpy_s(root->name, sizeof(root->name), "Default", _TRUNCATE);
    _snprintf_s(root->dir, sizeof(root->dir), _TRUNCATE, "%s\\Music", g_dllDir);
    ScanFolder(root);

    char pattern[MAX_PATH];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\Music\\*", g_dllDir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == '.') continue;
            if (g_groupCount >= RADIO_MAX_GROUPS) break;

            Playlist* g = &g_group[g_groupCount];
            strncpy_s(g->name, sizeof(g->name), fd.cFileName, _TRUNCATE);
            _snprintf_s(g->dir, sizeof(g->dir), _TRUNCATE,
                        "%s\\Music\\%s", g_dllDir, fd.cFileName);
            ScanFolder(g);
            if (g->count > 0) g_groupCount++;    // an empty folder is not a station
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    memset(g_bagPos, 0, sizeof(g_bagPos));
    for (int i = 0; i < RADIO_MAX_GROUPS; i++) g_bagPos[i] = -1;

    for (int i = 0; i < g_groupCount; i++)
        Log("radio: group %d \"%s\" -- %d track(s) in %s",
            i, g_group[i].name, g_group[i].count, g_group[i].dir);
}

// [Groups] maps a substring of the vehicle's template name onto a folder:
//     Sherman = Armor
//     Willy   = Jeep
static void LoadGroupRules()
{
    g_ruleCount = 0;

    char buf[4096];
    const DWORD n = GetPrivateProfileSectionA("Groups", buf, sizeof(buf), ConfigIniPath());
    if (n == 0 || n >= sizeof(buf) - 2) return;

    for (const char* p = buf; *p; p += strlen(p) + 1) {
        const char* eq = strchr(p, '=');
        if (!eq || g_ruleCount >= RADIO_MAX_RULES) continue;

        GroupRule* r = &g_rule[g_ruleCount];
        size_t klen = (size_t)(eq - p);
        if (klen == 0 || klen >= sizeof(r->match)) continue;

        memcpy(r->match, p, klen);
        r->match[klen] = 0;
        while (klen > 0 && r->match[klen - 1] == ' ') r->match[--klen] = 0;

        strncpy_s(r->group, sizeof(r->group), eq + 1, _TRUNCATE);
        char* g = r->group;
        while (*g == ' ') g++;
        if (g != r->group) memmove(r->group, g, strlen(g) + 1);

        if (r->match[0] && r->group[0]) {
            Log("radio: rule \"%s\" -> group \"%s\"", r->match, r->group);
            g_ruleCount++;
        }
    }
}

int             Radio_GroupCount()          { return g_groupCount; }
const Playlist* Radio_GroupAt(int index)
{
    if (index < 0 || index >= g_groupCount) return NULL;
    return &g_group[index];
}

int Radio_GroupForVehicle(const char* vehicleName)
{
    if (!vehicleName || !*vehicleName) return 0;

    for (int i = 0; i < g_ruleCount; i++) {
        if (!ContainsNoCase(vehicleName, g_rule[i].match)) continue;
        for (int g = 0; g < g_groupCount; g++)
            if (_stricmp(g_group[g].name, g_rule[i].group) == 0 && g_group[g].count > 0)
                return g;
    }
    return 0;
}

// ---------------------------------------------------------------- track pick

static void ReshuffleBag(int group)
{
    const int n = g_group[group].count;
    for (int i = 0; i < n; i++) g_bag[group][i] = i;
    for (int i = n - 1; i > 0; i--) {
        const int j = rand() % (i + 1);
        const int t = g_bag[group][i];
        g_bag[group][i] = g_bag[group][j];
        g_bag[group][j] = t;
    }
    g_bagPos[group] = 0;
}

static int NextTrack(int group, int current, int direction)
{
    const int n = g_group[group].count;
    if (n <= 0) return -1;
    if (n == 1) return 0;

    if (!g_cfg.shuffle) {
        if (current < 0) return 0;
        return ((current + direction) % n + n) % n;
    }

    if (g_bagPos[group] < 0 || g_bagPos[group] >= n) ReshuffleBag(group);

    if (direction < 0) {
        g_bagPos[group] -= 2;
        if (g_bagPos[group] < 0) g_bagPos[group] = 0;
    }
    const int pick = g_bag[group][g_bagPos[group]];
    g_bagPos[group]++;

    // A reshuffle can put the song we just heard first; nudge past it.
    if (pick == current && n > 1) {
        if (g_bagPos[group] >= n) ReshuffleBag(group);
        const int alt = g_bag[group][g_bagPos[group]];
        g_bagPos[group]++;
        return alt;
    }
    return pick;
}

// ---------------------------------------------------------------- playback

// The file behind whatever is playing. StartTrack builds this inline on its way
// in; the tick needs it again to restart the encoder mid-song.
static bool CurrentTrackPath(char* out, size_t cap)
{
    if (!out || !cap) return false;
    out[0] = 0;
    if (g_curGroup < 0 || g_curGroup >= g_groupCount) return false;
    if (g_curTrack < 0 || g_curTrack >= g_group[g_curGroup].count) return false;
    _snprintf_s(out, cap, _TRUNCATE, "%s\\%s",
                g_group[g_curGroup].dir, g_group[g_curGroup].track[g_curTrack]);
    return out[0] != 0;
}

static bool StartTrack(int group, int track, double startSec)
{
    if (group < 0 || group >= g_groupCount) return false;
    if (track < 0 || track >= g_group[group].count) return false;

    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s",
                g_group[group].dir, g_group[group].track[track]);

    // Set before playing, not after: Audio_Play applies the dial and this in the
    // same call, so there is nothing to fight the fade that call schedules.
    Audio_SetGain(AUDIO_LOCAL_VOICE, Loudness_GainFor(g_group[group].hash[track]));

    if (!Audio_Play(AUDIO_LOCAL_VOICE, path, g_cfg.volume, g_cfg.fadeMs, startSec)) {
        Log("radio: could not play %s -- %s", path, Audio_LastError());
        return false;
    }

    g_curGroup = group;
    g_curTrack = track;
    g_playing  = true;
    g_startCount++;

    // Anyone who does not hold this song gets it as Opus instead. The encoder
    // reads the same file independently, so it is started here and paced from
    // the tick rather than tied to playback.
    //
    // Only if there is actually somebody to hear it. Net_ShouldStream is false
    // on a server with no relay and on one where we are alone, and the tick
    // starts the encoder the moment that changes -- see the block in Radio_Tick.
    if (g_cfg.netEnabled && g_cfg.streamEnabled && Net_ShouldStream())
        Stream_SendBegin(path, startSec, Loudness_GainFor(g_group[group].hash[track]));

    // ...and offer the real file, so anyone hearing the stream only has to
    // hear it once. Offering the path we are actually playing means a cached
    // track gets re-offered too, which is how a song spreads.
    if (g_cfg.netEnabled && g_cfg.transferEnabled)
        Transfer_SetCurrent(g_group[group].hash[track], path);

    // The cover is prepared on a worker and broadcast from the tick, so this
    // just says which track it is -- nothing here touches the image.
    if (g_cfg.uiArtEnabled)
        Art_SetCurrent(g_group[group].hash[track], path);

    Log("radio: playing [%s] %s%s", g_group[group].name, g_group[group].display[track],
        startSec > 0.25 ? " (resumed)" : "");
    return true;
}

static void StopPlayback(bool rememberPosition)
{
    if (!g_playing) return;

    if (rememberPosition && g_cfg.keepStationRunning) {
        g_stationPos      = Audio_PositionSec(AUDIO_LOCAL_VOICE);
        g_stationStopTick = GetTickCount();
    } else {
        g_stationPos      = 0.0;
        g_stationStopTick = 0;
    }

    Audio_Stop(AUDIO_LOCAL_VOICE, g_cfg.fadeMs);
    Stream_SendStop();
    g_playing = false;
    Log("radio: stopped");
}

// Where the needle would be had the station kept running while we were out.
// Returns false when that has run past the end of the track, in which case the
// caller should just start the next one from the top.
static bool ResumePoint(double* outSec)
{
    *outSec = 0.0;
    if (!g_cfg.keepStationRunning || g_stationStopTick == 0) return false;

    const double elapsed = (double)(GetTickCount() - g_stationStopTick) / 1000.0;
    const double pos = g_stationPos + elapsed;
    if (pos <= 0.25) return false;

    *outSec = pos;
    return true;
}

static void AdvanceTrack(int direction)
{
    if (g_curGroup < 0 || g_curGroup >= g_groupCount) return;
    if (g_group[g_curGroup].count <= 0) return;

    const int next = NextTrack(g_curGroup, g_curTrack, direction);
    if (next < 0) return;
    StartTrack(g_curGroup, next, 0.0);
}

// ------------------------------------------------------- vehicle state

enum VehicleEvent { VEH_NONE = 0, VEH_ENTERED, VEH_CHANGED, VEH_LEFT };

static int   g_notSeatedTicks = 0;
static void* g_pendingVehicle = NULL;
static int   g_pendingTicks   = 0;

// What we just got out of. StepVehicleState clears g_vehicleId as part of the
// exit, so the departing vehicle is stashed here for anyone who still cares --
// namely the abandoned-radio watch.
static void* g_leftVehicleId     = NULL;
static char  g_leftVehicleName[64] = {0};

// The enter / leave / change decision, shared by the live tick and by the
// offline tests -- so what the tests assert is what actually runs, rather than
// a second copy of the logic that can drift.
//
// LEAVING IS DEBOUNCED AND ENTERING IS NOT, deliberately. ResolveRaw fails
// transiently: a respawn, or a momentary null partway down the chain. A single
// failed tick used to read as "got out of the vehicle" and the next as "got
// back in", which produced a re-entry -- complete with a resume point -- every
// few seconds. Each one tore down and rebuilt the Opus encoder and re-offered
// the file transfer, so anyone listening heard the stream drop and rejoin
// constantly. Requiring the exit to persist for a few ticks costs a few hundred
// milliseconds of latency when you really do get out, and removes the whole
// failure mode.
static VehicleEvent StepVehicleState(bool seated, void* control, const char* name)
{
    if (!seated) {
        if (!g_inVehicle) return VEH_NONE;
        if (++g_notSeatedTicks < g_cfg.exitGraceTicks) return VEH_NONE;

        g_leftVehicleId = g_vehicleId;
        strncpy_s(g_leftVehicleName, sizeof(g_leftVehicleName), g_vehicleName, _TRUNCATE);

        g_notSeatedTicks = 0;
        g_pendingVehicle = NULL;
        g_pendingTicks   = 0;
        g_inVehicle      = false;
        g_vehicleId      = NULL;
        g_vehicleName[0] = 0;
        return VEH_LEFT;
    }

    g_notSeatedTicks = 0;

    if (!g_inVehicle) {
        g_inVehicle      = true;
        g_vehicleId      = control;
        g_pendingVehicle = NULL;
        g_pendingTicks   = 0;
        if (name) strncpy_s(g_vehicleName, sizeof(g_vehicleName), name, _TRUNCATE);
        return VEH_ENTERED;
    }

    if (control == g_vehicleId) {
        g_pendingVehicle = NULL;
        g_pendingTicks   = 0;
        return VEH_NONE;
    }

    // A vehicle change gets the same treatment: the chain can briefly resolve a
    // different object, and switching stations on that would restart the song
    // for exactly the same reason.
    if (control != g_pendingVehicle) {
        g_pendingVehicle = control;
        g_pendingTicks   = 1;
        return VEH_NONE;
    }
    if (++g_pendingTicks < g_cfg.exitGraceTicks) return VEH_NONE;

    g_vehicleId      = control;
    g_pendingVehicle = NULL;
    g_pendingTicks   = 0;
    if (name) strncpy_s(g_vehicleName, sizeof(g_vehicleName), name, _TRUNCATE);
    return VEH_CHANGED;
}

// ---------------------------------------------------------------- 3D

// The vehicle transform is a bare Refractor Matrix4, row-major with the
// translation in row 3:
//   row 0 (+0x00) right   row 1 (+0x10) up   row 2 (+0x20) forward
// Position bookkeeping is NOT a rendering concern, and this function used to
// treat it as one. It returned early when spatialisation was off, and the caller
// only invoked it when the transform's rotation rows passed their sanity check.
// Either gate left the emitter sitting at its initial value -- the origin --
// while the music played perfectly happily. The relay then range-gated every
// listener out, because the song appeared to be coming from map coordinate
// 0,0,0, and the only symptom anywhere was "0 sent, 1 out of range".
//
// So: the position and velocity work happens unconditionally, and only the
// parts that actually render or orient are gated. Row 3 of the matrix is the
// translation and is independent of the rotation rows, so it stays usable even
// when hasOrientation is false.
static void UpdateSpatial(const VehicleState& v, bool seated)
{
    const float listenerPos[3] = { v.x, v.y, v.z };

    // Only the axes need the rotation to have been sane. A vehicle facing the
    // wrong way sounds odd; a vehicle at the origin cannot be heard at all.
    const bool haveAxes = v.hasOrientation;
    const float forward[3] = { haveAxes ? v.matrix[8]  : 0.0f,
                               haveAxes ? v.matrix[9]  : 0.0f,
                               haveAxes ? v.matrix[10] : 1.0f };
    const float up[3]      = { haveAxes ? v.matrix[4]  : 0.0f,
                               haveAxes ? v.matrix[5]  : 1.0f,
                               haveAxes ? v.matrix[6]  : 0.0f };

    // While seated the radio is in the cabin with you, so the emitter tracks the
    // vehicle. Once you are out it stays where the vehicle was: we no longer
    // have a handle on that object, and a radio you can walk away from is the
    // point of the exercise.
    if (seated) {
        g_emitterPos[0] = v.x; g_emitterPos[1] = v.y; g_emitterPos[2] = v.z;
        g_haveEmitter = true;
    }
    if (!g_haveEmitter) {
        g_emitterPos[0] = v.x; g_emitterPos[1] = v.y; g_emitterPos[2] = v.z;
    }

    // Velocities feed the Doppler shift, and are only worth recomputing when
    // the chain has actually produced a new sample -- Entity_Update is
    // throttled, so most frames see the same position twice.
    const DWORD now = GetTickCount();
    const DWORD dtMs = now - g_prevSpatialTick;
    if (g_havePrev && dtMs >= (DWORD)g_cfg.tickMs) {
        const float dt = (float)dtMs / 1000.0f;
        if (dt > 0.0f) {
            // A little smoothing: raw frame-to-frame deltas make the pitch
            // wobble audibly on anything but a perfectly steady vehicle.
            const float a = 0.4f;
            for (int i = 0; i < 3; i++) {
                const float lv = (listenerPos[i]   - g_prevListener[i]) / dt;
                const float ev = (g_emitterPos[i]  - g_prevEmitter[i])  / dt;
                g_listenerVel[i] += (lv - g_listenerVel[i]) * a;
                g_emitterVel[i]  += (ev - g_emitterVel[i])  * a;
            }
        }
        for (int i = 0; i < 3; i++) {
            g_prevListener[i] = listenerPos[i];
            g_prevEmitter[i]  = g_emitterPos[i];
        }
        g_prevSpatialTick = now;
    } else if (!g_havePrev) {
        for (int i = 0; i < 3; i++) {
            g_prevListener[i] = listenerPos[i];
            g_prevEmitter[i]  = g_emitterPos[i];
        }
        g_prevSpatialTick = now;
        g_havePrev = true;
    }

    // The network always needs these, whatever the local audio is doing.
    Net_SetListenerPosition(listenerPos);
    g_lastListenerPos[0] = listenerPos[0];
    g_lastListenerPos[1] = listenerPos[1];
    g_lastListenerPos[2] = listenerPos[2];

    if (g_cfg.spatialize) {
        Audio_SetListener(listenerPos, forward, up, g_listenerVel);
        Audio_SetEmitter(AUDIO_LOCAL_VOICE, g_emitterPos, g_emitterVel);
    }

    // Hand the same position and orientation to Mumble. Costs a handful of
    // float stores and lets anyone already on Mumble have positional audio
    // without using our voice chat at all.
    if (g_cfg.mumbleEnabled)
        Mumble_Update(listenerPos, forward, up, g_cfg.netName, Net_RoomId());
}

// ---------------------------------------------------------------- hotkeys

static bool GameHasFocus()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// CTRL + key, edge triggered. Slot is just an index into g_keyDown.
static bool Pressed(int slot, int vk)
{
    const bool down = GameHasFocus()
                   && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0
                   && (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !g_keyDown[slot];
    g_keyDown[slot] = down;
    return edge;
}

static void PollHotkeys()
{
    if (Pressed(0, g_cfg.keyToggle)) {
        g_powerOff = !g_powerOff;
        Log("radio: power %s", g_powerOff ? "off" : "on");
        if (g_powerOff) {
            StopPlayback(false);
        } else if (g_inVehicle) {
            double at = 0.0;
            ResumePoint(&at);
            const int t = (g_curTrack >= 0) ? g_curTrack : NextTrack(g_curGroup, -1, +1);
            if (t >= 0 && !StartTrack(g_curGroup, t, at))
                g_playing = false;
        }
    }

    if (Pressed(1, g_cfg.keyNext) && g_playing) AdvanceTrack(+1);
    if (Pressed(2, g_cfg.keyPrev) && g_playing) AdvanceTrack(-1);

    if (Pressed(3, g_cfg.keyVolUp)) {
        g_cfg.volume += 0.05f;
        if (g_cfg.volume > 1.0f) g_cfg.volume = 1.0f;
        Audio_SetVolume(AUDIO_LOCAL_VOICE, g_cfg.volume);
        Log("radio: volume %.2f", g_cfg.volume);
    }
    if (Pressed(4, g_cfg.keyVolDown)) {
        g_cfg.volume -= 0.05f;
        if (g_cfg.volume < 0.0f) g_cfg.volume = 0.0f;
        Audio_SetVolume(AUDIO_LOCAL_VOICE, g_cfg.volume);
        Log("radio: volume %.2f", g_cfg.volume);
    }

    if (Pressed(5, g_cfg.keyReload)) {
        Log("radio: reloading config and rescanning Music\\");
        Radio_ReloadConfig();
    }
}


// ------------------------------------------------------ watching Music\ live
//
// Drop a song into Music\ and have it appear, without restarting the game.
//
// FindFirstChangeNotification rather than a poll: the OS already knows when the
// folder changed, and stat-ing a whole tree every few seconds is work done
// forever to catch something that happens twice a session. Rather than
// ReadDirectoryChangesW because we do not care WHAT changed -- the answer is
// always "rescan" -- and this version is a quarter of the code with no
// overlapped I/O to get wrong.
//
// The thread only ever raises a flag. The playlist is rebuilt on the render
// thread, because that is the thread that reads it: rescanning from here would
// be swapping g_group[] out from under whoever is drawing the music list.
static HANDLE        g_watchThread = NULL;
static HANDLE        g_watchStop   = NULL;
static volatile LONG g_musicChanged = 0;
static DWORD         g_musicDirtyAt = 0;

// Wait for the folder to go quiet before believing it. Copying an album fires a
// notification per file, and -- more importantly -- a file that is still being
// written is a file whose hash would be wrong. A second and a half of silence
// turns "thirty events" into one rescan of thirty finished files.
#define MUSIC_SETTLE_MS 1500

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
static DWORD MusicWatcherBody();

static DWORD WINAPI MusicWatcher(LPVOID)
{
    __try { return MusicWatcherBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("EXCEPTION 0x%08X on the Music\\ watcher thread -- new files will "
            "need the reload key until restart", GetExceptionCode());
    }
    return 0;
}

static DWORD MusicWatcherBody()
{
    char dir[MAX_PATH];
    _snprintf_s(dir, sizeof(dir), _TRUNCATE, "%s\\Music", g_dllDir);

    HANDLE h = FindFirstChangeNotificationA(
        dir, TRUE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE      | FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (h == INVALID_HANDLE_VALUE) {
        Log("radio: cannot watch %s -- add music with the reload key instead", dir);
        return 0;
    }

    HANDLE waits[2] = { h, g_watchStop };
    for (;;) {
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0)
            break;                      // asked to stop, or the wait failed
        InterlockedExchange(&g_musicChanged, 1);
        if (!FindNextChangeNotification(h)) break;
    }
    FindCloseChangeNotification(h);
    return 0;
}

static int TotalTracks()
{
    int n = 0;
    for (int g = 0; g < g_groupCount; g++) n += g_group[g].count;
    return n;
}

// Rebuild the library without disturbing what is playing.
//
// The scan reorders everything: a track that was index 3 can come back as index
// 5, and g_curGroup/g_curTrack are indices. Following them blindly would make
// adding a file to a folder silently switch the song -- so the CONTENT HASH is
// what gets carried across, exactly as it is on the wire.
static void RescanMusic()
{
    const unsigned __int64 playing = g_playing ? Radio_CurrentTrackHash() : 0;
    const int before = TotalTracks();

    ScanGroups();
    QueueLoudness();

    bool found = false;
    if (playing) {
        for (int g = 0; g < g_groupCount && !found; g++) {
            for (int t = 0; t < g_group[g].count; t++) {
                if (g_group[g].hash[t] != playing) continue;
                g_curGroup = g;
                g_curTrack = t;
                found = true;
                break;
            }
        }
        if (!found) {
            // The file that is playing was deleted or renamed. It keeps going
            // -- the decoder holds its own handle -- but there is no longer a
            // row to point at, so park the cursor and let the next advance pick
            // from whatever is there now.
            g_curGroup = 0;
            g_curTrack = -1;
            Log("radio: the playing track is no longer in Music\\; "
                "it will finish, then move on");
        }
    }

    Log("radio: Music\\ changed -- %d track(s) in %d group(s), was %d",
        TotalTracks(), g_groupCount, before);
}

static void MusicWatchTick()
{
    if (!g_cfg.watchMusic) return;

    if (InterlockedExchange(&g_musicChanged, 0)) {
        g_musicDirtyAt = GetTickCount();
        return;                         // wait for it to settle
    }
    if (!g_musicDirtyAt) return;
    if ((GetTickCount() - g_musicDirtyAt) < MUSIC_SETTLE_MS) return;

    g_musicDirtyAt = 0;
    RescanMusic();
}

static void MusicWatchStart()
{
    if (!g_cfg.watchMusic || g_watchThread) return;
    g_watchStop = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!g_watchStop) return;
    DWORD tid = 0;
    g_watchThread = CreateThread(NULL, 0, MusicWatcher, NULL, 0, &tid);
    if (!g_watchThread) { CloseHandle(g_watchStop); g_watchStop = NULL; return; }
    Log("radio: watching Music\\ for new files");
}

static void MusicWatchStop()
{
    if (g_watchStop) SetEvent(g_watchStop);
    if (g_watchThread) {
        // Bounded. The thread is sitting in a wait that the event above just
        // satisfied, so this returns immediately in practice.
        WaitForSingleObject(g_watchThread, 2000);
        CloseHandle(g_watchThread);
        g_watchThread = NULL;
    }
    if (g_watchStop) { CloseHandle(g_watchStop); g_watchStop = NULL; }
}

// ---------------------------------------------------------------- lifecycle

void Radio_Init()
{
    srand(GetTickCount());
    Cache_Init();
    Mumble_Init();
    Mute_Load();
    Loudness_Init(g_dllDir);
    Net_OnConfigReloaded();
    LoadGroupRules();
    ScanGroups();
    QueueLoudness();

    MusicWatchStart();

    g_powerOff = g_cfg.startMuted != 0;
    g_initialised = true;

    Audio_ConfigureSpatial(g_cfg.spatialize != 0, g_cfg.minDistance,
                           g_cfg.maxDistance, g_cfg.rolloff, g_cfg.dopplerFactor);
    Log("radio: 3D %s (mono source, min=%.1f max=%.1f rolloff=%.2f doppler=%.2f flipZ=%d)",
        g_cfg.spatialize ? "on" : "off", g_cfg.minDistance, g_cfg.maxDistance,
        g_cfg.rolloff, g_cfg.dopplerFactor, g_cfg.flipHandedness);

    if (g_group[0].count == 0 && g_groupCount <= 1)
        Log("radio: no audio files found under %s\\Music -- drop .mp3/.wav/.flac in there",
            g_dllDir);
}

void Radio_ReloadConfig()
{
    LoadConfig();
    LoadGroupRules();
    ScanGroups();
    QueueLoudness();
    Audio_SetVolume(AUDIO_LOCAL_VOICE, g_cfg.volume);
    Audio_ConfigureSpatial(g_cfg.spatialize != 0, g_cfg.minDistance,
                           g_cfg.maxDistance, g_cfg.rolloff, g_cfg.dopplerFactor);
    g_curTrack = -1;
}

void Radio_Shutdown()
{
    MusicWatchStop();
    StopPlayback(false);
    Mumble_Shutdown();
    Voice_Reset();
    Voice_Shutdown();
    Remote_Reset();
    Net_Shutdown();
    Loudness_Shutdown();
    Audio_Shutdown();
    g_initialised = false;
}

// Make "Hear other players" mean something after startup.
//
// Net_Init used to run exactly once, in the deferred-init block below, so the
// settings row was decorative: switching it ON later never created the socket,
// and switching it OFF never closed one, because everything downstream gates on
// Net_IsUp() rather than on the setting. It looked like a working toggle and
// did nothing in either direction.
//
// Called every tick and does nothing unless the two disagree, so the cost is a
// bool compare. Voice follows networking because it has nowhere to send speech
// without it, and the microphone should not stay open when it cannot be used.
static void ApplyNetworkToggle()
{
    const bool want = g_cfg.netEnabled != 0;
    const bool have = Net_IsStarted();     // NOT Net_IsUp: see its comment
    if (want == have) return;

    if (want) {
        if (!Net_Init()) {
            Log("net: could not start from the settings menu");
            return;
        }
        Log("net: started from the settings menu");
        if (g_cfg.voiceEnabled) Voice_Init();
    } else {
        // Drop everyone we are currently hearing first: their voices belong to
        // the audio engine and would otherwise keep playing with nothing left
        // to feed or stop them.
        Remote_Reset();
        Voice_Shutdown();
        Net_Shutdown();
        Log("net: stopped from the settings menu");
    }
}

// "Voice chat" had the same defect, and half of it was worse than useless:
// switching it off stopped us transmitting -- Voice_Tick checks the setting --
// but left the microphone open for the rest of the session, so the row claimed
// to have released a device it was still holding.
static void ApplyVoiceToggle()
{
    if (!Net_IsStarted()) return;     // speech has nowhere to go without it

    const bool want = g_cfg.voiceEnabled != 0;
    const bool have = Voice_IsUp();
    if (want == have) return;

    if (want) {
        if (Voice_Init()) Log("voice: microphone opened from the settings menu");
        else              Log("voice: microphone would not open");
    } else {
        Voice_Shutdown();
        Log("voice: microphone closed from the settings menu");
    }
}

// Why the radio is silent, said out loud whenever the answer changes.
//
// "I got in a vehicle and no music started" has at least five completely
// different causes, and the log said nothing about any of them: still on foot,
// seated but not driving with DriverOnly set, the radio switched off with
// Ctrl+R, an empty station folder, or the chain never resolving a player at
// all. The code knows exactly which one it is every single tick and was simply
// not saying, so the only way to tell them apart was to guess and re-test.
//
// Only on CHANGE, so a steady state costs one line rather than one per tick.
static void ReportWhySilent(const VehicleState& v, bool haveVehicle, bool seated)
{
    enum Why { W_NONE, W_NOPLAYER, W_ONFOOT, W_NOTDRIVER, W_POWEROFF, W_NOTRACKS };
    static Why s_last = W_NONE;

    Why why = W_NONE;
    if (g_powerOff)                     why = W_POWEROFF;
    else if (!haveVehicle)              why = W_NOPLAYER;
    else if (v.clsId != BF_CLS_PLAYERCONTROL && v.clsId != BF_CLS_SEAT)
                                        why = W_ONFOOT;
    else if (!seated)                   why = W_NOTDRIVER;   // seat class, but not driving
    else if (g_curGroup >= 0 && g_curGroup < g_groupCount &&
             g_group[g_curGroup].count == 0)
                                        why = W_NOTRACKS;

    if (why == s_last) return;
    s_last = why;

    switch (why) {
        case W_POWEROFF:
            Log("radio: silent because the radio is switched off -- Ctrl+%c turns it back on",
                (char)g_cfg.keyToggle);
            break;
        case W_NOPLAYER:
            break;   // already reported by the entity chain; do not double up
        case W_ONFOOT:
            Log("radio: on foot in \"%s\" -- nothing plays until you are in a vehicle",
                v.name[0] ? v.name : "?");
            break;
        case W_NOTDRIVER:
            Log("radio: in \"%s\" but not driving, and DriverOnly=1 -- set it to 0 "
                "in [Radio] if gunners and passengers should hear it too", v.name);
            break;
        case W_NOTRACKS:
            Log("radio: station \"%s\" has no tracks in it",
                g_group[g_curGroup].name);
            break;
        default:
            break;   // playing, or about to
    }
}

void Radio_Tick()
{
    if (!g_cfg.enabled || !g_initialised) return;

    // The audio device is brought up here rather than in DllMain: starting a
    // playback device spawns threads and loads drivers, and neither is legal
    // under the loader lock.
    if (!g_audioTried) {
        g_audioTried = true;
        if (!Audio_Init())
            Log("radio: no audio device -- the radio will stay silent");
        // Net_Init is deferred here for the same reason as the audio device:
        // WSAStartup pulls in winsock's helper DLLs, and LoadLibrary under the
        // loader lock is exactly the deadlock DllMain must not risk.
        if (g_cfg.netEnabled && !Net_Init())
            Log("radio: networking off -- other players' radios will not be heard");
        // The microphone is a second device and is opened here for the same
        // reason as the first: not under the loader lock.
        if (g_cfg.netEnabled && g_cfg.voiceEnabled) Voice_Init();
        // Its own thread, and silent if Discord is not there.
        Discord_Init();
    }
    if (!Audio_IsUp()) return;

    ApplyNetworkToggle();
    ApplyVoiceToggle();
    MusicWatchTick();

    PollHotkeys();

    Entity_Update();

    VehicleState v;
    const bool haveVehicle = Entity_Get(&v);

    // Round change, detected off the vehicle chain: it goes unresolvable for a
    // long stretch while a map loads, then comes back. The cache is scoped to
    // one round on purpose -- people change what they are playing between
    // games, and keeping a pile of strangers' files past the round they were
    // needed for is not something to do quietly.
    {
        static DWORD deadSince = 0;
        static bool  wasAlive  = false;
        const DWORD now = GetTickCount();

        if (haveVehicle) {
            if (!wasAlive && deadSince && (now - deadSince) > 8000) {
                Log("radio: new round -- clearing the transfer cache");
                Cache_Clear();
            }
            wasAlive  = true;
            deadSince = 0;
        } else if (wasAlive) {
            wasAlive  = false;
            deadSince = now;
        }
    }

    const bool seated = haveVehicle
                     && (v.clsId == BF_CLS_PLAYERCONTROL || v.clsId == BF_CLS_SEAT)
                     && (!g_cfg.driverOnly || v.isDriver);

    if (!g_playing) ReportWhySilent(v, haveVehicle, seated);

    // Unconditional once we have a vehicle. UpdateSpatial itself decides how
    // much of the transform to trust -- the axes need hasOrientation, the
    // translation does not, and the network needs the translation regardless.
    if (haveVehicle)
        UpdateSpatial(v, seated);

    const VehicleEvent ev = StepVehicleState(seated, seated ? v.control : NULL,
                                             seated ? v.name : NULL);

    if (ev == VEH_ENTERED || ev == VEH_CHANGED) {
        if (ev == VEH_CHANGED) StopPlayback(true);
        g_haveEmitter = false;      // re-anchor the emitter on the new vehicle

        const int group = Radio_GroupForVehicle(g_vehicleName);
        g_curGroup = group;
        Log("radio: entered \"%s\" -> group \"%s\"", g_vehicleName, g_group[group].name);

        if (g_cfg.autoStart && !g_powerOff && g_group[group].count > 0) {
            double at = 0.0;
            const bool resume = ResumePoint(&at);
            int track = (resume && g_curTrack >= 0) ? g_curTrack
                                                    : NextTrack(group, g_curTrack, +1);
            if (track >= 0 && !StartTrack(group, track, resume ? at : 0.0)) {
                // A resume point past the end of the file, or an unreadable
                // track: fall back to the next one from the top.
                track = NextTrack(group, track, +1);
                if (track >= 0) StartTrack(group, track, 0.0);
            }
        }
    } else if (ev == VEH_LEFT) {
        Log("radio: left the vehicle");
        if (g_cfg.autoShutOff) {
            StopPlayback(true);
        } else if (g_playing) {
            // Keep a handle on what we walked away from, so we can notice when
            // the game takes it away.
            g_abandonedVehicle = g_leftVehicleId;
            strncpy_s(g_abandonedName, sizeof(g_abandonedName), g_leftVehicleName, _TRUNCATE);
            g_abandonedSince = g_abandonedLastCheck = GetTickCount();
        }
    }

    if (ev == VEH_ENTERED || ev == VEH_CHANGED) {
        g_abandonedVehicle = NULL;      // we are in something again
        g_abandonedName[0] = 0;
    }

    // A radio left playing in a vehicle you got out of has to stop when that
    // vehicle is gone. Checked at a low rate because it reads memory that may
    // already have been freed -- the probe is SEH-guarded, but there is no
    // reason to poke it sixty times a second. The timeout is the backstop: if
    // the allocator has reused the memory into something that still looks like
    // a vehicle, the probe can be fooled, and this stops it eventually anyway.
    if (g_abandonedVehicle && g_playing) {
        const DWORD now = GetTickCount();
        if (now - g_abandonedLastCheck > 1000) {
            g_abandonedLastCheck = now;

            if (!Entity_ObjectAlive(g_abandonedVehicle, g_abandonedName)) {
                Log("radio: the \"%s\" we left is gone -- stopping", g_abandonedName);
                StopPlayback(true);
                g_abandonedVehicle = NULL;
            } else if ((now - g_abandonedSince) >
                       (DWORD)g_cfg.abandonedTimeoutSec * 1000) {
                Log("radio: \"%s\" has been playing unattended for %ds -- stopping",
                    g_abandonedName, g_cfg.abandonedTimeoutSec);
                StopPlayback(true);
                g_abandonedVehicle = NULL;
            }
        }
    }

    // End of song -- roll on to the next one.
    if (g_playing && Audio_AtEnd(AUDIO_LOCAL_VOICE))
        AdvanceTrack(+1);

    // Say what we are playing, hear what everyone else is. Net_Tick also does
    // relay discovery, so it has to run even when we are silent -- otherwise we
    // would never receive anyone while sitting on foot.
    Net_Tick();

    const char* title = "";
    if (g_playing && g_curGroup >= 0 && g_curGroup < g_groupCount &&
        g_curTrack >= 0 && g_curTrack < g_group[g_curGroup].count) {
        title = g_group[g_curGroup].display[g_curTrack];
    }
    // Playing from the origin means the emitter never got a real position.
    //
    // This used to say "listeners will be out of range", which was true when it
    // was written and stopped being true the moment BFR_FLAG_NO_POS arrived:
    // the relay now fails OPEN on an unknown position and forwards to everyone,
    // which is why its log reads "0 out of range" at exactly the moment this
    // fires. A warning that contradicts what the other end just did is worse
    // than no warning -- it is the kind of thing that sends you looking in the
    // wrong place, which one of these already did.
    //
    // So say what is actually true: the sound has no location, so it reaches
    // everybody at a flat level instead of coming from somewhere.
    if (g_playing && !g_warnedOrigin &&
        g_emitterPos[0] == 0.0f && g_emitterPos[1] == 0.0f && g_emitterPos[2] == 0.0f) {
        g_warnedOrigin = true;
        Log("NOTE: playing with no resolved position -- the relay will forward "
            "this to everyone rather than by distance, and it will not be "
            "placed in the world. Normal in a menu or before spawning; if it "
            "persists while driving, the vehicle transform is not resolving.");
    }

    Net_PublishState(Radio_CurrentTrackHash(), title,
                     Audio_PositionSec(AUDIO_LOCAL_VOICE),
                     Audio_LengthSec(AUDIO_LOCAL_VOICE),
                     g_emitterPos, g_emitterVel, g_playing, g_inVehicle);

    // Follow the room. Opus costs real CPU and ~155 kbps whether or not anyone
    // is there to receive it, and until the relay started answering HELLO there
    // was no way to know -- so it ran always. Started here rather than only in
    // StartTrack because the answer changes underneath us: somebody joins, or
    // the relay comes back, and the encoder should pick up mid-song.
    //
    // Stopping and restarting is cheap and, more to the point, correct:
    // Stream_SendBegin reseeks to where the needle is now and rebases its
    // clock, so nothing accumulates while it is off. Leaving it running and
    // merely dropping the packets would build a backlog that bursts on resume.
    if (g_cfg.netEnabled && g_cfg.streamEnabled) {
        const bool want = g_playing && Net_ShouldStream();
        if (want != Stream_IsSending()) {
            if (want) {
                char spath[MAX_PATH];
                if (CurrentTrackPath(spath, sizeof(spath)))
                    Stream_SendBegin(spath, Audio_PositionSec(AUDIO_LOCAL_VOICE),
                                     Loudness_GainFor(Radio_CurrentTrackHash()));
            } else {
                Stream_SendStop();
            }
        }
    }

    // Encoded audio is paced by the wall clock, so this has to run every tick
    // rather than at SendHz like the state does.
    Net_PumpAudio(g_emitterPos);
    // Gated at the call rather than inside, so the six-second repeat window is
    // not consumed while there is nobody to send a cover to -- the first
    // arrival gets it on the next tick instead of up to six seconds later.
    if (Net_ShouldStream()) Art_Pump(g_emitterPos);

    // Discord only learns what changed; the worker decides when to actually
    // talk, so calling this every tick costs a couple of string compares.
    {
        RadioStatus ds;
        Radio_GetStatus(&ds);
        Discord_SetStatus(ds.playing, ds.track, ds.vehicle, ds.positionSec);
    }

    // File transfer runs alongside, throttled separately and much slower.
    Net_PumpTransfer();
    Transfer_Tick();

    // Voice attaches to the player rather than the vehicle, so it gets the
    // listener position and not the emitter's.
    // Re-aim the distance filters. Once per frame, after everything that
    // could have moved a listener or an emitter.
    Audio_TickFilters();

    Net_PumpVoice(g_lastListenerPos);
    Voice_Tick();

    // Duck the music while somebody near you is talking. Applied here rather
    // than inside Audio so that the volume the user set stays the reference.
    {
        const float want = Voice_AnyoneSpeaking() ? g_cfg.volume * g_cfg.voiceDuck
                                                  : g_cfg.volume;
        static float applied = -1.0f;
        if (applied < 0.0f || fabsf(applied - want) > 0.01f) {
            Audio_SetVolume(AUDIO_LOCAL_VOICE, want);
            applied = want;
        }
    }

    Remote_Tick();
}

void Radio_GetStatus(RadioStatus* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->audioUp    = Audio_IsUp();
    out->inVehicle  = g_inVehicle;
    out->playing    = g_playing;
    out->muted      = g_powerOff;
    out->trackIndex = g_curTrack;
    out->volume     = g_cfg.volume;
    out->positionSec = Audio_PositionSec(AUDIO_LOCAL_VOICE);
    out->lengthSec   = Audio_LengthSec(AUDIO_LOCAL_VOICE);
    out->trackHash   = Radio_CurrentTrackHash();

    strncpy_s(out->vehicle, sizeof(out->vehicle), g_vehicleName, _TRUNCATE);

    if (g_curGroup >= 0 && g_curGroup < g_groupCount) {
        strncpy_s(out->group, sizeof(out->group), g_group[g_curGroup].name, _TRUNCATE);
        out->trackCount = g_group[g_curGroup].count;
        if (g_curTrack >= 0 && g_curTrack < g_group[g_curGroup].count)
            strncpy_s(out->track, sizeof(out->track),
                      g_group[g_curGroup].display[g_curTrack], _TRUNCATE);
    }
}

// The wire identity of what we are playing right now; 0 means nothing.
unsigned __int64 Radio_CurrentTrackHash()
{
    if (!g_playing) return 0;
    if (g_curGroup < 0 || g_curGroup >= g_groupCount) return 0;
    if (g_curTrack < 0 || g_curTrack >= g_group[g_curGroup].count) return 0;
    return g_group[g_curGroup].hash[g_curTrack];
}

// Resolve a hash that arrived over the network against OUR library. Searching
// every group is deliberate: the sender's folder layout is their business, and
// all that matters is whether the same audio exists somewhere on this machine.
bool Radio_FindByHash(unsigned __int64 hash, int* outGroup, int* outTrack)
{
    if (hash == 0) return false;
    for (int g = 0; g < g_groupCount; g++) {
        for (int t = 0; t < g_group[g].count; t++) {
            if (g_group[g].hash[t] == hash) {
                if (outGroup) *outGroup = g;
                if (outTrack) *outTrack = t;
                return true;
            }
        }
    }
    return false;
}

// Builds a path from indices WE produced by scanning. Nothing from the network
// reaches this function except by way of Radio_FindByHash.
bool Radio_TrackPath(int group, int track, char* out, int cap)
{
    if (group < 0 || group >= g_groupCount) return false;
    if (track < 0 || track >= g_group[group].count) return false;
    _snprintf_s(out, cap, _TRUNCATE, "%s\\%s",
                g_group[group].dir, g_group[group].track[track]);
    return true;
}

// Where to find a song, wherever it happens to live: the library first, then
// the round cache. Callers get a path and never need to know which it was.
bool Radio_ResolveHash(unsigned __int64 hash, char* pathOut, int cap)
{
    int g = 0, t = 0;
    if (Radio_FindByHash(hash, &g, &t)) return Radio_TrackPath(g, t, pathOut, cap);
    return Cache_Find(hash, pathOut, cap);
}

int Radio_CurrentGroupIndex()
{
    if (g_curGroup < 0 || g_curGroup >= g_groupCount) return 0;
    return g_curGroup;
}

// Picking a song from the list. Turns the radio back on if it was off -- asking
// for a track and getting silence would be baffling.
bool Radio_PlayTrackIndex(int track)
{
    if (g_curGroup < 0 || g_curGroup >= g_groupCount) return false;
    if (track < 0 || track >= g_group[g_curGroup].count) return false;

    g_powerOff = false;
    return StartTrack(g_curGroup, track, 0.0);
}

// ---------------------------------------------------------------- self-test
// These let test_host.exe drive the whole state machine with no game and no
// audio device: the vehicle chain is the only part that cannot be exercised
// offline, and BF42Radio_SelfTestInjectVehicle stands in for it.

extern "C" __declspec(dllexport) int BF42Radio_SelfTestScan()
{
    LoadGroupRules();
    ScanGroups();
    return g_groupCount;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestGroupFor(const char* vehicle)
{
    return Radio_GroupForVehicle(vehicle);
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestGroupInfo(
    int index, char* nameOut, int nameCap, int* trackCount)
{
    const Playlist* pl = Radio_GroupAt(index);
    if (!pl) return 0;
    if (nameOut && nameCap > 0) strncpy_s(nameOut, nameCap, pl->name, _TRUNCATE);
    if (trackCount) *trackCount = pl->count;
    return 1;
}

extern "C" __declspec(dllexport) void BF42Radio_SelfTestStatus(RadioStatus* out)
{
    Radio_GetStatus(out);
}

// Runs the state machine without touching the audio device, so enter/exit,
// seat changes and group selection can be asserted on a build machine.
// Drives the REAL transition logic -- StepVehicleState -- and only stubs out
// the audio. A second copy of the state machine here would let a test pass
// while the live path stayed broken, which is exactly how the encoder-restart
// thrash survived two rounds of being noticed.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestTickNoAudio()
{
    PollHotkeys();

    VehicleState v;
    const bool haveVehicle = Entity_Get(&v);
    const bool seated = haveVehicle
                     && (v.clsId == BF_CLS_PLAYERCONTROL || v.clsId == BF_CLS_SEAT)
                     && (!g_cfg.driverOnly || v.isDriver);

    const VehicleEvent ev = StepVehicleState(seated, seated ? v.control : NULL,
                                             seated ? v.name : NULL);

    if (ev == VEH_ENTERED || ev == VEH_CHANGED) {
        g_curGroup = Radio_GroupForVehicle(g_vehicleName);
        if (g_cfg.autoStart && !g_powerOff && g_group[g_curGroup].count > 0) {
            g_curTrack = NextTrack(g_curGroup, g_curTrack, +1);
            g_playing  = (g_curTrack >= 0);
            if (g_playing) g_startCount++;
        }
    } else if (ev == VEH_LEFT) {
        if (g_cfg.autoShutOff) g_playing = false;
    }
}

// How many times playback has been (re)started. The number that exposed the
// thrash: it should go up when you get into a vehicle, and not otherwise.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestStartCount()
{
    return g_startCount;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestHashFile(
    const char* path, unsigned __int64* out)
{
    if (!path || !out) return 0;
    *out = Radio_HashFile(path);
    return *out != 0 ? 1 : 0;
}

// The full round trip a networked song makes: our own track's hash, resolved
// back to indices as if it had arrived from someone else, then to a path.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestHashRoundTrip(
    int group, int track, char* pathOut, int cap)
{
    if (group < 0 || group >= g_groupCount) return -1;
    if (track < 0 || track >= g_group[group].count) return -2;

    const unsigned __int64 h = g_group[group].hash[track];
    if (h == 0) return -3;

    int g2 = -1, t2 = -1;
    if (!Radio_FindByHash(h, &g2, &t2)) return -4;
    if (g2 != group || t2 != track) return -5;
    if (!Radio_TrackPath(g2, t2, pathOut, cap)) return -6;
    return 1;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestFindByHash(unsigned __int64 h)
{
    int g = -1, t = -1;
    return Radio_FindByHash(h, &g, &t) ? 1 : 0;
}

extern "C" __declspec(dllexport) void BF42Radio_SelfTestInit()
{
    Radio_Init();
}

// Re-reads the .ini and rescans Music\, so one test run can exercise several
// different configurations without reloading the DLL.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestReload()
{
    Radio_ReloadConfig();
    g_powerOff = g_cfg.startMuted != 0;
}

// Puts the state machine back to "on foot, nothing playing" between cases.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestResetState()
{
    g_inVehicle = false;
    g_vehicleId = NULL;
    g_vehicleName[0] = 0;
    g_playing   = false;
    // The radio's own on/off switch, which this function used to leave alone --
    // so a test that switched the radio off silently poisoned every test after
    // it: entering a vehicle would resolve a group, pick a track and then not
    // play, and the failures landed nowhere near the cause. Reset to whatever a
    // fresh Radio_Init would have chosen.
    g_powerOff  = g_cfg.startMuted != 0;
    g_curTrack  = -1;
    g_curGroup  = 0;
    g_stationPos = 0.0;
    g_stationStopTick = 0;
    g_notSeatedTicks = 0;
    g_pendingVehicle = NULL;
    g_pendingTicks   = 0;
    g_startCount     = 0;
    memset(g_keyDown, 0, sizeof(g_keyDown));
}

// Does "Hear other players" actually reach the network layer?
//
// The row used to be decorative -- Net_Init ran once at startup, so toggling it
// changed a bool nothing downstream read. A test that only checked the bool
// would have passed throughout. This drives the real apply path and asks the
// network layer itself, which is the only thing that can tell the difference.
//
// Returns a bitmask of what went wrong, 0 for success.
// Rescan now, as the folder watcher would. Lets the test add a file and check
// that the song already playing is untouched -- the property that matters, and
// the one that breaks if the rescan follows indices instead of content.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestRescanMusic()
{
    RescanMusic();
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestNetToggle()
{
    const int savedNet   = g_cfg.netEnabled;
    const int savedVoice = g_cfg.voiceEnabled;
    int bad = 0;

    // Voice is left out of it: opening a microphone on a build machine is not
    // something a unit test should do.
    g_cfg.voiceEnabled = 0;

    g_cfg.netEnabled = 1;
    ApplyNetworkToggle();
    if (!Net_IsStarted()) bad |= 1;     // on did not start it

    // Whatever we call through to must survive the whole cycle below. It did
    // not: the second Net_Init re-hooked the import and captured our own thunk,
    // so this pointer became Hooked_sendto and the game recursed until the
    // stack ran out. Sampled here and checked at the end.
    void* const sendtoAtStart = Net_RealSendto();

    ApplyNetworkToggle();               // idempotent: must not restart it
    if (!Net_IsStarted()) bad |= 2;

    g_cfg.netEnabled = 0;
    ApplyNetworkToggle();
    if (Net_IsStarted()) bad |= 4;      // off did not stop it

    ApplyNetworkToggle();
    if (Net_IsStarted()) bad |= 8;

    // ...and back on again, because a toggle you can only use once is still broken.
    g_cfg.netEnabled = 1;
    ApplyNetworkToggle();
    if (!Net_IsStarted()) bad |= 16;

    // The second Net_Init is where the game died. It re-hooked the game's
    // sendto import, read the slot we had already replaced, and stored our own
    // thunk as the thing to call through to -- so the next packet recursed
    // until the stack was gone. The pointer must be exactly what it was.
    if (Net_RealSendto() != sendtoAtStart) bad |= 32;

    g_cfg.netEnabled = 0;
    ApplyNetworkToggle();
    if (Net_RealSendto() != sendtoAtStart) bad |= 64;

    g_cfg.netEnabled   = savedNet;
    g_cfg.voiceEnabled = savedVoice;
    return bad;
}
