// Proximity voice chat.
//
// Almost all of this already existed. Opus is vendored and tested, the relay is
// running, positions are range-gated, and playback through a ring buffer and a
// custom ma_data_source inherits spatialisation, attenuation and Doppler for
// free. What is genuinely new is the microphone and the push-to-talk key.
//
// Tuned differently from the music, deliberately:
//   OPUS_APPLICATION_VOIP rather than AUDIO, at a fifth of the bitrate
//   DTX, so holding the key through a silence costs almost nothing
//   ~60 ms of jitter buffer rather than 250 -- a delay you would never notice
//   on a song makes conversation unusable
//   attached to the PLAYER, not their vehicle, and audible over a much shorter
//   range, because shouting does not carry as far as a car stereo
//
// Push-to-talk is the default and it is not only about etiquette: an open mic
// next to speakers will pick up other people's radios coming out of them and
// send them back, which is a feedback loop this has no echo canceller to
// break. Headphones, or push-to-talk, or both.

#include "common.h"
#include "protocol.h"
#include "miniaudio.h"
#include "opus.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

#define VOICE_RING_FRAMES (BFR_OPUS_RATE / 2)

// ---------------------------------------------------------------- capture

static ma_device    g_mic;
static ma_pcm_rb    g_micRing;
static OpusEncoder* g_encoder = NULL;
static bool  g_micUp     = false;
static bool  g_ringUp    = false;
static bool  g_talking   = false;
static bool  g_wasTalking = false;
static bfr_u32 g_seq     = 0;
static bool  g_keyDown   = false;

static unsigned char g_pending[BFR_FRAMES_PER_PKT][BFR_VOICE_MAX_FRAME];
static int           g_pendingSize[BFR_FRAMES_PER_PKT];
static int           g_pendingCount = 0;

// Voice activation. "No hotkey" done properly is not "transmit everything" --
// that sends every keyboard clack and fan hum to everyone standing near you,
// and on speakers it feeds the room back into itself. Instead the gate opens on
// sound above a threshold and stays open for a moment afterwards, so the pauses
// between words do not chop the sentence up.
static float g_inputLevel   = 0.0f;   // smoothed peak, for the meter
static DWORD g_vadOpenUntil = 0;

float Voice_InputLevel()     { return g_inputLevel; }
float Voice_ActivationLevel(){ return g_cfg.voiceActivation; }

// Runs on miniaudio's capture thread. Does the least possible: copy into the
// ring and leave. Encoding here would put Opus on the audio thread for no
// reason and risk an overrun on a slow frame.
static void CaptureCallback(ma_device* dev, void* out, const void* in, ma_uint32 frames)
{
    (void)dev; (void)out;
    if (!g_ringUp || !in) return;

    const float* src = (const float*)in;
    ma_uint32 done = 0;
    while (done < frames) {
        ma_uint32 want = frames - done;
        void* dst = NULL;
        if (ma_pcm_rb_acquire_write(&g_micRing, &want, &dst) != MA_SUCCESS || want == 0)
            break;                       // ring full: drop, rather than stall capture
        memcpy(dst, src + done, (size_t)want * sizeof(float));
        ma_pcm_rb_commit_write(&g_micRing, want);
        done += want;
    }
}

bool Voice_IsUp()      { return g_micUp; }
bool Voice_IsTalking() { return g_talking; }

void Voice_Reset();      // defined below; see the note inside Voice_Shutdown

void Voice_Shutdown()
{
    // Speakers first, and from HERE rather than from the caller.
    //
    // This used to tear down only the microphone -- device, capture ring,
    // encoder -- and leave every SPEAKER exactly as it was: an ma_sound still
    // playing, still attached to a stream ring buffer, with the network being
    // closed underneath it and nothing left to feed it. Radio_Shutdown happened
    // to call Voice_Reset() first and so escaped it; the settings-menu toggle
    // did not, which meant switching "Hear other players" off while somebody
    // was mid-sentence left live voices wired to abandoned buffers.
    //
    // Making shutdown responsible for all of its own state is what stops the
    // two paths drifting apart again -- the caller cannot forget what it is not
    // being asked to remember. Voice_Reset is idempotent, so the explicit call
    // in Radio_Shutdown remains harmless.
    Voice_Reset();

    if (g_micUp)  { ma_device_uninit(&g_mic); g_micUp = false; }
    if (g_ringUp) { ma_pcm_rb_uninit(&g_micRing); g_ringUp = false; }
    if (g_encoder) { opus_encoder_destroy(g_encoder); g_encoder = NULL; }
    g_talking = g_wasTalking = false;
    g_pendingCount = 0;
}

bool Voice_Init()
{
    if (g_micUp) return true;
    if (!g_cfg.voiceEnabled) return false;

    if (ma_pcm_rb_init(ma_format_f32, 1, VOICE_RING_FRAMES, NULL, NULL, &g_micRing)
        != MA_SUCCESS) {
        Log("voice: could not create the capture ring");
        return false;
    }
    g_ringUp = true;

    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.format   = ma_format_f32;
    cfg.capture.channels = 1;
    cfg.sampleRate       = BFR_OPUS_RATE;
    cfg.dataCallback     = CaptureCallback;

    if (ma_device_init(NULL, &cfg, &g_mic) != MA_SUCCESS) {
        Log("voice: no microphone available -- voice chat disabled");
        Voice_Shutdown();
        return false;
    }
    if (ma_device_start(&g_mic) != MA_SUCCESS) {
        Log("voice: could not start the microphone");
        Voice_Shutdown();
        return false;
    }
    g_micUp = true;

    int err = 0;
    g_encoder = opus_encoder_create(BFR_OPUS_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !g_encoder) {
        Log("voice: opus_encoder_create failed: %s", opus_strerror(err));
        Voice_Shutdown();
        return false;
    }
    opus_encoder_ctl(g_encoder, OPUS_SET_BITRATE(g_cfg.voiceBitrate));
    opus_encoder_ctl(g_encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(g_encoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(g_encoder, OPUS_SET_PACKET_LOSS_PERC(10));
    // Discontinuous transmission: Opus emits almost nothing through a silence,
    // so holding the key while not speaking costs essentially no bandwidth.
    opus_encoder_ctl(g_encoder, OPUS_SET_DTX(1));

    Log("voice: microphone up, %d kbps VOIP, %s",
        g_cfg.voiceBitrate / 1000,
        g_cfg.voiceOpenMic ? "open mic" : "push to talk");
    return true;
}

static bool GameHasFocus()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// Held, not edge-triggered: this is a key you speak over.
static bool TalkKeyHeld()
{
    if (!GameHasFocus()) return false;
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    if (g_cfg.voiceKeyNeedsCtrl && !ctrl) return false;
    return (GetAsyncKeyState(g_cfg.voiceKey) & 0x8000) != 0;
}

// Whether this frame should go out. In voice-activated mode the level decides;
// otherwise the key does. Either way the game has to be in front, so you are
// not broadcasting your desktop after alt-tabbing away.
static bool GateOpen(float peak)
{
    if (!GameHasFocus()) return false;

    if (!g_cfg.voiceOpenMic) return TalkKeyHeld();

    const DWORD now = GetTickCount();
    if (peak >= g_cfg.voiceActivation)
        g_vadOpenUntil = now + (DWORD)g_cfg.voiceHoldMs;
    return now < g_vadOpenUntil;
}

// Called from the tick. Drains the capture ring, encodes whole 20 ms frames and
// hands each full datagram to the caller.
void Voice_Pump(const float* listenerPos,
                void (*emit)(const void* pkt, int len))
{
    if (!g_micUp || !emit) return;

    // Always drain, even when not transmitting: otherwise the ring fills while
    // the gate is shut and the first thing anyone hears when it opens is a
    // second of stale audio. Draining also keeps the level meter live, which is
    // what makes the activation threshold possible to set by eye.
    float pcm[BFR_OPUS_FRAME];
    int burst = 0;

    while (burst < 16) {
        if (ma_pcm_rb_available_read(&g_micRing) < BFR_OPUS_FRAME) break;
        burst++;

        int filled = 0;
        while (filled < BFR_OPUS_FRAME) {
            ma_uint32 want = BFR_OPUS_FRAME - filled;
            void* src = NULL;
            if (ma_pcm_rb_acquire_read(&g_micRing, &want, &src) != MA_SUCCESS || want == 0)
                break;
            memcpy(pcm + filled, src, (size_t)want * sizeof(float));
            ma_pcm_rb_commit_read(&g_micRing, want);
            filled += want;
        }
        if (filled < BFR_OPUS_FRAME) break;

        // Peak rather than RMS: speech is spiky and peak reacts fast enough
        // that the first syllable is not clipped off. Decay is slower than the
        // attack so the meter is readable rather than flickering.
        float peak = 0.0f;
        for (int i = 0; i < BFR_OPUS_FRAME; i++) {
            const float a = pcm[i] < 0.0f ? -pcm[i] : pcm[i];
            if (a > peak) peak = a;
        }
        g_inputLevel += (peak > g_inputLevel ? 0.5f : 0.05f) * (peak - g_inputLevel);

        const bool held = GateOpen(peak);
        if (held != g_wasTalking) {
            g_wasTalking = held;
            g_talking = held;
            Log("voice: %s", held ? "transmitting" : "stopped");
            if (!held) g_pendingCount = 0;
        }
        if (!held) continue;                    // captured and discarded

        const int n = opus_encode_float(g_encoder, pcm, BFR_OPUS_FRAME,
                                        g_pending[g_pendingCount], BFR_VOICE_MAX_FRAME);
        if (n <= 0) continue;
        // DTX collapses a silent frame to a byte or two. Sending it keeps the
        // sequence honest at negligible cost, which is simpler than teaching
        // the receiver about gaps that are not losses.
        g_pendingSize[g_pendingCount] = n;
        g_pendingCount++;

        if (g_pendingCount >= BFR_FRAMES_PER_PKT) {
            unsigned char buf[BFR_MAX_PACKET];
            bfr_voice_head* v = (bfr_voice_head*)buf;
            memset(v, 0, sizeof(*v));

            v->hdr.magic   = BFR_MAGIC;
            v->hdr.version = BFR_VERSION;
            v->hdr.type    = BFR_MSG_VOICE;
            v->seq         = g_seq++;
            v->frames      = (bfr_u8)g_pendingCount;
            if (listenerPos) { v->x = listenerPos[0]; v->y = listenerPos[1]; v->z = listenerPos[2]; }
            strncpy_s(v->name, sizeof(v->name), g_cfg.netName, _TRUNCATE);

            int off = sizeof(bfr_voice_head);
            for (int i = 0; i < g_pendingCount; i++) {
                v->size[i] = (bfr_u16)g_pendingSize[i];
                memcpy(buf + off, g_pending[i], g_pendingSize[i]);
                off += g_pendingSize[i];
            }
            v->hdr.length = (bfr_u16)off;

            emit(buf, off);
            g_pendingCount = 0;
        }
    }
}

// ---------------------------------------------------------------- speakers

struct Speaker {
    bool  active;
    unsigned clientId;
    char  name[BFR_NAME_MAX];
    int   voice;
    float x, y, z;
    DWORD lastPacket;
    bool  started;
};

static Speaker g_speaker[AUDIO_MAX_VOICES - AUDIO_SPEECH_FIRST];
#define SPEAKER_SLOTS (int)(sizeof(g_speaker) / sizeof(g_speaker[0]))

static void SpeakerRelease(Speaker* sp)
{
    if (sp->voice >= 0) {
        Audio_Stop(sp->voice, 60);
        Audio_Release(sp->voice);
        Stream_RecvRelease(sp->voice);
    }
    memset(sp, 0, sizeof(*sp));
    sp->voice = -1;
}

void Voice_Reset()
{
    for (int i = 0; i < SPEAKER_SLOTS; i++) {
        g_speaker[i].voice = g_speaker[i].active ? g_speaker[i].voice : -1;
        SpeakerRelease(&g_speaker[i]);
    }
}


// Does shutting the voice system down actually let go of the speakers?
//
// It did not, and nothing could see it: the speaker pool is only populated by
// live network traffic, so no test ever had one to lose. This fabricates the
// state instead -- an occupied slot with no real audio voice behind it (-1, so
// SpeakerRelease touches no device) -- and asserts the count returns to zero.
//
// Returns 0 on success, or a negative code naming the step that failed.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestSpeakerTeardown()
{
    Voice_Reset();
    if (Voice_SpeakerCount() != 0) return -1;      // dirty to begin with

    g_speaker[0].active = true;
    g_speaker[0].voice  = -1;                      // no real voice to release
    strncpy_s(g_speaker[0].name, sizeof(g_speaker[0].name), "Ghost", _TRUNCATE);
    if (Voice_SpeakerCount() != 1) return -2;      // could not fabricate one

    // The path the settings menu takes. It must not leave the slot behind.
    Voice_Shutdown();
    if (Voice_SpeakerCount() != 0) return -3;

    return 0;
}

int Voice_SpeakerCount()
{
    int n = 0;
    for (int i = 0; i < SPEAKER_SLOTS; i++) if (g_speaker[i].active) n++;
    return n;
}

const char* Voice_SpeakerName(int index)
{
    int n = 0;
    for (int i = 0; i < SPEAKER_SLOTS; i++) {
        if (!g_speaker[i].active) continue;
        if (n == index) return g_speaker[i].name;
        n++;
    }
    return NULL;
}

// Anyone audible right now. Drives the music ducking.
bool Voice_AnyoneSpeaking()
{
    for (int i = 0; i < SPEAKER_SLOTS; i++)
        if (g_speaker[i].active && g_speaker[i].started) return true;
    return false;
}

void Voice_HandlePacket(unsigned clientId, const void* pkt, int len)
{
    if (!g_cfg.voiceEnabled || !Audio_IsUp()) return;

    const bfr_voice_head* vh = (const bfr_voice_head*)pkt;

    // Checked before a voice is ever allocated, so a muted speaker costs
    // nothing but the packets we throw away.
    {
        char clean[BFR_NAME_MAX];
        memcpy(clean, vh->name, sizeof(clean));
        bfr_sanitise(clean, sizeof(clean));
        if (Mute_Is(clean)) return;
    }

    Speaker* sp = NULL;
    for (int i = 0; i < SPEAKER_SLOTS; i++)
        if (g_speaker[i].active && g_speaker[i].clientId == clientId) { sp = &g_speaker[i]; break; }

    if (!sp) {
        for (int i = 0; i < SPEAKER_SLOTS; i++) {
            if (g_speaker[i].active) continue;
            sp = &g_speaker[i];
            memset(sp, 0, sizeof(*sp));
            sp->active   = true;
            sp->clientId = clientId;
            sp->voice    = AUDIO_SPEECH_FIRST + i;

            char clean[BFR_NAME_MAX];
            memcpy(clean, vh->name, sizeof(clean));
            bfr_sanitise(clean, sizeof(clean));
            strncpy_s(sp->name, sizeof(sp->name), clean, _TRUNCATE);

            if (!Stream_RecvBeginEx(sp->voice, clientId, g_cfg.voicePrerollMs)) {
                memset(sp, 0, sizeof(*sp));
                return;
            }
            Log("voice: %s started talking", sp->name);
            break;
        }
        if (!sp || !sp->active) return;      // more speakers than we will mix
    }

    sp->x = vh->x; sp->y = vh->y; sp->z = vh->z;
    sp->lastPacket = GetTickCount();

    Stream_RecvPacketEx(sp->voice, pkt, len, sizeof(bfr_voice_head),
                        vh->size, vh->frames, vh->seq);
}

void Voice_Tick()
{
    if (!Audio_IsUp()) return;

    const DWORD now = GetTickCount();

    for (int i = 0; i < SPEAKER_SLOTS; i++) {
        Speaker* sp = &g_speaker[i];
        if (!sp->active) continue;

        // A push-to-talk release just stops the packets, so silence is how a
        // transmission ends. Short timeout, or a released key would leave a
        // voice sitting open for seconds.
        if (now - sp->lastPacket > 800) {
            Log("voice: %s stopped talking", sp->name);
            SpeakerRelease(sp);
            continue;
        }

        if (!sp->started) {
            if (!Stream_RecvReady(sp->voice)) continue;
            void* ds = Stream_RecvDataSource(sp->voice);
            if (!ds || !Audio_PlayDataSource(sp->voice, ds, g_cfg.voiceVolume, 40)) {
                SpeakerRelease(sp);
                continue;
            }
            sp->started = true;
        }

        const float pos[3] = { sp->x, sp->y, sp->z };
        Audio_SetEmitter(sp->voice, pos, NULL);
        Audio_SetVolume(sp->voice, g_cfg.voiceVolume * Mute_Level(sp->name));
    }
}

// ---------------------------------------------------------------- self-test

// Encodes a tone as VOIP and pushes it through the real receive path, exactly
// as a remote speaker would arrive -- everything but the microphone.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestVoiceLoopback(
    int packets, int* outBufferedMs, int* outBytes)
{
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(BFR_OPUS_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !enc) return -1;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000));

    const int voice = AUDIO_SPEECH_FIRST;
    if (!Stream_RecvBeginEx(voice, 0x5EEC0001u, 60)) { opus_encoder_destroy(enc); return -2; }

    double phase = 0.0;
    int totalBytes = 0;

    for (int p = 0; p < packets; p++) {
        unsigned char buf[BFR_MAX_PACKET];
        bfr_voice_head* v = (bfr_voice_head*)buf;
        memset(v, 0, sizeof(*v));
        v->hdr.magic = BFR_MAGIC; v->hdr.version = BFR_VERSION;
        v->hdr.type = BFR_MSG_VOICE;
        v->seq = (bfr_u32)p;
        v->frames = BFR_FRAMES_PER_PKT;
        strncpy_s(v->name, sizeof(v->name), "Tester", _TRUNCATE);

        int off = sizeof(bfr_voice_head);
        for (int f = 0; f < BFR_FRAMES_PER_PKT; f++) {
            float pcm[BFR_OPUS_FRAME];
            for (int i = 0; i < BFR_OPUS_FRAME; i++) {
                pcm[i] = 0.3f * (float)sin(phase);
                phase += 2.0 * 3.14159265358979 * 220.0 / BFR_OPUS_RATE;
            }
            const int n = opus_encode_float(enc, pcm, BFR_OPUS_FRAME,
                                            buf + off, BFR_VOICE_MAX_FRAME);
            if (n <= 0) { opus_encoder_destroy(enc); Stream_RecvRelease(voice); return -3; }
            v->size[f] = (bfr_u16)n;
            off += n;
            totalBytes += n;
        }
        v->hdr.length = (bfr_u16)off;

        if (!bfr_valid(buf, off, BFR_MSG_VOICE)) {
            opus_encoder_destroy(enc); Stream_RecvRelease(voice); return -4;
        }
        Stream_RecvPacketEx(voice, buf, off, sizeof(bfr_voice_head),
                            v->size, v->frames, v->seq);
    }

    if (outBufferedMs) *outBufferedMs = Stream_RecvBufferedMs(voice);
    if (outBytes)      *outBytes = totalBytes;

    const bool ready = Stream_RecvReady(voice);
    opus_encoder_destroy(enc);
    Stream_RecvRelease(voice);
    return ready ? packets : -5;
}
