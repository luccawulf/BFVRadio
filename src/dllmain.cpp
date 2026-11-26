// BF42Radio -- an in-vehicle music radio for Battlefield 1942, in the spirit of
// the one Battlefield Vietnam has built into its exe.
//
// Loaded by a code cave at BF1942.exe's entry point (see patch_bf1942.py), so
// DllMain runs before the game's CRT is up. Keep it to the bare minimum the
// loader lock allows: read the .ini, scan a folder, patch the IAT (a pointer
// store). The audio device is deliberately NOT started here -- that spawns
// threads and loads drivers, neither of which is legal under the loader lock,
// so Radio_Tick() brings it up on the first rendered frame instead.

#include "common.h"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        InitPaths(hModule);
        LoadConfig();
        Entity_Init();
        Radio_Init();

        if (!InstallHooks())
            Log("hooks not installed -- the radio will never tick");
    }
    // No DLL_PROCESS_DETACH teardown on purpose. Stopping miniaudio means
    // joining its audio thread, and doing that under the loader lock while the
    // process is already exiting is a classic way to hang on quit.
    return TRUE;
}

// Called from the hooked EndScene, on the game's own render thread.
void Hooks_OnFrame()
{
    Radio_Tick();
}
