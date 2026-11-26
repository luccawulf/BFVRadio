// Streaming the music itself, for listeners who do not hold the song.
//
// The hash path stays primary: if you already have the file you play it
// locally, in perfect sync, for nothing. This is the fallback that makes
// "listen to what someone else is playing" work regardless -- Opus at 96 kbps
// mono, which measured 246 bytes per 20 ms frame and reconstructs a dropped
// datagram from nothing via its own loss concealment.
//
// SENDING pulls a second ma_decoder over the same file. Decoding twice is a
// rounding error of CPU and far simpler than tapping miniaudio's node graph,
// and it means the encoder can be paced by the wall clock rather than by
// whatever the audio thread happens to be doing. Pacing from the render tick
// avoids a thread entirely: we work out how much audio *should* have gone by
// now and send exactly that, with a cap so a loading hitch cannot burst.
//
// RECEIVING decodes into a ma_pcm_rb ring buffer which doubles as the jitter
// buffer, then exposes it as a custom ma_data_source. That is the whole trick
// for playback: a data source drops straight into ma_sound_init_from_data_source
// and inherits the spatialisation, attenuation and Doppler the local radio
// already has, with no special cases anywhere else.

#include "common.h"
#include "protocol.h"
#include "miniaudio.h"
#include "opus.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

// ---------------------------------------------------------------- sending

static ma_decoder   g_encDecoder;
static OpusEncoder* g_encoder     = NULL;
static bool  g_encDecoderReady    = false;
static bool  g_sending            = false;
static DWORD g_sendStartTick      = 0;
// The loudness correction for whatever we are encoding, applied to the PCM
// before Opus sees it.
//
// It has to be baked in here rather than left to the listener, because a
// listener who is being streamed to is by definition one who does NOT hold the
// file -- so they have nothing to measure and no entry to look up. Doing it at
// the source means every listener hears the same level whether they matched
// the song locally or are hearing our encode of it.
static float g_sendGain           = 1.0f;
static ma_uint64 g_framesEncoded  = 0;   // 20 ms frames pushed since start
static bfr_u32 g_seq              = 0;

// Frames waiting to go out in the next datagram.
static unsigned char g_pending[BFR_FRAMES_PER_PKT][BFR_OPUS_MAX_FRAME];
static int           g_pendingSize[BFR_FRAMES_PER_PKT];
static int           g_pendingCount = 0;

// Outgoing accounting, so "96 kbps" can be verified rather than believed. Opus
// is variable-rate, so what actually leaves is never exactly the target.
static ma_uint64 g_sentBytes   = 0;
static ma_uint64 g_sentPackets = 0;

// ---------------------------------------------------------- adaptive bitrate
//
// The sender cannot see its own loss, so listeners report back and the worst
// one governs. Asymmetric on purpose: drop fast when it is going badly, recover
// slowly, because oscillating between rates is more annoying than sitting one
// step low. Opus takes a bitrate change on the fly, mid-stream.
static int   g_targetBitrate = 0;      // what we are currently encoding at
static float g_worstConceal  = 0.0f;   // across all reporters this window
static DWORD g_adaptWindow   = 0;
static DWORD g_lastReport    = 0;

void Stream_ReportFromListener(float concealedPct, int bufferedMs)
{
    (void)bufferedMs;
    if (concealedPct > g_worstConceal) g_worstConceal = concealedPct;
    g_lastReport = GetTickCount();
}

int Stream_CurrentBitrate() { return g_targetBitrate; }

void Stream_AdaptBitrate()
{
    if (!g_sending || !g_encoder || !g_cfg.streamAdaptive) return;

    const DWORD now = GetTickCount();
    if (g_adaptWindow && (now - g_adaptWindow) < 5000) return;
    g_adaptWindow = now;

    // No reports for a while means nobody is listening; leave the rate alone
    // rather than drifting on stale information.
    if (!g_lastReport || (now - g_lastReport) > 15000) {
        g_worstConceal = 0.0f;
        return;
    }

    const int ceiling = g_cfg.streamBitrate;
    const int floorBps = 24000;
    int next = g_targetBitrate;

    if (g_worstConceal > 5.0f)       next = (int)(g_targetBitrate * 0.75f);
    else if (g_worstConceal > 2.0f)  next = (int)(g_targetBitrate * 0.9f);
    else if (g_worstConceal < 1.0f)  next = (int)(g_targetBitrate * 1.15f);

    if (next < floorBps) next = floorBps;
    if (next > ceiling)  next = ceiling;

    if (next != g_targetBitrate) {
        Log("stream: %.1f%% concealed at the worst listener -- bitrate %d -> %d kbps",
            g_worstConceal, g_targetBitrate / 1000, next / 1000);
        g_targetBitrate = next;
        opus_encoder_ctl(g_encoder, OPUS_SET_BITRATE(next));
    }
    g_worstConceal = 0.0f;
}

bool Stream_SendStats(StreamStats* out)
{
    if (!out || !g_sending || !g_sendStartTick) return false;
    memset(out, 0, sizeof(*out));

    const DWORD elapsed = GetTickCount() - g_sendStartTick;
    if (elapsed > 250)
        out->kbps = (float)(g_sentBytes * 8.0 / (elapsed / 1000.0) / 1000.0);
    out->packets = (unsigned)g_sentPackets;
    return true;
}

void Stream_SendStop()
{
    g_sendGain = 1.0f;
    if (g_encDecoderReady) { ma_decoder_uninit(&g_encDecoder); g_encDecoderReady = false; }
    if (g_encoder) { opus_encoder_destroy(g_encoder); g_encoder = NULL; }
    g_sending = false;
    g_pendingCount = 0;
    g_framesEncoded = 0;
    g_sentBytes = 0;
    g_sentPackets = 0;
}

bool Stream_SendBegin(const char* path, double startSec, float gain)
{
    Stream_SendStop();
    if (!path || !*path) return false;
    g_sendGain = (gain > 0.0f && gain <= 8.0f) ? gain : 1.0f;

    // Opus's native rate, and mono because the radio already is.
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, 1, BFR_OPUS_RATE);
    if (ma_decoder_init_file(path, &dcfg, &g_encDecoder) != MA_SUCCESS) {
        Log("stream: could not open %s for encoding", path);
        return false;
    }
    g_encDecoderReady = true;

    if (startSec > 0.25)
        ma_decoder_seek_to_pcm_frame(&g_encDecoder,
                                     (ma_uint64)(startSec * BFR_OPUS_RATE));

    int err = 0;
    g_encoder = opus_encoder_create(BFR_OPUS_RATE, 1, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !g_encoder) {
        Log("stream: opus_encoder_create failed: %s", opus_strerror(err));
        Stream_SendStop();
        return false;
    }
    // A new track keeps whatever rate adaptation had settled on, rather than
    // jumping back to the ceiling and rediscovering the same loss.
    if (g_targetBitrate <= 0 || !g_cfg.streamAdaptive)
        g_targetBitrate = g_cfg.streamBitrate;
    if (g_targetBitrate > g_cfg.streamBitrate) g_targetBitrate = g_cfg.streamBitrate;
    opus_encoder_ctl(g_encoder, OPUS_SET_BITRATE(g_targetBitrate));
    opus_encoder_ctl(g_encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    // Maximum analysis effort. This buys quality at the SAME bitrate rather
    // than spending more of it, and one mono stream is nothing to a machine
    // that is already running the game.
    opus_encoder_ctl(g_encoder, OPUS_SET_COMPLEXITY(10));
    // Inband FEC costs a little bitrate and buys back a lost packet; on UDP
    // across the open internet that is a good trade for music.
    opus_encoder_ctl(g_encoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(g_encoder, OPUS_SET_PACKET_LOSS_PERC(5));

    g_sending        = true;
    g_sendStartTick  = GetTickCount();
    g_framesEncoded  = 0;
    g_pendingCount   = 0;
    Log("stream: encoding \"%s\" at %d kbps from %.1fs",
        path, g_cfg.streamBitrate / 1000, startSec);
    return true;
}

bool Stream_IsSending() { return g_sending; }

// Called from the render tick. Encodes however much audio the wall clock says
// is owed, and hands each full datagram to the caller.
void Stream_SendPump(const float* emitterPos,
                     void (*emit)(const void* pkt, int len))
{
    if (!g_sending || !emit) return;

    const DWORD now = GetTickCount();
    const ma_uint64 owed = (ma_uint64)(now - g_sendStartTick) / 20;   // 20 ms frames
    int burst = 0;

    while (g_framesEncoded < owed && burst < 12) {
        burst++;

        float pcm[BFR_OPUS_FRAME];
        ma_uint64 got = 0;
        if (ma_decoder_read_pcm_frames(&g_encDecoder, pcm, BFR_OPUS_FRAME, &got) != MA_SUCCESS
            || got == 0) {
            // End of the file: the local radio will move to the next track and
            // start us again.
            Stream_SendStop();
            return;
        }
        if (got < BFR_OPUS_FRAME)
            memset(pcm + got, 0, (size_t)(BFR_OPUS_FRAME - got) * sizeof(float));

        // Normalise before encoding. Clamped rather than left to wrap or to
        // hand Opus something outside [-1,1]: the gain is capped so a boost
        // stays under full scale, but a track whose true peak was never in a
        // sampled window can still poke through, and a hard clamp there is a
        // far better outcome than whatever the encoder makes of it.
        if (g_sendGain != 1.0f) {
            for (int i = 0; i < BFR_OPUS_FRAME; i++) {
                float v = pcm[i] * g_sendGain;
                if (v >  1.0f) v =  1.0f;
                if (v < -1.0f) v = -1.0f;
                pcm[i] = v;
            }
        }

        const int n = opus_encode_float(g_encoder, pcm, BFR_OPUS_FRAME,
                                        g_pending[g_pendingCount], BFR_OPUS_MAX_FRAME);
        g_framesEncoded++;
        if (n <= 0) continue;             // encoder swallowed it; skip the frame

        g_pendingSize[g_pendingCount] = n;
        g_pendingCount++;

        if (g_pendingCount >= BFR_FRAMES_PER_PKT) {
            unsigned char buf[BFR_MAX_PACKET];
            bfr_audio_head* a = (bfr_audio_head*)buf;
            memset(a, 0, sizeof(*a));

            a->hdr.magic   = BFR_MAGIC;
            a->hdr.version = BFR_VERSION;
            a->hdr.type    = BFR_MSG_AUDIO;
            a->seq         = g_seq++;
            a->frames      = (bfr_u8)g_pendingCount;
            if (emitterPos) { a->x = emitterPos[0]; a->y = emitterPos[1]; a->z = emitterPos[2]; }

            int off = sizeof(bfr_audio_head);
            for (int i = 0; i < g_pendingCount; i++) {
                a->size[i] = (bfr_u16)g_pendingSize[i];
                memcpy(buf + off, g_pending[i], g_pendingSize[i]);
                off += g_pendingSize[i];
            }
            a->hdr.length = (bfr_u16)off;

            emit(buf, off);
            g_sentBytes += (ma_uint64)off;
            g_sentPackets++;
            g_pendingCount = 0;
        }
    }
}

// ---------------------------------------------------------------- receiving

// A second of headroom. Preroll is only ~250 ms, but the sender pumps up to 12
// frames (240 ms) in one go after a frame hitch, and the reader may not have
// been serviced in between -- half a second would overflow on exactly the burst
// it exists to absorb.
#define STREAM_RING_FRAMES (BFR_OPUS_RATE)

struct StreamVoice {
    ma_data_source_base base;      // MUST be first -- miniaudio casts to it
    ma_pcm_rb    rb;
    OpusDecoder* dec;
    bool  inUse;
    bool  rbReady;
    bool  primed;                  // enough buffered to begin
    unsigned clientId;
    bfr_u32  nextSeq;
    bool     haveSeq;
    int      prerollMs;            // music can afford a quarter second; speech cannot
    ma_uint64 underruns;

    // What actually arrived, as opposed to what was configured. Measured over
    // the life of the stream rather than a window: a running average is what
    // you want when the question is "is this holding up", and a window would
    // just make it jitter.
    ma_uint64 bytesIn;
    ma_uint64 packetsIn;
    ma_uint64 framesDecoded;
    ma_uint64 framesConcealed;
    DWORD     firstPacketTick;
};

static StreamVoice g_sv[AUDIO_MAX_VOICES];

// Never blocks and never reports failure: an empty ring means silence, not a
// stall. Starving the audio thread would glitch every other voice too.
static ma_result StreamReadBody(ma_data_source* pDS, void* out,
                               ma_uint64 frameCount, ma_uint64* pRead);

// Runs on miniaudio's device thread, which is the one thread we do not own and
// cannot wrap from outside -- so it is wrapped here.
//
// A stream voice whose ring was released while its ma_sound was still live
// faults in exactly this callback, and on that thread there is no handler
// anywhere above us: the process vanishes without a line in the log. Returning
// silence instead leaves a hole in the audio and a message saying why.
static ma_result StreamRead(ma_data_source* pDS, void* out, ma_uint64 frameCount,
                            ma_uint64* pRead)
{
    __try {
        return StreamReadBody(pDS, out, frameCount, pRead);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        static LONG s_told = 0;
        if (InterlockedIncrement(&s_told) <= 3)
            Log("EXCEPTION 0x%08X in the audio thread reading a stream voice -- "
                "silenced it rather than dying", GetExceptionCode());
        if (out && frameCount) memset(out, 0, (size_t)frameCount * sizeof(float));
        if (pRead) *pRead = frameCount;
        return MA_SUCCESS;
    }
}

static ma_result StreamReadBody(ma_data_source* pDS, void* out,
                                ma_uint64 frameCount, ma_uint64* pRead)
{
    StreamVoice* v = (StreamVoice*)pDS;
    float* dst = (float*)out;
    ma_uint64 done = 0;

    while (done < frameCount) {
        ma_uint32 want = (ma_uint32)(frameCount - done);
        void* src = NULL;
        if (ma_pcm_rb_acquire_read(&v->rb, &want, &src) != MA_SUCCESS || want == 0)
            break;
        memcpy(dst + done, src, (size_t)want * sizeof(float));
        ma_pcm_rb_commit_read(&v->rb, want);
        done += want;
    }

    if (done < frameCount) {
        ma_silence_pcm_frames(dst + done, frameCount - done, ma_format_f32, 1);
        v->underruns++;
    }

    *pRead = frameCount;          // always "full", padded with silence
    return MA_SUCCESS;
}

static ma_result StreamSeek(ma_data_source*, ma_uint64) { return MA_NOT_IMPLEMENTED; }

static ma_result StreamFormat(ma_data_source*, ma_format* f, ma_uint32* ch,
                              ma_uint32* rate, ma_channel*, size_t)
{
    if (f)    *f    = ma_format_f32;
    if (ch)   *ch   = 1;
    if (rate) *rate = BFR_OPUS_RATE;
    return MA_SUCCESS;
}

// A live stream has no cursor and no length, and saying so is what stops
// ma_sound_at_end() ever reporting true on one.
static ma_result StreamCursor(ma_data_source*, ma_uint64*) { return MA_NOT_IMPLEMENTED; }
static ma_result StreamLength(ma_data_source*, ma_uint64*) { return MA_NOT_IMPLEMENTED; }

static ma_data_source_vtable g_streamVTable = {
    StreamRead, StreamSeek, StreamFormat, StreamCursor, StreamLength, NULL, 0
};

void Stream_RecvRelease(int voice)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return;
    StreamVoice* v = &g_sv[voice];
    if (!v->inUse) return;

    if (v->dec) { opus_decoder_destroy(v->dec); v->dec = NULL; }
    if (v->rbReady) { ma_pcm_rb_uninit(&v->rb); v->rbReady = false; }
    ma_data_source_uninit(&v->base);
    memset(v, 0, sizeof(*v));
}

bool Stream_RecvBegin(int voice, unsigned clientId)
{
    return Stream_RecvBeginEx(voice, clientId, g_cfg.streamPrerollMs);
}

bool Stream_RecvBeginEx(int voice, unsigned clientId, int prerollMs)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return false;
    Stream_RecvRelease(voice);

    StreamVoice* v = &g_sv[voice];
    memset(v, 0, sizeof(*v));

    ma_data_source_config cfg = ma_data_source_config_init();
    cfg.vtable = &g_streamVTable;
    if (ma_data_source_init(&cfg, &v->base) != MA_SUCCESS) return false;

    if (ma_pcm_rb_init(ma_format_f32, 1, STREAM_RING_FRAMES, NULL, NULL, &v->rb)
        != MA_SUCCESS) {
        ma_data_source_uninit(&v->base);
        return false;
    }
    v->rbReady = true;

    int err = 0;
    v->dec = opus_decoder_create(BFR_OPUS_RATE, 1, &err);
    if (err != OPUS_OK || !v->dec) {
        Log("stream: opus_decoder_create failed: %s", opus_strerror(err));
        Stream_RecvRelease(voice);
        return false;
    }

    v->inUse     = true;
    v->clientId  = clientId;
    v->prerollMs = prerollMs > 0 ? prerollMs : 60;
    return true;
}

// Writes decoded PCM into the ring, dropping the oldest if the listener has
// somehow got ahead. Silently discarding is right here: a full ring means we
// are already half a second behind, and catching up beats stalling.
static void RingWrite(StreamVoice* v, const float* pcm, int frames)
{
    int written = 0;
    while (written < frames) {
        ma_uint32 want = (ma_uint32)(frames - written);
        void* dst = NULL;
        if (ma_pcm_rb_acquire_write(&v->rb, &want, &dst) != MA_SUCCESS || want == 0)
            break;
        memcpy(dst, pcm + written, (size_t)want * sizeof(float));
        ma_pcm_rb_commit_write(&v->rb, want);
        written += want;
    }
}

// One decoded frame's worth, or concealment when `data` is NULL.
static void DecodeInto(StreamVoice* v, const unsigned char* data, int len)
{
    float pcm[BFR_OPUS_FRAME];
    const int got = opus_decode_float(v->dec, data, len, pcm, BFR_OPUS_FRAME, 0);
    if (got > 0) {
        RingWrite(v, pcm, got);
        if (data) v->framesDecoded++; else v->framesConcealed++;
    }
}

// `headBytes` is where the Opus frames start: audio and voice packets share
// this path but carry different headers, and the frame table lives at a
// different offset in each.
void Stream_RecvPacketEx(int voice, const void* pkt, int len,
                         int headBytes, const bfr_u16* sizes, int frames, bfr_u32 seq)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return;
    StreamVoice* v = &g_sv[voice];
    if (!v->inUse) return;
    (void)len;

    v->bytesIn += (ma_uint64)len;
    v->packetsIn++;
    if (!v->firstPacketTick) v->firstPacketTick = GetTickCount();

    if (!v->haveSeq) {
        v->nextSeq = seq;
        v->haveSeq = true;
    } else if ((int)(seq - v->nextSeq) < 0) {
        return;                                  // late or duplicate
    } else {
        bfr_u32 gap = seq - v->nextSeq;
        if (gap > 8) gap = 0;
        for (bfr_u32 g = 0; g < gap; g++)
            for (int f = 0; f < BFR_FRAMES_PER_PKT; f++)
                DecodeInto(v, NULL, 0);
    }

    int off = headBytes;
    for (int i = 0; i < frames; i++) {
        DecodeInto(v, (const unsigned char*)pkt + off, sizes[i]);
        off += sizes[i];
    }
    v->nextSeq = seq + 1;
}

void Stream_RecvPacket(int voice, const void* pkt, int len)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return;
    StreamVoice* v = &g_sv[voice];
    if (!v->inUse) return;

    // bfr_valid() has already bounded frames and every size[]; this walk cannot
    // run past the buffer.
    const bfr_audio_head* a = (const bfr_audio_head*)pkt;

    v->bytesIn += (ma_uint64)len;
    v->packetsIn++;
    if (!v->firstPacketTick) v->firstPacketTick = GetTickCount();

    if (!v->haveSeq) {
        v->nextSeq = a->seq;
        v->haveSeq = true;
    } else if ((int)(a->seq - v->nextSeq) < 0) {   // wraps correctly on unsigned
        return;                                  // late or duplicate
    } else {
        // Conceal what never arrived. Bounded, because a huge gap means we lost
        // the stream rather than a packet, and inventing seconds of audio to
        // cover that would just delay the truth.
        bfr_u32 gap = a->seq - v->nextSeq;
        if (gap > 8) gap = 0;
        for (bfr_u32 g = 0; g < gap; g++)
            for (int f = 0; f < BFR_FRAMES_PER_PKT; f++)
                DecodeInto(v, NULL, 0);
    }

    int off = sizeof(bfr_audio_head);
    for (int i = 0; i < a->frames; i++) {
        DecodeInto(v, (const unsigned char*)pkt + off, a->size[i]);
        off += a->size[i];
    }
    v->nextSeq = a->seq + 1;
}

// Buffered enough to start without stuttering on the first note.
bool Stream_RecvReady(int voice)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return false;
    StreamVoice* v = &g_sv[voice];
    if (!v->inUse) return false;
    if (v->primed) return true;

    const ma_uint32 have = ma_pcm_rb_available_read(&v->rb);
    const ma_uint32 need = (ma_uint32)(BFR_OPUS_RATE * v->prerollMs / 1000);
    if (have >= need) v->primed = true;
    return v->primed;
}

void* Stream_RecvDataSource(int voice)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES) return NULL;
    return g_sv[voice].inUse ? &g_sv[voice].base : NULL;
}

int Stream_RecvBufferedMs(int voice)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES || !g_sv[voice].inUse) return 0;
    return (int)(ma_pcm_rb_available_read(&g_sv[voice].rb) * 1000 / BFR_OPUS_RATE);
}

// What is actually arriving. kbps is measured off the wire, not read back from
// the config, so it reflects real loss and real network behaviour.
bool Stream_RecvStats(int voice, StreamStats* out)
{
    if (voice < 0 || voice >= AUDIO_MAX_VOICES || !out) return false;
    StreamVoice* v = &g_sv[voice];
    if (!v->inUse || !v->firstPacketTick) return false;

    memset(out, 0, sizeof(*out));

    const DWORD elapsed = GetTickCount() - v->firstPacketTick;
    if (elapsed > 250)
        out->kbps = (float)(v->bytesIn * 8.0 / (elapsed / 1000.0) / 1000.0);

    const ma_uint64 total = v->framesDecoded + v->framesConcealed;
    if (total > 0)
        out->concealedPct = (float)(v->framesConcealed * 100.0 / total);

    out->packets    = (unsigned)v->packetsIn;
    out->bufferedMs = Stream_RecvBufferedMs(voice);
    out->underruns  = (unsigned)v->underruns;
    return true;
}

// ---------------------------------------------------------------- self-test

// Encodes a tone, hands the packets straight to the receive path, and checks
// audio comes out the far end -- the whole wire round trip minus the socket.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestStreamLoopback(
    int packets, int dropEvery, int* outBufferedMs, int* outBytes)
{
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(BFR_OPUS_RATE, 1, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !enc) return -1;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));

    if (!Stream_RecvBegin(1, 0x7E570001u)) { opus_encoder_destroy(enc); return -2; }

    double phase = 0.0;
    int totalBytes = 0, sent = 0;

    for (int p = 0; p < packets; p++) {
        unsigned char buf[BFR_MAX_PACKET];
        bfr_audio_head* a = (bfr_audio_head*)buf;
        memset(a, 0, sizeof(*a));
        a->hdr.magic = BFR_MAGIC; a->hdr.version = BFR_VERSION;
        a->hdr.type = BFR_MSG_AUDIO;
        a->seq = (bfr_u32)p;
        a->frames = BFR_FRAMES_PER_PKT;

        int off = sizeof(bfr_audio_head);
        for (int f = 0; f < BFR_FRAMES_PER_PKT; f++) {
            float pcm[BFR_OPUS_FRAME];
            for (int i = 0; i < BFR_OPUS_FRAME; i++) {
                pcm[i] = 0.4f * (float)sin(phase);
                phase += 2.0 * 3.14159265358979 * 440.0 / BFR_OPUS_RATE;
            }
            const int n = opus_encode_float(enc, pcm, BFR_OPUS_FRAME,
                                            buf + off, BFR_OPUS_MAX_FRAME);
            if (n <= 0) { opus_encoder_destroy(enc); Stream_RecvRelease(1); return -3; }
            a->size[f] = (bfr_u16)n;
            off += n;
            totalBytes += n;
        }
        a->hdr.length = (bfr_u16)off;

        if (!bfr_valid(buf, off, BFR_MSG_AUDIO)) {
            opus_encoder_destroy(enc); Stream_RecvRelease(1); return -4;
        }
        // Deliberately lose some, so concealment is exercised rather than assumed.
        if (dropEvery > 0 && (p % dropEvery) == (dropEvery - 1)) continue;

        Stream_RecvPacket(1, buf, off);
        sent++;
    }

    const int bufferedMs = Stream_RecvBufferedMs(1);
    if (outBufferedMs) *outBufferedMs = bufferedMs;
    if (outBytes)      *outBytes = totalBytes;

    // Pull it back out through the real data source callback.
    float out[BFR_OPUS_FRAME];
    ma_uint64 read = 0;
    ma_data_source* ds = (ma_data_source*)Stream_RecvDataSource(1);
    double energy = 0.0;
    for (int i = 0; i < 10; i++) {
        StreamRead(ds, out, BFR_OPUS_FRAME, &read);
        for (int j = 0; j < BFR_OPUS_FRAME; j++) energy += out[j] * out[j];
    }

    opus_encoder_destroy(enc);
    Stream_RecvRelease(1);

    if (energy < 1.0) return -5;          // nothing came out
    return sent;
}
