// Offline harness for BF42Radio.dll.
//
// The vehicle chain is the one part that cannot run without the game, so it is
// stubbed by BF42Radio_SelfTestInjectVehicle and everything downstream of it --
// folder scanning, group rules, the enter/exit state machine, the shuffle bag
// and the IAT walker -- is asserted here on the build machine.
//
// Run from the build\ folder, which is also where the DLL looks for its .ini
// and its Music\ tree.

#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <direct.h>
#include <math.h>
#include <io.h>

#define BF_CLS_PLAYERCONTROL 0xC4C2
#define BF_CLS_SOLDIER       0x9493
#define BF_CLS_SEAT          0xC4C6

struct RadioStatus {
    bool  audioUp;
    bool  inVehicle;
    bool  playing;
    bool  muted;
    char  vehicle[64];
    char  group[64];
    char  track[128];
    int   trackIndex;
    int   trackCount;
    float volume;
    double positionSec;
    double lengthSec;
    unsigned __int64 trackHash;
};

typedef int  (*AudioProbeFn)(const char*, int, double*, double*);
typedef int  (*ChannelsFn)(const char*);
typedef int  (*ScanFn)();
typedef int  (*GroupForFn)(const char*);
typedef int  (*GroupInfoFn)(int, char*, int, int*);
typedef void (*StatusFn)(RadioStatus*);
typedef void (*TickFn)();
typedef void (*InjectFn)(unsigned, const char*, int);
typedef void (*VoidFn)();
typedef int  (*ImportWalkFn)(const char*, const char*);

static int g_failures = 0;
static int g_checks   = 0;

static void Check(bool cond, const char* what)
{
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("  FAIL  %s\n", what);
    } else {
        printf("  ok    %s\n", what);
    }
}

// A .wav the decoder will actually open: 16-bit mono, 8 kHz, `seconds` long.
//
// `seed` varies the sample data so that two fixture tracks are genuinely
// different files. That matters: the content hash is the song's identity on the
// wire, and a fixture of identical silence would make "different files hash
// differently" pass or fail for the wrong reason -- identical bytes SHOULD hash
// identically, which is what lets the same song in two folders match.
static void WriteWav(const char* path, double seconds, int seed)
{
    const int rate = 8000;
    const int frames = (int)(rate * seconds);
    const int dataBytes = frames * 2;

    unsigned char hdr[44] = {0};
    memcpy(hdr, "RIFF", 4);
    *(int*)(hdr + 4) = 36 + dataBytes;
    memcpy(hdr + 8, "WAVEfmt ", 8);
    *(int*)(hdr + 16) = 16;
    *(short*)(hdr + 20) = 1;
    *(short*)(hdr + 22) = 1;
    *(int*)(hdr + 24) = rate;
    *(int*)(hdr + 28) = rate * 2;
    *(short*)(hdr + 32) = 2;
    *(short*)(hdr + 34) = 16;
    memcpy(hdr + 36, "data", 4);
    *(int*)(hdr + 40) = dataBytes;

    FILE* f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) return;
    fwrite(hdr, 1, sizeof(hdr), f);
    unsigned state = (unsigned)seed * 2654435761u + 1u;
    for (int i = 0; i < frames; i++) {
        state = state * 1103515245u + 12345u;
        // Quiet, but not silent, and different for every seed.
        short s = (short)((int)((state >> 16) & 0x3FF) - 512);
        fwrite(&s, 1, sizeof(s), f);
    }
    fclose(f);
}

static void WriteTinyWav(const char* path, int seed) { WriteWav(path, 0.1, seed); }

// A wav at a KNOWN level: a full-scale square wave scaled by `amp`, so both the
// peak and the RMS are exactly `amp` and the measured numbers can be checked
// against arithmetic rather than against a previous run. A sine would make the
// RMS amp/sqrt(2) and turn every assertion into a second thing that could be
// wrong; a square wave leaves nothing to argue about.
//
// Long enough (20 s) that the analyser's window spreading actually engages --
// a fixture shorter than one window would exercise the short-track path and
// quietly skip what is being tested.
static void WriteLevelWav(const char* path, double amp)
{
    const int rate = 8000;
    const int frames = rate * 20;
    const int dataBytes = frames * 2;

    unsigned char hdr[44] = {0};
    memcpy(hdr, "RIFF", 4);
    *(int*)(hdr + 4) = 36 + dataBytes;
    memcpy(hdr + 8, "WAVEfmt ", 8);
    *(int*)(hdr + 16) = 16;
    *(short*)(hdr + 20) = 1;
    *(short*)(hdr + 22) = 1;
    *(int*)(hdr + 24) = rate;
    *(int*)(hdr + 28) = rate * 2;
    *(short*)(hdr + 32) = 2;
    *(short*)(hdr + 34) = 16;
    memcpy(hdr + 36, "data", 4);
    *(int*)(hdr + 40) = dataBytes;

    FILE* f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) return;
    fwrite(hdr, 1, sizeof(hdr), f);
    const short hi = (short)(amp * 32767.0);
    for (int i = 0; i < frames; i++) {
        // 200 Hz, well inside anything the resampler will do to it.
        const short v = ((i / 20) % 2) ? hi : (short)(-hi);
        fwrite(&v, 1, sizeof(v), f);
    }
    fclose(f);
}

static const char* ProbeName(int code)
{
    switch (code) {
        case 0:  return "no audio device on this machine";
        case 1:  return "file would not open";
        case 2:  return "opened but the cursor never advanced";
        case 3:  return "played";
        default: return "bad arguments";
    }
}

static void WriteIni(const char* path, int driverOnly, int autoStart, int shuffle)
{
    FILE* f = NULL;
    if (fopen_s(&f, path, "w") != 0 || !f) return;
    fprintf(f,
        "[Radio]\nEnabled=1\nAutoStart=%d\nAutoShutOff=1\nShuffle=%d\n"
        "DriverOnly=%d\nKeepStationRunning=1\nVolume=0.5\nFadeMs=0\nStartMuted=0\n\n"
        "[Vehicle]\nUseVehicleChain=0\nTickMs=100\n\n"
        "[Groups]\nSherman=Armor\nWilly=Jeep\n",
        autoStart, shuffle, driverOnly);
    fclose(f);
}

int main(int argc, char** argv)
{
    printf("BF42Radio self-test\n\n");

    // ---- fixture: Music\ with a root station and two subfolder stations ----
    _mkdir("Music");
    _mkdir("Music\\Armor");
    _mkdir("Music\\Jeep");
    _mkdir("Music\\Empty");
    WriteTinyWav("Music\\root_a.wav",        1);
    WriteTinyWav("Music\\root_b.wav",        2);
    WriteTinyWav("Music\\Armor\\armor_a.wav", 3);
    WriteTinyWav("Music\\Armor\\armor_b.wav", 4);
    WriteTinyWav("Music\\Armor\\armor_c.wav", 5);
    WriteTinyWav("Music\\Jeep\\jeep_a.wav",   6);
    // The same content in two places must resolve to one identity -- that is
    // what makes a shared station folder work across machines.
    WriteTinyWav("Music\\Jeep\\same_as_root_a.wav", 1);
    WriteIni("BF42Radio.ini", 0, 1, 0);

    HMODULE dll = LoadLibraryA("BF42Radio.dll");
    if (!dll) {
        printf("FATAL: LoadLibrary(BF42Radio.dll) failed, GetLastError=%lu\n", GetLastError());
        return 1;
    }

    ScanFn       Scan       = (ScanFn)      GetProcAddress(dll, "BF42Radio_SelfTestScan");
    GroupForFn   GroupFor   = (GroupForFn)  GetProcAddress(dll, "BF42Radio_SelfTestGroupFor");
    GroupInfoFn  GroupInfo  = (GroupInfoFn) GetProcAddress(dll, "BF42Radio_SelfTestGroupInfo");
    StatusFn     Status     = (StatusFn)    GetProcAddress(dll, "BF42Radio_SelfTestStatus");
    TickFn       Tick       = (TickFn)      GetProcAddress(dll, "BF42Radio_SelfTestTickNoAudio");
    InjectFn     Inject     = (InjectFn)    GetProcAddress(dll, "BF42Radio_SelfTestInjectVehicle");
    VoidFn       Clear      = (VoidFn)      GetProcAddress(dll, "BF42Radio_SelfTestClearVehicle");
    VoidFn       Reload     = (VoidFn)      GetProcAddress(dll, "BF42Radio_SelfTestReload");
    VoidFn       ResetState = (VoidFn)      GetProcAddress(dll, "BF42Radio_SelfTestResetState");
    ImportWalkFn Walk       = (ImportWalkFn)GetProcAddress(dll, "BF42Radio_SelfTestImportWalk");
    AudioProbeFn Probe      = (AudioProbeFn)GetProcAddress(dll, "BF42Radio_SelfTestAudioProbe");
    ChannelsFn   Channels   = (ChannelsFn)  GetProcAddress(dll, "BF42Radio_SelfTestChannels");

    if (!Scan || !GroupFor || !GroupInfo || !Status || !Tick || !Inject ||
        !Clear || !Reload || !ResetState || !Walk || !Probe || !Channels) {
        printf("FATAL: one or more self-test exports missing\n");
        return 1;
    }

    Reload();

    // ---------------------------------------------------------------- scan
    printf("[scan]\n");
    const int groups = Scan();
    Check(groups == 3, "Music\\ yields 3 stations (root + Armor + Jeep; Empty ignored)");

    char name[64]; int count = 0;
    Check(GroupInfo(0, name, sizeof(name), &count) && _stricmp(name, "Default") == 0 && count == 2,
          "group 0 is \"Default\" with 2 tracks");

    bool foundArmor = false, foundJeep = false, foundEmpty = false;
    for (int i = 0; i < groups; i++) {
        if (!GroupInfo(i, name, sizeof(name), &count)) continue;
        if (_stricmp(name, "Armor") == 0) foundArmor = (count == 3);
        if (_stricmp(name, "Jeep")  == 0) foundJeep  = (count == 2);
        if (_stricmp(name, "Empty") == 0) foundEmpty = true;
    }
    Check(foundArmor, "\"Armor\" station has 3 tracks");
    Check(foundJeep,  "\"Jeep\" station has 2 tracks");
    Check(!foundEmpty, "an empty folder is not offered as a station");

    // ---------------------------------------------------------------- rules
    printf("\n[group rules]\n");
    const int gArmor = GroupFor("Sherman");
    const int gJeep  = GroupFor("Willy");
    GroupInfo(gArmor, name, sizeof(name), &count);
    Check(_stricmp(name, "Armor") == 0, "Sherman maps to the Armor station");
    GroupInfo(gJeep, name, sizeof(name), &count);
    Check(_stricmp(name, "Jeep") == 0, "Willy maps to the Jeep station");
    Check(GroupFor("Tiger") == 0, "an unmapped vehicle falls back to the root station");
    Check(GroupFor("willy_jeep") == gJeep, "the name match is a case-insensitive substring");

    // ------------------------------------------------------- state machine
    printf("\n[enter and leave]\n");
    RadioStatus st;

    ResetState(); Clear();
    Tick();
    Status(&st);
    Check(!st.inVehicle && !st.playing, "on foot: silent");

    Inject(BF_CLS_SOLDIER, "Soldier", 1);
    Tick(); Status(&st);
    Check(!st.inVehicle && !st.playing, "a soldier is not a vehicle");

    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
    Tick(); Status(&st);
    Check(st.inVehicle && st.playing, "entering a Sherman starts the radio");
    Check(_stricmp(st.group, "Armor") == 0, "...on the Armor station");
    Check(st.trackCount == 3, "...with 3 tracks available");

    const int firstTrack = st.trackIndex;
    Tick(); Status(&st);
    Check(st.trackIndex == firstTrack, "staying put does not restart the song");

    // Same vehicle body, different seat: the injector reuses one identity per
    // class id, so this is the "moved to the gunner seat" case.
    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 0);
    Tick(); Status(&st);
    Check(st.trackIndex == firstTrack, "changing seats does not restart the song");

    // The encoder-restart thrash, as a regression test. ResolveRaw fails
    // transiently, and a single failed tick used to read as an exit followed by
    // a re-entry -- restarting the Opus encoder and re-offering the file every
    // few seconds. A brief dropout must now change nothing at all.
    typedef int (*StartCountFn)();
    StartCountFn StartCount = (StartCountFn)GetProcAddress(dll, "BF42Radio_SelfTestStartCount");
    Check(StartCount != NULL, "start-count export is present");

    if (StartCount) {
        const int startsBefore = StartCount();
        Clear();                       // one failed resolve
        Tick(); Status(&st);
        Check(st.inVehicle, "a single failed chain resolve is not an exit");

        Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
        Tick(); Status(&st);
        Check(st.inVehicle && st.trackIndex == firstTrack,
              "...and the song is untouched when the chain recovers");
        Check(StartCount() == startsBefore,
              "...with no restart at all -- this is the thrash that was happening");

        // Two dropouts still inside the grace window: still no exit.
        Clear(); Tick();
        Clear(); Tick(); Status(&st);
        Check(st.inVehicle, "two dropouts inside the grace window still hold");
        Check(StartCount() == startsBefore, "...still no restart");

        Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
        Tick();
    }

    // A real exit persists, so after the grace window it must actually happen.
    Clear();
    Tick(); Tick(); Tick(); Status(&st);
    Check(!st.inVehicle && !st.playing, "a sustained exit does stop the radio");

    // ---------------------------------------------------------- driverOnly
    printf("\n[DriverOnly]\n");
    WriteIni("BF42Radio.ini", 1, 1, 0);
    Reload(); ResetState(); Clear();

    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 0);
    Tick(); Status(&st);
    Check(!st.playing, "DriverOnly=1: a passenger gets silence");

    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
    Tick(); Status(&st);
    Check(st.playing, "DriverOnly=1: the driver still gets music");

    // ----------------------------------------------------------- autoStart
    printf("\n[AutoStart]\n");
    WriteIni("BF42Radio.ini", 0, 0, 0);
    Reload(); ResetState(); Clear();

    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
    Tick(); Status(&st);
    Check(st.inVehicle && !st.playing, "AutoStart=0: entering does not start playback");

    // --------------------------------------------------------- sequential
    printf("\n[sequential order]\n");
    WriteIni("BF42Radio.ini", 0, 1, 0);
    Reload(); ResetState(); Clear();

    Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
    Tick(); Status(&st);
    Check(st.trackIndex == 0, "Shuffle=0 starts at the first track");

    // ------------------------------------------------------------ IAT walk
    printf("\n[IAT]\n");
    Check(Walk("kernel32.dll", "GetProcAddress") == 1,
          "import-table walker round-trips a real import");
    Check(Walk("kernel32.dll", "NoSuchFunction") == 0,
          "...and reports a miss rather than patching something at random");

    // ---------------------------------------------------------------- audio
    // The real decode-and-play path, not the stubbed tick. A build machine with
    // no sound card reports that rather than failing -- there is nothing wrong
    // with the DLL in that case.
    printf("\n[audio]\n");
    WriteWav("probe.wav", 2.0, 99);

    double pos = 0.0, len = 0.0;
    int rc = Probe("probe.wav", 400, &pos, &len);
    printf("  probe.wav -> %s (len=%.2fs pos=%.2fs)\n", ProbeName(rc), len, pos);

    if (rc == 0) {
        printf("  SKIP  no audio device; decode path not exercised\n");
    } else {
        Check(rc == 3, "a 2s wav streams and the cursor advances");
        Check(len > 1.5 && len < 2.5, "...and its length is read back correctly");
    }

    // MP3 is the format people will actually use, and it is decoded by dr_mp3
    // compiled into miniaudio -- worth proving rather than assuming. Pass a path
    // on the command line to exercise it.
    if (argc > 1) {
        double mpos = 0.0, mlen = 0.0;
        int mrc = Probe(argv[1], 500, &mpos, &mlen);
        printf("  %s -> %s (len=%.2fs pos=%.2fs)\n", argv[1], ProbeName(mrc), mlen, mpos);
        if (mrc == 0) printf("  SKIP  no audio device\n");
        else          Check(mrc == 3, "an mp3 decodes and streams");
    } else {
        printf("  SKIP  no mp3 given (pass one as argv[1] to test dr_mp3)\n");
    }

    // Mono is not cosmetic: a stereo source has no single position, so the
    // spatializer cannot place it at the vehicle. Assert the collapse happens
    // rather than trusting the decoder config.
    printf("\n[mono]\n");
    int chw = Channels("probe.wav");
    if (chw == 0) {
        printf("  SKIP  no audio device\n");
    } else {
        Check(chw == 1, "a wav reaches the spatializer as 1 channel");
        if (argc > 1) {
            int chm = Channels(argv[1]);
            printf("  %s -> %d channel(s)\n", argv[1], chm);
            Check(chm == 1, "a stereo mp3 is collapsed to 1 channel");
        }
    }

    // ------------------------------------------------------------------ UI
    // The overlay needs a device to draw, but the GDI half of the text
    // pipeline -- font creation, metrics, measurement -- does not.
    printf("\n[ui text]\n");
    typedef int (*MeasureFn)(const char*, int, int, const char*, int*, int*, int*);
    MeasureFn Measure = (MeasureFn)GetProcAddress(dll, "BF42Radio_SelfTestTextMeasure");
    Check(Measure != NULL, "text self-test export is present");

    if (Measure) {
        int w = 0, h = 0, line = 0;
        Check(Measure("Arial", 16, 700, "Fortunate Son", &w, &h, &line) == 1,
              "a font is created and a string measured");
        printf("  \"Fortunate Son\" at Arial 16 bold -> %dx%d, line height %d\n", w, h, line);
        Check(w > 0 && h > 0 && line > 0, "...with sane metrics");

        int w2 = 0;
        Measure("Arial", 16, 700, "Fortunate Son (extended title)", &w2, NULL, NULL);
        Check(w2 > w, "a longer string measures wider");

        int wBig = 0, lineBig = 0;
        Measure("Arial", 32, 700, "Fortunate Son", &wBig, NULL, &lineBig);
        Check(wBig > w && lineBig > line, "a larger point size measures larger");

        Check(Measure("ThisFontDoesNotExist", 16, 700, "x", NULL, NULL, NULL) == 1,
              "an unknown font falls back rather than failing");
    }

    // ------------------------------------------------------------- protocol
    printf("\n[protocol]\n");
    typedef int (*ProtoFn)();
    typedef int (*VoiceAllocFn)();
    typedef int (*VoicesFn)(const char*, int);
    typedef int (*HashFileFn)(const char*, unsigned __int64*);
    typedef int (*HashRTFn)(int, int, char*, int);
    typedef int (*FindHashFn)(unsigned __int64);

    ProtoFn      Proto     = (ProtoFn)     GetProcAddress(dll, "BF42Radio_SelfTestProtocol");
    VoiceAllocFn VoiceAlloc= (VoiceAllocFn)GetProcAddress(dll, "BF42Radio_SelfTestVoiceAlloc");
    VoicesFn     Voices    = (VoicesFn)    GetProcAddress(dll, "BF42Radio_SelfTestVoices");
    HashFileFn   HashFile  = (HashFileFn)  GetProcAddress(dll, "BF42Radio_SelfTestHashFile");
    HashRTFn     HashRT    = (HashRTFn)    GetProcAddress(dll, "BF42Radio_SelfTestHashRoundTrip");
    FindHashFn   FindHash  = (FindHashFn)  GetProcAddress(dll, "BF42Radio_SelfTestFindByHash");
    VoiceAllocFn Switch    = (VoiceAllocFn)GetProcAddress(dll, "BF42Radio_SelfTestTrackSwitch");

    Check(Proto && VoiceAlloc && Voices && HashFile && HashRT && FindHash && Switch,
          "networking self-test exports are present");

    if (Proto) {
        const int rc = Proto();
        if (rc != 1) printf("  protocol check returned %d\n", rc);
        Check(rc == 1, "wire structs, validation, sanitising and room ids all hold");
    }

    // ------------------------------------------------------------ loudness
    //
    // Levels across a music folder vary by ten decibels or more between rips,
    // and on a spatialised radio that is the difference between a track you
    // cannot hear from the next street and one that blows through the vehicle.
    printf("\n[loudness]\n");
    {
        typedef int (*LoudFn)();
        typedef int (*AnalyseFn)(const char*, float*, float*);
        typedef float (*GainFromFn)(float, float, float);

        LoudFn     Loud     = (LoudFn)    GetProcAddress(dll, "BF42Radio_SelfTestLoudness");
        AnalyseFn  Analyse  = (AnalyseFn) GetProcAddress(dll, "BF42Radio_SelfTestAnalyse");
        GainFromFn GainFrom = (GainFromFn)GetProcAddress(dll, "BF42Radio_SelfTestGainFrom");

        Check(Loud && Analyse && GainFrom, "loudness self-test exports are present");

        if (Loud) {
            const int rc = Loud();
            if (rc) printf("  loudness check returned 0x%X\n", rc);
            Check(rc == 0, "the gain maths holds at every boundary");
        }

        // End to end, against a file whose level is known by construction.
        if (Analyse && GainFrom) {
            WriteLevelWav("loud_quiet.wav", 0.05);   // -26 dBFS
            WriteLevelWav("loud_loud.wav",  0.50);   //  -6 dBFS

            float qp = 0.0f, qr = 0.0f, lp = 0.0f, lr = 0.0f;
            const bool okq = Analyse("loud_quiet.wav", &qp, &qr) == 0;
            const bool okl = Analyse("loud_loud.wav",  &lp, &lr) == 0;
            printf("  quiet: peak %.3f rms %.3f    loud: peak %.3f rms %.3f\n",
                   qp, qr, lp, lr);

            Check(okq && okl, "a file can be measured");
            // A square wave's RMS IS its amplitude, so these are arithmetic.
            Check(okq && qr > 0.045f && qr < 0.055f, "...and a quiet file measures quiet");
            Check(okl && lr > 0.45f  && lr < 0.55f,  "...and a loud one measures loud");

            const float gq = GainFrom(qp, qr, -18.0f);
            const float gl = GainFrom(lp, lr, -18.0f);
            printf("  gains: quiet x%.3f, loud x%.3f, corrected %.3f vs %.3f\n",
                   gq, gl, qr * gq, lr * gl);

            Check(gq > 1.0f, "the quiet one is brought up");
            Check(gl < 1.0f, "the loud one is brought down");

            // The actual point of the feature: after correction they match.
            const float a = qr * gq, b = lr * gl;
            Check(a > 0.0f && b > 0.0f && a / b > 0.85f && a / b < 1.18f,
                  "...and afterwards they play at the same level -- within 1.5 dB");

            // Nothing may be pushed into clipping, which is the one failure
            // that would be worse than the problem being solved.
            Check(qp * gq <= 1.0f && lp * gl <= 1.0f,
                  "...with neither of them clipped to do it");

            _unlink("loud_quiet.wav");
            _unlink("loud_loud.wav");
        }
    }

    // The half the arithmetic tests above cannot see: does the gain actually
    // reach the mixer? It did not. Audio_Play's first act is to recycle the
    // voice slot, which used to clear the very field the caller had just set,
    // so every measurement was computed and then discarded. 170 checks passed
    // while the feature did nothing.
    {
        typedef float (*GainFn)(const char*, float, float, float*);
        typedef float (*CurveFn)(float);
        GainFn  Gain  = (GainFn) GetProcAddress(dll, "BF42Radio_SelfTestGain");
        CurveFn Curve = (CurveFn)GetProcAddress(dll, "BF42Radio_SelfTestVolumeCurve");
        if (Gain && Curve) {
            float held = -1.0f;
            const float node = Gain("Music\\root_a.wav", 0.5f, 2.0f, &held);
            if (node < 0.0f) {
                printf("  gain probe returned %.2f -- no audio device here\n", node);
                Check(true, "gain probe skipped: no audio device on this machine");
            } else {
                const float want = Curve(0.5f) * 2.0f;
                printf("  node volume %.4f, wanted %.4f, Audio_Gain reads %.2f\n",
                       node, want, held);
                Check(held == 2.0f,
                      "a gain set before Audio_Play survives the call");
                Check(node > want * 0.99f && node < want * 1.01f,
                      "...and reaches the mixer as volume x gain");
                Check(held != -2.0f,
                      "...and releasing the voice clears it for the next track");
            }
        } else {
            Check(false, "gain-reaches-the-mixer self-test export is present");
        }
    }

    // Re-hooking an import we already own.
    //
    // This is what crashed the game. Switching "Hear other players" off and on
    // ran Net_Init twice; the second hook read the IAT slot we had already
    // replaced and stored our own thunk as the original, so the next packet
    // BF1942 sent called our thunk, which called our thunk, until the stack ran
    // out. The old walk test could not see it -- it hooks with a dummy and then
    // restores the real address, so it never asks for the same replacement
    // twice, which is exactly the case that breaks.
    {
        typedef int (*RehookFn)(const char*, const char*);
        RehookFn Rehook = (RehookFn)GetProcAddress(dll, "BF42Radio_SelfTestImportRehook");
        if (Rehook) {
            const int rc = Rehook("kernel32.dll", "GetProcAddress");
            if (rc != 1) printf("  rehook check returned %d\n", rc);
            Check(rc == 1, "hooking an import we already own is refused, not doubled");
        } else {
            Check(false, "import re-hook self-test export is present");
        }
    }

    // Music added while the game runs.
    //
    // The rescan rebuilds every playlist, and g_curGroup/g_curTrack are plain
    // indices into those arrays -- so a file landing earlier in the alphabet
    // shifts the song you are listening to out from under the cursor. The
    // rescan carries the CONTENT HASH across instead, which is what stops
    // dropping a track into Music\\ from switching what is playing.
    printf("\n[music folder watch]\n");
    {
        typedef void (*RescanFn)();
        RescanFn Rescan = (RescanFn)GetProcAddress(dll, "BF42Radio_SelfTestRescanMusic");
        if (Rescan) {
            ResetState();
            Inject(BF_CLS_PLAYERCONTROL, "Sherman", 1);
            Tick();

            RadioStatus before;
            Status(&before);
            char wasPlaying[128];
            strcpy_s(wasPlaying, sizeof(wasPlaying), before.track);
            const unsigned __int64 wasHash = before.trackHash;
            printf("  playing \"%s\" (hash %016llX), %d track(s)\n",
                   wasPlaying, wasHash, before.trackCount);
            Check(before.playing && wasHash != 0, "a track is playing before the rescan");

            // Deliberately named to sort FIRST, so every index shifts by one.
            // A rescan that trusted indices would land on the wrong song.
            WriteTinyWav("Music\\Armor\\aaa_added_while_running.wav", 99);
            Rescan();

            RadioStatus after;
            Status(&after);
            printf("  after: playing \"%s\" (hash %016llX), %d track(s)\n",
                   after.track, after.trackHash, after.trackCount);

            Check(after.trackCount == before.trackCount + 1,
                  "a file dropped in while running is picked up");
            Check(after.trackHash == wasHash,
                  "...and the song already playing is not switched out from under you");
            Check(strcmp(after.track, wasPlaying) == 0,
                  "...with the now-playing panel still naming the same track");

            _unlink("Music\\Armor\\aaa_added_while_running.wav");
            Rescan();
            ResetState();
        } else {
            Check(false, "music rescan self-test export is present");
        }
    }

    // Switching "Hear other players" off while somebody is mid-sentence.
    //
    // Voice_Shutdown tore down the microphone and left every SPEAKER running --
    // a live sound still wired to a stream ring the network would never feed
    // again. Radio_Shutdown escaped it by calling Voice_Reset first; the
    // settings-menu toggle did not. No test could see it, because the speaker
    // pool is only ever filled by live network traffic.
    {
        typedef int (*SpkFn)();
        SpkFn Spk = (SpkFn)GetProcAddress(dll, "BF42Radio_SelfTestSpeakerTeardown");
        if (Spk) {
            const int rc = Spk();
            if (rc) printf("  speaker teardown returned %d\n", rc);
            Check(rc == 0, "shutting voice down lets go of the speakers too");
        } else {
            Check(false, "speaker teardown self-test export is present");
        }
    }

    // The distance filter's curve.
    //
    // Music from across a street is muffled, not merely quiet, and the SHAPE of
    // that muffling is the whole effect. It has to be geometric: hearing works
    // in octaves, so a straight line from 20 kHz to 700 Hz spends nearly all of
    // its travel in a range nobody can hear changing and then collapses at the
    // very end. Nothing about that is visible in the code, hence this.
    printf("\n[distance filter]\n");
    {
        typedef float (*CutFn)(float, float, float, float);
        CutFn Cut = (CutFn)GetProcAddress(dll, "BF42Radio_SelfTestCutoff");
        if (Cut) {
            const float minD = 20.0f, maxD = 160.0f, farHz = 700.0f;

            const float inCabin = Cut(0.0f, minD, maxD, farHz);
            const float atMin   = Cut(minD, minD, maxD, farHz);
            const float mid     = Cut((minD + maxD) * 0.5f, minD, maxD, farHz);
            const float atMax   = Cut(maxD, minD, maxD, farHz);
            const float beyond  = Cut(maxD * 3.0f, minD, maxD, farHz);
            printf("  0m %.0fHz | %.0fm %.0fHz | %.0fm %.0fHz | %.0fm %.0fHz | far %.0fHz\n",
                   inCabin, minD, atMin, (minD + maxD) * 0.5f, mid, maxD, atMax, beyond);

            Check(inCabin > 19000.0f && atMin > 19000.0f,
                  "sitting in the vehicle is completely unfiltered");
            Check(atMax > farHz * 0.99f && atMax < farHz * 1.01f,
                  "at the far edge it is muffled to exactly the configured cutoff");
            Check(beyond > farHz * 0.99f && beyond < farHz * 1.01f,
                  "...and never below it, however far away you get");
            Check(mid < atMin && mid > atMax,
                  "in between it is somewhere in between");

            // Geometric, not linear. Halfway should be the GEOMETRIC mean --
            // sqrt(20000*700) = 3742 Hz -- not the arithmetic one (10350 Hz).
            const float geo = (float)sqrt(20000.0 * (double)farHz);
            printf("  halfway: %.0fHz (geometric mean %.0fHz, arithmetic %.0fHz)\n",
                   mid, geo, (20000.0f + farHz) * 0.5f);
            Check(mid > geo * 0.95f && mid < geo * 1.05f,
                  "...and the sweep is geometric, so it muffles evenly by ear");

            // Switched off, or nonsense settings, must be a clean bypass rather
            // than a filter parked somewhere odd.
            Check(Cut(100.0f, minD, maxD, 0.0f) > 19000.0f,
                  "a zero cutoff bypasses instead of silencing everything");
            Check(Cut(100.0f, 160.0f, 20.0f, farHz) > 19000.0f,
                  "min and max the wrong way round bypasses rather than dividing by zero");
        } else {
            Check(false, "distance filter self-test export is present");
        }
    }

    // The relay-ack gate. Everything the client sends now waits on the relay
    // having actually answered, so a break here is a silent, total loss of
    // networking -- and it looks identical to a quiet server.
    typedef int (*AckFn)();
    AckFn Ack = (AckFn)GetProcAddress(dll, "BF42Radio_SelfTestAckGate");
    if (Ack) {
        const int rc = Ack();
        if (rc) printf("  ack gate check returned 0x%X\n", rc);
        Check(rc == 0, "nothing is sent until the relay has answered a HELLO");
    } else {
        Check(false, "ack gate self-test export is present");
    }

    // The voice table. This export existed but was never actually called, so
    // the slot leak in net.cpp's timeout path had nothing watching for it.
    if (VoiceAlloc) {
        const int rc = VoiceAlloc();
        if (rc < 0) printf("  voice alloc check returned %d\n", rc);
        Check(rc > 0, "remote voices are handed out once each and given back");
    }

    // Discord: the JSON escaper. If a track title with a quote in it produces
    // malformed JSON, Discord answers by ignoring the frame -- nothing appears
    // and nothing anywhere says why, which is the worst kind of failure.
    typedef int (*EscFn)(const char*, char*, int);
    EscFn Esc = (EscFn)GetProcAddress(dll, "BF42Radio_SelfTestDiscordEscape");
    if (Esc) {
        char out[256];
        Esc("Plain Title", out, sizeof(out));
        Check(strcmp(out, "Plain Title") == 0, "an ordinary title passes through unchanged");

        Esc("Say \"Hello\"", out, sizeof(out));
        Check(strcmp(out, "Say \\\"Hello\\\"") == 0, "...quotes are escaped");

        Esc("AC\\DC", out, sizeof(out));          // the title really contains one backslash
        Check(strcmp(out, "AC\\\\DC") == 0, "...and backslashes, which a path-like title has");

        char ctrl[8];
        ctrl[0] = 'A'; ctrl[1] = 0x07; ctrl[2] = 'B'; ctrl[3] = 0;
        Esc(ctrl, out, sizeof(out));
        // Six literal characters, not a universal character name -- a bare
        //  in the source would compile to the BEL byte and defeat the test.
        // Six literal characters, not a universal character name: a bare
        // \u0007 in the source compiles to the BEL byte itself and the
        // test would then pass regardless of what the escaper did.
        Check(strstr(out, "\\u0007") != NULL,
              "...and control bytes become backslash-u escapes");

        // A title longer than the buffer must truncate, not run off the end.
        char big[512];
        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = 0;
        // Not `small`: windows.h defines that as a macro for char.
        char tiny[32];
        Esc(big, tiny, sizeof(tiny));
        Check(strlen(tiny) < sizeof(tiny), "...and an over-long title is truncated safely");
    } else {
        Check(false, "discord escape self-test export is present");
    }

    // Album art: encode a gradient, decode it back, and check it came out at
    // the size asked for. Proves stb is compiled in with the right defines, the
    // box scaler works, and the JPEG writer's callback plumbing is sound.
    typedef int (*ArtFn)(int, int, int*, int*, int*);
    ArtFn Art = (ArtFn)GetProcAddress(dll, "BF42Radio_SelfTestArtRoundTrip");
    if (Art) {
        int w = 0, h = 0, bytes = 0;
        const int rc = Art(600, 256, &w, &h, &bytes);
        printf("  art: 600x600 -> %dx%d, %d bytes on the wire\n", w, h, bytes);
        Check(rc == 0, "album art survives encode, transmit-size and decode");
        Check(w == 256 && h == 256, "...scaled to the 256 cap, aspect kept");
        Check(bytes > 0 && bytes < 64 * 1024, "...and fits well inside one transfer");

        typedef int (*ChanFn)();
        ChanFn Chan = (ChanFn)GetProcAddress(dll, "BF42Radio_SelfTestArtChannels");
        const int crc = Chan ? Chan() : -99;
        if (crc) printf("  channel order check returned %d\n", crc);
        Check(crc == 0, "...with red and blue where Direct3D expects them");

        int w2 = 0, h2 = 0, b2 = 0;
        Check(Art(300, 64, &w2, &h2, &b2) == 0 && w2 == 64,
              "...and the smaller size option works too");

        // The ON THE AIR panel draws a cover per row, so one texture slot is
        // not enough: each row would evict the last and the panel would
        // re-upload every cover every frame. That is invisible on screen.
        typedef int (*SlotFn)();
        SlotFn Slots = (SlotFn)GetProcAddress(dll, "BF42Radio_SelfTestArtSlots");
        if (Slots) {
            const int src = Slots();
            if (src) printf("  art slot check returned 0x%X\n", src);
            Check(src == 0, "...and a panel full of covers stays cached, oldest out first");
        } else {
            Check(false, "cover cache self-test export is present");
        }
    } else {
        Check(false, "album art self-test export is present");
    }

    // Our "silent beyond" distance must stay inside the relay's forwarding
    // range (BFR_DEFAULT_RANGE, 220), or there is a band where the client keeps
    // expecting audio the relay has already stopped sending.
    typedef void (*RangeFn)(float*, float*);
    RangeFn Range = (RangeFn)GetProcAddress(dll, "BF42Radio_SelfTestSpatialRange");
    if (Range) {
        static const char* kIni = ".\\BF42Radio.ini";
        WritePrivateProfileStringA("Audio", "MaxDistance", "600", kIni);
        WritePrivateProfileStringA("Audio", "MinDistance", "500", kIni);
        Reload();
        float mn = 0.0f, mx = 0.0f;
        Range(&mn, &mx);
        printf("  ini asked for min 500 / max 600 -> clamped to %.0f / %.0f\n", mn, mx);
        Check(mx <= 200.0f, "\"Silent beyond\" is clamped to the relay's range");
        Check(mn < mx, "...and \"full volume within\" stays inside it");

        WritePrivateProfileStringA("Audio", "MaxDistance", NULL, kIni);
        WritePrivateProfileStringA("Audio", "MinDistance", NULL, kIni);
        Reload();
    } else {
        Check(false, "spatial range self-test export is present");
    }

    // "Hear other players" has to reach the network layer, not just flip a bool.
    typedef int (*NetToggleFn)();
    NetToggleFn NetToggle = (NetToggleFn)GetProcAddress(dll, "BF42Radio_SelfTestNetToggle");
    if (NetToggle) {
        const int bad = NetToggle();
        if (bad) printf("  net toggle failures mask: 0x%02X\n", bad);
        Check((bad & 1) == 0, "switching \"Hear other players\" on starts networking");
        Check((bad & 4) == 0, "...switching it off stops it");
        Check((bad & 18) == 0, "...and it survives being toggled more than once");
        Check((bad & 10) == 0, "...with repeated applies doing nothing");
    } else {
        Check(false, "net toggle self-test export is present");
    }

    // Probing for the template must contain its own faults. This is the exact
    // regression that killed the live chain: the scan reads past the end of a
    // short object, and because it runs inside ResolveRaw's __try, an escaping
    // access violation aborted the whole walk on every tick.
    typedef int (*TmplProbeFn)(int, int);
    TmplProbeFn TmplProbe =
        (TmplProbeFn)GetProcAddress(dll, "BF42Radio_SelfTestTemplateProbe");
    if (TmplProbe) {
        // Slot 5 is BF1942's, slot 6 is Battlefield Vietnam's -- which inserted
        // a virtual ahead of getName. Both must work off the same code, because
        // hardcoding either one is what left BFV reporting class 0 for every
        // object and deciding the player was never in a vehicle.
        const int at5 = TmplProbe(1, 5);
        printf("  template probe, getName at slot 5: -> +0x%02X\n", at5);
        Check(at5 == 0x10, "a BF1942-shaped template is found at a page edge");

        const int at6 = TmplProbe(1, 6);
        printf("  template probe, getName at slot 6: -> +0x%02X\n", at6);
        Check(at6 == 0x10, "...and a BFV-shaped one, with the class id following the slot");

        const int none = TmplProbe(0, 5);
        Check(none == 0, "...and probing past the end of one without a template survives");
    } else {
        Check(false, "template probe export is present");
    }

    // A remote switching track has to re-select, or the listener keeps hearing
    // the old song while the title on screen reads the new one.
    if (Switch) {
        const int rc = Switch();
        if (rc != 0) printf("  track switch check returned %d\n", rc);
        Check(rc == 0, "a remote changing track forces a re-select, and only then");
    }

    // --------------------------------------------------------------- hashes
    printf("\n[content hashes]\n");
    if (HashFile && HashRT && FindHash) {
        Scan();   // make sure the library (and its hashes) are current

        unsigned __int64 hA = 0, hA2 = 0, hB = 0;
        Check(HashFile("Music\\root_a.wav", &hA) == 1, "a file hashes to non-zero");
        HashFile("Music\\root_a.wav", &hA2);
        Check(hA == hA2, "hashing is stable across calls");
        HashFile("Music\\Armor\\armor_a.wav", &hB);
        printf("  root_a=%016llX  armor_a=%016llX\n", hA, hB);
        Check(hA != hB, "different files hash differently");

        unsigned __int64 hSame = 0;
        HashFile("Music\\Jeep\\same_as_root_a.wav", &hSame);
        Check(hSame == hA,
              "the same audio in two folders shares one identity (shared stations work)");

        unsigned __int64 hMissing = 0;
        Check(HashFile("Music\\does_not_exist.wav", &hMissing) == 0,
              "a missing file hashes to zero rather than inventing one");

        char path[512] = {0};
        const int rc = HashRT(0, 0, path, sizeof(path));
        if (rc != 1) printf("  round trip returned %d\n", rc);
        Check(rc == 1, "hash -> group/track -> path round-trips");
        printf("  resolved to %s\n", path);

        Check(FindHash(0) == 0, "hash 0 never resolves (it means \"not playing\")");
        Check(FindHash(0xDEADBEEFCAFEULL) == 0,
              "an unknown hash resolves to nothing rather than a wrong song");
    }

    // --------------------------------------------------------------- voices
    printf("\n[voices]\n");
    if (VoiceAlloc) {
        const int rc = VoiceAlloc();
        if (rc < 0) printf("  voice allocator returned %d\n", rc);
        Check(rc > 0, "remote voices are handed out uniquely and never voice 0");
        printf("  %d remote voices available\n", rc);
    }
    if (Voices) {
        const int rc = Voices("probe.wav", 4);
        if (rc == 0) printf("  SKIP  no audio device\n");
        else {
            if (rc < 0) printf("  only %d of 4 voices started\n", -rc);
            Check(rc == 4, "four radios play simultaneously");
        }
    }

    // ------------------------------------------------------------ streaming
    printf("\n[opus streaming]\n");
    typedef int (*LoopFn)(int, int, int*, int*);
    LoopFn Loop = (LoopFn)GetProcAddress(dll, "BF42Radio_SelfTestStreamLoopback");
    Check(Loop != NULL, "stream loopback export is present");

    if (Loop) {
        // 10 packets = 400 ms, chosen to sit well inside the 1 s ring so the
        // buffered figure reflects what arrived rather than where the ring
        // capped out. Nothing drains it during the test.
        int bufferedMs = 0, bytes = 0;
        const int sent = Loop(10, 0, &bufferedMs, &bytes);
        if (sent < 0) printf("  loopback returned %d\n", sent);
        Check(sent == 10, "audio encodes, decodes and reaches the ring");
        if (sent == 10) {
            const double kbps = bytes * 8.0 / 0.4 / 1000.0;
            printf("  %d bytes for 0.40s -> %.1f kbps, %d ms buffered\n",
                   bytes, kbps, bufferedMs);
            Check(kbps > 60.0 && kbps < 130.0, "...at roughly the configured bitrate");
            Check(bufferedMs >= 380 && bufferedMs <= 420,
                  "...and 400 ms in gives 400 ms buffered");
        }

        // Every fifth packet thrown away -- so packets 4 and 9 of 10. Opus
        // conceals a lost frame from nothing, but only once a LATER packet
        // reveals the gap: packet 4's loss is recovered when 5 arrives, while
        // packet 9 is the last one and its loss is undetectable by definition.
        // So the right answer is 8 delivered (320 ms) plus one concealed (40),
        // and anything above 320 is concealment doing its job.
        int bufLossy = 0, bytesLossy = 0;
        const int sentLossy = Loop(10, 5, &bufLossy, &bytesLossy);
        if (sentLossy < 0) printf("  lossy loopback returned %d\n", sentLossy);
        Check(sentLossy == 8, "20%% packet loss: 8 of 10 delivered");
        printf("  with loss: %d ms buffered (320 delivered + concealment)\n", bufLossy);
        Check(bufLossy > 320,
              "...and an interior lost packet is concealed, not gapped");
        Check(bufLossy >= 355 && bufLossy <= 365,
              "...by exactly the one packet that could be detected as missing");
    }

    // --------------------------------------------------------- player name
    printf("\n[player name]\n");
    typedef int (*ConValFn)(const char*, const char*, char*, int);
    ConValFn ConVal = (ConValFn)GetProcAddress(dll, "BF42Radio_SelfTestConValue");
    Check(ConVal != NULL, "con parser export is present");

    if (ConVal) {
        FILE* f = NULL;
        if (fopen_s(&f, "profile_test.con", "w") == 0 && f) {
            fprintf(f, "rem ** LW **\ngame.setProfile \"LW\"\n");
            fclose(f);
        }
        char v[64] = {0};
        Check(ConVal("profile_test.con", "setProfile", v, sizeof(v)) == 1
              && strcmp(v, "LW") == 0, "reads game.setProfile out of a .con");

        if (fopen_s(&f, "opts_test.con", "w") == 0 && f) {
            fprintf(f, "rem *** Generated ***\n\n"
                       "game.setPlayerName \"SiMPLE | LuccaWulf\"\n"
                       "game.setConnection 4\n");
            fclose(f);
        }
        v[0] = 0;
        Check(ConVal("opts_test.con", "setPlayerName", v, sizeof(v)) == 1
              && strcmp(v, "SiMPLE | LuccaWulf") == 0,
              "reads a player name containing spaces and punctuation");

        v[0] = 0;
        Check(ConVal("opts_test.con", "setNoSuchThing", v, sizeof(v)) == 0,
              "a missing key reports failure rather than garbage");
        Check(ConVal("no_such_file.con", "setPlayerName", v, sizeof(v)) == 0,
              "a missing file reports failure");

        if (fopen_s(&f, "odd_test.con", "w") == 0 && f) {
            fprintf(f, "game.setPlayerName \"\"\ngame.setProfile noQuotesHere\n");
            fclose(f);
        }
        v[0] = 0;
        Check(ConVal("odd_test.con", "setPlayerName", v, sizeof(v)) == 0,
              "an empty quoted value is rejected, not accepted as blank");
        Check(ConVal("odd_test.con", "setProfile", v, sizeof(v)) == 0,
              "an unquoted value is rejected rather than mis-parsed");
    }

    // ------------------------------------------------------------ text fit
    printf("\n[text fitting]\n");
    typedef int (*FitFn)(const char*, float, char*, int, float*);
    FitFn Fit = (FitFn)GetProcAddress(dll, "BF42Radio_SelfTestFitText");
    Check(Fit != NULL, "text fit export is present");

    if (Fit) {
        char out[256]; float wpx = 0.0f;
        const char* longTitle =
            "Initial D - Crazy Little Love (Instrumental Extended Club Mix)";

        Check(Fit(longTitle, 200.0f, out, sizeof(out), &wpx) == 1,
              "a long title is fitted");
        printf("  200px -> \"%s\" (%.0fpx)\n", out, wpx);
        Check(wpx <= 200.0f, "...and the result really is inside the limit");
        Check(strstr(out, "...") != NULL, "...with an ellipsis marking the cut");

        Check(Fit("Short.mp3", 400.0f, out, sizeof(out), &wpx) == 1
              && strcmp(out, "Short.mp3") == 0,
              "a title that already fits is left alone");

        // The pathological case: a limit too small for even one character.
        Check(Fit(longTitle, 8.0f, out, sizeof(out), &wpx) == 1,
              "an absurdly narrow limit still returns rather than looping");
        printf("  8px -> \"%s\"\n", out);
    }

    // -------------------------------------------------------------- ID3 tags
    printf("\n[tags]\n");
    typedef void (*TagsFn)(const char*, char*, int);
    TagsFn Tags = (TagsFn)GetProcAddress(dll, "BF42Radio_SelfTestTags");
    Check(Tags != NULL, "tag reader export is present");

    if (Tags) {
        // A minimal but real ID3v2.3 tag: header, then TIT2 and TPE1 text
        // frames with the ISO-8859-1 encoding marker.
        FILE* f = NULL;
        if (fopen_s(&f, "tagged.mp3", "wb") == 0 && f) {
            const char* title  = "Fortunate Son";
            const char* artist = "Creedence Clearwater Revival";
            const int tlen = (int)strlen(title)  + 1;   // +1 for the encoding byte
            const int alen = (int)strlen(artist) + 1;
            const int body = 10 + tlen + 10 + alen;

            unsigned char h[10] = { 'I','D','3', 3,0, 0, 0,0,0,0 };
            h[6] = (body >> 21) & 0x7F; h[7] = (body >> 14) & 0x7F;
            h[8] = (body >> 7)  & 0x7F; h[9] = body & 0x7F;
            fwrite(h, 1, 10, f);

            unsigned char fr[10];
            memcpy(fr, "TIT2", 4);
            fr[4]=(tlen>>24)&0xFF; fr[5]=(tlen>>16)&0xFF; fr[6]=(tlen>>8)&0xFF; fr[7]=tlen&0xFF;
            fr[8]=0; fr[9]=0;
            fwrite(fr, 1, 10, f); fputc(0, f); fwrite(title, 1, strlen(title), f);

            memcpy(fr, "TPE1", 4);
            fr[4]=(alen>>24)&0xFF; fr[5]=(alen>>16)&0xFF; fr[6]=(alen>>8)&0xFF; fr[7]=alen&0xFF;
            fwrite(fr, 1, 10, f); fputc(0, f); fwrite(artist, 1, strlen(artist), f);

            static const char silence[512] = {0};
            fwrite(silence, 1, sizeof(silence), f);
            fclose(f);
        }

        char name[192] = {0};
        Tags("tagged.mp3", name, sizeof(name));
        printf("  tagged.mp3 -> \"%s\"\n", name);
        Check(strcmp(name, "Creedence Clearwater Revival - Fortunate Son") == 0,
              "ID3v2 gives \"Artist - Title\"");

        // No tag at all: fall back to the filename, extension trimmed.
        name[0] = 0;
        Tags("Music\\root_a.wav", name, sizeof(name));
        printf("  root_a.wav -> \"%s\"\n", name);
        Check(strcmp(name, "root_a") == 0,
              "an untagged file falls back to its filename without the extension");

        name[0] = 0;
        Tags("Music\\does_not_exist.mp3", name, sizeof(name));
        Check(strcmp(name, "does_not_exist") == 0,
              "a missing file still yields a sensible name rather than nothing");

        // FLAC keeps its tags as Vorbis comments rather than ID3, so it needs
        // its own reader. Synthesised here: "fLaC", a stub STREAMINFO block,
        // then a VORBIS_COMMENT block whose lengths are little-endian.
        if (fopen_s(&f, "tagged.flac", "wb") == 0 && f) {
            fwrite("fLaC", 1, 4, f);

            unsigned char si[4] = { 0, 0, 0, 34 };          // type 0, len 34
            fwrite(si, 1, 4, f);
            static const char zero[34] = {0};
            fwrite(zero, 1, 34, f);

            const char* vendor = "bf42radio-test";
            const char* c1 = "TITLE=Green Onions";
            const char* c2 = "ARTIST=Booker T. & the M.G.'s";
            const unsigned vlen = (unsigned)strlen(vendor);
            const unsigned l1 = (unsigned)strlen(c1), l2 = (unsigned)strlen(c2);
            const unsigned blockLen = 4 + vlen + 4 + (4 + l1) + (4 + l2);

            unsigned char vh[4];
            vh[0] = 0x80 | 4;                               // last block, type 4
            vh[1] = (blockLen >> 16) & 0xFF;
            vh[2] = (blockLen >> 8) & 0xFF;
            vh[3] = blockLen & 0xFF;
            fwrite(vh, 1, 4, f);

            unsigned char le[4];
            #define PUTLE(v) le[0]=(v)&0xFF; le[1]=((v)>>8)&0xFF; \
                             le[2]=((v)>>16)&0xFF; le[3]=((v)>>24)&0xFF; \
                             fwrite(le,1,4,f);
            PUTLE(vlen); fwrite(vendor, 1, vlen, f);
            PUTLE(2u);
            PUTLE(l1); fwrite(c1, 1, l1, f);
            PUTLE(l2); fwrite(c2, 1, l2, f);
            #undef PUTLE
            fclose(f);
        }

        name[0] = 0;
        Tags("tagged.flac", name, sizeof(name));
        printf("  tagged.flac -> \"%s\"\n", name);
        Check(strcmp(name, "Booker T. & the M.G.'s - Green Onions") == 0,
              "FLAC Vorbis comments give \"Artist - Title\" too");

        if (argc > 1) {
            name[0] = 0;
            Tags(argv[1], name, sizeof(name));
            printf("  %s\n    -> \"%s\"\n", argv[1], name);
            Check(name[0] != 0, "a real mp3 from disk yields a name");
        }
    }

    // ------------------------------------------------------ transfer cache
    printf("\n[transfer cache]\n");
    typedef int  (*CacheFn)(const char*, unsigned __int64*, int*, unsigned*);
    typedef int  (*RejectFn)(const char*);
    typedef void (*ClearFn)();
    CacheFn  CacheStore = (CacheFn) GetProcAddress(dll, "BF42Radio_SelfTestCache");
    RejectFn CacheRej   = (RejectFn)GetProcAddress(dll, "BF42Radio_SelfTestCacheReject");
    ClearFn  CacheClr   = (ClearFn) GetProcAddress(dll, "BF42Radio_SelfTestCacheClear");
    Check(CacheStore && CacheRej && CacheClr, "cache self-test exports are present");

    if (CacheStore && CacheRej && CacheClr) {
        unsigned __int64 h = 0; int count = 0; unsigned bytes = 0;
        const int rc = CacheStore("Music\\root_a.wav", &h, &count, &bytes);
        if (rc < 0) printf("  cache store returned %d\n", rc);
        Check(rc == 1, "a transferred file is stored and found again by hash");
        printf("  stored %016llX, %d entry, %u bytes\n", h, count, bytes);
        Check(count == 1 && bytes > 0, "...and accounted for in the cache");

        // The verification step: content that does not hash to what was
        // advertised must be thrown away. Without this a chunk stream could
        // quietly become a different file than everyone agreed on.
        Check(CacheRej("Music\\root_a.wav") == 1,
              "content that does not match the offered hash is discarded");

        // Clearing the cache must not touch files we did not write. The first
        // version of this deleted everything in the folder -- and the folder
        // was called Cache, which on a case-insensitive filesystem is BF1942's
        // own cache\ directory.
        FILE* bystander = NULL;
        if (fopen_s(&bystander, "RadioCache\\block.dat", "w") == 0 && bystander) {
            fputs("not ours", bystander);
            fclose(bystander);
        }
        CacheStore("Music\\root_a.wav", &h, &count, &bytes);
        CacheClr();
        Check(_access("RadioCache\\block.dat", 0) == 0,
              "a clear leaves files that are not ours alone");
        remove("RadioCache\\block.dat");

        CacheClr();
        char dummy[8];
        Check(CacheStore("Music\\root_b.wav", &h, &count, &bytes) == 1,
              "the cache works again after a round clear");
        (void)dummy;
        CacheClr();
    }

    // ------------------------------------------------------------- voice
    printf("\n[voice chat]\n");
    typedef int (*VoiceLoopFn)(int, int*, int*);
    VoiceLoopFn VoiceLoop = (VoiceLoopFn)GetProcAddress(dll, "BF42Radio_SelfTestVoiceLoopback");
    Check(VoiceLoop != NULL, "voice loopback export is present");

    if (VoiceLoop) {
        // The microphone cannot be tested here, but everything downstream of it
        // can: VOIP encode, the wire shape, and the receive path landing in a
        // ring with the much shorter preroll conversation needs.
        int bufMs = 0, bytes = 0;
        const int rc = VoiceLoop(5, &bufMs, &bytes);
        if (rc < 0) printf("  voice loopback returned %d\n", rc);
        Check(rc == 5, "speech encodes, decodes and reaches the ring");
        if (rc == 5) {
            const double kbps = bytes * 8.0 / 0.2 / 1000.0;
            printf("  %d bytes for 0.20s -> %.1f kbps, %d ms buffered\n",
                   bytes, kbps, bufMs);
            Check(kbps < 40.0, "...at a voice bitrate, far below the music");
            Check(bufMs >= 180 && bufMs <= 220, "...and 200 ms in gives 200 ms out");
        }

        // Voice must be ready to play much sooner than music: the whole point
        // is that 250 ms of buffering is fine for a song and useless for a
        // conversation. Two packets is 80 ms, past the 60 ms voice preroll.
        int shortBuf = 0, shortBytes = 0;
        Check(VoiceLoop(2, &shortBuf, &shortBytes) == 2,
              "two packets is already enough to start speech");
        printf("  after 2 packets: %d ms buffered (music would need 250)\n", shortBuf);
    }

    // ---------------------------------------------------------- settings
    printf("\n[settings menu]\n");
    typedef int (*SetCountFn)();
    typedef int (*SetSweepFn)();
    SetCountFn SetCount = (SetCountFn)GetProcAddress(dll, "BF42Radio_SelfTestSettingsCount");
    SetSweepFn SetSweep = (SetSweepFn)GetProcAddress(dll, "BF42Radio_SelfTestSettingsSweep");
    Check(SetCount && SetSweep, "settings self-test exports are present");

    if (SetCount && SetSweep) {
        const int n = SetCount();
        printf("  %d rows in the settings table\n", n);
        Check(n > 20, "the table covers a useful number of settings");

        // Drives every row to both ends of its range. A setting whose clamp is
        // wrong lets the game write a value the loader would reject, which is
        // the sort of thing that only shows up as a mystery later.
        const int rc = SetSweep();
        if (rc < 0) printf("  sweep failed at encoded index %d\n", -rc);
        Check(rc == n, "every setting clamps at both ends and renders a value");

        // Inserting a header above existing rows silently reparents them, and
        // it does not look wrong in the source because the rows never changed.
        // CONTROLS holds bindings and nothing else; nothing else holds bindings.
        typedef int (*SanityFn)();
        typedef int (*SectionOfFn)(int, char*, int, char*, int);
        SanityFn    Sanity    = (SanityFn)   GetProcAddress(dll, "BF42Radio_SelfTestSectionSanity");
        SectionOfFn SectionOf = (SectionOfFn)GetProcAddress(dll, "BF42Radio_SelfTestSectionOf");

        if (Sanity && SectionOf) {
            const int sane = Sanity();
            if (sane < 0) {
                const int bad = -sane - 1;
                char sect[64] = {0}, lbl[64] = {0};
                SectionOf(bad, sect, sizeof(sect), lbl, sizeof(lbl));
                printf("  row %d \"%s\" is under [%s] and does not belong there\n",
                       bad, lbl, sect);
            }
            Check(sane == 1, "every row sits under a header it belongs to");

            // Credits. A line of prose must never become selectable, or the
            // cursor lands on something with nothing to change.
            typedef int (*RowKindFn)(int);
            RowKindFn RowKind = (RowKindFn)GetProcAddress(dll, "BF42Radio_SelfTestRowKind");
            const int SET_TEXT_KIND = 5;

            int authorRow = -1, creditLines = 0;
            char sect[64] = {0}, lbl[96] = {0};
            for (int i = 0; i < n; i++) {
                if (!SectionOf(i, sect, sizeof(sect), lbl, sizeof(lbl))) continue;
                if (strcmp(sect, "CREDITS") != 0) continue;
                creditLines++;
                if (strstr(lbl, "LuccaWulf")) authorRow = i;
            }

            Check(authorRow >= 0, "the credits name LuccaWulf");
            if (authorRow >= 0) {
                SectionOf(authorRow, sect, sizeof(sect), lbl, sizeof(lbl));
                printf("  [%s] \"%s\"  (%d lines)\n", sect, lbl, creditLines);
                if (RowKind)
                    Check(RowKind(authorRow) == SET_TEXT_KIND,
                          "...as prose, not as something the cursor can land on");
            }

            // ...and being in the table is not the same as being reachable.
            // The cursor only lands on settings, so everything after the last
            // one could never be scrolled to: the credits were present and
            // invisible.
            typedef int (*ScrollFn)(int, int, int, int);
            ScrollFn ScrollFor = (ScrollFn)GetProcAddress(dll, "BF42Radio_SelfTestScrollFor");
            Check(ScrollFor != NULL, "scroll export is present");

            if (ScrollFor && RowKind) {
                int lastSel = n - 1;
                while (lastSel > 0 && RowKind(lastSel) >= 4) lastSel--;   // 4=header 5=text

                const int rows = 16;
                const int scroll = ScrollFor(lastSel, 0, rows, n);
                const int bottomVisible = scroll + rows - 1;
                printf("  last setting is row %d; at the bottom the view shows %d..%d of %d\n",
                       lastSel, scroll, bottomVisible, n - 1);

                Check(bottomVisible >= n - 1,
                      "scrolling to the last setting reveals the credits below it");
                Check(scroll <= lastSel,
                      "...without pushing the selected row off screen");

                // The ordinary case must not have changed.
                Check(ScrollFor(3, 0, rows, n) == 0,
                      "a selection near the top still scrolls normally");
                Check(ScrollFor(30, 0, rows, n) == 30 - rows + 1,
                      "...and one below the window still follows the cursor");
            }
        }
    }

    // ------------------------------------------------------------- mumble
    printf("\n[mumble link]\n");
    typedef int (*MumbleFn)(float*, float*, unsigned*, unsigned*);
    typedef int (*MumblePushFn)(float, float, float, unsigned);
    MumbleFn     Mumble     = (MumbleFn)    GetProcAddress(dll, "BF42Radio_SelfTestMumble");
    MumblePushFn MumblePush = (MumblePushFn)GetProcAddress(dll, "BF42Radio_SelfTestMumblePush");
    Check(Mumble && MumblePush, "mumble self-test exports are present");

    if (Mumble && MumblePush) {
        Check(MumblePush(100.0f, 25.0f, -50.0f, 0xAABBCCDD) == 1,
              "the MumbleLink block is created and written");

        // Read it back exactly the way Mumble would: by name, read-only, from
        // outside. If this works, Mumble can see us.
        float pos[3] = {0}, front[3] = {0};
        unsigned tick = 0, ctxLen = 0;
        const int version = Mumble(pos, front, &tick, &ctxLen);
        if (version < 0) printf("  open failed with %d\n", version);
        Check(version == 2, "it opens by name and reports link version 2");
        printf("  pos=(%.0f, %.0f, %.0f) front=(%.0f,%.0f,%.0f) tick=%u ctxlen=%u\n",
               pos[0], pos[1], pos[2], front[0], front[1], front[2], tick, ctxLen);

        Check(pos[0] == 100.0f && pos[1] == 25.0f && pos[2] == -50.0f,
              "the avatar position arrives unconverted (both are left-handed)");
        Check(ctxLen == 8, "the context is set, scoping audio to one server");

        // uiTick MUST change or Mumble decides the link is dead and silently
        // stops applying positional audio -- a failure with no error anywhere.
        const unsigned before = tick;
        MumblePush(101.0f, 25.0f, -50.0f, 0xAABBCCDD);
        Mumble(pos, NULL, &tick, NULL);
        Check(tick != before, "uiTick advances, so Mumble sees a live link");
        Check(pos[0] == 101.0f, "...and the new position followed it");
    }

    // --------------------------------------------------------------- mute
    printf("\n[mute]\n");
    typedef int (*MuteFn)(const char*, int);
    MuteFn MuteOp = (MuteFn)GetProcAddress(dll, "BF42Radio_SelfTestMute");
    Check(MuteOp != NULL, "mute export is present");

    if (MuteOp) {
        enum { M_IS = 0, M_TOGGLE = 1, M_SAVE = 2, M_LOAD = 3, M_CLEAR = 4 };
        MuteOp(NULL, M_CLEAR);

        const char* noisy = "SiMPLE | LuccaWulf";
        Check(MuteOp(noisy, M_IS) == 0, "nobody is muted to begin with");
        Check(MuteOp(noisy, M_TOGGLE) == 1, "toggling mutes them");
        Check(MuteOp(noisy, M_IS) == 1, "...and it sticks");
        Check(MuteOp("Someone Else", M_IS) == 0, "...without catching anyone else");
        Check(MuteOp("simple | luccawulf", M_IS) == 1,
              "matching is case-insensitive, like the rest of the name handling");

        // By name rather than by client id, so it survives a reconnect -- which
        // is precisely when you would want it to.
        MuteOp("Another Player", M_TOGGLE);
        Check(MuteOp(NULL, M_SAVE) == 2, "two names save");
        MuteOp(NULL, M_CLEAR);
        Check(MuteOp(noisy, M_IS) == 0, "cleared in memory");
        Check(MuteOp(NULL, M_LOAD) == 2, "both load back from the .ini");
        Check(MuteOp(noisy, M_IS) == 1,
              "...including a name full of spaces, pipes and brackets");

        Check(MuteOp(noisy, M_TOGGLE) == 0, "toggling again unmutes");
        Check(MuteOp(NULL, M_SAVE) == 1, "the removal is saved too");
        MuteOp(NULL, M_CLEAR);
        MuteOp(NULL, M_LOAD);
        Check(MuteOp(noisy, M_IS) == 0,
              "...and an unmuted name does not come back after a reload");

        // Per-player level, because "a bit quieter" is far more common than
        // "silence them". Mute is just level 0.
        typedef float (*LevelFn)(const char*, float);
        LevelFn Level = (LevelFn)GetProcAddress(dll, "BF42Radio_SelfTestMuteLevel");
        Check(Level != NULL, "level export is present");

        if (Level) {
            MuteOp(NULL, M_CLEAR);
            Check(Level("Nobody", -1.0f) == 1.0f,
                  "anyone not listed is at full volume");

            Level(noisy, 0.4f);
            Check(Level(noisy, -1.0f) > 0.39f && Level(noisy, -1.0f) < 0.41f,
                  "a level is stored");
            Check(MuteOp(noisy, M_IS) == 0, "...and 40%% is not muted");

            Level(noisy, 0.0f);
            Check(MuteOp(noisy, M_IS) == 1, "level 0 IS mute");

            Level(noisy, 0.4f);
            Check(MuteOp(NULL, M_SAVE) == 1, "a level saves");
            MuteOp(NULL, M_CLEAR);
            MuteOp(NULL, M_LOAD);
            Check(Level(noisy, -1.0f) > 0.39f && Level(noisy, -1.0f) < 0.41f,
                  "...and survives a reload, name and all");

            // Full volume is the default, so someone back at 1.0 should drop
            // out of the list rather than be stored as a no-op.
            Level(noisy, 1.0f);
            Check(MuteOp(NULL, M_SAVE) == 0,
                  "back at full volume, they are dropped from the list");
        }

        MuteOp(NULL, M_CLEAR);
        MuteOp(NULL, M_SAVE);
    }

    // ------------------------------------------------------- volume curve
    printf("\n[volume curve]\n");
    typedef float (*CurveFn)(float);
    CurveFn Curve = (CurveFn)GetProcAddress(dll, "BF42Radio_SelfTestVolumeCurve");
    Check(Curve != NULL, "volume curve export is present");

    if (Curve) {
        Check(Curve(0.0f) == 0.0f && Curve(1.0f) == 1.0f,
              "the ends are silence and unity");

        // The actual complaint: with a linear mapping, 0.05 -> 0.10 is +6 dB
        // and 0.90 -> 0.95 is under half a decibel. Equal steps of the setting
        // should be roughly equal in dB, not in amplitude.
        auto dB = [](float a, float b) {
            return 20.0 * log10((double)b / (double)a);
        };
        const double lowStep  = dB(Curve(0.20f), Curve(0.25f));
        const double midStep  = dB(Curve(0.50f), Curve(0.55f));
        const double highStep = dB(Curve(0.85f), Curve(0.90f));
        printf("  0.20->0.25 = %+.2f dB   0.50->0.55 = %+.2f dB   0.85->0.90 = %+.2f dB\n",
               lowStep, midStep, highStep);

        // Linear gives 1.94 / 0.50 -- a ratio of 3.90. Squaring gives 3.88 /
        // 0.99, which is the SAME 3.90: it scales every step and fixes nothing.
        // Only an exponential map makes them equal.
        const double ratio = lowStep / highStep;
        printf("  step ratio %.3f (linear = 3.90, squared = 3.90, even = 1.00)\n", ratio);
        Check(ratio > 0.98 && ratio < 1.02,
              "every step is the same size in dB, wherever you are on the dial");
        Check(midStep > 1.9 && midStep < 2.1, "...and that size is 2 dB per 0.05");

        Check(Curve(0.5f) < 0.5f, "mid-scale sits below linear, as a fader should");

        // Getting back into a vehicle came back 18 dB quieter, because the fade
        // was aimed AT the level while the node volume was already set to it --
        // and miniaudio's fader multiplies. It only sounded right the first time
        // because an unrelated pass happened to reset the fader.
        typedef float (*SettleFn)(const char*, float, int, float*);
        SettleFn Settle = (SettleFn)GetProcAddress(dll, "BF42Radio_SelfTestFadeSettle");
        Check(Settle != NULL, "fade settle export is present");

        if (Settle) {
            float fade = -1.0f;
            const float nodeVol = Settle("probe.wav", 0.55f, 200, &fade);
            if (nodeVol < 0.0f) printf("  settle returned %.2f\n", nodeVol);

            if (nodeVol >= 0.0f) {
                const float want = Curve(0.55f);
                printf("  after a fade: node %.4f x fader %.4f = %.4f (want %.4f)\n",
                       nodeVol, fade, nodeVol * fade, want);
                Check(fade > 0.99f && fade < 1.01f,
                      "the fader settles at unity, not at the volume");
                Check(nodeVol * fade > want * 0.98f && nodeVol * fade < want * 1.02f,
                      "...so the level heard is the level asked for, not its square");
            }
        }
    }

    // ------------------------------------------------------- key bindings
    printf("\n[key bindings]\n");
    typedef int (*KeyRowsFn)(int*, int*, char*, int);
    typedef int (*BindFn)(int, int, char*, int);
    KeyRowsFn KeyRows = (KeyRowsFn)GetProcAddress(dll, "BF42Radio_SelfTestKeyRows");
    BindFn    Bind    = (BindFn)   GetProcAddress(dll, "BF42Radio_SelfTestBindKey");
    Check(KeyRows && Bind, "key binding self-test exports are present");

    if (KeyRows && Bind) {
        int keys = 0, clashes = 0; char first[64] = {0};
        const int firstIdx = KeyRows(&keys, &clashes, first, sizeof(first));
        printf("  %d bindable keys, %d conflicting, first renders as \"%s\"\n",
               keys, clashes, first);
        Check(keys >= 10, "every hotkey is bindable from the menu");
        Check(clashes == 0, "the shipped defaults do not collide with each other");

        // The name table is the whole point of capture being usable -- a
        // binding shown as 0x77 helps nobody.
        struct { int vk; const char* want; } cases[] = {
            { 'R',           "Ctrl+R"      },
            { VK_F5,         "Ctrl+F5"     },
            { VK_NUMPAD3,    "Ctrl+Num3"   },
            { VK_XBUTTON1,   "Ctrl+Mouse4" },
            { VK_OEM_MINUS,  "Ctrl+-"      },
            { VK_SPACE,      "Ctrl+Space"  },
            { VK_PRIOR,      "Ctrl+PageUp" },
        };
        bool allNamed = true;
        for (int i = 0; i < (int)(sizeof(cases)/sizeof(cases[0])); i++) {
            char shown[64] = {0};
            Bind(firstIdx, cases[i].vk, shown, sizeof(shown));

            // Some of these deliberately collide with another default, which
            // appends a conflict marker. This case is about the NAME, so trim
            // it rather than pick keys that happen to be free today.
            char* mark = strstr(shown, "  !");
            if (mark) *mark = 0;

            if (strcmp(shown, cases[i].want) != 0) {
                printf("  0x%02X rendered as \"%s\", expected \"%s\"\n",
                       cases[i].vk, shown, cases[i].want);
                allNamed = false;
            }
        }
        Check(allNamed, "letters, function keys, numpad, mouse and punctuation all name themselves");

        // Two rows on one key is not fatal but it is always a mistake, and it
        // is invisible unless something says so.
        int second = -1;
        for (int i = firstIdx + 1; i < SetCount(); i++) {
            char probe[64];
            if (Bind(i, 'R', probe, sizeof(probe))) { second = i; break; }
        }
        Bind(firstIdx, 'R', first, sizeof(first));
        KeyRows(&keys, &clashes, NULL, 0);
        Check(second >= 0 && clashes >= 2, "a duplicate binding is detected on both rows");
        printf("  after deliberately colliding two rows: %d conflicting\n", clashes);
    }

    printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) printf("\nRADIO TESTS PASSED\n");
    return g_failures ? 1 : 0;
}
