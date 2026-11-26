// MumbleLink: publishing where the player is, so Mumble can do positional
// audio for people who already live there.
//
// This is the mechanism the old third-party BF1942 Mumble plugins used, and it
// is worth being clear about which half of the problem it solves. Mumble does
// the capture, the codec, the transport and the mixing; the plugin's entire job
// was finding the player's position and orientation in the game's memory --
// which is exactly the part we already have from the vehicle chain. So emitting
// this costs almost nothing and gives anyone whose clan is already on Mumble
// positional audio in BF1942, without touching our own voice chat.
//
// The contract, from Mumble's own documentation:
//   * a shared-memory block named "MumbleLink", version 2
//   * uiTick must CHANGE every update or Mumble decides the link is dead
//   * 1 unit = 1 metre, in a LEFT-handed system: X right, Y up, Z front
//   * two users only hear each other positionally if their `context` matches
//     byte for byte -- which is how Mumble keeps separate servers separate
//
// That coordinate note is a happy accident: BF1942 is left-handed with Y up and
// world units of roughly a metre, so it maps straight across. The Z negation
// miniaudio needs is exactly the conversion Mumble does NOT want.

#include "common.h"
#include <stdio.h>
#include <string.h>

#pragma pack(push, 4)
struct LinkedMem {
    unsigned int  uiVersion;
    unsigned int  uiTick;
    float         fAvatarPosition[3];
    float         fAvatarFront[3];
    float         fAvatarTop[3];
    wchar_t       name[256];
    float         fCameraPosition[3];
    float         fCameraFront[3];
    float         fCameraTop[3];
    wchar_t       identity[256];
    unsigned int  context_len;
    unsigned char context[256];
    wchar_t       description[2048];
};
#pragma pack(pop)

static HANDLE     g_map = NULL;
static LinkedMem* g_lm  = NULL;
static bool       g_announced = false;
static unsigned   g_lastContextRoom = 0;

bool Mumble_IsUp() { return g_lm != NULL; }

void Mumble_Shutdown()
{
    if (g_lm)  { UnmapViewOfFile(g_lm); g_lm = NULL; }
    if (g_map) { CloseHandle(g_map);    g_map = NULL; }
    g_announced = false;
}

bool Mumble_Init()
{
    if (g_lm) return true;
    if (!g_cfg.mumbleEnabled) return false;

    // Created rather than merely opened: whichever of us starts first makes it,
    // and Mumble is perfectly happy to attach afterwards.
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                               0, sizeof(LinkedMem), L"MumbleLink");
    if (!g_map) {
        Log("mumble: could not create the MumbleLink mapping (%lu)", GetLastError());
        return false;
    }

    g_lm = (LinkedMem*)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LinkedMem));
    if (!g_lm) {
        Log("mumble: could not map MumbleLink (%lu)", GetLastError());
        CloseHandle(g_map);
        g_map = NULL;
        return false;
    }

    Log("mumble: MumbleLink published (%d bytes)", (int)sizeof(LinkedMem));
    return true;
}

static void SetWide(wchar_t* dst, int cap, const char* src)
{
    if (cap <= 0) return;
    dst[0] = 0;
    if (!src || !*src) return;
    MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cap);
    dst[cap - 1] = 0;
}

// Called every time the spatial state updates. `front` and `top` come straight
// off the vehicle transform's rows.
void Mumble_Update(const float* pos, const float* front, const float* top,
                   const char* playerName, unsigned roomId)
{
    if (!g_lm || !pos || !front || !top) return;

    // Identity and the two long strings only change when they change; writing
    // 4 KB of wide characters every frame would be silly.
    if (!g_announced) {
        g_lm->uiVersion = 2;
        SetWide(g_lm->name, 256, "Battlefield 1942");
        SetWide(g_lm->description, 2048,
                "Battlefield 1942 positional audio, published by BF42Radio.");
        g_announced = true;
    }

    // Identity is how Mumble tells players apart; the name is enough here.
    static char lastName[64] = {0};
    if (playerName && strcmp(lastName, playerName) != 0) {
        strncpy_s(lastName, sizeof(lastName), playerName, _TRUNCATE);
        SetWide(g_lm->identity, 256, playerName);
    }

    // Context scopes positional audio to one game server, exactly as our own
    // roomId does. Mumble compares it as raw bytes, so a tag plus the room is
    // enough -- and it means two BF1942 servers sharing a Mumble instance do
    // not bleed into each other.
    if (roomId != g_lastContextRoom) {
        g_lastContextRoom = roomId;
        memset(g_lm->context, 0, sizeof(g_lm->context));
        memcpy(g_lm->context, "BF42", 4);
        memcpy(g_lm->context + 4, &roomId, sizeof(roomId));
        g_lm->context_len = 8;
    }

    // Straight across: BF1942 is left-handed with Y up and metre-ish units,
    // which is what Mumble asks for.
    for (int i = 0; i < 3; i++) {
        g_lm->fAvatarPosition[i] = pos[i];
        g_lm->fAvatarFront[i]    = front[i];
        g_lm->fAvatarTop[i]      = top[i];
        // We do not hook the view matrix here, and Mumble is content with the
        // camera sitting on the avatar -- it only affects your own perspective,
        // not where anyone else is heard.
        g_lm->fCameraPosition[i] = pos[i];
        g_lm->fCameraFront[i]    = front[i];
        g_lm->fCameraTop[i]      = top[i];
    }

    // Last, and it must change: Mumble treats a static tick as a dead link and
    // stops applying positional audio.
    g_lm->uiTick++;
}

// ---------------------------------------------------------------- self-test

// Opens the published block the way Mumble would and checks what is in it.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestMumble(
    float* outPos, float* outFront, unsigned* outTick, unsigned* outContextLen)
{
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, L"MumbleLink");
    if (!h) return -1;

    LinkedMem* lm = (LinkedMem*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(LinkedMem));
    if (!lm) { CloseHandle(h); return -2; }

    const int version = (int)lm->uiVersion;
    if (outPos)   { outPos[0] = lm->fAvatarPosition[0];
                    outPos[1] = lm->fAvatarPosition[1];
                    outPos[2] = lm->fAvatarPosition[2]; }
    if (outFront) { outFront[0] = lm->fAvatarFront[0];
                    outFront[1] = lm->fAvatarFront[1];
                    outFront[2] = lm->fAvatarFront[2]; }
    if (outTick)       *outTick = lm->uiTick;
    if (outContextLen) *outContextLen = lm->context_len;

    UnmapViewOfFile(lm);
    CloseHandle(h);
    return version;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestMumblePush(
    float x, float y, float z, unsigned roomId)
{
    g_cfg.mumbleEnabled = 1;
    if (!Mumble_Init()) return 0;

    const float pos[3]   = { x, y, z };
    const float front[3] = { 0.0f, 0.0f, 1.0f };
    const float top[3]   = { 0.0f, 1.0f, 0.0f };
    Mumble_Update(pos, front, top, "Tester", roomId);
    return 1;
}
