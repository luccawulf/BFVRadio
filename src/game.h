// Everything that differs between the Battlefield 1942 and Battlefield Vietnam
// builds, in one place.
//
// Both games are Refractor, both are x86, both ImageBase 0x00400000, and both
// import every WSOCK32 call by ordinal -- so the radio, the wire protocol,
// voice, transfer and the whole UI are shared verbatim. What is left is this
// file: which Direct3D to hook, where the game keeps its player profile, and
// the engine pointers that are specific to one build of one executable.
//
// build.bat defines exactly one BFR_GAME_* and everything below follows from it.
// Nothing else in the tree should test for a game.

#pragma once
#ifndef BFR_GAME_H
#define BFR_GAME_H

#if !defined(BFR_GAME_BF1942) && !defined(BFR_GAME_BFV)
  #error "define BFR_GAME_BF1942 or BFR_GAME_BFV -- see build.bat"
#endif

#if defined(BFR_GAME_BF1942)

  #define BFR_D3D8                 1
  #define GAME_NAME                "Battlefield 1942"
  #define GAME_INI_NAME            "BF42Radio.ini"
  #define GAME_LOG_NAME            "BF42Radio.log"

  // Mods to search for the player's profile, in order. Retail plus both
  // official expansions -- whichever one they last played wins.
  #define GAME_MODS                { "bf1942", "xpack1", "xpack2" }
  #define GAME_MOD_COUNT           3

  // The relay sits at the game server's port plus this. Using the game's
  // release year is arbitrary but memorable, and it keeps the two games' relays
  // apart on a box running both: 14567+1942 = 16509 here, 15567+2004 = 17571
  // for Vietnam. Overridable from the ini as Network/PortOffset, or bypassed
  // entirely with Network/RelayPort.
  #define GAME_PORT_OFFSET         1942
  // Default port of a PUBLIC relay, for servers that run none of their own.
  // Same number a local relay would bind for a standard-port game server,
  // so one host can serve both roles without a second daemon.
  #define GAME_FALLBACK_PORT       16509

  // Vehicle chain. Every one of these is specific to this BF1942.exe build and
  // is overridable from the ini, because a different build moves them all.
  #define GAME_USE_CHAIN_DEFAULT   1
  #define GAME_PLAYERMGR_ADDR      0x00971EAC
  #define GAME_ENTITYMGR_ADDR      0x0095F8D4
  #define GAME_GETNAME_THUNK       0x005B7B30
  #define GAME_LOCAL_ID_VEC        0x228

  // ObjectTemplate class ids, read as data off the template's vtable.
  #define GAME_CLS_PLAYERCONTROL   0xC4C2   // in a vehicle; name is the vehicle's
  #define GAME_CLS_SOLDIER         0x9493   // on foot
  #define GAME_CLS_SEAT            0xC4C6   // a child seat, not the vehicle root
  #define GAME_CLS_FREECAMERA      0x948B   // spectating or dead

  // Object -> ObjectTemplate, and the vtable slot getName occupies. Both are
  // re-derived at runtime if they ever stop matching; these just make the first
  // resolve correct instead of the second.
  #define GAME_TEMPLATE_OFFSET     0x4C
  #define GAME_GETNAME_SLOT        5

#elif defined(BFR_GAME_BFV)

  #define BFR_D3D9                 1
  #define GAME_NAME                "Battlefield Vietnam"
  #define GAME_INI_NAME            "BFVRadio.ini"
  #define GAME_LOG_NAME            "BFVRadio.log"

  // BFV keeps the same two-file profile layout under a differently named mod.
  // The folder ships as "BfVietnam"; Windows does not care about the case, but
  // matching what is on disk keeps the log readable.
  #define GAME_MODS                { "BfVietnam" }
  #define GAME_MOD_COUNT           1

  // See the BF1942 block: 15567 + 2004 = 17571, which is where bfvradiod binds.
  #define GAME_PORT_OFFSET         2004
  // Default port of a PUBLIC relay, for servers that run none of their own.
  // Same number a local relay would bind for a standard-port game server,
  // so one host can serve both roles without a second daemon.
  #define GAME_FALLBACK_PORT       17571

  // Recovered statically from BfVietnam.exe (retail, 9,690,624 bytes). Every
  // step of the method was first made to reproduce BF1942's known-good values
  // from its binary alone, then run unchanged on this one:
  //
  //   getName thunk   the only `lea eax,[ecx+8] ; ret` in .text. Unique in both
  //                   executables, so there is nothing to choose between.
  //   playerMgr       the hot .data global whose loads are followed by an
  //                   adjacent begin/end pointer pair -- a std::vector member.
  //                   The same scan picks BF1942's 0x00971EAC at +0x228; here
  //                   it picks this one, with the vector at +0x244.
  //   entityMgr       the global that gets a `call [reg+0x24]` in the same
  //                   neighbourhood as a playerMgr use, i.e. the lookup the
  //                   chain hands the player id to. On BF1942 that isolates the
  //                   known 0x0095F8D4 by 35 hits to 3; here, 97 to 11.
  //
  // CONFIRMED IN GAME. The whole chain resolves and names vehicles correctly,
  // tested across roughly ten of them. The method vtable slots (0x24 getEntity,
  // 0x38 getControl, 0x3C getTransform) and the object field offsets turned out
  // to match BF1942 exactly; the one thing that differs is where getName sits in
  // the ObjectTemplate vtable, below.
  //
  // Set UseVehicleChain=0 in the ini to switch it off without rebuilding.
  #define GAME_USE_CHAIN_DEFAULT   1
  #define GAME_PLAYERMGR_ADDR      0x00D444C4
  #define GAME_ENTITYMGR_ADDR      0x00D7D01C
  #define GAME_GETNAME_THUNK       0x00700DB0

  // BFV grew PlayerManager: the local-player id vector sits at +0x244 rather
  // than BF1942's +0x228. This is the one struct offset known to have moved.
  #define GAME_LOCAL_ID_VEC        0x244

  // Identical to BF1942, and not by assumption: the ids are handed out in
  // registration order by the shared engine, and of the 15 template classes
  // that resolve in both executables, all 15 carry the same id. Recovered from
  // the `dice.ref2.world.ObjectTemplate.<Name>` registration sites.
  #define GAME_CLS_PLAYERCONTROL   0xC4C2   // PlayerControlObject
  #define GAME_CLS_SOLDIER         0x9493   // BFSoldier
  #define GAME_CLS_SEAT            0xC4C6   // SeatObject
  #define GAME_CLS_FREECAMERA      0x948B   // FreeCamera
  // BFV's own radio, for reference: MusicPlayer is 0x94BD.

  // Confirmed in game across Cobra, Corsair, F4Phantom, Mig17 and ZSU. The
  // template offset is the same 0x4C as BF1942 -- it was only the getName slot
  // that moved, BFV having inserted a virtual ahead of it.
  #define GAME_TEMPLATE_OFFSET     0x4C
  #define GAME_GETNAME_SLOT        6

#endif

#endif // BFR_GAME_H
