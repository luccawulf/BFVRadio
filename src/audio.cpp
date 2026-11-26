// Playback, on top of miniaudio's high-level engine.
//
// One voice per radio: voice 0 is yours, 1..N are other players' vehicles heard
// over the network. miniaudio owns the audio thread and mixes them, so there is
// no mixer of ours to get wrong. Everything here is called from the render
// thread; miniaudio's engine and sound objects are safe to drive that way.
//
// Every source is forced to MONO on decode. That is not a detail -- a
// spatialised stereo source has no well-defined position, so a radio has to
// collapse to one channel before miniaudio's spatializer can put it at the
// vehicle and give it distance attenuation and Doppler. BFV does the same thing
// for the same reason. Forcing it in the decoder means it works whatever the
// file happens to be.
//
// Note that Audio_Init() must NOT be called from DllMain -- starting a playback
// device spawns threads and loads audio drivers, neither of which is legal
// under the loader lock. Radio_Tick() brings it up on the first frame instead.

#include "common.h"
#include "miniaudio.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

struct Voice {
    ma_sound   sound;
    ma_decoder decoder;
    bool soundReady;
    bool decoderReady;
    float volume;
    // Loudness normalisation, applied AFTER the perceptual curve. A separate
    // multiplier rather than folded into `volume` because the two mean
    // different things: `volume` is a setting on a 0..1 dial that the curve
    // reshapes, `gain` is a linear correction for how loud this particular
    // file was mastered. Multiplying them before the curve would bend the
    // correction through the dial's own exponential and make it wrong
    // everywhere except at unity.
    float gain;

    // Distance filter. The node sits between the sound and the endpoint, so it
    // filters the spatialised output rather than the raw source -- which is
    // what makes it behave under panning and Doppler as well.
    ma_lpf_node lpf;
    bool        lpfReady;
    float       lpfHz;        // what it is currently set to
};

static ma_engine g_engine;
static Voice     g_voice[AUDIO_MAX_VOICES];
static bool  g_engineUp = false;
static char  g_lastError[256] = {0};

// Cached so a voice created later still picks up the current settings.
static bool  g_spatial     = true;
static float g_minDistance = 20.0f;
static float g_maxDistance = 160.0f;
static float g_rolloff     = 1.0f;
static float g_doppler     = 1.0f;

static void SetError(const char* what, ma_result r)
{
    _snprintf_s(g_lastError, sizeof(g_lastError), _TRUNCATE,
                "%s failed: %s (%d)", what, ma_result_description(r), (int)r);
    Log("audio: %s", g_lastError);
}

static inline bool ValidVoice(int v) { return v >= 0 && v < AUDIO_MAX_VOICES; }

// Volume settings are 0..1 as a PERCEIVED level; miniaudio wants linear
// amplitude. Feeding one straight to the other makes the steps wildly uneven,
// because hearing is logarithmic: 0.20 -> 0.25 is +1.94 dB while 0.85 -> 0.90
// is +0.50 dB, so the top of the range does almost nothing and the bottom
// drops off a cliff.
//
// Squaring is the obvious fix and it does NOT work: it doubles every step in
// decibels, which leaves the ratio between a low step and a high one at 3.90 --
// exactly what linear gives. The spread is the problem, not the scale.
//
// What actually spaces them evenly is an exponential map, because a fixed step
// of the setting then becomes a fixed change in dB:
//
//     gain = 10 ^ ((v - 1) * range / 20)
//
// Over 40 dB, every 0.05 of the setting is 2 dB, wherever you are on the dial.
// Zero is special-cased to true silence rather than -40 dB.
#define VOLUME_RANGE_DB 40.0

static inline float VolumeCurve(float v)
{
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return (float)pow(10.0, (double)(v - 1.0f) * (VOLUME_RANGE_DB / 20.0));
}

const char* Audio_LastError() { return g_lastError; }
bool Audio_IsUp()             { return g_engineUp; }

bool Audio_Init()
{
    if (g_engineUp) return true;

    ma_engine_config cfg = ma_engine_config_init();
    cfg.listenerCount = 1;

    // Let the audio API be pinned from the .ini.
    //
    // On Windows this should never be needed -- WASAPI is right and miniaudio
    // picks it. It exists for WINE, where the radio is not talking to the Linux
    // audio server at all: it asks for WASAPI, and Wine's winepulse/winealsa/
    // winepipewire shim translates that onward. Those shims are separate
    // implementations of very different maturity, so a machine that misbehaves
    // on one can be perfectly happy on another.
    //
    // Being able to say "try DirectSound instead" turns a whole class of
    // unreproducible Linux-only audio faults into a one-line experiment.
    static ma_backend backends[1];
    ma_context ctx;
    bool haveCtx = false;
    if (g_cfg.audioBackend[0]) {
        const char* want = g_cfg.audioBackend;
        int ok = 1;
        if      (_stricmp(want, "wasapi") == 0) backends[0] = ma_backend_wasapi;
        else if (_stricmp(want, "dsound") == 0 ||
                 _stricmp(want, "directsound") == 0) backends[0] = ma_backend_dsound;
        else if (_stricmp(want, "winmm")  == 0) backends[0] = ma_backend_winmm;
        else if (_stricmp(want, "null")   == 0) backends[0] = ma_backend_null;
        else { ok = 0; Log("audio: unknown Backend \"%s\" -- using the default order", want); }

        if (ok) {
            ma_context_config cctx = ma_context_config_init();
            if (ma_context_init(backends, 1, &cctx, &ctx) == MA_SUCCESS) {
                cfg.pContext = &ctx;
                haveCtx = true;
                Log("audio: forcing the %s backend", want);
            } else {
                Log("audio: %s is not available here -- using the default order", want);
            }
        }
    }

    ma_result r = ma_engine_init(&cfg, &g_engine);
    if (r != MA_SUCCESS) {
        SetError("ma_engine_init", r);
        if (haveCtx) ma_context_uninit(&ctx);
        return false;
    }

    memset(g_voice, 0, sizeof(g_voice));
    for (int i = 0; i < AUDIO_MAX_VOICES; i++) g_voice[i].gain = 1.0f;
    g_engineUp = true;
    Log("audio: engine up, %u Hz, %u channel(s) out, %d voices, backend %s",
        (unsigned)ma_engine_get_sample_rate(&g_engine),
        (unsigned)ma_engine_get_channels(&g_engine), AUDIO_MAX_VOICES,
        ma_get_backend_name(ma_engine_get_device(&g_engine)
                            ? ma_engine_get_device(&g_engine)->pContext->backend
                            : ma_backend_null));
    return true;
}

// Releases one voice's track. The engine keeps running -- only Audio_Shutdown
// tears that down. The sound must go before the decoder it reads from.
static void ReleaseFilter(int v);

static void ReleaseVoice(int v)
{
    if (!ValidVoice(v)) return;
    Voice& vo = g_voice[v];
    // Before the sound: the node is downstream of it and must not outlive it.
    ReleaseFilter(v);
    if (vo.soundReady) {
        ma_sound_uninit(&vo.sound);
        vo.soundReady = false;
    }
    if (vo.decoderReady) {
        ma_decoder_uninit(&vo.decoder);
        vo.decoderReady = false;
    }
    // The normalisation gain is deliberately NOT reset here.
    //
    // This function has two callers with opposite needs: Audio_Play calls it to
    // recycle the slot it is about to fill, and Audio_Release calls it to give
    // the slot up. Clearing the gain in the shared path silently defeated the
    // whole feature -- Audio_Play's first statement is ReleaseVoice, so the
    // value Audio_SetGain had just written was wiped before the set_volume that
    // was supposed to consume it, and every track played at unity. The gain is
    // cleared where a slot is actually surrendered instead: see Audio_Release
    // and Audio_Shutdown.
}

// The loudness correction for whatever this voice is about to play.
//
// Set it BEFORE Audio_Play: that call applies volume and gain together in one
// ma_sound_set_volume, so the level is right from the first sample and nothing
// races the fade it schedules. Audio_SetVolume carries it forward for every
// later change to the dial.
//
// That contract only holds because ReleaseVoice no longer clears the field --
// Audio_Play begins by calling it, so a reset there wiped the gain a caller had
// just set and left every track at unity. The feature looked implemented, the
// arithmetic tests passed, and nothing was normalised. BF42Radio_SelfTestGain
// below is what stops that coming back.
void Audio_SetGain(int v, float g)
{
    if (!ValidVoice(v)) return;
    if (g < 0.0f)  g = 0.0f;
    if (g > 8.0f)  g = 8.0f;         // +18 dB, far past anything we ask for
    g_voice[v].gain = g;
    if (g_voice[v].soundReady)
        ma_sound_set_volume(&g_voice[v].sound,
                            VolumeCurve(g_voice[v].volume) * g);
}

float Audio_Gain(int v) { return ValidVoice(v) ? g_voice[v].gain : 1.0f; }

// Give the slot up entirely. Unlike the recycling ReleaseVoice above, this is
// the point at which the next occupant is a different track, so the gain goes.
void Audio_Release(int v)
{
    ReleaseVoice(v);
    if (ValidVoice(v)) g_voice[v].gain = 1.0f;
}

void Audio_Shutdown()
{
    for (int v = 0; v < AUDIO_MAX_VOICES; v++) {
        ReleaseVoice(v);
        g_voice[v].gain = 1.0f;
    }
    if (g_engineUp) {
        ma_engine_uninit(&g_engine);
        g_engineUp = false;
        Log("audio: engine down");
    }
}

static void ApplySpatial(int v)
{
    Voice& vo = g_voice[v];
    if (!vo.soundReady) return;

    ma_sound_set_spatialization_enabled(&vo.sound, g_spatial ? MA_TRUE : MA_FALSE);
    if (g_spatial) {
        ma_sound_set_attenuation_model(&vo.sound, ma_attenuation_model_linear);
        ma_sound_set_min_distance(&vo.sound, g_minDistance);
        ma_sound_set_max_distance(&vo.sound, g_maxDistance);
        ma_sound_set_rolloff(&vo.sound, g_rolloff);
        ma_sound_set_doppler_factor(&vo.sound, g_doppler);
    }
}

// ---------------------------------------------------------------- distance

// The cutoff a given distance should sound like.
//
// Pure and separately testable, because the curve is the whole feature and it
// is the one part you cannot check by reading it. Exponential rather than
// linear: hearing works in octaves, so a straight-line sweep from 20 kHz to
// 700 Hz spends almost all of its travel in a range nobody can hear changing,
// then collapses at the very end. Geometric interpolation moves at a constant
// number of octaves per metre, which is what "gradually muffling" actually
// sounds like.
#define AUDIO_OPEN_HZ 20000.0f

float Audio_CutoffForDistance(float distance, float minD, float maxD, float farHz)
{
    if (farHz <= 0.0f || farHz >= AUDIO_OPEN_HZ) return AUDIO_OPEN_HZ;
    if (maxD <= minD) return AUDIO_OPEN_HZ;

    float t = (distance - minD) / (maxD - minD);
    if (t <= 0.0f) return AUDIO_OPEN_HZ;   // inside the cabin: untouched
    if (t >= 1.0f) return farHz;

    // 20000 * (farHz/20000)^t
    return AUDIO_OPEN_HZ * (float)pow((double)(farHz / AUDIO_OPEN_HZ), (double)t);
}

// Puts the filter in the signal path for one voice: sound -> lpf -> endpoint.
static bool EnsureFilter(int v)
{
    Voice& vo = g_voice[v];
    if (vo.lpfReady) return true;
    if (!vo.soundReady) return false;

    ma_lpf_node_config cfg = ma_lpf_node_config_init(
        ma_engine_get_channels(&g_engine),
        ma_engine_get_sample_rate(&g_engine),
        AUDIO_OPEN_HZ, 2);

    if (ma_lpf_node_init(ma_engine_get_node_graph(&g_engine), &cfg, NULL, &vo.lpf)
        != MA_SUCCESS)
        return false;

    if (ma_node_attach_output_bus(&vo.lpf, 0,
                                  ma_node_graph_get_endpoint(ma_engine_get_node_graph(&g_engine)), 0)
        != MA_SUCCESS ||
        ma_node_attach_output_bus(&vo.sound, 0, &vo.lpf, 0) != MA_SUCCESS) {
        ma_lpf_node_uninit(&vo.lpf, NULL);
        return false;
    }

    vo.lpfReady = true;
    vo.lpfHz    = AUDIO_OPEN_HZ;
    return true;
}

static void ReleaseFilter(int v)
{
    Voice& vo = g_voice[v];
    if (!vo.lpfReady) return;
    // Put the sound back on the endpoint FIRST. Uninitialising a node the
    // sound still feeds would leave it pointing at freed memory, and the
    // device thread is reading this graph the whole time.
    if (vo.soundReady)
        ma_node_attach_output_bus(&vo.sound, 0,
            ma_node_graph_get_endpoint(ma_engine_get_node_graph(&g_engine)), 0);
    ma_lpf_node_uninit(&vo.lpf, NULL);
    vo.lpfReady = false;
    vo.lpfHz    = 0.0f;
}

void Audio_TickFilters()
{
    if (!g_engineUp) return;

    const ma_vec3f lp = ma_engine_listener_get_position(&g_engine, 0);

    for (int v = 0; v < AUDIO_MAX_VOICES; v++) {
        Voice& vo = g_voice[v];
        if (!vo.soundReady) { ReleaseFilter(v); continue; }

        // Switched off, or nothing to measure against: get out of the way
        // entirely rather than sit in the path at 20 kHz doing arithmetic.
        if (!g_cfg.distanceFilter || !g_spatial) { ReleaseFilter(v); continue; }
        if (!EnsureFilter(v)) continue;

        const ma_vec3f sp = ma_sound_get_position(&vo.sound);
        const float dx = sp.x - lp.x, dy = sp.y - lp.y, dz = sp.z - lp.z;
        const float d  = (float)sqrt((double)(dx*dx + dy*dy + dz*dz));

        const float want = Audio_CutoffForDistance(d, g_minDistance, g_maxDistance,
                                                   g_cfg.distanceFilterHz);

        // Only actually reinit when it has moved enough to hear. Rebuilding a
        // biquad every frame is both wasteful and audible -- the coefficients
        // jump rather than glide, which ticks.
        const float ratio = want > vo.lpfHz ? want / vo.lpfHz : vo.lpfHz / want;
        if (vo.lpfHz <= 0.0f || ratio > 1.05f) {
            ma_lpf_config lc = ma_lpf_config_init(
                ma_format_f32, ma_engine_get_channels(&g_engine),
                ma_engine_get_sample_rate(&g_engine), want, 2);
            if (ma_lpf_node_reinit(&lc, &vo.lpf) == MA_SUCCESS) vo.lpfHz = want;
        }
    }
}

void Audio_ConfigureSpatial(bool enabled, float minDistance, float maxDistance,
                            float rolloff, float doppler)
{
    g_spatial     = enabled;
    g_minDistance = minDistance;
    g_maxDistance = maxDistance;
    g_rolloff     = rolloff;
    g_doppler     = doppler;

    for (int v = 0; v < AUDIO_MAX_VOICES; v++) ApplySpatial(v);
}

// Loads and starts one file on one voice. startSec seeks in before the first
// sample is heard, which is how a station appears to have kept playing while you
// were not listening -- and how a remote radio is joined mid-song.
bool Audio_Play(int v, const char* path, float volume, int fadeMs, double startSec)
{
    if (!g_engineUp || !ValidVoice(v) || !path || !*path) return false;

    ReleaseVoice(v);
    Voice& vo = g_voice[v];

    // Decode straight to one channel at the engine's own rate. A ma_decoder
    // reads from the file on demand, so this streams: a three-minute song never
    // sits in memory decoded.
    ma_decoder_config dcfg = ma_decoder_config_init(
        ma_format_f32, 1, ma_engine_get_sample_rate(&g_engine));

    // Staged, because this whole block is one silent stretch otherwise.
    //
    // A crash somewhere in here leaves a log that stops after "radio: playing"
    // with no indication of whether the file opened, the sound was created, the
    // seek ran or the device choked on being started -- four completely
    // different problems. Only the local voice is traced: remote voices come
    // through here constantly and would bury the log.
    const bool trace = (v == AUDIO_LOCAL_VOICE);

    if (trace) Log("audio: opening %s", path);
    ma_result r = ma_decoder_init_file(path, &dcfg, &vo.decoder);
    if (r != MA_SUCCESS) {
        SetError("ma_decoder_init_file", r);
        return false;
    }
    vo.decoderReady = true;
    if (trace) Log("audio: decoder ready, creating the sound");

    const ma_uint32 flags = g_spatial ? 0 : MA_SOUND_FLAG_NO_SPATIALIZATION;
    r = ma_sound_init_from_data_source(&g_engine, &vo.decoder, flags, NULL, &vo.sound);
    if (r != MA_SUCCESS) {
        SetError("ma_sound_init_from_data_source", r);
        ReleaseVoice(v);
        return false;
    }
    vo.soundReady = true;
    vo.volume = volume;
    if (trace) Log("audio: sound created, applying 3D");

    ApplySpatial(v);

    if (startSec > 0.25) {
        float len = 0.0f;
        if (ma_sound_get_length_in_seconds(&vo.sound, &len) == MA_SUCCESS && len > 1.0f) {
            // Never seek to the last moment of a track; that would fire the
            // end-of-track advance immediately and skip the song entirely.
            double target = startSec;
            if (target > (double)len - 1.0) target = 0.0;
            if (target > 0.25) ma_sound_seek_to_second(&vo.sound, (float)target);
        }
    }

    // The fader is a MULTIPLIER on top of the node volume, not the volume
    // itself -- miniaudio's own note: "if volumeBeg and volumeEnd is equal to 1,
    // no fading happens". So it fades 0 -> 1 and the level is carried entirely
    // by set_volume. Fading to the level instead squares it, which is a bug
    // this had: the first play sounded right only because the ducking pass
    // happened to call reset_fade, and re-entering a vehicle came back 18 dB
    // quieter because it did not.
    ma_sound_set_volume(&vo.sound, VolumeCurve(volume) * vo.gain);
    if (fadeMs > 0)
        ma_sound_set_fade_in_milliseconds(&vo.sound, 0.0f, 1.0f, (ma_uint64)fadeMs);

    if (trace) Log("audio: starting playback");
    r = ma_sound_start(&vo.sound);
    if (trace && r == MA_SUCCESS) Log("audio: playing");
    if (r != MA_SUCCESS) {
        SetError("ma_sound_start", r);
        ReleaseVoice(v);
        return false;
    }
    return true;
}

// Plays a caller-owned data source -- a live Opus stream from stream.cpp. The
// voice takes no ownership: only the ma_sound is torn down here, the source
// outlives it and is released by whoever created it.
bool Audio_PlayDataSource(int v, void* dataSource, float volume, int fadeMs)
{
    if (!g_engineUp || !ValidVoice(v) || !dataSource) return false;

    ReleaseVoice(v);
    Voice& vo = g_voice[v];

    const ma_uint32 flags = g_spatial ? 0 : MA_SOUND_FLAG_NO_SPATIALIZATION;
    ma_result r = ma_sound_init_from_data_source(
        &g_engine, (ma_data_source*)dataSource, flags, NULL, &vo.sound);
    if (r != MA_SUCCESS) {
        SetError("ma_sound_init_from_data_source (stream)", r);
        return false;
    }
    vo.soundReady = true;
    vo.volume = volume;

    ApplySpatial(v);
    // The fader is a MULTIPLIER on top of the node volume, not the volume
    // itself -- miniaudio's own note: "if volumeBeg and volumeEnd is equal to 1,
    // no fading happens". So it fades 0 -> 1 and the level is carried entirely
    // by set_volume. Fading to the level instead squares it, which is a bug
    // this had: the first play sounded right only because the ducking pass
    // happened to call reset_fade, and re-entering a vehicle came back 18 dB
    // quieter because it did not.
    // No gain here: a stream arrives already normalised by whoever encoded it.
    vo.gain = 1.0f;
    ma_sound_set_volume(&vo.sound, VolumeCurve(volume));
    if (fadeMs > 0)
        ma_sound_set_fade_in_milliseconds(&vo.sound, 0.0f, 1.0f, (ma_uint64)fadeMs);

    r = ma_sound_start(&vo.sound);
    if (r != MA_SUCCESS) {
        SetError("ma_sound_start (stream)", r);
        ReleaseVoice(v);
        return false;
    }
    return true;
}

// Fades out and stops, but deliberately keeps the sound object alive so the
// fade is actually heard -- uninitialising here would cut it dead. The next
// Audio_Play() on this voice releases it.
void Audio_Stop(int v, int fadeMs)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return;

    if (fadeMs > 0)
        ma_sound_stop_with_fade_in_milliseconds(&g_voice[v].sound, (ma_uint64)fadeMs);
    else
        ma_sound_stop(&g_voice[v].sound);
}

bool Audio_IsPlaying(int v)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return false;
    return ma_sound_is_playing(&g_voice[v].sound) ? true : false;
}

bool Audio_AtEnd(int v)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return false;
    return ma_sound_at_end(&g_voice[v].sound) ? true : false;
}

bool Audio_IsLoaded(int v)
{
    return ValidVoice(v) && g_voice[v].soundReady;
}

void Audio_SetVolume(int v, float x)
{
    if (!ValidVoice(v)) return;
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    g_voice[v].volume = x;
    if (g_voice[v].soundReady) {
        // A scheduled fade would otherwise fight the new volume and win.
        ma_sound_reset_fade(&g_voice[v].sound);
        ma_sound_set_volume(&g_voice[v].sound, VolumeCurve(x) * g_voice[v].gain);
    }
}

// BF1942's world is left-handed -- +X east, +Y up, +Z north -- and miniaudio's
// spatializer works right-handed. Feeding one to the other unconverted mirrors
// left and right. Negating Z flips the handedness for positions and for
// direction vectors alike.
static inline float FlipZ(float z) { return g_cfg.flipHandedness ? -z : z; }

void Audio_SetListener(const float* pos, const float* forward, const float* up,
                       const float* velocity)
{
    if (!g_engineUp) return;

    ma_engine_listener_set_position (&g_engine, 0, pos[0], pos[1], FlipZ(pos[2]));
    ma_engine_listener_set_direction(&g_engine, 0, forward[0], forward[1], FlipZ(forward[2]));
    ma_engine_listener_set_world_up (&g_engine, 0, up[0], up[1], FlipZ(up[2]));
    if (velocity)
        ma_engine_listener_set_velocity(&g_engine, 0,
                                        velocity[0], velocity[1], FlipZ(velocity[2]));
}

void Audio_SetEmitter(int v, const float* pos, const float* velocity)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return;

    ma_sound_set_position(&g_voice[v].sound, pos[0], pos[1], FlipZ(pos[2]));
    if (velocity)
        ma_sound_set_velocity(&g_voice[v].sound,
                              velocity[0], velocity[1], FlipZ(velocity[2]));
}

double Audio_PositionSec(int v)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return 0.0;
    float c = 0.0f;
    if (ma_sound_get_cursor_in_seconds(&g_voice[v].sound, &c) != MA_SUCCESS) return 0.0;
    return (double)c;
}

double Audio_LengthSec(int v)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return 0.0;
    float l = 0.0f;
    if (ma_sound_get_length_in_seconds(&g_voice[v].sound, &l) != MA_SUCCESS) return 0.0;
    return (double)l;
}

// Nudges a voice back onto a remote clock without an audible reseek. Small
// drift is corrected by pitch, because seeking every update would stutter
// constantly; only a large gap is worth a hard seek.
void Audio_Resync(int v, double targetSec, double tolerance)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady) return;

    const double now = Audio_PositionSec(v);
    const double drift = targetSec - now;

    if (fabs(drift) > tolerance * 8.0) {
        ma_sound_seek_to_second(&g_voice[v].sound, (float)targetSec);
        ma_sound_set_pitch(&g_voice[v].sound, 1.0f);
        return;
    }
    if (fabs(drift) > tolerance) {
        // +/-2% is inaudible on music and pulls a quarter-second of drift out
        // in a few seconds.
        const float pitch = (drift > 0.0) ? 1.02f : 0.98f;
        ma_sound_set_pitch(&g_voice[v].sound, pitch);
    } else {
        ma_sound_set_pitch(&g_voice[v].sound, 1.0f);
    }
}

// Distance from the listener to a voice. ma_vec3f_len() is defined inside
// miniaudio's implementation section with no prototype in the public header, so
// the length is worked out here instead.
float Audio_DistanceToListener(int v)
{
    if (!ValidVoice(v) || !g_voice[v].soundReady || !g_engineUp) return 0.0f;
    const ma_vec3f d = ma_sound_get_direction_to_listener(&g_voice[v].sound);
    return (float)sqrt((double)(d.x * d.x + d.y * d.y + d.z * d.z));
}

// ---------------------------------------------------------------- self-test
// Opens a real file through the real path and reports what happened, so the
// decode-and-play half of the radio can be proven on the build machine rather
// than only in the game. Return codes:
//   0 no audio device   1 file would not open   2 opened but never advanced
//   3 played            -1 bad arguments
extern "C" __declspec(dllexport) int BF42Radio_SelfTestAudioProbe(
    const char* path, int waitMs, double* outPos, double* outLen)
{
    if (!path || !*path) return -1;
    if (outPos) *outPos = 0.0;
    if (outLen) *outLen = 0.0;

    if (!Audio_Init()) return 0;
    if (!Audio_Play(0, path, 0.0f, 0, 0.0)) return 1;   // silent: a test, not a concert

    if (outLen) *outLen = Audio_LengthSec(0);
    Sleep(waitMs > 0 ? waitMs : 300);

    const double pos = Audio_PositionSec(0);
    if (outPos) *outPos = pos;

    Audio_Stop(0, 0);
    ReleaseVoice(0);
    return pos > 0.0 ? 3 : 2;
}

// Plays with a fade and reports where the level actually lands once the fade
// has run, which is the only way to catch the fader and the node volume being
// multiplied together. Returns the node volume; the fader gain comes back in
// outFade. Their product is what you hear.
extern "C" __declspec(dllexport) float BF42Radio_SelfTestFadeSettle(
    const char* path, float volume, int fadeMs, float* outFade)
{
    if (outFade) *outFade = -1.0f;
    if (!Audio_Init()) return -1.0f;
    if (!Audio_Play(0, path, volume, fadeMs, 0.0)) return -2.0f;

    Sleep(fadeMs + 150);        // let the fade finish

    const float nodeVol = ma_sound_get_volume(&g_voice[0].sound);
    if (outFade) *outFade = ma_sound_get_current_fade_volume(&g_voice[0].sound);

    Audio_Stop(0, 0);
    ReleaseVoice(0);
    return nodeVol;
}

// Gain survives the play call, and actually reaches the mixer.
//
// This is the test that was missing. The loudness suite checked the ARITHMETIC
// -- Loudness_GainFrom, Loudness_Analyse -- and passed while the number it
// computed was being thrown away one function call later. Reading the node's
// own volume back is the only thing that proves the correction is applied
// rather than merely calculated.
//
// Returns the node volume; *outGain gets Audio_Gain, so a failure says which of
// the two halves broke.
extern "C" __declspec(dllexport) float BF42Radio_SelfTestGain(
    const char* path, float volume, float gain, float* outGain)
{
    if (outGain) *outGain = -1.0f;
    if (!Audio_Init()) return -1.0f;

    // Exactly the order the two production call sites use.
    Audio_SetGain(0, gain);
    if (!Audio_Play(0, path, volume, 0, 0.0)) return -2.0f;

    const float nodeVol = ma_sound_get_volume(&g_voice[0].sound);
    if (outGain) *outGain = Audio_Gain(0);

    Audio_Stop(0, 0);
    Audio_Release(0);
    // ...and giving the slot up must clear it, or one track's correction would
    // be inherited by whatever plays next.
    if (outGain && Audio_Gain(0) != 1.0f) *outGain = -2.0f;
    return nodeVol;
}

// The distance-filter curve. The one part of the effect you cannot check by
// reading it -- the shape is the whole feature.
extern "C" __declspec(dllexport) float BF42Radio_SelfTestCutoff(
    float distance, float minD, float maxD, float farHz)
{
    return Audio_CutoffForDistance(distance, minD, maxD, farHz);
}

// The fader curve, exposed so the "equal steps should sound equal" claim can be
// checked rather than asserted in a comment.
extern "C" __declspec(dllexport) float BF42Radio_SelfTestVolumeCurve(float v)
{
    return VolumeCurve(v);
}

// Reports the decoded channel count actually feeding the spatializer, so the
// "mono or it cannot be positioned" requirement is asserted rather than assumed.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestChannels(const char* path)
{
    if (!path || !*path) return -1;
    if (!Audio_Init()) return 0;
    if (!Audio_Play(0, path, 0.0f, 0, 0.0)) return -2;

    ma_format fmt; ma_uint32 ch = 0, rate = 0;
    const ma_result r = ma_sound_get_data_format(&g_voice[0].sound, &fmt, &ch, &rate, NULL, 0);

    Audio_Stop(0, 0);
    ReleaseVoice(0);
    return (r == MA_SUCCESS) ? (int)ch : -3;
}

// Proves several voices can be live at once, which is what a server full of
// radios amounts to. Returns how many actually started.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestVoices(const char* path, int count)
{
    if (!path || !*path) return -1;
    if (!Audio_Init()) return 0;
    if (count > AUDIO_MAX_VOICES) count = AUDIO_MAX_VOICES;

    int started = 0;
    for (int v = 0; v < count; v++)
        if (Audio_Play(v, path, 0.0f, 0, 0.0)) started++;

    Sleep(250);

    int playing = 0;
    for (int v = 0; v < count; v++)
        if (Audio_IsPlaying(v)) playing++;

    for (int v = 0; v < count; v++) { Audio_Stop(v, 0); ReleaseVoice(v); }
    return (started == count) ? playing : -started;
}
