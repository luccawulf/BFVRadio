// Muting people.
//
// This system puts audio from strangers into your ears, and until now the only
// way to stop any of it was to turn the whole feature off. That is the gap
// between "works with friends" and "works on a public server": someone will
// leave an open microphone in a noisy room, or play something deliberately
// awful, and there has to be an answer smaller than quitting.
//
// Muting is by NAME, not by client id. Ids are random per session, so a mute
// keyed on one would evaporate the moment they reconnected -- which is exactly
// when you would want it to still be there. Names are what a person recognises
// and what survives a rejoin.
//
// Stored as a numbered list rather than one key per name, because names contain
// characters an .ini key cannot hold -- '=' most obviously, and BF1942 players
// use every bracket and pipe there is.

#include "common.h"
#include <stdio.h>
#include <string.h>

#define MUTE_MAX 64

// A level rather than a flag. Silencing someone is the extreme case; wanting
// them a bit quieter is the common one, and a boolean cannot say that.
// Level 0 IS mute, so everything that used to ask "are they muted" still works.
struct MuteEntry {
    char  name[24];
    float level;      // 0 = silent, 1 = normal
};

static MuteEntry g_muted[MUTE_MAX];
static int       g_muteCount = 0;

int Mute_Count() { return g_muteCount; }

const char* Mute_At(int index)
{
    return (index >= 0 && index < g_muteCount) ? g_muted[index].name : NULL;
}

static MuteEntry* Find(const char* name)
{
    if (!name || !*name) return NULL;
    for (int i = 0; i < g_muteCount; i++)
        if (_stricmp(g_muted[i].name, name) == 0) return &g_muted[i];
    return NULL;
}

// Anyone not in the list is simply at full volume; absence is the default
// rather than something that has to be stored.
float Mute_Level(const char* name)
{
    const MuteEntry* e = Find(name);
    return e ? e->level : 1.0f;
}

bool Mute_Is(const char* name)
{
    return Mute_Level(name) <= 0.001f;
}

static MuteEntry* Acquire(const char* name)
{
    MuteEntry* e = Find(name);
    if (e) return e;
    if (g_muteCount >= MUTE_MAX) {
        Log("mute: list is full (%d)", MUTE_MAX);
        return NULL;
    }
    e = &g_muted[g_muteCount++];
    strncpy_s(e->name, sizeof(e->name), name, _TRUNCATE);
    e->level = 1.0f;
    return e;
}

static void Forget(MuteEntry* e)
{
    const int i = (int)(e - g_muted);
    for (int j = i; j < g_muteCount - 1; j++) g_muted[j] = g_muted[j + 1];
    g_muteCount--;
}

void Mute_SetLevel(const char* name, float level)
{
    if (!name || !*name) return;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;

    // Full volume is the default, so a player back at 1.0 is dropped from the
    // list entirely rather than stored as a no-op.
    if (level >= 0.999f) {
        MuteEntry* e = Find(name);
        if (e) { Forget(e); Log("mute: %s back to normal", name); }
        return;
    }

    MuteEntry* e = Acquire(name);
    if (!e) return;
    e->level = level;
    if (level <= 0.001f) Log("mute: %s muted", name);
    else                 Log("mute: %s at %.0f%%", name, level * 100.0f);
}

// Returns the new state: true if they are now silent.
bool Mute_Toggle(const char* name)
{
    const bool nowMuted = !Mute_Is(name);
    Mute_SetLevel(name, nowMuted ? 0.0f : 1.0f);
    return nowMuted;
}

void Mute_Load()
{
    g_muteCount = 0;
    memset(g_muted, 0, sizeof(g_muted));

    for (int i = 0; i < MUTE_MAX; i++) {
        char key[16], val[96];
        _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", i + 1);
        GetPrivateProfileStringA("Muted", key, "", val, sizeof(val), ConfigIniPath());
        if (!val[0]) continue;

        // "<level> <name>" -- the level leads because a name can contain
        // anything at all, including spaces, and must be the tail.
        float level = 0.0f;
        const char* name = val;
        if (sscanf_s(val, "%f", &level) == 1) {
            const char* sp = strchr(val, ' ');
            name = sp ? sp + 1 : "";
        } else {
            level = 0.0f;               // an older list held bare names, all muted
        }
        if (!*name) continue;

        MuteEntry* e = &g_muted[g_muteCount++];
        strncpy_s(e->name, sizeof(e->name), name, _TRUNCATE);
        e->level = (level < 0.0f) ? 0.0f : (level > 1.0f ? 1.0f : level);
    }
    if (g_muteCount) Log("mute: %d name(s) loaded", g_muteCount);
}

void Mute_Save()
{
    // Clear the whole section first, or removing a name would leave its old
    // numbered key behind and it would come back on the next load.
    WritePrivateProfileStringA("Muted", NULL, NULL, ConfigIniPath());

    for (int i = 0; i < g_muteCount; i++) {
        char key[16], val[96];
        _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", i + 1);
        _snprintf_s(val, sizeof(val), _TRUNCATE, "%.2f %s",
                    g_muted[i].level, g_muted[i].name);
        WritePrivateProfileStringA("Muted", key, val, ConfigIniPath());
    }
    Log("mute: saved %d name(s)", g_muteCount);
}

// ---------------------------------------------------------------- self-test

extern "C" __declspec(dllexport) int BF42Radio_SelfTestMute(const char* name, int op)
{
    switch (op) {
        case 0: return Mute_Is(name) ? 1 : 0;
        case 1: return Mute_Toggle(name) ? 1 : 0;
        case 2: Mute_Save(); return g_muteCount;
        case 3: Mute_Load(); return g_muteCount;
        case 4: g_muteCount = 0; memset(g_muted, 0, sizeof(g_muted)); return 0;
        default: return -1;
    }
}

// Levels are floats, so they get their own entry point rather than being
// squeezed through an int return.
extern "C" __declspec(dllexport) float BF42Radio_SelfTestMuteLevel(
    const char* name, float set)
{
    if (set >= 0.0f) Mute_SetLevel(name, set);
    return Mute_Level(name);
}
