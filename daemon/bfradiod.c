/* bfradiod -- the radio relay, for both games.
 *
 * Builds twice, into bf42radiod (Battlefield 1942) and bfvradiod (Battlefield
 * Vietnam). The wire protocol is identical and the relay never looks inside a
 * packet, so the two differ only in the name they print and the port they bind
 * by default -- see the DAEMON_* block further down.
 *
 * Sits beside a game server and forwards radio state between
 * clients. It never sees audio: a STATE message is a content hash, a world
 * position and a title, so the whole job is "remember who is here, and pass
 * this on to the others in the same room".
 *
 * The game server is not touched, does not know this exists, and vanilla
 * clients are unaffected. Clients find this automatically by watching which
 * address their own game talks to and adding PortOffset to the port, so the
 * usual deployment is simply:
 *
 *     ./bf42radiod 16509          # for a game server on 14567
 *
 * Build:
 *     cc -O2 -o bf42radiod bf42radiod.c            (Linux, macOS)
 *     cl /O2 bf42radiod.c ws2_32.lib               (Windows)
 */

/* Ask for POSIX before anything is included, or the Makefile's -std=c99 hides
 * half of what this file uses. glibc reads -std=c99 as "strict ISO C", which
 * means no fork, no pipe, no execlp, not even close() -- and the failure is a
 * wall of implicit-declaration warnings followed by a link error, at the exact
 * moment somebody is trying to install this on their server. Feature macros
 * rather than -std=gnu99 because these also work on musl and the BSDs. */
#if !defined(_WIN32) || defined(BFR_FORCE_POSIX)
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE 1
#  endif
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

/* BFR_FORCE_POSIX takes the POSIX path on a Windows compiler, so the half this
 * file cannot otherwise build on a dev box still gets type-checked. It is a
 * syntax gate only -- see daemon/posix_shim.h for why it earns its keep -- and
 * nothing built with it is ever run or linked. */
#if defined(_WIN32) && !defined(BFR_FORCE_POSIX)
  #define BFR_WINDOWS 1
#endif

#ifdef BFR_FORCE_POSIX
  #include "posix_shim.h"
#elif defined(BFR_WINDOWS)
  #include <winsock2.h>
  #pragma comment(lib, "ws2_32.lib")
  typedef int socklen_t;
  #define CLOSESOCK closesocket
  #define SOCKTYPE  SOCKET
  #define BADSOCK   INVALID_SOCKET
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <errno.h>
  #include <sys/time.h>
  #include <sys/select.h>   /* POSIX puts select/fd_set here; glibc leaks it
                             * via sys/time.h but musl and the BSDs do not */
  #include <sys/wait.h>
  #include <signal.h>
  #include <fcntl.h>
  typedef int SOCKTYPE;
  #define CLOSESOCK close
  #define BADSOCK   (-1)
  #define BFR_HAVE_WEBHOOK 1
#endif

#include "../src/protocol.h"

#define MAX_CLIENTS      128
#define CLIENT_TIMEOUT_S 12
/* A radio sends 5 state updates a second, plus 25 audio packets while
 * streaming, plus 2 hellos -- and while a file transfer is running, up to
 * another 32 chunks a second at the default throttle. 250 leaves headroom over
 * all of that and still catches anything an order of magnitude out. */
#define RATE_LIMIT_PPS   250

/* How often -v prints measured throughput. */
#define STATS_WINDOW_S   10

typedef struct {
    int                used;
    struct sockaddr_in addr;
    bfr_u32            clientId;
    bfr_u32            roomId;
    char               name[BFR_NAME_MAX];
    float              lx, ly, lz;   /* listener position, from HELLO */
    int                havePos;
    time_t             lastSeen;
    time_t             rateWindow;
    int                rateCount;
    /* Measured throughput, so the configured bitrate can be checked rather
     * than trusted. `fwd` is what this client's audio cost us to relay --
     * in x listeners -- which is the number that actually matters. */
    unsigned long      audioBytesIn;
    unsigned long      audioBytesFwd;
    unsigned long      audioPackets;
    unsigned long      fileBytesFwd;
    /* The last title announced for this client, so a track that is republished
     * five times a second is announced once. */
    char               announced[BFR_TITLE_MAX];
} client_t;

static client_t g_client[MAX_CLIENTS];
static int      g_verbose = 0;
static float    g_range      = BFR_DEFAULT_RANGE;
static float    g_voiceRange = BFR_VOICE_RANGE;

/* How many clients any ONE room may hold.
 *
 * Only matters for a PUBLIC relay -- one that clients fall back to when their
 * own server runs none. There the 128 slots are shared by every server at
 * once, and without a cap the first busy one takes the lot: everybody else
 * gets no acknowledgement, and since v9 that means their radio is simply off,
 * with nothing on their screen to say why.
 *
 * 24 is the compromise. It is more than the handful of people who actually
 * play music on a given server at a given moment, and it guarantees at least
 * five rooms can coexist -- far more in practice, since most rooms are small.
 * 0 disables it, which is right for a relay dedicated to one game server. */
static int      g_roomCap = 24;

/* Announcing what is on the radio to a Discord channel.
 *
 * Off unless an operator passes a URL, and deliberately built out of nothing:
 * a relay that needs libcurl and OpenSSL to compile is a relay that does not
 * get installed. The posting is done by the curl BINARY, in a forked child,
 * with the payload handed over a pipe -- so the daemon never blocks on the
 * network, never links anything, and no part of an untrusted title ever comes
 * near a shell.
 *
 * That last point is the one that matters. A song title arrives from a client
 * and is whatever they named a file; it is escaped as JSON before it leaves,
 * and it is passed as data on a pipe rather than as an argument, so there is
 * no command line for it to break out of. Mentions are disabled in the payload
 * for the same reason -- a track called "@everyone" must not ping a server. */
static char   g_webhook[512]     = {0};
static char   g_webhookLabel[64] = {0};
static int    g_webhookGap       = 15;   /* seconds between posts, at minimum */
static time_t g_webhookLast      = 0;

/* Forwarding cost is sources x listeners, so on a full server the difference
 * between "everyone" and "everyone in earshot" is the difference between tens of
 * megabits and a couple. A client whose position we do not know yet is sent the
 * music anyway -- failing open costs one client's worth of bandwidth, failing
 * closed would mean silence that looks like a bug. */
static int InRangeOf(const client_t* c, float ex, float ey, float ez, float range)
{
    float dx, dy, dz;
    if (!c->havePos) return 1;
    if (range <= 0.0f) return 1;            /* gating disabled */
    dx = c->lx - ex; dy = c->ly - ey; dz = c->lz - ez;
    return (dx*dx + dy*dy + dz*dz) <= (range * range);
}

static int InRange(const client_t* c, float ex, float ey, float ez)
{
    return InRangeOf(c, ex, ey, ez, g_range);
}

/* Why a packet was thrown away. "malformed" on its own sends you looking for a
 * bug; a version mismatch is by far the likeliest thing to go wrong in the
 * field and should say so in as many words, because the fix is a deployment
 * step rather than anything to debug. */
static const char* RejectReason(const void* buf, int len)
{
    static char msg[160];
    const bfr_header* h = (const bfr_header*)buf;

    if (len < (int)sizeof(bfr_header)) return "shorter than a header";
    if (len > BFR_MAX_PACKET)          return "larger than any packet we define";
    if (h->magic != BFR_MAGIC)         return "bad magic -- not one of ours";

    if (h->version != BFR_VERSION) {
        snprintf(msg, sizeof(msg),
                 "client speaks protocol v%u, this relay speaks v%d "
                 "-- update whichever is older; they must match",
                 (unsigned)h->version, BFR_VERSION);
        return msg;
    }
    if (h->length != (bfr_u16)len) {
        snprintf(msg, sizeof(msg),
                 "length field says %u but %d bytes arrived",
                 (unsigned)h->length, len);
        return msg;
    }
    switch (h->type) {
        case BFR_MSG_HELLO: return "HELLO of the wrong size";
        case BFR_MSG_STATE: return "STATE of the wrong size";
        case BFR_MSG_AUDIO: return "AUDIO frame sizes do not add up to the length";
        case BFR_MSG_BYE:   return "BYE of the wrong size";
        default:            return "unknown message type";
    }
}

/* JSON string escaping, for text that came off the wire.
 *
 * bfr_sanitise has already replaced anything non-printable, so this is about
 * the two characters that would break the document -- a quote and a backslash
 * -- rather than about control codes. It still handles them, because "already
 * sanitised" is an assumption made somewhere else and this is the last place
 * that can be sure. Truncates rather than overflows.
 *
 * Not static: the self-test below calls it, and a payload built from a hostile
 * title is exactly the thing worth having a test for. */
void WebhookEscape(const char* in, char* out, int cap)
{
    int o = 0;
    if (cap <= 0) return;
    if (!in) { out[0] = 0; return; }

    for (; *in && o < cap - 7; in++) {
        const unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') {
            out[o++] = '\\';
            out[o++] = (char)ch;
        } else if (ch == '\n') {
            out[o++] = '\\'; out[o++] = 'n';
        } else if (ch == '\r') {
            out[o++] = '\\'; out[o++] = 'r';
        } else if (ch == '\t') {
            out[o++] = '\\'; out[o++] = 't';
        } else if (ch < 0x20) {
            /* \u00XX, the only escape JSON offers for a bare control byte. */
            o += snprintf(out + o, (size_t)(cap - o), "\\u%04x", ch);
        } else {
            out[o++] = (char)ch;
        }
    }
    out[o] = 0;
}

/* The whole Discord payload for one announcement.
 *
 * allowed_mentions is not optional. Without it a client could name a file
 * "@everyone" and have the relay ping an entire Discord server on their
 * behalf -- the message text is attacker-controlled by construction, since
 * the whole point is to publish what somebody chose to play. */
void WebhookPayload(const char* name, const char* title, const char* label,
                    char* out, int cap)
{
    char en[BFR_NAME_MAX * 6 + 8];
    char et[BFR_TITLE_MAX * 6 + 8];
    char el[sizeof(g_webhookLabel) * 6 + 8];

    WebhookEscape(name,  en, (int)sizeof(en));
    WebhookEscape(title, et, (int)sizeof(et));
    WebhookEscape(label, el, (int)sizeof(el));

    if (el[0]) {
        snprintf(out, (size_t)cap,
                 "{\"username\":\"BF42Radio\",\"allowed_mentions\":{\"parse\":[]},"
                 "\"content\":\"**%s** is playing *%s* on **%s**\"}", en, et, el);
    } else {
        snprintf(out, (size_t)cap,
                 "{\"username\":\"BF42Radio\",\"allowed_mentions\":{\"parse\":[]},"
                 "\"content\":\"**%s** is playing *%s*\"}", en, et);
    }
}

/* Hands the payload to curl and forgets about it.
 *
 * Forked rather than called: a relay that stalls for a Discord round trip
 * stalls the audio it is forwarding, and Discord is entitled to take seconds.
 * The child never returns, the parent never waits, and SIGCHLD is ignored at
 * startup so nothing accumulates.
 *
 * The payload goes down a pipe rather than on the command line. It is well
 * under the 64 KB pipe buffer, so the write cannot block, and it means the
 * untrusted half of the message is never an argument to anything. */
static int WebhookPost(const char* name, const char* title, time_t now)
{
    char payload[1024];

    if (!g_webhook[0]) return 0;
    /* Not posted. The caller must NOT record the announcement as made -- it
     * committed the dedupe state first and then dropped the post here, so a
     * track that changed inside the throttle window was announced to nobody
     * and never retried. Returning the outcome is what turns the throttle from
     * "discard" into "defer": STATE keeps arriving five times a second, so the
     * next one after the window opens posts it. */
    if (g_webhookLast && (now - g_webhookLast) < g_webhookGap) return 0;
    g_webhookLast = now;

    WebhookPayload(name, title, g_webhookLabel, payload, (int)sizeof(payload));

#ifdef BFR_HAVE_WEBHOOK
    {
        int fds[2];
        pid_t pid;
        /* Nothing went out, so say so -- the caller keys "already announced"
         * off this and would otherwise record a post that never happened.
         *
         * g_webhookLast deliberately stays set: the window is spent either way.
         * That is the back-off. fork failing means the machine is out of
         * processes, and retrying five times a second is the last thing it
         * needs; the announcement is picked up by the next STATE after the
         * window reopens. */
        if (pipe(fds) != 0) return 0;

        pid = fork();
        if (pid < 0) { close(fds[0]); close(fds[1]); return 0; }

        if (pid == 0) {
            /* Child. Nothing it prints belongs in the relay's journal.
             *
             * open + dup2 rather than freopen: glibc marks freopen
             * warn_unused_result, and "handling" it here would be a lie --
             * there is nothing sensible to do about a failure between fork and
             * exec, and the child must not start writing errors to the very
             * stream it just failed to redirect. Redirecting the descriptors
             * directly says exactly that, and is what a forked child should be
             * touching anyway: no stdio locks, no buffers. */
            int devnull;
            close(fds[1]);
            dup2(fds[0], STDIN_FILENO);
            close(fds[0]);
            devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) close(devnull);
            }
            execlp("curl", "curl", "-s", "-m", "10", "-X", "POST",
                   "-H", "Content-Type: application/json",
                   "--data-binary", "@-", g_webhook, (char*)NULL);
            _exit(127);            /* no curl installed; nothing else to do */
        }

        close(fds[0]);
        /* Ignore a failed write: the child may already be gone, and an
         * announcement is the least important thing this process does. */
        if (write(fds[1], payload, strlen(payload)) < 0) { /* ignored */ }
        close(fds[1]);
    }
#endif

    if (g_verbose) { printf("    webhook: %s\n", payload); fflush(stdout); }
    return 1;
}

static const char* AddrText(const struct sockaddr_in* a)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%s:%u", inet_ntoa(a->sin_addr), ntohs(a->sin_port));
    return buf;
}

static int SameAddr(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* How many slots one IP may hold at once.
 *
 * The clientId is chosen by the client and nothing binds it to an address, so
 * without a cap a single player could take the whole table: 128 HELLOs with
 * made-up ids, refreshed every ten seconds to beat the timeout, is about 13
 * packets per second and 7 KB. The per-client rate limiter cannot stop it,
 * because it is keyed on the very field being varied -- every fake id gets its
 * own fresh budget.
 *
 * And the failure was silent in the worst way. A full table makes Acquire
 * return NULL, the HELLO handler never runs, no ack is sent, and every honest
 * player's Net_RelayAcked() stays false forever -- which since v9 gates all
 * outbound traffic. The radio would appear switched off for the entire server
 * with nothing in the journal to say why.
 *
 * 16 of 128 is the compromise. It is generous enough for a LAN party behind one
 * NAT -- which for this game is a real audience, not a hypothetical -- while
 * still forcing an attacker to bring eight distinct addresses before they can
 * fill the table. Cap it lower and the first sixteen-player LAN to join gets
 * locked out, which would be a self-inflicted version of the very outage this
 * is preventing. */
#define MAX_PER_ADDR 16

static int SameHost(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr;
}

/* Identity is the clientId, but the address is kept current: players reconnect
 * from a new source port all the time and should not become a second ghost. */
static client_t* Acquire(const struct sockaddr_in* from, bfr_u32 clientId, bfr_u32 roomId)
{
    int i, free_slot = -1, fromHost = 0, inRoom = 0;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!g_client[i].used) { if (free_slot < 0) free_slot = i; continue; }
        if (g_client[i].roomId == roomId) inRoom++;
        if (g_client[i].clientId == clientId) {
            /* An existing id may only be re-pointed by the host already using
             * it. Otherwise a spoofed HELLO could hijack somebody's slot and
             * redirect their traffic -- ids are observable, since STATE is
             * forwarded verbatim with the sender's id in the header. */
            if (!SameHost(&g_client[i].addr, from)) return NULL;
            g_client[i].addr   = *from;
            g_client[i].roomId = roomId;
            return &g_client[i];
        }
        if (SameHost(&g_client[i].addr, from)) fromHost++;
    }
    if (g_roomCap > 0 && inRoom >= g_roomCap) {
        static time_t lastRoomFull = 0;
        const time_t now = time(NULL);
        if (now - lastRoomFull >= 10) {
            printf("[!] room 0x%08X is at its %d-client cap; %s not admitted\n",
                   (unsigned)roomId, g_roomCap, AddrText(from));
            fflush(stdout);
            lastRoomFull = now;
        }
        return NULL;
    }
    if (fromHost >= MAX_PER_ADDR) {
        static time_t lastGripe = 0;
        const time_t now = time(NULL);
        if (now - lastGripe >= 10) {
            printf("[!] %s already holds %d slots; refusing more\n",
                   AddrText(from), fromHost);
            fflush(stdout);
            lastGripe = now;
        }
        return NULL;
    }
    if (free_slot < 0) {
        /* Say so. This used to be a bare `continue` at the call site, which
         * meant a full table looked exactly like a working relay that nobody
         * was using. */
        static time_t lastFull = 0;
        const time_t now = time(NULL);
        if (now - lastFull >= 10) {
            printf("[!] client table full (%d); %s not admitted\n",
                   MAX_CLIENTS, AddrText(from));
            fflush(stdout);
            lastFull = now;
        }
        return NULL;
    }

    memset(&g_client[free_slot], 0, sizeof(client_t));
    g_client[free_slot].used     = 1;
    g_client[free_slot].addr     = *from;
    g_client[free_slot].clientId = clientId;
    g_client[free_slot].roomId   = roomId;
    return &g_client[free_slot];
}

static void DropFrom(const struct sockaddr_in* from, bfr_u32 clientId)
{
    int i;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_client[i].used && g_client[i].clientId == clientId) {
            if (from && !SameHost(&g_client[i].addr, from)) continue;
            printf("[-] %s (%s) left\n", g_client[i].name, AddrText(&g_client[i].addr));
            g_client[i].used = 0;
        }
    }
}

/* Returns 0 when the client is over its budget. A radio sends about five
 * packets a second; anything an order of magnitude above that is either broken
 * or hostile, and either way should not be amplified to everyone else. */
static int RateOk(client_t* c, time_t now)
{
    if (c->rateWindow != now) { c->rateWindow = now; c->rateCount = 0; }
    return ++c->rateCount <= RATE_LIMIT_PPS;
}

/* Periodic throughput report. Prints only clients that actually sent audio in
 * the window, so an idle server stays quiet. Counters reset each window, which
 * makes this a rate rather than a total. */
static void ReportStats(int windowSecs)
{
    int i, any = 0;
    unsigned long totalFwd = 0;

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!g_client[i].used || g_client[i].audioPackets == 0) continue;
        if (!any) { printf("--- audio, last %ds ---\n", windowSecs); any = 1; }
        printf("    %-16s in %6.1f kbps  relayed %6.1f kbps  %lu pkt (%.0f/s)\n",
               g_client[i].name,
               g_client[i].audioBytesIn  * 8.0 / windowSecs / 1000.0,
               g_client[i].audioBytesFwd * 8.0 / windowSecs / 1000.0,
               g_client[i].audioPackets,
               (double)g_client[i].audioPackets / windowSecs);
        if (g_client[i].fileBytesFwd)
            printf("    %-16s file transfer %6.1f kB/s\n", "",
                   g_client[i].fileBytesFwd / (double)windowSecs / 1024.0);
        totalFwd += g_client[i].audioBytesFwd + g_client[i].fileBytesFwd;
        g_client[i].audioBytesIn = g_client[i].audioBytesFwd = 0;
        g_client[i].audioPackets = g_client[i].fileBytesFwd = 0;
    }
    if (any)
        printf("    %-16s %6.1f kB/s egress\n", "TOTAL",
               totalFwd / (double)windowSecs / 1024.0);
    if (any) fflush(stdout);
}

static void Sweep(time_t now)
{
    int i;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!g_client[i].used) continue;
        if (now - g_client[i].lastSeen > CLIENT_TIMEOUT_S) {
            printf("[-] %s (%s) timed out\n",
                   g_client[i].name, AddrText(&g_client[i].addr));
            g_client[i].used = 0;
        }
    }
}

/* Which game this build relays for. One source, two binaries: the protocol is
 * identical and the relay never looks inside a packet, so the only differences
 * are the name it prints and the port it binds by default.
 *
 * The default port is the game server's own port plus the client's PortOffset,
 * which is the release year of the game -- 14567+1942 for BF1942, 15567+2004
 * for Vietnam. Two arbitrary numbers would have done, but deriving them this
 * way means a server admin can work out the relay port without looking it up,
 * and the two can never collide on a box running both games. */
#if defined(BFR_DAEMON_BFV)
  #define DAEMON_NAME    "bfvradiod"
  #define DAEMON_GAME    "Battlefield Vietnam"
  #define DAEMON_PORT    17571
  #define DAEMON_GAME_PORT 15567
  #define DAEMON_OFFSET  2004
#else
  #define DAEMON_NAME    "bf42radiod"
  #define DAEMON_GAME    "Battlefield 1942"
  #define DAEMON_PORT    16509
  #define DAEMON_GAME_PORT 14567
  #define DAEMON_OFFSET  1942
#endif

int main(int argc, char** argv)
{
    SOCKTYPE s;
    struct sockaddr_in bindAddr;
    unsigned short port = DAEMON_PORT;
    int i;
    time_t lastSweep, lastStats;

    /* A hidden mode that builds one announcement and prints it. It exists so
     * the escaping can be tested from the relay test suite -- including on
     * Windows, where the posting itself is not built -- because the input to
     * it is a song title chosen by a stranger. */
    if (argc >= 4 && strcmp(argv[1], "--test-webhook") == 0) {
        char payload[1024];
        WebhookPayload(argv[2], argv[3], argc >= 5 ? argv[4] : "",
                       payload, (int)sizeof(payload));
        printf("%s\n", payload);
        return 0;
    }

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) g_verbose = 1;
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) g_range = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "-rv") == 0 && i + 1 < argc) g_voiceRange = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            g_roomCap = atoi(argv[++i]);
            if (g_roomCap < 0) g_roomCap = 0;
            if (g_roomCap > MAX_CLIENTS) g_roomCap = MAX_CLIENTS;
        }
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
            strncpy(g_webhook, argv[++i], sizeof(g_webhook) - 1);
            g_webhook[sizeof(g_webhook) - 1] = 0;
        }
        else if (strcmp(argv[i], "-wn") == 0 && i + 1 < argc) {
            strncpy(g_webhookLabel, argv[++i], sizeof(g_webhookLabel) - 1);
            g_webhookLabel[sizeof(g_webhookLabel) - 1] = 0;
        }
        else if (strcmp(argv[i], "-wg") == 0 && i + 1 < argc) {
            g_webhookGap = atoi(argv[++i]);
            if (g_webhookGap < 5) g_webhookGap = 5;   /* Discord rate limits */
        }
        else port = (unsigned short)atoi(argv[i]);
    }
    if (port == 0) {
        fprintf(stderr, "usage: " DAEMON_NAME " [port] [-r range] [-rv range] [-v]\n"
                        "  port      default %u = a " DAEMON_GAME " server on %u\n"
                        "            plus the client's default PortOffset of %u\n"
                        "  -r range  world units a radio carries; 0 disables range\n"
                        "            gating and relays every radio to everyone\n"
                        "            (default %.0f)\n"
                        "  -rv range the same for speech, which carries less far\n"
                        "            (default %.0f)\n"
                        "  -c n      max clients in any ONE room, so a public relay\n"
                        "            serving many servers cannot be filled by one of\n"
                        "            them (default %d, 0 disables)\n"
                        "  -v        log every forwarded update\n"
                        "  -w url    post what is playing to a Discord webhook\n"
                        "            (needs the curl binary; off by default)\n"
                        "  -wn name  server name to include in those posts\n"
                        "  -wg secs  minimum gap between posts (default %d, min 5)\n",
                        DAEMON_PORT, DAEMON_GAME_PORT, DAEMON_OFFSET,
                        BFR_DEFAULT_RANGE, BFR_VOICE_RANGE, g_roomCap, g_webhookGap);
        return 1;
    }

#ifdef BFR_WINDOWS
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            fprintf(stderr, "WSAStartup failed\n");
            return 1;
        }
    }
#endif

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BADSOCK) { perror("socket"); return 1; }

    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family      = AF_INET;
    bindAddr.sin_addr.s_addr = INADDR_ANY;
    bindAddr.sin_port        = htons(port);
    if (bind(s, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        perror("bind");
        CLOSESOCK(s);
        return 1;
    }

    memset(g_client, 0, sizeof(g_client));
    lastSweep = lastStats = time(NULL);

    if (g_webhook[0]) {
#ifdef BFR_HAVE_WEBHOOK
        /* Reap the curl children automatically. Without this every
         * announcement would leave a zombie until the relay exited, and a
         * long-running relay would eventually run the process table out. */
        signal(SIGCHLD, SIG_IGN);

        /* And do not die writing to a child that has already gone.
         *
         * This is not a corner case: if curl is NOT INSTALLED, execlp fails,
         * the child exits immediately, and the parent's write to the pipe
         * lands on a reader that no longer exists -- which by default is
         * SIGPIPE, which by default kills the relay. A missing optional
         * dependency would take the whole radio down with it, fifteen seconds
         * after the first person played a song. */
        signal(SIGPIPE, SIG_IGN);

        /* Keep the listening socket out of the forked curl. It is harmless
         * while curl is alive, but curl may sit there for the full ten-second
         * timeout, and a relay restarting inside that window would find its
         * own port still held open by a copy of the fd it never meant to
         * share. Set once, so every future fork inherits the right behaviour
         * rather than having to remember. */
        fcntl(s, F_SETFD, FD_CLOEXEC);
        printf("announcing to a Discord webhook%s%s, at most one post per %ds\n",
               g_webhookLabel[0] ? " as " : "",
               g_webhookLabel[0] ? g_webhookLabel : "",
               g_webhookGap);
#else
        /* No fork here, so nothing is delivered -- but the DECIDING half still
         * runs, and is still worth running. Which track changes are worth
         * announcing, and how the throttle interacts with the per-client
         * dedupe, is the part that had a real bug in it, and this is the build
         * the test suite can drive. Clearing the URL instead would switch that
         * logic off on the only machine able to exercise it.
         *
         * Under -v each decision prints, so a dry run on Windows shows exactly
         * what a Linux relay would have posted. */
        printf("NOTE: -w needs fork() and the curl binary, which this build "
               "does not have. Announcements will be DECIDED and logged but "
               "NOT delivered.\n");
#endif
    }
    printf(DAEMON_NAME " (" DAEMON_GAME ") listening on UDP %u "
           "(protocol v%d, state is %d bytes, range %.0f music / %.0f voice, "
           "%d clients", port, BFR_VERSION, (int)sizeof(bfr_state),
           g_range, g_voiceRange, MAX_CLIENTS);
    if (g_roomCap > 0) printf(", %d per room", g_roomCap);
    printf(")\n");
    fflush(stdout);

    for (;;) {
        char buf[BFR_MAX_PACKET];
        struct sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        bfr_header* h;
        client_t* c;
        time_t now;
        int n;

        /* A one-second receive timeout keeps the timeout sweep running even on
         * a completely idle server. */
        {
            struct timeval tv;
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(s, &rd);
            tv.tv_sec = 1;
            tv.tv_usec = 0;
            if (select((int)s + 1, &rd, NULL, NULL, &tv) <= 0) {
                now = time(NULL);
                if (now != lastSweep) {
                    Sweep(now);
                    if (g_verbose && now - lastStats >= STATS_WINDOW_S) {
                        ReportStats((int)(now - lastStats));
                        lastStats = now;
                    }
                    lastSweep = now;
                }
                continue;
            }
        }

        n = (int)recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromLen);
        if (n <= 0) continue;
        now = time(NULL);

        /* Tell a mismatched client why, rather than leaving them staring at a
         * feature that appears to do nothing. Rate-limited hard: a stale client
         * retries several times a second and does not need an answer to each. */
        {
            const bfr_header* bh = (const bfr_header*)buf;
            if (n >= (int)sizeof(bfr_header) && bh->magic == BFR_MAGIC &&
                bh->version != BFR_VERSION && bh->type != BFR_MSG_BADVER) {
                static time_t lastTold = 0;
                if (now != lastTold) {
                    bfr_badversion reply;
                    memset(&reply, 0, sizeof(reply));
                    reply.hdr.magic   = BFR_MAGIC;
                    reply.hdr.version = BFR_VERSION;
                    reply.hdr.type    = BFR_MSG_BADVER;
                    reply.hdr.length  = sizeof(reply);
                    sendto(s, (const char*)&reply, sizeof(reply), 0,
                           (struct sockaddr*)&from, sizeof(from));
                    lastTold = now;
                }
            }
        }

        if (!bfr_valid(buf, n, 0)) {
            /* Always reported, not just under -v: if this is firing, nothing
             * works at all, and it is exactly the case where you most want a
             * line in the journal. Throttled hard, because a mismatched client
             * retries several times a second and would otherwise bury the log
             * in the same message. */
            static time_t lastReject = 0;
            static unsigned suppressed = 0;
            if (now != lastReject && now - lastReject >= 5) {
                printf("[!] rejected %d bytes from %s: %s\n",
                       n, AddrText(&from), RejectReason(buf, n));
                if (suppressed)
                    printf("    (%u more suppressed in the last %ds)\n",
                           suppressed, (int)(now - lastReject));
                fflush(stdout);
                lastReject = now;
                suppressed = 0;
            } else {
                suppressed++;
            }
            continue;
        }
        h = (bfr_header*)buf;

        /* A BYE only counts from the host that owns the id. Otherwise anyone
         * could evict anyone else by echoing back an id they saw in a
         * forwarded STATE. */
        if (h->type == BFR_MSG_BYE) { DropFrom(&from, h->clientId); continue; }

        c = Acquire(&from, h->clientId, h->roomId);
        if (!c) continue;                      /* table full */
        if (!RateOk(c, now)) continue;
        c->lastSeen = now;

        if (h->type == BFR_MSG_HELLO) {
            bfr_hello* hello = (bfr_hello*)buf;
            bfr_sanitise(hello->name, BFR_NAME_MAX);
            c->lx = hello->lx; c->ly = hello->ly; c->lz = hello->lz;
            c->havePos = (hello->flags & BFR_FLAG_NO_POS) ? 0 : 1;

            /* Answer it. Without this a client cannot distinguish a working
             * relay from a dead port -- it derives our address from the game
             * server's port and has no way to check anything is listening.
             * The count also tells it whether sending audio can achieve
             * anything, which HELLO alone cannot: HELLO is never forwarded, so
             * a listener who is not themselves playing is invisible. */
            {
                bfr_ack ack;
                int others = 0;
                memset(&ack, 0, sizeof(ack));
                for (i = 0; i < MAX_CLIENTS; i++) {
                    if (!g_client[i].used) continue;
                    if (g_client[i].roomId != h->roomId) continue;
                    /* By id, not address: a player who reconnects from a new
                     * source port keeps their id, and Acquire has already
                     * folded them back onto the one entry. Comparing addresses
                     * would count us as our own audience for a moment. */
                    if (g_client[i].clientId == h->clientId) continue;
                    others++;
                }
                ack.hdr.magic = BFR_MAGIC;
                ack.hdr.version = BFR_VERSION;
                ack.hdr.type = BFR_MSG_ACK;
                ack.hdr.length = (bfr_u16)sizeof(ack);
                ack.hdr.clientId = h->clientId;
                ack.hdr.roomId = h->roomId;
                ack.others = (bfr_u16)(others > 65535 ? 65535 : others);
                sendto(s, (const char*)&ack, sizeof(ack), 0,
                       (struct sockaddr*)&from, sizeof(from));
            }
            if (strcmp(c->name, hello->name) != 0) {
                strncpy(c->name, hello->name, BFR_NAME_MAX - 1);
                c->name[BFR_NAME_MAX - 1] = 0;
                printf("[+] %s (%s) joined room 0x%08X\n",
                       c->name, AddrText(&from), (unsigned)h->roomId);
                fflush(stdout);
            }
            continue;
        }

        /* Opus, for listeners who do not hold the song. Same range gate as
         * STATE and for the same reason -- this is the traffic that would
         * actually hurt if it went to everyone. The relay does not decode it,
         * look inside it, or care what it is; it only copies it onward. */
        if (h->type == BFR_MSG_AUDIO || h->type == BFR_MSG_VOICE ||
            h->type == BFR_MSG_ART) {
            /* Speech carries a shorter distance than a car stereo, so voice is
             * gated tighter than music. All three heads put pos and flags at
             * the same offset precisely so one branch covers them.
             *
             * Album art is gated exactly like the music it belongs to: it
             * should arrive when the song does and not otherwise, so a cover
             * never turns up for a radio too far away to hear. */
            const int isVoice = (h->type == BFR_MSG_VOICE);
            const int isArt   = (h->type == BFR_MSG_ART);
            const float* pos = isVoice ? &((bfr_voice_head*)buf)->x
                             : isArt   ? &((bfr_art_chunk*)buf)->x
                                       : &((bfr_audio_head*)buf)->x;
            const unsigned char sflags = isVoice ? ((bfr_voice_head*)buf)->flags
                                       : isArt   ? ((bfr_art_chunk*)buf)->flags
                                                 : ((bfr_audio_head*)buf)->flags;
            /* A sender who does not know where they are cannot be gated on
             * distance, so fail open -- mirrors the unknown-listener rule. */
            const float range = (sflags & BFR_FLAG_NO_POS)
                ? 0.0f : (isVoice ? g_voiceRange : g_range);

            c->audioBytesIn += (unsigned long)n;
            c->audioPackets++;
            for (i = 0; i < MAX_CLIENTS; i++) {
                if (!g_client[i].used) continue;
                if (g_client[i].roomId != h->roomId) continue;
                if (SameAddr(&g_client[i].addr, &from)) continue;
                if (!InRangeOf(&g_client[i], pos[0], pos[1], pos[2], range)) continue;
                sendto(s, buf, n, 0,
                       (struct sockaddr*)&g_client[i].addr, sizeof(struct sockaddr_in));
                c->audioBytesFwd += (unsigned long)n;
            }
            continue;
        }

        /* A quality report is addressed, not broadcast: it is one listener's
         * private answer to one sender, and it is what adaptive bitrate runs
         * on. Sending it to the room would be noise to everyone else. */
        if (h->type == BFR_MSG_REPORT || h->type == BFR_MSG_REQUEST
            || h->type == BFR_MSG_CHUNK) {
            /* All three are addressed to one client rather than the room. The
             * target sits at the same offset in each -- immediately after the
             * header -- which is deliberate, so the relay can route them
             * without knowing what any of them mean. */
            bfr_u32 target;
            memcpy(&target, (char*)buf + sizeof(bfr_header), sizeof(target));

            for (i = 0; i < MAX_CLIENTS; i++) {
                if (!g_client[i].used) continue;
                if (g_client[i].roomId != h->roomId) continue;
                if (g_client[i].clientId != target) continue;
                sendto(s, buf, n, 0,
                       (struct sockaddr*)&g_client[i].addr, sizeof(struct sockaddr_in));
                if (h->type == BFR_MSG_CHUNK) c->fileBytesFwd += (unsigned long)n;
                break;
            }
            continue;
        }

        /* An offer goes to the room, range-gated like everything else: only
         * people close enough to hear the music have any use for the file. */
        if (h->type == BFR_MSG_OFFER) {
            for (i = 0; i < MAX_CLIENTS; i++) {
                if (!g_client[i].used) continue;
                if (g_client[i].roomId != h->roomId) continue;
                if (SameAddr(&g_client[i].addr, &from)) continue;
                sendto(s, buf, n, 0,
                       (struct sockaddr*)&g_client[i].addr, sizeof(struct sockaddr_in));
            }
            continue;
        }

        if (h->type == BFR_MSG_STATE) {
            bfr_state* st = (bfr_state*)buf;
            bfr_sanitise(st->name,  BFR_NAME_MAX);
            bfr_sanitise(st->title, BFR_TITLE_MAX);
            if (c->name[0] == 0) {
                strncpy(c->name, st->name, BFR_NAME_MAX - 1);
                c->name[BFR_NAME_MAX - 1] = 0;
            }

            /* Announce a track CHANGE, not a track. STATE arrives five times a
             * second for as long as something is playing, so the comparison is
             * what turns a stream of updates into an event. A stop is recorded
             * too -- by clearing the note -- so putting the same song back on
             * later announces again. */
            if (g_webhook[0]) {
                if ((st->flags & BFR_FLAG_PLAYING) && st->title[0]) {
                    /* Record it only once it has actually gone out. Committing
                     * first meant a post the throttle dropped was lost for
                     * good: the dedupe said "already announced" and the retry
                     * never came, so skipping two tracks inside one window
                     * announced neither, and the channel stayed silent long
                     * after the window reopened. */
                    if (strcmp(c->announced, st->title) != 0 &&
                        WebhookPost(st->name, st->title, now)) {
                        strncpy(c->announced, st->title, BFR_TITLE_MAX - 1);
                        c->announced[BFR_TITLE_MAX - 1] = 0;
                    }
                } else {
                    c->announced[0] = 0;
                }
            }

            /* Relay verbatim to everyone else in the same room who is close
             * enough to hear it. The sender's own clientId travels with it,
             * which is how receivers tell radios apart and ignore their own
             * echo. A stop (PLAYING clear) goes to everyone regardless -- a
             * listener who has just driven out of range must still be told to
             * stop, or they would hold the last thing they heard forever. */
            {
                const int isStop  = (st->flags & BFR_FLAG_PLAYING) == 0;
                const int noPos   = (st->flags & BFR_FLAG_NO_POS)  != 0;
                /* No position means no gate: see BFR_FLAG_NO_POS. */
                const int ungated = isStop || noPos;
                int sent = 0, skipped = 0;
                for (i = 0; i < MAX_CLIENTS; i++) {
                    if (!g_client[i].used) continue;
                    if (g_client[i].roomId != h->roomId) continue;
                    if (SameAddr(&g_client[i].addr, &from)) continue;
                    if (!ungated && !InRange(&g_client[i], st->x, st->y, st->z)) {
                        skipped++;
                        continue;
                    }
                    sendto(s, buf, n, 0,
                           (struct sockaddr*)&g_client[i].addr,
                           sizeof(struct sockaddr_in));
                    sent++;
                }
                if (g_verbose && (st->flags & BFR_FLAG_PLAYING)) {
                    char where[32];
                    if (noPos) snprintf(where, sizeof(where), "@? (no position)");
                    else snprintf(where, sizeof(where), "@%.0f,%.0f,%.0f",
                                  st->x, st->y, st->z);
                    printf("    %-16s %-32s %-16s -> %d sent, %d out of range\n",
                           c->name, st->title, where, sent, skipped);
                    fflush(stdout);
                }
            }
        }

        if (now != lastSweep) { Sweep(now); lastSweep = now; }
    }
}
