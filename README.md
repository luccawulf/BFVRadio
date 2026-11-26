# BFVRadio

An in-vehicle music radio, proximity voice chat and positional audio for
**Battlefield Vietnam** (2004), with a sister build, **BF42Radio**, for
Battlefield 1942.

Get in a vehicle and your music starts. Drive past someone else who has the mod
and you hear *their* music coming from *their* vehicle: quieter and more muffled
the further away they are, and panned to whichever side they pass on. You can
also talk to the people near you without leaving the game.

It runs entirely on the client. The game server is never modified, no game files
are replaced, and players without the mod are not affected. Hearing other players
uses a small optional relay (`bfvradiod`) that runs next to the game server.

Created by LuccaWulf. Wire protocol **v9**.

---

## Features

- **Vehicle radio.** Music starts when you get in and stops when you get out.
  Changing seats does not restart the song. The station keeps "playing" while you
  are on foot, so when you come back a minute later you hear where the song would
  have got to.
- **Stations.** Each subfolder of `Music\` is a station, and `[Groups]` maps
  vehicles onto stations (helicopters to `Air`, tanks to `Armor`, and so on).
- **Formats:** `.mp3`, `.wav` and `.flac`.
- **3D audio.** The music comes from the vehicle, with distance rolloff, Doppler
  and a low-pass filter that muffles a radio more the further away it is.
- **Hear other players' radios.** What goes over the network is a content hash
  and a position, not audio. If you hold the same song, it plays from your own
  copy, in sync. If you don't, it streams to you as Opus while the file transfers
  in the background, and after that it plays from your copy.
- **Proximity voice chat.** Push-to-talk or open mic, Opus at VOIP settings,
  attached to the player rather than to the vehicle. Music ducks while someone
  near you is speaking.
- **In-game UI.** A now-playing panel with album art, a music list, a players
  list where you can mute individuals, and a settings screen that writes changes
  back to the `.ini`. Album art is shared with the players who can hear you.
- **Volume levelling.** Each track is measured once in the background and given
  a gain correction. The correction is keyed on the file's content, so renaming a
  file or copying it to a second station keeps it.
- **Live library.** Copy files into `Music\` while the game is running and they
  show up a second or two later. The track that is playing carries on.
- **Discord Rich Presence** for the current track, and **Mumble Link**
  positional audio.

## How it hooks in

Battlefield Vietnam's own radio (`MusicPlayer` / `MusicManager`) is compiled into
`BfVietnam.exe`, and Battlefield 1942 has nothing like it. So this is a
reimplementation, not a port. The DLL:

- hooks `Direct3DCreate9` (Direct3D 8 in BF1942) through the import table, then
  `EndScene`, and does its per-frame work and drawing on the game's render
  thread;
- reads which vehicle you are in by walking the engine's entity chain, under
  SEH, with every pointer checked;
- watches the game's own `sendto` to see which server you are playing on, which
  is how it finds the relay without any configuration;
- plays audio through [miniaudio](https://miniaud.io), which owns its own audio
  thread.

[`docs/DESIGN.md`](docs/DESIGN.md) holds the full design notes: the
reverse-engineered BFV radio, the entity chain, threading, levelling, the wire
protocol and streaming.

---

## Install (players)

Download the zip from the [latest release](../../releases/latest).

1. Close the game.
2. Copy `BFVRadio.dll` and `BFVRadio.ini` into your Battlefield Vietnam folder,
   next to `BfVietnam.exe`. Keep the name `BFVRadio.dll`: the loader looks for
   that exact filename, and the DLL finds its `.ini`, `Music\` folder and log
   next to itself.
3. Make a `Music\` folder there and put some music in it.
4. Patch the executable once so that it loads the DLL (needs Python 3):

   ```powershell
   python patch_bfvietnam.py --exe "C:\Path\To\Battlefield Vietnam\BfVietnam.exe"
   ```

   `patch_game.py` has to sit next to `patch_bfvietnam.py`. If you run the
   script from inside the game folder, you can leave out `--exe`.

5. Start the game and get in a vehicle.

### About the patcher

The patch does not change any existing code. It writes a short loader stub
(`LoadLibraryA` once for each DLL, then a jump to the original entry point) into
the unused padding at the end of the `.text` section, and points the PE entry
point at that stub. Before the first patch it saves a backup as
`BfVietnam.exe.preradio.bak`.

| | |
|---|---|
| `--list` | show which DLLs the stub loads |
| `--add X.dll` | add a DLL and keep the ones already listed (the default when you give no option) |
| `--set A.dll B.dll` | replace the whole list |
| `--restore` | put the original entry point back |

Other mods can share the same stub. `--add` appends to the list, so installing
the radio does not remove anything that was already being loaded.

The first time it runs, the radio measures your library so that tracks play at
matched volume. That takes a few seconds in the background, and the results are
cached in `BF42Radio.loudness`. Delete that file to measure everything again.

---

## Controls

Every hotkey is **Ctrl + key**, and you can rebind them all in the settings
screen.

| Key | |
|---|---|
| `Ctrl+0` | music list: pick a track directly |
| `Ctrl+P` | settings |
| `Ctrl+M` | players: see who you can hear, mute individuals |
| `Ctrl+R` | radio on / off |
| `Ctrl+N` / `Ctrl+B` | next / previous track |
| `Ctrl+=` / `Ctrl+-` | volume |
| `Ctrl+V` | push to talk |
| `Ctrl+J` | reload the `.ini` and rescan `Music\` |

Every hotkey needs Ctrl because the engine sometimes passes keystrokes on even
while its own HUD has focus. A bare `0` would also reach the game. In any list,
hold an arrow key to scroll.

## Stations

`Music\` itself is the `Default` station. Each subfolder is another station:

```
Music\              <- "Default": anything without a rule plays from here
Music\Air\
Music\Armor\
Music\Boat\
```

```ini
[Groups]
Huey=Air
Cobra=Air
M48=Armor
PBR=Boat
```

A rule matches any case-insensitive substring of the vehicle's template name,
which is the name that appears in the log as `name="..."`. A rule only takes
effect once its folder exists, and empty folders are not offered as stations.

---

## Configuration

Settings live in `BFVRadio.ini`, next to the DLL. Most of them are also in the
in-game settings screen (`Ctrl+P`), which writes changes back to the file. To
reload the file after editing it by hand, press `Ctrl+J`. The shipped
`BFVRadio.ini` has comments on every setting. These are the most useful ones:

| `[Radio]` | |
|---|---|
| `AutoStart` / `AutoShutOff` | start when you get in a vehicle / stop when you get out |
| `DriverOnly` | if `1`, gunners and passengers hear nothing |
| `Shuffle` | every song plays once before any repeats |
| `KeepStationRunning` | the station keeps going while you are on foot |
| `Volume`, `FadeMs` | |
| `Normalise`, `NormaliseTargetDb` | volume levelling (default target -18 dBFS) |
| `WatchMusicFolder` | pick up files added while the game is running |

| `[Audio]` | |
|---|---|
| `MinDistance` / `MaxDistance` | full volume within / silent beyond |
| `DistanceFilter`, `DistanceFilterHz` | muffle with distance (700 Hz at the far edge by default) |
| `DopplerFactor`, `Rolloff`, `Spatialize` | |
| `FlipHandedness` | set to `0` if left and right sound swapped |

| `[Network]` | |
|---|---|
| `Enabled` | hear other players at all |
| `PortOffset` | relay port = game port + this (`2004` for BFV, `1942` for BF1942) |
| `FallbackHost` / `FallbackPort` | relay to use on servers that run none (blank = off) |
| `RemoteVolume` | other people's radios, relative to your own |

| Other sections | |
|---|---|
| `[Voice]` | `Enabled`, `OpenMic`, `ActivationLevel`, `TalkKey`, `Bitrate`, `MusicDuck`, `Volume` |
| `[Stream]` / `[Transfer]` | Opus streaming and background file transfer for songs a listener does not hold |
| `[UI]` | panel position, size, font, album art, list rows, the list/settings/players keys |
| `[Hotkeys]` | the radio keys |
| `[Discord]` | `Enabled`; `ImageKey` = an art asset key on the Discord application, or blank |
| `[Mumble]` | `Enabled` |
| `[Vehicle]` | entity-chain overrides. The addresses are specific to this build of `BfVietnam.exe`, and the DLL works the template offset and `getName` slot out again at run time if they ever stop matching |

---

## The relay (`bfvradiod`)

To hear each other, players need a relay. It is a single portable C file with no
dependencies beyond libc. It passes radio state, voice and streams between the
players on one game server, and it only forwards a radio to players close enough
to hear it. It never looks inside the audio and never talks to the game server.

```
  BFV client A ──┐                       ┌── BFV client B
  BFVRadio.dll   ├── UDP ── bfvradiod ───┤   BFVRadio.dll
                 │      (side channel)   │
  game traffic ──┴──── game server ──────┴── game traffic (untouched)
```

Clients find the relay without any configuration: it is the game server's host
at `game port + 2004`, so the default BFV port 15567 gives 17571. One relay can
serve several game servers. Rooms are keyed on the game server each client is
playing on, so the servers never hear each other.

### Build and run on Linux

```bash
cd daemon
make bfvradiod            # or `make` for both bfvradiod and bf42radiod
./bfvradiod 17571 -v      # -v logs every forwarded update; drop it once it works
```

The Makefile reads `../src/protocol.h`, so copy `daemon/` and `src/protocol.h`
together. `daemon/bfvradiod.service` is a hardened systemd unit
(`DynamicUser`, `ProtectSystem=strict`, AF_INET only):

```bash
sudo make install                       # copies both relays to /usr/local/bin
sudo cp bfvradiod.service /etc/systemd/system/
sudo systemctl enable --now bfvradiod
```

| Option | |
|---|---|
| `port` | default 17571 (BFV) / 16509 (BF1942) |
| `-r range` | how far a radio carries, in world units; `0` relays every radio to everyone |
| `-rv range` | the same for voice, which carries less far |
| `-c n` | maximum clients in any one room (default 24), so one busy server cannot fill a public relay |
| `-v` | log every forwarded update |
| `-w url` / `-wn name` / `-wg secs` | post track changes to a Discord webhook (off by default; needs the `curl` binary) |

The relay rate-limits each client, caps how many slots one address can hold,
and checks `BYE` against the sender's address. Treat a webhook URL as a secret.
The comments in the `.service` file show how to keep it in a `0600`
`EnvironmentFile`, and which three sandbox lines to relax so that `curl` can
reach Discord.

### Servers without a relay

Most public servers don't run one. Point `FallbackHost` at a relay you can reach,
and the client switches to it by itself about six seconds after the server's own
relay fails to answer:

```ini
[Network]
FallbackHost=relay.example.org
FallbackPort=17571
```

Everyone who wants to hear each other needs the same value. You still only hear
players on the same game server. A server's own relay is always preferred.

---

## Building from source

Requirements: Windows, and Visual Studio with the **C++ desktop workload**. The
builds are 32-bit, because `BfVietnam.exe` and `BF1942.exe` are x86.

```powershell
build.bat
```

`build.bat` points at `C:\Program Files\Microsoft Visual Studio\18\Community`.
If your install is somewhere else, edit the `VS=` line. It builds:

| Output | |
|---|---|
| `build\BFVRadio.dll` | Battlefield Vietnam (Direct3D 9) |
| `build\BF42Radio.dll` | Battlefield 1942 (Direct3D 8) |
| `build\test_host.exe` | offline test harness |
| `build\bfvradiod.exe`, `build\bf42radiod.exe` | Windows builds of the relay, used by the tests |

Both DLLs come from the same source. They differ only in the graphics backend
(`gfx_d3d9.cpp` / `gfx_d3d8.cpp`), the hook layer's vtable indices and a few
engine addresses and defaults for each game (`src/game.h`). The build also
type-checks the relay's POSIX code path with MSVC (`/Zs /WX` against
`daemon/posix_shim.h`), so a Linux-only compile error is caught on Windows.

libopus 1.5.2 is vendored as a prebuilt static library in `third_party/opus`.
`third_party/opus/build_opus.bat` rebuilds it from the upstream source once you
have unpacked `opus-1.5.2` next to it.

### Tests

```powershell
cd build
.\test_host.exe                          # 186 checks, ends with RADIO TESTS PASSED
cd ..
python test\relay_test.py build\bfvradiod.exe   # 78 checks, ends with RELAY TESTS PASSED
```

`test_host.exe` loads the real DLL and stubs out only the engine's vehicle chain.
It covers folder scanning, station rules, the enter/exit state machine, seat
changes, levelling, a real decode through miniaudio, an Opus loopback with and
without packet loss, hotkey binding and more. It writes its own fixtures (tiny
`.wav` files and test `.con` profiles) into `build\`. `relay_test.py` starts the
relay on 127.0.0.1 and checks forwarding, echo suppression, room isolation, range
gating, slot and room caps, malformed input, file transfer, webhook escaping and
version mismatch reporting.

---

## When something is wrong

Look in `BFVRadio.log`, next to the DLL. It is rewritten at each launch and says
why something happened, not just what. Some lines to recognise:

| | |
|---|---|
| `entity chain LIVE` | vehicle detection is working |
| `entity chain disabled` | `UseVehicleChain=0`, so nothing will start by itself |
| `radio: in "X" but not driving, and DriverOnly=1` | why it is silent |
| `net: relay answered (N others here)` | the network side is working |
| `net: ... trying the public one at ...` | switching to `FallbackHost` |
| `net: no answer ... and no FallbackHost is set` | local-only on this server |

- **Music does not start when I get in a vehicle.** The log says why. Usually
  `DriverOnly=1` and you are a passenger, or the radio is switched off
  (`Ctrl+R`).
- **I can't hear anyone else.** They need the mod too. On a server without a
  relay you both need the same `FallbackHost`.
  `net: relay answered (0 others here)` means the relay is fine and nobody else
  is there.
- **Nothing changed after I edited the `.ini`.** Press `Ctrl+J`.

---

## Battlefield 1942 (BF42Radio)

The same source builds `BF42Radio.dll` for Battlefield 1942. Install it the same
way with `BF42Radio.ini` and `python patch_bf1942.py`. Its relay is `bf42radiod`
on `game port + 1942` (14567 gives 16509). BF1942 is not the focus of this
project, and the release ships only the Vietnam build.

---

## Credits and licences

Created by LuccaWulf. Released under the [MIT License](LICENSE).

Third-party code (full notices in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):

- [miniaudio](https://miniaud.io) 0.11.25 by David Reid: public domain or MIT-0.
  It includes dr_mp3, dr_wav and dr_flac.
- [Opus](https://opus-codec.org) 1.5.2: BSD 3-Clause, © Xiph.Org, Skype,
  Octasic, Mozilla, Amazon and others.
- [stb_image](https://github.com/nothings/stb) 2.30 and stb_image_write 1.16 by
  Sean Barrett: public domain or MIT.

Modelled on the radio built into Battlefield Vietnam (its `MusicPlayer` /
`MusicManager` object templates, and the `0` key its music list has always used),
reverse engineered from `BfVietnam.exe`.

Battlefield Vietnam and Battlefield 1942 are trademarks of Electronic Arts Inc.
This project is not affiliated with or endorsed by Electronic Arts or DICE. You
need your own copy of the game, and your own music.
