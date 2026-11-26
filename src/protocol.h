/* BF42Radio wire protocol -- shared by the client DLL and the relay daemon.
 *
 * Plain C, no dependencies, so the daemon builds on Linux with cc and nothing
 * else. Both ends are little-endian x86/x64 in every deployment that matters,
 * so the structs are packed and sent as-is rather than run through a
 * serialiser; the magic and version fields catch anything unexpected.
 *
 * The design point worth remembering: a STATE message carries a content HASH
 * and a world POSITION, never a filename and never audio.
 *
 *   - the hash lets a receiver look the song up in ITS OWN library. Remote
 *     input is an identifier, never a path, so there is no traversal to get
 *     wrong and nothing is ever opened because a stranger named it.
 *   - the position means a receiver never has to find the sender's vehicle in
 *     its own game memory. Audio positioning tolerates far more error than
 *     rendering does, so a few updates a second is inaudible.
 *
 * That is also why this is cheap: ~140 bytes at 5 Hz per playing client, versus
 * roughly 8 KB/s per source to actually stream the audio.
 */

#ifndef BF42RADIO_PROTOCOL_H
#define BF42RADIO_PROTOCOL_H

#ifdef _MSC_VER
typedef unsigned __int8  bfr_u8;
typedef unsigned __int16 bfr_u16;
typedef unsigned __int32 bfr_u32;
typedef unsigned __int64 bfr_u64;
#else
#include <stdint.h>
typedef uint8_t  bfr_u8;
typedef uint16_t bfr_u16;
typedef uint32_t bfr_u32;
typedef uint64_t bfr_u64;
#endif

#define BFR_MAGIC        0x44524642u   /* "BFRD" */
#define BFR_VERSION      9
#define BFR_DEFAULT_PORT_OFFSET 1942   /* relay port = game port + this */

/* How far a radio carries, as far as the relay is concerned. Deliberately a bit
 * wider than the client's MaxDistance so a listener crossing the boundary is
 * already receiving by the time they can hear anything. */
#define BFR_DEFAULT_RANGE 220.0f

#define BFR_MSG_HELLO    1
#define BFR_MSG_STATE    2
#define BFR_MSG_BYE      3
#define BFR_MSG_AUDIO    4
#define BFR_MSG_REPORT   5
#define BFR_MSG_OFFER    6
#define BFR_MSG_REQUEST  7
#define BFR_MSG_CHUNK    8
#define BFR_MSG_VOICE    9
#define BFR_MSG_BADVER   10
#define BFR_MSG_ART      11
#define BFR_MSG_ACK      12

/* Proximity voice. Same Opus machinery as the music, tuned differently:
 * OPUS_APPLICATION_VOIP at a fraction of the bitrate, DTX so silence costs
 * almost nothing, and a much shorter range -- shouting does not carry as far as
 * a car stereo. It attaches to the PLAYER rather than the vehicle. */
#define BFR_VOICE_RANGE   90.0f
#define BFR_VOICE_MAX_FRAME 160     /* 64 kbps ceiling at 20 ms */

/* File transfer, so a song only ever has to be streamed once.
 *
 * Opus covers the gap immediately while the original file arrives in the
 * background; once it lands and its hash checks out, the hash path takes over
 * and every later play of that song costs nothing at all.
 *
 * 1024-byte chunks keep a chunk packet inside one MTU. The format is an ENUM,
 * not an extension string: the receiver names the cached file after its own
 * hash and picks the suffix from this fixed set, so nothing a sender says ever
 * becomes part of a path. */
#define BFR_CHUNK_BYTES   1024
#define BFR_FMT_MP3       0
#define BFR_FMT_WAV       1
#define BFR_FMT_FLAC      2
#define BFR_FMT_COUNT     3

/* A single file may not exceed this. Bounds both the transfer and how much of
 * a stranger's data we will ever hold. */
#define BFR_MAX_FILE      (24u * 1024u * 1024u)

/* Album art, downscaled and re-encoded by the sender before it ever goes on
 * the wire. 256x256 at JPEG q85 lands around 16 KB -- sixteen chunks -- which
 * is small enough that a periodic re-broadcast covers packet loss and late
 * arrivals without needing a request protocol.
 *
 * 65535 and not a round 64 KB, because bfr_art_chunk::totalBytes is a u16 and
 * 65536 is the one value it cannot say. A cover that encoded to exactly 64 KB
 * passed the sender's cap, truncated to zero on assignment, and was then
 * rejected by every receiver -- so it re-broadcast a wasted 64 KB every six
 * seconds, forever, logging a misleading "unknown message type" each time.
 * Vanishingly rare, and exactly the kind of thing nobody would ever find.
 *
 * gcc found the other half of it: a ceiling the field cannot reach makes the
 * range check below dead code, which is what -Wtype-limits was pointing at. */
#define BFR_ART_MAX_BYTES 65535u
#define BFR_ART_MAX_CHUNKS 64

/* The bound above is now enforced by the WIDTH of totalBytes rather than by a
 * comparison, so bfr_valid does not test it. That is only safe while the
 * ceiling stays at what a u16 can hold: drop it, and art larger than the new
 * limit would sail straight through unchecked. This fails the build in that
 * case, which is the only way the deletion stays honest. */
typedef char bfr_art_bound_is_the_field_width[
    (BFR_ART_MAX_BYTES >= 0xFFFFu) ? 1 : -1];

/* Opus, for listeners who do not have the song. 48 kHz mono is Opus's native
 * rate and the radio is mono anyway; two 20 ms frames per datagram trades a
 * little latency for half the packet overhead.
 *
 * 640 bytes per 20 ms frame is 256 kbps, and that number is not arbitrary: two
 * frames plus the header comes to 1320 bytes, which is the most that still fits
 * in one 1500-byte MTU. Above it every packet splits into two IP fragments and
 * losing either one destroys the whole datagram -- loss behaviour gets sharply
 * worse exactly where you were trying to buy quality. It is a ceiling, not a
 * target: at the default 128 kbps a frame is about 320 bytes. */
#define BFR_OPUS_RATE        48000
#define BFR_OPUS_FRAME       960     /* samples per frame = 20 ms */
#define BFR_FRAMES_PER_PKT   2       /* 40 ms per datagram */
#define BFR_OPUS_MAX_FRAME   640

#define BFR_NAME_MAX     24
#define BFR_TITLE_MAX    64

#define BFR_FLAG_PLAYING    0x01
#define BFR_FLAG_IN_VEHICLE 0x02

/* "I do not know where I am."
 *
 * The origin is a perfectly ordinary map coordinate, so it cannot double as
 * "unknown" -- and for a while it was doing exactly that. A client sitting in
 * the menu, or one whose entity chain has not resolved a player yet, published
 * (0,0,0) and the relay dutifully measured everyone's distance to the corner of
 * the map and dropped them all. The symptom was a single line of relay stats
 * reading "0 sent, 1 out of range" and absolutely nothing else.
 *
 * So say it explicitly. The relay's rule for an unknown position is to fail
 * open -- forward regardless of distance -- which it already did for listeners
 * it had never heard a position from. Sending the music to one client that
 * might be far away costs a little bandwidth; silently dropping it looks
 * exactly like the feature being broken. */
#define BFR_FLAG_NO_POS     0x04

/* Anything larger than this is not one of ours. Sized for a full audio packet
 * at the 256 kbps ceiling -- 40 + 2*640 = 1320 -- which still leaves room
 * inside a 1500-byte MTU after IP and UDP take their 28. */
#define BFR_MAX_PACKET   1400

#pragma pack(push, 1)

typedef struct {
    bfr_u32 magic;
    bfr_u8  version;
    bfr_u8  type;
    bfr_u16 length;     /* total bytes, header included */
    bfr_u32 clientId;   /* random per session; identifies a sender */
    bfr_u32 roomId;     /* hash of the game server endpoint -- see bfr_room_id */
} bfr_header;

/* "I cannot speak your protocol version."
 *
 * The one message that must be parseable by a client of ANY version, because it
 * exists precisely for the case where the versions disagree. Anyone handling it
 * therefore checks magic and type BEFORE version -- the opposite of bfr_valid's
 * order, and deliberate. Nothing beyond the header is ever added to it, for the
 * same reason: every future version has to be able to read this one.
 *
 * Without it a stale client simply never connects, which on screen looks
 * exactly like the feature being switched off. */
typedef struct {
    bfr_header hdr;        /* hdr.version is OURS, so they learn what to match */
} bfr_badversion;

/* Presence, and where the listener is standing.
 *
 * The position is here rather than in STATE because a client that is not
 * playing anything stops sending STATE entirely -- that is the whole point of
 * the fan-out fix -- yet the relay still needs to know where it is in order to
 * decide who is close enough to be sent someone else's music. HELLO goes out a
 * couple of times a second and is never forwarded, so it costs the relay
 * inbound bandwidth only. */
typedef struct {
    bfr_header hdr;
    char       name[BFR_NAME_MAX];
    float      lx, ly, lz;      /* listener position, world units */
    bfr_u8     flags;           /* BFR_FLAG_NO_POS: lx/ly/lz are meaningless */
} bfr_hello;

typedef struct {
    bfr_header hdr;
    bfr_u64    trackHash;    /* 0 means "not playing" */
    bfr_u32    positionMs;
    bfr_u32    lengthMs;
    float      x, y, z;      /* emitter, in world units */
    float      vx, vy, vz;   /* emitter velocity, for Doppler */
    bfr_u8     flags;
    bfr_u8     reserved[3];
    char       name[BFR_NAME_MAX];
    char       title[BFR_TITLE_MAX];   /* display only; never used as a path */
} bfr_state;

/* Compressed audio, for a listener who does not hold the song locally.
 *
 * Variable length: this head is followed by `frames` Opus frames packed end to
 * end, whose byte counts are in size[]. hdr.length covers the lot.
 *
 * The emitter position rides along so a streamed radio can be placed even
 * between STATE updates -- and so a receiver never needs the sender's vehicle.
 */
typedef struct {
    bfr_header hdr;
    bfr_u32    seq;          /* packet counter; gaps mean loss */
    bfr_u8     frames;
    bfr_u8     flags;        /* BFR_FLAG_NO_POS: x/y/z are meaningless */
    bfr_u8     reserved[2];
    float      x, y, z;
    bfr_u16    size[BFR_FRAMES_PER_PKT];
    /* opus frames follow */
} bfr_audio_head;

/* A listener telling a sender how their stream is arriving.
 *
 * The sender cannot see its own packet loss -- only the far end knows what went
 * missing -- so without this, adaptive bitrate has nothing to adapt to. Unlike
 * everything else this is addressed: the relay forwards it to targetClientId
 * alone rather than to the room, because it is a private answer to one sender.
 */
typedef struct {
    bfr_header hdr;
    bfr_u32    targetClientId;   /* whose stream this report is about */
    bfr_u16    concealedTenths;  /* concealed frames, in tenths of a percent */
    bfr_u16    bufferedMs;
    bfr_u32    kbps;             /* measured arrival rate */
} bfr_report;

/* "I have this song as a real file, if you want it." Broadcast to the room. */
typedef struct {
    bfr_header hdr;
    bfr_u64    hash;
    bfr_u32    size;
    bfr_u32    chunks;
    bfr_u8     format;        /* BFR_FMT_*, never an extension string */
    bfr_u8     reserved[3];
} bfr_file_offer;

/* "Send me these chunks." Addressed to the offering client. Also used to chase
 * whatever did not arrive the first time, which is what makes this reliable
 * over UDP without an ack per chunk. */
typedef struct {
    bfr_header hdr;
    bfr_u32    targetClientId;
    bfr_u64    hash;
    bfr_u32    firstChunk;
    bfr_u16    count;
    bfr_u16    reserved;
} bfr_file_request;

/* Someone talking. Shaped like an audio packet, plus the speaker's name.
 *
 * The name rides along because a player who only ever talks never sends a STATE
 * and would otherwise be an anonymous voice from nowhere. At ~120 bytes of Opus
 * per packet the extra 24 is noise, and it saves needing presence forwarded to
 * the whole room -- which is exactly the fan-out the relay exists to avoid. */
typedef struct {
    bfr_header hdr;
    bfr_u32    seq;
    bfr_u8     frames;
    bfr_u8     flags;            /* same offset as bfr_audio_head::flags */
    bfr_u8     reserved[2];
    float      x, y, z;          /* the speaker, not their vehicle */
    bfr_u16    size[BFR_FRAMES_PER_PKT];
    char       name[BFR_NAME_MAX];
    /* opus frames follow */
} bfr_voice_head;

/* "I am here, and this is who else is."
 *
 * The relay's answer to HELLO, and the only message it originates besides
 * BADVER. It exists because a client otherwise cannot tell a working relay from
 * a port with nothing behind it: the address is DERIVED from the game server's
 * port arithmetically, never verified, so a server with no relay looks
 * identical to a quiet one.
 *
 * That cost real bandwidth. A client with no relay still encoded Opus and fired
 * roughly 155 kbps into a dead port for as long as it played, because the only
 * test before sending was "do I have an address".
 *
 * `others` is how many OTHER clients share the room. It answers the second
 * question too -- whether anything we send can possibly be heard -- which HELLO
 * alone cannot, since HELLO is never forwarded and a silent listener is
 * therefore invisible to everyone else. */
typedef struct {
    bfr_header hdr;
    bfr_u16    others;       /* others in this room, excluding the recipient */
    bfr_u16    reserved;
} bfr_ack;

/* One piece of a track's album art.
 *
 * The prefix up to and including x/y/z is deliberately identical to
 * bfr_audio_head and bfr_voice_head, so the relay reads the position and flags
 * for all three with one branch and gates art on distance exactly as it gates
 * the music it belongs to -- art arrives when the song does, and not otherwise.
 *
 * Keyed on the track hash rather than on the sender, so a listener caches each
 * cover once no matter how many people play that song or how often they come
 * back into range. */
typedef struct {
    bfr_header hdr;
    bfr_u32    seq;          /* unused; keeps the shared prefix aligned */
    bfr_u8     chunks;       /* pieces in the whole image */
    bfr_u8     flags;        /* same offset as bfr_audio_head::flags */
    bfr_u8     index;        /* which piece this is, 0-based */
    bfr_u8     reserved;
    float      x, y, z;      /* same offset as bfr_audio_head::x */
    bfr_u64    hash;         /* the track this art belongs to */
    bfr_u16    totalBytes;   /* the whole image, so a receiver can size a buffer */
    bfr_u16    bytes;        /* payload in THIS packet */
    /* `bytes` of JPEG follow */
} bfr_art_chunk;

/* One chunk of the file, addressed back to whoever asked. */
typedef struct {
    bfr_header hdr;
    bfr_u32    targetClientId;
    bfr_u64    hash;
    bfr_u32    index;
    bfr_u16    bytes;
    bfr_u16    reserved;
    /* payload follows: `bytes` of file data */
} bfr_file_chunk;

#pragma pack(pop)

/* True if this is a version complaint, whoever speaks what. Checked before
 * bfr_valid, which would reject it on the very difference it reports. */
static inline int bfr_is_badversion(const void* buf, int len)
{
    const bfr_header* h = (const bfr_header*)buf;
    if (len < (int)sizeof(bfr_header)) return 0;
    return h->magic == BFR_MAGIC && h->type == BFR_MSG_BADVER;
}

/* Rooms are scoped to the game server, so two servers sharing one relay do not
 * hear each other. */
/* These are `static inline` rather than plain `static` so that a translation
 * unit which uses only some of them -- the daemon never needs bfr_room_id --
 * does not draw an unused-function warning out of gcc. */
static inline bfr_u32 bfr_room_id(bfr_u32 ipv4, bfr_u16 port)
{
    bfr_u32 h = 2166136261u;
    int i;
    for (i = 0; i < 4; i++) { h ^= (ipv4 >> (i * 8)) & 0xFF; h *= 16777619u; }
    for (i = 0; i < 2; i++) { h ^= (port >> (i * 8)) & 0xFF; h *= 16777619u; }
    return h;
}

/* Text arriving from the network is displayed on screen, so it is forced to
 * printable ASCII and terminated before it goes anywhere near the UI. Callers
 * must run this on every string field of every received packet. */
static inline void bfr_sanitise(char* s, int cap)
{
    int i;
    if (cap <= 0) return;
    s[cap - 1] = 0;
    for (i = 0; i < cap - 1; i++) {
        if (s[i] == 0) return;
        if (s[i] < 0x20 || (unsigned char)s[i] > 0x7E) s[i] = '?';
    }
}

/* Shape check. Does not validate the room -- the relay does that. */
static inline int bfr_valid(const void* buf, int len, int type)
{
    const bfr_header* h = (const bfr_header*)buf;
    if (len < (int)sizeof(bfr_header) || len > BFR_MAX_PACKET) return 0;
    if (h->magic != BFR_MAGIC || h->version != BFR_VERSION) return 0;
    if (h->length != (bfr_u16)len) return 0;
    if (type && h->type != type) return 0;

    if (h->type == BFR_MSG_STATE   && len != (int)sizeof(bfr_state))        return 0;
    if (h->type == BFR_MSG_HELLO   && len != (int)sizeof(bfr_hello))        return 0;
    if (h->type == BFR_MSG_REPORT  && len != (int)sizeof(bfr_report))       return 0;
    if (h->type == BFR_MSG_REQUEST && len != (int)sizeof(bfr_file_request)) return 0;

    if (h->type == BFR_MSG_OFFER) {
        const bfr_file_offer* o = (const bfr_file_offer*)buf;
        if (len != (int)sizeof(bfr_file_offer)) return 0;
        if (o->size == 0 || o->size > BFR_MAX_FILE) return 0;
        if (o->format >= BFR_FMT_COUNT) return 0;
        /* The chunk count has to be exactly what the size implies, or a
         * receiver sizing a bitmap from it could be talked into the wrong
         * allocation. */
        if (o->chunks != (o->size + BFR_CHUNK_BYTES - 1) / BFR_CHUNK_BYTES) return 0;
    }

    /* A chunk is variable length, so its bounds are computed. `bytes` is what
     * decides where the payload ends and how far into a reassembly buffer it
     * gets written, so it is pinned to the declared length here before anyone
     * downstream trusts it. */
    if (h->type == BFR_MSG_VOICE) {
        const bfr_voice_head* v = (const bfr_voice_head*)buf;
        int i, total = 0;
        if (len < (int)sizeof(bfr_voice_head)) return 0;
        if (v->frames == 0 || v->frames > BFR_FRAMES_PER_PKT) return 0;
        for (i = 0; i < v->frames; i++) {
            if (v->size[i] == 0 || v->size[i] > BFR_VOICE_MAX_FRAME) return 0;
            total += v->size[i];
        }
        if (len != (int)sizeof(bfr_voice_head) + total) return 0;
    }

    if (h->type == BFR_MSG_ACK && len != (int)sizeof(bfr_ack)) return 0;
    if (h->type == BFR_MSG_ART) {
        const bfr_art_chunk* a = (const bfr_art_chunk*)buf;
        if (len < (int)sizeof(bfr_art_chunk)) return 0;
        if (a->bytes == 0 || a->bytes > BFR_CHUNK_BYTES) return 0;
        if (len != (int)sizeof(bfr_art_chunk) + a->bytes) return 0;
        /* No upper test: totalBytes is a u16 and BFR_ART_MAX_BYTES is 65535,
         * so the ceiling is the field's own width -- see the assertion beside
         * that constant, which is what stops this becoming a real hole if the
         * limit ever moves. Zero still has to go, since it is the value a
         * truncating assignment produces. */
        if (a->totalBytes == 0) return 0;
        if (a->chunks == 0 || a->chunks > BFR_ART_MAX_CHUNKS) return 0;
        if (a->index >= a->chunks) return 0;
        /* Same rule as the file offer, for the same reason: a chunk count that
         * does not match the size could talk a receiver into the wrong
         * allocation. */
        if (a->chunks != (a->totalBytes + BFR_CHUNK_BYTES - 1) / BFR_CHUNK_BYTES) return 0;
    }

    if (h->type == BFR_MSG_CHUNK) {
        const bfr_file_chunk* c = (const bfr_file_chunk*)buf;
        if (len < (int)sizeof(bfr_file_chunk)) return 0;
        if (c->bytes == 0 || c->bytes > BFR_CHUNK_BYTES) return 0;
        if (len != (int)sizeof(bfr_file_chunk) + c->bytes) return 0;
    }

    /* Audio is the only variable-length message, so it is the only one whose
     * bounds have to be worked out rather than compared. Every field that
     * indexes into the buffer is checked before it is used: a lying frame count
     * or size[] would otherwise walk straight off the end of a datagram that
     * arrived from a stranger. */
    if (h->type == BFR_MSG_AUDIO) {
        const bfr_audio_head* a = (const bfr_audio_head*)buf;
        int i, total = 0;
        if (len < (int)sizeof(bfr_audio_head)) return 0;
        if (a->frames == 0 || a->frames > BFR_FRAMES_PER_PKT) return 0;
        for (i = 0; i < a->frames; i++) {
            if (a->size[i] == 0 || a->size[i] > BFR_OPUS_MAX_FRAME) return 0;
            total += a->size[i];
        }
        if (len != (int)sizeof(bfr_audio_head) + total) return 0;
    }
    return 1;
}

#endif /* BF42RADIO_PROTOCOL_H */
