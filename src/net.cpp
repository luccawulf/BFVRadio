// Talking to the other clients, without touching the game's own protocol.
//
// BF1942's netcode is fixed-rate state replication, and bf1942_lnxded has no
// music system in it at all -- not one string. Injecting a new message type
// would mean patching the server and risking every vanilla client on it. So the
// radio runs a side channel instead: a small relay daemon beside the game
// server, our own UDP socket, and the game binary left entirely alone.
//
// Finding the relay with no configuration:
//
//   BF1942 imports every socket call from WSOCK32 BY ORDINAL -- #20 is sendto --
//   so hooking that one slot shows us every packet the game sends. The address
//   it talks to most is the server we are connected to. From there the relay is
//   the same host on a derived port, which makes "which server am I on" the
//   room key for free and needs nothing in the .ini.
//
// What goes on the wire is a content hash and a world position, never audio and
// never a filename. See protocol.h for why that is the whole trick.

#include "common.h"
#include "protocol.h"
#include <winsock2.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#pragma comment(lib, "ws2_32.lib")

#define REMOTE_MAX 16

typedef int (WSAAPI *sendto_t)(SOCKET, const char*, int, int,
                               const struct sockaddr*, int);

static sendto_t g_realSendto = NULL;
// Installed once and never removed -- see the note in Net_Init. Deliberately
// NOT cleared by Net_Shutdown: the thunk stays in the game's import table, so
// forgetting we own it is what caused the double-hook in the first place.
static bool     g_sendtoHooked = false;

// Traffic seen by the sendto hook. Written from the game's network thread and
// read from the render thread, so it is deliberately just two aligned 32-bit
// words plus a counter -- a torn read costs one wrong guess for one tick, and a
// lock on the game's send path would be far worse.
static volatile LONG g_seenAddr  = 0;      // network byte order
static volatile LONG g_seenPort  = 0;      // network byte order
static volatile LONG g_seenCount = 0;

// The peer that might be replacing the one above.
//
// The latch used to be permanent: once g_seenCount passed 8 the adopt branch
// was dead and nothing anywhere reset it, so leaving a server and joining
// another left the radio talking to the FIRST one for the rest of the process.
// Since v9 that failure asserts its own health -- the old relay answers our
// HELLO, so Net_RelayAcked() is true, the encoder opens, and we upload music to
// a server we are no longer on while hearing nobody on the one we are.
//
// Promotion needs the newcomer to be busy AND the incumbent to have gone
// completely silent, which is what separates "changed server" from the
// background chatter of a master-server ping. BF1942 talks to the server it is
// connected to many times a second, so an incumbent that sends nothing at all
// across sixteen packets to somebody else is not the server we are on.
static volatile LONG g_candAddr   = 0;
static volatile LONG g_candPort   = 0;
static volatile LONG g_candHits   = 0;
static volatile LONG g_candSeenAt = 0;     // g_seenCount when this one appeared
static volatile LONG g_relatched  = 0;     // Net_Tick picks this up
#define NET_RELATCH_HITS 16

static SOCKET       g_sock = INVALID_SOCKET;
static sockaddr_in  g_relay;
static bool         g_up        = false;
static bool         g_haveRelay = false;
static unsigned     g_clientId  = 0;
static unsigned     g_roomId    = 0;
static char         g_serverText[128] = {0};
// Something the player needs to know that they cannot otherwise see. Sticky
// once set: a version mismatch does not get better on its own.
static char         g_alert[160] = {0};

const char* Net_AlertText() { return g_alert; }
static DWORD        g_lastSend  = 0;
static DWORD        g_lastHello = 0;
// When the relay last answered a HELLO, and how many others it said are here.
// See Net_RelayAcked for why both are needed.
static DWORD        g_ackAt      = 0;
static DWORD        g_firstHello = 0;
static int          g_others     = 0;
static bool         g_everAcked  = false;
static bool         g_warnedDeaf = false;
// Whether we gave up on the server's own relay and went to the public one.
static bool         g_usingFallback = false;

// How long the server's own relay gets before we stop waiting.
//
// The same six seconds the "nobody answered" warning already used, because it
// is the same judgement: HELLO goes out twice a second, so twelve unanswered in
// a row is not a slow relay, it is no relay. Long enough that a bad moment on
// the wire cannot trigger it, short enough that nobody notices the wait.
#define NET_FALLBACK_AFTER_MS 6000
static float        g_listenerPos[3] = {0, 0, 0};
static bool         g_havePos        = false;  // are those coordinates real?

// A radio that has just stopped still has to say so, or listeners would hold
// the last thing they heard forever. Silence is otherwise not transmitted at
// all -- see Net_PublishState.
static int          g_trailingStops = 0;
#define NET_TRAILING_STOPS 3

static RemoteRadio g_remote[REMOTE_MAX];

// ---------------------------------------------------------------- the hook

// Has a challenger earned the latch?
//
// Pure, so the rule can be asserted rather than reasoned about. Both terms say
// the same thing from two directions: candHits is an uninterrupted run of
// packets to the challenger, and `seenNow == seenAtCand` confirms the incumbent
// sent nothing during it. The caller resets BOTH the moment the incumbent
// speaks, which is what keeps them honest -- see Hooked_sendto.
bool Net_ShouldRelatch(long seenNow, long seenAtCand, long candHits)
{
    return candHits >= NET_RELATCH_HITS && seenNow == seenAtCand;
}

static int WSAAPI Hooked_sendto(SOCKET s, const char* buf, int len, int flags,
                                const struct sockaddr* to, int tolen)
{
    if (to && tolen >= (int)sizeof(sockaddr_in) && to->sa_family == AF_INET) {
        const sockaddr_in* a = (const sockaddr_in*)to;
        // Ignore broadcast and loopback: LAN discovery and the local GameSpy
        // helper both use sendto and neither is the server we are playing on.
        const unsigned long ip = a->sin_addr.s_addr;
        if (ip != INADDR_BROADCAST && (ip & 0xFF) != 127) {
            if ((LONG)ip == g_seenAddr && (LONG)a->sin_port == g_seenPort) {
                InterlockedIncrement(&g_seenCount);
                // Any traffic to the server we are ON ends the challenger's run.
                //
                // The baseline used to be recorded once, when the challenger
                // first appeared, and never touched again -- so a SINGLE stray
                // packet to the old server left seenNow permanently ahead of it
                // and the switch could never happen, however much traffic the
                // new server got. Only a third address appearing would clear
                // it. That is the "works after a restart, not on the first try"
                // report: a fresh launch takes the adopt branch below and is
                // fine, while switching servers mid-session could stick in the
                // old room with nobody able to hear you.
                //
                // Re-baselining here makes candHits mean what it always should
                // have: an UNINTERRUPTED run of packets to the challenger.
                InterlockedExchange(&g_candHits, 0);
                InterlockedExchange(&g_candSeenAt, g_seenCount);
            } else if (g_seenCount < 8) {
                // Not yet confident; adopt the newcomer and start counting again.
                InterlockedExchange(&g_seenAddr, (LONG)ip);
                InterlockedExchange(&g_seenPort, (LONG)a->sin_port);
                InterlockedExchange(&g_seenCount, 1);
            } else if ((LONG)ip == g_candAddr && (LONG)a->sin_port == g_candPort) {
                if (Net_ShouldRelatch(g_seenCount, g_candSeenAt,
                                      InterlockedIncrement(&g_candHits))) {
                    InterlockedExchange(&g_seenAddr, (LONG)ip);
                    InterlockedExchange(&g_seenPort, (LONG)a->sin_port);
                    InterlockedExchange(&g_seenCount, NET_RELATCH_HITS);
                    InterlockedExchange(&g_candHits, 0);
                    // Read on the render thread; everything that has to be torn
                    // down belongs to it and must not be touched from here.
                    InterlockedExchange(&g_relatched, 1);
                }
            } else {
                // A different peer again -- start the challenge over.
                InterlockedExchange(&g_candAddr, (LONG)ip);
                InterlockedExchange(&g_candPort, (LONG)a->sin_port);
                InterlockedExchange(&g_candHits, 1);
                InterlockedExchange(&g_candSeenAt, g_seenCount);
            }
        }
    }
    return g_realSendto(s, buf, len, flags, to, tolen);
}

bool Net_HasServer() { return g_seenCount >= 8; }
unsigned Net_RoomId() { return g_roomId; }
const char* Net_ServerText() { return g_serverText; }
bool Net_IsUp() { return g_up && g_haveRelay; }

// "Is the socket open", as opposed to Net_IsUp's "open AND we know where the
// relay is". The two are different for most of a session -- the relay is not
// known until the game's own traffic reveals which server we are on -- so a
// caller asking "do I need to start networking?" must use this one. Asking
// Net_IsUp would answer "no" for minutes and restart the socket every frame.
bool Net_IsStarted() { return g_up; }

// The real sendto we call through. Exposed so a test can assert it survives a
// networking off/on cycle: when it did not, it pointed at our own thunk and the
// game recursed to death on the next packet.
void* Net_RealSendto() { return (void*)g_realSendto; }

// "Is anything actually there?"
//
// The relay's address is DERIVED -- the game server's port plus an offset --
// and was never verified, so a server with no relay looked exactly like a
// server with a quiet one. Having computed an address counted as being
// connected, and a client on a vanilla server duly encoded Opus and fired
// ~155 kbps at a port with nothing behind it for as long as it played.
//
// So the relay now answers HELLO, and this is that answer having arrived
// recently. Recently rather than ever, because a relay that stops has no way of
// telling us: UDP reports nothing, the socket stays perfectly healthy, and the
// only evidence is the silence. HELLO goes out twice a second, so four seconds
// is eight missed replies -- long enough not to flap on a bad moment.
#define NET_ACK_STALE_MS 4000
bool Net_RelayAcked()
{
    return g_up && g_haveRelay && g_ackAt != 0 &&
           (GetTickCount() - g_ackAt) < NET_ACK_STALE_MS;
}

// How many others share the room, as counted by the relay. It is the relay that
// counts because we cannot: HELLO is never forwarded, so a listener who is not
// themselves playing music is invisible to every other client -- and those
// listeners are exactly the people the feature exists for.
int Net_RelayOthers() { return Net_RelayAcked() ? g_others : 0; }

// The whole point of the above: is there any reason to encode and send audio?
bool Net_ShouldStream() { return Net_RelayAcked() && g_others > 0; }

bool Net_UsingFallback() { return g_usingFallback; }

// The .ini was re-read, so anything we concluded from it is stale.
//
// Specifically: once we have said "no relay here, and no FallbackHost set", the
// warning latch stops us ever looking again. That is right for a session and
// wrong the moment somebody adds a FallbackHost and presses reload -- which is
// exactly what a person does after being told to set one. Clearing the latch
// gives the decision one more run with the new value, and re-times the wait
// from now so it is judged fairly rather than against a stale clock.
//
// It cannot loop: if we already moved to the fallback, Net_ShouldFallBack sees
// alreadyFellBack and refuses regardless of anything here.
void Net_OnConfigReloaded()
{
    if (!g_up) return;
    g_warnedDeaf = false;
    if (!g_everAcked) g_firstHello = 0;
}

// Time to stop waiting for the server's own relay and use the public one?
//
// Pure, and separate from the acting on it, because every term here is a way to
// get this wrong: falling back after a relay HAS answered would abandon a
// working local relay; falling back twice would ping-pong; falling back with
// nothing configured would just break the honest "no relay here" report.
bool Net_ShouldFallBack(bool everAcked, bool alreadyFellBack,
                        bool haveFallback, unsigned long sinceFirstHelloMs)
{
    if (everAcked)       return false;   // the server's own relay is alive
    if (alreadyFellBack) return false;   // one hop only, never a loop
    if (!haveFallback)   return false;   // nothing configured to fall back to
    return sinceFirstHelloMs > NET_FALLBACK_AFTER_MS;
}

// Which messages come FROM the relay rather than from another player.
//
// They are addressed to one client, so they carry that client's id in the
// header -- which is indistinguishable from our own traffic coming back. The
// receive loop's echo filter therefore has to make an exception for exactly
// these, and getting it wrong is silent and total: the ack is discarded as an
// echo, nothing is ever acknowledged, and every gate above stays shut forever.
// Hence a named predicate with a test on it rather than an inline comparison.
bool Net_RelayOriginated(unsigned type)
{
    return type == BFR_MSG_ACK || type == BFR_MSG_BADVER;
}

// ---------------------------------------------------------------- remotes

static RemoteRadio* FindRemote(unsigned clientId)
{
    for (int i = 0; i < REMOTE_MAX; i++)
        if (g_remote[i].active && g_remote[i].clientId == clientId)
            return &g_remote[i];
    return NULL;
}

static RemoteRadio* AcquireRemote(unsigned clientId)
{
    RemoteRadio* r = FindRemote(clientId);
    if (r) return r;

    for (int i = 0; i < REMOTE_MAX; i++) {
        if (!g_remote[i].active) {
            memset(&g_remote[i], 0, sizeof(g_remote[i]));
            g_remote[i].active   = true;
            g_remote[i].clientId = clientId;
            g_remote[i].voice    = -1;
            return &g_remote[i];
        }
    }
    return NULL;   // more radios than we will mix; the rest are simply not heard
}

int Net_RemoteCount()
{
    int n = 0;
    for (int i = 0; i < REMOTE_MAX; i++) if (g_remote[i].active) n++;
    return n;
}

const RemoteRadio* Net_RemoteAt(int index)
{
    int n = 0;
    for (int i = 0; i < REMOTE_MAX; i++) {
        if (!g_remote[i].active) continue;
        if (n == index) return &g_remote[i];
        n++;
    }
    return NULL;
}

// Exposed so remote.cpp can bind and release voices.
RemoteRadio* Net_RemoteMutable(int index)
{
    int n = 0;
    for (int i = 0; i < REMOTE_MAX; i++) {
        if (!g_remote[i].active) continue;
        if (n == index) return &g_remote[i];
        n++;
    }
    return NULL;
}

// ---------------------------------------------------------------- lifecycle

static bool ResolveRelay()
{
    if (g_haveRelay) return true;

    unsigned long ip = 0;
    unsigned short gamePort = 0;

    // Once we have given up on the server's own relay, this is the public one.
    // The room id below is still taken from the GAME server, which is the whole
    // trick: one public relay carries every server at once and none of them can
    // hear each other.
    const char* cfgHost = g_usingFallback ? g_cfg.netFallbackHost : g_cfg.netRelayHost;
    const int   cfgPort = g_usingFallback ? g_cfg.netFallbackPort : g_cfg.netRelayPort;

    if (cfgHost[0]) {
        // Explicit host wins: lets one relay serve a server you do not run.
        ip = inet_addr(cfgHost);
        if (ip == INADDR_NONE) {
            hostent* he = gethostbyname(cfgHost);
            if (!he || !he->h_addr_list[0]) return false;
            memcpy(&ip, he->h_addr_list[0], 4);
        }
        gamePort = 0;
    } else {
        if (!Net_HasServer()) return false;
        ip = (unsigned long)g_seenAddr;
        gamePort = ntohs((unsigned short)g_seenPort);
    }

    unsigned short relayPort = (unsigned short)cfgPort;
    if (relayPort == 0) {
        if (gamePort == 0) return false;
        relayPort = (unsigned short)(gamePort + g_cfg.netPortOffset);
    }

    memset(&g_relay, 0, sizeof(g_relay));
    g_relay.sin_family = AF_INET;
    g_relay.sin_addr.s_addr = ip;
    g_relay.sin_port = htons(relayPort);

    // The room is keyed on the GAME server, not the relay, so one relay can
    // serve several servers without their radios bleeding together.
    const unsigned long roomIp   = Net_HasServer() ? (unsigned long)g_seenAddr : ip;
    const unsigned short roomPort = Net_HasServer()
                                  ? ntohs((unsigned short)g_seenPort) : relayPort;
    g_roomId = bfr_room_id((bfr_u32)roomIp, (bfr_u16)roomPort);

    in_addr sa; sa.s_addr = roomIp;
    char host[32];
    strncpy_s(host, sizeof(host), inet_ntoa(sa), _TRUNCATE);
    in_addr ra; ra.s_addr = ip;
    _snprintf_s(g_serverText, sizeof(g_serverText), _TRUNCATE,
                "%s:%u -> relay %s:%u", host, roomPort, inet_ntoa(ra), relayPort);

    g_haveRelay = true;
    Log("net: %s (room 0x%08X)%s", g_serverText, g_roomId,
        g_usingFallback ? " [public relay]" : "");
    return true;
}

bool Net_Init()
{
    if (!g_cfg.netEnabled) return false;

    memset(g_remote, 0, sizeof(g_remote));

    WSADATA wsa;
    // The game has already called WSAStartup; ours just bumps the refcount.
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        Log("net: WSAStartup failed");
        return false;
    }

    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) {
        Log("net: socket() failed %d", WSAGetLastError());
        return false;
    }

    u_long nb = 1;
    ioctlsocket(g_sock, FIONBIO, &nb);

    sockaddr_in any;
    memset(&any, 0, sizeof(any));
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = INADDR_ANY;
    any.sin_port = 0;                    // any free port; the relay replies to it
    if (bind(g_sock, (sockaddr*)&any, sizeof(any)) == SOCKET_ERROR) {
        Log("net: bind failed %d", WSAGetLastError());
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
        return false;
    }

    g_clientId = ((unsigned)GetTickCount() << 8) ^ (unsigned)GetCurrentProcessId()
               ^ ((unsigned)rand() << 16) ^ (unsigned)rand();
    if (g_clientId == 0) g_clientId = 1;

    // Watch the game's own traffic so the relay can be found with no config.
    //
    // ONCE per process, not once per Net_Init. This function runs again every
    // time "Hear other players" is switched back on, and hooking twice read the
    // IAT slot we had already replaced -- so g_realSendto became Hooked_sendto
    // and the next packet the game sent recursed until the stack ran out. The
    // game crashed on the spot.
    //
    // Leaving the hook installed across a shutdown is both safe and better: it
    // only records which address the game is talking to, it works whether or
    // not our socket is open, and unhooking would risk yanking the thunk out
    // from under a network thread that is inside it at that moment. It also
    // means switching the feature back on finds the server immediately instead
    // of waiting to re-learn it.
    if (!g_sendtoHooked) {
        void* orig = NULL;
        if (HookImportOrdinal(GetModuleHandleA(NULL), "WSOCK32.dll", 20,
                              (void*)Hooked_sendto, &orig)) {
            g_realSendto = (sendto_t)orig;
            g_sendtoHooked = true;
        } else {
            Log("net: could not hook WSOCK32#20 (sendto); set RelayHost in the .ini");
        }
    }

    g_ackAt = 0; g_firstHello = 0; g_others = 0;
    g_everAcked = false; g_warnedDeaf = false;
    g_usingFallback = false;
    InterlockedExchange(&g_candHits, 0);
    InterlockedExchange(&g_relatched, 0);

    g_up = true;
    Log("net: up, clientId 0x%08X, name \"%s\"", g_clientId, g_cfg.netName);
    return true;
}

void Net_Shutdown()
{
    if (g_sock != INVALID_SOCKET) {
        if (g_haveRelay) {
            bfr_header bye;
            memset(&bye, 0, sizeof(bye));
            bye.magic = BFR_MAGIC; bye.version = BFR_VERSION;
            bye.type = BFR_MSG_BYE; bye.length = sizeof(bye);
            bye.clientId = g_clientId; bye.roomId = g_roomId;
            sendto(g_sock, (const char*)&bye, sizeof(bye), 0,
                   (sockaddr*)&g_relay, sizeof(g_relay));
        }
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }
    g_up = false;
    g_haveRelay = false;
    g_ackAt = 0; g_firstHello = 0; g_others = 0;
    g_everAcked = false; g_warnedDeaf = false;
    g_usingFallback = false;
}

// ---------------------------------------------------------------- send/recv

// Called only once an object has actually resolved, which makes this the one
// place that honestly knows whether our coordinates mean anything. Everything
// outbound reads g_havePos rather than guessing from the numbers.
//
// It is never cleared. A stale position from a second ago is a far better
// answer than "unknown", and the chain drops out routinely between rounds.
void Net_SetListenerPosition(const float* pos)
{
    if (!pos) return;
    g_listenerPos[0] = pos[0];
    g_listenerPos[1] = pos[1];
    g_listenerPos[2] = pos[2];
    g_havePos = true;
}

void Net_PublishState(bfr_u64 hash, const char* title,
                      double positionSec, double lengthSec,
                      const float* pos, const float* vel,
                      bool playing, bool inVehicle)
{
    if (!Net_RelayAcked()) return;

    // Silence is not worth a packet, let alone a packet the relay has to copy
    // to everyone else. On a full server that alone was the difference between
    // a couple of hundred kB/s and a couple of MB/s. Presence is carried by
    // HELLO instead, and a few trailing updates make sure the stop is heard.
    if (playing) {
        g_trailingStops = NET_TRAILING_STOPS;
    } else {
        if (g_trailingStops <= 0) return;
    }

    const DWORD now = GetTickCount();
    const DWORD interval = (DWORD)(1000 / (g_cfg.netSendHz > 0 ? g_cfg.netSendHz : 5));
    if (now - g_lastSend < interval) return;
    g_lastSend = now;

    if (!playing) g_trailingStops--;

    bfr_state s;
    memset(&s, 0, sizeof(s));
    s.hdr.magic   = BFR_MAGIC;
    s.hdr.version = BFR_VERSION;
    s.hdr.type    = BFR_MSG_STATE;
    s.hdr.length  = sizeof(s);
    s.hdr.clientId = g_clientId;
    s.hdr.roomId   = g_roomId;

    s.trackHash  = hash;
    s.positionMs = (bfr_u32)(positionSec * 1000.0);
    s.lengthMs   = (bfr_u32)(lengthSec   * 1000.0);
    if (pos) { s.x = pos[0]; s.y = pos[1]; s.z = pos[2]; }
    if (vel) { s.vx = vel[0]; s.vy = vel[1]; s.vz = vel[2]; }
    s.flags = (playing    ? BFR_FLAG_PLAYING    : 0)
            | (inVehicle  ? BFR_FLAG_IN_VEHICLE : 0)
            | (g_havePos  ? 0 : BFR_FLAG_NO_POS);

    strncpy_s(s.name,  sizeof(s.name),  g_cfg.netName, _TRUNCATE);
    strncpy_s(s.title, sizeof(s.title), title ? title : "", _TRUNCATE);

    sendto(g_sock, (const char*)&s, sizeof(s), 0,
           (sockaddr*)&g_relay, sizeof(g_relay));
}

// Stream_SendPump builds a complete audio packet but knows nothing about which
// client or room we are, nor whether the position it was handed is real, so all
// three are stamped in here on the way out.
static void EmitAudioPacket(const void* pkt, int len)
{
    if (!Net_RelayAcked() || len <= 0 || len > BFR_MAX_PACKET) return;

    char buf[BFR_MAX_PACKET];
    memcpy(buf, pkt, len);
    bfr_header* h = (bfr_header*)buf;
    h->clientId = g_clientId;
    h->roomId   = g_roomId;
    if (h->type == BFR_MSG_AUDIO && len >= (int)sizeof(bfr_audio_head) && !g_havePos)
        ((bfr_audio_head*)buf)->flags |= BFR_FLAG_NO_POS;

    sendto(g_sock, buf, len, 0, (sockaddr*)&g_relay, sizeof(g_relay));
}

// Tells a sender how their stream is reaching us. Addressed rather than
// broadcast -- the relay routes it to that one client.
void Net_SendReport(unsigned targetClientId, float concealedPct,
                    int bufferedMs, float kbps)
{
    if (!Net_RelayAcked()) return;

    bfr_report r;
    memset(&r, 0, sizeof(r));
    r.hdr.magic   = BFR_MAGIC;
    r.hdr.version = BFR_VERSION;
    r.hdr.type    = BFR_MSG_REPORT;
    r.hdr.length  = sizeof(r);
    r.hdr.clientId = g_clientId;
    r.hdr.roomId   = g_roomId;

    r.targetClientId  = targetClientId;
    r.concealedTenths = (bfr_u16)(concealedPct * 10.0f);
    r.bufferedMs      = (bfr_u16)(bufferedMs < 65535 ? bufferedMs : 65535);
    r.kbps            = (bfr_u32)kbps;

    sendto(g_sock, (const char*)&r, sizeof(r), 0,
           (sockaddr*)&g_relay, sizeof(g_relay));
}

void Net_SendOffer(bfr_u64 hash, unsigned size, unsigned chunks, int format)
{
    if (!Net_RelayAcked()) return;

    bfr_file_offer o;
    memset(&o, 0, sizeof(o));
    o.hdr.magic = BFR_MAGIC; o.hdr.version = BFR_VERSION;
    o.hdr.type = BFR_MSG_OFFER; o.hdr.length = sizeof(o);
    o.hdr.clientId = g_clientId; o.hdr.roomId = g_roomId;
    o.hash = hash; o.size = size; o.chunks = chunks;
    o.format = (bfr_u8)format;

    sendto(g_sock, (const char*)&o, sizeof(o), 0,
           (sockaddr*)&g_relay, sizeof(g_relay));
}

void Net_SendRequest(unsigned targetClientId, bfr_u64 hash,
                     unsigned first, unsigned short count)
{
    if (!Net_RelayAcked()) return;

    bfr_file_request r;
    memset(&r, 0, sizeof(r));
    r.hdr.magic = BFR_MAGIC; r.hdr.version = BFR_VERSION;
    r.hdr.type = BFR_MSG_REQUEST; r.hdr.length = sizeof(r);
    r.hdr.clientId = g_clientId; r.hdr.roomId = g_roomId;
    r.targetClientId = targetClientId;
    r.hash = hash; r.firstChunk = first; r.count = count;

    sendto(g_sock, (const char*)&r, sizeof(r), 0,
           (sockaddr*)&g_relay, sizeof(g_relay));
}

// Chunks are built by transfer.cpp, which knows nothing about our identity, so
// the header is finished here on the way out -- the same arrangement the audio
// path uses.
static void EmitChunk(unsigned targetClientId, const void* pkt, int len)
{
    (void)targetClientId;
    if (!Net_RelayAcked() || len <= 0 || len > BFR_MAX_PACKET) return;

    char buf[BFR_MAX_PACKET];
    memcpy(buf, pkt, len);
    bfr_header* h = (bfr_header*)buf;
    h->clientId = g_clientId;
    h->roomId   = g_roomId;

    sendto(g_sock, buf, len, 0, (sockaddr*)&g_relay, sizeof(g_relay));
}

void Net_PumpTransfer()
{
    // Acked, not ShouldStream: chunks only ever go out in answer to a request,
    // so there was somebody there when it was queued. Dropping the queue the
    // moment the room empties would strand a half-finished transfer.
    if (!Net_RelayAcked()) return;
    Transfer_Pump(EmitChunk);
}

// One piece of a cover. Shares the audio head's prefix so the relay gates it on
// distance with the same branch -- see bfr_art_chunk.
void Net_SendArtChunk(unsigned __int64 hash, unsigned char index,
                      unsigned char chunks, unsigned short total,
                      const void* data, unsigned short bytes, const float* pos)
{
    if (!Net_ShouldStream() || !data || !bytes || bytes > BFR_CHUNK_BYTES) return;

    char buf[BFR_MAX_PACKET];
    bfr_art_chunk* a = (bfr_art_chunk*)buf;
    memset(a, 0, sizeof(*a));
    a->hdr.magic = BFR_MAGIC;
    a->hdr.version = BFR_VERSION;
    a->hdr.type = BFR_MSG_ART;
    a->hdr.length = (bfr_u16)(sizeof(bfr_art_chunk) + bytes);
    a->hdr.clientId = g_clientId;
    a->hdr.roomId = g_roomId;
    a->chunks = chunks;
    a->index = index;
    a->flags = g_havePos ? 0 : BFR_FLAG_NO_POS;
    if (pos) { a->x = pos[0]; a->y = pos[1]; a->z = pos[2]; }
    a->hash = hash;
    a->totalBytes = total;
    a->bytes = bytes;
    memcpy(buf + sizeof(bfr_art_chunk), data, bytes);

    sendto(g_sock, buf, (int)(sizeof(bfr_art_chunk) + bytes), 0,
           (sockaddr*)&g_relay, sizeof(g_relay));
}

void Net_PumpAudio(const float* emitterPos)
{
    if (!g_up || !g_haveRelay) return;
    Stream_SendPump(emitterPos, EmitAudioPacket);
}

// Speech is drained and metered whether or not anyone can hear it -- see
// Voice_Pump, which must keep emptying the capture ring and driving the level
// meter -- so the "is this worth sending" test lives here at the emit rather
// than around the pump.
static void EmitVoicePacket(const void* pkt, int len)
{
    if (!Net_ShouldStream()) return;
    EmitAudioPacket(pkt, len);
}

void Net_PumpVoice(const float* listenerPos)
{
    if (!g_up || !g_haveRelay) return;
    Voice_Pump(listenerPos, EmitVoicePacket);   // same stamping, different type
}

void Net_Tick()
{
    if (!g_up) return;

    // The game moved to a different server. Everything downstream of "which
    // server am I on" is now wrong -- the relay address, the room id, and every
    // remote radio in the table, which belongs to the room we just left.
    if (InterlockedExchange(&g_relatched, 0)) {
        Log("net: the game moved to a different server -- was %s", g_serverText);
        for (int i = 0; i < REMOTE_MAX; i++) {
            if (!g_remote[i].active) continue;
            if (g_remote[i].voice > 0) {
                Audio_Stop(g_remote[i].voice, g_cfg.fadeMs);
                Audio_Release(g_remote[i].voice);
                if (g_remote[i].streaming) Stream_RecvRelease(g_remote[i].voice);
                Remote_FreeVoiceSlot(g_remote[i].voice);
            }
            memset(&g_remote[i], 0, sizeof(g_remote[i]));
        }
        g_haveRelay = false;
        g_ackAt = 0; g_others = 0; g_firstHello = 0;
        g_everAcked = false; g_warnedDeaf = false;
        // Local first again. The new server may well run its own relay, and
        // that path costs the public one nothing.
        g_usingFallback = false;
        g_serverText[0] = 0;
    }

    if (!g_haveRelay) {
        if (!ResolveRelay()) return;
    }

    const DWORD now = GetTickCount();

    // HELLO keeps us in the relay's table even while sitting silent on foot,
    // and carries where we are standing so the relay can work out whose music
    // is close enough to be worth sending us. Twice a second: cheap, because it
    // is never forwarded to anyone.
    if (now - g_lastHello > 500) {
        g_lastHello = now;
        bfr_hello h;
        memset(&h, 0, sizeof(h));
        h.hdr.magic = BFR_MAGIC; h.hdr.version = BFR_VERSION;
        h.hdr.type = BFR_MSG_HELLO; h.hdr.length = sizeof(h);
        h.hdr.clientId = g_clientId; h.hdr.roomId = g_roomId;
        strncpy_s(h.name, sizeof(h.name), g_cfg.netName, _TRUNCATE);
        h.lx = g_listenerPos[0];
        h.ly = g_listenerPos[1];
        h.lz = g_listenerPos[2];
        h.flags = g_havePos ? 0 : BFR_FLAG_NO_POS;
        sendto(g_sock, (const char*)&h, sizeof(h), 0,
               (sockaddr*)&g_relay, sizeof(g_relay));
        if (!g_firstHello) g_firstHello = now;
    }

    // Nobody answered. Either move to the public relay or say so plainly --
    // this is the single most likely thing to be wrong in the field, and it is
    // otherwise completely invisible: everything appears to work, the log says
    // "net: up", and no packet ever arrives.
    if (!g_everAcked && !g_warnedDeaf && g_firstHello) {
        const unsigned long waited = (unsigned long)(now - g_firstHello);

        if (Net_ShouldFallBack(g_everAcked, g_usingFallback,
                               g_cfg.netFallbackHost[0] != 0, waited)) {
            Log("net: no answer from %s after %lums -- that server runs no "
                "relay; trying the public one at %s:%d",
                g_serverText, waited, g_cfg.netFallbackHost, g_cfg.netFallbackPort);
            g_usingFallback = true;
            // Re-resolve from scratch. The room id is recomputed from the same
            // game server, so everyone who falls back from here lands in the
            // same room and hears each other.
            g_haveRelay  = false;
            g_firstHello = 0;
            g_lastHello  = 0;
            g_ackAt      = 0;
            g_others     = 0;
            return;                       // pick it up on the next tick
        }

        if (waited > NET_FALLBACK_AFTER_MS) {
            g_warnedDeaf = true;
            Log("net: no answer from %s after %lums.%s Music is local-only; "
                "nothing will be sent.", g_serverText, waited,
                g_usingFallback
                    ? " The public relay did not answer either --"
                      " check FallbackHost/FallbackPort and that it is running."
                    : " That server runs no relay, and no FallbackHost is set.");
        }
    }

    // Drain whatever arrived. Bounded so a flood cannot stall a frame.
    for (int guard = 0; guard < 64; guard++) {
        char buf[BFR_MAX_PACKET];
        sockaddr_in from;
        int fromLen = sizeof(from);
        const int n = recvfrom(g_sock, buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
        if (n <= 0) break;

        // Checked BEFORE bfr_valid, which would reject it on the very version
        // difference it is telling us about.
        if (bfr_is_badversion(buf, n)) {
            const bfr_header* bh = (const bfr_header*)buf;
            if (!g_alert[0]) {
                _snprintf_s(g_alert, sizeof(g_alert), _TRUNCATE,
                            "BF42Radio is out of date: the server speaks v%u, "
                            "this client speaks v%d",
                            (unsigned)bh->version, BFR_VERSION);
                Log("net: %s", g_alert);
            }
            continue;
        }

        if (!bfr_valid(buf, n, 0)) continue;

        const bfr_header* rh = (const bfr_header*)buf;
        if (rh->roomId != g_roomId) continue;
        // Our own echo -- except for the messages the relay addresses to one
        // client, which carry that client's id and so look exactly like it.
        if (rh->clientId == g_clientId && !Net_RelayOriginated(rh->type)) continue;

        // The relay answering our HELLO.
        if (rh->type == BFR_MSG_ACK) {
            const bfr_ack* ak = (const bfr_ack*)buf;
            if (!g_everAcked) {
                g_everAcked = true;
                Log("net: relay answered (%u other%s here)",
                    (unsigned)ak->others, ak->others == 1 ? "" : "s");
            }
            g_ackAt  = now;
            g_others = (int)ak->others;
            continue;
        }

        // Compressed audio from someone whose song we do not hold. The voice is
        // opened by Remote_Tick, so the first packets before that are simply
        // dropped -- the preroll buffer more than covers it.
        if (rh->type == BFR_MSG_AUDIO) {
            RemoteRadio* r = FindRemote(rh->clientId);
            if (r) {
                r->audioArriving = true;
                r->lastAudio = now;
                const bfr_audio_head* a = (const bfr_audio_head*)buf;
                r->x = a->x; r->y = a->y; r->z = a->z;
                if (r->streaming && r->voice > 0)
                    Stream_RecvPacket(r->voice, buf, n);
            }
            continue;
        }

        // Somebody telling us how our own stream is landing on their machine.
        if (rh->type == BFR_MSG_REPORT) {
            const bfr_report* rep = (const bfr_report*)buf;
            if (rep->targetClientId == g_clientId)
                Stream_ReportFromListener(rep->concealedTenths / 10.0f,
                                          rep->bufferedMs);
            continue;
        }

        // Somebody talking near us.
        if (rh->type == BFR_MSG_VOICE) {
            Voice_HandlePacket(rh->clientId, buf, n);
            continue;
        }

        // File transfer. Every field these carry has already been bounded by
        // bfr_valid -- size against BFR_MAX_FILE, chunk count against the size,
        // format against the enum, and a chunk's byte count against the
        // datagram -- so nothing below has to re-derive them.
        if (rh->type == BFR_MSG_OFFER) {
            const bfr_file_offer* o = (const bfr_file_offer*)buf;
            Transfer_HandleOffer(rh->clientId, o->hash, o->size, o->chunks, o->format);
            continue;
        }
        if (rh->type == BFR_MSG_REQUEST) {
            const bfr_file_request* rq = (const bfr_file_request*)buf;
            if (rq->targetClientId == g_clientId)
                Transfer_HandleRequest(rh->clientId, rq->hash, rq->firstChunk, rq->count);
            continue;
        }
        if (rh->type == BFR_MSG_ART) {
            const bfr_art_chunk* a = (const bfr_art_chunk*)buf;
            Art_OnChunk(rh->clientId, a->hash, a->index, a->chunks, a->totalBytes,
                        buf + sizeof(bfr_art_chunk), a->bytes);
            continue;
        }

        if (rh->type == BFR_MSG_CHUNK) {
            const bfr_file_chunk* ch = (const bfr_file_chunk*)buf;
            if (ch->targetClientId == g_clientId)
                Transfer_HandleChunk(ch->hash, ch->index,
                                     buf + sizeof(bfr_file_chunk), ch->bytes);
            continue;
        }

        if (rh->type != BFR_MSG_STATE) continue;

        bfr_state s;
        memcpy(&s, buf, sizeof(s));

        // Everything textual here came off the wire and ends up on screen.
        bfr_sanitise(s.name,  sizeof(s.name));
        bfr_sanitise(s.title, sizeof(s.title));

        RemoteRadio* r = AcquireRemote(s.hdr.clientId);
        if (!r) continue;

        strncpy_s(r->name,  sizeof(r->name),  s.name,  _TRUNCATE);
        strncpy_s(r->title, sizeof(r->title), s.title, _TRUNCATE);
        r->hash        = s.trackHash;
        r->playing     = (s.flags & BFR_FLAG_PLAYING) != 0;
        r->positionSec = s.positionMs / 1000.0;
        r->lengthSec   = s.lengthMs   / 1000.0;
        r->x = s.x; r->y = s.y; r->z = s.z;
        r->vx = s.vx; r->vy = s.vy; r->vz = s.vz;
        r->lastSeen = now;
    }

    // Age out anyone who has gone quiet.
    for (int i = 0; i < REMOTE_MAX; i++) {
        if (!g_remote[i].active) continue;
        if (now - g_remote[i].lastSeen > (DWORD)g_cfg.netTimeoutMs) {
            if (g_remote[i].voice > 0) {
                Audio_Stop(g_remote[i].voice, g_cfg.fadeMs);
                Audio_Release(g_remote[i].voice);
                if (g_remote[i].streaming) Stream_RecvRelease(g_remote[i].voice);
                Remote_FreeVoiceSlot(g_remote[i].voice);   // or the slot leaks
            }
            Log("net: %s timed out", g_remote[i].name);
            memset(&g_remote[i], 0, sizeof(g_remote[i]));
        }
    }
}

// ---------------------------------------------------------------- self-test

// The relay-ack gate, exercised without a socket.
//
// This is what stops a client on a vanilla server from encoding Opus and firing
// it at a port with nothing behind it, so every branch of it is worth pinning:
// the failure is invisible from inside the game -- everything looks connected,
// because computing an address used to BE connected.
extern "C" __declspec(dllexport) int BF42Radio_SelfTestAckGate()
{
    const bool  savedUp    = g_up;
    const bool  savedRelay = g_haveRelay;
    const DWORD savedAck   = g_ackAt;
    const int   savedOth   = g_others;
    int bad = 0;
    const DWORD now = GetTickCount();

    // Nothing up at all.
    g_up = false; g_haveRelay = false; g_ackAt = now; g_others = 4;
    if (Net_RelayAcked())      bad |= 1;
    if (Net_ShouldStream())    bad |= 2;

    // The regression this whole message exists for: we know where the relay
    // would be, and have heard absolutely nothing back. That used to count as
    // connected.
    g_up = true; g_haveRelay = true; g_ackAt = 0; g_others = 4;
    if (Net_RelayAcked())      bad |= 4;
    if (Net_ShouldStream())    bad |= 8;
    if (Net_RelayOthers() != 0) bad |= 16;

    // Answered, but we are the only one here.
    g_ackAt = now; g_others = 0;
    if (!Net_RelayAcked())     bad |= 32;
    if (Net_ShouldStream())    bad |= 64;

    // Answered, with an audience.
    g_others = 3;
    if (!Net_ShouldStream())    bad |= 128;
    if (Net_RelayOthers() != 3) bad |= 256;

    // Answered once, a long time ago. UDP never tells us a relay has gone, so
    // the only evidence is the silence -- and a stale ack must not keep the
    // gate open.
    g_ackAt = now - (NET_ACK_STALE_MS + 1000);
    if (Net_RelayAcked())       bad |= 512;
    if (Net_ShouldStream())     bad |= 1024;
    if (Net_RelayOthers() != 0) bad |= 2048;

    // Just inside the window still counts; two missed replies is not a dead
    // relay, and flapping the encoder on one bad moment would be worse than
    // the thing this is preventing.
    g_ackAt = now - (NET_ACK_STALE_MS / 2);
    if (!Net_RelayAcked())      bad |= 4096;

    // The fallback rule. Each term is a distinct way to get it wrong.
    {
        const unsigned long late = NET_FALLBACK_AFTER_MS + 1000;
        // Waited long enough, nothing configured yet answered: go.
        if (!Net_ShouldFallBack(false, false, true, late))  bad |= (1 << 21);
        // A relay that DID answer must never be abandoned.
        if (Net_ShouldFallBack(true, false, true, late))    bad |= (1 << 22);
        // Never twice -- that is how you build a loop between two dead hosts.
        if (Net_ShouldFallBack(false, true, true, late))    bad |= (1 << 23);
        // Nothing to fall back to: keep the honest "no relay here" report.
        if (Net_ShouldFallBack(false, false, false, late))  bad |= (1 << 24);
        // Still early. A slow moment on the wire is not a missing relay.
        if (Net_ShouldFallBack(false, false, true, 1000))   bad |= (1 << 25);
    }

    // The server-change rule. A latch that never releases meant the radio kept
    // talking to a server the player had left -- and since v9 that state looks
    // healthy from the inside, because the old relay happily answers.
    if (Net_ShouldRelatch(100, 100, NET_RELATCH_HITS - 1)) bad |= (1 << 18);
    if (!Net_ShouldRelatch(100, 100, NET_RELATCH_HITS))    bad |= (1 << 19);
    // The incumbent sent something in the meantime: still the server we are on,
    // and the other peer is chatter. This is the case that must NOT switch.
    if (Net_ShouldRelatch(101, 100, NET_RELATCH_HITS * 4)) bad |= (1 << 20);

    // The echo exception. An ack carries OUR clientId, so the receive loop's
    // "that is just us" filter has to let it through -- and only it.
    if (!Net_RelayOriginated(BFR_MSG_ACK))    bad |= 8192;
    if (!Net_RelayOriginated(BFR_MSG_BADVER)) bad |= 16384;
    if (Net_RelayOriginated(BFR_MSG_STATE))   bad |= 32768;
    if (Net_RelayOriginated(BFR_MSG_AUDIO))   bad |= 65536;
    if (Net_RelayOriginated(BFR_MSG_ART))     bad |= 131072;

    g_up = savedUp; g_haveRelay = savedRelay;
    g_ackAt = savedAck; g_others = savedOth;
    return bad;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestProtocol()
{
    // Sizes are part of the contract with the daemon; a mismatch here would be
    // a silent wire break, so they are asserted rather than assumed.
    if (sizeof(bfr_header) != 16) return -1;
    if (sizeof(bfr_hello)  != 16 + BFR_NAME_MAX + 12 + 1) return -2;   // +1 = flags
    if (sizeof(bfr_state)  != 16 + 8 + 4 + 4 + 24 + 4 + BFR_NAME_MAX + BFR_TITLE_MAX)
        return -3;
    // The ack is the one packet the daemon builds by hand rather than copying,
    // and bfr_valid rejects it on length -- so a padding surprise here would
    // mean every ack is dropped and nothing is ever sent again.
    if (sizeof(bfr_ack) != 16 + 2 + 2) return -35;

    {
        bfr_ack a;
        memset(&a, 0, sizeof(a));
        a.hdr.magic = BFR_MAGIC; a.hdr.version = BFR_VERSION;
        a.hdr.type = BFR_MSG_ACK; a.hdr.length = sizeof(a);
        if (!bfr_valid(&a, sizeof(a), BFR_MSG_ACK)) return -36;
        a.hdr.length = sizeof(a) + 1;
        if (bfr_valid(&a, sizeof(a), BFR_MSG_ACK)) return -37;
    }

    bfr_state s;
    memset(&s, 0, sizeof(s));
    s.hdr.magic = BFR_MAGIC; s.hdr.version = BFR_VERSION;
    s.hdr.type = BFR_MSG_STATE; s.hdr.length = sizeof(s);
    if (!bfr_valid(&s, sizeof(s), BFR_MSG_STATE)) return -4;
    if (bfr_valid(&s, sizeof(s) - 1, BFR_MSG_STATE)) return -5;   // length lies
    if (bfr_valid(&s, sizeof(s), BFR_MSG_HELLO)) return -6;       // wrong type

    s.hdr.magic = 0;
    if (bfr_valid(&s, sizeof(s), BFR_MSG_STATE)) return -7;

    // Hostile text must not survive to the UI.
    char evil[BFR_TITLE_MAX];
    memset(evil, 'A', sizeof(evil));          // deliberately unterminated
    evil[3] = 0x07; evil[4] = (char)0xFF; evil[5] = 0x1B;
    bfr_sanitise(evil, sizeof(evil));
    if (evil[BFR_TITLE_MAX - 1] != 0) return -8;
    if (evil[3] != '?' || evil[4] != '?' || evil[5] != '?') return -9;

    if (bfr_room_id(0x0100007F, 14567) == bfr_room_id(0x0100007F, 14568)) return -10;

    // The relay reads flags out of AUDIO and VOICE with a single branch, on the
    // grounds that the field sits at the same offset in both heads. Nothing
    // else enforces that, and the failure would be silent -- a misread flag
    // just gates the wrong packets -- so pin it here. Same for pos, which the
    // relay treats identically.
    {
        if (offsetof(bfr_audio_head, flags) != offsetof(bfr_voice_head, flags))
            return -33;
        if (offsetof(bfr_audio_head, x) != offsetof(bfr_voice_head, x))
            return -34;
        // Album art joins the same branch, so it has to line up too. If it ever
        // stops, the relay reads a float out of the middle of a hash and gates
        // covers on a nonsense distance -- which would look like art simply not
        // arriving, with nothing anywhere saying why.
        if (offsetof(bfr_art_chunk, flags) != offsetof(bfr_audio_head, flags))
            return -36;
        if (offsetof(bfr_art_chunk, x) != offsetof(bfr_audio_head, x))
            return -37;
        // NO_POS has to be distinct from the flags that already share the byte.
        if ((BFR_FLAG_NO_POS & (BFR_FLAG_PLAYING | BFR_FLAG_IN_VEHICLE)) != 0)
            return -35;
    }
    if (sizeof(bfr_report) != 16 + 4 + 2 + 2 + 4) return -17;

    {
        bfr_report r;
        memset(&r, 0, sizeof(r));
        r.hdr.magic = BFR_MAGIC; r.hdr.version = BFR_VERSION;
        r.hdr.type = BFR_MSG_REPORT; r.hdr.length = sizeof(r);
        if (!bfr_valid(&r, sizeof(r), BFR_MSG_REPORT)) return -18;
        if (bfr_valid(&r, sizeof(r) - 1, BFR_MSG_REPORT)) return -19;
    }

    // Voice is shaped like audio but carries the speaker's name, so its frame
    // table sits at a different offset and needs its own bounds check.
    {
        unsigned char buf[BFR_MAX_PACKET];
        bfr_voice_head* v = (bfr_voice_head*)buf;
        if (sizeof(bfr_voice_head) != 40 + BFR_NAME_MAX) return -29;

        memset(buf, 0, sizeof(buf));
        v->hdr.magic = BFR_MAGIC; v->hdr.version = BFR_VERSION;
        v->hdr.type = BFR_MSG_VOICE;
        v->frames = 2; v->size[0] = 60; v->size[1] = 70;
        v->hdr.length = (bfr_u16)(sizeof(bfr_voice_head) + 130);
        if (!bfr_valid(buf, sizeof(bfr_voice_head) + 130, BFR_MSG_VOICE)) return -30;

        v->size[1] = BFR_VOICE_MAX_FRAME + 1;     // past the voice frame cap
        v->hdr.length = (bfr_u16)(sizeof(bfr_voice_head) + 60 + BFR_VOICE_MAX_FRAME + 1);
        if (bfr_valid(buf, sizeof(bfr_voice_head) + 60 + BFR_VOICE_MAX_FRAME + 1,
                      BFR_MSG_VOICE)) return -31;

        v->size[1] = 70;
        v->frames = BFR_FRAMES_PER_PKT + 1;
        v->hdr.length = (bfr_u16)(sizeof(bfr_voice_head) + 130);
        if (bfr_valid(buf, sizeof(bfr_voice_head) + 130, BFR_MSG_VOICE)) return -32;
    }

    // Transfer messages carry the numbers that decide allocation sizes and
    // buffer offsets, so every way of lying about them is checked here.
    {
        bfr_file_offer o;
        memset(&o, 0, sizeof(o));
        o.hdr.magic = BFR_MAGIC; o.hdr.version = BFR_VERSION;
        o.hdr.type = BFR_MSG_OFFER; o.hdr.length = sizeof(o);
        o.size = 4096; o.chunks = 4; o.format = BFR_FMT_MP3;
        if (!bfr_valid(&o, sizeof(o), BFR_MSG_OFFER)) return -20;

        o.chunks = 3;                                  // does not match the size
        if (bfr_valid(&o, sizeof(o), BFR_MSG_OFFER)) return -21;
        o.chunks = 4;

        o.size = BFR_MAX_FILE + 1;                     // beyond the cap
        if (bfr_valid(&o, sizeof(o), BFR_MSG_OFFER)) return -22;
        o.size = 4096;

        o.format = BFR_FMT_COUNT;                      // outside the enum
        if (bfr_valid(&o, sizeof(o), BFR_MSG_OFFER)) return -23;
        o.format = BFR_FMT_MP3;

        o.size = 0;
        if (bfr_valid(&o, sizeof(o), BFR_MSG_OFFER)) return -24;
    }
    {
        unsigned char buf[sizeof(bfr_file_chunk) + BFR_CHUNK_BYTES];
        bfr_file_chunk* c = (bfr_file_chunk*)buf;
        memset(buf, 0, sizeof(buf));
        c->hdr.magic = BFR_MAGIC; c->hdr.version = BFR_VERSION;
        c->hdr.type = BFR_MSG_CHUNK;
        c->bytes = 512;
        c->hdr.length = (bfr_u16)(sizeof(bfr_file_chunk) + 512);
        if (!bfr_valid(buf, sizeof(bfr_file_chunk) + 512, BFR_MSG_CHUNK)) return -25;

        c->bytes = BFR_CHUNK_BYTES + 1;                // larger than a chunk
        c->hdr.length = (bfr_u16)(sizeof(bfr_file_chunk) + 512);
        if (bfr_valid(buf, sizeof(bfr_file_chunk) + 512, BFR_MSG_CHUNK)) return -26;

        c->bytes = 512;                                // says 512, sent 400
        c->hdr.length = (bfr_u16)(sizeof(bfr_file_chunk) + 400);
        if (bfr_valid(buf, sizeof(bfr_file_chunk) + 400, BFR_MSG_CHUNK)) return -27;

        c->bytes = 0;
        c->hdr.length = (bfr_u16)sizeof(bfr_file_chunk);
        if (bfr_valid(buf, sizeof(bfr_file_chunk), BFR_MSG_CHUNK)) return -28;
    }

    // Audio is the only variable-length message and therefore the only one
    // whose bounds are computed rather than compared. Every way a hostile
    // sender could make the frame walk overrun the datagram is checked here.
    {
        unsigned char buf[BFR_MAX_PACKET];
        bfr_audio_head* a = (bfr_audio_head*)buf;
        const int head = (int)sizeof(bfr_audio_head);

        memset(buf, 0, sizeof(buf));
        a->hdr.magic = BFR_MAGIC; a->hdr.version = BFR_VERSION;
        a->hdr.type = BFR_MSG_AUDIO;
        a->frames = 2; a->size[0] = 100; a->size[1] = 120;
        a->hdr.length = (bfr_u16)(head + 220);
        if (!bfr_valid(buf, head + 220, BFR_MSG_AUDIO)) return -11;

        a->hdr.length = (bfr_u16)(head + 219);              // sizes do not add up
        if (bfr_valid(buf, head + 219, BFR_MSG_AUDIO)) return -12;

        a->hdr.length = (bfr_u16)(head + 220);
        a->frames = BFR_FRAMES_PER_PKT + 1;                 // more frames than exist
        if (bfr_valid(buf, head + 220, BFR_MSG_AUDIO)) return -13;

        a->frames = 2;
        a->size[1] = BFR_OPUS_MAX_FRAME + 1;                // frame larger than allowed
        a->hdr.length = (bfr_u16)(head + 100 + BFR_OPUS_MAX_FRAME + 1);
        if (bfr_valid(buf, head + 100 + BFR_OPUS_MAX_FRAME + 1, BFR_MSG_AUDIO)) return -14;

        a->frames = 0;                                      // no frames at all
        a->size[0] = a->size[1] = 0;
        a->hdr.length = (bfr_u16)head;
        if (bfr_valid(buf, head, BFR_MSG_AUDIO)) return -15;

        a->frames = 2; a->size[0] = 100; a->size[1] = 120;
        a->hdr.length = (bfr_u16)(head - 1);                // shorter than the head
        if (bfr_valid(buf, head - 1, BFR_MSG_AUDIO)) return -16;
    }
    return 1;
}

extern "C" __declspec(dllexport) int BF42Radio_SelfTestRoomId(
    unsigned ip, unsigned short port)
{
    return (int)bfr_room_id((bfr_u32)ip, (bfr_u16)port);
}
