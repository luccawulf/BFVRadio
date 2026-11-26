// Getting a tick on the game's own thread, without a proxy DLL.
//
// The radio has to walk the vehicle chain, and that means calling virtual
// methods on live engine objects -- which must happen on the thread the game
// itself would call them on, not on a worker of ours. The render thread is that
// thread, so we ride the COM chain down to EndScene exactly as BF42Gauges does:
//
//   Direct3DCreate8/9  ->  hook IDirect3D::CreateDevice
//   CreateDevice       ->  hook IDirect3DDevice::EndScene and ::Reset
//
// Both games import their Direct3DCreate entry point statically, so we swap the
// IAT slot for our own thunk -- safe to do straight from DllMain, being nothing
// but a VirtualProtect and a pointer store. Only vtables are touched
// thereafter, so this works whichever d3d8/d3d9 DLL actually answers: the
// retail one, dgVoodoo2 or anything else.
//
// Both this and BF42Gauges may hook the same IAT slot. That is fine and order
// does not matter: whichever installs second captures the first's thunk as its
// "original" and the chain stays intact.
//
// The only thing that differs between the BF1942 and BFV builds is which entry
// point to hook and where the three methods sit in the vtable. D3D9 inserted
// GetSwapChain/GetNumberOfSwapChains and split the shader/FVF calls, which
// pushes everything after CreateDevice along; the numbers below are from the
// respective SDK headers and are the whole of the difference.

#include "common.h"
#include "gfx.h"
#include <string.h>

struct IDirect3DX;
struct IDirect3DDeviceX;

typedef IDirect3DX* (WINAPI *Direct3DCreateX_t)(UINT);
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(
    IDirect3DX*, UINT, DWORD, HWND, DWORD, void*, IDirect3DDeviceX**);
typedef HRESULT (STDMETHODCALLTYPE *EndScene_t)(IDirect3DDeviceX*);
typedef HRESULT (STDMETHODCALLTYPE *Reset_t)(IDirect3DDeviceX*, void*);

#if defined(BFR_D3D9)   // set by game.h from the BFR_GAME_* define
  #define BFR_D3D_DLL          "d3d9.dll"
  #define BFR_D3D_CREATE       "Direct3DCreate9"
  #define BFR_CREATEDEVICE_IDX 16   // IDirect3D9::CreateDevice
  #define BFR_RESET_IDX        16   // IDirect3DDevice9::Reset
  #define BFR_ENDSCENE_IDX     42   // IDirect3DDevice9::EndScene
#else
  #define BFR_D3D_DLL          "d3d8.dll"
  #define BFR_D3D_CREATE       "Direct3DCreate8"
  #define BFR_CREATEDEVICE_IDX 15   // IDirect3D8::CreateDevice
  #define BFR_RESET_IDX        14   // IDirect3DDevice8::Reset
  #define BFR_ENDSCENE_IDX     35   // IDirect3DDevice8::EndScene
#endif

static Direct3DCreateX_t g_realDirect3DCreate = NULL;
static CreateDevice_t    g_realCreateDevice   = NULL;
static DWORD g_tlsInHook    = TLS_OUT_OF_INDEXES;

// One entry per device vtable we have patched, holding that vtable's own
// originals so the right ones are called back. See HookDevice for why this is
// keyed on the vtable rather than on the device or on "have we done this yet".
struct VTHook {
    void**     vtbl;
    EndScene_t endScene;
    Reset_t    reset;
};
static VTHook g_hooked[8];
static int    g_hookedCount = 0;

static VTHook* FindHook(void** vtbl)
{
    for (int i = 0; i < g_hookedCount; i++)
        if (g_hooked[i].vtbl == vtbl) return &g_hooked[i];
    return NULL;
}

// Vtables of IDirect3D objects whose CreateDevice we have already patched.
static void* g_d3dPatched[8];
static int   g_d3dPatchedCount = 0;

// Which module a function pointer belongs to, for the log.
static void LogOwner(const char* what, void* fn)
{
    HMODULE m = NULL;
    char path[MAX_PATH];
    path[0] = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)fn, &m) && m) {
        GetModuleFileNameA(m, path, sizeof(path));
    }
    Log("   %s %p <- %s", what, fn, path[0] ? path : "(no module -- generated code)");
}

static void* PatchVTable(void* iface, int index, void* replacement)
{
    void** vtbl = *(void***)iface;
    DWORD old = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &old)) {
        Log("VirtualProtect failed on vtable[%d]", index);
        return NULL;
    }
    void* original = vtbl[index];
    vtbl[index] = replacement;
    VirtualProtect(&vtbl[index], sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[index], sizeof(void*));
    return original;
}

static void HookDevice(IDirect3DDeviceX* dev);

static HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDeviceX* dev)
{
    VTHook* h = FindHook(*(void***)dev);

    // Say so once. Everything the radio does per frame -- the overlay, the
    // hotkeys, the vehicle chain -- hangs off this call, so "did EndScene ever
    // fire" is the first thing worth knowing when none of them work.
    static bool s_first = true;
    if (s_first) {
        s_first = false;
        Log("EndScene live on device %p", dev);
    }

    // A wrapper that calls EndScene internally must not send us round twice.
    if (g_tlsInHook != TLS_OUT_OF_INDEXES && TlsGetValue(g_tlsInHook) == NULL) {
        TlsSetValue(g_tlsInHook, (LPVOID)1);

        // Guarded, and guarded separately, for two reasons.
        //
        // The re-entry flag below used to be cleared only on the success path.
        // If anything in here raised and the game's own top-level handler
        // swallowed it, the flag stayed set for the life of the thread and
        // every later frame skipped the whole block -- overlay, hotkeys and
        // vehicle chain gone at once, permanently, with the game still
        // rendering happily and not a word in the log. One bad frame must not
        // be able to do that.
        //
        // Two blocks rather than one because "the radio stopped" is not a
        // useful thing to be told: this way the log names which half faulted.
        static DWORD s_tickFaults = 0, s_drawFaults = 0;

        __try { Hooks_OnFrame(); }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            // Report, do not diagnose.
            //
            // This used to blame the vehicle chain and switch it off, on the
            // grounds that walking engine pointers was the only thing in here
            // that could fault. That was true once. The tick has since grown
            // playlists, loudness, streaming, artwork and a folder watcher, so
            // the guess became a way to disable a working chain because
            // something entirely different threw -- and the log would then
            // blame addresses that were correct.
            //
            // The chain now guards itself in Entity_Update and reports under
            // its own name. Anything reaching here is something else.
            if (++s_tickFaults <= 3)
                Log("EXCEPTION 0x%08X in the radio tick (fault %u) -- NOT the "
                    "vehicle chain, which guards and reports itself",
                    GetExceptionCode(), s_tickFaults);
        }

        __try { Overlay_OnEndScene((GfxDevice*)dev); }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            if (++s_drawFaults <= 3)
                Log("EXCEPTION 0x%08X in the overlay (fault %u)",
                    GetExceptionCode(), s_drawFaults);
        }

        TlsSetValue(g_tlsInHook, NULL);
    }
    if (!h) {
        // Should be impossible -- we only get called through a vtable we
        // patched -- but swallowing the frame instead of saying so would look
        // like the game rendering nothing for no reason.
        static bool s_warned = false;
        if (!s_warned) { s_warned = true; Log("EndScene on an unknown vtable %p", *(void***)dev); }
        return S_OK;
    }
    return h->endScene(dev);
}

// A Reset invalidates D3DPOOL_DEFAULT resources. Ours are MANAGED and survive,
// but the cached glyph textures are sized against the old back buffer, so they
// are dropped here and re-rendered at the new scale.
static HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDeviceX* dev, void* pp)
{
    VTHook* h = FindHook(*(void***)dev);
    Log("Reset on device %p (vtable %p)", dev, *(void***)dev);
    Overlay_OnDeviceLost();
    const HRESULT hr = h ? h->reset(dev, pp) : S_OK;
    // A wrapper is entitled to rebuild its vtable across a Reset, which would
    // quietly drop our patch. Putting it back costs one comparison.
    HookDevice(dev);
    return hr;
}

static void HookDevice(IDirect3DDeviceX* dev)
{
    if (!dev) return;

    // Patch per vtable, not per device.
    //
    // BF1942 creates Direct3D once and a device once, so hooking the first of
    // each was enough. Battlefield Vietnam calls Direct3DCreate9 TWICE -- the
    // first object is used to look at the hardware and then dropped, and the
    // device that actually renders comes from the second. Hooking only the
    // first meant EndScene never fired: no overlay, no hotkeys, and no vehicle
    // chain, all silently, because every one of those rides on that one call.
    //
    // Tracking vtables rather than devices also stops us patching the same
    // vtable twice -- devices from one d3d9.dll usually share one -- which
    // would capture our own thunk as "the original" and recurse forever.
    void** vtbl = *(void***)dev;

    // Ask the vtable, do not trust the bookkeeping.
    //
    // BFV gives every device its own heap-allocated vtable, and when it drops
    // the menu device to build the level one the allocator readily hands back
    // the same address. A remembered "we already patched this pointer" is then
    // a lie: the address matches but the memory behind it is a fresh, unpatched
    // vtable. Skipping on that basis is exactly how the overlay worked in the
    // menu and then went silent the moment a level loaded -- no error, no log,
    // the frames simply stopped arriving.
    //
    // So the test is whether the slot really still holds our thunk. That is
    // true whatever the heap has been doing.
    const bool live = (vtbl[BFR_ENDSCENE_IDX] == (void*)Hooked_EndScene);
    VTHook* h = FindHook(vtbl);
    if (live) {
        // Already ours. Returning here is not just an optimisation: capturing
        // the slot again would store our own thunk as "the original" and the
        // first frame would recurse until the stack ran out.
        if (!h) Log("device %p: vtable %p holds our thunk but is untracked", dev, vtbl);
        return;
    }

    if (!h) {
        if (g_hookedCount >= (int)(sizeof(g_hooked) / sizeof(g_hooked[0]))) {
            Log("device %p: vtable table full, not hooking", dev);
            return;
        }
        h = &g_hooked[g_hookedCount++];
    } else {
        Log("device %p: vtable %p was reused, re-hooking", dev, vtbl);
    }

    h->vtbl     = vtbl;
    h->endScene = (EndScene_t)vtbl[BFR_ENDSCENE_IDX];
    h->reset    = (Reset_t)   vtbl[BFR_RESET_IDX];
    if (!PatchVTable(dev, BFR_ENDSCENE_IDX, (void*)Hooked_EndScene)) return;
    PatchVTable(dev, BFR_RESET_IDX, (void*)Hooked_Reset);

    Log("device %p hooked (vtable %p, #%d): EndScene=%p Reset=%p",
        dev, vtbl, g_hookedCount, h->endScene, h->reset);

    // Who owns the function we are chaining to? If EndScene and Reset come out
    // of different modules, something else hooked EndScene before us -- and an
    // overlay that unhooks and re-hooks around a device change will restore the
    // pointer it saved, taking our patch with it. Naming the module turns "the
    // radio stopped in-level" into "this program did it".
    LogOwner("EndScene", (void*)h->endScene);
    LogOwner("Reset   ", (void*)h->reset);
}

static HRESULT STDMETHODCALLTYPE Hooked_CreateDevice(
    IDirect3DX* self, UINT adapter, DWORD devType, HWND hFocus,
    DWORD behavior, void* pp, IDirect3DDeviceX** ppDevice)
{
    HRESULT hr = g_realCreateDevice(self, adapter, devType, hFocus, behavior, pp, ppDevice);
    Log("CreateDevice(d3d=%p) -> hr=0x%08X device=%p", self, hr,
        (ppDevice && *ppDevice) ? (void*)*ppDevice : NULL);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice)
        HookDevice(*ppDevice);
    return hr;
}

static IDirect3DX* WINAPI Hooked_Direct3DCreate(UINT sdkVersion)
{
    IDirect3DX* d3d = g_realDirect3DCreate ? g_realDirect3DCreate(sdkVersion) : NULL;
    Log("%s(%u) -> %p", BFR_D3D_CREATE, sdkVersion, d3d);

    // Every object, not just the first: BFV makes a second one and renders from
    // it. Guarded on the vtable so the same one is never patched twice -- two
    // IDirect3D objects out of one DLL share a vtable, and patching it again
    // would capture our own thunk as the original.
    if (d3d) {
        void** vt = *(void***)d3d;
        bool seen = false;
        for (int i = 0; i < g_d3dPatchedCount; i++)
            if (g_d3dPatched[i] == (void*)vt) { seen = true; break; }

        if (!seen && g_d3dPatchedCount < (int)(sizeof(g_d3dPatched) / sizeof(g_d3dPatched[0]))) {
            g_realCreateDevice = (CreateDevice_t)vt[BFR_CREATEDEVICE_IDX];
            PatchVTable(d3d, BFR_CREATEDEVICE_IDX, (void*)Hooked_CreateDevice);
            g_d3dPatched[g_d3dPatchedCount++] = (void*)vt;
            Log("CreateDevice hooked on vtable %p (real=%p)", vt, g_realCreateDevice);
        }
    }
    return d3d;
}

// ---------------------------------------------------------------- IAT patch

// Swap one imported function pointer in the host module's IAT.
static bool HookImport(HMODULE module, const char* dllName, const char* funcName,
                       void* replacement, void** outOriginal)
{
    BYTE* base = (BYTE*)module;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;

    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress);
    for (; imp->Name; imp++) {
        const char* name = (const char*)(base + imp->Name);
        if (_stricmp(name, dllName) != 0) continue;

        // OriginalFirstThunk keeps the names; FirstThunk is the live IAT.
        IMAGE_THUNK_DATA* orig = imp->OriginalFirstThunk
                               ? (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk)
                               : (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);

        for (; orig->u1.AddressOfData; orig++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + orig->u1.AddressOfData);
            if (_stricmp((const char*)ibn->Name, funcName) != 0) continue;

            // Never capture our own thunk.
            //
            // The IAT holds whatever was there LAST time, and if that is
            // already our replacement then reading it as "the original" makes
            // the thunk call itself. Not a subtle failure: the game recurses
            // on the first call and dies of stack exhaustion.
            //
            // This crashed BF1942. Switching "Hear other players" off and on
            // again ran Net_Init a second time, which re-hooked sendto and
            // stored Hooked_sendto as the original. The log named it plainly --
            // the same slot reported two different originals, one a system
            // address and one inside this DLL -- but by then the stack was
            // already gone.
            //
            // The device-vtable hook further down learned this the hard way and
            // asks the slot rather than trusting its own bookkeeping. The same
            // rule belongs here. Returning false leaves the caller's existing
            // original untouched, which is exactly what it should keep.
            if ((void*)iat->u1.Function == replacement) {
                Log("IAT hook: %s!%s is already ours (slot=%p) -- left alone",
                    dllName, funcName, &iat->u1.Function);
                return false;
            }

            DWORD oldProt = 0;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt))
                return false;
            if (outOriginal) *outOriginal = (void*)iat->u1.Function;
            iat->u1.Function = (ULONG_PTR)replacement;
            VirtualProtect(&iat->u1.Function, sizeof(void*), oldProt, &oldProt);

            Log("IAT hook: %s!%s slot=%p original=%p",
                dllName, funcName, &iat->u1.Function, outOriginal ? *outOriginal : NULL);
            return true;
        }
    }
    return false;
}

// BF1942 imports every WSOCK32 call by ordinal -- its import table holds no
// names for them at all -- so matching has to walk the same thunks looking at
// the ordinal number instead of chasing a name pointer.
bool HookImportOrdinal(HMODULE module, const char* dllName, unsigned ordinal,
                       void* replacement, void** outOriginal)
{
    BYTE* base = (BYTE*)module;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;

    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress);
    for (; imp->Name; imp++) {
        const char* name = (const char*)(base + imp->Name);
        if (_stricmp(name, dllName) != 0) continue;

        IMAGE_THUNK_DATA* orig = imp->OriginalFirstThunk
                               ? (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk)
                               : (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);

        for (; orig->u1.AddressOfData; orig++, iat++) {
            if (!IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
            if (IMAGE_ORDINAL(orig->u1.Ordinal) != ordinal) continue;

            // Never capture our own thunk -- see the identical guard in
            // HookImport above. This is the one that actually crashed the game.
            if ((void*)iat->u1.Function == replacement) {
                Log("IAT hook: %s#%u is already ours (slot=%p) -- left alone",
                    dllName, ordinal, &iat->u1.Function);
                return false;
            }

            DWORD oldProt = 0;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt))
                return false;
            if (outOriginal) *outOriginal = (void*)iat->u1.Function;
            iat->u1.Function = (ULONG_PTR)replacement;
            VirtualProtect(&iat->u1.Function, sizeof(void*), oldProt, &oldProt);

            Log("IAT hook: %s#%u slot=%p original=%p",
                dllName, ordinal, &iat->u1.Function, outOriginal ? *outOriginal : NULL);
            return true;
        }
    }
    return false;
}


// Our patch is not ours to keep.
//
// Battlefield Vietnam's device vtable is heap-allocated and, on this machine,
// EndScene was already hooked by another injected overlay before we got there
// -- its original lives in a different module from Reset's. An overlay that
// unhooks and re-hooks around a device change puts back the pointer IT saved,
// which quietly removes ours. That is what killed the radio the moment a level
// loaded: no Reset, no CreateDevice, no exception, just our thunk gone from the
// slot and no way to notice, because noticing required the very call we had
// just lost.
//
// So stop assuming. This checks many times a second that the slot still holds
// our thunk and puts it back if not, capturing whatever displaced us as the new
// original so the chain stays intact. It runs on its own thread precisely
// because it must not depend on being called from the render loop.
static volatile LONG g_watchdogStop = 0;

static DWORD WINAPI HookWatchdog(LPVOID)
{
    while (!g_watchdogStop) {
        Sleep(75);   // the gap between losing the hook and noticing
        for (int i = 0; i < g_hookedCount; i++) {
            VTHook* h = &g_hooked[i];
            void**  vt = h->vtbl;
            if (!vt) continue;

            // The device may have been destroyed and its vtable freed under us.
            void* cur = NULL;
            __try { cur = vt[BFR_ENDSCENE_IDX]; }
            __except (EXCEPTION_EXECUTE_HANDLER) { continue; }

            if (cur == (void*)Hooked_EndScene) continue;   // still ours

            // Someone replaced it. Chain to them rather than to the pointer we
            // captured originally, or their work would be skipped.
            __try {
                DWORD old = 0;
                if (VirtualProtect(&vt[BFR_ENDSCENE_IDX], sizeof(void*), PAGE_READWRITE, &old)) {
                    h->endScene = (EndScene_t)cur;
                    vt[BFR_ENDSCENE_IDX] = (void*)Hooked_EndScene;
                    VirtualProtect(&vt[BFR_ENDSCENE_IDX], sizeof(void*), old, &old);
                    FlushInstructionCache(GetCurrentProcess(),
                                          &vt[BFR_ENDSCENE_IDX], sizeof(void*));
                    static DWORD s_said = 0;
                    if (++s_said <= 5)
                        Log("watchdog: EndScene had been replaced by %p -- re-hooked "
                            "(vtable %p)", cur, vt);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { }
        }
    }
    return 0;
}

bool InstallHooks()
{
    g_tlsInHook = TlsAlloc();

    HMODULE exe = GetModuleHandleA(NULL);
    void* original = NULL;
    if (!HookImport(exe, BFR_D3D_DLL, BFR_D3D_CREATE, (void*)Hooked_Direct3DCreate, &original)) {
        Log("ERROR: could not find %s!%s in the import table -- wrong build for this game?",
            BFR_D3D_DLL, BFR_D3D_CREATE);
        return false;
    }
    g_realDirect3DCreate = (Direct3DCreateX_t)original;
    Log("hooks: %s backend", Gfx_BackendName());

    DWORD tid = 0;
    HANDLE t = CreateThread(NULL, 0, HookWatchdog, NULL, 0, &tid);
    if (t) CloseHandle(t);
    else Log("hooks: watchdog thread could not start -- a lost hook will stay lost");
    return true;
}

// Exercises the import-table walker and puts the original pointer straight
// back, so test_host.exe can prove the IAT logic with no d3d8 device in sight.
// Re-hooking an import we already own must be refused, and must not overwrite
// the caller's idea of the original.
//
// The existing walk test could not catch this: it hooks with a dummy and then
// restores the real address, so it never asks for the same replacement twice --
// which is precisely the case that crashed the game.
//
// Returns 1 on success, or a negative code naming the step that failed.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestImportRehook(
    const char* dllName, const char* funcName)
{
    HMODULE exe = GetModuleHandleA(NULL);
    void* real = NULL;
    void* dummy = (void*)0xDEADBEEF;

    if (!HookImport(exe, dllName, funcName, dummy, &real)) return -1;
    if (!real || real == dummy) return -2;

    // Ask for the same replacement again. It must refuse...
    void* sentinel = (void*)0x1234;
    void* captured = sentinel;
    const bool second = HookImport(exe, dllName, funcName, dummy, &captured);

    // ...and put the real one back whatever happened, so a failure here does
    // not leave the host's import table pointing at 0xDEADBEEF.
    void* back = NULL;
    const bool restored = HookImport(exe, dllName, funcName, real, &back);

    if (second)              return -3;   // it re-hooked instead of refusing
    if (captured != sentinel) return -4;  // it clobbered the caller's original
    if (!restored)           return -5;
    if (back != dummy)       return -6;   // the slot was not what we left
    return 1;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestImportWalk(
    const char* dllName, const char* funcName)
{
    HMODULE exe = GetModuleHandleA(NULL);
    void* original = NULL;
    void* dummy = (void*)0xDEADBEEF;

    if (!HookImport(exe, dllName, funcName, dummy, &original)) return 0;
    if (!original) return 0;

    void* back = NULL;
    if (!HookImport(exe, dllName, funcName, original, &back)) return 0;
    return (back == dummy) ? 1 : 0;
}
