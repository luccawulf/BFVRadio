#pragma once
// WIN32_LEAN_AND_MEAN keeps windows.h from dragging in the Winsock 1.1 header,
// which would collide with the winsock2.h net.cpp needs. Nothing here uses the
// pieces it excludes.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "game.h"    // per-game addresses, class ids, file names -- see build.bat

// Where the DLL lives. The .ini, the log and the Music\ tree are all resolved
// relative to this, never to the game's working directory -- BF1942 changes it.
extern char g_dllDir[MAX_PATH];

void Log(const char* fmt, ...);

// ---------------------------------------------------------------- settings
struct Config {
    int   enabled;

    // behaviour, named after the BFV MusicPlayer properties they mirror
    int   autoStart;        // start playing on entering a vehicle
    int   autoShutOff;      // stop on leaving it
    int   shuffle;
    int   driverOnly;       // gunners and passengers get silence
    int   keepStationRunning;   // the "station" keeps time while you are on foot
    float volume;           // 0..1
    int   fadeMs;
    int   startMuted;
    // Loudness normalisation. A music folder is whatever the player happened to
    // have, and the level between two rips of different vintage can differ by
    // ten decibels -- which on a spatialised radio means one track vanishing at
    // the far end of the attenuation curve while the next one blows through the
    // vehicle. See loudness.cpp.
    int   normalise;
    float normaliseTargetDb;   // RMS to aim for, dBFS; -18 is roughly ReplayGain
    // Notice music dropped into Music\ while the game is running, instead of
    // needing a restart or a manual rescan.
    int   watchMusic;

    // 3D. The source is always decoded to mono -- a stereo source has no
    // well-defined position -- and these decide how it is placed in the world.
    int   spatialize;
    float minDistance;      // full volume out to here; covers the chase camera
    float maxDistance;      // silent beyond here
    float rolloff;
    float dopplerFactor;    // 0 disables the pitch shift
    int   flipHandedness;   // BF1942 is left-handed, miniaudio is right-handed
    // Music heard from across a street is not just quieter, it is MUFFLED --
    // the treble goes first and you are left with bass and a rhythm. Volume
    // alone reads as a point source; this reads as a car stereo. See
    // Audio_TickFilters.
    int   distanceFilter;
    float distanceFilterHz;    // cutoff once you are at maxDistance
    // Which Windows audio API to ask for. Blank = miniaudio's own order,
    // which is WASAPI first. Only worth touching under Wine, where every
    // one of these is a different shim onto the Linux audio server and
    // they do not all behave the same. See Audio_Init.
    char  audioBackend[16];

    // vehicle chain (every address is specific to this BF1942.exe build)
    int          useVehicleChain;
    unsigned int playerMgrAddress;
    unsigned int entityMgrAddress;
    unsigned int getNameThunkAddress;   // ObjectTemplate::getName, validates the template ptr
    unsigned int localIdVecOffset;      // PlayerManager -> vector<int> of local player ids

    int   tickMs;           // how often the chain is walked, from the render thread
    // Consecutive not-seated ticks before we believe you really got out. The
    // chain fails transiently, and without this a single failed tick reads as
    // an exit followed immediately by a re-entry.
    int   exitGraceTicks;
    // Backstop for a radio left playing in a vehicle nobody is in. The liveness
    // probe usually catches a despawn first; this catches the case where it
    // cannot.
    int   abandonedTimeoutSec;

    // on-screen furniture
    int   uiEnabled;
    char  uiFontFace[64];
    int   uiFontSize;
    int   uiFontWeight;
    float uiReferenceHeight;     // the layout was authored against this
    int   uiNowPlaying;          // 0 off, 1 auto-hide, 2 always on
    float uiNowPlayingSeconds;
    float uiNowPlayingX;         // negative counts back from the right edge
    float uiNowPlayingY;         // negative counts back from the bottom
    int   uiListKey;
    int   uiListRows;
    float uiMaxWidth;            // panels never grow past this; text ellipsises
    int   uiOnAirRows;           // radios listed before "...and N more"
    float uiOnAirLift;           // extra gap above the now-playing panel,
                                 // to clear the game's own HUD
    int   uiArtEnabled;          // show album art in the now-playing panel
    int   uiArtSize;             // 64, 128 or 256 -- see ART_MAX_EDGE
    int   uiSettingsKey;
    int   uiSettingsRows;
    int   uiPlayersKey;

    int   mumbleEnabled;      // publish position for Mumble's positional audio
    int   discordEnabled;     // show the current track on Discord
    char  discordImage[32];   // Rich Presence art asset key, blank = no icon

    // networking
    int   netEnabled;
    char  netRelayHost[64];   // blank = derive from the game server we are on
    int   netRelayPort;       // 0 = game port + netPortOffset
    int   netPortOffset;
    // Where to go when the server runs no relay of its own.
    //
    // The room is keyed on the GAME server rather than on the relay, so one
    // public relay can carry any number of servers without their radios
    // bleeding together -- which is what makes this work at all. Blank
    // disables it and the radio stays local-only on such servers.
    char  netFallbackHost[64];
    int   netFallbackPort;
    char  netName[24];
    int   netSendHz;
    int   netTimeoutMs;       // drop a remote radio unheard from for this long
    float netVolume;          // remote radios, relative to your own
    float netResyncTolerance; // seconds of drift tolerated before correcting

    // Opus streaming, for listeners who do not hold the song
    int   streamEnabled;
    int   streamBitrate;      // bits/sec, mono
    int   streamPrerollMs;    // buffered before a stream starts playing
    int   streamSendAlways;   // stream even to listeners who could match locally
    int   streamStatsSeconds; // how often measured throughput is logged; 0 = never
    int   streamAdaptive;     // let listener reports pull the bitrate down

    // file transfer, so a song is only streamed once
    int   transferEnabled;
    int   transferKbps;       // throttle for pushing chunks
    int   transferCacheMb;    // cap on the round cache

    // proximity voice chat
    int   voiceEnabled;
    int   voiceBitrate;
    int   voiceKey;
    int   voiceKeyNeedsCtrl;
    int   voiceOpenMic;       // voice-activated instead of push-to-talk
    float voiceActivation;    // peak level that opens the gate
    int   voiceHoldMs;        // how long it stays open after you stop
    int   voicePrerollMs;     // much shorter than music: conversation is latency
    float voiceVolume;
    float voiceDuck;          // music level while someone near you is speaking

    // hotkeys (virtual key codes, all combined with CTRL)
    int   keyToggle;
    int   keyNext;
    int   keyPrev;
    int   keyVolUp;
    int   keyVolDown;
    int   keyReload;
};
extern Config g_cfg;

void LoadConfig();
void InitPaths(HMODULE self);
const char* ConfigIniPath();

// ---------------------------------------------------------------- vehicle
struct VehicleState {
    bool  valid;
    void* entity;
    void* control;
    float matrix[16];      // vehicle world transform; rows 0-2 are its axes
    bool  hasOrientation;
    float x, y, z;
    char  name[64];        // template name, e.g. "Sherman"
    unsigned clsId;        // ObjectTemplate class id -- see BF_CLS_* below
    bool  isDriver;        // we occupy the vehicle root, not a gunner seat
};

// Class ids read out of the ObjectTemplate vtable's slot-3 thunk. These tell a
// vehicle from a soldier without any guesswork. The values are per game and
// live in game.h, because BFV's are its own.
#define BF_CLS_PLAYERCONTROL GAME_CLS_PLAYERCONTROL   // in a vehicle; name is the vehicle's
#define BF_CLS_SOLDIER       GAME_CLS_SOLDIER         // on foot
#define BF_CLS_SEAT          GAME_CLS_SEAT            // a child seat, not the vehicle root
#define BF_CLS_FREECAMERA    GAME_CLS_FREECAMERA      // spectating or dead

void Entity_Init();
void Entity_Disable();                // give up after repeated faults
void Entity_Update();                 // render thread, throttled by Config::tickMs
bool Entity_Get(VehicleState* out);
// Is that object still a live vehicle with that name? Used to notice when a
// vehicle you left playing has despawned. Reads memory that may already be
// freed, so it is SEH-guarded and the caller keeps a timeout as a backstop.
bool Entity_ObjectAlive(void* obj, const char* expectName);

// ---------------------------------------------------------------- audio
// A thin lid on miniaudio. One voice per radio: voice 0 is yours, 1..N are
// other players' vehicles heard over the network. No mixing of our own --
// miniaudio's engine owns the audio thread and mixes the voices.
// Voice 0 is your own radio, 1..8 are other people's radios, 9..16 are people
// talking. Speech gets its own pool so a busy channel can never starve the
// music, or the other way round.
#define AUDIO_LOCAL_VOICE  0
#define AUDIO_MUSIC_VOICES 9     // 0..8
#define AUDIO_SPEECH_FIRST 9
#define AUDIO_MAX_VOICES   17

bool   Audio_Init();
void   Audio_Shutdown();
bool   Audio_IsUp();
bool   Audio_Play(int voice, const char* path, float volume, int fadeMs, double startSec);
// A live stream rather than a file. The data source comes from stream.cpp and
// never ends, so this voice will never report Audio_AtEnd.
bool   Audio_PlayDataSource(int voice, void* dataSource, float volume, int fadeMs);
void   Audio_Stop(int voice, int fadeMs);
void   Audio_Release(int voice);
bool   Audio_IsPlaying(int voice);
bool   Audio_IsLoaded(int voice);
bool   Audio_AtEnd(int voice);
void   Audio_SetVolume(int voice, float v);
// Loudness correction for this voice, applied after the volume curve. Set it
// BEFORE Audio_Play -- see the note beside it.
void   Audio_SetGain(int voice, float g);
float  Audio_Gain(int voice);
// Re-aims every voice's distance filter. Once per frame; it works the
// distance out from miniaudio's own listener and emitter positions.
void   Audio_TickFilters();
// The cutoff a given distance should sound like. Pure, for the tests.
float  Audio_CutoffForDistance(float distance, float minD, float maxD, float farHz);
double Audio_PositionSec(int voice);
double Audio_LengthSec(int voice);
void   Audio_Resync(int voice, double targetSec, double tolerance);
float  Audio_DistanceToListener(int voice);
const char* Audio_LastError();

void   Audio_ConfigureSpatial(bool enabled, float minDistance, float maxDistance,
                              float rolloff, float doppler);
void   Audio_SetListener(const float* pos, const float* forward, const float* up,
                         const float* velocity);
void   Audio_SetEmitter(int voice, const float* pos, const float* velocity);

// ---------------------------------------------------------------- playlist
#define RADIO_MAX_TRACKS 256

// One playable folder. The root Music\ folder is group 0; every subdirectory
// named in [Groups] becomes a group of its own, which is how BFV's
// MusicManager::createGroup / registerDirectory pair behaves.
struct Playlist {
    char name[64];
    char dir[MAX_PATH];
    char track[RADIO_MAX_TRACKS][128];   // file names, not full paths
    // "Artist - Title" from the file's own tags, falling back to the filename.
    // This is what goes on screen and on the wire; track[] stays the filename
    // because that is what actually opens.
    char display[RADIO_MAX_TRACKS][96];
    // Content hash per track. This is what goes on the wire: a receiver looks
    // the hash up in its OWN library, so nobody ever acts on a remote filename.
    unsigned __int64 hash[RADIO_MAX_TRACKS];
    int  count;
};

void            Radio_Init();
void            Radio_Shutdown();
void            Radio_Tick();            // render thread, once per frame
void            Radio_ReloadConfig();

int             Radio_GroupCount();
const Playlist* Radio_GroupAt(int index);
// Group a vehicle belongs to, by [Groups] substring match; 0 (the root) if none.
int             Radio_GroupForVehicle(const char* vehicleName);

struct RadioStatus {
    bool  audioUp;
    bool  inVehicle;
    bool  playing;
    bool  muted;
    char  vehicle[64];
    char  group[64];
    char  track[128];
    int   trackIndex;
    int   trackCount;
    float volume;
    double positionSec;
    double lengthSec;
    unsigned __int64 trackHash;   // what the album art is keyed on
};
// "Artist - Title" out of the file's own tags; falls back to the filename.
void Tags_DisplayName(const char* path, char* out, int cap);
// The album art as the file stores it -- JPEG or PNG bytes, still compressed.
// Embedded ID3v2 APIC / FLAC PICTURE first, then cover.jpg and friends beside
// the track. The caller owns the buffer and frees it with Tags_FreeArtwork.
bool Tags_ReadArtwork(const char* path, unsigned char** out, unsigned* outLen);
void Tags_FreeArtwork(unsigned char* p);

// ---------------------------------------------------------------- artwork
// 256 is the cap on purpose. The now-playing thumbnail renders about 55 px at
// 1080p and 110 px at 4K, so 256 is already generous headroom; past it the
// bytes are downscaled by the GPU and thrown away, and the chunk count starts
// making packet loss a problem worth solving rather than one to avoid.
#define ART_MAX_EDGE        256
// Must match BFR_ART_MAX_BYTES: the encoder's cap and the wire's ceiling are
// the same number seen from two sides, and 65536 is the one value the u16 on
// the wire cannot carry. See the note beside BFR_ART_MAX_BYTES.
#define ART_MAX_WIRE_BYTES  65535u

struct ArtImage {
    unsigned char* pixels;   // RGBA, tightly packed
    int w, h;
};

// Compressed bytes -> RGBA, scaled so neither edge exceeds maxEdge and the
// aspect ratio is kept. Caller frees with Art_Free.
bool Art_Decode(const unsigned char* bytes, unsigned len, int maxEdge, ArtImage* out);
void Art_Free(ArtImage* img);

// RGBA -> a small JPEG, which is what travels between players.
bool Art_EncodeJpeg(const ArtImage* img, int quality,
                    unsigned char** out, unsigned* outLen);
void Art_FreeEncoded(unsigned char* p);
// stb's R,G,B,A reordered to the B,G,R,A that D3D's A8R8G8B8 wants.
// Caller frees with Art_FreeEncoded.
bool Art_ToTexturePixels(const ArtImage* img, unsigned char** out);

// The track whose cover we should be broadcasting. Decoding and re-encoding
// happen on a worker, so this returns immediately.
void Art_SetCurrent(unsigned __int64 hash, const char* path);
// Re-broadcasts the current cover every few seconds while it plays, which is
// what lets someone arriving mid-song see it without having to ask.
void Art_Pump(const float* pos);
void Art_OnChunk(unsigned clientId, unsigned __int64 hash, unsigned char index,
                 unsigned char chunks, unsigned short total,
                 const void* data, unsigned short bytes);
// Cached by TRACK hash, not by sender, so one cover serves everyone playing
// that song and coming back into range costs nothing.
bool Art_Have(unsigned __int64 hash);
// Copies a cover out for upload -- caller owns the buffer, frees with
// Art_FreeEncoded. Never hands out a pointer into the cache: the art worker
// runs on its own thread and can free a slot's pixels at any moment.
bool Art_CopyForTexture(unsigned __int64 hash, unsigned char** outBgra,
                        int* outW, int* outH);
bool Art_Size(unsigned __int64 hash, int* outW, int* outH);
void Art_Reset();

// ---------------------------------------------------------------- discord
// Rich presence over Discord's named pipe. Entirely best-effort: Discord not
// running is the normal case and must never disturb the radio.
void Discord_Init();
void Discord_Shutdown();
void Discord_SetStatus(bool playing, const char* track, const char* vehicle,
                       double positionSec);

void Radio_GetStatus(RadioStatus* out);
int  Radio_CurrentGroupIndex();
bool Radio_PlayTrackIndex(int track);

// Resolve a content hash against the local library. False means "I do not have
// that song", which is a normal outcome, not an error.
bool Radio_FindByHash(unsigned __int64 hash, int* outGroup, int* outTrack);
bool Radio_TrackPath(int group, int track, char* out, int cap);
unsigned __int64 Radio_CurrentTrackHash();
unsigned __int64 Radio_HashFile(const char* path);
// Library first, then the round cache. This is what the network path uses.
bool Radio_ResolveHash(unsigned __int64 hash, char* pathOut, int cap);

// ---------------------------------------------------------------- voice
// Proximity voice chat, on the same Opus and spatialisation machinery as the
// music but tuned for conversation. See voice.cpp.
bool Voice_Init();
void Voice_Shutdown();
void Voice_Reset();
bool Voice_IsUp();
bool Voice_IsTalking();
// Live input peak and the threshold it is compared against, so the activation
// level can be set by watching a meter rather than by guessing.
float Voice_InputLevel();
float Voice_ActivationLevel();
void Voice_Pump(const float* listenerPos, void (*emit)(const void* pkt, int len));
void Voice_HandlePacket(unsigned clientId, const void* pkt, int len);
void Voice_Tick();
bool Voice_AnyoneSpeaking();
int  Voice_SpeakerCount();
const char* Voice_SpeakerName(int index);

// ---------------------------------------------------------------- transfer
// Sending the actual file, so a song is only ever streamed once. See
// transfer.cpp -- especially its note on writing network data to disk.
bool     Cache_Init();
void     Cache_Clear();
bool     Cache_Find(unsigned __int64 hash, char* pathOut, int cap);
unsigned Cache_Bytes();
int      Cache_Count();

void Transfer_SetCurrent(unsigned __int64 hash, const char* path);
void Transfer_HandleOffer(unsigned clientId, unsigned __int64 hash,
                          unsigned size, unsigned chunks, unsigned format);
void Transfer_HandleRequest(unsigned clientId, unsigned __int64 hash,
                            unsigned first, unsigned count);
void Transfer_HandleChunk(unsigned __int64 hash, unsigned index,
                          const void* data, unsigned bytes);
void Transfer_Tick();
void Transfer_Pump(void (*emit)(unsigned targetClientId, const void* pkt, int len));
bool Transfer_Busy();
int  Transfer_ProgressPct();
unsigned __int64 Transfer_ActiveHash();
unsigned Transfer_OfferChunks();

// ---------------------------------------------------------------- networking
// Other players' radios, relayed by a companion daemon. The game server is
// never touched: see net.cpp for why, and protocol.h for the wire format.
struct RemoteRadio {
    bool  active;
    unsigned int clientId;
    char  name[24];
    char  title[64];
    bool  playing;
    bool  resolved;        // we have this song locally and are playing it
    bool  streaming;       // ...or we do not, and are hearing their Opus instead
    bool  audioArriving;   // they are sending us a stream
    DWORD lastAudio;
    int   voice;           // audio voice, or -1
    float x, y, z;
    float vx, vy, vz;
    double positionSec;
    double lengthSec;
    unsigned __int64 hash;       // what they SAY they are playing, from STATE
    unsigned __int64 voiceHash;  // what `voice` is ACTUALLY playing
    DWORD lastSeen;
};

bool Net_Init();
void Net_Shutdown();
void Net_Tick();                  // pumps receive; called from Radio_Tick
bool Net_IsUp();
bool Net_IsStarted();      // socket open, relay not necessarily known yet
void* Net_RealSendto();    // for the toggle test; see net.cpp
// The relay has answered a HELLO recently, and how many others it says share
// the room. A relay address is derived from the game server's port and never
// verified, so without these "connected" only ever meant "we did the
// arithmetic" -- see Net_RelayAcked.
bool Net_RelayAcked();
int  Net_RelayOthers();
bool Net_ShouldStream();          // acked AND somebody there to hear it
bool Net_RelayOriginated(unsigned type);   // came from the relay, not a player
// Has the server's own relay had long enough to answer? Pure; see net.cpp.
bool Net_ShouldFallBack(bool everAcked, bool alreadyFellBack,
                        bool haveFallback, unsigned long sinceFirstHelloMs);
bool Net_UsingFallback();
void Net_OnConfigReloaded();   // the .ini changed; re-evaluate the relay
// Should a new peer take over as "the server we are on"? Pure; see net.cpp.
bool Net_ShouldRelatch(long seenNow, long seenAtCand, long candHits);
bool Net_HasServer();             // the game is connected to a server
unsigned Net_RoomId();            // also used to scope Mumble's context
const char* Net_ServerText();     // "1.2.3.4:14567 -> relay :16509", for the log/UI
// Something the player needs to see on screen -- a version mismatch above all,
// which otherwise looks exactly like the feature being switched off. Empty when
// all is well.
const char* Net_AlertText();
int  Net_RemoteCount();
const RemoteRadio* Net_RemoteAt(int index);

// Where we are standing. Travels in HELLO so the relay can range-gate, which
// is what stops a full server relaying every radio to every player.
void Net_SetListenerPosition(const float* pos);

// Pushes however much encoded audio the wall clock says is owed. Cheap and a
// no-op unless we are actually streaming.
void Net_PumpAudio(const float* emitterPos);
void Net_SendArtChunk(unsigned __int64 hash, unsigned char index,
                      unsigned char chunks, unsigned short total,
                      const void* data, unsigned short bytes,
                      const float* pos);
void Net_SendReport(unsigned targetClientId, float concealedPct,
                    int bufferedMs, float kbps);
void Net_SendOffer(unsigned __int64 hash, unsigned size, unsigned chunks, int format);
void Net_SendRequest(unsigned targetClientId, unsigned __int64 hash,
                     unsigned first, unsigned short count);
void Net_PumpTransfer();
void Net_PumpVoice(const float* listenerPos);

// Called by the radio whenever the local state changes materially.
void Net_PublishState(unsigned __int64 hash, const char* title,
                      double positionSec, double lengthSec,
                      const float* pos, const float* vel,
                      bool playing, bool inVehicle);

// Remote voices are driven from here once per tick.
void Remote_Tick();
void Remote_Reset();
// remote.cpp owns the voice-slot table, so anyone else tearing a remote down
// (net.cpp's timeout path) has to hand the slot back through here.
void Remote_FreeVoiceSlot(int voice);

// ---------------------------------------------------------------- streaming
// Opus, for listeners who do not hold the song locally. The hash path stays
// primary -- this is the fallback. See stream.cpp.
bool Stream_SendBegin(const char* path, double startSec, float gain);
void Stream_SendStop();
bool Stream_IsSending();
void Stream_SendPump(const float* emitterPos, void (*emit)(const void* pkt, int len));

// Measured, not configured. This is what actually crossed the wire.
struct StreamStats {
    float    kbps;
    float    concealedPct;   // frames Opus invented to cover loss
    unsigned packets;
    int      bufferedMs;
    unsigned underruns;      // times the ring ran dry and output silence
};
bool Stream_SendStats(StreamStats* out);
bool Stream_RecvStats(int voice, StreamStats* out);

// Adaptive bitrate. Listeners report what is arriving; the worst one governs.
void Stream_ReportFromListener(float concealedPct, int bufferedMs);
void Stream_AdaptBitrate();
int  Stream_CurrentBitrate();

bool  Stream_RecvBegin(int voice, unsigned clientId);
bool  Stream_RecvBeginEx(int voice, unsigned clientId, int prerollMs);
// Audio and voice packets carry different headers, so the frame table's offset
// has to be passed in rather than assumed.
void  Stream_RecvPacketEx(int voice, const void* pkt, int len, int headBytes,
                          const unsigned short* sizes, int frames, unsigned seq);
void  Stream_RecvRelease(int voice);
void  Stream_RecvPacket(int voice, const void* pkt, int len);
bool  Stream_RecvReady(int voice);      // enough buffered to start cleanly
void* Stream_RecvDataSource(int voice);
int   Stream_RecvBufferedMs(int voice);

// ---------------------------------------------------------------- text
// GDI-rendered strings baked into textures and cached; see text.cpp. The
// texture type is whatever the compiled-in gfx backend uses -- see gfx.h.
struct GfxDevice;
struct GfxTexture;

bool Text_Init(const char* face, int size, int weight);
void Text_Shutdown();
void Text_ReleaseTextures();
int  Text_LineHeight();
bool Text_Measure(const char* s, int* w, int* h);
bool Text_Get(GfxDevice* dev, const char* s,
              GfxTexture** outTex, int* outW, int* outH,
              float* outU, float* outV);

// ---------------------------------------------------------------- mute
// Silencing individual players, by name so it survives their reconnecting.
// See mute.cpp.
void        Mute_Load();
void        Mute_Save();
bool        Mute_Is(const char* name);       // level 0
float       Mute_Level(const char* name);    // 1.0 for anyone not listed
void        Mute_SetLevel(const char* name, float level);
bool        Mute_Toggle(const char* name);   // returns the new state
int         Mute_Count();
const char* Mute_At(int index);

// ---------------------------------------------------------------- mumble
// Publishing position and orientation into Mumble's shared-memory block, so
// people already using Mumble get positional audio in BF1942 without touching
// our voice chat. See mumble.cpp.
bool Mumble_Init();
void Mumble_Shutdown();
bool Mumble_IsUp();
void Mumble_Update(const float* pos, const float* front, const float* top,
                   const char* playerName, unsigned roomId);

// ---------------------------------------------------------------- settings
// An in-game view onto the same Config the .ini fills in -- no second copy of
// the truth. See settings.cpp.
int         Settings_Count();
bool        Settings_IsHeader(int index);
bool        Settings_IsText(int index);   // prose, not a setting
const char* Settings_Label(int index);
void        Settings_ValueText(int index, char* out, int cap);
void        Settings_Adjust(int index, int direction);
int         Settings_Save();

// Key bindings are captured -- select one, press Ctrl+Enter, then press the key
// you want -- because stepping through virtual key codes cannot reach a
// function key or a side mouse button.
bool Settings_IsKeyRow(int index);
bool Settings_IsRanged(int index);   // a number, so holding an arrow may repeat
void Settings_BeginCapture(int index);
bool Settings_IsCapturing();
int  Settings_CapturingIndex();
void Settings_CancelCapture();
void Settings_PollCapture();
int  Settings_ConflictWith(int index);   // another row on the same key, or -1

// ---------------------------------------------------------------- overlay
void Overlay_OnEndScene(GfxDevice* dev);
void Overlay_OnDeviceLost();
// Where the settings list should sit. Split out because the cursor only lands
// on settings, so trailing prose needs deliberate handling to be reachable.
int  Settings_ScrollFor(int sel, int scroll, int rows, int total);

// ---------------------------------------------------------------- hooks
bool InstallHooks();
void Hooks_OnFrame();     // called from the hooked EndScene, on the game's thread

// BF1942 imports every socket call from WSOCK32 BY ORDINAL, with no names in
// its import table, so the by-name walker cannot reach them.
bool HookImportOrdinal(HMODULE module, const char* dllName, unsigned ordinal,
                       void* replacement, void** outOriginal);

// ---------------------------------------------------------------- loudness
//
// Per-track gain so a quiet rip and a loud one come out at the same level.
// Keyed on the content hash, measured in the background, cached on disk.
void  Loudness_Init(const char* dllDir);
void  Loudness_Shutdown();
void  Loudness_Enqueue(const char* const* paths, const unsigned __int64* hashes,
                       int count);
float Loudness_GainFor(unsigned __int64 hash);   // 1.0 until measured
bool  Loudness_Known(unsigned __int64 hash);
float Loudness_GainFrom(float peak, float rms, float targetDb);
bool  Loudness_Analyse(const char* path, float* outPeak, float* outRms);
