> **Design notes.** This is the development log written while the radio was
> built, first for Battlefield 1942 (hence "BF42Radio" throughout) and then for
> Battlefield Vietnam. The internals are described accurately, but a few sections
> are older than features added since: the hotkey table, and "Still not done",
> since file transfer and caching have shipped. For installing and using the
> radio, see the [README](../README.md).

# BF42Radio

An in-vehicle music radio for **Battlefield 1942**, in the spirit of the one
Battlefield Vietnam has. Get into a vehicle, music starts; get out, it stops.

Client-side only, no server involvement, no game files replaced.

---

## Why this is a rewrite and not a port

The obvious plan — lift BFV's radio DLL and drop it into BF1942 — does not
exist as a thing you can do. **BFV's radio is compiled into `BfVietnam.exe`.**
The only DLLs BFV ships are generic middleware: `mss32.dll` (Miles Sound
System), `binkw32.dll` (Bink), `DrvMgt.dll` (SafeDisc).

The radio is a set of C++ classes, still visible in the retail exe's RTTI:

```
dice::ref2::world::MusicPlayer             an ObjectTemplate, placed per vehicle
dice::ref2::world::MusicPlayerTemplate
dice::ref2::world::MusicManager            holds std::vector<MusicPlayer*>
dice::ref2::world::MusicPlayerNetworkable  replicated, so passengers hear it too
dice::ref2::world::CustomPlaylistPlayer    the "My Music" folder
dice::bf::MusicListEvent
```

Its `.con`-exposed property table sits at `0x00BA2320` in `.rdata` and reads, in
order:

```
play  playing  groupId  autoShutOff  autoStart  songId  playlist
songTitle  maxNumSongs  registerDirectory  registerSong  createGroup
musicPlayer  musicPlayers  musicManager
```

So: a `MusicManager` registers songs and directories and creates *groups*; each
vehicle carries a `MusicPlayer` with `groupId` / `autoStart` / `autoShutOff`.
The built-in songs are Bink audio — `music/` and `BIK` are adjacent literals at
`0x00C05E14`, and `Music\music1.bik` … `music15.bik` are the 15 radio tracks.
Custom music is `.MP3` streamed through Miles (`AIL_open_stream`,
`AIL_service_stream`, `AIL_set_stream_volume_pan`).

BF1942 has none of that. It has menu/loading/win/lose music only
(`setMenuMusicFilename`, `setBackgroundMusic`, `setMusicOnOff`), it drives that
through DirectMusic — the string `Couldn't create CLSID_DirectMusic` is still in
the exe — and it links no MP3 decoder at all. There is no `MusicPlayer` object
and no per-vehicle music of any kind.

Hence: reimplement the behaviour, don't port the code.

## What it does

| BFV property | here |
|---|---|
| `registerDirectory` / `registerSong` | the `Music\` folder is scanned at load |
| `createGroup` / `groupId` | subfolders of `Music\` are stations; `[Groups]` maps vehicles onto them |
| `autoStart` / `autoShutOff` | `[Radio]` in the .ini |
| `playlist` / `songId` | per-station track list, sequential or shuffled |

Formats: **.mp3, .wav, .flac** (miniaudio bundles dr_mp3, dr_wav, dr_flac).
Ogg Vorbis would need stb_vorbis bolted on and is deliberately not supported.

### Levelling

A music folder is whatever you happened to have, and the level between two rips
of different vintage can differ by ten decibels. On a *spatialised* radio that
is worse than on a car stereo: the quiet one vanishes at the far end of the
attenuation curve while the next one blows through the vehicle.

So every track gets a gain. It is keyed on the **content hash**, not the path,
which means one measurement covers a song sitting in two station folders, it
survives renaming, and a song someone else is playing gets the same correction
it gets when you play it yourself.

- Four 15-second windows spread across the track, skipping the first tenth so an
  intro does not set the level. A library scan is seconds rather than minutes,
  measured once on a background thread and cached in `BF42Radio.loudness`.
  Delete that file to measure everything again.
- Windowed RMS against a target, not EBU R128. K-weighting and gating would
  change the answer by less than the engine's own distance attenuation does.
- **Headroom beats the target.** A quiet track whose peak is already near full
  scale gets less boost than it wants rather than clipping — the measured peak
  comes from sampled windows and is an underestimate by construction.
- Baked into the Opus encode too, because a listener being streamed to is by
  definition one who does not hold the file and so has nothing to measure.
- Until a track has been measured its gain is exactly 1.0. Nothing changes for
  anything that has not been looked at.

The gain is a separate multiplier from the volume dial, applied *after* the
perceptual curve — folding it into a 0..1 setting would bend a linear correction
through an exponential and make it wrong everywhere except unity. It is set
before `Audio_Play`, which applies both in one write.

That last sentence is load-bearing and was wrong for a while: `Audio_Play` starts
by recycling the voice slot, and the recycle used to clear the gain field, so the
value a caller had just set was wiped before the call that was supposed to
consume it. Every track played at unity while the arithmetic tests passed. The
reset now lives with `Audio_Release`, where a slot is genuinely surrendered, and
`BF42Radio_SelfTestGain` reads the mixer's own volume back rather than trusting
the calculation.

`Normalise = 0` in `[Radio]` turns it off; `NormaliseTargetDb` moves the target
(-18 dBFS by default, roughly what ReplayGain aims for).

### Adding music while the game is running

Drop a file into `Music\` and it appears — no restart, no reload key.
`FindFirstChangeNotification` rather than a poll, because the OS already knows
when the folder changed and stat-ing a tree every few seconds is work done
forever to catch something that happens twice a session.

Two details make it safe rather than merely clever:

- **It waits for the folder to go quiet** (1.5 s). Copying an album fires a
  notification per file, and a file still being written is one whose hash would
  be wrong. Settling turns thirty events into one rescan of thirty finished
  files.
- **Whatever is playing keeps playing.** The rescan rebuilds every playlist, and
  the cursor is a pair of indices — so a track landing earlier in the alphabet
  would otherwise shift the song out from under you. The current track's
  *content hash* is carried across and its new position looked up, the same
  identity the wire protocol uses. Delete the playing file and it finishes
  anyway; the decoder holds its own handle.

`WatchMusicFolder = 0` turns it off, and the reload hotkey still rescans on
demand.

## Install

1. Copy `BF42Radio.dll` and `BF42Radio.ini` into the Battlefield 1942 folder,
   next to `BF1942.exe`.
2. Make a `Music\` folder there and drop audio files in it.
3. Patch the exe so it loads the DLL:

```bash
python patch_bf1942.py --exe "D:\Games\EA GAMES\Battlefield 1942\BF1942.exe" --add BF42Radio.dll
```

`--add` **keeps whatever the cave already loads**, so if `BF42Gauges.dll` is
already installed you end up with both. Check with `--list`, undo with
`--restore`.

The patch is non-destructive: it writes a loader stub into the 1216 bytes of
unused padding at the tail of `.text` (VA `0x008C2B40`) and repoints
`AddressOfEntryPoint` at it. Not one byte of existing code is modified, and the
stub's trailing `jmp` preserves the original entry point.

## Hotkeys

All with **Ctrl** held; remappable in `[Hotkeys]` and `[UI]`.

| Key | Action |
|---|---|
| Ctrl+R | radio on/off |
| Ctrl+N | next track |
| Ctrl+B | previous track |
| Ctrl++ / Ctrl+- | volume |
| Ctrl+0 | open/close the music list |
| Ctrl+Up / Ctrl+Down | move the selection (list open) |
| Ctrl+Enter | play the selected track |
| Ctrl+J | reload the .ini and rescan `Music\` without restarting |

Everything is Ctrl-gated on purpose. The engine can swallow a keystroke when its
own HUD has focus; we cannot, so a bare `0` or a bare arrow key would still
reach the game underneath.

## The UI

BFV's radio UI is not a menu. `ShowMusicList` sits in the HUD property table
beside `ShowDebriefing` and `DebriefingList`, and it is toggled by a keybind:

```
ControlMap.addKeyToTriggerMapping c_GIMusicList IDFKeyboard IDKey_0 c_CMNonRepetive
```

Hence `0` as the default here too. Two elements:

- **Now playing** — track, station, elapsed/total and a progress bar, with an
  accent stripe that reads as an on-air light. Auto-hides a few seconds after a
  change by default; set `NowPlaying = 2` to pin it.
- **Music list** — the current station's tracks, the playing one marked, with a
  moveable selection.

Both are drawn straight into the game's D3D8 device from the `EndScene` hook.
Everything the overlay touches is read back first and put back after, so the
device is handed to the game exactly as it was found — the same save/restore
BF42Gauges uses.

Text is GDI baked into textures. `d3dx8` is absent on a modern machine and a
font atlas would have to be authored, so each distinct string is rendered once
by GDI into a DIB and uploaded, then cached (128 entries, LRU). The trick that
makes it composable: GDI will not write an alpha channel, so text is drawn
white-on-black and the grey level becomes alpha with RGB forced to white. Drawn
with `D3DTOP_MODULATE` against the vertex colour, one texture then yields
correctly antialiased text in any tint.

## Stations

Subfolders of `Music\` become stations. Map vehicles onto them by any
case-insensitive substring of the vehicle's template name:

```ini
[Groups]
Sherman  = Armor
Tiger    = Armor
Willy    = Jeep
Spitfire = Air
```

```
Music\             <- anything with no rule plays from here
Music\Armor\
Music\Jeep\
Music\Air\
```

An empty folder is not offered as a station.

## How it works

**Vehicle detection** is the same pointer chain `BF42Gauges` walks, minus the
engine lookup — a radio never reads RPM, and that lookup goes through
`0x0045F3F0`, which blind-dereferences `[node+0x4C]`, so leaving it out drops
the riskiest call in the chain for nothing lost:

```
mgr    = *(void**)0x00971EAC
idVec  = *(void**)(mgr + 0x228)        vector<int> of local player ids
lookup = *(void**)0x0095F8D4
entity = lookup->vtbl[0x24](id)
holder = entity->vtbl[0x38]()          the seat you occupy
xform  = root->vtbl[0x3C]()            position at +0x30
```

Every hop is version-specific, so nothing is trusted: the walk runs under SEH,
pointers are range-checked, the transform is checked for orthonormality before
it is believed, and the `ObjectTemplate` is confirmed by matching vtable slot 5
against the unique `lea eax,[ecx+8]; ret` thunk at `0x005B7B30`.

Seats matter. Refractor models every position in a vehicle as its own
`PlayerControlObject` parented under the vehicle body, so a tank gunner reports
class `0xC4C2` exactly like the driver. The chain walks up the parent chain to
the vehicle root, which is what makes "changing seats does not restart the song"
work and what `DriverOnly` keys off.

**Threading.** Those are virtual calls on live engine objects, so they have to
happen on the thread the game itself would make them on. The DLL IAT-hooks
`d3d8.dll!Direct3DCreate8`, rides the COM chain down to `IDirect3DDevice8::
EndScene`, and ticks from there. Hooking only vtables means it works with the
retail d3d8, dgVoodoo2 or anything else. If `BF42Gauges` is also installed, both
hook the same slot — that is fine and order does not matter, because whichever
installs second captures the first's thunk as its "original" and the chain stays
intact.

**Audio** is [miniaudio](https://github.com/mackron/miniaudio) (v0.11.25, public
domain), one streamed `ma_sound` at a time. miniaudio owns the audio thread, so
there is no mixer here to get wrong. The engine is started on the first rendered
frame and *not* in `DllMain` — starting a playback device spawns threads and
loads drivers, and neither is legal under the loader lock. There is no
`DLL_PROCESS_DETACH` teardown either, for the same reason in reverse.

**The source is forced to mono**, and that is not cosmetic: a stereo source has
no single position, so the spatializer cannot place it. The collapse happens in
the decoder — `ma_decoder_config_init(ma_format_f32, 1, rate)` — so it works
whatever the file is, and the sound is then built with
`ma_sound_init_from_data_source`. A `ma_decoder` reads from the file on demand,
so this still streams. BFV collapses its radio to one channel for exactly the
same reason.

The **emitter is the vehicle** and the **listener is the player** — the chain
resolves a transform on foot as well as seated, and rows 1 and 2 of it are the
up and forward axes. Velocities come from position deltas, lightly smoothed,
which is what drives Doppler. Note the physics: while you are *in* the vehicle
there is no Doppler by definition, since you and the radio move together. It
shows up when you hear someone else's vehicle, or when `AutoShutOff = 0` lets
you walk away from a truck that is still playing.

BF1942's world is left-handed (+X east, +Y up, +Z north) and miniaudio's
spatializer is right-handed, so Z is negated to reconcile them. If left and
right sound swapped, set `FlipHandedness = 0`.

`KeepStationRunning` emulates a radio that kept playing while you were on foot:
the cursor and a wall-clock stamp are noted at shutoff and the difference is
seeked past on the way back in, rather than burning a decoder on an empty cabin.

## Networking

Other players' radios, positioned at their vehicles. **The game server is never
touched** and vanilla clients are unaffected.

```
    BF1942 client A ──┐                      ┌── BF1942 client B
      BF42Radio.dll   ├── UDP ── bf42radiod ─┤     BF42Radio.dll
    (game untouched) ──┘      (side channel)  └── (game untouched)
```

`bf1942_lnxded` has no music system in it — not one string — so injecting a
message type would mean patching the server and risking every vanilla client on
it. Instead a small relay runs beside it:

```bash
cc -O2 -o bf42radiod daemon/bf42radiod.c && ./bf42radiod 16509
```

Clients find it with no configuration. BF1942 imports every socket call from
WSOCK32 **by ordinal** — `#20` is `sendto` — so hooking that one slot shows
which address the game itself is talking to. That is the server you are on;
the relay is the same host at `port + PortOffset` (14567 → 16509), and it makes
"which server am I on" the room key for free. Two servers can share one relay
without their radios bleeding together.

Three things make this cheap and safe, all decided by the wire format:

- **A content hash, never a filename.** The receiver matches the hash against
  its *own* scanned library. Remote input is an identifier, so nothing is ever
  opened because a stranger named it. A song you do not have is listed in the UI
  as `(not held)` and simply not played — which is also what makes a shared
  station folder "just work", since identical files hash identically.
- **A world position, never an entity lookup.** The emitter's coordinates travel
  in the packet, so a receiver never has to find the sender's vehicle in its own
  game memory. Audio positioning tolerates far more error than rendering, so
  5 Hz is inaudible — and it cannot break on a vehicle type the chain does not
  handle.
- **No audio.** ~140 bytes five times a second per playing client, against
  roughly 8 KB/s per source to stream sound. This is BFV's model too: its
  dedicated server carries the entire `MusicPlayerNetworkable` hierarchy and not
  one byte of audio code, because all it replicates is which song and how far in.

Drift is pulled out with a touch of pitch (±2%, inaudible on music) rather than
by seeking, which would stutter on every update; only a large gap is worth a
hard seek. Up to eight remote radios mix at once, each on its own voice.

Text arriving from the network is forced to printable ASCII and terminated
before it reaches the UI, and the relay rate-limits each client to 60 packets a
second so a broken or hostile one cannot be amplified to everyone else.

The relay's client table is capped at **16 slots per address** out of 128. The
`clientId` is chosen by the client and nothing binds it to an address, so
without that cap one player could hold every slot — 128 invented ids refreshed
every ten seconds is about 13 packets a second — and the per-client rate limiter
cannot stop it, because it is keyed on the very field being varied. A full table
means no acknowledgement, which since v9 means the radio is off for everyone,
with nothing in the journal to say why. `BYE` is checked against the source
address for the same reason: ids travel in forwarded `STATE`, so anyone can see
them.

### The relay answers (protocol v9)

The relay's address is *derived* — the game server's port plus an offset — and
for a long time it was never verified. A server running no relay was therefore
indistinguishable from a quiet one, and a client on such a server encoded Opus
and fired roughly 155 kbps at a port with nothing behind it for as long as it
played.

So the relay now answers `HELLO`, and that answer carries how many **others**
share the room. Nothing but `HELLO` goes out until it arrives:

- No relay, or an older one — nothing is sent at all, and the log says so once
  after six seconds rather than leaving it invisible.
- A relay, but nobody else in the room — state and covers are held back and the
  encoder is not even started. It starts the moment somebody joins, mid-song,
  reseeking to where the needle actually is.
- The count comes from the relay because a client cannot work it out: `HELLO` is
  never forwarded, so a listener who is not themselves playing music is
  invisible to every other client — and those listeners are exactly the people
  the feature exists for.

One subtlety worth knowing if you touch the receive loop: the ack is *addressed*
to one client, so it carries that client's own id in the header — which is
exactly what our own echo looks like. The echo filter has to make an exception
for it, and getting that wrong is silent and total.

### Changing servers

Which server you are on is latched from the `sendto` hook, and the latch used to
be permanent — once it was confident, nothing ever reset it. Leaving a server
and joining another left the radio talking to the *first* one for the rest of
the process, and v9 makes that state assert its own health: the old relay
answers, so the client believes it is connected and uploads music to a server
nobody is on.

A new peer can now take the latch, but only by being busy while the incumbent
goes **completely silent** — sixteen packets to the newcomer with not one to the
old address. BF1942 talks to its server many times a second, so that cleanly
separates "changed server" from a master-server ping. On a switch the relay
address, the room id and every remote radio are torn down and rebuilt.

### Streaming

The hash match is the *preferred* path, not the only one. If a listener does not
hold the song, they get it as Opus instead — so sharing what you are listening
to works whatever is in anyone's folder.

Encoding pulls a second `ma_decoder` over the same file. Decoding twice is a
rounding error of CPU and much simpler than tapping miniaudio's node graph, and
it lets the encoder be paced by the wall clock instead of by whatever the audio
thread is doing. Pacing from the render tick avoids a thread entirely: work out
how much audio *should* have gone by now, send exactly that, cap the burst so a
loading hitch cannot flood.

Receiving decodes into a `ma_pcm_rb` that doubles as the jitter buffer, exposed
as a custom `ma_data_source`. That is the whole trick — a data source drops
straight into `ma_sound_init_from_data_source` and inherits the spatialisation,
attenuation and Doppler the local radio already has, with no special cases
anywhere else. `onGetLength` deliberately returns `MA_NOT_IMPLEMENTED`, which is
what stops `ma_sound_at_end()` ever firing on a live stream.

96 kbps mono, measured at 246 bytes per 20 ms frame, two frames per datagram.
Opus reconstructs a lost frame from nothing, so a dropped datagram is concealed
rather than gapped — with one honest limitation: a loss can only be detected
once a *later* packet arrives, so the final packet of a stream is undetectable
by definition. Inband FEC is on at an assumed 5% loss.

| | per source per listener |
|---|---|
| hash match (listener holds the song) | 0 |
| Opus at 96 kbps | ~12 kB/s |
| Opus at 256 kbps | ~32 kB/s |

Range gating is what makes this affordable rather than theoretical: five radios
with a handful of listeners each is ~240 kB/s, where relaying to a full 64-slot
server would be 3.9 MB/s. `SendAlways = 1` forces the stream path even when the
listener could match locally, which is useful for testing it.

libopus is vendored prebuilt in `third_party/opus`; `build_opus.bat` fetches the
source and rebuilds it from scratch. It needs no patches — 1.5's `dnn/` deep-PLC
code is entirely behind `ENABLE_DRED`/`ENABLE_DEEP_PLC`, so a plain glob build of
`celt/ silk/ silk/float/ src/` is enough.

### Announcing to Discord

The relay can post what is playing to a Discord channel. Off unless you pass a
URL:

```bash
./bf42radiod 16509 -w https://discord.com/api/webhooks/ID/TOKEN -wn "My Server"
```

It shells out to the **curl binary** in a forked child rather than linking
libcurl — a relay that needs OpenSSL to compile is a relay that does not get
installed — and the payload goes down a pipe, so the daemon never blocks on
Discord and no part of an untrusted title ever reaches a shell.

That last point is not theoretical. A song title is whatever a stranger named a
file, and it ends up in a JSON document and then in a channel, so it is escaped
as JSON and passed as *data* rather than as an argument. `allowed_mentions` is
set to parse nothing, which is what stops a track called `@everyone` from
pinging a Discord server on the player's behalf.

Announcements are on track *changes* — `STATE` arrives five times a second — and
throttled to one post per 15 seconds (`-wg`). A change that lands inside the
window is **deferred, not dropped**: the announcement is only recorded as made
once it has actually gone out, so the next `STATE` after the window reopens
posts it. Recording it first meant skipping two tracks quickly announced
neither, and the channel stayed silent long after the throttle expired. The systemd units ship with the
sandbox tight enough to block curl's DNS; both files carry a comment listing the
three lines to relax if you turn this on.

### Still not done

**Transfer and cache.** Streaming pays the full cost every time anyone plays a
song. Transferring the file once and letting the hash path take over afterwards
would pay once, ever — better sync, no transcode, no codec on the hot path.

## Building

Needs the .NET-era MSVC toolchain; `build.bat` points at
`C:\Program Files\Microsoft Visual Studio\18\Community`. Must be 32-bit —
`BF1942.exe` is x86.

```bash
build.bat
```

Produces `build\BF42Radio.dll` and `build\test_host.exe`.

## Testing

The vehicle chain is the only part that cannot run without the game, so it is
stubbed and everything downstream is asserted offline — folder scanning, group
rules, the enter/exit state machine, seat changes, `DriverOnly`, `AutoStart`,
the IAT walker, and a real decode-and-play through miniaudio.

```bash
cd build
test_host.exe                      # 47 checks
test_host.exe "C:\some\song.mp3"   # ...plus a real mp3 decode and the mono collapse
```

That includes an Opus loopback: a tone is encoded, pushed through the real
receive path, and pulled back out of the real data-source callback, with and
without deliberate packet loss.

The relay is tested separately, against a running daemon, for the things only a
live relay can show — that A's state reaches B, that it does not echo back to A,
that two rooms stay isolated, and that junk on the socket does not stop it
forwarding:

```bash
python test/relay_test.py build/bf42radiod.exe    # 20 checks
```

Expected output ends with `RADIO TESTS PASSED`.

## Files

```
BF42Radio.dll     the mod
BF42Radio.ini     settings; Ctrl+J reloads it live
BF42Radio.log     written next to the DLL, truncated each launch
Music\            your audio, subfolders are stations
```

`BF42Radio.log` is the first place to look if nothing plays: it records the IAT
hook, the device hook, the group scan, the first live resolve of the vehicle
chain, and every track change.
