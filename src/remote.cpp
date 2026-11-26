// Other people's radios, turned into sound.
//
// Everything hard was already decided by the wire format: a STATE message
// carries a content hash and a world position, so this file never has to find
// the sender's vehicle in our own game memory and never opens a file because a
// stranger named one. It resolves the hash against OUR library, and if that
// fails the song is simply not heard -- the UI still shows who is playing what,
// which is the honest outcome and a nudge to share the folder.
//
// Voice 0 is the local radio; 1..AUDIO_MAX_VOICES-1 are handed out here.

#include "common.h"
#include <stdio.h>
#include <string.h>

RemoteRadio* Net_RemoteMutable(int index);

static bool g_voiceBusy[AUDIO_MAX_VOICES] = {false};

static int AcquireVoice()
{
    // 1..8 only. common.h says it plainly -- "1..8 are other people's radios,
    // 9..16 are people talking. Speech gets its own pool so a busy channel can
    // never starve the music, or the other way round" -- and this loop went
    // straight through the partition it was documenting.
    //
    // With nine or more remote radios a music voice landed on a slot voice.cpp
    // also hands to a speaker. Whichever released first freed the ring buffer
    // out from under the other's live ma_sound, and the fault lands on
    // miniaudio's device thread, which has no handler anywhere: the process
    // dies with nothing in the log at all.
    for (int v = 1; v < AUDIO_MUSIC_VOICES; v++) {
        if (!g_voiceBusy[v]) { g_voiceBusy[v] = true; return v; }
    }
    return -1;   // more radios in earshot than we mix; the rest stay silent
}

static void ReleaseVoice(int v)
{
    if (v > 0 && v < AUDIO_MAX_VOICES) g_voiceBusy[v] = false;
}

// net.cpp times remotes out and tears them down itself, but the busy table
// lives here -- so without this the slot stayed marked forever and every
// timeout permanently cost one of the eight music voices until the round ended.
void Remote_FreeVoiceSlot(int voice) { ReleaseVoice(voice); }

// Is the voice we have attached playing something other than what they now say
// they are playing?
//
// Pulled out as its own function purely so the regression test can call THIS,
// rather than a copy of the condition. The vehicle-exit thrash survived a
// passing test for exactly that reason: the test had its own duplicate of the
// state machine, so it went green while the live path stayed broken.
static inline bool NeedsReselect(int voice, unsigned __int64 hash,
                                 unsigned __int64 voiceHash)
{
    return voice >= 0 && hash != voiceHash;
}

// Puts a remote radio back to "heard of, not playing" and gives its voice back.
// A streaming voice also owns a decoder and a ring buffer, so those go too.
static void Detach(RemoteRadio* r)
{
    if (r->voice > 0) {
        Audio_Stop(r->voice, g_cfg.fadeMs);
        Audio_Release(r->voice);
        if (r->streaming) Stream_RecvRelease(r->voice);
        ReleaseVoice(r->voice);
    }
    r->voice     = -1;
    r->resolved  = false;
    r->streaming = false;
    r->voiceHash = 0;
}

void Remote_Reset()
{
    // Music voices only, matching AcquireVoice. Walking the speech range here
    // would be reaching into slots voice.cpp owns.
    for (int v = 1; v < AUDIO_MUSIC_VOICES; v++) {
        if (g_voiceBusy[v]) {
            Audio_Stop(v, 0);
            Audio_Release(v);
            Stream_RecvRelease(v);      // harmless if this voice was a file
        }
        g_voiceBusy[v] = false;
    }
}

// Every few seconds, write down what is actually crossing the wire in each
// direction. Configured bitrate is a promise; this is the receipt.
static void LogStreamStats()
{
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (g_cfg.streamStatsSeconds <= 0) return;
    if (last && (now - last) < (DWORD)(g_cfg.streamStatsSeconds * 1000)) return;
    last = now;

    StreamStats s;
    if (Stream_SendStats(&s) && s.kbps > 0.0f)
        Log("stream out: %.1f kbps measured (encoding at %d, ceiling %d), %u packets",
            s.kbps, Stream_CurrentBitrate() / 1000,
            g_cfg.streamBitrate / 1000, s.packets);

    const int n = Net_RemoteCount();
    for (int i = 0; i < n; i++) {
        const RemoteRadio* r = Net_RemoteAt(i);
        if (!r || !r->streaming || r->voice < 0) continue;
        if (!Stream_RecvStats(r->voice, &s)) continue;
        Log("stream in [%s]: %.1f kbps, %.1f%% concealed, %d ms buffered, "
            "%u underruns, %u packets",
            r->name, s.kbps, s.concealedPct, s.bufferedMs, s.underruns, s.packets);
    }
}

// Tell each sender how their stream is arriving here. They cannot see their own
// loss, so this is the only thing adaptive bitrate has to work from.
static void SendReports()
{
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (last && (now - last) < 3000) return;
    last = now;

    const int n = Net_RemoteCount();
    for (int i = 0; i < n; i++) {
        const RemoteRadio* r = Net_RemoteAt(i);
        if (!r || !r->streaming || r->voice < 0) continue;

        StreamStats s;
        if (!Stream_RecvStats(r->voice, &s)) continue;
        Net_SendReport(r->clientId, s.concealedPct, s.bufferedMs, s.kbps);
    }
}

void Remote_Tick()
{
    if (!Audio_IsUp() || !Net_IsUp()) return;

    LogStreamStats();
    SendReports();
    Stream_AdaptBitrate();

    const int n = Net_RemoteCount();
    for (int i = 0; i < n; i++) {
        RemoteRadio* r = Net_RemoteMutable(i);
        if (!r) continue;

        // A mute has to tear down whatever is already playing, not just stop
        // new tracks -- otherwise muting someone mid-song does nothing until
        // it ends, which is not what anyone means by mute.
        const bool wants = r->playing && !Mute_Is(r->name);

        if (!wants) {
            Detach(r);
            continue;
        }

        // They switched track while we were already playing them.
        //
        // Everything below decides what to play only when no voice is attached,
        // which is right once and wrong forever after: STATE overwrites r->hash
        // in place, so a switch updated the title on screen -- and nothing else.
        // The old file kept playing, and Audio_Resync then dragged it towards
        // the NEW track's timestamp, so it seeked around inside the wrong song.
        // It only ever recovered when the old track hit its own end.
        //
        // Dropping the voice here lets the selection block below re-run in this
        // same tick, so the switch costs a fade rather than a gap. It also
        // re-decides local-vs-stream, which a switch can genuinely flip: the
        // new song may be one we hold even though the last one was not.
        if (NeedsReselect(r->voice, r->hash, r->voiceHash)) {
            Log("net: %s switched to \"%s\"", r->name, r->title);
            Detach(r);
        }

        // Two ways to hear someone. Matching the hash against our own library
        // is always preferred: it costs no bandwidth, stays in perfect sync,
        // and plays the file at full quality. Streaming is the fallback that
        // makes it work anyway when we simply do not have the song.
        if (r->voice < 0) {
            // The library first, then anything already pulled down this round.
            // A cached track plays exactly like one of your own.
            char path[MAX_PATH];
            const bool haveIt = !g_cfg.streamSendAlways
                             && r->hash != 0
                             && Radio_ResolveHash(r->hash, path, sizeof(path));

            if (haveIt) {
                const int v = AcquireVoice();
                if (v < 0) continue;

                // Their track, our measurement. The gain is keyed on the
                // content hash, so a song someone else is playing gets the
                // same correction it gets when we play it ourselves -- which
                // is the point of hashing the content rather than the file.
                //
                // Set before playing, so volume and gain land in one write.
                Audio_SetGain(v, Loudness_GainFor(r->hash));

                // Join mid-song where the sender actually is.
                if (!Audio_Play(v, path, g_cfg.netVolume, g_cfg.fadeMs, r->positionSec)) {
                    ReleaseVoice(v);
                    continue;
                }
                r->voice = v;
                r->resolved = true;
                r->voiceHash = r->hash;
                Log("net: %s is playing \"%s\" -- matched locally, voice %d",
                    r->name, r->title, v);

            } else if (g_cfg.streamEnabled && r->audioArriving) {
                const int v = AcquireVoice();
                if (v < 0) continue;
                if (!Stream_RecvBegin(v, r->clientId)) {
                    ReleaseVoice(v);
                    continue;
                }
                r->voice     = v;
                r->streaming = true;
                r->resolved  = false;
                r->voiceHash = r->hash;
                Log("net: %s is playing \"%s\" -- not held locally, streaming on voice %d",
                    r->name, r->title, v);
            } else {
                continue;      // listed in the UI, but nothing to play
            }
        }

        if (r->voice < 0) continue;

        // A stream does not start the instant it is opened: the ring has to
        // fill first, or the first second would stutter its way in.
        if (r->streaming && !Audio_IsLoaded(r->voice)) {
            if (!Stream_RecvReady(r->voice)) continue;
            void* ds = Stream_RecvDataSource(r->voice);
            if (!ds || !Audio_PlayDataSource(r->voice, ds, g_cfg.netVolume, g_cfg.fadeMs)) {
                Detach(r);
                continue;
            }
            Log("net: %s stream started, %d ms buffered",
                r->name, Stream_RecvBufferedMs(r->voice));
        }

        // Their vehicle moved; so does the sound. No entity lookup needed --
        // the position came with the packet, whether that was STATE or audio.
        const float pos[3] = { r->x,  r->y,  r->z  };
        const float vel[3] = { r->vx, r->vy, r->vz };
        Audio_SetEmitter(r->voice, pos, vel);

        // Re-applied every tick so a level change in the players screen is
        // heard immediately rather than at the next track.
        Audio_SetVolume(r->voice, g_cfg.netVolume * Mute_Level(r->name));

        if (r->streaming) {
            // Nothing to resync: the stream IS their clock. If they stop
            // sending, let it go rather than playing a ring full of silence.
            if (r->lastAudio && (GetTickCount() - r->lastAudio) > 3000) {
                Log("net: %s stream went quiet", r->name);
                Detach(r);
            }
            continue;
        }

        // Follow their clock, but gently: seeking on every update would stutter
        // constantly, so small drift is pulled out with a touch of pitch.
        Audio_Resync(r->voice, r->positionSec, g_cfg.netResyncTolerance);

        // A track that ran out locally before the next STATE arrived.
        if (Audio_AtEnd(r->voice)) Detach(r);
    }
}

// ---------------------------------------------------------------- self-test

extern "C" __declspec(dllexport) int BF42Radio_SelfTestVoiceAlloc()
{
    Remote_Reset();

    // Every remote voice can be handed out exactly once, and 0 is never given
    // away because that is the local radio.
    int taken[AUDIO_MAX_VOICES];
    int n = 0;
    for (int i = 0; i < AUDIO_MAX_VOICES + 2; i++) {
        const int v = AcquireVoice();
        if (v < 0) break;
        if (v == AUDIO_LOCAL_VOICE) return -1;
        for (int j = 0; j < n; j++) if (taken[j] == v) return -2;
        taken[n++] = v;
    }
    // Music voices only. This used to demand AUDIO_MAX_VOICES - 1 == 16,
    // which is the whole speech pool as well -- so the test did not merely
    // miss the overlap, it required it.
    if (n != AUDIO_MUSIC_VOICES - 1) return -3;

    ReleaseVoice(taken[0]);
    const int again = AcquireVoice();
    if (again != taken[0]) return -4;

    // net.cpp's timeout path frees the slot through the exported wrapper. If
    // that ever stops working the table fills up and everyone goes silent, but
    // only after enough people have timed out to be hard to reproduce.
    Remote_FreeVoiceSlot(taken[1]);
    if (AcquireVoice() != taken[1]) return -5;

    Remote_Reset();
    return n;
}

// The track-switch re-selection predicate, exercised directly.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestTrackSwitch()
{
    // Nothing attached: the selection block below it does the work, and firing
    // here as well would detach a voice that was never acquired.
    if (NeedsReselect(-1, 0x1111, 0)) return -1;

    // Attached and unchanged. This is the every-tick case, so a false positive
    // here would restart the song several times a second.
    if (NeedsReselect(3, 0x1111, 0x1111)) return -2;

    // The bug: they switched, we are still holding the old file.
    if (!NeedsReselect(3, 0x2222, 0x1111)) return -3;

    // Attached while streaming something we could not identify (hash 0), and
    // they have now switched to a track we may well hold locally.
    if (!NeedsReselect(3, 0x2222, 0)) return -4;

    // ...and the reverse: a known track giving way to an unidentified one.
    if (!NeedsReselect(3, 0, 0x1111)) return -5;

    // Hash collisions aside, the top and bottom halves both have to matter --
    // a 32-bit compare would miss this pair entirely.
    if (!NeedsReselect(3, 0x00000000FFFFFFFFull, 0xFFFFFFFF00000000ull)) return -6;
    if (!NeedsReselect(3, 0x1111111100000000ull, 0x2222222200000000ull)) return -7;

    return 0;
}
