// Discord Rich Presence: what you are listening to, on your Discord status.
//
// No SDK and no dependency. Discord listens on a named pipe and speaks a very
// small protocol: an 8-byte header -- little-endian int32 opcode, int32 length
// -- followed by UTF-8 JSON. Opcode 0 is the handshake, 1 is a frame, 2 is
// close. That is the whole of it, which is why this is a few hundred lines
// rather than a vendored library.
//
// Everything here is best-effort by design. Discord not running, Discord closed
// mid-session, a pipe that stops accepting writes -- all of those are normal and
// none of them may disturb the radio. The connection is retried occasionally and
// the rest of the mod never learns whether it worked.
//
// Two things this must not do:
//
//   * Block the render thread. A write to a wedged Discord could stall the
//     frame loop, so the pipe is opened and written from a worker.
//   * Talk too often. Discord throttles above roughly one update every 15
//     seconds. Track changes are rare, but hopping between vehicles is not, so
//     updates are coalesced rather than sent as they happen.

#include "common.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

// The application registered at discord.com/developers. It decides the name and
// icon Discord shows; everything else comes from us at runtime.
#define DISCORD_APP_ID "1532590941238722880"

// Discord's own guidance is one update per 15 s. This is the floor between
// writes; a change arriving inside the window is remembered and sent when it
// expires, so nothing is lost, it is only delayed.
#define DISCORD_MIN_INTERVAL_MS 15000
#define DISCORD_RETRY_MS        30000
#define DISCORD_PIPE_COUNT      10

#define OP_HANDSHAKE 0
#define OP_FRAME     1
#define OP_CLOSE     2

static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static bool   g_handshook = false;
static DWORD  g_lastTry  = 0;
static DWORD  g_lastSend = 0;
static bool   g_loggedUp = false;

static CRITICAL_SECTION g_lock;
static bool  g_lockReady = false;
static HANDLE g_thread = NULL;
static volatile LONG g_stop = 0;

// What we want Discord to be showing. Written by the game thread, read by the
// worker, both under the lock -- these are strings, so a torn read is not the
// harmless "one wrong tick" it would be for a float.
static char  g_wantDetails[128] = {0};
static char  g_wantState[128]   = {0};
static long  g_wantStart        = 0;    // unix seconds, 0 = no timer
static bool  g_wantActive       = false;
static bool  g_dirty            = false;

// What Discord was last told, so an unchanged tick costs nothing.
static char  g_sentDetails[128] = {0};
static char  g_sentState[128]   = {0};
static long  g_sentStart        = 0;
static bool  g_sentActive       = false;

static void Lock()   { if (g_lockReady) EnterCriticalSection(&g_lock); }
static void Unlock() { if (g_lockReady) LeaveCriticalSection(&g_lock); }

// ---------------------------------------------------------------- json

// Escapes into a JSON string body. Track titles are arbitrary text off
// someone's disk -- a quote or a backslash in an album name would otherwise
// produce malformed JSON and Discord would simply ignore the frame, which is
// exactly the kind of failure that looks like "it just does not work".
static void JsonEscape(const char* in, char* out, int cap)
{
    int o = 0;
    if (cap <= 0) return;
    for (const unsigned char* p = (const unsigned char*)in; *p && o < cap - 7; p++) {
        switch (*p) {
            case '"':  out[o++] = '\\'; out[o++] = '"';  break;
            case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
            case '\n': out[o++] = '\\'; out[o++] = 'n';  break;
            case '\r': out[o++] = '\\'; out[o++] = 'r';  break;
            case '\t': out[o++] = '\\'; out[o++] = 't';  break;
            default:
                if (*p < 0x20) {
                    // Control characters are illegal raw in JSON.
                    o += _snprintf_s(out + o, cap - o, _TRUNCATE, "\\u%04X", *p);
                } else {
                    out[o++] = (char)*p;
                }
        }
    }
    out[o] = 0;
}

// ---------------------------------------------------------------- pipe

static bool PipeWrite(int opcode, const char* payload)
{
    if (g_pipe == INVALID_HANDLE_VALUE) return false;

    const DWORD len = (DWORD)strlen(payload);
    char header[8];
    memcpy(header + 0, &opcode, 4);
    memcpy(header + 4, &len, 4);

    DWORD wrote = 0;
    if (!WriteFile(g_pipe, header, 8, &wrote, NULL) || wrote != 8) return false;
    if (len && (!WriteFile(g_pipe, payload, len, &wrote, NULL) || wrote != len)) return false;
    return true;
}

static void PipeClose()
{
    if (g_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
    g_handshook = false;
    // Forget what Discord was told: a new connection knows nothing.
    g_sentDetails[0] = g_sentState[0] = 0;
    g_sentStart = 0;
    g_sentActive = false;
}

// Drains whatever Discord has replied. We do not need to parse any of it -- the
// point is to stop the pipe filling up and blocking a later write.
static void PipeDrain()
{
    if (g_pipe == INVALID_HANDLE_VALUE) return;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(g_pipe, NULL, 0, NULL, &avail, NULL)) { PipeClose(); return; }
        if (avail == 0) return;
        char scratch[512];
        DWORD got = 0;
        const DWORD want = avail > sizeof(scratch) ? (DWORD)sizeof(scratch) : avail;
        if (!ReadFile(g_pipe, scratch, want, &got, NULL) || got == 0) { PipeClose(); return; }
    }
}

static bool PipeConnect()
{
    // Several Discord clients can be running (stable, PTB, canary); each takes
    // the next free pipe number, so try them in turn.
    for (int i = 0; i < DISCORD_PIPE_COUNT; i++) {
        char name[64];
        _snprintf_s(name, sizeof(name), _TRUNCATE, "\\\\.\\pipe\\discord-ipc-%d", i);

        HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;

        DWORD mode = PIPE_READMODE_BYTE;
        SetNamedPipeHandleState(h, &mode, NULL, NULL);
        g_pipe = h;

        char hello[128];
        _snprintf_s(hello, sizeof(hello), _TRUNCATE,
                    "{\"v\":1,\"client_id\":\"%s\"}", DISCORD_APP_ID);
        if (!PipeWrite(OP_HANDSHAKE, hello)) { PipeClose(); continue; }

        g_handshook = true;
        if (!g_loggedUp) {
            g_loggedUp = true;
            Log("discord: connected on discord-ipc-%d", i);
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- activity

static bool SendActivity()
{
    char details[128], state[128];
    long start;
    bool active;

    Lock();
    strncpy_s(details, sizeof(details), g_wantDetails, _TRUNCATE);
    strncpy_s(state,   sizeof(state),   g_wantState,   _TRUNCATE);
    start  = g_wantStart;
    active = g_wantActive;
    g_dirty = false;
    Unlock();

    // Nothing has changed since Discord was last told.
    if (active == g_sentActive && start == g_sentStart &&
        strcmp(details, g_sentDetails) == 0 && strcmp(state, g_sentState) == 0)
        return true;

    char payload[1024];
    if (!active) {
        // A null activity is how Rich Presence is cleared.
        _snprintf_s(payload, sizeof(payload), _TRUNCATE,
                    "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\","
                    "\"args\":{\"pid\":%lu,\"activity\":null}}",
                    (unsigned)GetTickCount(), (unsigned long)GetCurrentProcessId());
    } else {
        char eDetails[256], eState[256];
        JsonEscape(details, eDetails, sizeof(eDetails));
        JsonEscape(state,   eState,   sizeof(eState));

        char timestamps[64];
        timestamps[0] = 0;
        if (start > 0)
            _snprintf_s(timestamps, sizeof(timestamps), _TRUNCATE,
                        ",\"timestamps\":{\"start\":%ld}", start);

        // Discord will only display images it already hosts, uploaded to the
        // application as art assets and referenced by key. It cannot be handed
        // a file or a local path, which is why the album art we go to such
        // lengths to move around cannot appear here.
        char assets[160];
        assets[0] = 0;
        if (g_cfg.discordImage[0]) {
            char eKey[96];
            JsonEscape(g_cfg.discordImage, eKey, sizeof(eKey));
            _snprintf_s(assets, sizeof(assets), _TRUNCATE,
                        ",\"assets\":{\"large_image\":\"%s\",\"large_text\":\"BF42Radio\"}",
                        eKey);
        }

        _snprintf_s(payload, sizeof(payload), _TRUNCATE,
                    "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\","
                    "\"args\":{\"pid\":%lu,\"activity\":{"
                    "\"details\":\"%s\",\"state\":\"%s\"%s%s}}}",
                    (unsigned)GetTickCount(), (unsigned long)GetCurrentProcessId(),
                    eDetails, eState, timestamps, assets);
    }

    if (!PipeWrite(OP_FRAME, payload)) return false;

    strncpy_s(g_sentDetails, sizeof(g_sentDetails), details, _TRUNCATE);
    strncpy_s(g_sentState,   sizeof(g_sentState),   state,   _TRUNCATE);
    g_sentStart  = start;
    g_sentActive = active;
    return true;
}

// ---------------------------------------------------------------- worker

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
static DWORD DiscordWorkerBody();

static DWORD WINAPI DiscordWorker(LPVOID)
{
    __try { return DiscordWorkerBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("EXCEPTION 0x%08X on the Discord worker thread -- rich presence "
            "stops; the radio is unaffected", GetExceptionCode());
    }
    return 0;
}

static DWORD DiscordWorkerBody()
{
    while (!g_stop) {
        Sleep(500);

        const DWORD now = GetTickCount();

        if (g_pipe == INVALID_HANDLE_VALUE) {
            // Discord may not be running, and may never be. Retrying every half
            // second would be rude; every thirty seconds costs nothing.
            if (g_lastTry && (now - g_lastTry) < DISCORD_RETRY_MS) continue;
            g_lastTry = now;
            if (!PipeConnect()) continue;
        }

        PipeDrain();
        if (g_pipe == INVALID_HANDLE_VALUE) continue;   // drain noticed it died

        Lock();
        const bool dirty = g_dirty;
        Unlock();
        if (!dirty) continue;

        // The throttle. A change inside the window is not dropped -- g_dirty
        // stays set and it goes out when the window expires.
        if (g_lastSend && (now - g_lastSend) < DISCORD_MIN_INTERVAL_MS) continue;

        if (!SendActivity()) {
            Log("discord: write failed, reconnecting");
            PipeClose();
            continue;
        }
        g_lastSend = now;
    }

    if (g_pipe != INVALID_HANDLE_VALUE) {
        PipeWrite(OP_CLOSE, "{}");
        PipeClose();
    }
    return 0;
}

// ---------------------------------------------------------------- api

void Discord_Init()
{
    if (!g_cfg.discordEnabled) return;
    if (g_thread) return;

    if (!g_lockReady) {
        InitializeCriticalSection(&g_lock);
        g_lockReady = true;
    }
    InterlockedExchange(&g_stop, 0);

    DWORD tid = 0;
    g_thread = CreateThread(NULL, 0, DiscordWorker, NULL, 0, &tid);
    if (!g_thread) {
        Log("discord: worker thread would not start");
        return;
    }
    Log("discord: rich presence enabled (app %s)", DISCORD_APP_ID);
}

void Discord_Shutdown()
{
    if (!g_thread) return;
    InterlockedExchange(&g_stop, 1);
    WaitForSingleObject(g_thread, 2000);
    CloseHandle(g_thread);
    g_thread = NULL;
}

// Called from the radio tick. Cheap enough to call every time: it only marks
// the state dirty when something actually differs, and the worker does the
// talking.
void Discord_SetStatus(bool playing, const char* track, const char* vehicle,
                       double positionSec)
{
    if (!g_cfg.discordEnabled || !g_lockReady) return;

    char details[128], state[128];
    long start = 0;

    if (playing && track && *track) {
        _snprintf_s(details, sizeof(details), _TRUNCATE, "%s", track);
        if (vehicle && *vehicle)
            _snprintf_s(state, sizeof(state), _TRUNCATE, "in a %s", vehicle);
        else
            strncpy_s(state, sizeof(state), "on the radio", _TRUNCATE);

        // Discord renders "elapsed" from a wall-clock start, so the position in
        // the song has to be turned into when the song must have begun.
        start = (long)(time(NULL) - (long)positionSec);
    } else {
        details[0] = 0;
        state[0] = 0;
    }

    Lock();
    const bool active = playing && track && *track;
    // A one-second wobble in the derived start time is not a change worth
    // telling Discord about; without this the timer would resend constantly.
    const bool startMoved = (start > g_wantStart + 2) || (start < g_wantStart - 2);
    if (active != g_wantActive ||
        strcmp(details, g_wantDetails) != 0 ||
        strcmp(state,   g_wantState)   != 0 ||
        startMoved) {
        strncpy_s(g_wantDetails, sizeof(g_wantDetails), details, _TRUNCATE);
        strncpy_s(g_wantState,   sizeof(g_wantState),   state,   _TRUNCATE);
        g_wantStart  = start;
        g_wantActive = active;
        g_dirty = true;
    }
    Unlock();
}

// ---------------------------------------------------------------- self-test

// The escaper, which is the one piece that can silently break the feature: a
// quote or a backslash in an album title would produce malformed JSON, and
// Discord answers a bad frame by ignoring it. Nothing would appear and nothing
// would say why.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestDiscordEscape(
    const char* in, char* out, int cap)
{
    if (!in || !out || cap <= 0) return 0;
    JsonEscape(in, out, cap);
    return 1;
}
