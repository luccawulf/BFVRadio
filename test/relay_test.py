#!/usr/bin/env python3
"""End-to-end test of bf42radiod, speaking the wire protocol directly.

The DLL's own tests cover packet shape and validation in-process; this covers
the thing only a running relay can prove -- that A's state reaches B, that it
does not come back to A, and that two rooms sharing one relay stay separate.

    python relay_test.py path/to/bf42radiod[.exe]
"""

import socket
import struct
import subprocess
import sys
import time

MAGIC = 0x44524642
VERSION = 9
MSG_HELLO, MSG_STATE, MSG_BYE, MSG_AUDIO, MSG_REPORT = 1, 2, 3, 4, 5
MSG_OFFER, MSG_REQUEST, MSG_CHUNK, MSG_VOICE = 6, 7, 8, 9
MSG_BADVER = 10
MSG_ART = 11
MSG_ACK = 12
CHUNK_BYTES = 1024
NAME_MAX, TITLE_MAX = 24, 64
FRAMES_PER_PKT, OPUS_MAX_FRAME = 2, 640
FLAG_PLAYING, FLAG_IN_VEHICLE, FLAG_NO_POS = 1, 2, 4

HDR = "<IBBHII"                     # magic ver type len clientId roomId
STATE = HDR + "QII" + "6f" + "B3x" + f"{NAME_MAX}s{TITLE_MAX}s"
HELLO = HDR + f"{NAME_MAX}s" + "3fB"  # ...position, then flags
AUDIO = HDR + "I" + "BB2x" + "3f" + f"{FRAMES_PER_PKT}H"   # head; frames follow
REPORT  = HDR + "I" + "HH" + "I"
OFFER   = HDR + "Q" + "II" + "B3x"
REQUEST = HDR + "I" + "Q" + "I" + "HH"
CHUNK   = HDR + "I" + "Q" + "I" + "HH"   # head; payload follows
VOICE   = HDR + "I" + "BB2x" + "3f" + f"{FRAMES_PER_PKT}H" + f"{NAME_MAX}s"
ART     = HDR + "I" + "BBBx" + "3f" + "QHH"   # head; JPEG follows

assert struct.calcsize(HDR) == 16, struct.calcsize(HDR)
assert struct.calcsize(STATE) == 148, struct.calcsize(STATE)
assert struct.calcsize(HELLO) == 53, struct.calcsize(HELLO)
assert struct.calcsize(AUDIO) == 40, struct.calcsize(AUDIO)
assert struct.calcsize(REPORT) == 28, struct.calcsize(REPORT)
assert struct.calcsize(OFFER) == 36, struct.calcsize(OFFER)
assert struct.calcsize(REQUEST) == 36, struct.calcsize(REQUEST)
assert struct.calcsize(CHUNK) == 36, struct.calcsize(CHUNK)
assert struct.calcsize(VOICE) == 64, struct.calcsize(VOICE)
assert struct.calcsize(ART) == 48, struct.calcsize(ART)
# The relay reads pos and flags out of AUDIO, VOICE and ART with one branch,
# so those fields must sit at identical offsets in all three.
assert struct.calcsize(HDR + "I" + "BB") == struct.calcsize(HDR + "I") + 2
assert struct.calcsize(HDR + "I" + "BB2x") == struct.calcsize(HDR + "I" + "BBBx")

checks, failures = 0, 0


def check(cond, what):
    global checks, failures
    checks += 1
    if cond:
        print(f"  ok    {what}")
    else:
        failures += 1
        print(f"  FAIL  {what}")


def hello(client_id, room, name, lx=0.0, ly=0.0, lz=0.0, flags=0):
    return struct.pack(HELLO, MAGIC, VERSION, MSG_HELLO,
                       struct.calcsize(HELLO), client_id, room,
                       name.encode()[:NAME_MAX], lx, ly, lz, flags)


def state(client_id, room, name, title, track_hash, pos_ms, x, y, z, playing=True,
          flags=0):
    return struct.pack(STATE, MAGIC, VERSION, MSG_STATE,
                       struct.calcsize(STATE), client_id, room,
                       track_hash, pos_ms, 180000,
                       x, y, z, 0.0, 0.0, 0.0,
                       (FLAG_PLAYING if playing else 0) | flags,
                       name.encode()[:NAME_MAX],
                       title.encode()[:TITLE_MAX])


def audio(client_id, room, seq, x, y, z, sizes=(120, 130), frames=None, flags=0):
    """An AUDIO packet. The relay never decodes the payload, so it is filler."""
    if frames is None:
        frames = len(sizes)
    payload = b"".join(bytes([0x40 + i] * n) for i, n in enumerate(sizes))
    size_field = list(sizes) + [0] * (FRAMES_PER_PKT - len(sizes))
    head = struct.pack(AUDIO, MAGIC, VERSION, MSG_AUDIO,
                       struct.calcsize(AUDIO) + len(payload), client_id, room,
                       seq, frames, flags, x, y, z, *size_field[:FRAMES_PER_PKT])
    return head + payload


def report(client_id, room, target, concealed_tenths=50, buffered=240, kbps=96):
    return struct.pack(REPORT, MAGIC, VERSION, MSG_REPORT,
                       struct.calcsize(REPORT), client_id, room,
                       target, concealed_tenths, buffered, kbps)


def offer(client_id, room, h=0x1234, size=4096, chunks=4, fmt=0):
    return struct.pack(OFFER, MAGIC, VERSION, MSG_OFFER,
                       struct.calcsize(OFFER), client_id, room, h, size, chunks, fmt)


def request(client_id, room, target, h=0x1234, first=0, count=4):
    return struct.pack(REQUEST, MAGIC, VERSION, MSG_REQUEST,
                       struct.calcsize(REQUEST), client_id, room,
                       target, h, first, count, 0)


def chunk(client_id, room, target, h=0x1234, index=0, payload=b"x" * 512):
    return struct.pack(CHUNK, MAGIC, VERSION, MSG_CHUNK,
                       struct.calcsize(CHUNK) + len(payload), client_id, room,
                       target, h, index, len(payload), 0) + payload


def voice(client_id, room, seq, x, y, z, name="Talker", sizes=(60, 70), flags=0):
    payload = b"".join(bytes([0x50 + i] * n) for i, n in enumerate(sizes))
    head = struct.pack(VOICE, MAGIC, VERSION, MSG_VOICE,
                       struct.calcsize(VOICE) + len(payload), client_id, room,
                       seq, len(sizes), flags, x, y, z, *sizes,
                       name.encode()[:NAME_MAX])
    return head + payload



def art(client_id, room, x, y, z, hash_=0xABCDEF01, index=0, chunks=1,
        total=64, payload=None, flags=0):
    """One album-art chunk. The relay never decodes it -- filler is fine."""
    if payload is None:
        payload = bytes([0x60 + index] * 64)
    head = struct.pack(ART, MAGIC, VERSION, MSG_ART,
                       struct.calcsize(ART) + len(payload), client_id, room,
                       0, chunks, flags, index, x, y, z,
                       hash_, total, len(payload))
    return head + payload

def parse_state(buf):
    f = struct.unpack(STATE, buf)
    return {
        "clientId": f[4], "roomId": f[5], "hash": f[6], "posMs": f[7],
        "x": f[9], "y": f[10], "z": f[11],
        "name": f[16].split(b"\0")[0].decode(errors="replace"),
        "title": f[17].split(b"\0")[0].decode(errors="replace"),
    }


ACK = HDR + "2H"


def parse_ack(buf):
    f = struct.unpack(ACK, buf)
    return {"clientId": f[4], "roomId": f[5], "others": f[6]}


def acks(packets):
    return [parse_ack(p) for p in packets
            if len(p) == struct.calcsize(ACK) and p[5] == MSG_ACK]


def not_acks(packets):
    return [p for p in packets if not (len(p) >= 6 and p[5] == MSG_ACK)]


def drain(sock, timeout=0.4):
    out = []
    sock.settimeout(timeout)
    while True:
        try:
            out.append(sock.recv(2048))   # BFR_MAX_PACKET is 1400
        except socket.timeout:
            return out


# The Discord announcement payload, built by the daemon itself through its
# --test-webhook mode.
#
# Worth a suite of its own because the input is a SONG TITLE, which is whatever
# a stranger named a file on their machine. It reaches a JSON document and then
# a Discord channel, so both the document and the channel have to survive it.
def webhook_checks(exe):
    import json

    def payload(name, title, label=""):
        args = [exe, "--test-webhook", name, title]
        if label:
            args.append(label)
        out = subprocess.run(args, capture_output=True).stdout.decode(
            "utf-8", errors="replace").strip()
        try:
            return out, json.loads(out)
        except Exception:
            return out, None

    print("\n[webhook payload]")

    raw, js = payload("Lucas", "Fortunate Son")
    check(js is not None, "an ordinary announcement is valid JSON")
    if js:
        check("Lucas" in js["content"] and "Fortunate Son" in js["content"],
              "...naming the player and the track")
        check(js.get("allowed_mentions", {}).get("parse") == [],
              "...with mentions disabled")

    raw, js = payload("Lucas", "Fortunate Son", "Nam Server")
    check(js is not None and "Nam Server" in js["content"],
          "a server label is included when one is set")

    # A quote is the character that ends a JSON string, so a title containing
    # one is the whole ballgame: unescaped, the document breaks and Discord
    # rejects it silently.
    raw, js = payload("Lucas", 'Say "Hello" to my friend')
    check(js is not None, "a title containing quotes still parses")
    if js:
        check('Say "Hello" to my friend' in js["content"],
              "...and arrives intact rather than mangled")

    # A backslash is the other one -- and a title ending in a backslash would
    # escape the closing quote itself.
    raw, js = payload("Lucas", "AC\\DC Greatest Hits\\")
    check(js is not None, "a title full of backslashes still parses")
    if js:
            check(js["content"].count("\\") == 2,
              "...with both of them preserved")

    # The one that would actually hurt somebody: a track named @everyone must
    # not ping a Discord server. The text is allowed through -- that is what
    # they called the file -- but allowed_mentions is what stops it landing.
    raw, js = payload("Lucas", "@everyone @here")
    check(js is not None and js.get("allowed_mentions", {}).get("parse") == [],
          "a track named @everyone cannot ping the channel")

    # A hostile PLAYER name gets the same treatment; it comes off the wire too.
    raw, js = payload('Bad"Guy', "Song")
    check(js is not None and 'Bad"Guy' in js["content"],
          "a hostile player name is escaped as well")

    # Nothing on the command line reaches a shell, but the payload should also
    # survive characters a shell would care about.
    raw, js = payload("Lucas", "$(rm -rf /) `whoami` && echo")
    check(js is not None, "shell metacharacters in a title are just text")

    # Far too long for the buffer, and it must truncate rather than run off it.
    raw, js = payload("Lucas", 'A"' * 200)
    check(js is not None, "an over-long title truncates rather than corrupting")


# The webhook TRIGGER, as opposed to the payload checks above.
#
# On Windows the fork/curl half is not compiled, but WebhookPost still runs its
# throttle and dedupe and prints the payload under -v -- which is exactly the
# logic that was wrong: the announcement was recorded as made BEFORE the
# throttle got a chance to drop it, so a track change inside the window was
# announced to nobody and never retried.
def webhook_trigger_checks(exe):
    port = 17779
    relay = ("127.0.0.1", port)
    proc = subprocess.Popen(
        [exe, str(port), "-v",
         "-w", "http://127.0.0.1:9/never", "-wg", "5"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.6)

    print("\n[webhook trigger]")
    try:
        a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        a.bind(("127.0.0.1", 0))
        ROOM = 0x5150

        a.sendto(hello(4001, ROOM, "Lucas"), relay)
        time.sleep(0.2)

        def play(title):
            a.sendto(state(4001, ROOM, "Lucas", title, 0x1234, 0, 1, 2, 3), relay)
            time.sleep(0.35)

        play("First Song")          # t=0: posts, and starts the 5s window
        play("Second Song")         # inside the window: must NOT be lost
        play("Second Song")         # ...and the repeat must not double-post

        time.sleep(5.5)             # window reopens
        play("Second Song")         # the deferred one finally goes out

        a.sendto(struct.pack(HDR, MAGIC, VERSION, MSG_BYE, 16, 4001, ROOM), relay)
        time.sleep(0.3)
    finally:
        proc.terminate()
        out = proc.stdout.read().decode(errors="replace")

    posts = [ln for ln in out.splitlines() if "webhook:" in ln]
    first = [ln for ln in posts if "First Song" in ln]
    second = [ln for ln in posts if "Second Song" in ln]

    check(len(first) == 1, "the first track change is announced")
    check(len(second) == 1,
          "a change inside the throttle window is deferred, not dropped")
    check(len(posts) == 2, "...and announced exactly once, not on every repeat")


# One address may not take the whole client table.
#
# clientId is chosen by the client and nothing binds it to an address, so
# without a cap one player could hold all 128 slots and -- since v9 gates every
# outbound path on having been acked -- silently switch the radio off for the
# entire server.
def slot_cap_checks(exe):
    port = 17780
    relay = ("127.0.0.1", port)
    proc = subprocess.Popen([exe, str(port)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.6)

    print("\n[client table]")
    try:
        socks = []
        ROOM = 0x7777
        admitted = 0
        for i in range(20):
            sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sk.bind(("127.0.0.1", 0))
            socks.append(sk)
            sk.sendto(hello(9000 + i, ROOM, "Flood%d" % i), relay)
            time.sleep(0.05)
            if acks(drain(sk, 0.2)):
                admitted += 1

        print("  %d of 20 clients from one address were admitted" % admitted)
        check(admitted == 16,
              "one address is capped at 16 slots, not the whole 128-slot table")
        check(admitted >= 16,
              "...and the cap is loose enough for a LAN party behind one NAT")
    finally:
        for sk in socks:
            sk.close()
        proc.terminate()


# A PUBLIC relay carries every server at once, so no single room may take all
# 128 slots. Without this the first busy server fills the table and everyone
# else gets no acknowledgement -- which since v9 means their radio is simply
# off, with nothing on screen to say why.
def room_cap_checks(exe):
    port = 17781
    relay = ("127.0.0.1", port)
    proc = subprocess.Popen([exe, str(port), "-c", "4"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.6)

    print("\n[room cap]")
    socks = []
    try:
        BUSY, QUIET = 0xB00B, 0xCAFE
        admitted = {BUSY: 0, QUIET: 0}
        for room in (BUSY, QUIET):
            for i in range(6):
                sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sk.bind(("127.0.0.1", 0))
                socks.append(sk)
                sk.sendto(hello(0x1000 * (room & 0xF) + i, room, "P%d" % i), relay)
                time.sleep(0.05)
                if acks(drain(sk, 0.2)):
                    admitted[room] += 1

        print("  busy room admitted %d of 6, other room admitted %d of 6"
              % (admitted[BUSY], admitted[QUIET]))
        check(admitted[BUSY] == 4, "a room is capped at the -c limit")
        check(admitted[QUIET] == 4,
              "...and a busy room cannot starve a different server")
    finally:
        for sk in socks:
            sk.close()
        proc.terminate()


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else "bf42radiod.exe"
    port = 17777
    relay = ("127.0.0.1", port)

    print("bf42radiod relay test\n")
    webhook_checks(exe)
    webhook_trigger_checks(exe)
    slot_cap_checks(exe)
    room_cap_checks(exe)
    print()
    proc = subprocess.Popen([exe, str(port)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(0.6)
    if proc.poll() is not None:
        print("FATAL: daemon exited immediately:")
        print(proc.stdout.read().decode(errors="replace"))
        return 1

    try:
        a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)   # a different room
        for s in (a, b, c):
            s.bind(("127.0.0.1", 0))

        ROOM1, ROOM2 = 0xAABBCCDD, 0x11223344

        # The relay answers HELLO, and that answer is the only thing a client
        # has to go on. Its address here is DERIVED from the game server's
        # port -- add an offset -- and never verified, so a server running no
        # relay at all is indistinguishable from a quiet one. It used to send
        # into that silence at full bitrate.
        print("[relay ack]")
        a.sendto(hello(1001, ROOM1, "Lucas"), relay)
        time.sleep(0.25)
        ak = acks(drain(a, 0.3))
        check(len(ak) == 1, "a HELLO is answered")
        if ak:
            check(ak[0]["clientId"] == 1001,
                  "...addressed to the client that sent it, by its own id")
            check(ak[0]["roomId"] == ROOM1, "...in its own room")
            check(ak[0]["others"] == 0, "...and the first one in is alone")

        b.sendto(hello(1002, ROOM1, "Buddy"), relay)
        c.sendto(hello(1003, ROOM2, "Stranger"), relay)
        time.sleep(0.25)
        akb = acks(drain(b, 0.3))
        akc = acks(drain(c, 0.3))
        check(bool(akb) and akb[0]["others"] == 1,
              "the second into a room is told there is one other")
        check(bool(akc) and akc[0]["others"] == 0,
              "a client in a different room is counted separately")

        # And it keeps up: A was alone when it arrived and is not any more.
        a.sendto(hello(1001, ROOM1, "Lucas"), relay)
        time.sleep(0.25)
        ak = acks(drain(a, 0.3))
        check(bool(ak) and ak[0]["others"] == 1,
              "...and A is told so on its next HELLO, not left on a stale count")
        check(bool(ak) and len(ak) == 1,
              "one HELLO gets exactly one answer")

        drain(a, 0.2); drain(b, 0.2); drain(c, 0.2)

        print("[relay]")
        # Emitter within earshot of B, who is at the origin -- range gating is
        # exercised deliberately further down, not accidentally here.
        a.sendto(state(1001, ROOM1, "Lucas", "Fortunate Son.mp3",
                       0x1122334455667788, 42000, 100.0, 20.0, -30.0), relay)
        time.sleep(0.4)

        got_b = drain(b)
        check(len(got_b) == 1, "B receives exactly one packet from A")
        if got_b:
            st = parse_state(got_b[0])
            check(st["clientId"] == 1001, "...tagged with A's client id")
            check(st["name"] == "Lucas", "...carrying A's name")
            check(st["title"] == "Fortunate Son.mp3", "...and the track title")
            check(st["hash"] == 0x1122334455667788, "...with the content hash intact")
            check(st["posMs"] == 42000, "...and the playback position")
            check((st["x"], st["y"], st["z"]) == (100.0, 20.0, -30.0),
                  "...and the emitter position, so B can place the sound")

        check(len(drain(a, 0.3)) == 0, "A does not receive its own state back")

        print("\n[room isolation]")
        check(len(drain(c, 0.3)) == 0,
              "a client on a different game server hears nothing")

        c.sendto(state(1003, ROOM2, "Stranger", "Other.mp3", 0xDEAD, 0, 0, 0, 0), relay)
        time.sleep(0.4)
        check(len(drain(a, 0.3)) == 0, "...and its traffic never leaks into room 1")
        check(len(drain(b, 0.3)) == 0, "...to either member")

        print("\n[malformed input]")
        b.sendto(b"\x00" * 148, relay)
        b.sendto(b"garbage", relay)
        b.sendto(struct.pack(HDR, MAGIC, 99, MSG_STATE, 16, 1002, ROOM1), relay)
        time.sleep(0.3)
        # That last one claims version 99, so the relay now answers B with a
        # version complaint -- correct, and B has to swallow it before counting.
        drain(a, 0.2)
        drain(b, 0.2)
        a.sendto(state(1001, ROOM1, "Lucas", "Still Here.mp3", 0x99, 1000, 1, 2, 3),
                 relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1, "the relay survives junk and keeps forwarding")

        print("\n[opus audio]")
        # B is back at the origin from the isolation checks above.
        b.sendto(hello(1002, ROOM1, "Buddy", 0.0, 0.0, 0.0), relay)
        time.sleep(0.3)
        drain(b, 0.2)

        pkt = audio(1001, ROOM1, seq=7, x=10.0, y=0.0, z=10.0)
        a.sendto(pkt, relay)
        time.sleep(0.4)
        got = drain(b)
        check(len(got) == 1, "an audio packet is forwarded to a listener in range")
        if got:
            check(got[0] == pkt, "...byte-for-byte; the relay never decodes audio")

        # Out of earshot, audio must be dropped -- this is the traffic that
        # would actually hurt if it went to everyone.
        far = audio(1001, ROOM1, seq=8, x=9000.0, y=0.0, z=9000.0)
        a.sendto(far, relay)
        time.sleep(0.4)
        check(len(drain(b, 0.3)) == 0, "...and dropped for a listener out of range")

        # A sender who does not know where they are must not be gated on
        # distance. This is the bug that produced "0 sent, 1 out of range":
        # (0,0,0) was being read as a real coordinate, so a client in the menu
        # or one whose entity chain had not resolved yet was silently dropped.
        print("\n[unknown position fails open]")
        nopos = audio(1001, ROOM1, seq=9, x=9000.0, y=0.0, z=9000.0,
                      flags=FLAG_NO_POS)
        a.sendto(nopos, relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1,
              "audio from a sender with no position reaches a distant listener")

        st = state(1001, ROOM1, "DJ", "Menu Track", 0xABCD, 0, 9000.0, 0.0, 9000.0,
                   flags=FLAG_NO_POS)
        a.sendto(st, relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1,
              "...and so does its STATE")

        # The listener side of the same coin: a client that has never had a
        # real position must still be sent music rather than measured against
        # the corner of the map.
        b.sendto(hello(1002, ROOM1, "Buddy", 0.0, 0.0, 0.0, flags=FLAG_NO_POS), relay)
        time.sleep(0.3)
        drain(b, 0.2)
        a.sendto(audio(1001, ROOM1, seq=10, x=9000.0, y=0.0, z=9000.0), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1,
              "a listener with no position still receives distant audio")

        # Put B back on the map so later checks gate normally again.
        b.sendto(hello(1002, ROOM1, "Buddy", 0.0, 0.0, 0.0), relay)
        time.sleep(0.3)
        drain(b, 0.2)

        # Album art is gated exactly like the music it belongs to -- a cover
        # should arrive when the song does, and never for a radio too far away
        # to hear.
        print("\n[album art]")
        near = art(1001, ROOM1, 10.0, 0.0, 10.0)
        a.sendto(near, relay)
        time.sleep(0.4)
        got = drain(b)
        check(len(got) == 1, "an art chunk reaches a listener in range")
        if got:
            check(got[0] == near, "...byte-for-byte; the relay never decodes art")

        a.sendto(art(1001, ROOM1, 9000.0, 0.0, 9000.0), relay)
        time.sleep(0.4)
        check(len(drain(b, 0.3)) == 0, "...and is dropped for one out of range")

        a.sendto(art(1001, ROOM1, 9000.0, 0.0, 9000.0, flags=FLAG_NO_POS), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1, "...unless the sender has no position, which fails open")

        # A chunk count disagreeing with the size is what could talk a receiver
        # into the wrong allocation, so the relay must reject it outright.
        for pkt in (art(1001, ROOM1, 0, 0, 0, total=64, chunks=9),
                    art(1001, ROOM1, 0, 0, 0, total=64, chunks=1, index=5),
                    art(1001, ROOM1, 0, 0, 0, total=64, chunks=0),
                    art(1001, ROOM1, 0, 0, 0) + b"extra"):
            a.sendto(pkt, relay)
        time.sleep(0.4)
        rejected = len(drain(b, 0.3))
        a.sendto(near, relay)
        time.sleep(0.4)
        check(rejected == 0 and len(drain(b)) == 1,
              "malformed art is rejected and the relay keeps working")


        print("\n[malformed audio]")
        # Every one of these lies about its own length in a way that would walk
        # the frame parser off the end of the datagram if it were trusted.
        bad = [
            ("frame count above the maximum",
             audio(1001, ROOM1, 9, 0, 0, 0, sizes=(100, 100), frames=3)),
            ("a frame larger than the cap",
             audio(1001, ROOM1, 9, 0, 0, 0, sizes=(OPUS_MAX_FRAME + 1, 10))),
            ("zero frames", audio(1001, ROOM1, 9, 0, 0, 0, sizes=(), frames=0)),
            ("sizes that do not add up to the length",
             audio(1001, ROOM1, 9, 0, 0, 0, sizes=(100, 100))[:-20]),
            ("a head truncated mid-struct",
             audio(1001, ROOM1, 9, 0, 0, 0)[:30]),
        ]
        for _label, blob in bad:
            b.sendto(blob, relay)
        time.sleep(0.3)
        drain(a, 0.2)
        a.sendto(audio(1001, ROOM1, 10, 0.0, 0.0, 0.0), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1,
              "the relay rejects malformed audio and keeps forwarding valid audio")

        print("\n[quality reports]")
        # Addressed, not broadcast: B tells A how A's stream is arriving, and
        # nobody else should see it. This is what adaptive bitrate runs on.
        drain(a, 0.2); drain(c, 0.2)
        b.sendto(report(1002, ROOM1, target=1001, concealed_tenths=73), relay)
        time.sleep(0.4)

        got_a = drain(a)
        check(len(got_a) == 1, "a report reaches the sender it names")
        if got_a:
            f = struct.unpack(REPORT, got_a[0])
            check(f[6] == 1001, "...addressed to that sender")
            check(f[7] == 73, "...carrying the concealment figure intact")
        check(len(drain(c, 0.3)) == 0, "...and nobody else in the room sees it")

        # A report for a client that is not here must not be broadcast as a
        # fallback -- silently dropping is right.
        b.sendto(report(1002, ROOM1, target=0xDEADBEEF), relay)
        time.sleep(0.4)
        check(len(drain(a, 0.3)) == 0, "a report for an unknown client is dropped")

        print("\n[file transfer]")
        drain(a, 0.2); drain(b, 0.2); drain(c, 0.2)

        # An offer goes to the room -- anyone might want the file.
        a.sendto(offer(1001, ROOM1), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1, "an offer reaches others in the room")
        check(len(drain(c, 0.3)) == 0, "...but not another room")

        # A request is addressed back to the offering client only.
        b.sendto(request(1002, ROOM1, target=1001), relay)
        time.sleep(0.4)
        got = drain(a)
        check(len(got) == 1, "a chunk request reaches the offering client")
        check(len(drain(c, 0.3)) == 0, "...and nobody else")

        # Chunks are addressed too -- this is the bulk traffic and must never
        # be broadcast.
        pkt = chunk(1001, ROOM1, target=1002, index=2)
        a.sendto(pkt, relay)
        time.sleep(0.4)
        got = drain(b)
        check(len(got) == 1, "a chunk reaches the client that asked for it")
        if got:
            check(got[0] == pkt, "...byte-for-byte; the relay never inspects payloads")
        check(len(drain(c, 0.3)) == 0, "...and is not broadcast to the room")

        print("\n[malformed transfer]")
        bad_transfer = [
            # chunk count that does not follow from the size
            offer(1001, ROOM1, size=4096, chunks=3),
            # a file larger than the protocol allows
            offer(1001, ROOM1, size=64 * 1024 * 1024, chunks=65536),
            # a format outside the enum, which is what picks the file extension
            offer(1001, ROOM1, fmt=9),
            # a chunk claiming more payload than it carries
            struct.pack(CHUNK, MAGIC, VERSION, MSG_CHUNK,
                        struct.calcsize(CHUNK) + 100, 1001, ROOM1,
                        1002, 0x1234, 0, 900, 0) + b"y" * 100,
        ]
        for blob in bad_transfer:
            a.sendto(blob, relay)
        time.sleep(0.3)
        drain(b, 0.2)
        a.sendto(offer(1001, ROOM1), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1,
              "the relay rejects malformed transfer messages and keeps working")

        print("\n[voice]")
        b.sendto(hello(1002, ROOM1, "Buddy", 0.0, 0.0, 0.0), relay)
        time.sleep(0.3)
        drain(a, 0.2); drain(b, 0.2); drain(c, 0.2)

        vp = voice(1001, ROOM1, seq=1, x=20.0, y=0.0, z=20.0)
        a.sendto(vp, relay)
        time.sleep(0.4)
        got = drain(b)
        check(len(got) == 1, "speech reaches a listener standing nearby")
        if got:
            check(got[0] == vp, "...byte-for-byte, name and all")
        check(len(drain(c, 0.3)) == 0, "...and never leaves the room")

        # Speech is gated tighter than music: 150 units is well inside the
        # radio's 220 but outside the 90 a voice carries.
        a.sendto(voice(1001, ROOM1, seq=2, x=150.0, y=0.0, z=0.0), relay)
        time.sleep(0.4)
        check(len(drain(b, 0.3)) == 0,
              "speech does not carry as far as a car stereo (150 units)")

        # ...and the same position DOES carry for music, which is the point.
        a.sendto(audio(1001, ROOM1, seq=99, x=150.0, y=0.0, z=0.0), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1, "...while music at the same distance still does")

        print("\n[range gating]")
        # B walks a long way off; A's music should stop being forwarded to them.
        b.sendto(hello(1002, ROOM1, "Buddy", 5000.0, 0.0, 5000.0), relay)
        time.sleep(0.3)
        drain(b, 0.2)
        a.sendto(state(1001, ROOM1, "Lucas", "Too Far.mp3", 0x77, 0, 0, 0, 0), relay)
        time.sleep(0.4)
        check(len(drain(b, 0.3)) == 0, "a listener out of earshot is not sent the music")

        # ...but a stop must reach them anyway, or they hold the last song forever.
        a.sendto(state(1001, ROOM1, "Lucas", "", 0, 0, 0, 0, 0, playing=False), relay)
        time.sleep(0.4)
        got = drain(b)
        check(len(got) == 1, "a stop still reaches a listener who drove out of range")

        # Back in earshot, music resumes.
        b.sendto(hello(1002, ROOM1, "Buddy", 10.0, 0.0, 10.0), relay)
        time.sleep(0.3)
        drain(b, 0.2)
        a.sendto(state(1001, ROOM1, "Lucas", "Back.mp3", 0x88, 0, 0, 0, 0), relay)
        time.sleep(0.4)
        check(len(drain(b)) == 1, "...and resumes once they come back into range")

        print("\n[leaving]")
        a.sendto(struct.pack(HDR, MAGIC, VERSION, MSG_BYE, 16, 1001, ROOM1), relay)
        time.sleep(0.3)
        drain(b, 0.2)
        b.sendto(state(1002, ROOM1, "Buddy", "Nobody Home.mp3", 0x55, 0, 0, 0, 0),
                 relay)
        time.sleep(0.4)
        check(len(drain(a, 0.3)) == 0, "a client that said BYE stops receiving")

        print("\n[version mismatch diagnostics]")
        # The failure people actually hit in the field: relay updated, client
        # not (or the reverse). The log has to name it, or "malformed" sends you
        # hunting for a bug that is really a deployment step.
        wrong = struct.pack(HELLO, MAGIC, VERSION - 1, MSG_HELLO,
                            struct.calcsize(HELLO), 1009, ROOM1, b"OldClient",
                            0.0, 0.0, 0.0, 0)
        a.sendto(wrong, relay)
        time.sleep(0.6)

        proc.terminate()
        out = proc.stdout.read().decode(errors="replace")

        # Find the line about THIS packet, not the malformed ones from earlier.
        # The relay must also tell the client, not just the log -- otherwise a
        # stale client silently never connects, which looks identical to the
        # feature being switched off. The reply has to be readable by a client
        # of ANY version, so it is header-only and checked magic-and-type first.
        replies = drain(a, 0.4)
        badver = [r for r in replies
                  if len(r) >= 16 and struct.unpack_from("<I", r, 0)[0] == MAGIC
                  and r[5] == MSG_BADVER]
        check(len(badver) >= 1, "the relay tells the stale client, not just the log")
        if badver:
            check(badver[0][4] == VERSION,
                  "...and states the version it does speak, so they know what to match")

        vline = next((l for l in out.splitlines()
                      if "rejected" in l and "protocol v" in l), None)
        check(vline is not None,
              "a wrong-version packet is reported, not just dropped")
        if vline:
            print("  relay said:", vline.strip())
            check(f"v{VERSION - 1}" in vline and f"v{VERSION}" in vline,
                  "...naming both versions so the mismatch is obvious")
            check("update" in vline.lower(),
                  "...and saying what to do about it")

        print(f"\n{checks} checks, {failures} failure(s)")
        if failures == 0:
            print("\nRELAY TESTS PASSED")
        return 1 if failures else 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except Exception:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
