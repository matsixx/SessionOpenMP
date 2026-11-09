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
// SessionOpenMP -- session orchestration.
#include "omp_peers.h"
#include "session.h"
#include "modapi.h"
#include "replay_ghosts.h"
#include "../debug.h"
#include "../transport/transport.h"
#include "../game/game_syms.h"
#include "../game/cosmetics.h"
#include "../game/audio.h"
#include "../game/teleport.h"
#include "../game/pose.h"
#include "../game/spectate.h"
#include "../game/dropper.h"
#include "../ui/mp_prefs.h"
// Voice is built into the mod only (OMP_VOICE): the tools' library build of this file has neither
// Opus nor the engine-side sound, so the same names collapse to nothing there.
// Not voice: hiding a player's dropped objects has nothing to do with the microphone.
#include "objhide.h"
#ifdef OMP_VOICE
#include "../game/voice_audio.h"
#include "../voice/voice_capture.h"
#include "../voice/radio_capture.h"
#include "mutelist.h"
#include <opus.h>
#else
namespace omp { namespace game { namespace voice {
struct Voice { void* comp = nullptr; void* compActor = nullptr; bool playing = false; int primeSamples = 0, trimAbove = 0; };
inline void ProxyGone(Voice& v) { v.comp = nullptr; v.compActor = nullptr; v.playing = false; }
inline void Stop(Voice&) {}
}}}
#endif
namespace omp { namespace session {
// One voice being heard: the engine-side sound, its decoder, where its frame sequence is, and when
// it last spoke. A peer's lives on their slot; the loopback's ("Hear yourself") on our own skater.
struct VoiceRx {
    game::voice::Voice voice;
    void*    dec = nullptr;              // OpusDecoder*, created on the first frame, kept
    uint16_t seq = 0;
    bool     seqValid = false;
    uint64_t lastUs = 0;                 // last frame: the silence timeout and "talking"
    bool     seen = false;               // first-frames line printed
};
// A player's RADIO STREAM, as heard here -- and, on the owner's side, whether that player asked for ours.
// The wave and its ring are ours; the COMPONENT that plays it is SessionTweaks' (on their radio prop), so
// nothing here spawns or stops a sound.
struct RadioRx {
    game::voice::Voice voice;
    void*    dec = nullptr;              // OpusDecoder*, created on the first frame, kept
    uint16_t seq = 0;                    // the LAST frame's sequence
    bool     seqValid = false;
    uint64_t lastUs = 0;
    bool     seen = false;
    uint64_t wantUntilUs = 0;            // OWNER side: send them our stream until then (they re-ask every few s)
};
}}
#ifdef _WIN32
#define PSAPI_VERSION 2          // K32EnumProcessModules from kernel32 -- no psapi.lib dependency
#include <windows.h>
#include <psapi.h>
#include <cmath>
#endif
#include "../replication/replaysync.h"
#include "../replication/dropsync.h"
#include <cstring>
#include <cstdio>

namespace omp { namespace session {

static const int kMaxPeers = 32;
static_assert(kMaxPeers == OMP_MAX_PEERS, "per-peer table out of step with omp_peers.h");

struct Slot {
    bool        used = false;
    int         peerIdx = -1;
    repl::Stream stream;
    game::Proxy  proxy;
    // MICROSECONDS, and from the SAME clock Frame() is given. ONE CLOCK PER SUBTRACTION: mixing epochs
    // (say, a millisecond stamped from nowUs against a GetTickCount64 millisecond) underflows the
    // unsigned subtraction, which reads as an enormous quiet time and releases every slot the frame
    // after it opens. Session liveness is nowUs, end to end.
    uint64_t    lastPacketUs = 0;        // last SKATER SNAPSHOT: drives the proxy (hold, then nothing)
    uint64_t    lastAnyUs = 0;           // last packet of ANY lane: proof their game is running
    bool        quietHandled = false;
    bool        idleAnnounced = false;   // "no skater updates but still here" said once per idle spell
    // ---- cosmetics: their look, and whether this proxy is currently wearing it.
    repl::CosmeticSet cosmetics;
    repl::WearSet     wear;               // their board's scuffs; applied to the proxy's materials
    bool              haveWear = false;
    repl::BodyFeelSet bodyFeel;          // the peer's SessionTweaks riding-body knobs (ver 0 = none)
    // proximity voice: the engine-side sound, their decoder, the frame sequence, and the mute
    VoiceRx     vrx;                     // their voice, as heard here
    RadioRx     rrx;                     // their radio stream, as heard here (and whether they want ours)
    bool        voiceMuted = false, voiceMuteChecked = false;
    bool        poseHeld = false;        // their OMPS hold, for the one-line edge log
    bool        haveCosmetics = false;
    // Keyed on the ACTOR, never a plain "already dressed" bool: `Proxy::Forget()` drops the actor on a
    // world change while the SLOT survives (same peer), so a bool stays true and the RESPAWNED proxy is
    // never dressed -- it keeps the look a fresh skater is built from, i.e. the LOCAL player's. A
    // different actor has by definition not been dressed, so every respawn re-dresses by construction.
    void*       wornForActor = nullptr;  // null = needs dressing (new set, respawn, world change)
    void*       wearAppliedFor = nullptr; // the board their wear was last written onto
    // ---- chat: the last message id seen from this peer, so a redelivery cannot print twice.
    uint32_t    lastChatId = 0;
    bool        haveChatId = false;
    // Said once per peer: an unreadable packet repeats at the send rate, and a warning that
    // repeats 60 times a second is a log flood, not a warning.
    bool        rejectedSpoken = false;
    // Said once per peer: held unspawned awaiting the lobby roster's vouch (see the spawn gate).
    bool        unvouchedSpoken = false;
    // This peer is composing a chat message (their latest sampled snapshot says so). Drives the
    // "..." bubble over their skater; read through PeerTyping(), which also gates out quiet and
    // away peers so a dropped connection cannot leave the dots hanging over a frozen skater.
    bool        peerTyping = false;
    // This peer has the replay editor open (their latest sampled snapshot says so). Drives the
    // per-peer packet choice in the publish loop: a scrubbing peer gets RESULTS, everyone else
    // keeps DRIVERS. Latched from the stream, so a quiet peer keeps their last known state.
    bool        peerReplaying = false;
    // Hidden from the LOCAL player's replay: their components are parked and the actor concealed
    // while playback runs. Reset when playback ends -- the next replay starts with everyone shown.
    bool        replayHidden = false;
    // Within board-sim range of the local player (hysteresis lives here, where the distance is
    // measured). Starts near so a board simulates until proven far.
    bool        boardNear = true;
    bool        deckNear = true;    // the same verdict for the DECK, which a set-down board takes away
    // Non-null = this actor is concealed because the LOCAL player is in replay playback. The replay
    // editor is your own instance: peers stay fully live underneath (driven, buffered, current the
    // frame you exit) but invisible. Keyed on the ACTOR, wornForActor-style, so a respawn mid-
    // playback gets hidden too and a world change cannot leave the flag pointing at a dead actor.
    void*       replayConcealedActor = nullptr;
    // This peer has been announced in chat ("<name> joined"). Set when their name first lands (it
    // rides cosmetics), so the announcement can use it; reset with the slot.
    bool        joinAnnounced = false;
    // In a DIFFERENT level from us. Their proxy (if one exists) is hidden and undriven until they
    // come back -- see the gate in Frame. Read by PeerAt/PeerActorById, which report no actor for an
    // away peer: it is hidden in a world they are not in, so nothing should point a nameplate or a
    // replay camera at it.
    bool        away = false;
    // ---- replay sync: this peer's own state history, transferred on request, shown in OUR replay.
    bool        syncOn = false;          // the menu's wish; the transfer/buffer state lives in replaysync
    uint64_t    syncReqSentUs = 0;       // when we asked -- anchors their buffer's newest to our clock
    // Their stable identity, hashed, as it rides their set packets -- the SHARED policy's tiebreak.
    // Unknown until their first set lands, and "unknown" deliberately means "not in the running":
    // a peer with the feature off never sends one and can never be picked as the canonical set.
    uint64_t    dropAuthKey = 0;
    bool        haveDropAuth = false;
    bool        worldSetFresh = false;   // a COMPLETE world layout from this peer awaits the frame
    // THE SENDER'S SKELETON, by bone-name hash. Arrives on its own rare message and is HELD here
    // until their proxy mesh exists to attach it to -- the packet routinely beats the spawn. Fed to
    // the pose layer whenever either side of that pair changes.
    repl::SkelPrint skel;
    bool        haveSkel = false;
    void*       skelFedFor = nullptr;    // the mesh we last fed it to; a respawn re-feeds
    // WHO this slot is, as the transport named them when it was claimed. An index can be reclaimed for
    // another player (eos_transport addPeerEx); a mismatch ORPHANS the slot -- peerIdx -1, released by
    // Frame on the game thread -- and the newcomer gets a fresh one.
    char        peerId[64] = {0};
    bool        orphaned = false;
    // The per-peer name cache for interned loop/trick names -- see AudioNameCache. Applied at
    // OnPacket, before the state reaches the stream, so everything downstream is complete.
    repl::AudioNameCache nameCache;
    // Synced-replay AUDIO. The cursor is the owner-clock time up to which their history's one-shot
    // events have already been fired; each frame fires (cursor, now] exactly once. A scrub JUMP --
    // backwards, or forward by more than a breath -- resyncs the cursor silently instead of firing
    // the gap: jumping the timeline must not burst-replay every sound in between.
    uint64_t    syncAudioUs = 0;
    bool        syncWasDriven = false;   // falling edge stops any loops the sync playback started
    // ---- dropped objects: the props THIS peer has in OUR world. The wire updates this table (ids,
    // target poses, what is new and what is gone); Frame does every game call from it. Splitting it
    // that way keeps actor spawning on the engine-tick anchor where the proxy spawn already lives,
    // and means a burst of packets cannot spawn a burst of actors mid-pump.
    struct DropObj {
        bool     used = false;
        uint16_t id = 0;
        void*    actor = nullptr;        // null = not spawned yet
        char     cls[64] = {0};          // needed until it is spawned; kept for the log after
        bool     spawnFailed = false;    // resolved to nothing here: never retried, never re-logged
        float    tgtLoc[3] = {0,0,0}, tgtQuat[4] = {0,0,0,1};
        float    curLoc[3] = {0,0,0}, curQuat[4] = {0,0,0,1};
        bool     seeded = false;         // cur == tgt at least once (a fresh object is never slid in)
        bool     dead = false;           // the wire says it is gone; Frame destroys it and frees the slot
    };
    DropObj     drop[dropsync::kMaxSetRecords];
    bool        dropGenSeen = false;
    uint8_t     dropGen = 0;
};

// When the local player ENTERED playback (mode 2), our clock. The replay timeline's END is this
// moment; a synced peer's buffer-newest is their syncReqSentUs moment. The difference maps scrub
// seconds onto their history. 0 = not in playback.
static uint64_t g_playbackEnteredUs = 0;

// Unsigned timestamps must never be subtracted raw: a sample stamped slightly in the future (clock
// granularity, a reordered call) wraps to ~1.8e19 instead of going negative, which reads as "ancient"
// to every > comparison. Saturating at 0 makes the worst case "treat it as brand new", which is the
// harmless direction for a liveness test.
static uint64_t sinceUs(uint64_t now, uint64_t then) { return (now > then) ? (now - then) : 0; }

static Slot   g_slots[kMaxPeers];

// A slot handed to a NEW peer forgets the old one's voice (the decoder object is reused; its state
// is flushed by the sequence reset on their first frame).
static void voiceResetPeer(Slot& s) {
    s.vrx.seqValid = false; s.vrx.lastUs = 0; s.vrx.seen = false;
    s.voiceMuteChecked = false; s.voiceMuted = false;
    game::voice::ProxyGone(s.vrx.voice);
    s.rrx.seqValid = false; s.rrx.lastUs = 0; s.rrx.seen = false; s.rrx.wantUntilUs = 0;
    game::voice::ProxyGone(s.rrx.voice);        // the ring: nothing of the last player's stream is heard
}
static Config g_cfg;
static Stats  g_st;
static void (*g_logf)(const char*) = nullptr;
static uint64_t g_lastPubUs = 0;
static bool     g_cosResend = false;   // a new peer appeared: re-send our look without waiting 10 s
static bool     g_skelResend = false;  // ...and our skeleton, for the same reason
static bool     g_nameResend = false;  // ...and un-interned loop/trick names, ditto
// SessionTweaks' analog-crouch clock, resolved by GetProcAddress -- the same seam its menu pages use
// to find OUR exports, run the other way. Both mods ship as main.dll in different folders, so module
// enumeration + a distinctive export name is the only sane linkage. Probed until found, then cached;
// a session without SessionTweaks (or an older one) simply never resolves it, and every cranked
// frame carries the "not scrubbed" sentinel -- peers play the vanilla descent, exactly as today.
typedef int (*TwkCrankVisClockFn)(float*);
static TwkCrankVisClockFn twkCrankVisClock() {
#ifdef _WIN32
    static TwkCrankVisClockFn fn = nullptr;
    static uint64_t nextProbeMs = 0;
    if (fn) return fn;
    const uint64_t now = GetTickCount64();
    if (now < nextProbeMs) return nullptr;
    nextProbeMs = now + 1000;
    HMODULE mods[512]; DWORD need = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
        const int n = (int)(need / sizeof(HMODULE));
        for (int i = 0; i < n && i < 512; i++) {
            auto f = (TwkCrankVisClockFn)GetProcAddress(mods[i], "Twk_CrankVisClock");
            if (f) { fn = f; break; }
        }
    }
    return fn;
#else
    return nullptr;
#endif
}
static bool     g_anyPeerReplaying = false;   // somebody is scrubbing and needs our finished pose
static repl::State g_ownLast;      // last successfully gathered own state (for spawn placement)
static bool        g_haveOwn = false;

// ---- DROPPED OBJECTS, our own side. See session.h for what the policy means.
static uint8_t  g_dropPolicy = 2;             // Shared -- the default the menu row starts on
static bool     g_dropResend = false;         // a new peer, or our world changed: full resync now
static uint8_t  g_dropGen = 0;                // bumped whenever OUR localIds stop meaning what they meant
static uint16_t g_dropNextId = 1;
static bool     g_dropAdopted = false;        // we are the one hiding our own saved set
// ---- THE LEVEL'S OWN PROPS. The session layout is THE HOST'S ARRANGEMENT, applied by every client
// to its OWN copy of the real actors (nothing is spawned -- the actor named is baked into the map).
// This table is that layout: `tgt` is the pose the session says each prop stands on, seeded by the
// host from its own world, folded forward by moves from whoever is holding a prop, and REPUBLISHED
// by the host alone on the resync beat -- from this table, never from an actor readback, because an
// actor mid-chase lags its target and echoing it is what made two clients fight. One writer per
// prop at any moment: the holder while held, the host's stored value otherwise.
struct WorldEntry {
    char     name[64];
    bool     mine;             // WE are holding it: we publish, and we ignore everyone else
    int      holder;           // peer index currently holding it, or -1
    uint64_t heldUs;           // when we last heard from that holder -- a claim goes stale
    float    tgtLoc[3], tgtQuat[4];
    float    curLoc[3], curQuat[4];
    bool     seeded;           // cur primed (a fresh entry is stamped, never slid across the map)
    bool     driving;          // the actor is being driven toward tgt
    bool     inSet;            // transient mark while applying a host layout
    float    lastSentLoc[3], lastSentQuat[4];
};
static WorldEntry g_world[dropsync::kMaxWorldRecords];
static int        g_worldN = 0;
static bool       g_worldOn = false;          // the session layout is applied
static bool       g_worldSeeded = false;      // the HOST half: our arrangement has been tabled
static const uint64_t kWorldClaimStaleUs = 2000000ull;

static WorldEntry* worldFind(const char* name) {
    for (int i = 0; i < g_worldN; i++) if (_stricmp(g_world[i].name, name) == 0) return &g_world[i];
    return nullptr;
}
static WorldEntry* worldAdd(const char* name) {
    if (WorldEntry* w = worldFind(name)) return w;
    if (g_worldN >= (int)(sizeof(g_world) / sizeof(g_world[0]))) return nullptr;
    WorldEntry& w = g_world[g_worldN++];
    memset(&w, 0, sizeof(w));
    strncpy_s(w.name, sizeof(w.name), name, _TRUNCATE);
    w.holder = -1; w.tgtQuat[3] = 1; w.curQuat[3] = 1; w.lastSentQuat[3] = 1;
    return &w;
}
static void worldTearDown() {
    game::dropper::RestoreWorldAll(g_logf);
    g_worldN = 0; g_worldOn = false; g_worldSeeded = false;
}
// Our published set, as of the last enumeration: the diff baseline. Keyed by ACTOR pointer, which is
// stable for as long as the object exists and dies with the world (which is exactly when the
// generation bumps), so no id ever outlives its meaning.
struct OwnDrop {
    void*    actor = nullptr;
    uint16_t id = 0;
    char     cls[64] = {0};
    float    loc[3] = {0,0,0}, quat[4] = {0,0,0,1};
    bool     seen = false;                    // marked during a diff pass; unmarked = gone
};
static OwnDrop g_ownDrop[game::dropper::kMaxObjects];
static int     g_ownDropN = 0;
static int     g_dropSpawnCapSaid = 0;

uint8_t DropPolicy() { return g_dropPolicy; }

// ---- WHOSE OBJECTS, AND WHETHER YOU SEE THEM ------------------------------------------------------
bool ObjectsHidden(int peerId) {
    const char* id = omp::PeerIdStr(peerId);
    return id && *id && ObjHide_Is(id);
}
void SetObjectsHidden(int peerId, bool hidden) {
    const char* id = omp::PeerIdStr(peerId);
    if (!id || !*id) return;
    const char* name = "?";
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerId && s.cosmetics.skaterName[0]) { name = s.cosmetics.skaterName; break; }
    if (hidden) ObjHide_Add(id, name);
    else        ObjHide_Remove(id);
}
int ObjectCount(int peerId) {
    for (auto& s : g_slots) {
        if (!s.used || s.peerIdx != peerId) continue;
        int n = 0;
        for (auto& d : s.drop) if (d.used && !d.dead) n++;
        return n;
    }
    return 0;
}
// THE NEAREST REMOTE OBJECTS ON SCREEN, for owner tags while the local player is in the dropper.
// Only objects actually STANDING in our world (a hidden or away player's have no actor, so they are
// never tagged). The point sits a little above the object's root, which for most props is its base,
// so the tag reads as ON it. `key` is stable per object, so a tag keeps its widget as the ranking moves.
int NearbyDropObjects(DropTagView* out, int cap, float maxDistCm, int vw, int vh) {
    if (!out || cap <= 0) return 0;
    if (cap > 64) cap = 64;
    const float kLiftCm = 60.0f;
    float dists[64];
    int n = 0;
    for (auto& sl : g_slots) {
        if (!sl.used || sl.away) continue;
        const char* owner = sl.cosmetics.skaterName[0] ? sl.cosmetics.skaterName : "?";
        for (auto& d : sl.drop) {
            if (!d.used || d.dead || !d.actor) continue;
            const float p[3] = { d.curLoc[0], d.curLoc[1], d.curLoc[2] + kLiftCm };
            float px[2], dist = 0.0f;
            if (!game::ProjectWorldToViewport(p, px, &dist) || dist > maxDistCm) continue;
            if (px[0] < 0.0f || px[1] < 0.0f || px[0] > (float)vw || px[1] > (float)vh) continue;
            // Keep the nearest `cap`, sorted by distance.
            int at = n;
            while (at > 0 && dists[at - 1] > dist) at--;
            if (at >= cap) continue;
            const int last = (n < cap) ? n : cap - 1;
            for (int k = last; k > at; k--) { out[k] = out[k - 1]; dists[k] = dists[k - 1]; }
            memcpy(out[at].loc, p, sizeof(p));
            strncpy_s(out[at].owner, sizeof(out[at].owner), owner, _TRUNCATE);
            out[at].key = ((uint32_t)(sl.peerIdx & 0xff) << 16) | (uint32_t)d.id;
            dists[at] = dist;
            if (n < cap) n++;
        }
    }
    return n;
}

void Init(void (*logf)(const char*)) {
    g_logf = logf;
    modapi::SetLogger(logf);
    replaysync::SetSendFn(&Send);
    dropsync::SetSendFn(&Send);
#ifdef OMP_VOICE
    voice::Capture_Init(logf);           // the microphone thread; idle until the mode says otherwise
    radiocap::Init(logf);                // a radio's app capture; no thread until a stream starts
#endif
}

// Our dropped-object ids stop meaning what they meant: a world change (every actor died with it), a
// session reset, a policy change. Bump the generation, forget the baseline, and tell everyone.
static void dropNewGeneration(const char* why) {
    g_dropGen++;
    dropsync::SetOwnGen(g_dropGen);      // every packet it sends carries OURS, asks included
    g_ownDropN = 0; g_dropNextId = 1;
    g_dropResend = true;
    if (g_logf && why) { char m[140]; snprintf(m, sizeof(m), "[drop] generation %u (%s)",
                         (unsigned)g_dropGen, why); g_logf(m); }
}
void ResetAll() {
    int n = 0;
    for (auto& s : g_slots) if (s.used) {
        // DESTROY, not just Forget. `Forget` only drops our POINTERS -- the actors keep standing in
        // the world, so on its own it strands everyone you were skating with in your now
        // single-player game until the next map load. This is the LAST code that will ever hold these
        // pointers, so if it does not remove them, nothing will. Live world, game thread: the one
        // place a proxy can be taken out properly. (Shutdown() and ForgetProxies() deliberately do
        // NOT come here -- a DLL unload and a world change have no actors left to destroy.)
        s.proxy.Destroy(g_logf); game::voice::ProxyGone(s.vrx.voice);
        s.used = false; n++;
    }
    if (n && g_logf) { char m[120]; snprintf(m, sizeof(m), "[session] reset -- %d peer slot(s) released", n); g_logf(m); }
    replaysync::DropAll(); g_playbackEnteredUs = 0;
    // Peers' props go with them, and OUR OWN SET COMES BACK. Leaving a session with your park still
    // hidden would look exactly like the mod deleted it.
    game::dropper::ResetAll(g_logf);
    g_dropAdopted = false;
    dropsync::ResetAll();
    dropNewGeneration("session reset");
    modapi::Reset();                                  // other mods' channels: everyone has left
}
// NOT ResetAll: this runs from the mod's destructor, i.e. DLL unload, where the game may already be
// tearing itself down -- and Retire touches actors, the replay camera and the audio system. Hiding a
// skater buys nothing in a process that is exiting, so drop the pointers and touch nothing.
void Shutdown() {
    for (auto& s : g_slots) { s.proxy.Forget(); game::voice::ProxyGone(s.vrx.voice); s.used = false; }
}
void SetConfig(const Config& c) { g_cfg = c; }
const Config& GetConfig() { return g_cfg; }
Stats GetStats() { return g_st; }

static Slot* slotFor(int peerIdx, uint64_t nowUs) {
    for (auto& s : g_slots) {
        if (!s.used || s.peerIdx != peerIdx) continue;
        const char* now = PeerIdStr(peerIdx);
        if (!now || !now[0] || !s.peerId[0] || !_stricmp(now, s.peerId)) return &s;
        // The transport reclaimed this index for somebody else. Nothing of the old player may reach
        // the newcomer, and no game object may be touched here (this is the packet pump): detach the
        // slot and let Frame release it.
        s.peerIdx = -1; s.orphaned = true;
        if (g_logf) { char m[200]; snprintf(m, sizeof(m), "[session] peer %d is now a different player (%s"
                      " replaced %s) -- the old slot is released", peerIdx, now, s.peerId); g_logf(m); }
        break;
    }
    for (auto& s : g_slots) {
        if (s.used) continue;
        s.stream.Reset(); s.proxy.Forget(); voiceResetPeer(s);          // nothing carries across to a new peer
        s.used = true; s.peerIdx = peerIdx; s.lastPacketUs = nowUs; s.lastAnyUs = nowUs;
        s.quietHandled = false; s.idleAnnounced = false;
        { const char* id = PeerIdStr(peerIdx); strncpy_s(s.peerId, id ? id : "", _TRUNCATE); s.orphaned = false; }
        memset(&s.cosmetics, 0, sizeof(s.cosmetics));   // padding too -- it is memcmp'd for changes
        s.haveCosmetics = false; s.wornForActor = nullptr; s.peerReplaying = false;
        s.wear = repl::WearSet{}; s.haveWear = false; s.wearAppliedFor = nullptr;
        s.peerTyping = false;
        s.rejectedSpoken = false; s.unvouchedSpoken = false;
        s.replayHidden = false; s.boardNear = true; s.deckNear = true; s.replayConcealedActor = nullptr;
        s.away = false; s.joinAnnounced = false;
        s.syncOn = false; s.syncReqSentUs = 0;
        for (auto& d : s.drop) d = Slot::DropObj();
        s.dropGenSeen = false; s.dropGen = 0;
        s.dropAuthKey = 0; s.haveDropAuth = false; s.worldSetFresh = false;
        s.skel = repl::SkelPrint(); s.haveSkel = false; s.skelFedFor = nullptr;
        s.syncAudioUs = 0; s.syncWasDriven = false;
        // THE NAME CACHE DIES WITH THE SLOT. It is keyed by the SENDER's loop handles, which mean
        // nothing across peers -- a recycled slot that kept it would resolve a new peer's interned
        // (nameless) loops and tricks to the PREVIOUS peer's names, on every packet that is not a
        // refresh. That is 3 packets in 4 carrying a wrong trick name, which reads as a proxy stuck
        // in an animation that never ends, and it never self-heals because the wrong answer is
        // always available. Missed in the interning round; a reconnect is exactly when it bites.
        s.nameCache = repl::AudioNameCache{};
        dropsync::ForgetPeer(peerIdx);
        g_skelResend = true;                         // they need OUR skeleton too
        g_nameResend = true;                         // ...and full loop/trick NAMES on the next
                                                     // publish: the refresh counters are per-process,
                                                     // so a peer joining mid-trick would otherwise
                                                     // wait on a cycle that is not theirs
        g_cosResend = true;                          // they need OUR look too, now rather than in 10 s
        g_dropResend = true;                         // ...and our dropped objects, for the same reason
        if (g_logf) { char m[120]; snprintf(m, sizeof(m), "[session] stream opened for peer %d", peerIdx); g_logf(m); }
        return &s;
    }
    return nullptr;                                  // full: drop rather than steal another peer's slot
}

// ---- DROPPED OBJECTS: wire -> the peer's object table. No game calls here (see the Slot comment).
static Slot::DropObj* dropFind(Slot& s, uint16_t id) {
    for (auto& d : s.drop) if (d.used && d.id == id) return &d;
    return nullptr;
}
static Slot::DropObj* dropAlloc(Slot& s, uint16_t id) {
    if (Slot::DropObj* e = dropFind(s, id)) return e;
    for (auto& d : s.drop) if (!d.used) { d = Slot::DropObj(); d.used = true; d.id = id; return &d; }
    return nullptr;                                   // their set is bigger than the cap: ignore the rest
}
static void dropSetTarget(Slot::DropObj& d, const dropsync::Rec& r, bool withClass) {
    memcpy(d.tgtLoc,  r.loc,  sizeof(d.tgtLoc));
    memcpy(d.tgtQuat, r.quat, sizeof(d.tgtQuat));
    if (withClass && r.id[0]) {
        strncpy_s(d.cls, sizeof(d.cls), r.id, _TRUNCATE);
        // A class-carrying record is a fresh chance: a spawn that failed TRANSIENTLY (the dangling
        // resolve was one; an engine hiccup could be another) retries on the peer's next resync
        // beat instead of staying a hole until their generation changes. Bounded by the 6 s beat,
        // so a genuinely uninstallable object costs one attempt per beat, not a spawn storm.
        d.spawnFailed = false;
    }
    d.dead = false;
}
// Mark every object this peer still has for destruction. Frame does the destroying; a peer whose
// packets stop arriving keeps its objects (they are still THERE in their world) until it is released.
static void dropMarkAllDead(Slot& s) { for (auto& d : s.drop) if (d.used) d.dead = true; }

// Peers whose copy of OUR set does not match the heartbeat's hash, and who have therefore asked for
// it. Acted on by the next publish tick, which sends the set to THESE peers only -- the 6 s beat
// itself carries nothing but the hash now.
static bool g_dropWant[kMaxPeers] = { false };
static bool g_dropWantAny = false;

static void applyDropUpdate(Slot& s, const dropsync::Update& up, int peerIdx, uint64_t nowUs) {
    if (up.haveAuth) { s.dropAuthKey = up.authKey; s.haveDropAuth = true; }
    if (up.setWanted && peerIdx >= 0 && peerIdx < kMaxPeers) { g_dropWant[peerIdx] = true; g_dropWantAny = true; }
    if (up.genReset) {
        // Their ids stopped meaning what they meant (their world changed, or they reset). Everything
        // we hold for them is stale by definition -- including the ACTORS, which are still standing
        // in our world and must go.
        // SAID OUT LOUD. This was the last path that could destroy every object a peer had given us
        // without a word in the log, and chasing the 1.2.7 flashing cost a round precisely because
        // the paths that do that were silent. Only when there is something to lose, so a peer's
        // first-ever packet -- which always resets -- does not print for nothing.
        int held = 0;
        for (const auto& d : s.drop) if (d.used) held++;
        if (held && g_logf) { char m[240]; snprintf(m, sizeof(m),
            "[drop] peer %d changed generation (%u -> %u, told by %s) -- dropping the %d object(s)"
            " we held for them", peerIdx, (unsigned)up.genResetWas, (unsigned)up.gen,
            up.genResetFrom ? up.genResetFrom : "?", held); g_logf(m); }
        dropMarkAllDead(s);
        s.dropGenSeen = true; s.dropGen = up.gen;
    }
    if (up.setReady) {
        int n = 0;
        const dropsync::Rec* set = dropsync::SetRecords(peerIdx, &n);
        // The other half of the publish line above. A set that arrives and a set that publishes are
        // the two facts that, together, say which side of the wire lost it.
        // PER PEER, not per process. One shared pair of "last" values printed a line whenever ANY
        // peer's count differed from the previous line's, so the peer index printed and the set
        // described could belong to different peers -- reading those logs, a peer that never changed
        // looked like it was alternating. A diagnostic that misattributes is worse than none.
        if (g_logf && peerIdx >= 0 && peerIdx < kMaxPeers) {
            static int     lastN[kMaxPeers]   = { 0 };
            static uint8_t lastGen[kMaxPeers] = { 0 };
            static bool    saidOnce[kMaxPeers] = { false };
            if (!saidOnce[peerIdx] || n != lastN[peerIdx] || up.gen != lastGen[peerIdx]) {
                saidOnce[peerIdx] = true; lastN[peerIdx] = n; lastGen[peerIdx] = up.gen;
                char m[220];
                snprintf(m, sizeof(m), "[drop] peer %d set gen=%u: %d object(s)%s%s", peerIdx,
                         (unsigned)up.gen, n, n ? " -- first is " : "", n ? set[0].id : "");
                g_logf(m);
            }
        }
        // IS THIS THE SAME SET WE ALREADY HOLD? A set whose ids we already have is free -- the sweep
        // below revives them where they stand. A set of ids we have never seen destroys everything we
        // hold for this peer and spawns the lot again, one for one, which is what an object flashing
        // actually IS. The counters say which of the two is happening and which way round.
        if (g_logf && n > 0) {
            int fresh = 0;
            for (int i = 0; i < n; i++) if (!dropFind(s, set[i].localId)) fresh++;
            int stale = 0;
            for (auto& d : s.drop) {
                if (!d.used) continue;
                bool kept = false;
                for (int i = 0; i < n && !kept; i++) kept = (set[i].localId == d.id);
                if (!kept) stale++;
            }
            if (fresh || stale) {
                static uint64_t lastChurnUs = 0;
                if (!lastChurnUs || sinceUs(nowUs, lastChurnUs) > 1000000ull) {
                    lastChurnUs = nowUs;
                    char m[220];
                    snprintf(m, sizeof(m), "[drop] peer %d set churn: %d of %d id(s) are new to us,"
                             " %d of ours are not in it -- each is a destroy and a respawn",
                             peerIdx, fresh, n, stale);
                    g_logf(m);
                }
            }
        }
        // MARK AND SWEEP against the full set: what is in it lives, what is not is gone. This is the
        // one message that may delete, which is why an incomplete set is never applied (dropsync only
        // reports setReady once every part of a generation has landed).
        for (auto& d : s.drop) if (d.used) d.dead = true;
        for (int i = 0; i < n; i++) {
            Slot::DropObj* d = dropAlloc(s, set[i].localId);
            if (!d) break;
            dropSetTarget(*d, set[i], true);
        }
    }
    for (int i = 0; i < up.nPlace; i++) {
        Slot::DropObj* d = dropAlloc(s, up.place[i].localId);
        if (d) dropSetTarget(*d, up.place[i], true);
    }
    for (int i = 0; i < up.nMove; i++) {
        // A move for an id we do not know is not an error and not a spawn: a kMove carries no class
        // name, so there is nothing to spawn FROM. The next set or place brings it, at its current
        // pose, and the drag simply becomes visible a beat later.
        if (Slot::DropObj* d = dropFind(s, up.move[i].localId)) dropSetTarget(*d, up.move[i], false);
    }
    for (int i = 0; i < up.nRemove; i++)
        if (Slot::DropObj* d = dropFind(s, up.remove[i])) d->dead = true;

    // ---- THE LEVEL'S OWN PROPS. A complete layout is only a FLAG here: whether this peer is the
    // one whose layout counts is the frame's decision (it knows who the host is), and the records
    // stay retrievable from dropsync storage until then -- so a layout that arrives before authority
    // resolves is simply picked up late rather than lost.
    if (up.worldSetReady && g_dropPolicy == 2) s.worldSetFresh = true;
    // ...then a pose, from whoever is holding it. WE WIN WHILE WE HOLD IT: a pose for a prop in our
    // own hands would pull it out of them every packet, and both clients would pull against each
    // other for as long as both were dragging. Letting go hands it straight back.
    if (up.haveWorldMove && g_dropPolicy == 2) {
        WorldEntry* w = worldAdd(up.worldMoveName);
        if (g_logf && debug::Get().dropWorld) { static int said = 0; if (said < 20) { said++; char m[200];
            snprintf(m, sizeof(m), "[drop/world] peer %d moved '%s' claim=%d -> %s", peerIdx,
                     up.worldMoveName, (int)up.worldMoveClaim,
                     (!w ? "NO ENTRY (table full)" : w->mine ? "IGNORED, we are holding it" : "accepted"));
            g_logf(m); } }
        if (w && !w->mine) {
            memcpy(w->tgtLoc,  up.worldMoveLoc,  sizeof(w->tgtLoc));
            memcpy(w->tgtQuat, up.worldMoveQuat, sizeof(w->tgtQuat));
            w->driving = true;
            w->holder  = up.worldMoveClaim ? peerIdx : -1;
            w->heldUs  = up.worldMoveClaim ? nowUs : 0;
        }
    }
}

static void voiceOnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs);
static void radioOnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs);
void OnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs) {
    if (!g_cfg.enabled) return;
    // ANY packet is proof of life. The skater stream drives the proxy and its silence is handled in
    // Frame (hold the pose, and eventually release) -- but a game that has stopped streaming while
    // still sending its other lanes (its dropped objects every few seconds, voice, chat) is running
    // and in the lobby. A tabbed-out game does exactly that. Releasing on stream silence alone made
    // such a player leave and rejoin every dropMs: the next lane packet reopened the slot.
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerIdx) { s.lastAnyUs = nowUs; break; }
    // Replay-sync protocol traffic (requests for and chunks of a peer's own state history). Checked
    // first: chunks arrive at hundreds per second mid-transfer.
    if (replaysync::IsSyncPacket(data, len)) {
        replaysync::OnPacket(peerIdx, data, len, nowUs, g_logf);
        return;
    }
    // Other mods' messages (modapi.h). Routed ahead of the snapshot fallback like every lane.
    if (modapi::IsPacket(data, len)) {
        modapi::OnPacket(peerIdx, data, len, nowUs);
        return;
    }
    // ---- DROPPED OBJECTS. Routed before the snapshot path like every other lane: the snapshot
    // Unpack is the FALLBACK branch, and an unrecognised magic there trips the once-per-peer
    // "different SessionOpenMP version" warning. Nothing here touches the game -- it only updates the
    // slot's object table, which Frame then turns into spawns, moves and removals.
    if (dropsync::IsPacket(data, len)) {
        if (g_dropPolicy == 0) return;
        dropsync::Update up;
        if (!dropsync::OnPacket(peerIdx, data, len, up)) return;
        Slot* ds = slotFor(peerIdx, nowUs);
        if (!ds) return;
        applyDropUpdate(*ds, up, peerIdx, nowUs);
        return;                                            // NOT a snapshot: no stream push, no liveness
    }
    // The sender's skeleton, by bone name. Rare, and it must be HELD rather than applied here: the
    // pose layer is keyed by the MESH that wears the pose, and their proxy may not exist yet.
    if (repl::IsSkeletonPacket(data, len)) {
        repl::SkelPrint sp;
        if (!repl::UnpackSkeleton(data, len, sp)) return;
        Slot* ss = slotFor(peerIdx, nowUs);
        if (!ss) return;
        const bool changed = !ss->haveSkel || ss->skel.n != sp.n ||
                             memcmp(ss->skel.hash, sp.hash, sizeof(uint32_t) * (size_t)sp.n) != 0;
        ss->skel = sp; ss->haveSkel = true;
        if (changed) {
            ss->skelFedFor = nullptr;                // re-feed: their character was rebuilt
            if (g_logf) { char m[140]; snprintf(m, sizeof(m),
                "[pose] peer %d skeleton: %d bones (poses map by name)", peerIdx, (int)sp.n);
                g_logf(m); }
        }
        return;                                      // NOT a snapshot: no stream push, no liveness
    }
    // Several message types share this transport, routed by magic. Cosmetics are rare and large; the
    // 60 Hz snapshot stays small and self-contained.
    // Voice: the most frequent lane while anyone talks, so it is routed before the rare ones.
    if (repl::IsVoicePacket(data, len)) { voiceOnPacket(peerIdx, data, len, nowUs); return; }
    // A player's radio stream: only ever sent to us because our radio asked for it.
    if (repl::IsRadioPacket(data, len)) { radioOnPacket(peerIdx, data, len, nowUs); return; }
    // A peer's pose hold (sitting): keep their last transported skeleton between the sweeps.
    if (repl::IsPoseHoldPacket(data, len)) {
        bool hold = false; uint16_t ttl = 0;
        if (!repl::UnpackPoseHold(data, len, &hold, &ttl)) return;
        Slot* hs = slotFor(peerIdx, nowUs);
        if (!hs) return;
        void* hm = hs->proxy.actor() ? game::SkaterMeshOf(hs->proxy.actor()) : nullptr;
        // A RELEASE IS PLAYED OUT, NOT OBEYED ON ARRIVAL (pose.cpp Note): everything else about them is
        // applied from the interpolated stream, which is this far behind. Letting go on arrival cut the
        // last of their blend-out and snapped the skeleton.
        uint32_t keepMs = ttl;
        if (!hold) {
            const float d = hs->stream.stats().delayMs;
            const float k = (d > 0.0f ? d : 0.0f) + 40.0f;               // + a publish gap of margin
            keepMs = (uint32_t)(k > 400.0f ? 400.0f : k);
        }
        if (hm) game::pose::NoteHold(hm, hold, keepMs);
        if (hold != hs->poseHeld && g_logf) { hs->poseHeld = hold; char m[140];
            if (hold) snprintf(m, sizeof(m), "[pose] peer %d holds their pose (sitting)", peerIdx);
            else snprintf(m, sizeof(m), "[pose] peer %d released their pose -- held %u ms more, until the playback catches up", peerIdx, keepMs);
            g_logf(m); }
        return;                                      // NOT a snapshot: no stream push, no liveness
    }
    // A peer's body-feel settings (their SessionTweaks riding-body knobs). Held on the slot for the
    // tweaks module to read back per proxy; nothing here touches the game.
    if (repl::IsBodyFeelPacket(data, len)) {
        repl::BodyFeelSet b;
        if (!repl::UnpackBodyFeel(data, len, b)) return;
        Slot* bs = slotFor(peerIdx, nowUs);
        if (!bs) return;
        const bool changed = bs->bodyFeel.ver != b.ver || bs->bodyFeel.n != b.n ||
                             memcmp(bs->bodyFeel.v, b.v, sizeof(int16_t) * (size_t)b.n) != 0;
        bs->bodyFeel = b;
        if (changed && g_logf) { char m[120]; snprintf(m, sizeof(m),
            "[bodyfeel] peer %d riding-body settings: v%d, %d values", peerIdx, (int)b.ver, (int)b.n);
            g_logf(m); }
        return;                                      // NOT a snapshot: no stream push, no liveness
    }
    if (repl::IsCosmeticsPacket(data, len)) {
        // The wear section shares the cosmetics magic but nothing else: it carries no items, must not
        // go through the merge, and must NOT trigger a re-dress -- re-merging a character to move a
        // scuff is orders of magnitude more work than the scuff is worth. It is applied straight onto
        // the proxy's materials instead.
        if (len >= 5 && data[4] == repl::kCosWear) {
            repl::WearSet wset;
            if (!repl::UnpackWear(data, len, wset)) return;
            Slot* ws = slotFor(peerIdx, nowUs);
            if (ws) { ws->wear = wset; ws->haveWear = true; ws->wearAppliedFor = nullptr; }
            return;
        }
        repl::CosmeticSet c; uint8_t section = 0;
        if (!repl::UnpackCosmetics(data, len, c, &section)) return;
        Slot* cs = slotFor(peerIdx, nowUs);
        if (!cs) return;
        // MERGE by section (clothing and board arrive separately so neither can starve the other), and
        // re-dress only when that section actually changed -- RefreshVisuals is not free and the sender
        // heartbeats these packets.
        repl::CosmeticSet merged = cs->cosmetics;
        merged.stance = c.stance; merged.modDigest = c.modDigest;
        // EVERY per-sender field must be listed here. The merge is deliberately field-selective (so
        // the two sections cannot starve each other), which means a field added to CosmeticSet and to
        // the wire is STILL dropped on the floor until it is named below -- the packet arrives intact
        // and the merged copy keeps its zero.
        memcpy(merged.skaterName, c.skaterName, sizeof(merged.skaterName));
        memcpy(merged.visualDef,  c.visualDef,  sizeof(merged.visualDef));
        memcpy(merged.mapName,    c.mapName,    sizeof(merged.mapName));
        if (section == repl::kCosBoard) { memcpy(merged.brd, c.brd, sizeof(merged.brd)); merged.nBoard = c.nBoard; }
        else                            { memcpy(merged.chr, c.chr, sizeof(merged.chr)); merged.nChar  = c.nChar;  }
        // ---- chat notices. Both ride this packet because it is where the facts live: the NAME
        // arrives only with cosmetics, and the map name travels here too. The join line waits for
        // the name rather than firing on the slot opening -- "somebody joined" with no name helps
        // nobody, and the name lands within a second.
        // Held to the same vouch as the spawn gate: the field case's ghost-lobby knockers sent
        // cosmetics too, and "<name> joined the session" for somebody EOS never placed in our lobby
        // is the same lie as their skater appearing. A slow-vouched real joiner announces on their
        // next cosmetics packet instead (heartbeats every 10 s).
        if (g_cfg.onNotice &&
            (BackendTrust() < TRUST_VOUCHED || PeerTrust(peerIdx) == TRUST_VOUCHED)) {
            char note[160] = {0};
            if (!cs->joinAnnounced && merged.skaterName[0]) {
                cs->joinAnnounced = true;
                char where[64] = {0};
                if (merged.mapName[0]) game::PrettyMapName(merged.mapName, where, sizeof(where));
                if (where[0]) snprintf(note, sizeof(note), "%s joined the session (%s)", merged.skaterName, where);
                else          snprintf(note, sizeof(note), "%s joined the session", merged.skaterName);
            } else if (cs->joinAnnounced && merged.mapName[0] && cs->cosmetics.mapName[0] &&
                       _stricmp(merged.mapName, cs->cosmetics.mapName) != 0) {
                char where[64] = {0};
                game::PrettyMapName(merged.mapName, where, sizeof(where));
                snprintf(note, sizeof(note), "%s went to %s",
                         merged.skaterName[0] ? merged.skaterName : "A player",
                         where[0] ? where : merged.mapName);
            }
            if (note[0]) g_cfg.onNotice(note);
        }
        const bool changed = !cs->haveCosmetics || memcmp(&cs->cosmetics, &merged, sizeof(merged)) != 0;
        cs->cosmetics = merged; cs->haveCosmetics = true;
        if (changed) {
            cs->wornForActor = nullptr;               // a new look: dress again
            // Both halves of a clothes change are now attributable from one log: the SENDER prints
            // "own look changed -> published", the RECEIVER prints this. If a peer changes clothes
            // and only one line appears, that names the side at fault immediately.
            if (g_logf) { char m[120];
                snprintf(m, sizeof(m), "[cosmetics] peer %d changed their look -> re-dressing", peerIdx);
                g_logf(m); }
        }
        return;                                            // NOT a snapshot: no stream push, no liveness
    }
    // ---- CHAT. Also not a snapshot. Dedupe by the sender's own message id: the reliable
    // channel should never deliver one twice, but a line printed twice is a visible defect and the
    // guard is one comparison.
    if (repl::IsChatPacket(data, len)) {
        repl::ChatMsg cm;
        if (!repl::UnpackChat(data, len, cm)) return;
        Slot* cs = slotFor(peerIdx, nowUs);
        if (!cs) return;
        if (cs->haveChatId && cm.id == cs->lastChatId) return;
        cs->lastChatId = cm.id; cs->haveChatId = true;
        if (g_cfg.onChat) g_cfg.onChat(peerIdx, cm.name, cm.text);
        return;
    }
    repl::State s; uint64_t senderUs = 0;
    if (!repl::Unpack(data, len, s, &senderUs)) {          // validated: magic, finiteness, unit quat
        // Dropping this silently is how version skew becomes unexplainable. The lobby join and the
        // P2P link both succeed no matter what build the peer runs; only the snapshot fails to
        // parse. The visible result is a player who connects and is then simply never there, which
        // reads as a broken mod rather than as a mismatch. So the FIRST rejection from a peer says
        // so, once, naming the likely cause. Not per-packet: a mismatched peer rejects 60 a second.
        Slot* bad = slotFor(peerIdx, nowUs);
        if (bad && !bad->rejectedSpoken) {
            bad->rejectedSpoken = true;
            if (g_logf) {
                // Say WHICH WAY the skew runs where the packet can tell us. A pre-OMPZ build's
                // snapshot carries a different magic letter and no version at all, so it can only be
                // named as older; from OMPZ on the major is right there in the packet and the
                // comparison is exact. Guessing is worse than saying nothing here -- "update" aimed
                // at the wrong person is a bug report.
                uint8_t major = 0, minor = 0;
                const repl::WirePeek why = repl::PeekWire(data, len, &major, &minor);
                char m[260];
                if (why == repl::kWireOtherMagic) {
                    snprintf(m, sizeof(m),
                             "[session] peer %d is on an OLDER SessionOpenMP than this one (their "
                             "snapshots predate the versioned wire). They need to update; until then "
                             "you will not see each other.", peerIdx);
                } else if (why == repl::kWireMajorSkew) {
                    snprintf(m, sizeof(m),
                             "[session] peer %d speaks snapshot wire v%u.%u, this build speaks v%u.%u "
                             "-- %s needs to update; until then you will not see each other.",
                             peerIdx, major, minor, repl::kWireMajor, repl::kWireMinor,
                             major > repl::kWireMajor ? "you" : "they");
                } else {
                    snprintf(m, sizeof(m),
                             "[session] peer %d sent %d byte(s) this build cannot read -- almost "
                             "certainly a different SessionOpenMP version. One of you needs to "
                             "update; until then you will not see each other.", peerIdx, len);
                }
                g_logf(m);
            }
            if (g_cfg.onVersionMismatch) g_cfg.onVersionMismatch(peerIdx);
        }
        return;
    }
    Slot* sl = slotFor(peerIdx, nowUs);
    if (!sl) return;
    // The wire minor is the mod channel's capability signal: only a peer at kCapableMinor or later
    // may be sent that lane (an older build would call it a version mismatch).
    { uint8_t mj = 0, mn = 0;
      if (repl::PeekWire(data, len, &mj, &mn) == repl::kWireOk) modapi::NoteSnapshot(peerIdx, mn); }
    // Interned names filled in HERE, before the state reaches the stream: named entries teach the
    // cache, nameless ones draw from it, and everything downstream still sees complete states.
    sl->nameCache.Resolve(s);
    sl->stream.Push(s, senderUs, nowUs);
    if (sl->idleAnnounced && g_logf) {
        sl->idleAnnounced = false;
        char m[140]; snprintf(m, sizeof(m), "[session] peer %d skater updates resumed after %llus",
                              peerIdx, (unsigned long long)(sinceUs(nowUs, sl->lastPacketUs) / 1000000));
        g_logf(m);
    }
    sl->lastPacketUs = nowUs;
    sl->quietHandled = false;
    g_st.received++;
}

int PeerSlots() { return kMaxPeers; }
uint64_t PeerPlaybackUs(int peerIdx) {
    for (const auto& s : g_slots) if (s.used && s.peerIdx == peerIdx && !s.away) return s.stream.playbackUs();
    return 0;
}
bool PeerAt(int slot, char* nameOut, int nameCap, void** proxyActorOut, int* peerIdOut) {
    if (slot < 0 || slot >= kMaxPeers) return false;
    const Slot& s = g_slots[slot];
    if (!s.used) return false;
    if (nameOut && nameCap > 0) {
        // Their own skater name, which cosmetics already carries -- no new wire field for a label.
        // It is a LABEL and nothing else: two players can pick the same one, so nothing may key on it.
        const char* n = (s.haveCosmetics && s.cosmetics.skaterName[0]) ? s.cosmetics.skaterName : "";
        strncpy_s(nameOut, (size_t)nameCap, n, _TRUNCATE);
    }
    // An away peer's actor is reported as NONE: it is hidden in a world they are not in, so a
    // nameplate over it, or a replay camera locked to it, would be pointing at nothing.
    if (proxyActorOut) *proxyActorOut = s.away ? nullptr : s.proxy.actor();
    if (peerIdOut)     *peerIdOut     = s.peerIdx;
    return true;
}

bool PeerMap(int slot, char* out, int cap) {
    if (!out || cap <= 0) return false;
    out[0] = 0;
    if (slot < 0 || slot >= kMaxPeers) return false;
    const Slot& s = g_slots[slot];
    if (!s.used || !s.haveCosmetics) return false;
    strncpy_s(out, (size_t)cap, s.cosmetics.mapName, _TRUNCATE);
    return out[0] != 0;
}

// Is this peer composing a chat message? False for quiet peers (a dropped connection must not
// leave "..." hanging) and for away peers (no skater on screen to hang it over).
bool PeerTyping(int peerId) {
    if (peerId < 0) return false;
    for (auto& s : g_slots)
        if (s.used && s.peerIdx == peerId)
            return s.peerTyping && !s.quietHandled && !s.away;
    return false;
}

void* PeerActorById(int peerId) {
    if (peerId < 0) return nullptr;
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerId) return s.away ? nullptr : s.proxy.actor();
    return nullptr;                       // they left, or the slot was reused by somebody else
}

// ---- replay sync (the pause menu's "Sync Replay" row). The setter only records the WISH; the
// request itself is stamped from Frame so it shares Frame's clock epoch. Toggling off cancels the
// transfer and drops any buffer; toggling on after a failure retries from scratch.
bool SetPeerReplaySync(int peerId, bool on) {
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerId) {
        if (!on) {
            s.syncOn = false; s.syncReqSentUs = 0;
            replaysync::CancelSync(peerId);
            return true;
        }
        if (game::LocalReplayMode() != 2) return false;   // the row only means something in playback
        if (replaysync::PeerSyncState(peerId, nullptr) == replaysync::SyncState::Failed)
            replaysync::CancelSync(peerId);               // clear the failure so Frame re-requests
        s.syncOn = true; s.syncReqSentUs = 0;
        return true;
    }
    return false;
}
int PeerReplaySyncState(int peerId) {
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerId) {
        if (!s.syncOn) return 0;
        int pct = 0;
        switch (replaysync::PeerSyncState(peerId, &pct)) {
        case replaysync::SyncState::Transferring: return 1;
        case replaysync::SyncState::Ready:        return 2;
        case replaysync::SyncState::Failed:       return 3;
        default:                                  return s.syncReqSentUs ? 1 : 0;
        }
    }
    return 0;
}

// The per-peer visibility switch for the replay editor, written by the pause menu.
void SetPeerReplayHidden(int peerId, bool hidden) {
    if (!game::Proxy::Tuning().recordPeers) return;
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerId) { s.replayHidden = hidden; return; }
}
bool PeerReplayHidden(void* actor) {
    if (!actor) return false;
    for (auto& s : g_slots) if (s.used && s.proxy.actor() == actor) return s.replayHidden;
    return false;
}
// Playback ended. Any peer hidden from the replay gets three things, in order: their components
// re-registered (they were parked, so the manager's own end-of-playback restore missed them), the
// game's own per-skater transition (being playback-driven zeroes the mesh's GlobalAnimRateScale,
// and only that call reliably puts the whole state back), and their actor unhidden. Then the flags
// reset, so the next replay starts with everyone shown.
void RestoreHiddenAfterReplay(void (*logf)(const char*)) {
    for (auto& s : g_slots) {
        if (!s.used || !s.replayHidden) continue;
        void* actor = s.proxy.actor();
        if (actor) {
            game::spectate::SetPeerShownInReplay(actor, true, logf);
            game::CallSkaterReplayMode(actor, game::LastLiveReplayMode());
        }
        s.replayHidden = false;
    }
}

bool IsProxyActor(void* actor) {
    if (!actor) return false;
    for (auto& s : g_slots) if (s.used && s.proxy.actor() == actor) return true;
    return ghosts::IsGhostActor(actor);           // a saved replay's cast is ours too
}

int SyncedPeersForSave(SavedPeer* out, int cap) {
    if (!out || cap <= 0 || game::LocalReplayMode() != 2 || !g_playbackEnteredUs) return 0;
    int n = 0;
    for (auto& s : g_slots) {
        if (n >= cap) break;
        // The same conditions that let the frame drive them: synced, complete, requested inside THIS
        // playback (the offsets below are only meaningful then).
        if (!s.used || !s.syncOn || !s.syncReqSentUs || s.syncReqSentUs < g_playbackEnteredUs) continue;
        if (replaysync::PeerSyncState(s.peerIdx, nullptr) != replaysync::SyncState::Ready) continue;
        const uint64_t newest = replaysync::BufferNewestUs(s.peerIdx);
        if (!newest) continue;
        SavedPeer& o = out[n];
        o = SavedPeer{};
        o.peerIdx = s.peerIdx;
        strncpy_s(o.name, sizeof(o.name), (s.haveCosmetics && s.cosmetics.skaterName[0]) ? s.cosmetics.skaterName : "", _TRUNCATE);
        if (s.haveCosmetics) o.cosmetics = s.cosmetics;
        o.haveWear = s.haveWear; if (s.haveWear) o.wear = s.wear;
        o.haveSkel = s.haveSkel; if (s.haveSkel) o.skel = s.skel;
        // Frame samples at newest - ((req - entered) + (total - cur)). A SAVE writes only the editor's
        // clip range [a, b] of that timeline (ComputePackContextInfo), so the loaded replay ENDS at b,
        // not at `total`: the anchor is their time at cur == b. Anchoring on `total` showed the peer
        // ahead by exactly what the end marker had cut off (field report, first sidecar round).
        float clipA = 0, clipB = 0, total = 0;
        const bool haveClip = game::ReplayClipRange(&clipA, &clipB, &total);
        const uint64_t cut = haveClip && total > clipB ? (uint64_t)((double)(total - clipB) * 1e6) : 0;
        const uint64_t lag = (s.syncReqSentUs - g_playbackEnteredUs) + cut;
        o.anchorEndUs = newest > lag ? newest - lag : 0;
        if (g_logf) { char m[220];
            snprintf(m, sizeof(m), "[ghost] save: peer %d anchored at the clip end -- clip %.2f..%.2f of %.2f s%s"
                     " (%.2f s cut from the end)", s.peerIdx, clipA, clipB, total,
                     haveClip ? "" : " [clip range UNREADABLE, timeline end used]", (double)cut / 1e6);
            g_logf(m); }
        n++;
    }
    return n;
}

// ---- the body-feel bridge. Our own settings arrive from the tweaks module whenever they change;
// the publish in Frame ships them. Each proxy's owner's set is read back by actor.
static repl::BodyFeelSet g_ownBodyFeel;
static bool              g_ownBodyFeelDirty = false;
// ---- the pose hold (sitting). SessionTweaks says "my skeleton is posed outside the graph"; the
// pose lane then captures every tick, Frame thins the sweeps to on-change + 1 Hz, and the OMPS
// heartbeat below tells receivers to keep the last skeleton in between.
// "then" was at least `gapUs` ago. A packet is stamped when the wire is pumped, which happens AFTER
// the frame's own timestamp was taken, so a stamp can sit a few microseconds in this frame's future;
// an unsigned subtraction then wraps to a value that trips every timeout (field: the peer's sound
// was stopped on the very frame it started, sixty times a second, and nothing was ever heard).
static inline bool olderThan(uint64_t nowUs, uint64_t thenUs, uint64_t gapUs) {
    return nowUs > thenUs && nowUs - thenUs > gapUs;
}
static bool     g_ownPoseHold = false;
// While a pose is held and MOVING, when the drivers last went out instead of a slice of skeleton (see the publish).
static uint64_t g_holdBlobUs = 0;
// 0 = OFF, and off is the default again. This was added as the second of two speculative fixes for the
// end-of-emote twitch and NEITHER was the cause -- that was the stamp having no weight, cured by the
// release fade. It stayed anyway, and it costs a fifth of the pose refresh rate on every moving pose:
// at a 30 Hz publish it takes ~6.7 of 30 updates a second to send drivers instead of the skeleton.
// Field 2026-09-20: "all the emotes and sitting used to look good" -- this is what changed, and it was
// never what made 10+ players work (that was the pose table going from 8 slots to 16, which costs
// nothing). The receiver's graph now only has to be right at the moment of RELEASE, and drivers resume
// at full rate the instant a pose ends, several updates before the 250 ms fade finishes.
// Set to 150000 to restore it if a frozen graph mid-emote ever turns out to matter for something else.
static const uint64_t kHoldBlobUs = 0;
static int8_t   g_ownHeadYaw = 0, g_ownHeadPitch = 0;   // rides every snapshot; see repl::State::headYaw
static uint64_t g_holdBeatUs = 0;
static int      g_holdOffLeft = 0;
void SetOwnHeadLook(float yawDeg, float pitchDeg) {
    auto q = [](float d) -> int8_t { if (!(d > -120.f)) d = d < 0.f ? -120.f : 0.f; if (d > 120.f) d = 120.f; return (int8_t)(d < 0.f ? d - 0.5f : d + 0.5f); };
    g_ownHeadYaw = q(yawDeg); g_ownHeadPitch = q(pitchDeg);
}
// SessionTweaks turns a proxy's head toward this while they are OFF THE BOARD (sit.cpp's proxy head
// block, "HeadFollowsCamera"). An EMOTE is off the board -- and a transported pose ALREADY carries the
// sender's real head, the emote's own HeadTurn included, stamped straight onto the skeleton. Answering
// here while that is true gets the same turn applied TWICE: measured 2026-09-20 as a rock-steady extra
// 50.3 degrees about the pitch axis on a watched head, i.e. "it's looking in the direction they are
// looking but it's allowing over rotation", emotes and the radio carry only. Sitting was always fine
// because a seated head turn comes from this look alone, with nothing in the pose to double it.
// 0 = "do not turn this head", which is exactly right: the pose owns it.
int ProxyHeadLook(void* actor, float* yawDeg, float* pitchDeg) {
    if (!actor) return 0;
    for (auto& s : g_slots) {
        if (!s.used || s.proxy.actor() != actor) continue;
        if (game::pose::PoseDrivingActorHead(actor)) return 0;
        return s.proxy.HeadLook(yawDeg, pitchDeg);   // 1 off the board, 2 riding
    }
    return 0;
}
void SetOwnPoseHold(bool on) {
    if (on == g_ownPoseHold) return;
    g_ownPoseHold = on;
    game::pose::SetLocalHold(on);
    if (!on) g_holdOffLeft = 3;                      // the release, said three times against loss
    if (g_logf) g_logf(on ? "[pose] hold ON: the skeleton travels on change + 1 Hz, receivers keep the last one"
                          : "[pose] hold off: releasing");
}
static void poseHoldSend(bool hold, int nPeers) {
    uint8_t pkt[16];
    const int n = repl::PackPoseHold(hold, 600, pkt, sizeof(pkt));
    if (n <= 0) return;
    PeerStats ps;
    for (int i = 0; i < nPeers; i++)
        if (GetStats(i, &ps) && ps.state != 5) Send(i, pkt, n, Current() == BK_SHM);   // shm: not latest-wins
}

void SetOwnBodyFeel(const int16_t* v, int n, int ver) {
    if (!v || n <= 0 || ver <= 0) return;
    if (n > 32) n = 32;
    repl::BodyFeelSet b;
    b.ver = (uint8_t)ver; b.n = (uint8_t)n;
    memcpy(b.v, v, sizeof(int16_t) * (size_t)n);
    if (g_ownBodyFeel.ver == b.ver && g_ownBodyFeel.n == b.n &&
        memcmp(g_ownBodyFeel.v, b.v, sizeof(int16_t) * (size_t)n) == 0) return;
    g_ownBodyFeel = b;
    g_ownBodyFeelDirty = true;
}
int ProxyActors(void** out, int cap) {
    int n = 0;
    if (!out || cap <= 0) return 0;
    for (auto& s : g_slots) {
        if (!s.used || !s.proxy.actor()) continue;
        if (n >= cap) break;
        out[n++] = s.proxy.actor();
    }
    return n;
}
int ProxyPeerIndex(void* actor) {
    if (!actor) return -1;
    for (auto& s : g_slots) if (s.used && s.proxy.actor() == actor) return s.peerIdx;
    return -1;
}
int ProxyPeerName(void* actor, char* out, int cap) {
    if (!actor || !out || cap <= 0) return 0;
    out[0] = 0;
    for (auto& s : g_slots) {
        if (!s.used || s.proxy.actor() != actor) continue;
        if (s.away) return 0;    // hidden in a world they are not in: not something to look at (PeerAt says the same)
        const char* n = (s.haveCosmetics && s.cosmetics.skaterName[0]) ? s.cosmetics.skaterName : "";
        strncpy_s(out, (size_t)cap, n, _TRUNCATE);
        return 1;
    }
    return 0;
}
int ProxyBodyFeel(void* actor, int16_t* out, int cap, int* verOut) {
    if (!actor || !out || cap <= 0) return 0;
    for (auto& s : g_slots) {
        if (!s.used || s.proxy.actor() != actor) continue;
        if (!s.bodyFeel.ver) return 0;
        int n = s.bodyFeel.n; if (n > cap) n = cap;
        memcpy(out, s.bodyFeel.v, sizeof(int16_t) * (size_t)n);
        if (verOut) *verOut = s.bodyFeel.ver;
        return n;
    }
    return 0;
}

// A world change starts a settle window during which NOTHING is spawned. Loading a level does not
// hand the player their pawn instantly: the game destroys the old one, builds the new level, spawns a
// character and possesses it. Spawning a proxy inside that window put an actor of the LOCAL PLAYER'S
// OWN SKATER CLASS into a world that had not yet chosen a pawn -- and the controller possessed OURS.
// The player then owns a remote peer's skater, standing wherever the proxy was placed, and the level
// they asked for appears not to have loaded at all.
//
// The window is measured from the world change and re-armed by any change of own pawn, so it ends
// only once the game's own pawn has been stable for the whole period. Spawning late costs a peer a
// second of invisibility; spawning early costs the player their character.
static uint64_t g_settleUntilMs = 0;
static void*    g_lastOwnPawn   = nullptr;
static char     g_ownMap[40]    = {0};   // the level WE are in, for the peer-is-elsewhere gate

// Levels where a proxy must never be spawned, matched as a case-insensitive prefix on the world name.
//
// "HUB_" is the apartment. Two players there are not in a shared place -- each is in their own copy
// of it -- so a peer has nothing to show there in the first place, and the transported coordinates
// belong to a different world entirely (one observed spawn landed at 39146,-5319,7097).
//
// It is also actively harmful: spawning a skater in the hub gets it POSSESSED by the local player
// controller within ~20 ms, whenever it happens. That is not a load-timing race and no delay avoids
// it -- the spawn itself is the damage, and the player loses their character to a remote peer's body.
// Not spawning is the only thing that helps.
static const char* kNoProxyWorlds[] = { "HUB_" };

static bool worldTakesProxies(const char* world) {
    if (!world || !world[0]) return true;            // unknown: behave as before rather than block
    for (const char* p : kNoProxyWorlds) {
        const size_t n = strlen(p);
        if (_strnicmp(world, p, n) == 0) return false;
    }
    return true;
}
static const uint64_t kWorldSettleMs = 2000;

void ForgetProxies() {
    for (auto& s : g_slots) if (s.used) {
        s.proxy.Forget(); game::voice::ProxyGone(s.vrx.voice); s.replayHidden = false; s.away = false;
        // "Done for THIS actor/mesh/board" markers, keyed by address. UE recycles addresses, so the
        // respawned proxy's parts routinely land where the dead ones were and every one of these
        // then said "already done": no dress, no skeleton fingerprint for the pose lane, no board
        // wear. Field: after a map change some peers wore the local defaults and every pose-lane peer
        // (sitting, bailing, in replay) stood on a bone map built for a skeleton that no longer
        // existed; leaving the session healed it because a new slot starts from nothing.
        s.wornForActor = nullptr; s.wearAppliedFor = nullptr; s.skelFedFor = nullptr; s.replayConcealedActor = nullptr;
    }
    game::pose::ForgetAll();             // every tracked mesh died with the world
    game::spectate::ForgetStash();       // every parked component too
    g_settleUntilMs = 0;                 // re-armed by Frame, which owns the clock
    g_lastOwnPawn   = nullptr;
    g_ownMap[0]     = 0;
    // Every dropped object died with the world -- OURS and the ones we spawned for peers -- so the
    // pointers are dropped WITHOUT being touched, and our ids stop meaning anything. Peers' props
    // come back on their next resync beat; the new set they send is for whatever level THEY are in,
    // and the away gate is what keeps it out of ours if that is not this one.
    for (auto& s : g_slots) {
        for (auto& d : s.drop) d = Slot::DropObj();
        s.dropGenSeen = false;
        // ...AND THE LANE'S OWN COPY OF THEIR SET. Emptying the table here without forgetting it in
        // dropsync leaves the two disagreeing: the heartbeat is answered from dropsync's `in.set`,
        // which still holds everything we had before the level died, so we tell the peer "I already
        // have that set" and they never send it -- while our table, the one that actually spawns
        // anything, is empty. Field (1.2.7): a joiner changed level into the host's map and their 320
        // objects NEVER appeared, for as long as they stayed; leaving and rejoining fixed it, because
        // releasing a slot is the one path that already did forget. Before 1.2.3 the blind six-second
        // re-send hid this -- the set came back whether we asked or not.
        // THE RULE: every place that empties a slot's drop table must forget that peer here too.
        dropsync::ForgetPeer(s.peerIdx);
    }
    game::dropper::Forget();
    g_worldN = 0; g_worldOn = false; g_worldSeeded = false;   // the actors died with the level
    g_dropAdopted = false;               // the hidden list went with the world; nothing to restore
    dropNewGeneration("world changed");
    if (g_logf) g_logf("[session] world changed -- all proxy pointers dropped, spawning held until the world settles");
}

// ==== DROPPED OBJECTS =================================================================================
// Our own stable identity, hashed. FNV-1a rather than the string itself so the key is a fixed 8 bytes
// on the wire and one comparison to rank; distinct ids collide with vanishing probability, and a
// collision would cost a session two visible sets rather than anything unsafe. 0 = we do not know who
// we are yet, which is treated as "not in the running" at both ends.
// The PREFERENCE id, not the transport's: it is 128 random bits generated once per install and kept
// in the preferences file, so it is the same key on every backend AND across restarts, where MyId()
// is a lobby-session artefact ("shm:1" is whichever process claimed a mailbox slot first). Which
// player's park is the shared one should not depend on who launched first.
static uint64_t dropOwnAuthKey() {
    const char* id = MpPrefs_PeerId();
    if (!id || !id[0]) id = MyId();                    // before prefs init (headless tests)
    if (!id || !id[0]) return 0;
    uint64_t h = 1469598103934665603ull;
    for (const char* p = id; *p; p++) { h ^= (uint8_t)(unsigned char)*p; h *= 1099511628211ull; }
    return h ? h : 1;                                  // never collide with the "unknown" sentinel
}

// `only` (optional) restricts the send to the peers flagged in it -- what a kSet does now that the
// heartbeat no longer carries one: the set goes to whoever asked, not to everybody every 6 seconds.
static void dropSendToAll(int kind, int nPeers, uint8_t gen,
                          const dropsync::Rec* recs, int n, const uint16_t* ids,
                          const bool* only = nullptr) {
    PeerStats ps;
    for (int i = 0; i < nPeers; i++) {
        if (only && !(i < kMaxPeers && only[i])) continue;
        if (!GetStats(i, &ps) || ps.state == 5) continue;
        if (kind == 0) {
            // A set is ALL OR NOTHING (a half-received one applies as "everything else was
            // deleted"), so SendSet refuses rather than truncating -- and a refusal must not be
            // silent, or a big park simply never appears for anyone with no line to explain it.
            // 0 parts with records to send is a real refusal now (a record that cannot fit at all);
            // a set too big for one tick is NOT -- it returns what it sent and stays in progress.
            if (dropsync::SendSet(i, gen, dropOwnAuthKey(), recs, n, SendBudget()) == 0 && n > 0) {
                static bool said = false;
                if (!said) { said = true; if (g_logf) { char m[200]; snprintf(m, sizeof(m),
                    "[drop] %d objects need more packets than this wire takes at once (budget %d)"
                    " -- peers will not see them", n, SendBudget()); g_logf(m); } }
            }
        }
        else if (kind == 1) { for (int k = 0; k < n; k++) dropsync::SendPlace(i, gen, recs[k]); }
        else if (kind == 2) dropsync::SendMove(i, gen, recs, n);
        else                dropsync::SendRemove(i, gen, ids, n);
    }
}

// Enumerate our own visible set, diff it against the baseline, and publish what changed. This is the
// whole sender: place, duplicate, drag, stick-to-ground, revert and call-back are all just an added,
// removed or moved entry, so none of them needs its own hook.
// THREE REASONS, KEPT APART. `beatDue` is the slow heartbeat (a 12-byte ping); `answerWants` means a
// peer asked for the set on the last beat; `changed` means our own set actually moved, and it is the
// ONLY thing that sends a full set to everybody.
// They used to arrive as one `forceResync` flag, and that closed a loop: the ping is what provokes an
// ask, so answering an ask also pinged, which provoked another ask, on the next tick. With the dropper
// open the enum period is 33 ms, so a peer whose copy could not match -- for any reason at all -- was
// answered thirty times a second instead of once every six, and every full set runs a mark-and-sweep
// on the receiver. That is the object flashing. Separated, a gate that can never agree costs exactly
// one set per peer per beat, which is what the blind re-send did before any of this existed.
static void dropPublishOwn(uint64_t nowUs, int nPeers, bool beatDue, bool answerWants,
                           bool includeBaseline, bool changed) {
    using namespace game;
    // STATIC, not stack: 1024 objects across five buffers is ~400 KB, which is not something to put
    // on the game thread's frame several times a second -- it was ~100 KB at the old cap of 256 and
    // was already static then. Safe because everything here runs on that one thread, like the rest
    // of the session.
    static dropper::ObjRec recs[dropper::kMaxObjects];
    static void*           actors[dropper::kMaxObjects];
    const int n0 = dropper::EnumerateOwn(recs, actors, dropper::kMaxObjects);
    // NO ANSWER IS NOT AN EMPTY SET. EnumerateOwn returns a negative when the dropper manager or its
    // array could not be read at all; treating that as "the player has nothing" would diff every
    // object we own against nothing and broadcast the lot as removed -- every peer destroying a park
    // because one frame could not read a pointer. Say nothing and ask again next tick.
    if (n0 < 0) return;
    int n = n0;
    // The publish filter (see dropFrame): pre-session objects travel only for the canonical set.
    // Filtered here, before the diff, so an excluded object never enters the baseline table at all --
    // to the wire it simply does not exist, and when canonical status flips the resync that the flip
    // forces is what introduces (or withdraws) them wholesale.
    if (!includeBaseline) {
        int w = 0;
        for (int i = 0; i < n; i++) {
            if (dropper::IsPreSession(actors[i])) continue;
            if (w != i) { recs[w] = recs[i]; actors[w] = actors[i]; }
            w++;
        }
        n = w;
    }

    static dropsync::Rec place[dropper::kMaxObjects]; int nPlace = 0;
    static dropsync::Rec move [dropper::kMaxObjects]; int nMove  = 0;
    static uint16_t      gone [dropper::kMaxObjects]; int nGone  = 0;

    for (int i = 0; i < g_ownDropN; i++) g_ownDrop[i].seen = false;
    for (int i = 0; i < n; i++) {
        OwnDrop* e = nullptr;
        for (int k = 0; k < g_ownDropN; k++) if (g_ownDrop[k].actor == actors[i]) { e = &g_ownDrop[k]; break; }
        if (!e) {
            if (g_ownDropN >= dropper::kMaxObjects) continue;
            e = &g_ownDrop[g_ownDropN++];
            *e = OwnDrop();
            e->actor = actors[i];
            e->id = g_dropNextId++;
            strncpy_s(e->cls, sizeof(e->cls), recs[i].id, _TRUNCATE);
            memcpy(e->loc, recs[i].loc, sizeof(e->loc));
            memcpy(e->quat, recs[i].quat, sizeof(e->quat));
            e->seen = true;
            dropsync::Rec& r = place[nPlace++];
            strncpy_s(r.id, sizeof(r.id), e->cls, _TRUNCATE);
            r.localId = e->id;
            memcpy(r.loc, e->loc, sizeof(r.loc)); memcpy(r.quat, e->quat, sizeof(r.quat));
            continue;
        }
        e->seen = true;
        const float dx = recs[i].loc[0]-e->loc[0], dy = recs[i].loc[1]-e->loc[1], dz = recs[i].loc[2]-e->loc[2];
        float qd = 0; for (int k = 0; k < 4; k++) { const float d = recs[i].quat[k]-e->quat[k]; qd += d*d; }
        const float eps = dropper::g_tun.moveEpsCm;
        if (dx*dx + dy*dy + dz*dz > eps*eps || qd > dropper::g_tun.moveEpsQuat * dropper::g_tun.moveEpsQuat) {
            memcpy(e->loc, recs[i].loc, sizeof(e->loc));
            memcpy(e->quat, recs[i].quat, sizeof(e->quat));
            dropsync::Rec& r = move[nMove++];
            r.id[0] = 0; r.localId = e->id;
            memcpy(r.loc, e->loc, sizeof(r.loc)); memcpy(r.quat, e->quat, sizeof(r.quat));
        }
    }
    // Compact out what is gone. In place and order-preserving, so the baseline never grows holes.
    int w = 0;
    for (int k = 0; k < g_ownDropN; k++) {
        if (g_ownDrop[k].seen) { if (w != k) g_ownDrop[w] = g_ownDrop[k]; w++; }
        else if (nGone < dropper::kMaxObjects) gone[nGone++] = g_ownDrop[k].id;
    }
    g_ownDropN = w;

    if (nPeers <= 0) return;
    if (beatDue || answerWants) {
        // The set supersedes every delta this pass would have sent -- it IS the current state.
        static dropsync::Rec full[dropper::kMaxObjects];
        for (int k = 0; k < g_ownDropN; k++) {
            strncpy_s(full[k].id, sizeof(full[k].id), g_ownDrop[k].cls, _TRUNCATE);
            full[k].localId = g_ownDrop[k].id;
            memcpy(full[k].loc, g_ownDrop[k].loc, sizeof(full[k].loc));
            memcpy(full[k].quat, g_ownDrop[k].quat, sizeof(full[k].quat));
        }
        // Say WHAT is being published, not just how much. The class name is the id the receiver looks
        // up, so seeing the actual strings is what distinguishes "we published nothing" from "we
        // published something the other end could not resolve". Only on a change, so the 6 s
        // heartbeat does not become a log flood.
        static int lastSaidN = -1; static uint8_t lastSaidGen = 0xff;
        if (g_logf && (g_ownDropN != lastSaidN || g_dropGen != lastSaidGen)) {
            lastSaidN = g_ownDropN; lastSaidGen = g_dropGen;
            char names[220] = {0};
            for (int k = 0; k < g_ownDropN && k < 6; k++) {
                if (names[0]) strncat_s(names, ", ", _TRUNCATE);
                strncat_s(names, g_ownDrop[k].cls, _TRUNCATE);
            }
            char m[320];
            snprintf(m, sizeof(m), "[drop] publishing set gen=%u: %d object(s) to %d peer(s)%s%s",
                     (unsigned)g_dropGen, g_ownDropN, nPeers, g_ownDropN ? " -- " : "", names);
            g_logf(m);
        }
        // A REAL CHANGE goes to everybody at once, and it is the only thing that does -- so an edit
        // is no slower to arrive than it ever was.
        if (changed) {
            dropSendToAll(0, nPeers, g_dropGen, full, g_ownDropN, nullptr);
            for (int i = 0; i < kMaxPeers; i++) g_dropWant[i] = false;      // they just got it
            g_dropWantAny = false;
            return;
        }
        // THE BEAT SENDS THE HASH, NOT THE SET: every peer is told what our set IS (gen, hash, count)
        // in 12 bytes, and the ones whose copy disagrees ask, which fills g_dropWant for the next
        // beat. The count is what will actually reach them -- a record the wire refuses is not in the
        // set they assemble, and counting it here made the comparison unsatisfiable forever.
        if (beatDue) {
            const uint32_t h = dropsync::SetHash(full, g_ownDropN);
            const uint16_t c = (uint16_t)dropsync::SendableCount(full, g_ownDropN);
            PeerStats ps;
            for (int i = 0; i < nPeers; i++) {
                if (!GetStats(i, &ps) || ps.state == 5) continue;
                dropsync::SendSetPing(i, g_dropGen, h, c);
            }
        }
        // ...and anyone who asked on the PREVIOUS beat is answered ONCE, them only, WITHOUT pinging
        // again. The missing "without" is what made this a loop.
        if (answerWants && g_dropWantAny) {
            dropSendToAll(0, nPeers, g_dropGen, full, g_ownDropN, nullptr, g_dropWant);
            for (int i = 0; i < kMaxPeers; i++) g_dropWant[i] = false;
            g_dropWantAny = false;
        }
        return;
    }
    if (nPlace) dropSendToAll(1, nPeers, g_dropGen, place, nPlace, nullptr);
    if (nMove)  dropSendToAll(2, nPeers, g_dropGen, move,  nMove,  nullptr);
    if (nGone)  dropSendToAll(3, nPeers, g_dropGen, nullptr, nGone, gone);
}

// Apply a complete layout from the host: every named prop's target becomes the host's pose, and any
// prop OUR OWN save moved that the layout has no opinion about steps back onto its map default -- the
// joiner's arrangement giving way to the host's, which is what "join someone's game and skate their
// spot" means for the furniture.
static void worldApplyHostSet(const dropsync::WorldRec* recs, int n) {
    using namespace game;
    for (int i = 0; i < g_worldN; i++) g_world[i].inSet = false;
    for (int i = 0; i < n; i++) {
        WorldEntry* w = worldAdd(recs[i].name);
        if (!w) continue;
        w->inSet = true;
        if (w->mine) continue;                       // never yank a prop out of the local player's hands
        memcpy(w->tgtLoc,  recs[i].loc,  sizeof(w->tgtLoc));
        memcpy(w->tgtQuat, recs[i].quat, sizeof(w->tgtQuat));
        w->driving = true;
    }
    // Our own moved props the host does not mention. The map default is known for exactly these: the
    // Load seam captured it when our save moved them, and first-sight capture covers ones we dragged
    // around during play.
    static char names[dropsync::kMaxWorldRecords][64];
    const int nOwn = dropper::MovedWorldNames(names, dropsync::kMaxWorldRecords);
    for (int i = 0; i < nOwn; i++) {
        WorldEntry* w = worldFind(names[i]);
        if (w && w->inSet) continue;
        void* actor = dropper::WorldTouch(names[i]);
        if (!actor) continue;
        float dl[3], dq[4];
        if (!dropper::MapDefaultOf(actor, dl, dq)) continue;   // unknowable: leave it where it stands
        w = worldAdd(names[i]);
        if (!w || w->mine) continue;
        memcpy(w->tgtLoc, dl, sizeof(w->tgtLoc));
        memcpy(w->tgtQuat, dq, sizeof(w->tgtQuat));
        w->driving = true; w->inSet = true;
    }
    if (g_logf) {
        static int lastN = -1;
        if (n != lastN) {
            lastN = n;
            char m[180];
            snprintf(m, sizeof(m), "[drop/world] the host's layout: %d prop(s)%s", n,
                     nOwn ? " (own extras step back to their map defaults)" : "");
            g_logf(m);
        }
    }
}

// ---- THE LEVEL'S OWN PROPS, once per frame ---------------------------------------------------------
// The host's arrangement is the session layout; every client moves its OWN real actors to it, and
// exactly one client speaks for a prop afterwards -- whoever is holding it. A resting prop is
// published by nobody except the host's slow resync FROM ITS TABLE, which is what carries the layout
// to late joiners without ever echoing a chased pose.
static void worldFrame(void* ownPawn, uint64_t nowUs, uint64_t nowMs, int nPeers, bool sessionLive,
                       bool forceResync, float dt, bool iAmCanonical, int canonicalPeer,
                       bool authoritySettled) {
    using namespace game;
    // World sharing is PART OF "Share one set" -- the whole point is one arrangement, the host's.
    if (g_dropPolicy != 2) sessionLive = false;
    if (!sessionLive) { if (g_worldOn) worldTearDown(); return; }
    if (!ownPawn || nowMs < g_settleUntilMs) return;

    // THE SOURCE CHANGED. A migration (or the first resolution) means the layout everyone shows is a
    // different player's arrangement now: put our own world back first, then reseed or reapply from
    // the new source. The held-canonical rule upstream keeps this from firing during the gap itself.
    {
        static bool haveLast = false; static bool lastIAm = false; static int lastPeer = -2;
        if (!haveLast || iAmCanonical != lastIAm || (!iAmCanonical && canonicalPeer != lastPeer)) {
            if (haveLast && g_worldOn) {
                worldTearDown();
                if (g_logf) g_logf("[drop/world] the layout's owner changed -- reverting, then taking the new one");
            }
            haveLast = true; lastIAm = iAmCanonical; lastPeer = canonicalPeer;
        }
    }
    if (!authoritySettled) return;                    // a guess is not a layout owner
    g_worldOn = true;

    if (iAmCanonical) {
        // HOSTING: my arrangement IS the layout. Seeded once, from where my props stand right now --
        // which at rest is exactly where my save put them, so this is data my save told me, not a
        // chased pose read back mid-flight.
        if (!g_worldSeeded) {
            g_worldSeeded = true;
            static char names[dropsync::kMaxWorldRecords][64];
            const int n = dropper::MovedWorldNames(names, dropsync::kMaxWorldRecords);
            for (int i = 0; i < n; i++) {
                void* actor = dropper::WorldTouch(names[i]);
                if (!actor) continue;
                float loc[3], quat[4];
                if (!dropper::ActorPose(actor, loc, quat)) continue;
                WorldEntry* w = worldAdd(names[i]);
                if (!w) continue;
                memcpy(w->tgtLoc, loc, sizeof(w->tgtLoc));
                memcpy(w->tgtQuat, quat, sizeof(w->tgtQuat));
                memcpy(w->curLoc, loc, sizeof(w->curLoc));
                memcpy(w->curQuat, quat, sizeof(w->curQuat));
                memcpy(w->lastSentLoc, loc, sizeof(w->lastSentLoc));
                memcpy(w->lastSentQuat, quat, sizeof(w->lastSentQuat));
                w->seeded = true;
            }
            // The table size rides along because "hosting: 0" has two very different meanings --
            // an arrangement that IS the map default, and a map-default table that never got
            // filled. One line tells them apart without another field round.
            if (g_logf) { char m[180]; snprintf(m, sizeof(m),
                "[drop/world] hosting the world layout: %d moved prop(s) (map-default table knows"
                " %d, map '%s')", g_worldN, dropper::MapDefaultCount(),
                g_ownMap[0] ? g_ownMap : "?"); g_logf(m); }
        }
        // ...and republished from the TABLE on the resync beat, so late joiners get the layout as it
        // stands -- including props peers moved and released, whose poses were folded in on receive.
        if (forceResync && nPeers > 0) {
            static dropsync::WorldRec recs[dropsync::kMaxWorldRecords];
            for (int i = 0; i < g_worldN; i++) {
                strncpy_s(recs[i].name, sizeof(recs[i].name), g_world[i].name, _TRUNCATE);
                memcpy(recs[i].loc,  g_world[i].tgtLoc,  sizeof(recs[i].loc));
                memcpy(recs[i].quat, g_world[i].tgtQuat, sizeof(recs[i].quat));
            }
            PeerStats ps;
            for (int p = 0; p < nPeers; p++)
                if (GetStats(p, &ps) && ps.state != 5)
                    dropsync::SendWorldSet(p, g_dropGen, g_ownMap, recs, g_worldN, SendBudget());
        }
    } else {
        // JOINED: the canonical peer's COMPLETE layout, whenever a fresh one has assembled -- or on
        // the frame the canonical peer finally resolved, the one already sitting in dropsync storage.
        Slot* cs = nullptr;
        for (auto& s : g_slots) if (s.used && s.peerIdx == canonicalPeer) { cs = &s; break; }
        static int appliedFromPeer = -2;
        const bool sourceIsNew = (appliedFromPeer != canonicalPeer);
        if (cs && (cs->worldSetFresh || sourceIsNew)) {
            int n = 0;
            const char* forMap = nullptr;
            const dropsync::WorldRec* recs = dropsync::WorldSetRecords(canonicalPeer, &n, &forMap);
            if (recs) {                              // null = nothing assembled yet: stay patient
                cs->worldSetFresh = false;
                // A LAYOUT IS FOR ONE MAP. The host mid-travel (or standing in another level
                // entirely) legitimately publishes a layout that has nothing to do with our world --
                // and an EMPTY one is not harmless there: it reads as "revert your furniture to its
                // defaults". Refused on any mismatch; the 6-second beat re-delivers once the maps
                // agree. An empty map string on EITHER side counts as a mismatch: "unknown" is not
                // "the same place".
                if (!forMap || !forMap[0] || !g_ownMap[0] || _stricmp(forMap, g_ownMap) != 0) {
                    static int said = 0;
                    if (g_logf && said < 8) { said++; char m[200];
                        snprintf(m, sizeof(m), "[drop/world] holding the host's layout: it is for"
                                 " '%s', we are on '%s'", (forMap && forMap[0]) ? forMap : "?",
                                 g_ownMap[0] ? g_ownMap : "?");
                        g_logf(m); }
                } else {
                    appliedFromPeer = canonicalPeer;
                    worldApplyHostSet(recs, n);
                }
            }
        }
        if (sourceIsNew && !cs) appliedFromPeer = -2;
    }

    // EVERYONE, host included: claims, publishing our own holds, driving everything else.
    for (int i = 0; i < g_worldN; i++) {
        WorldEntry& w = g_world[i];
        void* actor = dropper::WorldTouch(w.name);   // resolves once, remembers the original once
        static int traced = 0;
        auto trace = [&](const char* what) {
            if (traced >= 40 || !g_logf || !debug::Get().dropWorld) return;
            traced++;
            char m[220];
            snprintf(m, sizeof(m), "[drop/world] '%s' %s (actor=%p mine=%d driving=%d holder=%d)",
                     w.name, what, actor, (int)w.mine, (int)w.driving, w.holder);
            g_logf(m);
        };
        if (!actor) { trace("NOT IN THIS MAP -- cannot be moved or driven"); continue; }
        if (!w.seeded) {
            float loc[3], quat[4];
            if (dropper::ActorPose(actor, loc, quat)) {
                memcpy(w.curLoc, loc, sizeof(w.curLoc));
                memcpy(w.curQuat, quat, sizeof(w.curQuat));
                memcpy(w.lastSentLoc, loc, sizeof(w.lastSentLoc));
                memcpy(w.lastSentQuat, quat, sizeof(w.lastSentQuat));
                w.seeded = true;
            }
        }

        // ARE WE HOLDING IT? Picking a prop up is a discrete, observable event, which is why the claim
        // is keyed on it rather than inferred from poses that disagree -- inference is what turned
        // two clients into a tug of war last time.
        const bool held = dropper::IsSelectedLocally(actor);
        if (held && !w.mine) { w.mine = true; w.holder = -1; trace("CLAIMED locally"); }
        if (w.mine) {
            float loc[3], quat[4];
            if (dropper::ActorPose(actor, loc, quat)) {
                const float dx = loc[0]-w.lastSentLoc[0], dy = loc[1]-w.lastSentLoc[1], dz = loc[2]-w.lastSentLoc[2];
                float qd = 0; for (int k = 0; k < 4; k++) { const float d = quat[k]-w.lastSentQuat[k]; qd += d*d; }
                const float eps = dropper::g_tun.moveEpsCm;
                const bool moved = dx*dx + dy*dy + dz*dz > eps*eps ||
                                   qd > dropper::g_tun.moveEpsQuat * dropper::g_tun.moveEpsQuat;
                // The RELEASE always goes, moved or not: it is the packet that says "it is yours
                // again", and it is the one that has to be reliable.
                if (moved || !held) {
                    memcpy(w.lastSentLoc, loc, sizeof(w.lastSentLoc));
                    memcpy(w.lastSentQuat, quat, sizeof(w.lastSentQuat));
                    memcpy(w.tgtLoc, loc, sizeof(w.tgtLoc));
                    memcpy(w.tgtQuat, quat, sizeof(w.tgtQuat));
                    memcpy(w.curLoc, loc, sizeof(w.curLoc));
                    memcpy(w.curQuat, quat, sizeof(w.curQuat));
                    int sentTo = 0;
                    PeerStats ps;
                    for (int p = 0; p < nPeers; p++)
                        if (GetStats(p, &ps) && ps.state != 5) {
                            dropsync::SendWorldMove(p, g_dropGen, w.name, loc, quat, held);
                            sentTo++;
                        }
                    if (!held || sentTo == 0) trace(sentTo ? "published RELEASE" : "moved but NOBODY to send to");
                }
            }
            if (!held) { w.mine = false; w.driving = false; }   // let go: ours to publish no longer
            continue;                                            // never drive a prop we are holding
        }
        // A holder who goes silent releases it, so a disconnect mid-drag cannot leave a prop locked
        // to somebody who is gone.
        if (w.holder >= 0 && sinceUs(nowUs, w.heldUs) > kWorldClaimStaleUs) { w.holder = -1; w.driving = false; }
        if (w.driving) {
            static void* lastDriven = nullptr;
            if (lastDriven != actor) { lastDriven = actor; trace("DRIVING toward the session pose"); }
            dropper::DriveRemote(actor, w.tgtLoc, w.tgtQuat, w.curLoc, w.curQuat, dt);
        }
    }
    g_st.dropWorld = g_worldN;
}

// See session.h. Deliberately free of every global so the gate can ask it directly.
DropTick DropTickFor(bool policyOn, bool symbolsAvailable, bool managerReadable) {
    if (!policyOn || !symbolsAvailable) return DropTick::PutBack;
    if (!managerReadable)               return DropTick::Hold;
    return DropTick::Run;
}

static void dropFrame(void* ownPawn, uint64_t nowUs, uint64_t nowMs, int nPeers, uint64_t dropUs) {
    using namespace game;
    static uint64_t lastFrameUs = 0, lastEnumUs = 0, lastResyncUs = 0;
    const float dt = lastFrameUs ? (float)((double)sinceUs(nowUs, lastFrameUs) / 1.0e6) : 0.f;
    lastFrameUs = nowUs;

    // The player's own setting is the source of truth, read every frame rather than copied at
    // startup, so a change from either menu takes effect on the next tick with no apply step.
    {
        const uint8_t pol = (uint8_t)MpPrefs_DropMode();
        if (pol != g_dropPolicy) {
            g_dropPolicy = pol;
            g_dropResend = true;                 // what we contribute just changed
            if (g_logf) { char m[120]; snprintf(m, sizeof(m), "[drop] policy -> %s",
                          pol == 0 ? "Off" : pol == 1 ? "Live only" : "Shared"); g_logf(m); }
        }
    }
    const bool wanted = (g_dropPolicy != 0);
    // A MANAGER WE CANNOT READ THIS FRAME IS NOT THE OFF SWITCH. All three of these used to share one
    // `if`, and the tear-down below wipes every peer's table AND destroys every actor they gave us --
    // so one frame in which the level's dropper singleton came back null threw a whole park away.
    // Field (1.2.7, a joiner on a big custom map): the host's 314 objects appeared and vanished on a
    // six-second cycle for seven and a half minutes -- the resync beat putting them back, the next
    // blink taking them away -- 16,050 spawns against 15,735 destroys, healing itself only once the
    // level finished settling. It was invisible in the log because ResetAll says nothing when there
    // is nothing of your OWN to undo, which is every joiner who has placed no props.
    // Same mistake as EnumerateOwn returning 0 for "could not read": absence is not emptiness. That
    // one was fixed on the publish side in 1.2.7 and this, the apply side, was missed.
    const DropTick tick = DropTickFor(wanted, dropper::Available(), dropper::Manager() != nullptr);
    if (tick == DropTick::PutBack) {
        // Turned off, or symbols we never resolved. Both are permanent, so leave the world exactly as
        // we found it. A no-op when there is nothing to undo.
        if (g_dropAdopted || dropper::RemoteCount() > 0) {
            // SAID OUT LOUD. The silence here is the only reason the field bug above took two rounds
            // of logs to find: a hundred actors went, and nothing in the log admitted to it.
            if (g_logf) { char m[170]; snprintf(m, sizeof(m),
                "[drop] putting the world back (%s) -- %d peer object(s) destroyed",
                !wanted ? "the setting is Off" : "the dropper symbols are unavailable",
                dropper::RemoteCount()); g_logf(m); }
            for (auto& s : g_slots) {
                for (auto& d : s.drop) d = Slot::DropObj();
                dropsync::ForgetPeer(s.peerIdx);    // the table and the lane's copy go together
            }
            dropper::ResetAll(g_logf);      // also puts the level's own props back
            g_dropAdopted = false;
        }
        if (wanted && !dropper::Available()) {
            static bool said = false;
            if (!said) { said = true; if (g_logf)
                g_logf("[drop] object-dropper symbols unavailable -- dropped objects will not sync"); }
        }
        if (g_worldOn) worldTearDown();
        g_st.dropOwn = 0; g_st.dropRemote = 0; g_st.dropWorld = 0;
        return;
    }
    // HOLD. Nothing below can run without the manager, but nothing above needs undoing either: the
    // actors are still standing and the tables still describe them, so we wait. A real level change
    // is caught by worldChanged further up, which clears properly and says so -- waiting loses
    // nothing. The stats are left alone too, so the line keeps reporting what is actually in the
    // world rather than blinking to zero with the read.
    static uint64_t blinkFromUs = 0;
    static uint32_t blinkFrames = 0;
    if (tick == DropTick::Hold) {
        if (!blinkFromUs) blinkFromUs = nowUs;
        blinkFrames++;
        return;
    }
    if (blinkFromUs) {
        // Only on the way out, so a spell costs one line however many frames it lasted.
        if (g_logf) { char m[190]; snprintf(m, sizeof(m),
            "[drop] the level's dropper was unreadable for %llu ms (%u frame(s)) -- everything held",
            (unsigned long long)(sinceUs(nowUs, blinkFromUs) / 1000ull), blinkFrames); g_logf(m); }
        blinkFromUs = 0; blinkFrames = 0;
    }

    // ---- WHO IS CANONICAL. Lowest authority key among us and every peer who is present and has told
    // us theirs. A peer we cannot rank (no set yet, or the feature off on their side) is simply not in
    // the running, so the worst case while a session settles is that both sets are briefly visible --
    // never that somebody's park vanishes because of a key we guessed at.
    // THE HOST OWNS THE SHARED WORLD, whenever the wire can say who that is. Ranking by key alone was
    // deterministic but arbitrary: the same player won every session regardless of who hosted, so
    // whoever happened to hold the lower key always kept their park and the other player always lost
    // theirs -- in both directions, which is exactly backwards from "join someone's game and skate
    // THEIR spot". The lowest key stays as the fallback for wires with no host concept (shared memory
    // is symmetric by construction, and EOS before the owner has resolved), where it is still the
    // right answer: deterministic, identical on both machines, and needing no agreement protocol.
    const uint64_t myKey = dropOwnAuthKey();
    const char* ownerId = LobbyOwnerId();
    const char* myWireId = MyId();
    const bool hostKnown = ownerId && ownerId[0] && myWireId && myWireId[0];
    bool anyPresent = false, iAmCanonical = true;
    int  rankedAgainst = 0, canonicalPeer = -1;
    uint64_t lowestKey = myKey;
    for (auto& s : g_slots) {
        // Present = still sending SOMETHING. Their object table rides its own lane, so a peer whose
        // skater stream has paused (tabbed out) still holds their place here.
        if (!s.used || s.away || sinceUs(nowUs, s.lastAnyUs) >= dropUs) continue;
        anyPresent = true;
        if (hostKnown) {
            const char* theirId = PeerIdStr(s.peerIdx);
            if (theirId && theirId[0] && _stricmp(theirId, ownerId) == 0) canonicalPeer = s.peerIdx;
            continue;
        }
        if (!s.haveDropAuth || !s.dropAuthKey || !myKey) continue;
        rankedAgainst++;
        if (s.dropAuthKey < lowestKey) { lowestKey = s.dropAuthKey; canonicalPeer = s.peerIdx; iAmCanonical = false; }
    }
    if (hostKnown) iAmCanonical = (_stricmp(ownerId, myWireId) == 0);
    // HOST MIGRATION. When the host walks out, EOS hands the lobby to somebody else -- but for a
    // moment in between nobody owns it, and falling back to the key rule for those few frames would
    // flip the canonical player twice: everyone's park would vanish and come back for no reason a
    // player could see. So once a host has been known in this session, the last decision is HELD
    // through the gap and only a newly resolved owner can change it.
    {
        static bool everHadHost = false, heldCanonical = true;
        if (hostKnown) { everHadHost = true; heldCanonical = iAmCanonical; }
        else if (everHadHost && anyPresent) iAmCanonical = heldCanonical;
        if (!anyPresent) everHadHost = false;            // session over: start clean next time
    }
    // Is the answer above WORTH ACTING ON YET? Straight after joining, no host has resolved and no
    // peer key has arrived, so the default "canonical = me" is a guess, not a decision. And on a
    // wire that HAS an owner concept, a peer key arriving first must not settle it either: EOS
    // resolves the owner within moments of a join, and letting the key rule bridge that window
    // handed the world layout to whichever player held the lower key -- both field logs show the
    // JOINER seeding the layout and the real host adopting it. The key rule is for wires that will
    // NEVER know (shared memory, UDP), not ones that do not know yet.
    const bool authoritySettled = hostKnown || (rankedAgainst > 0 && !LobbyOwnershipKnowable())
                                || !anyPresent;
    // THE DECISION, said out loud whenever it changes. Without this, "nobody adopted" and "everybody
    // thought they were canonical" look identical from a log -- and the second one is the failure
    // where two peers' keys never reached each other, which is a wire problem, not a policy one.
    {
        static int lastRanked = -1, lastCanon = -2; static bool lastMine = true;
        if (g_logf && (rankedAgainst != lastRanked || canonicalPeer != lastCanon || iAmCanonical != lastMine)) {
            lastRanked = rankedAgainst; lastCanon = canonicalPeer; lastMine = iAmCanonical;
            char m[240];
            if (hostKnown)
                snprintf(m, sizeof(m), "[drop] canonical set: %s -- the session HOST%s",
                         iAmCanonical ? "MINE" : "a peer's",
                         (!iAmCanonical && canonicalPeer < 0)
                             ? " (who is not on our peer list yet)" : "");
            else
                snprintf(m, sizeof(m), "[drop] canonical set: %s -- no host on this wire, so lowest key"
                         " wins (mine %016llX, ranked against %d)", iAmCanonical ? "MINE" : "a peer's",
                         (unsigned long long)myKey, rankedAgainst);
            g_logf(m);
        }
    }
    // ---- THE PRE-SESSION BASELINE. Taken at the moment the first peer appears -- before anything
    // this frame publishes -- and cleared when the session empties. It is the single list that
    // decides both what adoption hides and what the publish below is allowed to share.
    {
        static bool hadPresent = false;
        if (anyPresent && !hadPresent) dropper::SnapshotPreSession();
        if (!anyPresent && hadPresent) dropper::ClearPreSession();
        hadPresent = anyPresent;
    }

    // ---- ADOPTION. Only under the SHARED policy, only with somebody actually here, and only when
    // somebody else is canonical. Visual + collision, never a save.
    const bool wantAdopt = (g_dropPolicy == 2) && anyPresent && !iAmCanonical;
    if (wantAdopt != g_dropAdopted) {
        if (wantAdopt) dropper::HideOwnSet(g_logf);
        else           dropper::RestoreOwnSet(g_logf);
        g_dropAdopted = wantAdopt;
        g_dropResend = true;                     // what we contribute just changed
    }

    // ---- WHOSE SAVED PARK TRAVELS. The baseline goes on the wire only while WE are the canonical
    // set under Shared AND that answer is settled: before it settles, iAmCanonical is a default, not
    // a decision, and publishing on it is exactly the joiner's-park-flash the field reported.
    // Live-only never shares anybody's saved park. Post-session placements always travel. A flip in
    // either direction is a content change: full resync.
    const bool includeBaseline = (g_dropPolicy == 2) && iAmCanonical && authoritySettled;
    {
        static bool last = false; static bool haveLastIB = false;
        if (!haveLastIB || includeBaseline != last) { haveLastIB = true; last = includeBaseline; g_dropResend = true; }
    }

    // ---- KEEP THE ADOPTION HIDDEN. The replay editor's exit pass un-hides everything it has
    // registered -- the adopted-away park included, which then stayed visible to its owner for the
    // rest of the session (field-logged). Re-asserted on a slow beat for as long as adoption stands.
    if (g_dropAdopted) {
        static uint64_t lastReassertUs = 0;
        if (!lastReassertUs || sinceUs(nowUs, lastReassertUs) > 1000000ull) {
            lastReassertUs = nowUs;
            dropper::ReassertOwnSetHidden();
        }
    }

    // ---- PUBLISH. Every frame while the local player is actually in the dropper (that is when
    // objects move); a slow poll otherwise, because a set that nobody is editing cannot change.
    const bool active = dropper::LocalActive();
    const uint64_t enumPeriod = active ? 33000ull : 250000ull;
    // THE 6 s BEAT IS A HASH now, not the set (see dropPublishOwn). `g_dropResend` -- an actual change,
    // a new peer, an authority flip -- is still a real resync and still goes to everyone at once; only
    // the periodic one became a ping. A peer that asked on the last beat is answered on this one, so a
    // set nobody has is at most 6 s away exactly as before.
    const bool changed   = g_dropResend || !lastResyncUs;
    const bool beatDue   = changed || sinceUs(nowUs, lastResyncUs) > 6000000ull;
    // ...and a set too big for one tick keeps the pump running until its last part has gone. This is
    // a reason to keep PUBLISHING, never a reason to force a resync: re-entering the publish
    // re-enumerates and re-measures, and because SendSet restarts from part 0 whenever the set's hash
    // moves -- and the hash covers the poses -- a big set being dragged restarted every single frame
    // and could never finish. Continuing the send is all that is wanted here.
    bool sending = false;
    for (int i = 0; i < nPeers && !sending; i++) sending = dropsync::SetSendInProgress(i);
    if (!lastEnumUs || sinceUs(nowUs, lastEnumUs) >= enumPeriod || beatDue || g_dropWantAny || sending) {
        lastEnumUs = nowUs;
        dropPublishOwn(nowUs, nPeers, beatDue, g_dropWantAny, includeBaseline, changed);
        if (beatDue) { lastResyncUs = nowUs; g_dropResend = false; }
    }

    // ---- THE LEVEL'S OWN PROPS. Its own lane, and the host's to define. Still on the plain beat: its
    // layout is capped at 128 records and it is the same pattern, so it is the obvious next one to
    // hash-gate -- but one lane at a time, and this one was not what was costing the traffic.
    worldFrame(ownPawn, nowUs, nowMs, nPeers, anyPresent, beatDue, dt,
               iAmCanonical, canonicalPeer, authoritySettled);

    // ---- APPLY. Every game call for peers' objects happens here, on the engine-tick anchor the
    // proxy spawn already rides -- never inside the packet pump.
    int liveRemote = 0;
    for (auto& s : g_slots) {
        if (!s.used) continue;
        // A peer in ANOTHER level: their props describe a world that is not ours, exactly like their
        // body position does. Their table is kept (nothing is forgotten), the actors are not.
        // ...OR SOMEBODY THIS PLAYER HAS CHOSEN NOT TO SEE. The same path as a map away: their actors
        // leave our world (visual and collision) and their table is kept, so unhiding respawns the lot
        // on the next frame with no resync. Per viewer, applied here, never told to anyone.
        const bool elsewhere = s.away || ObjHide_Is(s.peerId);
        for (auto& d : s.drop) {
            if (!d.used) continue;
            if (d.dead || elsewhere) {
                // NOT WHILE THE LOCAL PLAYER IS IN REPLAY PLAYBACK. The recorder pools every dynamic
                // actor at playback start and, on exit, walks the pool calling SetActorTransform on
                // each; an actor destroyed in between is a null entry it does not check (field:
                // a peer changed maps while we scrubbed, their bench was destroyed and respawned
                // under the pool, and exiting the replay crashed in ClearObjectPools). The object
                // stays for the length of the replay and goes the frame after it ends.
                if (d.actor && game::LocalReplayMode() == 2) continue;
                if (d.actor) dropper::DestroyRemote(d.actor, g_logf);
                d.actor = nullptr;
                if (d.dead) d = Slot::DropObj();
                continue;
            }
            if (!d.actor) {
                if (d.spawnFailed || !ownPawn || nowMs < g_settleUntilMs) continue;
                {
                    dropper::ObjRec r;
                    strncpy_s(r.id, sizeof(r.id), d.cls, _TRUNCATE);
                    memcpy(r.loc, d.tgtLoc, sizeof(r.loc)); memcpy(r.quat, d.tgtQuat, sizeof(r.quat));
                    d.actor = dropper::SpawnRemote(ownPawn, r, g_logf);
                    if (!d.actor) {
                        // Not installed here, or the world-wide cap is full. Either way this record is
                        // settled: retrying every frame would be a spawn storm behind a one-line log.
                        d.spawnFailed = true;
                        if (dropper::RemoteCount() >= dropper::kMaxObjects && !g_dropSpawnCapSaid) {
                            g_dropSpawnCapSaid = 1;
                            if (g_logf) { char m[180]; snprintf(m, sizeof(m),
                                "[drop] %d peer objects is the cap -- later ones are not being spawned",
                                dropper::kMaxObjects); g_logf(m); }
                        }
                        continue;
                    }
                }
                memcpy(d.curLoc, d.tgtLoc, sizeof(d.curLoc));
                memcpy(d.curQuat, d.tgtQuat, sizeof(d.curQuat));
                d.seeded = true;
            }
            if (!d.seeded) {
                memcpy(d.curLoc, d.tgtLoc, sizeof(d.curLoc));
                memcpy(d.curQuat, d.tgtQuat, sizeof(d.curQuat));
                d.seeded = true;
            }
            dropper::DriveRemote(d.actor, d.tgtLoc, d.tgtQuat, d.curLoc, d.curQuat, dt);
            liveRemote++;
        }
    }
    g_st.dropOwn = g_ownDropN;
    g_st.dropRemote = liveRemote;
}

// THE BONE FLOOR IS GONE (2026-09-02). It lent the local player's garments to any peer whose merged
// skeleton came out smaller, to keep the replay editor from crashing, at the price of one visibly
// wrong item -- and it could not work at all across bodies. The crash it papered over is fixed at its
// cause: a proxy's replay bone cache is re-synced after every dress (RefreshProxyReplayBones, called
// from the tail of game::DressProxy), so cache and pose agree for any body, garment or count. Field-
// confirmed on a female peer with the floor already standing aside: "before 75 entries (index 0..86)
// OUTSIDE THE POSE -> after 58 (index 0..57)", two replay entries, three exits, no fault.

#ifdef OMP_VOICE
// ============================================================================ proximity voice
// The microphone (voice/voice_capture) encodes on its own thread; here its frames go out, UNRELIABLE,
// to every peer whose slot says they are in OUR level. On arrival a frame is decoded (Opus, with
// its own loss concealment for gaps of a few frames) into the peer's ring, and the engine-side
// sound on their proxy (game/voice_audio) is started on the first frame of a burst and stopped
// after 1.5 s without one. A muted peer's frames are dropped here, so nothing reaches the engine.
static float    g_voiceVolume  = 1.0f;
static uint64_t g_voiceNowUs   = 0;
static bool     g_voiceSaidOn  = false;

static Slot* slotByPeer(int peerIdx) {
    for (auto& s : g_slots) if (s.used && s.peerIdx == peerIdx) return &s;
    return nullptr;
}
static bool sameMapAsUs(const Slot& s) {
    return g_ownMap[0] && s.cosmetics.mapName[0] && _stricmp(s.cosmetics.mapName, g_ownMap) == 0;
}
static void voiceRefreshMute(Slot& s) {
    if (s.voiceMuteChecked) return;
    const char* id = omp::PeerIdStr(s.peerIdx);
    if (!id || !*id) return;                     // identity not known yet: check again next time
    s.voiceMuted = Mute_Is(id); s.voiceMuteChecked = true;
}

static uint32_t g_voiceTx = 0, g_voiceRx = 0;   // frames, for the 5 s line while anyone talks

// Frames into one voice: decode (the decoder's own concealment for a gap of a few frames), ring,
// and the engine-side sound started on the first frame of a burst. `who` is the peer index, or -1
// for our own loopback.
static void voiceFeed(VoiceRx& r, void* actor, int who, uint16_t seq, const uint8_t* const* frames,
                      const int* lens, int n, uint64_t nowUs) {
    if (!r.dec) {
        int err = 0;
        r.dec = opus_decoder_create(48000, 1, &err);
        if (err != OPUS_OK || !r.dec) {
            r.dec = nullptr;
            static bool said = false;
            if (!said && g_logf) { said = true; g_logf("[voice] Opus decoder failed -- nothing can be heard"); }
            return;
        }
    }
    if (!r.seen && g_logf) { r.seen = true; char m[120];
        if (who >= 0) snprintf(m, sizeof(m), "[voice] first voice frames from peer %d", who);
        else          snprintf(m, sizeof(m), "[voice] hear-yourself: first frames looped back");
        g_logf(m); }
    OpusDecoder* dec = (OpusDecoder*)r.dec;
    if (!r.voice.playing || r.voice.compActor != actor) {
        r.seqValid = false;
        if (!game::voice::Start(r.voice, actor, g_voiceVolume, g_logf)) {
            static uint64_t saidUs = 0;
            if ((!saidUs || olderThan(nowUs, saidUs, 5000000ull)) && g_logf) { saidUs = nowUs; char m[120];
                snprintf(m, sizeof(m), "[voice] frames from %s arriving but the engine sound could not start (retrying each frame)",
                         who >= 0 ? "a peer" : "the loopback");
                g_logf(m); }
            return;
        }
        if (g_logf) { char m[120];
            if (who >= 0) snprintf(m, sizeof(m), "[voice] peer %d talking (sound attached to their skater)", who);
            else          snprintf(m, sizeof(m), "[voice] hear-yourself: sound attached to your skater");
            g_logf(m); }
    }
    int16_t pcm[960 * 2];
    if (r.seqValid) {
        const int gap = (int)(uint16_t)(seq - r.seq) - 1;
        if (gap > 0 && gap <= 3) {
            for (int g = 0; g < gap; g++) {
                const int got = opus_decode(dec, nullptr, 0, pcm, 960, 0);
                if (got > 0) r.voice.ring.Write(pcm, got);
            }
        } else if (gap > 3 || gap < 0) { r.voice.ring.Clear(); r.voice.primed = false; }
    }
    for (int i = 0; i < n; i++) {
        const int got = opus_decode(dec, frames[i], lens[i], pcm, 960 * 2, 0);
        if (got > 0) r.voice.ring.Write(pcm, got);
    }
    r.seq = (uint16_t)(seq + n - 1); r.seqValid = true;
    r.lastUs = nowUs;
    if (who < 0) g_voiceRx += (uint32_t)n;           // the loopback has no arrival; count it here
}

static void voiceOnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs) {
    if (!g_cfg.enabled) return;
    uint16_t seq = 0; const uint8_t* frames[repl::kVoiceMaxFrames]; int lens[repl::kVoiceMaxFrames];
    const int n = repl::UnpackVoice(data, len, &seq, frames, lens, repl::kVoiceMaxFrames);
    if (n <= 0) return;
    Slot* s = slotFor(peerIdx, nowUs);
    if (!s) return;
    g_voiceRx += (uint32_t)n;                        // counted here: "received" must not depend on playback
    voiceRefreshMute(*s);
    if (s->voiceMuted) return;
    void* actor = s->proxy.actor();
    if (!actor || !sameMapAsUs(*s)) {
        static int said = 0;
        if (said < 3 && g_logf) { said++; char m[200];
            snprintf(m, sizeof(m), "[voice] frames from peer %d dropped: %s (their map '%s', ours '%s')", peerIdx,
                     !actor ? "no proxy yet" : "not in our level", s->cosmetics.mapName, g_ownMap);
            g_logf(m); }
        return;
    }
    voiceFeed(s->vrx, actor, peerIdx, seq, frames, lens, n, nowUs);
}

// "Hear yourself": our own frames, decoded and played from our own skater, the way others hear us.
// Session-only (not saved) -- a test, not a way to play.
static VoiceRx g_selfRx;
static void*   g_selfPawn = nullptr;
static bool    g_voiceLoopback = false;
void VoiceSetLoopback(bool on) {
    g_voiceLoopback = on;
    if (!on) game::voice::Stop(g_selfRx.voice);
    if (g_logf) g_logf(on ? "[voice] hear-yourself ON" : "[voice] hear-yourself off");
}
bool VoiceLoopback() { return g_voiceLoopback; }

static int voiceKeyVk(int idx) {
#ifdef _WIN32
    static const int vks[MPVOICE_KEY_COUNT] = { 'V', 'B', 'T', VK_LMENU, VK_LCONTROL, VK_XBUTTON1, VK_XBUTTON2 };
    return (idx >= 0 && idx < MPVOICE_KEY_COUNT) ? vks[idx] : 'V';
#else
    (void)idx; return 0;
#endif
}
static bool talkKeyDown() {
#ifdef _WIN32
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return false;     // the key is the game's only while it is focused
    return (GetAsyncKeyState(voiceKeyVk(MpPrefs_VoiceKey())) & 0x8000) != 0;
#else
    return false;
#endif
}

static void voiceSend(uint16_t seq, const uint8_t* const* fp, const int* fl, int n, int nPeers) {
    uint8_t pkt[900];
    const int len = repl::PackVoice(seq, fp, fl, n, pkt, sizeof(pkt));
    if (len <= 0) return;
    g_voiceTx += (uint32_t)n;
    PeerStats ps;
    int sent = 0;
    for (int i = 0; i < nPeers; i++) {
        if (!GetStats(i, &ps) || ps.state == 5) continue;
        Slot* s = slotByPeer(i);
        if (!s || !sameMapAsUs(*s)) continue;         // only the players in OUR level hear us
        // UNRELIABLE on a real network: a late voice frame is worthless and must not hold up the
        // ones behind it. RELIABLE on shared memory, where the unreliable path is latest-wins on a
        // single slot shared with the 60 Hz snapshot -- field: talking lost nearly every frame there.
        Send(i, pkt, len, Current() == BK_SHM);
        sent++;
    }
    if (sent && !g_voiceSaidOn && g_logf) { g_voiceSaidOn = true; g_logf("[voice] talking -- frames going out to the players in your level"); }
}

static void voiceFrame(void* ownPawn, uint64_t nowUs, int nPeers, int sendable) {
    g_voiceNowUs = nowUs;
    // the settings, pushed every frame (cheap). The microphone runs in a session with others, and
    // whenever "Hear yourself" is on (a test needs no one else).
    const int mode = MpPrefs_VoiceMode();
    const bool inSession = g_cfg.enabled && ownPawn && sendable > 0;
    const bool micWanted = inSession || (g_voiceLoopback && ownPawn);
    voice::Capture_SetMode(micWanted ? mode : voice::kOff);
    voice::Capture_SetSensitivity(MpPrefs_VoiceSensitivity());
    {   // the chosen microphone, handed over when it changes
        static char lastDev[200] = {0};
        const char* dev = MpPrefs_VoiceDevice();
        if (strcmp(dev, lastDev) != 0) { strncpy_s(lastDev, dev, _TRUNCATE); voice::Capture_SetDevice(dev); }
    }
    const bool keyDown = mode == MPVOICE_PTT && micWanted && talkKeyDown();
    voice::Capture_SetTalkKey(keyDown);
    {   // the first few edges, so a key that is never seen is visible in the log
        static bool wasDown = false; static int said = 0;
        if (keyDown && !wasDown && said < 3 && g_logf) { said++; g_logf("[voice] push-to-talk key down"); }
        wasDown = keyDown;
        static bool wasOpen = false; static int saidOpen = 0;
        const bool open = voice::Capture_Speaking();
        if (open && !wasOpen && saidOpen < 3 && g_logf) { saidOpen++;
            g_logf(mode == MPVOICE_PTT ? "[voice] microphone gate open (push to talk)" : "[voice] microphone gate open (open mic)"); }
        wasOpen = open;
    }
    game::voice::SetRange((float)MpPrefs_VoiceRangeM());
    const float vol = (float)MpPrefs_VoiceVolume() / 100.0f;
    if (vol != g_voiceVolume) {
        g_voiceVolume = vol;
        for (auto& s : g_slots) if (s.used && s.vrx.voice.comp) game::voice::SetVolume(s.vrx.voice, vol);
        if (g_selfRx.voice.comp) game::voice::SetVolume(g_selfRx.voice, vol);
    }
    if (ownPawn != g_selfPawn) { game::voice::ProxyGone(g_selfRx.voice); g_selfRx.seqValid = false; g_selfPawn = ownPawn; }
    // out: whatever the microphone encoded since last frame, up to two frames per packet -- to the
    // players in our level, and back to ourselves when the test switch is on
    if (micWanted && mode != MPVOICE_OFF) {
        uint8_t fb[2][repl::kVoiceFrameMax]; const uint8_t* fp[2]; int fl[2];
        uint16_t seq0 = 0; int n = 0;
        auto flush = [&]() {
            if (inSession) voiceSend(seq0, fp, fl, n, nPeers);
            if (g_voiceLoopback && ownPawn) voiceFeed(g_selfRx, ownPawn, -1, seq0, fp, fl, n, nowUs);
            n = 0;
        };
        for (int guard = 0; guard < 8; guard++) {
            uint16_t sq = 0;
            const int len = voice::Capture_Pop(fb[n], repl::kVoiceFrameMax, &sq);
            if (len <= 0) break;
            if (n == 0) seq0 = sq;
            fp[n] = fb[n]; fl[n] = len; n++;
            if (n == 2) flush();
        }
        if (n > 0) flush();
    }
    // in: a voice that stopped arriving goes quiet; the component stays for the next word
    for (auto& s : g_slots) {
        if (!s.used || !s.vrx.voice.playing) continue;
        if (!s.vrx.lastUs || olderThan(nowUs, s.vrx.lastUs, 1500000ull)) game::voice::Stop(s.vrx.voice);
    }
    if (g_selfRx.voice.playing && (!g_selfRx.lastUs || olderThan(nowUs, g_selfRx.lastUs, 1500000ull))) game::voice::Stop(g_selfRx.voice);
    // the 5 s line while anything moves: sent and received frame counts
    {
        static uint64_t lastUs = 0; static uint32_t lastTx = 0, lastRx = 0;
        if (nowUs - lastUs > 5000000ull) {
            float lv = 0, fl = 0, th = 0; int op = 0;
            const bool mic = voice::Capture_GateStats(&lv, &fl, &th, &op);
            const bool moved = g_voiceTx != lastTx || g_voiceRx != lastRx;
            if ((moved || (mic && mode == MPVOICE_OPEN)) && g_logf) { char m[200];
                if (mic) snprintf(m, sizeof(m), "[voice] 5s: mic level %.0f dB, noise floor %.0f dB, gate opens above %.0f dB, open %d%% | sent %u, received %u",
                                  lv, fl, th, op, g_voiceTx - lastTx, g_voiceRx - lastRx);
                else     snprintf(m, sizeof(m), "[voice] 5s: sent %u frames, received %u frames", g_voiceTx - lastTx, g_voiceRx - lastRx);
                g_logf(m); }
            lastUs = nowUs; lastTx = g_voiceTx; lastRx = g_voiceRx;
        }
    }
}

void VoiceSetMuted(int peerId, bool muted) {
    Slot* s = slotByPeer(peerId);
    const char* id = omp::PeerIdStr(peerId);
    if (s) {
        s->voiceMuted = muted; s->voiceMuteChecked = true;
        if (muted) game::voice::Stop(s->vrx.voice);
    }
    if (id && *id) {
        if (muted) Mute_Add(id, s && s->cosmetics.skaterName[0] ? s->cosmetics.skaterName : "?");
        else       Mute_Remove(id);
    }
}
bool VoiceIsMuted(int peerId) {
    Slot* s = slotByPeer(peerId);
    if (s) { voiceRefreshMute(*s); return s->voiceMuted; }
    const char* id = omp::PeerIdStr(peerId);
    return id && *id && Mute_Is(id);
}
bool VoiceTalking(int peerId) {
    Slot* s = slotByPeer(peerId);
    return s && s->vrx.voice.playing && s->vrx.lastUs && !olderThan(g_voiceNowUs, s->vrx.lastUs, 300000ull);
}
bool VoiceSelfTalking() { return voice::Capture_Speaking(); }

// ============================================================================ a player's radio stream
// SessionTweaks' radio prop can play, instead of the game's own songs, ONE APP from its owner's PC
// (voice/radio_capture: Windows' process loopback, Opus music 48 kbps mono). Here that stream goes out and
// comes in. It is sent ONLY to a player who ASKED for it -- their radio is built in their world, playing
// ours, and not muted -- so a player who is not listening costs nothing, and no build that cannot read the
// lane is ever sent one. The ask travels on the radio's own mod channel (SessionTweaks), and arrives here
// through RadioSetListener; it lapses unless renewed (8 s). Frames go three to a packet (60 ms), unreliable
// (reliable on shared memory, as voice). On arrival they are decoded into the player's ring, which a
// SessionTweaks audio component on THEIR RADIO plays: a 200 ms cushion (relays jitter), trimmed back to it
// past 600 ms (two sound cards never quite agree on 48 kHz, and a stream never pauses to catch up).
static uint32_t g_radioTx = 0, g_radioRx = 0;
static void radioSend(uint16_t seq, const uint8_t* const* fp, const int* fl, int n, uint64_t nowUs, int nPeers) {
    uint8_t pkt[900];
    const int len = repl::PackRadio(seq, fp, fl, n, pkt, sizeof(pkt));
    if (len <= 0) return;
    PeerStats ps;
    for (int i = 0; i < nPeers; i++) {
        if (!GetStats(i, &ps) || ps.state == 5) continue;
        Slot* s = slotByPeer(i);
        if (!s || !s->rrx.wantUntilUs || nowUs >= s->rrx.wantUntilUs || !sameMapAsUs(*s)) continue;
        Send(i, pkt, len, Current() == BK_SHM);
        g_radioTx += (uint32_t)n;
    }
}
// YOUR OWN STREAM, PLAYED BACK THROUGH YOUR OWN RADIO.
// It used to be deliberately silent -- "you hear the app itself" -- which was true only while the app
// was also coming out of your speakers. The cure for hearing your music twice is to send that app to an
// output you do not listen to, and then the streamer heard NOTHING: their own radio played nothing and
// there was no second machine in earshot. (It worked on the shared-memory loopback for exactly that
// reason: the other local client was a peer and played it back.) So the frames on their way out are
// ALSO decoded here, and the owner's radio plays them like any other -- positional, distance-faded,
// mutable, at the radio's own volume. Field 2026-09-19: "the stream music option wasn't working ...
// just hearing nothing ... it was working locally on shm perfectly".
static RadioRx g_ownRx;
static void radioOwnFrame(const uint8_t* f, int len) {
    if (!f || len <= 0) return;
    if (!g_ownRx.dec) {
        int err = 0;
        g_ownRx.dec = opus_decoder_create(48000, 1, &err);
        if (err != OPUS_OK || !g_ownRx.dec) { g_ownRx.dec = nullptr; return; }
    }
    g_ownRx.voice.primeSamples = 2400;      // 50 ms: no network between here and here
    g_ownRx.voice.trimAbove   = 14400;      // ...and never more than 300 ms behind what is going out
    int16_t pcm[960];
    const int got = opus_decode((OpusDecoder*)g_ownRx.dec, f, len, pcm, 960, 0);
    if (got > 0) g_ownRx.voice.ring.Write(pcm, got);
}
static void radioFrame(uint64_t nowUs, int nPeers) {
    // out: whatever the capture encoded since last frame, three frames to a packet. The queue is ALWAYS
    // drained -- nobody listening just means nothing is sent -- so what goes out is never stale.
    uint8_t fb[3][256]; const uint8_t* fp[3]; int fl[3];
    uint16_t seq0 = 0; int n = 0;
    auto flush = [&]() { if (n > 0) radioSend(seq0, fp, fl, n, nowUs, nPeers); n = 0; };
    for (int guard = 0; guard < 24; guard++) {
        uint16_t sq = 0;
        const int len = radiocap::Pop(fb[n], sizeof(fb[0]), &sq);
        if (len <= 0) break;
        if (n > 0 && sq != (uint16_t)(seq0 + n)) { uint8_t keep[256]; memcpy(keep, fb[n], (size_t)len); flush(); memcpy(fb[0], keep, (size_t)len); }
        if (n == 0) seq0 = sq;
        radioOwnFrame(fb[n], len);                   // ...and to our own radio, which is in the world too
        fp[n] = fb[n]; fl[n] = len; n++;
        if (n == 3) flush();
    }
    flush();
    static uint64_t lastSaidUs = 0; static uint32_t lastTx = 0, lastRx = 0;
    if ((g_radioTx != lastTx || g_radioRx != lastRx) && (!lastSaidUs || olderThan(nowUs, lastSaidUs, 10000000ull))) {
        lastSaidUs = nowUs;
        if (g_logf) { char m[160]; snprintf(m, sizeof(m), "[radio] stream frames in the last 10 s: sent %u, received %u", g_radioTx - lastTx, g_radioRx - lastRx); g_logf(m); }
        lastTx = g_radioTx; lastRx = g_radioRx;
    }
}
static void radioOnPacket(int peerIdx, const uint8_t* data, int len, uint64_t nowUs) {
    if (!g_cfg.enabled) return;
    uint16_t seq = 0; const uint8_t* frames[repl::kRadioMaxFrames]; int lens[repl::kRadioMaxFrames];
    const int n = repl::UnpackRadio(data, len, &seq, frames, lens, repl::kRadioMaxFrames);
    if (n <= 0) return;
    Slot* s = slotFor(peerIdx, nowUs);
    if (!s) return;
    RadioRx& r = s->rrx;
    if (!r.dec) {
        int err = 0;
        r.dec = opus_decoder_create(48000, 1, &err);
        if (err != OPUS_OK || !r.dec) { r.dec = nullptr; return; }
    }
    r.voice.primeSamples = 9600;                 // 200 ms before it plays
    r.voice.trimAbove = 28800;                   // ...and never more than 600 ms behind
    if (!r.seen && g_logf) { r.seen = true; char m[100]; snprintf(m, sizeof(m), "[radio] peer %d: their radio stream is arriving", peerIdx); g_logf(m); }
    OpusDecoder* dec = (OpusDecoder*)r.dec;
    int16_t pcm[960];
    if (r.seqValid) {
        const uint16_t d = (uint16_t)(seq - r.seq);
        if (d == 0 || d > 32768) return;         // a duplicate, or older than what we have: late is worthless here
        const int gap = (int)d - 1;
        if (gap > 0 && gap <= 5) for (int g = 0; g < gap; g++) { const int got = opus_decode(dec, nullptr, 0, pcm, 960, 0); if (got > 0) r.voice.ring.Write(pcm, got); }
    }
    for (int i = 0; i < n; i++) {
        const int got = opus_decode(dec, frames[i], lens[i], pcm, 960, 0);
        if (got > 0) r.voice.ring.Write(pcm, got);
    }
    r.seq = (uint16_t)(seq + n - 1); r.seqValid = true; r.lastUs = nowUs;
    g_radioRx += (uint32_t)n;
}
// ---- SessionTweaks' side of it (OmpRadio_* exports). Game thread.
int RadioSources(uint32_t* pids, char* names, int nameCap, int cap) {
    radiocap::RequestSources();
    radiocap::Source src[12];
    int n = radiocap::Sources(src, cap < 12 ? cap : 12);
    for (int i = 0; i < n; i++) {
        if (pids) pids[i] = src[i].pid;
        if (names && nameCap > 0) snprintf(names + (size_t)i * (size_t)nameCap, (size_t)nameCap, "%s", src[i].name);
    }
    return n;
}
static void radioOwnReset() {                    // a new stream must never start on the last one's tail
    if (g_ownRx.dec) { opus_decoder_destroy((OpusDecoder*)g_ownRx.dec); g_ownRx.dec = nullptr; }
    g_ownRx.voice.ring.Clear();
}
int  RadioStreamStart(uint32_t pid, const char* name) { if (!pid) return 0; radioOwnReset(); radiocap::Start(pid, name); return 1; }
void RadioStreamStop() { radiocap::Stop(); radioOwnReset(); }
void* RadioOwnWave(bool rewind) {
    void* w = game::voice::EnsureWave(g_ownRx.voice, g_logf);
    if (w && rewind) game::voice::Rewind(g_ownRx.voice);
    return w;
}
int  RadioStreamState(char* why, int cap) { return radiocap::State(why, cap); }
void RadioSetListener(int peerIdx, bool wanted) {
    Slot* s = slotByPeer(peerIdx);
    if (!s) return;
    const bool was = s->rrx.wantUntilUs != 0;
    s->rrx.wantUntilUs = wanted ? g_voiceNowUs + 8000000ull : 0;
    if (was != wanted && g_logf) { char m[100]; snprintf(m, sizeof(m), "[radio] peer %d %s our stream", peerIdx, wanted ? "is listening to" : "stopped listening to"); g_logf(m); }
}
void* RadioPeerWave(int peerIdx, bool rewind) {
    Slot* s = slotByPeer(peerIdx);
    if (!s) return nullptr;
    void* w = game::voice::EnsureWave(s->rrx.voice, g_logf);
    if (w && rewind) game::voice::Rewind(s->rrx.voice);
    return w;
}
int RadioPeerStreaming(int peerIdx) {
    Slot* s = slotByPeer(peerIdx);
    return s && s->rrx.lastUs && !olderThan(g_voiceNowUs, s->rrx.lastUs, 1000000ull) ? 1 : 0;
}
#else
static void voiceOnPacket(int, const uint8_t*, int, uint64_t) {}
static void voiceFrame(void*, uint64_t, int, int) {}
static void radioOnPacket(int, const uint8_t*, int, uint64_t) {}
static void radioFrame(uint64_t, int) {}
int   RadioSources(uint32_t*, char*, int, int) { return 0; }
int   RadioStreamStart(uint32_t, const char*) { return 0; }
void* RadioOwnWave(bool) { return nullptr; }
void  RadioStreamStop() {}
int   RadioStreamState(char* why, int cap) { if (why && cap) why[0] = 0; return 0; }
void  RadioSetListener(int, bool) {}
void* RadioPeerWave(int, bool) { return nullptr; }
int   RadioPeerStreaming(int) { return 0; }
void VoiceSetMuted(int, bool) {}
bool VoiceIsMuted(int) { return false; }
bool VoiceTalking(int) { return false; }
bool VoiceSelfTalking() { return false; }
void VoiceSetLoopback(bool) {}
bool VoiceLoopback() { return false; }
#endif

// -1 = nothing asked for. Written by the menu, drained by Frame.
static volatile long g_teleportTo = -1;
// The LOCAL skater is in the replay editor: no proxy may collide with them this frame.
static bool g_ownNoCollide = false;
void RequestTeleportTo(int peerId) { InterlockedExchange(&g_teleportTo, (long)peerId); }

bool PeerIsHere(int peerId) {
    for (auto& s : g_slots)
        if (s.used && s.peerIdx == peerId && s.proxy.actor() && s.proxy.Present()) return true;
    return false;
}

void Frame(void* ownPawn, uint64_t nowUs, uint64_t nowMs, GatherFn gatherOwn) {
    // ---- go to a peer, if the menu asked. Taken exactly once whether it works or not: a request
    // that could not be honoured must not sit there and fire when they next come into range.
    {
        const long want = InterlockedExchange(&g_teleportTo, -1);
        if (want >= 0) {
            bool done = false;
            for (auto& s : g_slots) {
                if (!s.used || s.peerIdx != (int)want || !s.proxy.actor()) continue;
                done = game::TeleportLocalToProxy(ownPawn, s.proxy.actor(), s.proxy.OwnBoard(),
                                                  s.proxy.stats().onBoard, g_logf);
                break;
            }
            if (!done && g_logf)
                g_logf("[teleport] that player is not in your level right now -- nothing moved");
        }
    }
    game::pose::SetLogger(g_logf);           // idempotent; the stale-pose line needs a voice
    if (!g_cfg.enabled) return;
    // (The re-dress-everyone-when-OUR-bone-count-changes block lived here. It existed only so the
    // bone floor could re-judge its garment swaps; with the floor gone there is nothing to re-judge.)
    // Both thresholds live in microseconds here so they are compared against nowUs and nothing else.
    // `nowMs` is passed through to the PROXY only (its own spawn/visual timers are self-consistent).
    const uint64_t quietUs = (uint64_t)(g_cfg.quietMs * 1000.0f);
    const uint64_t dropUs  = (uint64_t)(g_cfg.dropMs  * 1000.0f);

    // ---- replay sync: pump the transfer machine, and anchor the playback-entry moment. A sync
    // window is single-playback-session: leaving the editor drops every transferred buffer and
    // clears the toggles -- re-entering starts fresh (the histories would be stale anyway).
    replaysync::SetChunkBudget(SendBudget());
    replaysync::Tick(nowUs, g_logf);
    {
        static uint8_t lastRm = 0;
        const uint8_t rm = game::LocalReplayMode();
        // Every frame, not just on the edge: cheap, and it cannot be left stuck on by a missed
        // transition. A scrub must not be broadcast as skating -- see game::audio::SetInLocalReplay.
        game::audio::SetInLocalReplay(rm == 2);
        if (rm != lastRm) {
            if (rm == 2) g_playbackEnteredUs = nowUs;
            if (lastRm == 2) {
                g_playbackEnteredUs = 0;
                replaysync::DropAll();
                for (auto& sl : g_slots) { sl.syncOn = false; sl.syncReqSentUs = 0; }
            }
            lastRm = rm;
        }
    }

    // Hold spawning until the game's own pawn has stopped moving around. Any change re-arms the
    // window, so a level load -- which swaps the pawn at least once -- is covered from whichever end
    // it is observed, and a settled world costs one pointer compare per frame.
    if (ownPawn != g_lastOwnPawn) {
        g_lastOwnPawn   = ownPawn;
        g_settleUntilMs = nowMs + kWorldSettleMs;
        g_ownMap[0] = 0;
        if (ownPawn) {
            game::LocalMapName(ownPawn, g_ownMap, sizeof(g_ownMap));
            // Name the level we landed in. Without this a level-specific problem is only ever
            // describable as "the apartment" -- the log should say which world that is.
            if (g_logf) { char m[140]; snprintf(m, sizeof(m), "[session] now in world '%s'",
                          g_ownMap[0] ? g_ownMap : "(unknown)"); g_logf(m); }
        }
    }

    // ---- what our own rig is made of (debug::rigDump), once per pawn, after the world has settled
    // (the garments merge in during the settle window). Peers or not.
    if (debug::Get().rigDump) {
        static void* dumpedFor = nullptr;
        if (ownPawn && ownPawn != dumpedFor && nowMs >= g_settleUntilMs) {
            dumpedFor = ownPawn;
            game::SkeletonDump(ownPawn, g_logf);
        }
    }

    // ---- how many peers are live right now (receive-based; drives the stats line + proxy retiring)
    int live = 0;
    for (auto& s : g_slots) if (s.used && sinceUs(nowUs, s.lastPacketUs) < dropUs) live++;
    g_st.peers = live;

    // ---- who we SEND to: the TRANSPORT's roster (lobby membership), never the heard-from slots.
    // Receive-driven sending deadlocks: two freshly-joined players would each wait for the other's
    // first packet forever. Departed members (state 5) are excluded; everyone else on the roster gets
    // our state whether or not they have spoken yet.
    // Enumerate via PeerCount(), NOT "GetStats until it fails": indices are handed out densely but a
    // backend is free to leave gaps in meaning (the shm mailbox's identity is a SLOT), and a
    // stop-on-first-false loop would quit at the first non-peer index and silently publish to nobody.
    const int nPeers = PeerCount();
    int sendable = 0;
    {
        PeerStats ps;
        for (int i = 0; i < nPeers; i++) if (GetStats(i, &ps) && ps.state != 5) sendable++;
    }

    // ---- 1. PUBLISH our own state.
    // Rate scales with peer count so one peer stays at full 60 Hz while N peers stay bounded. At or
    // above the max there is NO rate limiting at all: a limiter whose period is within a frame of the
    // frame time ALIASES against it (16666 us against a ~16600 us frame halves the real send rate and
    // reads as lag). There is nothing to limit when one packet per frame IS the target.
    // 60 / 45 / 30 by peer count, not 60 / 30: the size batch (interned names, h16 limbs, the
    // shrunk timestamp, conditional crank) cut the steady packet by roughly a third, and this curve
    // spends that saving on rate. Two peers at 45 Hz costs about what two at 30 used to; the floor
    // stays where it was for a full lobby.
    float hz = g_cfg.publishHzMax;
    if (sendable == 2)     hz = (g_cfg.publishHzMax + g_cfg.publishHzMin) * 0.5f;
    else if (sendable > 2) hz = g_cfg.publishHzMin;
    g_st.publishHz = hz;
    const bool unlimited = (hz >= g_cfg.publishHzMax);
    const uint64_t period = unlimited ? 0 : (uint64_t)(1.0e6f / hz);
    const bool due = unlimited || !g_lastPubUs || (nowUs - g_lastPubUs) >= period;

    if (ownPawn && gatherOwn && due && sendable > 0) {
        repl::State own;
        if (gatherOwn(ownPawn, own)) {
            own.headYaw = g_ownHeadYaw; own.headPitch = g_ownHeadPitch;   // SessionTweaks' head look, if any
            // In the replay editor nobody may shove us, so every proxy stops colliding (below).
            // (1.1.6 and 1.1.7 also decided a spawn / marker-return grace here; withdrawn in 1.1.8.)
            g_ownNoCollide = own.replaying;
            g_ownLast = own; g_haveOwn = true;
            // MEASUREMENT (debug::paProbe): the local skater's physical-animation state, in the
            // same shape as the proxies' [paprobe] line.
            if (g_logf && debug::Get().paProbe) {
                static uint64_t nextMs = 0;
                if (nowMs >= nextMs) {
                    nextMs = nowMs + 2000;
                    game::PhysAnimProbe p;
                    char pl[200], m[280];
                    if (game::ProbePhysAnim(ownPawn, &p)) {
                        game::FormatPhysAnimProbe(p, pl, sizeof(pl));
                        snprintf(m, sizeof(m), "[paprobe] LOCAL onBoard=%d grounded=%d bail=%d | %s",
                                 (int)(own.onBoard != 0), (int)(own.grounded != 0), (int)(own.bailing != 0), pl);
                        g_logf(m);
                    }
                }
            }
            own.typing = (g_cfg.isTyping && g_cfg.isTyping()) ? 1 : 0;
            // Sender-side crank edge probe: one line per rising edge and per def-identity change, so
            // the log can distinguish "the crank never left this machine" from "it was sent and the
            // receiver gated it to zero".
            if (g_logf && debug::Get().crankEdges) {
                static uint8_t lastOn = 0; static uint16_t lastIdx = 0xfffe;
                if (own.crankDefOff != lastIdx) {
                    lastIdx = own.crankDefOff;
                    char m[110];
                    snprintf(m, sizeof(m), "[gather] crank def idx=%d", (int)(int16_t)own.crankDefOff);
                    g_logf(m);
                }
                if (own.crankOn && !lastOn) {
                    char m[110];
                    snprintf(m, sizeof(m), "[gather] crank ON (idx=%d pocket=%.2f)",
                             (int)(int16_t)own.crankDefOff, own.crankPocket);
                    g_logf(m);
                }
                lastOn = own.crankOn ? 1 : 0;
            }
            // The sounds our own game actually played since the last publish, plus the ones still
            // playing. Gathered HERE rather than in gatherOwn because it is not read off the pawn --
            // it is what the audio funnel captured, on its own schedule, between publishes.
            game::audio::Gather(own, nowUs);
            // Trick and grind names: full string on change and every 4th packet; the sentinel
            // between. The counter is per-name so a trick change mid-grind refreshes only itself.
            {
                static char lastTrick[40] = {}, lastGrind[40] = {};
                static int trickTick = 0, grindTick = 0;
                if (g_nameResend) { trickTick = 0; grindTick = 0; lastTrick[0] = 0; lastGrind[0] = 0; }
                if (own.trickName[0] && !strcmp(own.trickName, lastTrick) && (++trickTick & 3) != 0)
                    own.trickNamed = 0;
                else { strncpy_s(lastTrick, own.trickName, _TRUNCATE); own.trickNamed = 1; trickTick = 0; }
                if (own.grindName[0] && !strcmp(own.grindName, lastGrind) && (++grindTick & 3) != 0)
                    own.grindNamed = 0;
                else { strncpy_s(lastGrind, own.grindName, _TRUNCATE); own.grindNamed = 1; grindTick = 0; }
                if (g_nameResend) { game::audio::ForceNames(); g_nameResend = false; }
            }
            // The analog-crouch clock, when SessionTweaks is scrubbing one. Read at publish time so
            // the transported value is the frame's rendered depth, not an earlier tick's.
            own.crankClock = -1.f;
            if (own.crankOn) {
                if (TwkCrankVisClockFn f = twkCrankVisClock()) {
                    float c = -1.f;
                    if (f(&c) && c >= 0.f) own.crankClock = c;
                }
            }
            uint8_t pkt[1024];             // the shm mailbox's exact message cap; EOS P2P allows more.
                                           // Audio rides the snapshot and is sized LAST, so a full
                                           // frame drops trailing sounds, never pose.
            // WHERE THIS FRAME'S SLICE STARTS. A skeleton too big for the 1 KB wire packet ships
            // over consecutive frames (95 bones is 951 B and never fit -- it was dropped silently,
            // which is why a scrubbing player in rig-carrying trousers animated for nobody). The
            // cursor lives here, not inside Pack: the replay ring packs the SAME state with a 2 KB
            // cap and takes the whole skeleton, and a cursor shared with it would be reset every
            // frame, so the wire packet would resend the opening slice forever and the tail bones
            // would never arrive.
            // WHILE WE SCRUB, OUR DRIVERS ARE DEAD WEIGHT TOO. Capture only fills poseN during replay
            // playback, and a scrubbing player is not skating: their anim drivers are inert (measured
            // at 0 of 97 fields moving), so every receiver is animating them from the POSE and from
            // nothing else. Carrying the blob anyway leaves almost nothing for the skeleton in a
            // 1 KB mailbox, and the pose is what gets cut -- field-measured at FIVE bones per packet,
            // which is nineteen frames per refresh of a 95-bone character and reads as a peer stuck
            // in a stuttering animation. The mirror case (serving a scrubbing peer while we skate)
            // already drops them for the same reason; this is the case where WE are the one scrubbing.
            // A HELD pose (sitting) is quasi-static: a sweep goes out only when the skeleton moved
            // or once a second; in between the drivers go and the receiver keeps the last skeleton
            // (the OMPS heartbeat). A sweep, once started, always finishes -- a half-delivered
            // skeleton never becomes usable on the other side.
            static bool holdSweeping = false;
            if (own.poseN && game::pose::CapturedForHoldOnly(own)) {
                static float lastRot[repl::kPoseMaxBones][4], lastPos[repl::kPoseMaxBones][3];
                static uint8_t lastN = 0; static uint64_t lastSweepUs = 0;
                // ONE PUBLISH IN EVERY kHoldBlobUs CARRIES THE DRIVERS INSTEAD. A packet with a skeleton in it has
                // no room for the anim blob (700 B + 273 B + header > the 1 KB wire), so a pose that MOVES -- an
                // emote -- used to send a skeleton in every single packet and no drivers at all for its whole
                // length (field-measured 2026-09-19: the viewer was handed 112 skeletons/s, one per frame). The
                // receiver's own animation graph is then frozen at whatever it had when the pose began, and the
                // moment the pose is released it resumes from there: the end-of-emote twitch, and only at the END
                // (at the start both sides are still in step). Between sweeps -- never inside one, a half-sent
                // skeleton is never usable -- a driver packet goes out instead, so the graph the receiver falls
                // back on is never more than this far behind. It costs a few of the pose's refreshes a second.
                if (kHoldBlobUs && !holdSweeping && olderThan(nowUs, g_holdBlobUs, kHoldBlobUs)) {
                    g_holdBlobUs = nowUs;
                    own.poseN = 0;                                       // the drivers, the feet and the hands this tick
                } else if (!holdSweeping) {
                    bool changed = own.poseN != lastN;
                    for (int b = 0; b < own.poseN && !changed; b++) {
                        float dq = 0.0f, dp = 0.0f;
                        for (int k = 0; k < 4; k++) dq += fabsf(own.poseRot[b][k] - lastRot[b][k]);
                        for (int k = 0; k < 3; k++) dp += fabsf(own.posePos[b][k] - lastPos[b][k]);
                        if (dq > 0.004f || dp > 0.5f) changed = true;   // ~half a degree, half a centimetre
                    }
                    const bool keepalive = !lastSweepUs || nowUs - lastSweepUs > 1000000ull;
                    if (changed || keepalive) {
                        holdSweeping = true; lastSweepUs = nowUs; lastN = own.poseN;
                        memcpy(lastRot, own.poseRot, sizeof(float) * 4 * (size_t)own.poseN);
                        memcpy(lastPos, own.posePos, sizeof(float) * 3 * (size_t)own.poseN);
                    } else own.poseN = 0;                                // drivers this tick
                }
            } else { holdSweeping = false; g_holdBlobUs = 0; }
            if (own.poseN) {
                own.animLen = 0;
                // ...and the FEET and HANDS with them, for the same reason and the same 6 bones.
                // Both are world transforms the receiver uses to place IK targets for the DRIVER
                // path; a transported pose stamps every bone of the skeleton directly, feet and
                // hands included, so they decide nothing while one is in hand. They cost 72 B --
                // and the measurement said the skeleton was missing a single packet by 6 bones
                // (slice=89 of 95), which is 60. Dropping them is what puts a whole 95-bone
                // character in one packet instead of two, doubling how often it refreshes.
                // The flags are the wire's own "absent" signal, so a receiver needs no change.
                own.feetOk = false;
                own.handOk = false;
            }
            static int poseCursor = 0;
            if (own.poseN && poseCursor >= own.poseN) poseCursor = 0;
            own.poseFirst = (uint8_t)poseCursor;
            int wroteBones = 0;
            const int n = repl::Pack(own, nowUs, pkt, sizeof(pkt), &wroteBones);
            if (wroteBones > 0) {
                const bool wrapped = poseCursor + wroteBones >= own.poseN;
                poseCursor = wrapped ? 0 : poseCursor + wroteBones;
                if (wrapped) holdSweeping = false;                       // a held sweep is complete
            }
            // Retain a FAT copy for the replay-sync ring: drivers + anim blob + our CAPTURED
            // skeleton. The bones are the piece playback cannot live without -- the requester's
            // anim graph cannot evaluate a skater during their local replay (the heap-of-clothes,
            // thrice-measured), so their editor stamps this pose at FinalizeBones instead. Cap
            // 2048 so Pack keeps blob AND bones (the 1 KB cap is the WIRE's, not Pack's); the
            // capture itself is a 70-bone read, microseconds.
            if (n > 0) {
                repl::State ringSt = own;
                game::pose::CaptureFromPawn(ownPawn, ringSt);
                ringSt.poseFirst = 0;                    // 2 KB cap: the ring takes the whole skeleton
                // The ring must stay SELF-CONTAINED: its entries are unpacked seconds later, on
                // another machine, with no name cache in reach -- an interned entry there would play
                // silence. Names on, trick names in full; the 2 KB cap has room to spare.
                for (int li = 0; li < (int)ringSt.nLoops; li++) ringSt.loops[li].sendNames = 1;
                ringSt.trickNamed = 1; ringSt.grindNamed = 1;
                uint8_t ringPkt[2048];
                const int rn = repl::Pack(ringSt, nowUs, ringPkt, sizeof(ringPkt));
                replaysync::RecordOwn(rn > 0 ? ringPkt : pkt, rn > 0 ? rn : n, nowUs);
            }
            // A peer with the replay editor open cannot evaluate our drivers -- their anim graph is
            // not running a skater. They get a RESULTS packet (the finished skeleton), built once per
            // publish and unicast to scrubbing peers alone. Everyone else keeps the driver packet,
            // so one player's replay session no longer degrades what every other player sees.
            // If WE are scrubbing, `own` already IS the results packet (pose::Capture in the gather)
            // and there is nothing to split. If the pose capture fails, the driver packet goes to
            // everyone -- a scrubbing peer seeing stale drivers beats seeing nothing.
            uint8_t posePkt[1024]; int pn = 0;
            if (!own.poseN && game::pose::Tune().serveScrubbingPeers && !debug::Get().replayDriverTest) {
                bool anyScrub = false;
                for (auto& sl : g_slots) if (sl.used && sl.peerReplaying) { anyScrub = true; break; }
                if (anyScrub) {
                    repl::State posed = own;
                    // THE DRIVERS ARE DEAD WEIGHT IN THIS PACKET. It goes only to peers with the
                    // replay editor open, and the whole reason the pose exists is that their anim
                    // graph cannot evaluate our drivers -- they are not running a skater. Carrying
                    // them anyway costs a few hundred bytes of a 1 KB mailbox, and the pose is what
                    // gets squeezed: a 95-bone skeleton that would fit whole then takes several
                    // frames of slices to arrive, which reads as a peer animating at a fraction of
                    // the frame rate. Dropping them here buys those bytes back for the one lane this
                    // packet exists to serve. Everyone NOT scrubbing keeps the ordinary driver
                    // packet, untouched.
                    posed.animLen = 0;
                    posed.feetOk = false;   // same reasoning as the scrubbing branch above:
                    posed.handOk = false;   // a full pose already places every bone
                    if (game::pose::CaptureFromPawn(ownPawn, posed)) {
                        if (poseCursor >= posed.poseN) poseCursor = 0;
                        posed.poseFirst = (uint8_t)poseCursor;
                        int wrote = 0;
                        pn = repl::Pack(posed, nowUs, posePkt, sizeof(posePkt), &wrote);
                        if (wrote > 0)
                            poseCursor = (poseCursor + wrote >= posed.poseN) ? 0 : poseCursor + wrote;
                    }
                }
            }
            if (n > 0) {
                PeerStats ps;
                for (int i = 0; i < nPeers; i++) {
                    if (!GetStats(i, &ps) || ps.state == 5) continue;
                    const uint8_t* d = pkt; int dn = n;
                    if (pn > 0)
                        for (auto& sl : g_slots)
                            if (sl.used && sl.peerIdx == i && sl.peerReplaying) { d = posePkt; dn = pn; break; }
                    Send(i, d, dn, false);
                }
                g_st.published++;
                // PHASE-ACCUMULATE the publish clock. `last = now`, sampled at the caller's
                // granularity, aliases against the period; accumulating keeps the true cadence. A
                // stall longer than one period rebases instead of bursting.
                if (unlimited || !g_lastPubUs) g_lastPubUs = nowUs;
                else {
                    g_lastPubUs += period;
                    if (nowUs - g_lastPubUs >= period) g_lastPubUs = nowUs;
                }
            }
        }
    }

    // ---- 1.3 VOICE: our microphone's frames out to the players in our level, and the silence
    // timeout on everyone else's.
    voiceFrame(ownPawn, nowUs, nPeers, sendable);
    radioFrame(nowUs, nPeers);
    // ---- 1.3b POSE HOLD heartbeat: 4 Hz while our pose is held, and three releases on the way out.
    if (sendable > 0) {
        if (g_ownPoseHold) {
            if (!g_holdBeatUs || nowUs - g_holdBeatUs > 250000ull) { g_holdBeatUs = nowUs; poseHoldSend(true, nPeers); }
        } else if (g_holdOffLeft > 0) { g_holdOffLeft--; g_holdBeatUs = 0; poseHoldSend(false, nPeers); }
    }

    // ---- 1.4 PUBLISH our BODY-FEEL SETTINGS: tiny, its own message type. On change, on a new peer
    // (rides g_cosResend, read BEFORE the cosmetics block clears it), and a 10 s heartbeat.
    if (ownPawn && sendable > 0 && g_ownBodyFeel.ver) {
        static uint64_t lastBfSendUs = 0;
        const bool heartbeat = !lastBfSendUs || sinceUs(nowUs, lastBfSendUs) > 10000000ull;
        if (g_ownBodyFeelDirty || heartbeat || g_cosResend) {
            uint8_t pkt[96];
            const int n = repl::PackBodyFeel(g_ownBodyFeel, pkt, sizeof(pkt));
            if (n > 0) {
                PeerStats ps;
                for (int i = 0; i < nPeers; i++)
                    if (GetStats(i, &ps) && ps.state != 5) Send(i, pkt, n, true);   // reliable
                lastBfSendUs = nowUs;
                if (g_ownBodyFeelDirty && g_logf) g_logf("[bodyfeel] own riding-body settings changed -> published");
                g_ownBodyFeelDirty = false;
            }
        }
    }

    // ---- 1.5 PUBLISH our COSMETICS: rare, large, and its own message type. Sent when the
    // set changes, on a slow heartbeat (a late joiner must not wait for us to change clothes), and
    // whenever a new peer slot opens. Loss only delays it -- nothing downstream depends on cadence.
    if (ownPawn && sendable > 0) {
        static uint64_t lastCosCheckUs = 0, lastCosSendUs = 0;
        static repl::CosmeticSet lastSent;
        static bool haveLast = false;
        // Sample at 2 Hz so a wardrobe change is noticed in half a second rather than two.
        // This costs nothing on the wire: sampling only READS our own profile, and a packet goes out
        // solely when the set actually differs (or on the slow heartbeat). It is affordable only
        // because the FName->string lookup is cached; without that, sampling leaks and does real work
        // per item.
        if (!lastCosCheckUs || sinceUs(nowUs, lastCosCheckUs) > 500000ull) {
            lastCosCheckUs = nowUs;
            // OUR SKELETON, on the same beat. What a transported pose MEANS depends on it: a
            // character is merged from body + garments and the merged skeleton is the UNION of their
            // bones, so two players agree on bone NAMES and on nothing else. Sampled here rather
            // than per frame because it walks a runtime merge and resolves ~95 names, and sent only
            // when it actually differs, plus a slow heartbeat and whenever a peer appears.
            {
                static uint64_t lastSkelSendUs = 0;
                static repl::SkelPrint lastSkel;
                static bool haveLastSkel = false;
                void* mesh = game::SkaterMeshOf(ownPawn);
                repl::SkelPrint mineSk;
                const int sn = mesh ? game::SkeletonBoneHashes(mesh, mineSk.hash, repl::kPoseMaxBones) : 0;
                if (sn > 0) {
                    mineSk.n = (uint8_t)sn;
                    const bool changed = !haveLastSkel || lastSkel.n != mineSk.n ||
                                         memcmp(lastSkel.hash, mineSk.hash, sizeof(uint32_t) * (size_t)sn) != 0;
                    const bool rigChanged = changed && haveLastSkel;   // a wardrobe change, not the first look
                    const bool heartbeat = !lastSkelSendUs || sinceUs(nowUs, lastSkelSendUs) > 10000000ull;
                    if (changed || heartbeat || g_skelResend) {
                        uint8_t pkt[520];
                        const int len = repl::PackSkeleton(mineSk, pkt, sizeof(pkt));
                        if (len > 0) {
                            PeerStats ps;
                            for (int i = 0; i < nPeers; i++)
                                if (GetStats(i, &ps) && ps.state != 5) Send(i, pkt, len, true);   // reliable
                            lastSkel = mineSk; haveLastSkel = true;
                            lastSkelSendUs = nowUs; g_skelResend = false;
                            if (changed && g_logf) { char m[120];
                                snprintf(m, sizeof(m), "[pose] published our skeleton: %d bones", sn);
                                g_logf(m);
                                // The first look was dumped when the pawn settled (Frame); this is a
                                // change of outfit, which can bring bones of its own.
                                if (rigChanged && debug::Get().rigDump) game::SkeletonDump(ownPawn, g_logf);
                            }
                        }
                    }
                }
            }
            repl::CosmeticSet own;
            repl::WearSet ownWear;
            if (game::GatherOwnCosmetics(ownPawn, own, g_logf, &ownWear)) {
                // WEAR ON ITS OWN BEAT. It creeps constantly, so folding it into the look comparison
                // would turn a lane that is silent most of the time into one publishing a wardrobe
                // twice a second. Quantised to bytes first, so "changed" means a byte moved -- every
                // few seconds while grinding, never while standing still -- and it rides a slower
                // heartbeat than the look does because arriving late costs nothing.
                static uint64_t lastWearSendUs = 0;
                static repl::WearSet lastWear;
                static bool haveLastWear = false;
                const bool wearChanged = !haveLastWear || lastWear.n != ownWear.n ||
                                         memcmp(lastWear.e, ownWear.e,
                                                sizeof(repl::WearEntry) * (size_t)ownWear.n) != 0;
                const bool wearBeat = !lastWearSendUs || sinceUs(nowUs, lastWearSendUs) > 15000000ull;
                if (ownWear.n && (wearChanged || wearBeat || g_cosResend)) {
                    uint8_t pkt[256];
                    const int n = repl::PackWear(ownWear, pkt, sizeof(pkt));
                    if (n > 0) {
                        PeerStats ps;
                        for (int i = 0; i < nPeers; i++)
                            if (GetStats(i, &ps) && ps.state != 5) Send(i, pkt, n, true);
                        // memcpy, not assignment: the comparison above reads the padding bytes, so
                        // the remembered copy has to carry them verbatim.
                        memcpy(&lastWear, &ownWear, sizeof(lastWear));
                        haveLastWear = true; lastWearSendUs = nowUs;
                    }
                }
                const bool changed = !haveLast || memcmp(&own, &lastSent, sizeof(own)) != 0;
                const bool heartbeat = !lastCosSendUs || sinceUs(nowUs, lastCosSendUs) > 10000000ull;
                if (changed || heartbeat || g_cosResend) {
                    // One packet per SECTION: a full wardrobe does not fit in the shm mailbox's 1 KB
                    // slot, and a single packet let clothing starve the board items entirely.
                    int sent = 0;
                    for (uint8_t sec = repl::kCosClothing; sec <= repl::kCosBoard; sec++) {
                        uint8_t pkt[1000];
                        const int n = repl::PackCosmetics(own, sec, pkt, sizeof(pkt));
                        if (n <= 0) continue;
                        PeerStats ps;
                        for (int i = 0; i < nPeers; i++)
                            if (GetStats(i, &ps) && ps.state != 5) Send(i, pkt, n, true);   // reliable
                        sent++;
                    }
                    if (sent) {
                        lastSent = own; haveLast = true; lastCosSendUs = nowUs; g_cosResend = false;
                        if (changed && g_logf) g_logf("[cosmetics] own look changed -> published");
                    }
                }
            }
        }
    }

    // ---- 1.6 DROPPED OBJECTS. Its own lane, and deliberately not folded into the drive loop below:
    // a peer's props stand in the world whether or not their snapshot stream is currently sampling,
    // so nothing here may ride the `continue`s that gate a skater.
    dropFrame(ownPawn, nowUs, nowMs, nPeers, dropUs);

    // ---- 2. DRIVE each peer's proxy from its own stream, sampled at OUR clock.
    int alive = 0;
    bool anyPeerReplaying = false;
    for (auto& s : g_slots) {
        if (!s.used) continue;
        const uint64_t quietForUs = sinceUs(nowUs, s.lastPacketUs);

        // ---- GONE? Two different questions, deliberately kept apart.
        // The TRANSPORT knows the moment somebody leaves: EOS delivers a member-status event and the
        // shared-memory mailbox notices the owning process vanish, and both mark the peer departed
        // (state 5). Waiting out `dropMs` after that would be thirty seconds of a frozen statue
        // standing where a player used to be. The timeout covers only a sender that goes silent
        // without saying anything (a crash, a pulled cable), so: leave on the event, and keep the
        // timer purely as the fallback for unannounced silence.
        PeerStats ps{};
        const bool departed = (s.peerIdx >= 0 && GetStats(s.peerIdx, &ps) && ps.state == 5);
        // Same rule as their props: nothing of theirs is destroyed while the local player is in
        // replay playback (the recorder's pool would keep a null entry -- see the drop apply).
        // The condition stays true, so the release happens the frame after playback ends.
        // Silence means EVERY lane silent. A paused skater stream alone is not a departure: their
        // other lanes keep arriving from a game that is still running (see OnPacket).
        const uint64_t silentForUs = sinceUs(nowUs, s.lastAnyUs);
        const bool gone = departed || s.orphaned || (quietForUs > dropUs && silentForUs > dropUs);
        if (gone && game::LocalReplayMode() == 2) continue;
        if (gone) {
            s.proxy.Destroy(g_logf);    // out of the level entirely; Forget only drops pointers
            game::voice::ProxyGone(s.vrx.voice); s.used = false; s.orphaned = false;
            // Their props leave with them. Nobody else will ever hold these pointers.
            for (auto& d : s.drop) {
                if (d.actor) game::dropper::DestroyRemote(d.actor, g_logf);
                d = Slot::DropObj();
            }
            dropsync::ForgetPeer(s.peerIdx);
            s.haveDropAuth = false; s.dropAuthKey = 0;
            if (g_logf) { char m[140];
                if (s.orphaned) snprintf(m, sizeof(m), "[session] a replaced player's slot released");
                else if (departed) snprintf(m, sizeof(m), "[session] peer %d released (they left)", s.peerIdx);
                else          snprintf(m, sizeof(m), "[session] peer %d released (quiet %llums, no goodbye)",
                                       s.peerIdx, (unsigned long long)(silentForUs / 1000));
                g_logf(m); }
            continue;
        }
        if (quietForUs > quietUs) {
            // Sender stopped. Stop the board simulating -- no board may simulate without a writer --
            // and HOLD the last pose; a stalled sender is never extrapolated into the distance.
            if (!s.quietHandled) { s.quietHandled = true; s.proxy.OnQuiet(g_logf); }
            if (quietForUs > dropUs && !s.idleAnnounced) {
                s.idleAnnounced = true;
                if (g_logf) { char m[200]; snprintf(m, sizeof(m), "[session] peer %d: no skater updates for "
                              "%llus but their game is still sending -- keeping them (tabbed out?)",
                              s.peerIdx, (unsigned long long)(quietForUs / 1000000)); g_logf(m); }
            }
            if (s.proxy.actor()) alive++;
            continue;
        }
        // ---- the local player is in replay playback: the editor is their own instance. Every
        // peer is concealed but stays live underneath -- except a SYNCED one, who is revealed and
        // driven from their TRANSFERRED history at the scrub position. The live stream only
        // BUFFERS either way (Push keeps running in OnPacket); it resumes the moment playback
        // ends. Runs before the stream gates so a quiet peer is concealed too.
        if (game::LocalReplayMode() == 2) {
            void* actor = s.proxy.actor();
            // the menu set the wish; the request is stamped HERE so it shares Frame's clock epoch
            // with g_playbackEnteredUs (one clock per subtraction)
            if (actor && s.syncOn && !s.syncReqSentUs &&
                replaysync::PeerSyncState(s.peerIdx, nullptr) == replaysync::SyncState::None) {
                if (replaysync::RequestSync(s.peerIdx, nowUs, MpPrefs_SyncSeconds()))
                    s.syncReqSentUs = nowUs;
            }
            bool syncDriven = false;
            if (actor && s.syncOn && s.syncReqSentUs &&
                replaysync::PeerSyncState(s.peerIdx, nullptr) == replaysync::SyncState::Ready) {
                float cur = 0, total = 0;
                const uint64_t newest = replaysync::BufferNewestUs(s.peerIdx);
                if (newest && game::ReplayPlayTime(&cur, &total) &&
                    s.syncReqSentUs >= g_playbackEnteredUs) {
                    // Map the scrub position onto their history. Our timeline's END is the moment
                    // playback was entered; their buffer's NEWEST is the moment we asked for it.
                    // Both offsets are receiver-clock durations, applied to their owner-clock
                    // timestamps -- clock RATE drift over a 90 s window is ppm-level noise.
                    const uint64_t back = (s.syncReqSentUs - g_playbackEnteredUs)
                                        + (uint64_t)((double)(total - cur) * 1e6);
                    repl::State rs;
                    const uint64_t tPos = newest > back ? newest - back : 0;
                    if (replaysync::SampleAt(s.peerIdx, tPos, rs)) {
                        // No ragdoll trigger and never the scrubbing flag (a live-routing signal).
                        // AUDIO does replay now, in the two shapes it actually has:
                        //  * LOOPS are a reconciled SET -- fed straight from the sampled snapshot
                        //    while the scrub is moving forward, so rolling starts and stops exactly
                        //    as it did when it was recorded. A paused or rewinding scrub feeds the
                        //    empty set instead: a frozen frame must not drone.
                        //  * one-shot EVENTS cannot ride the sample (the same snapshot pair is
                        //    re-read for many frames) -- they fire from the history interval the
                        //    cursor crossed this frame, exactly once, below.
                        const bool advancing = s.syncAudioUs && tPos > s.syncAudioUs;
                        if (!advancing) rs.nLoops = 0;
                        rs.nEvents = 0; rs.bailing = 0; rs.replaying = 0;
                        s.proxy.SetNearLocal(false);      // the board STAMPS at the replayed pose
                        s.proxy.SetArticulate(true);      // ...so its trucks and wheels come off the wire
                        s.proxy.SetBoardNear(false);
                        s.proxy.Apply(rs, nowMs, nowUs, g_logf);
                        if (advancing && tPos - s.syncAudioUs < 400000ull) {
                            repl::AudioEvent ev[repl::kAudioMaxEvents * 2];
                            const int nev = replaysync::AudioEventsBetween(
                                s.peerIdx, s.syncAudioUs, tPos, ev, (int)(sizeof(ev) / sizeof(ev[0])));
                            if (nev > 0) s.proxy.PlayAudioEvents(ev, nev);
                        }
                        s.syncAudioUs = tPos;             // a jump lands here too: resync, no burst
                        syncDriven = true;
                    }
                }
            }
            if (s.syncWasDriven && !syncDriven) {
                // Sync stopped driving this proxy (toggled off, buffer gone, playback restarted):
                // nothing will reconcile its loops again until live play resumes, so stop them here
                // rather than leave a rolling sound orbiting a concealed skater.
                s.proxy.AudioStopAll();
                s.syncAudioUs = 0;
            }
            s.syncWasDriven = syncDriven;
            if (actor) {
                if (!syncDriven && s.replayConcealedActor != actor) {
                    game::spectate::SetPeerShownInReplay(actor, false, g_logf);
                    // A CONCEALED SKATER MUST BE SILENT. Their loops are reconciled by the SET they
                    // publish, and that reconcile lives in Apply -- which is exactly what concealing
                    // them skips. So whatever they had playing at the instant the editor opened had
                    // no one left to stop it: enter replay while somebody is grinding and the grind
                    // drones for the whole session. With more than one peer it also reads as the
                    // replay "doubling", because a synced peer's recorded grind plays over the top
                    // of another peer's stuck live one. Stop them here, at the moment they are
                    // hidden; a peer who is revealed again is driven by Apply and starts over.
                    s.proxy.AudioStopAll();
                    s.replayConcealedActor = actor;
                } else if (syncDriven && s.replayConcealedActor == actor) {
                    game::spectate::SetPeerShownInReplay(actor, true, g_logf);
                    s.replayConcealedActor = nullptr;
                }
                alive++;
            }
            continue;
        }
        if (s.replayConcealedActor) {                   // playback ended: reveal
            if (s.proxy.actor() == s.replayConcealedActor)
                game::spectate::SetPeerShownInReplay(s.replayConcealedActor, true, g_logf);
            s.replayConcealedActor = nullptr;
        }

        // ---- IS THIS PEER EVEN HERE? Their level travels with their cosmetics, so once both names
        // are known a difference is decisive. Checked for EVERY peer, not just unspawned ones: a peer
        // who walks to another map keeps publishing, and their coordinates now describe a world that
        // is not ours -- driving an existing proxy with them leaves their skater standing at a
        // meaningless point in your level (that was the visible bug). Unknown either side = treat
        // them as here, so a peer whose cosmetics have not landed is never wrongly hidden.
        // `worldTakesProxies` rides along because it answers the same question for OUR world: in the
        // apartment nobody else is really present, each player being in their own copy of it.
        const bool elsewhere =
            !worldTakesProxies(g_ownMap) ||
            (s.haveCosmetics && s.cosmetics.mapName[0] && g_ownMap[0] &&
             _stricmp(s.cosmetics.mapName, g_ownMap) != 0);
        s.away = elsewhere;              // read by PeerAt/PeerActorById: an away peer offers no actor
        // RE-ASSERTED from the proxy's own visibility, not from a latch: the replay-playback exit
        // above reveals whatever it concealed, and a latch that only fires on change would leave an
        // away peer visible after that. Asking the proxy what it currently is makes every path
        // converge, however it got there.
        if (s.proxy.actor() && s.proxy.Present() == elsewhere) {
            s.proxy.SetPresent(!elsewhere, g_logf);
            if (g_logf) { char m[190];
                if (elsewhere) snprintf(m, sizeof(m), "[session] peer %d is on '%s' and we are on '%s'"
                                        " -- hidden here until they come back", s.peerIdx,
                                        s.cosmetics.mapName[0] ? s.cosmetics.mapName : "(unknown)",
                                        g_ownMap[0] ? g_ownMap : "(unknown)");
                else           snprintf(m, sizeof(m), "[session] peer %d is back in our level", s.peerIdx);
                g_logf(m); }
        }
        if (elsewhere) continue;         // nothing of theirs belongs in this world: do not drive it

        repl::State out;
        if (!s.stream.Sample(nowUs, out)) continue;    // fewer than 2 snapshots: nothing to show yet

        // The board-sim distance gate. Both positions are in the same world frame: ours from the
        // last gathered own state, theirs from the interpolated stream. Hysteresis so the boundary
        // cannot flap the sim; unknown positions keep the last verdict rather than guessing.
        if (g_haveOwn && g_ownLast.bodyPosOk && out.bodyPosOk) {
            const float inCm  = game::Proxy::Tuning().boardSimMaxDistM * 100.f;
            const float outCm = inCm + game::Proxy::Tuning().boardSimHystM * 100.f;
            // The SKATER's distance: what their body physics is worth paying for.
            {
                const float dx = out.bodyPos[0] - g_ownLast.bodyPos[0];
                const float dy = out.bodyPos[1] - g_ownLast.bodyPos[1];
                const float dz = out.bodyPos[2] - g_ownLast.bodyPos[2];
                const float d2 = dx*dx + dy*dy + dz*dz;
                if (s.boardNear) { if (d2 > outCm * outCm) s.boardNear = false; }
                else             { if (d2 < inCm  * inCm)  s.boardNear = true;  }
            }
            // ...and the BOARD's, measured to the DECK and kept separate. Measuring the rider for
            // both is what left a set-down board unhittable once it had rolled: the board can be at
            // your feet while its owner is half a map away, and it still has to be a real rigid body.
            // The reverse matters just as much -- that owner must not start paying for body physics
            // simply because their board came to you.
            {
                const float ex = out.deckPos[0] - g_ownLast.bodyPos[0];
                const float ey = out.deckPos[1] - g_ownLast.bodyPos[1];
                const float ez = out.deckPos[2] - g_ownLast.bodyPos[2];
                const float e2 = ex*ex + ey*ey + ez*ez;
                if (s.deckNear) { if (e2 > outCm * outCm) s.deckNear = false; }
                else            { if (e2 < inCm  * inCm)  s.deckNear = true;  }
            }
        }
        s.proxy.SetNearLocal(s.boardNear);
        s.proxy.SetBoardNear(s.deckNear);
        // This peer is in the replay editor, so their machine will not evaluate OUR skeleton -- they
        // need results, not drivers. Latched per frame and read by pose::Capture on the way out. Only
        // peers we are actually driving count: a quiet or departed peer's last known flag must not
        // keep us paying for a pose lane nobody is watching.
        s.peerReplaying = out.replaying != 0;
        s.peerTyping    = out.typing != 0;
        if (out.replaying) anyPeerReplaying = true;

        if (!s.proxy.actor()) {
            // Spawn needs a world handle, which only our own pawn provides.
            if (!ownPawn) continue;
            // ...and a sender the WIRE can vouch for, whenever it can vouch at all. On EOS the
            // lobby roster IS the session: a sender who is not on it is somebody ELSE'S session
            // state. The field case: a host closed their game without leaving, the abandoned
            // lobby's members kept knocking at the ghost membership for minutes, and the moment
            // that player re-hosted, both walked into the brand-new session as skaters without
            // ever joining its lobby. Their packets still buffer above (the join window -- a real
            // joiner's first packets legitimately beat the roster event), but nobody gets a
            // SKATER until EOS places them in our lobby. Wires that can vouch for nothing (UDP by
            // its nature, shm by same-PC trust) behave as before -- the user chose them knowingly.
            if (BackendTrust() >= TRUST_VOUCHED && PeerTrust(s.peerIdx) != TRUST_VOUCHED) {
                if (!s.unvouchedSpoken) {
                    s.unvouchedSpoken = true;
                    if (g_logf) { char m[160]; snprintf(m, sizeof(m),
                        "[session] peer %d sends to us but is not on our lobby roster -- held"
                        " unspawned until EOS vouches for them", s.peerIdx); g_logf(m); }
                }
                continue;
            }
            // ...and a world that has finished deciding whose pawn is whose. See kWorldSettleMs.
            if (nowMs < g_settleUntilMs) continue;
            // A peer who is elsewhere never reaches here -- the presence gate above already
            // continued -- which is what keeps a skater from being spawned into your apartment, and
            // is the only defence in levels where the game possesses a freshly spawned character:
            // there the spawn ITSELF is the damage, whatever the timing.
            if (!s.proxy.EnsureSpawned(ownPawn, out, nowMs, g_logf)) continue;
        }
        // Nobody collides with a skater who is in the replay editor, and a skater in the editor
        // collides with nobody. Their reason travels (replaying); ours is local.
        s.proxy.SetNoCollide(out.replaying || g_ownNoCollide, g_logf);
        s.proxy.SetArticulate(false);             // live: a near board simulates, a far one is out of sight
        s.proxy.Apply(out, nowMs, nowUs, g_logf);
        // Release the peer's one-shot sounds whose moment the playback clock has now reached. AFTER
        // Apply so they are placed against this frame's body pose, and drained from the stream's own
        // queue rather than read out of `out` -- Sample() can skip whole snapshots, and an event
        // carried inside one would be lost exactly when the network is worst.
        {
            repl::AudioEvent ev[repl::kAudioMaxEvents * 2];
            const int nev = s.stream.DrainAudio(ev, (int)(sizeof(ev) / sizeof(ev[0])));
            if (nev > 0) s.proxy.PlayAudioEvents(ev, nev);
        }
        // And their push-state transitions, on the same clock and for the same reason -- a tapped
        // push is a one-shot that a sampled State cannot represent.
        {
            uint8_t ps[8];
            const int nps = s.stream.DrainPushStates(ps, (int)(sizeof(ps) / sizeof(ps[0])));
            if (nps > 0) s.proxy.PlayPushStates(ps, nps);
        }
                // ---- dress it, once per look. AFTER Apply so the actor is fully set up, and only when we
        // actually have their set -- an undressed proxy simply wears the local defaults.
        // Wait for the same construction beat the game's own rebuild waits for, and then OWN that
        // rebuild (MarkVisualsRefreshed): otherwise the plain rebuild fires later and re-reads the
        // restored LOCAL profile, which renders as the proxy wearing the local player's clothes.
        // Their skeleton, handed to the pose layer as soon as their mesh exists. Keyed on the MESH,
        // because that is what the pose slots are keyed by and what a re-dress replaces. One pointer
        // compare per frame until something actually changes.
        if (s.haveSkel && s.proxy.actor()) {
            void* pmesh = game::SkaterMeshOf(s.proxy.actor());
            if (pmesh && pmesh != s.skelFedFor) {
                if (game::pose::SetPeerSkeleton(pmesh, s.skel.hash, s.skel.n)) s.skelFedFor = pmesh;
            }
        }
        // THEIR BOARD'S SCUFFS. Applied once per (board, update) rather than per frame: it is a
        // material write, and nothing on a proxy drives these parameters back. A fresh dress clears
        // the stamp, because dressing rebuilds the materials with OUR wear baked in -- which is the
        // bug this fixes, everyone's board frozen at whatever the local player's looked like on join.
        if (s.haveWear && s.wear.n && s.proxy.actor()) {
            void* bd = s.proxy.OwnBoard();
            if (bd && bd != s.wearAppliedFor) {
                s.wearAppliedFor = bd;
                game::ApplyPeerWear(bd, s.wear, g_logf);
            }
        }
        if (s.haveCosmetics && s.proxy.actor() && s.proxy.actor() != s.wornForActor
            && s.proxy.VisualsSettled(nowMs)) {
            s.wornForActor = s.proxy.actor();             // one attempt per look PER ACTOR: no storm,
                                                          // but a respawn is a different actor and so
                                                          // dresses again by construction
            int unresolved = 0;
            game::DressProxy(s.proxy.actor(), s.cosmetics, &unresolved, g_logf);   // re-syncs the
                                                          // replay bone cache itself; no floor needed
            s.proxy.MarkVisualsRefreshed();
            s.wearAppliedFor = nullptr;                   // a fresh dress rebuilt the materials with
                                                          // OUR wear on them: theirs goes back on
            // DIVERGENCE, the honest version: unresolved items are attributable exactly (they are
            // wearing something we do not have installed); a differing mod digest means shared item
            // NAMES may still resolve to different art on each screen, which names alone can never
            // detect. Both are reported, neither is guessed at.
            if (g_logf && (unresolved > 0 || (s.cosmetics.modDigest && s.cosmetics.modDigest != game::LocalModDigest()))) {
                char m[220];
                snprintf(m, sizeof(m),
                         "[cosmetics] peer %d: %d item(s) not installed here%s -- their look may differ"
                         " from what you see", s.peerIdx, unresolved,
                         (s.cosmetics.modDigest && s.cosmetics.modDigest != game::LocalModDigest())
                             ? ", and their installed content differs from yours" : "");
                g_logf(m);
            }
        }
        g_st.appliedFrames++;
        alive++;
    }
    g_st.proxiesAlive = alive;
    // Other mods' channels: roster, announcements, outbox. LAST, so the actors it caches for other
    // threads are the ones still standing after this frame's releases.
    modapi::Frame(nowUs);
    // Published for pose::Capture, which runs during the NEXT frame's gather. One frame of latency on
    // a flag that changes when somebody opens a menu is not worth reordering the frame for.
    g_anyPeerReplaying = anyPeerReplaying;
}

bool AnyPeerReplaying() { return g_anyPeerReplaying; }

}} // namespace omp::session
