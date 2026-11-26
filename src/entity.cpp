// Reading the player's vehicle straight out of the game.
//
// This is the same chain BF42Gauges walks, minus the engine component: a radio
// only needs to know whether you are in a vehicle and which one, and the engine
// lookup goes through 0x0045F3F0, which blind-dereferences [node+0x4C] and
// indirect-calls through it with no checks of its own. Leaving it out drops the
// riskiest call in the chain for a value we never read.
//
// Chain, all offsets taken from the stats routine at 0x00463FA7-0x00464122:
//
//   mgr      = *(void**)0x00971EAC
//   idVec    = *(void**)(mgr + LocalIdVecOffset) ; vector<int> of local player ids
//   id       = *(int*)idVec                    ; first entry
//   lookup   = *(void**)0x0095F8D4
//   entity   = lookup->vtbl[0x24](id)          ; the player
//   holder   = entity->vtbl[0x38]()            ; control object
//   xform    = holder->vtbl[0x3C]()            ; transform, position at +0x30
//
// Every hop is version-specific, so nothing here is trusted: the walk is made
// under SEH and the transform is checked for orthonormality before it is
// believed -- a resolved object whose +0x00 is not a rotation means the layout
// guess is wrong for this build.

#include "common.h"
#include <math.h>
#include <float.h>
#include <string.h>

typedef void* (__thiscall *Fn0_t)(void*);
typedef void* (__thiscall *Fn1_t)(void*, void*);

static bool g_enabled         = false;
static int  g_faults          = 0;
// Consecutive faults from the chain walk itself, when it was switched off,
// and how many times we have re-armed it. See CHAIN_FAULT_LIMIT.
static unsigned g_hardFaults = 0;
static DWORD    g_disabledAt = 0;
static int      g_rearmCount = 0;
static bool g_badMatrixLogged = false;
static int  g_liveLogged      = 0;
static DWORD g_lastTick       = 0;

static VehicleState g_state;

static inline void** VTable(void* obj) { return *(void***)obj; }
static inline void*  VSlot(void* obj, unsigned byteOffset)
{
    return VTable(obj)[byteOffset / 4];
}

// A cheap "is this a plausible heap object pointer" test. Full VirtualQuery per
// hop per tick would be wasteful; SEH catches whatever slips through.
static inline bool Plausible(const void* p)
{
    const ULONG_PTR v = (ULONG_PTR)p;
    return v > 0x10000 && v < 0x7FFF0000 && (v & 3) == 0;
}

// Which vtable slot holds getName. 5 in BF1942, 6 in Battlefield Vietnam, which
// inserted a virtual ahead of it. Measured from the executables: of the vtables
// carrying the thunk, 23 put it at slot 5 in BF1942 and 48 at slot 6 in BFV;
// confirmed in game.
//
// Seeded with this game's value so the very first resolve is right, but still
// re-derived if that ever fails to match -- a third build can move it again.
//
// The class id sits two slots below, in both games. That relationship is the
// durable fact: BFV shifted getName 5 -> 6 and the class id 3 -> 4 together.
static unsigned g_nameSlot = GAME_GETNAME_SLOT;

// Is that an ObjectTemplate? One of the first few vtable slots must be the
// unique `lea eax,[ecx+8]; ret` getName thunk, which is a strong enough test to
// pick one out of arbitrary memory: that byte sequence occurs exactly once in
// either executable.
//
// The thunk returns this+8, which is also what fixes the name's location -- so
// the string at tmpl+0x08 is not an assumption, it is what the thunk says.
static bool LooksLikeTemplate(void* tmpl, unsigned* outSlot)
{
    if (!Plausible(tmpl)) return false;
    void** tvt = *(void***)tmpl;
    if (!Plausible(tvt)) return false;

    void* thunk = (void*)g_cfg.getNameThunkAddress;
    if (g_nameSlot && tvt[g_nameSlot] == thunk) {
        if (outSlot) *outSlot = g_nameSlot;
        return true;
    }
    for (unsigned s = 3; s <= 12; s++) {
        if (tvt[s] != thunk) continue;
        if (outSlot) *outSlot = s;
        return true;
    }
    return false;
}

// Where the ObjectTemplate pointer sits inside an Object.
//
// 0x4C in BOTH games, as it turns out -- measured in Battlefield Vietnam, not
// assumed. It was the getName vtable slot above that moved, not this. The two
// failures looked identical from the outside (template comes back unrecognised,
// every object reports class 0, the radio decides you are never in a vehicle),
// which is exactly why this is discovered rather than declared: the search
// finds whichever of the two is actually wrong.
static unsigned g_tmplOff = GAME_TEMPLATE_OFFSET;

// Faults are contained HERE, deliberately, and this is not a detail.
//
// The search reads a few hundred bytes past the object, and on a short one that
// runs into unmapped memory. This is called from inside ResolveRaw's __try, so
// without its own handler that access violation unwinds the whole chain walk
// and the resolve fails -- every tick, for ever. That is exactly what happened:
// a walk that had been working turned into "no player yet after 300 ticks", and
// the only thing that had changed was this scan looking further than the old
// fixed read at +0x4C ever did.
//
// Scanning upward means a fault can only ever cut the search short past the
// point where the template would already have been found, so containing it here
// costs nothing and saves the walk.
static void* TemplateOf(void* obj)
{
    if (!Plausible(obj)) return NULL;

    void* found = NULL;
    unsigned foundOff = 0, foundSlot = 0;

    __try {
        if (g_tmplOff) {
            void* t = *(void**)((char*)obj + g_tmplOff);
            // A wrong offset that happened to work once should not be believed
            // for ever, so a miss falls through to a fresh search.
            if (LooksLikeTemplate(t, &foundSlot)) return t;
        }

        for (unsigned off = 0x08; off <= 0x200; off += 4) {
            void* t = *(void**)((char*)obj + off);
            if (!LooksLikeTemplate(t, &foundSlot)) continue;
            found    = t;
            foundOff = off;
            break;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        // Ran off the end of the object. Whatever was found before that stands.
    }

    if (found && (foundOff != g_tmplOff || foundSlot != g_nameSlot)) {
        Log("entity chain: ObjectTemplate at object+0x%02X, getName at vtable slot %u%s",
            foundOff, foundSlot, g_tmplOff ? " (moved)" : "");
        g_tmplOff  = foundOff;
        g_nameSlot = foundSlot;
    }
    return found;
}

// An object's ObjectTemplate class id, or 0 if it does not look like one.
// Slot 3 holds the class id and is read as DATA, never called -- it is
// _purecall in at least one vtable, and _purecall aborts in a way SEH cannot
// catch.
static unsigned ObjectClassId(void* obj)
{
    void* tmpl = TemplateOf(obj);
    if (!tmpl || g_nameSlot < 2) return 0;
    void** tvt = *(void***)tmpl;
    // Two slots before getName, in both games. That relationship is what makes
    // this survive the shift: BFV moved getName from 5 to 6 and the class id
    // moved from 3 to 4 with it.
    const unsigned char* th = (const unsigned char*)tvt[g_nameSlot - 2];
    if (!Plausible(th) || th[0] != 0xA1 || th[5] != 0xC3) return 0;
    return **(const unsigned**)(th + 1);
}

// Walks the chain. POD only -- no C++ objects, so __try is legal here.
static bool ResolveRaw(VehicleState* out)
{
    bool ok = false;
    __try {
        void* mgr = *(void**)g_cfg.playerMgrAddress;
        if (!Plausible(mgr)) return false;

        // The offset of this vector inside PlayerManager is per game: 0x228 in
        // BF1942, 0x244 in Battlefield Vietnam, which grew the struct. Getting
        // it wrong reads two unrelated pointers and the plausibility check
        // below throws the result away, so a bad value is quiet, not fatal.
        const unsigned vecOff = g_cfg.localIdVecOffset;
        void* idVecBegin = *(void**)((char*)mgr + vecOff);
        void* idVecEnd   = *(void**)((char*)mgr + vecOff + 4);
        if (!Plausible(idVecBegin) || idVecEnd <= idVecBegin) return false;

        const int id = *(int*)idVecBegin;

        void* lookup = *(void**)g_cfg.entityMgrAddress;
        if (!Plausible(lookup)) return false;

        Fn1_t getEntity = (Fn1_t)VSlot(lookup, 0x24);
        void* entity = getEntity(lookup, (void*)(ULONG_PTR)id);
        if (!Plausible(entity)) return false;

        Fn0_t getControl = (Fn0_t)VSlot(entity, 0x38);
        void* holder = getControl(entity);
        if (!Plausible(holder)) return false;

        // Refractor models every extra position in a vehicle as its own
        // PlayerControlObject parented under the vehicle body, and vtbl[0x38]
        // hands back the position you occupy rather than the vehicle root. A
        // tank gunner therefore reports class 0xC4C2 exactly like the driver --
        // what separates them is that the driver's object has no PCO above it.
        //   Object+0x4C template, +0x50 parent, +0x54 next sibling.
        void* root = holder;
        out->isDriver = false;
        if (ObjectClassId(holder) == BF_CLS_PLAYERCONTROL) {
            out->isDriver = true;
            // Parent sits one slot past the template in both games; whichever
            // offset the template turned out to be at, parent follows it.
            const unsigned parentOff = g_tmplOff ? g_tmplOff + 4 : 0x50;
            void* p = *(void**)((char*)holder + parentOff);
            for (int guard = 0; Plausible(p) && guard < 8; guard++) {
                if (ObjectClassId(p) == BF_CLS_PLAYERCONTROL) {
                    out->isDriver = false;   // something is driving this, not us
                    root = p;                // ...and that something is the vehicle
                }
                p = *(void**)((char*)p + parentOff);
            }
        }

        // Read the transform and the name from the vehicle body, never from the
        // seat: in a turret, holder->vtbl[0x3C]() is the TURRET's transform.
        Fn0_t getXform = (Fn0_t)VSlot(root, 0x3C);
        void* xform = getXform(root);
        if (!Plausible(xform)) return false;

        const float* m = (const float*)xform;
        for (int i = 0; i < 16; i++) {
            if (!_finite(m[i])) return false;
            out->matrix[i] = m[i];
        }

        out->entity  = entity;
        out->control = root;          // the vehicle body, not the seat we sit in
        out->name[0] = 0;
        out->clsId   = 0;

        // control->getTemplate()->getName(), exactly what the game itself does
        // at 0x004AA5E5 when it reports which vehicle you are in.
        //   Object::m_template  at the offset TemplateOf discovered
        //   ObjectTemplate name at tmpl + 0x08 -- fixed by the getName thunk
        //   itself, which is `lea eax,[ecx+8]; ret` (MSVC7 std::string, 0x1C)
        void* tmpl = TemplateOf(root);
        if (tmpl) {
            const char*    str = (const char*)tmpl + 0x08;
            const unsigned len = *(const unsigned*)(str + 0x14);   // _Mysize
            const unsigned cap = *(const unsigned*)(str + 0x18);   // _Myres
            const char*    s   = (cap < 16) ? (str + 4)            // inline SSO
                                            : *(const char**)(str + 4);
            if (len > 0 && len < 64 && Plausible(s)) {
                const unsigned n = (len < 63) ? len : 63;
                memcpy(out->name, s, n);
                out->name[n] = 0;
            }

            out->clsId = ObjectClassId(root);
        }
        out->x = m[12]; out->y = m[13]; out->z = m[14];   // +0x30/+0x34/+0x38

        ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

// The transform's three axis rows must be unit length and mutually
// perpendicular. If they are not, the offset guess is wrong for this build.
static bool TransformLooksSane(const float* m)
{
    for (int r = 0; r < 3; r++) {
        const float* a = m + r * 4;
        const float len = a[0]*a[0] + a[1]*a[1] + a[2]*a[2];
        if (!(len > 0.90f && len < 1.10f)) return false;
    }
    const float* r0 = m + 0;
    const float* r1 = m + 4;
    const float* r2 = m + 8;
    if (fabsf(r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2]) > 0.10f) return false;
    if (fabsf(r0[0]*r2[0] + r0[1]*r2[1] + r0[2]*r2[2]) > 0.10f) return false;
    if (fabsf(r1[0]*r2[0] + r1[1]*r2[1] + r1[2]*r2[2]) > 0.10f) return false;

    if (m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f) return false;
    if (fabsf(m[15] - 1.0f) > 1e-3f) return false;
    return true;
}

void Entity_Init()
{
    g_enabled         = g_cfg.useVehicleChain != 0;
    g_faults          = 0;
    g_hardFaults      = 0;
    g_disabledAt      = 0;
    g_rearmCount      = 0;
    g_badMatrixLogged = false;
    g_liveLogged      = 0;
    g_lastTick        = 0;
    memset(&g_state, 0, sizeof(g_state));
    Log("entity chain %s (playerMgr=0x%08X entityMgr=0x%08X getName=0x%08X idVec=+0x%X)",
        g_enabled ? "enabled" : "disabled",
        g_cfg.playerMgrAddress, g_cfg.entityMgrAddress, g_cfg.getNameThunkAddress,
        g_cfg.localIdVecOffset);
}

// Called from the render thread, which is the thread the game itself would call
// these methods on. Throttled to Config::tickMs: enter/exit is the only event a
// radio cares about, so there is no reason to walk the chain every frame.
// Stop walking the chain for the rest of the session.
//
// Called when the walk has faulted repeatedly, which means the addresses or the
// vtable slots are wrong for this executable. The radio is perfectly usable
// without it -- the song list, playback, the panels, networking and voice all
// work -- so this degrades rather than gives up.
void Entity_Disable()
{
    if (!g_enabled) return;
    g_enabled = false;
    g_state.valid = false;
    g_disabledAt = GetTickCount();
}

// How many walks IN A ROW may fault before we stop, and how long before trying
// again.
//
// Both numbers exist because the old rule -- three faults, ever, then off for
// the session -- could not tell a broken build from a bad moment, and a bad
// moment is the common case.
//
// Spawning is the bad moment. The engine swaps the player's control object, and
// for a few frames the pointers this walks are garbage. Three ticks at 100 ms
// land inside that window easily, and the radio was then dead for the rest of
// the session: no vehicle detection, no music, and a log line confidently
// blaming addresses that were perfectly correct. That is exactly what happened
// on Vietnam -- resolved as MultiPlayerFreeCamera, then the player spawned.
//
// Consecutive is the whole point: any successful walk resets the count, so a
// transient can never accumulate. A genuinely wrong build faults every single
// tick and still reaches the limit in two seconds.
#define CHAIN_FAULT_LIMIT   20
#define CHAIN_RETRY_MS   30000
#define CHAIN_RETRIES        4

static bool ChainRearm()
{
    if (g_enabled) return true;
    if (!g_disabledAt) return false;                 // off by config, not by faults
    if (g_rearmCount >= CHAIN_RETRIES) return false; // genuinely broken; stop nagging
    if ((GetTickCount() - g_disabledAt) < CHAIN_RETRY_MS) return false;

    g_rearmCount++;
    g_enabled    = true;
    g_hardFaults = 0;
    g_disabledAt = 0;
    Log("entity chain: trying again (attempt %d of %d) -- if that was a spawn "
        "or a map change rather than a bad build, it will simply work now",
        g_rearmCount, CHAIN_RETRIES);
    return true;
}

static void EntityUpdateInner();

void Entity_Update()
{
    if (!g_enabled && !ChainRearm()) { g_state.valid = false; return; }

    // The walk guards itself HERE, rather than leaving it to the frame tick.
    //
    // The frame tick's handler used to catch this, assume the chain was to
    // blame and switch it off -- an assumption that was true when the tick did
    // almost nothing, and quietly stopped being true as the tick grew. Owning
    // the guard means the count is the chain's own, the log names the chain
    // honestly, and a fault anywhere else in the tick can no longer disable it.
    __try {
        EntityUpdateInner();
        g_hardFaults = 0;          // a good walk clears the run
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_state.valid = false;
        if (++g_hardFaults <= 3)
            Log("EXCEPTION 0x%08X walking the vehicle chain (%u in a row)",
                GetExceptionCode(), g_hardFaults);
        if (g_hardFaults == CHAIN_FAULT_LIMIT) {
            Entity_Disable();
            Log("vehicle chain paused after %d consecutive faults. If the "
                "addresses are wrong for this build it will stay that way; if "
                "it was a spawn or a map change it recovers in %d seconds. "
                "Everything else keeps working; UseVehicleChain=0 silences it.",
                CHAIN_FAULT_LIMIT, CHAIN_RETRY_MS / 1000);
        }
    }
}

static void EntityUpdateInner()
{
    const DWORD now = GetTickCount();
    if (g_lastTick && (now - g_lastTick) < (DWORD)g_cfg.tickMs) return;
    g_lastTick = now;

    VehicleState s;
    memset(&s, 0, sizeof(s));

    if (!ResolveRaw(&s)) {
        // Not a fault as such: in menus, on loading screens and between rounds
        // there is simply no local player to resolve. Failing quietly and
        // retrying is the correct behaviour.
        g_state.valid = false;
        g_faults++;
        if (g_faults == 300)
            Log("entity chain: no player yet after %d ticks (menu/loading?) -- still retrying",
                g_faults);
        return;
    }

    if (!TransformLooksSane(s.matrix)) {
        if (!g_badMatrixLogged) {
            g_badMatrixLogged = true;
            Log("entity chain: object resolved but +0x00 is not a rotation matrix; "
                "position unreliable, enter/exit still usable");
        }
        s.hasOrientation = false;
    } else {
        s.hasOrientation = true;
    }

    g_faults = 0;
    s.valid = true;
    g_state = s;

    if (!g_liveLogged) {
        g_liveLogged = 1;
        Log("entity chain LIVE: pos=(%.1f, %.1f, %.1f) name=\"%s\" cls=0x%04X driver=%d "
            "(template at +0x%02X, getName slot %u)",
            s.x, s.y, s.z, s.name, s.clsId, (int)s.isDriver, g_tmplOff, g_nameSlot);
    }
}

// Is that object still a live vehicle with that name?
//
// Needed because a radio left playing in a vehicle you got out of has no other
// way to learn the vehicle is gone. BF1942 despawns unoccupied vehicles on a
// timer, and the music was outliving them: we froze the emitter at the last
// known position and never looked at the object again.
//
// This deliberately only READS, under SEH, through the same plausibility and
// getName-thunk checks the main walk uses. The object may already be freed, so
// a false "still alive" is possible if the allocator has handed the memory to
// something shaped similarly -- which is why the caller also has a timeout. A
// false "gone" merely stops the music slightly early.
bool Entity_ObjectAlive(void* obj, const char* expectName)
{
    if (!g_enabled || !Plausible(obj)) return false;

    bool alive = false;
    __try {
        void* tmpl = TemplateOf(obj);
        if (!tmpl) return false;

        if (ObjectClassId(obj) != BF_CLS_PLAYERCONTROL) return false;

        if (expectName && *expectName) {
            const char*    str = (const char*)tmpl + 0x08;
            const unsigned len = *(const unsigned*)(str + 0x14);
            const unsigned cap = *(const unsigned*)(str + 0x18);
            const char*    s   = (cap < 16) ? (str + 4) : *(const char**)(str + 4);
            if (len == 0 || len >= 64 || !Plausible(s)) return false;

            char name[64];
            const unsigned n = (len < 63) ? len : 63;
            memcpy(name, s, n);
            name[n] = 0;
            if (_stricmp(name, expectName) != 0) return false;
        }
        alive = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        alive = false;
    }
    return alive;
}

bool Entity_Get(VehicleState* out)
{
    if (!g_state.valid) return false;
    *out = g_state;
    return true;
}

// Injects a synthetic vehicle so test_host.exe can drive the whole radio state
// machine -- enter, exit, seat changes, group selection -- with no game running.
// The real chain cannot be exercised offline; everything downstream of it can.
extern "C" __declspec(dllexport) void BF42Radio_SelfTestInjectVehicle(
    unsigned clsId, const char* name, int isDriver)
{
    VehicleState s;
    memset(&s, 0, sizeof(s));
    s.clsId    = clsId;
    s.isDriver = isDriver != 0;
    s.control  = (void*)(ULONG_PTR)(0x10000000u + clsId);   // stable fake identity
    if (name) strncpy_s(s.name, sizeof(s.name), name, _TRUNCATE);
    s.matrix[0] = s.matrix[5] = s.matrix[10] = s.matrix[15] = 1.0f;
    s.hasOrientation = true;
    s.valid = true;
    g_state = s;
}

extern "C" __declspec(dllexport) void BF42Radio_SelfTestClearVehicle()
{
    memset(&g_state, 0, sizeof(g_state));
}

// The template probe, against an object that ends at a page boundary.
//
// This is the shape that broke it in the wild and that the existing vehicle
// tests could not see: their fake objects sit in the middle of the heap with
// plenty of readable slack after them, so a scan that runs 0x200 bytes past the
// end reads harmless garbage instead of faulting. Here the object deliberately
// sits at the end of a committed page with nothing mapped after it, so probing
// past it raises -- and if TemplateOf ever stops containing that itself, the
// exception escapes into the caller's __try and takes the whole chain walk down
// with it, silently, for ever.
//
// Returns the offset the template was found at, or a negative code.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestTemplateProbe(int placeTemplate, int nameSlot)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const SIZE_T pg = si.dwPageSize;

    char* base = (char*)VirtualAlloc(NULL, pg * 2, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return -1;
    if (!VirtualAlloc(base, pg, MEM_COMMIT, PAGE_READWRITE)) {
        VirtualFree(base, 0, MEM_RELEASE);
        return -2;                       // page 2 stays unmapped on purpose
    }

    // A convincing ObjectTemplate: vtable slot 5 is the getName thunk we match
    // on, slot 3 the `mov eax,[imm32]; ret` the class id is read out of.
    static unsigned      s_clsId = BF_CLS_PLAYERCONTROL;
    static unsigned char s_idThunk[6];
    static void*         s_tvt[16];
    static void*         s_tmpl[4];
    s_idThunk[0] = 0xA1;
    *(unsigned**)(s_idThunk + 1) = &s_clsId;
    s_idThunk[5] = 0xC3;
    // The slot getName lives in is per game -- 5 in BF1942, 6 in BFV -- and the
    // class id is always two slots ahead of it. Parameterised so the test proves
    // the discovery works rather than re-encoding one game's number.
    if (nameSlot < 3 || nameSlot > 12) return -5;
    memset(s_tvt, 0, sizeof(s_tvt));
    s_tvt[nameSlot - 2] = s_idThunk;
    s_tvt[nameSlot]     = (void*)g_cfg.getNameThunkAddress;
    s_tmpl[0] = s_tvt;

    // Right at the end of the mapped page: 0x40 bytes of object, then nothing.
    char* obj = base + pg - 0x40;
    memset(obj, 0, 0x40);
    if (placeTemplate) *(void**)(obj + 0x10) = s_tmpl;

    const unsigned savedOff  = g_tmplOff;
    const unsigned savedSlot = g_nameSlot;
    g_tmplOff = 0; g_nameSlot = 0;       // force a fresh search

    void* got = TemplateOf(obj);         // must not let the fault escape
    const int off  = (int)g_tmplOff;
    const int slot = (int)g_nameSlot;
    const unsigned cls = got ? ObjectClassId(obj) : 0;

    g_tmplOff = savedOff; g_nameSlot = savedSlot;
    VirtualFree(base, 0, MEM_RELEASE);

    if (!placeTemplate) return got ? -4 : 0;   // nothing to find, and it survived
    if (!got) return -3;
    if (slot != nameSlot) return -6;           // discovery found the wrong slot
    if (cls != BF_CLS_PLAYERCONTROL) return -7; // ...so the class id came out wrong
    return off;
}
