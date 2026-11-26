// Making every song come out at the same level.
//
// A music folder is whatever the player happened to have: a quiet 1990s CD rip
// next to a modern master eight decibels louder, next to a badly-encoded mp3
// off a forum. On a car radio that is a volume knob you keep reaching for; here
// it is worse, because the radio is spatialised and a track mastered quiet
// simply vanishes at the far end of the attenuation curve while the next one
// blows through the vehicle.
//
// So each track gets a gain, and the gain is a property of the CONTENT rather
// than of the file: it is keyed on the same hash that identifies a song on the
// wire. Two copies of the same song in two station folders share one entry,
// renaming a file keeps its measurement, and a track that arrives over the
// network from someone else's library resolves to the measurement this machine
// already made.
//
// Two things are deliberately not attempted:
//
//   - This is not EBU R128. Proper loudness needs K-weighting, gating and a
//     good deal of maths, and the difference it would make here is smaller than
//     the difference the engine's own distance attenuation makes. Windowed RMS
//     against a fixed target gets almost all of the benefit.
//   - The whole file is not decoded. Sampling a few windows spread across a
//     track is close enough for RMS and turns a library scan from minutes into
//     seconds. The cost is that the peak is an UNDERESTIMATE -- we may not have
//     looked at the loudest moment -- which is why the headroom below is
//     generous rather than exact.

#include "common.h"

#include "miniaudio.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

// Windows to sample, and how long each is. Four fifteen-second windows spread
// across the track: enough to average over a verse and a chorus, cheap enough
// that a few hundred tracks analyse while the player is still reading the menu.
#define LOUD_WINDOWS      4
#define LOUD_WINDOW_SEC   15.0
#define LOUD_RATE         22050        // plenty for measuring a level

// How much a gain is allowed to move a track. A limit matters in both
// directions: without a ceiling, a deliberately quiet ambient piece would be
// dragged up until its noise floor was audible, and without a floor a badly
// clipped loudness-war master would be pushed so far down it disappeared.
#define LOUD_MAX_BOOST_DB   9.0f
#define LOUD_MAX_CUT_DB   -12.0f

// Never let a corrected track reach full scale. The measured peak comes from
// sampled windows, so the true peak is at least this and probably higher; the
// margin is what stops a boost from turning an unseen transient into a click.
#define LOUD_PEAK_CEILING  0.89f       // about -1 dBFS

#define LOUD_MAX_ENTRIES  4096

struct LoudEntry {
    unsigned __int64 hash;
    float            peak;
    float            rms;
};

static LoudEntry g_entry[LOUD_MAX_ENTRIES];
static int       g_count = 0;
static bool      g_dirty = false;

// The table is written by the analysis worker and read from the render thread
// every time a track starts, so every entry point takes this.
static CRITICAL_SECTION g_lock;
static bool             g_lockUp = false;

static void LoudLock()   { if (g_lockUp) EnterCriticalSection(&g_lock); }
static void LoudUnlock() { if (g_lockUp) LeaveCriticalSection(&g_lock); }

// The worker, and the queue it works through. One thread: this is background
// housekeeping and it must never compete with the game for a core.
static HANDLE   g_worker = NULL;
static volatile LONG g_stop = 0;

#define LOUD_QUEUE_MAX 2048
struct LoudJob {
    unsigned __int64 hash;
    char             path[MAX_PATH];
};
static LoudJob* g_queue    = NULL;
static int      g_queueLen = 0;
static int      g_queuePos = 0;

static char g_cachePath[MAX_PATH] = {0};

// ---------------------------------------------------------------- the table

static LoudEntry* FindEntry(unsigned __int64 hash)
{
    for (int i = 0; i < g_count; i++)
        if (g_entry[i].hash == hash) return &g_entry[i];
    return NULL;
}

static void StoreEntry(unsigned __int64 hash, float peak, float rms)
{
    LoudLock();
    LoudEntry* e = FindEntry(hash);
    if (!e && g_count < LOUD_MAX_ENTRIES) e = &g_entry[g_count++];
    if (e) {
        e->hash = hash;
        e->peak = peak;
        e->rms  = rms;
        g_dirty = true;
    }
    LoudUnlock();
}

// ---------------------------------------------------------------- the maths

// The correction for a measurement, as a linear multiplier.
//
// Pure and exported for the tests, because every interesting case here is a
// boundary -- a silent track, a clipped one, one already at target -- and none
// of them is observable by listening.
float Loudness_GainFrom(float peak, float rms, float targetDb)
{
    if (rms <= 0.000001f) return 1.0f;          // silence, or near enough

    const float rmsDb = 20.0f * (float)log10((double)rms);
    float db = targetDb - rmsDb;

    if (db > LOUD_MAX_BOOST_DB) db = LOUD_MAX_BOOST_DB;
    if (db < LOUD_MAX_CUT_DB)   db = LOUD_MAX_CUT_DB;

    float gain = (float)pow(10.0, (double)db / 20.0);

    // Headroom wins over the target. A boost that would push the loudest sample
    // we saw past the ceiling gets cut back to whatever fits -- the track ends
    // up quieter than the target rather than clipped, which is the right way
    // round: slightly wrong is inaudible, clipping is not.
    if (peak > 0.0f && peak * gain > LOUD_PEAK_CEILING)
        gain = LOUD_PEAK_CEILING / peak;

    if (gain < 0.05f) gain = 0.05f;
    return gain;
}

float Loudness_GainFor(unsigned __int64 hash)
{
    if (!g_cfg.normalise || !hash) return 1.0f;
    LoudLock();
    const LoudEntry* e = FindEntry(hash);
    const float g = e ? Loudness_GainFrom(e->peak, e->rms, g_cfg.normaliseTargetDb)
                      : 1.0f;
    LoudUnlock();
    return g;
}

bool Loudness_Known(unsigned __int64 hash)
{
    LoudLock();
    const bool have = FindEntry(hash) != NULL;
    LoudUnlock();
    return have;
}

// ---------------------------------------------------------------- measuring

// Decodes a few windows and returns peak and RMS over what it saw.
//
// Mono at a low rate on purpose: this is measuring a level, not reproducing
// anything, and letting miniaudio downmix and resample is both correct and much
// cheaper than decoding at full quality and throwing it away.
bool Loudness_Analyse(const char* path, float* outPeak, float* outRms)
{
    if (outPeak) *outPeak = 0.0f;
    if (outRms)  *outRms  = 0.0f;
    if (!path || !*path) return false;

    ma_decoder dec;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 1, LOUD_RATE);
    if (ma_decoder_init_file(path, &cfg, &dec) != MA_SUCCESS) return false;

    ma_uint64 total = 0;
    if (ma_decoder_get_length_in_pcm_frames(&dec, &total) != MA_SUCCESS) total = 0;

    const ma_uint64 windowFrames = (ma_uint64)(LOUD_WINDOW_SEC * LOUD_RATE);

    // Where to look. Starting at the very beginning would measure an intro or a
    // fade-in as if it were the whole song, so the windows are spread across
    // the middle 75% and the first tenth is skipped outright.
    ma_uint64 starts[LOUD_WINDOWS];
    int windows = 0;
    if (total > windowFrames * 2) {
        const ma_uint64 first = total / 10;
        const ma_uint64 span  = (total - first) > windowFrames
                              ? (total - first - windowFrames) : 0;
        for (int i = 0; i < LOUD_WINDOWS; i++) {
            starts[windows++] = first + (span * i) / (LOUD_WINDOWS - 1);
        }
    } else {
        starts[windows++] = 0;          // short track: just read it from the top
    }

    float buf[4096];
    double sumSq = 0.0;
    double n = 0.0;
    float peak = 0.0f;

    for (int w = 0; w < windows; w++) {
        if (starts[w] > 0 &&
            ma_decoder_seek_to_pcm_frame(&dec, starts[w]) != MA_SUCCESS) {
            // Some formats will not seek; whatever we have already read still
            // gives a usable answer, so stop rather than fail.
            break;
        }

        ma_uint64 want = windowFrames;
        while (want > 0) {
            const ma_uint64 chunk = want < 4096 ? want : 4096;
            ma_uint64 got = 0;
            if (ma_decoder_read_pcm_frames(&dec, buf, chunk, &got) != MA_SUCCESS ||
                got == 0)
                break;
            for (ma_uint64 i = 0; i < got; i++) {
                const float a = buf[i] < 0.0f ? -buf[i] : buf[i];
                if (a > peak) peak = a;
                sumSq += (double)buf[i] * (double)buf[i];
            }
            n += (double)got;
            want -= got;
        }
    }

    ma_decoder_uninit(&dec);
    if (n <= 0.0) return false;

    if (outPeak) *outPeak = peak;
    if (outRms)  *outRms  = (float)sqrt(sumSq / n);
    return true;
}

// ---------------------------------------------------------------- the cache

// One line per track: hash, peak, RMS. Text rather than a binary blob because
// it is small, it is the sort of thing you want to be able to look at when a
// track sounds wrong, and deleting the file is a perfectly good "measure it all
// again". A line that does not parse is skipped rather than fatal.
static void LoadCache()
{
    FILE* f = NULL;
    if (fopen_s(&f, g_cachePath, "r") != 0 || !f) return;

    char line[256];
    int loaded = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned __int64 h = 0;
        double peak = 0.0, rms = 0.0;
        if (sscanf_s(line, "%llx %lf %lf", &h, &peak, &rms) != 3) continue;
        if (!h || g_count >= LOUD_MAX_ENTRIES) continue;
        if (peak < 0.0 || peak > 8.0 || rms < 0.0 || rms > 8.0) continue;
        g_entry[g_count].hash = h;
        g_entry[g_count].peak = (float)peak;
        g_entry[g_count].rms  = (float)rms;
        g_count++;
        loaded++;
    }
    fclose(f);
    if (loaded) Log("loudness: %d measurement(s) from cache", loaded);
}

static void SaveCache()
{
    LoudLock();
    const bool dirty = g_dirty;
    LoudUnlock();
    if (!dirty || !g_cachePath[0]) return;

    FILE* f = NULL;
    if (fopen_s(&f, g_cachePath, "w") != 0 || !f) return;
    fprintf(f, "# BF42Radio loudness measurements: <content hash> <peak> <rms>\n");
    fprintf(f, "# Delete this file to measure everything again.\n");

    LoudLock();
    for (int i = 0; i < g_count; i++)
        fprintf(f, "%016llx %.6f %.6f\n",
                g_entry[i].hash, g_entry[i].peak, g_entry[i].rms);
    g_dirty = false;
    LoudUnlock();
    fclose(f);
}

// ---------------------------------------------------------------- the worker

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
static DWORD LoudWorkerBody();

static DWORD WINAPI LoudWorker(LPVOID)
{
    __try { return LoudWorkerBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("EXCEPTION 0x%08X on the loudness worker thread -- levelling stops "
            "for this session; playback is unaffected", GetExceptionCode());
    }
    return 0;
}

static DWORD LoudWorkerBody()
{
    // Below normal on purpose. Nothing here is urgent and the game is a
    // real-time application sharing the machine; a background scan that costs
    // frames is worse than no scan at all.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    int done = 0;
    while (!g_stop) {
        LoudJob job;
        LoudLock();
        const bool have = (g_queuePos < g_queueLen);
        if (have) job = g_queue[g_queuePos++];
        LoudUnlock();
        if (!have) break;

        float peak = 0.0f, rms = 0.0f;
        if (Loudness_Analyse(job.path, &peak, &rms)) {
            StoreEntry(job.hash, peak, rms);
            done++;
        } else {
            // Remember the failure as a unity measurement rather than retrying
            // it on every launch: a file miniaudio will not decode here is not
            // going to start decoding later, and an entry costs 24 bytes.
            StoreEntry(job.hash, 0.0f, 0.0f);
        }

        // A short pause between tracks. The whole queue finishing thirty
        // seconds later is invisible; a hitch while someone is driving is not.
        Sleep(15);
    }

    if (done) {
        Log("loudness: measured %d track(s)", done);
        SaveCache();
    }
    return 0;
}

// ---------------------------------------------------------------- lifecycle

void Loudness_Init(const char* dllDir)
{
    if (!g_lockUp) { InitializeCriticalSection(&g_lock); g_lockUp = true; }
    if (dllDir && *dllDir)
        _snprintf_s(g_cachePath, sizeof(g_cachePath), _TRUNCATE,
                    "%s\\%s", dllDir, "BF42Radio.loudness");
    LoadCache();
}

// Hands the worker everything that has not been measured yet. Called after a
// library scan; safe to call again, since anything already known is skipped.
void Loudness_Enqueue(const char* const* paths, const unsigned __int64* hashes,
                      int count)
{
    if (!g_cfg.normalise || !paths || !hashes || count <= 0) return;
    if (g_worker) {
        // A scan is already running. Let it finish; the next call picks up
        // whatever it did not cover.
        if (WaitForSingleObject(g_worker, 0) != WAIT_OBJECT_0) return;
        CloseHandle(g_worker);
        g_worker = NULL;
    }

    if (!g_queue) {
        g_queue = (LoudJob*)calloc(LOUD_QUEUE_MAX, sizeof(LoudJob));
        if (!g_queue) return;
    }

    LoudLock();
    g_queueLen = 0;
    g_queuePos = 0;
    for (int i = 0; i < count && g_queueLen < LOUD_QUEUE_MAX; i++) {
        if (!hashes[i] || !paths[i] || !paths[i][0]) continue;
        if (FindEntry(hashes[i])) continue;              // already measured
        // ...and not queued twice, which a song present in two stations would
        // otherwise be. The hash is the identity, so one measurement serves.
        bool dup = false;
        for (int j = 0; j < g_queueLen; j++)
            if (g_queue[j].hash == hashes[i]) { dup = true; break; }
        if (dup) continue;

        g_queue[g_queueLen].hash = hashes[i];
        strncpy_s(g_queue[g_queueLen].path, sizeof(g_queue[0].path),
                  paths[i], _TRUNCATE);
        g_queueLen++;
    }
    const int pending = g_queueLen;
    LoudUnlock();

    if (!pending) return;

    Log("loudness: measuring %d new track(s) in the background", pending);
    g_stop = 0;
    DWORD tid = 0;
    g_worker = CreateThread(NULL, 0, LoudWorker, NULL, 0, &tid);
}

void Loudness_Shutdown()
{
    InterlockedExchange(&g_stop, 1);
    if (g_worker) {
        // Bounded: the worker checks g_stop between tracks, and one track's
        // analysis is well under this. Never an infinite wait on the way out.
        WaitForSingleObject(g_worker, 3000);
        CloseHandle(g_worker);
        g_worker = NULL;
    }
    SaveCache();
    if (g_queue) { free(g_queue); g_queue = NULL; }
    g_queueLen = g_queuePos = 0;
}

// ---------------------------------------------------------------- self-test

// The gain maths, which is all boundaries and none of them audible.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestLoudness()
{
    int bad = 0;

    // A track already at the target is left alone.
    {
        const float rms = (float)pow(10.0, -18.0 / 20.0);      // -18 dBFS
        const float g = Loudness_GainFrom(0.5f, rms, -18.0f);
        if (g < 0.99f || g > 1.01f) bad |= 1;
    }

    // A quiet track is brought up...
    {
        const float rms = (float)pow(10.0, -24.0 / 20.0);      // 6 dB down
        const float g = Loudness_GainFrom(0.10f, rms, -18.0f);
        if (g < 1.9f || g > 2.1f) bad |= 2;                     // +6 dB = x2
    }

    // ...and a loud one brought down.
    {
        const float rms = (float)pow(10.0, -12.0 / 20.0);      // 6 dB up
        const float g = Loudness_GainFrom(0.95f, rms, -18.0f);
        if (g < 0.45f || g > 0.55f) bad |= 4;
    }

    // The boost limit holds, or a near-silent ambient track would have its
    // noise floor dragged into the mix.
    {
        const float rms = (float)pow(10.0, -60.0 / 20.0);
        const float g = Loudness_GainFrom(0.001f, rms, -18.0f);
        const float ceiling = (float)pow(10.0, LOUD_MAX_BOOST_DB / 20.0);
        if (g > ceiling + 0.01f) bad |= 8;
    }

    // Headroom beats the target. This one WANTS a boost and must not get it:
    // a track whose peak is already near full scale has nowhere to go, and
    // clipping is far more obvious than being a decibel quiet.
    {
        const float rms = (float)pow(10.0, -26.0 / 20.0);      // 8 dB quiet
        const float g = Loudness_GainFrom(0.99f, rms, -18.0f);
        if (0.99f * g > LOUD_PEAK_CEILING + 0.001f) bad |= 16;
        if (g <= 0.0f) bad |= 32;
    }

    // Silence must not produce a division or an enormous gain.
    {
        const float g = Loudness_GainFrom(0.0f, 0.0f, -18.0f);
        if (g != 1.0f) bad |= 64;
    }

    // An unmeasured track plays exactly as it always did. This is the property
    // that makes the whole feature safe to ship: until something is measured,
    // nothing about it changes.
    if (Loudness_GainFor(0) != 1.0f) bad |= 128;

    // And the target is honoured rather than hard-coded -- the setting has to
    // do something.
    {
        const float rms = (float)pow(10.0, -18.0 / 20.0);
        const float a = Loudness_GainFrom(0.2f, rms, -18.0f);
        const float b = Loudness_GainFrom(0.2f, rms, -12.0f);
        if (!(b > a * 1.9f && b < a * 2.1f)) bad |= 256;
    }

    return bad;
}

// Measures a file end to end, for the test host: it writes a wav at a known
// amplitude and checks the number that comes back.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestAnalyse(
    const char* path, float* peak, float* rms)
{
    return Loudness_Analyse(path, peak, rms) ? 0 : -1;
}

extern "C" __declspec(dllexport) float BF42Radio_SelfTestGainFrom(
    float peak, float rms, float targetDb)
{
    return Loudness_GainFrom(peak, rms, targetDb);
}
