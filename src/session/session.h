// SessionOpenMP -- co-op multiplayer for Session, as an overlay on N solo games.
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software Foundation,
// either version 3 of the License, or (at your option) any later version. It is
// distributed WITHOUT ANY WARRANTY; see the GNU GPL (LICENSE) for details.
//
// Additional permission under GNU GPL version 3 section 7: you may link and convey this
// work combined with the Epic Online Services SDK and the proprietary game runtime it
// loads into. See LICENSE-EXCEPTION.txt.
// SessionOpenMP -- the session: the only place that knows about BOTH the wire and the game.
// Responsibilities, and deliberately nothing else:
//   * find OUR pawn (IsLocallyControlled -- never a heuristic)
//   * publish our own State at a fixed rate, scaled by peer count
//   * keep one Stream + one Proxy PER PEER, bound 1:1 by the TRANSPORT's peer index
//   * spawn/drive/retire proxies as peers arrive, go quiet, and leave
// Identity comes from the transport, never from anything inside a payload. That is what stops a buggy
// or hostile sender from wearing another peer's stream.
#pragma once
#include "../replication/replication.h"
#include "../game/proxy.h"
#include <cstdint>

namespace omp { namespace session {

struct Config {
    float publishHzMax   = 60.0f;   // one peer: full rate
    float publishHzMin   = 30.0f;   // many peers. The quantized wire costs ~1/3 the bytes, which buys
                                    // this floor -- a higher floor tightens the snapshot buffer's
                                    // delay, so remotes in big lobbies lag less.
    float quietMs        = 1500.0f; // stream silent this long -> stop the proxy's board simulating
    float dropMs         = 30000.0f;// ...and this long -> release the slot entirely
    bool  enabled        = true;
    // A chat line arrived. Called on the GAME thread, from OnPacket, with the SENDER'S OWN name (it
    // travels with the message so a line keeps the name it was said under). A callback rather than a
    // queue because the session layer must not know the UI exists.
    // `peerId` is the sender's TRANSPORT INDEX -- the identity a slot is keyed by, and the only one of
    // the three (name / row / actor pointer) that a caller may hold on to. Anything that has to attach
    // the line to the person who said it -- a speech bubble over their skater -- keys on this; the
    // name is a label two people can share.
    void (*onChat)(int peerId, const char* name, const char* text) = nullptr;
    // A peer sent a packet this build cannot parse -- in practice, a different mod version. Fired
    // ONCE per peer, so it is safe to put in front of the player. Optional: the session already logs
    // it, and this exists so the UI can say it where the player is actually looking.
    void (*onVersionMismatch)(int peerId) = nullptr;
    // Session happenings worth a line in the chat box: a player joining, a player changing maps.
    // Plain prose, already formatted -- the UI shows it as a system line.
    void (*onNotice)(const char* text) = nullptr;
    // Is the local player composing a chat message right now? Rides every published snapshot as one
    // flag bit; peers render it as the "..." bubble. Null = never typing.
    bool (*isTyping)() = nullptr;
};

struct Stats {
    int      peers = 0, proxiesAlive = 0;
    uint32_t published = 0, received = 0, appliedFrames = 0;
    float    publishHz = 0;
    int      dropOwn = 0, dropRemote = 0;   // dropped objects: ours published / peers' standing here
    int      dropWorld = 0;                 // level props standing on the session layout
};

// Called once per game frame. `ownPawn` may be null (menus, loading) -- everything degrades to a no-op.
// `nowUs` is a monotonic microsecond clock; `sampleState` fills our OWN State from the game.
void Init(void (*logf)(const char*));
uint64_t PeerPlaybackUs(int peerIdx);
void Shutdown();
void SetConfig(const Config& c);
// The body-feel bridge (SessionTweaks <-> proxies), reached through the loader's exports: the tweaks
// module hands over its own riding-body settings, and reads back each live proxy and its owner's.
void SetOwnBodyFeel(const int16_t* v, int n, int ver);
int  ProxyActors(void** out, int cap);                              // live proxy skater actors
int  ProxyPeerIndex(void* actor);                                   // the transport peer index behind one, -1 if none
int  ProxyPeerName(void* actor, char* out, int cap);                // their skater name (a LABEL, may be empty); 0 = not a proxy, or away
void SetOwnHeadLook(float yawDeg, float pitchDeg);                  // SessionTweaks: where our head looks off the board (0/0 = nowhere)
int  ProxyHeadLook(void* actor, float* yawDeg, float* pitchDeg);    // a proxy's transported head look; 0 = not a proxy, 1 = off the board, 2 = riding
int  ProxyBodyFeel(void* actor, int16_t* out, int cap, int* verOut); // 0 = that peer sent none

// ---- proximity voice. Capture and the wire live in session; the sound itself is the game's
// (game/voice_audio). `peerId` is the transport index, as everywhere; a mute is persisted by the
// peer's PeerId (mutelist.h) and applied on OUR end only.
// Go to where a peer is standing. REQUEST, not an action: the menu row that asks for this runs on
// the game's UI path, and putting a skater somewhere belongs on the session's own frame, which owns
// the pawn and every proxy. Honoured on the next frame, or dropped with a log line saying why.
void RequestTeleportTo(int peerId);
// Is this peer in OUR level with a skater standing in it? What decides whether teleporting to them
// can do anything, so the row can say so instead of declining silently.
bool PeerIsHere(int peerId);

void VoiceSetMuted(int peerId, bool muted);
bool VoiceIsMuted(int peerId);
bool VoiceTalking(int peerId);            // a voice frame from them within the last ~300 ms
bool VoiceSelfTalking();                  // our microphone gate is open right now
void VoiceSetLoopback(bool on);           // "Hear yourself": our own frames, played from our skater
// ---- pose hold. SessionTweaks tells us its sitting pose is on the skeleton; that skeleton then
// travels (thinned to on-change) and peers keep the last one between sweeps.
void SetOwnPoseHold(bool on);
// A player's radio stream (SessionTweaks' radio prop plays one app from its owner's PC). Game thread.
int   RadioSources(uint32_t* pids, char* names, int nameCap, int cap);   // the apps with sound open, playing first
int   RadioStreamStart(uint32_t pid, const char* name);                   // capture that app; 1 = asked for
void  RadioStreamStop();
int   RadioStreamState(char* why, int cap);                               // 0 off, 1 starting, 2 live, -1 failed
void  RadioSetListener(int peerIdx, bool wanted);                        // OWNER: this player's radio is playing ours
void* RadioPeerWave(int peerIdx, bool rewind);                           // LISTENER: the wave their stream plays into
void* RadioOwnWave(bool rewind);                                          // OWNER: ...and the wave OUR OWN stream plays into
int   RadioPeerStreaming(int peerIdx);                                    // their frames arrived in the last second
bool VoiceLoopback();
const Config& GetConfig();
Stats GetStats();

// The frame hook. `gatherOwn` returns false if our own state cannot be read this frame (menu, dead pawn).
using GatherFn = bool (*)(void* ownPawn, repl::State& out);
void Frame(void* ownPawn, uint64_t nowUs, uint64_t nowMs, GatherFn gatherOwn);

// Transport delivery: called for every sideband packet, with the transport-established peer index.
void OnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs);
// A peer's world changed / left: drop its proxy pointers (they died with the world).
void ForgetProxies();
// Release EVERY slot -- required before a transport BACKEND SWITCH, because slots are keyed by
// transport peer index and shm slot 0 / EOS peer 0 are different humans (a reused stream would render
// the newcomer on the old sender's clock). Boards get OnQuiet first (no board may keep simulating
// without a writer). NOTE: proxy ACTORS are forgotten, not destroyed -- an old proxy may remain
// standing as a statue until the next world change (known limitation; no DestroyActor signature yet).
void ResetAll();

// ---- the live peer roster, for UI. Index 0..PeerSlots()-1; returns false for an empty slot, so
// callers iterate the whole range rather than assuming density -- slots are keyed by transport index
// and are deliberately never compacted, because the slot IS the identity.
// `name` is the peer's own skater name from their cosmetics packet, or empty if it has not arrived.
// Is any peer we are currently driving in the replay editor? Their machine will not evaluate our
// skeleton while they scrub, so our anim DRIVERS are useless to them however good they are -- we have
// to send them the finished pose instead. Read by pose::Capture; see the pose lane in replication.h
// for the full mirror-image argument.
bool AnyPeerReplaying();

int  PeerSlots();
// `peerIdOut` is the peer's TRANSPORT INDEX -- the identity a slot is keyed by, stable for as long as
// that peer is connected and never reused while they are. UI must remember a selection by THIS, not
// by a name (two players may share one) and not by a row position (the roster is rebuilt live, so a
// join or a leave silently re-points an index at somebody else).
bool PeerAt(int slot, char* nameOut, int nameCap, void** proxyActorOut, int* peerIdOut = nullptr);
// Where that peer is: the INTERNAL level name they published. Empty until their cosmetics packet has
// landed. Resolve it for display with game::PrettyMapName.
bool PeerMap(int slot, char* out, int cap);
// Is this peer composing a chat message right now (their transported typing flag, gated to live,
// present peers)? Drives the "..." bubble.
bool PeerTyping(int peerId);
// Resolve an identity to the actor it currently has, or null if they have left / have no proxy yet.
// Always go through this at the moment of use. A cached actor pointer from an earlier frame is a
// dangling pointer as soon as that peer drops, and handing one to the engine (e.g. the replay
// camera's _lookAtTarget) is a crash with our DLL nowhere in the stack.
void* PeerActorById(int peerId);
// True if this actor is one of OUR proxies. The local pawn discovery uses it as a veto: a proxy
// is a real actor of the player's own skater class, so the engine's own "is this locally
// controlled" test cannot tell them apart if a controller ever possesses one.
bool  IsProxyActor(void* actor);
// Per-peer visibility in the LOCAL player's replay (ProxyTuning::recordPeers): a hidden peer is
// parked out of playback and concealed until the editor closes. Set by the pause menu; the loader
// calls RestoreHiddenAfterReplay at the playback-exit edge.
void  SetPeerReplayHidden(int peerId, bool hidden);
bool  PeerReplayHidden(void* actor);
void  RestoreHiddenAfterReplay(void (*logf)(const char*));

// ---- replay sync (the "Sync Replay" pause-menu row). ON requests the peer's own state history
// over the wire and, once it lands, shows their skater in the local replay driven by THEIR data at
// the scrub position. Only meaningful while the local player is in playback; every sync is
// single-playback-session (leaving the editor drops the buffers and resets the toggles).
bool SetPeerReplaySync(int peerId, bool on);
// 0 off, 1 transferring, 2 ready (showing), 3 failed -- for the menu row / logging.
int  PeerReplaySyncState(int peerId);

// ---- SAVED REPLAYS. The peers being driven from a synced history in the local editor right now,
// in the form the sidecar keeps (replication/sidecar.h): what a save needs to bring them back.
// `anchorEndUs` is their history time at the END of the replay timeline. Returns how many were filled.
struct SavedPeer {
    int               peerIdx = -1;
    char              name[40] = {};
    repl::CosmeticSet cosmetics;
    bool              haveWear = false;
    repl::WearSet     wear;
    bool              haveSkel = false;
    repl::SkelPrint   skel;
    uint64_t          anchorEndUs = 0;
};
int SyncedPeersForSave(SavedPeer* out, int cap);

// ---- DROPPED OBJECTS (Session's object dropper -- LB off the board). See game/dropper.h for the
// model. The policy is the "Dropped Objects" pause-menu row, and it decides ONLY what happens to the
// sets everyone had SAVED before the session; live placements always replicate above Off.
//   0 Off     -- nothing syncs at all.
//   1 Live    -- only objects placed, moved or removed DURING the session. Nobody's saved set
//                travels, so a peer can grind a rail that is simply not there for you.
//   2 Shared  -- one player's saved set is the world (the lowest stable id among everyone present,
//                so every machine picks the SAME one without a host concept and it survives a host
//                leaving). Everyone else hides their own saved set for the duration -- visually and
//                for collision; no save is ever written -- and gets it back on leaving.
// The policy itself lives in the preferences (MpPrefs_DropMode) so it survives a restart and either
// menu can write it from its own thread; Frame reads it every tick, so there is no apply step and no
// second copy to keep in sync. This is the read-back, for logging and the overlay.
uint8_t DropPolicy();

// A player's dropped objects, per viewer. Hidden = not in YOUR world (seen or ridden); they are not
// told and nobody else is affected. Persisted by player id, like the mute list.
bool ObjectsHidden(int peerId);
void SetObjectsHidden(int peerId, bool hidden);
int  ObjectCount(int peerId);                  // how many of theirs are in play right now
// The nearest remote objects on screen (within maxDistCm), nearest first: where to hang a tag
// (world cm), whose it is, and a key that stays the same for the same object. For owner tags while
// the local player is in the object dropper.
struct DropTagView { float loc[3]; char owner[40]; uint32_t key; };
int NearbyDropObjects(DropTagView* out, int cap, float maxDistCm, int vw, int vh);

// WHAT THE DROPPER FRAME DOES THIS TICK, as a decision on its own so the gate can check it.
// These three used to be one `if`, and the difference between two of them cost a park: "the player
// turned it off" and "we never resolved the symbols" are permanent, and the right answer is to put
// the world back; "the level's dropper cannot be read RIGHT NOW" is a blink, and the right answer is
// to hold. Treating the blink as the off switch wiped every peer's objects on a single bad frame.
enum class DropTick { Run, Hold, PutBack };
DropTick DropTickFor(bool policyOn, bool symbolsAvailable, bool managerReadable);

}} // namespace omp::session
