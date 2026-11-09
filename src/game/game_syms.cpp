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
// SessionOpenMP -- game symbol resolution. Every sig is verified 1-hit in BOTH the Epic and Steam
// exes; `omp_symcheck` re-proves that from disk on every build.
#include "game_syms.h"
#include "name_projection.h"
#include <cstring>
#include <cmath>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#endif

namespace omp { namespace game {

// The table. `required=false` = the overlay degrades gracefully without it (logged, not fatal).
static const SigEntry kSigs[] = {
    // --- actor plumbing ------------------------------------------------------------------------------
    { "SpawnActor",           "40 53 56 57 48 83 EC 70 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 60 0F 28 1D ?? ?? ?? ?? 0F 57 D2 48 8B B4 24 B0 00 00 00 0F 28 CB", true },
    // AActor::GetWorld (Epic 0x29c3690 / Steam 0x2985f70). `Proxy::EnsureSpawned` guards on this in
    // its first line, so without the entry every spawn attempt fails silently.
    { "GetWorld",             "40 53 48 83 EC 20 8B 41 08 48 8B D9 C1 E8 04 A8 01 75 76 48 8B 51 20 48 85 D2 74 6D 8B 42 08 C1 E8 0F A8 01 75 63 8B 42 0C 3B 05 ?? ?? ?? ??", true },
    // AActor::GetGameInstance (Epic 0x29c01e0 / Steam 0x2982ac0, sigmake) -- the COSMETICS anchor:
    // a skater's look lives on the game instance, not on the skater.
    { "GetGameInstance",      "48 83 EC 28 48 8B 01 FF 90 ?? ?? ?? ?? 48 8B 80 80 01 00 00 48 83 C4 28 C3", false },
    // ACharacterCustomization::GetCustomizationItem (Epic 0x1025c20 / Steam 0xfe5d90, sigmake) -- the
    // ASSET GATE for cosmetics: an item this install does not have returns null here, and writing it
    // anyway crashes the rebuild.
    { "GetCustomizationItem", "4C 8B D1 48 8B 0D ?? ?? ?? ?? 48 85 C9 ?? ?? 48 63 81 C8 01 00 00 85 C0 ?? ?? 45 8B 1A 4C 8B C8 48 8B 89 C0 01 00 00 33 D2", false },
    // FSoftObjectPath::TryLoad (Epic 0x1533120 / Steam 0x14f4390, sigmake) -- see game_syms.h: the
    // rebuild only RESOLVES, so a peer's garments must be loaded here or the null mesh crashes it.
    { "SoftPathTryLoad",      "48 89 5C 24 08 57 48 83 EC 70 48 8B 01 33 DB 48 8B F9 48 85 C0 0F 84 ?? ?? ?? ?? 83 79 10 01 ?? ?? 48 8D 4C 24 50 48 89 44 24 50", false },
    { "SetActorHidden",       "44 0F B6 41 58 41 0F B6 C0 C0 E8 05 24 01 3A C2 74 13 41 80 E0 DF C0 E2 05 44 0A C2 44 88 41 58 E9 ?? ?? ?? ?? C3", true },
    // Hiding is visual only; a retired proxy keeps its capsule and the camera still collides with it.
    { "SetActorCollision",    "4C 8B DC 55 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 F0 00 00 00 48 8B E9 0F B6 49 5C 0F B6 C1 C0 E8 03 24 01 3A C2 0F 84 ?? ?? ?? ??", false },
    { "SetActorTick",         "48 89 5C 24 08 57 48 83 EC 20 F6 41 32 02 0F B6 FA 48 8B D9 74 1B BA 30 00 00 00 E8 ?? ?? ?? ?? 84 C0", true },
    // Non-negotiable in overlay mode: without this a host's proxy replicates to every client and lands
    // inside the player it mirrors.
    { "SetReplicates",        "40 53 48 83 EC 20 80 B9 F0 00 00 00 03 48 8B D9 75 59 0F B6 41 5B 48 89 7C 24", true },
    // FQuat overload -- FOUR floats. A 3-float rotator normalises to (0,1,0,0) = upside down.
    { "SetActorLocRot",       "48 81 EC E8 00 00 00 48 8B 89 30 01 00 00 48 85 C9 74 76 0F 10 99 D0 01 00 00 F3 0F 10 02", true },
    { "SetWorldRotQuat",      "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 50 41 0F B6 F8 49 8B D9 4C 8B C2 48 8B F1 48 8D 54 24 40 E8", true },
    { "RefreshVisuals",       "40 55 53 56 48 8D AC 24 90 FE FF FF 48 81 EC 70 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 50 01 00 00 48 8B F1 E8", false },
    // A wildcard is a promise that the byte does not matter, and a DISPLACEMENT is usually the
    // opposite: it is the identity of the field being touched. Wildcarding the two here (Controller at
    // +0x258, the vcall slot vtbl+0x6c8) makes this sig ambiguous at 2 hits. PDB says
    // APawn::IsLocallyControlled is exe+0x2e51800 and only 43 bytes, so the sig covers the WHOLE
    // function, jump offsets and all.
    { "IsLocallyControlled",  "48 83 EC 28 48 8B 89 58 02 00 00 48 85 C9 74 14 48 8B 01 FF 90 C8 06 00 00 84 C0 74 07 B0 01 48 83 C4 28 C3 32 C0 48 83 C4 28 C3", true },
    // --- board ---------------------------------------------------------------------------------------
    // ASkateboardEx::TeleportTo -- StopMovementImmediately + SetSimulatePhysics + interface move. Use
    // it for the SNAP path only: per-frame stamping through it destroys board-vs-board collision.
    { "BoardTeleport",        "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 40 48 8B F9 49 8B E8", true },
    { "BoardSetRot",          "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 19 48 8B C2 48 8B F9 48 8D", true },
    { "SetSimulatePhysics",   "48 89 5C 24 18 55 56 57 48 83 EC 40 48 8D 99 88 02 00 00", true },
    { "CompSetSimPhys",       "48 81 C1 C8 02 00 00 45 33 C0 E9 ?? ?? ?? ??", false },
    // The whole-board velocity setter -- iterates compound parts, vcalls each part's
    // UPrimitiveComponent::SetPhysicsLinearVelocity (vtbl+0x610). The velocity DRIVE runs on this.
    { "BoardSetLinVel",       "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8D B9 88 02 00 00 49 8B D9 48 8B 07 48 8B CF 41 0F B6 E8 48 8B F2 FF 50 10", true },
    // --- bail -----------------------------------------------------------------------------------------
    // ASkaterCharacterBase::Bail, small overload (Epic 0xfeb310 / Steam 0xfab140, sigmake): keeps the
    // _canBail displacement 0x649 concrete -- it IS the identity of the gate this function opens with.
    { "Bail",                 "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 70 80 B9 49 06 00 00 00 41 0F B6 F9 41 0F B6 F0 48 8B EA 48 8B D9", false },
    // ASkaterCharacterBase::ResetRagDoll (Epic 0x1000dd0 / Steam 0xfc0c00, sigmake) -- the recovery.
    { "ResetRagDoll",         "48 89 5C 24 20 55 48 83 EC 40 48 8B 01 48 8B D9 48 89 74 24 58 48 89 7C 24 60 FF 90 ?? ?? ?? ?? 48 8B B8 80 01 00 00 48 85 FF", false },
    // USkaterAnimInstance::SaveFootToBoardTransition (Epic 0xf61ee0 / Steam 0xf21cf0, sigmake) --
    // the on/off-board transition pose save; called at the wire's onBoard edges to avoid a T-pose.
    { "SaveFootTrans",        "48 8B C4 55 53 56 57 48 8D A8 88 FE FF FF 48 81 EC 58 02 00 00 44 8B 0D ?? ?? ?? ?? 0F B6 F2 4C 89 70 10 48 8B F9 4C 89 78 D8", false },
    // PATCH TARGET, not a call: AGameModeBase::AllowPausing -- see DisablePause() / game_syms.h.
    { "AllowPausing",         "48 83 EC 28 F6 81 A8 02 00 00 04 ?? ?? E8 ?? ?? ?? ?? 85 C0", false },
    // HOOK TARGET: UGameEngine::Tick (Epic 0x2c2c000 / Steam 0x2bee7e0, sig built by sigmake.py from
    // the PDB address, RIP-relative displacement wildcarded). The game-thread anchor -- see game_syms.h.
    { "EngineTick",           "44 88 44 24 18 55 53 57 41 54 41 57 48 8D 6C 24 C9 48 81 EC C0 00 00 00 4C 8B E1 0F 29 B4 24 A0 00 00 00 48 8D 0D ?? ?? ?? ??", true },
    // The rename-guard pair (see game_syms.h). StaticFindObject Epic 0x1530ec0 / Steam 0x14f2130,
    // UObject::Rename Epic 0x14d9600 / Steam 0x149a870.
    { "StaticFindObject",     "48 89 5C 24 08 48 89 74 24 18 55 57 41 54 41 56 41 57 48 8B EC 48 83 EC 60 80 3D ?? ?? ?? ?? 00 45 0F B6 F1 49 8B F8 48 8B DA 4C 8B", true },
    { "RenameObj",            "44 89 4C 24 20 4C 89 44 24 18 55 53 56 57 41 54", true },
    // HOOK TARGET: USkaterAnimInstance::NativeUpdateAnimation (Epic 0xf5e700 / Steam 0xf1e510, sigmake).
    // The pose blob is applied from its POST-hook. Writing it anywhere earlier in the frame loses to
    // the game's own per-frame recomputation, which stomps a pre-tick write before render.
    { "AnimUpdate",           "40 55 57 48 8D AC 24 28 FF FF FF 48 81 EC D8 01 00 00 44 0F 29 9C 24 70 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 40", false },
    // ASkaterCharacterBase::SetPushState (Epic 0x10062a0 / Steam 0xfc60d0, sigmake) -- see game_syms.h.
    { "SetPushState",         "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 0F B6 FA 48 8B 89 50 05 00 00 48 8B 01 FF 90 ?? ?? ?? ??", false },
    // The brake multicast implementations (Epic 0xff9a10/0xff9a70, Steam 0xfb9840/0xfb98a0).
    { "StartBraking",         "80 B9 F0 00 00 00 01 ?? ?? 80 FA 01 C6 81 1C 06 00 00 00 66 C7 81 E8 06 00 00 00 00", false },
    { "StopBraking",          "40 53 48 83 EC 20 80 B9 F0 00 00 00 01 0F B6 DA ?? ?? 44 8B C3 41 83 E8 01", false },
    // FName::ToString(FString&) (Epic 0x133a4f0 / Steam 0x12fb7b0, sigmake) -- see game_syms.h.
    { "FNameToString",        "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 30 8B 01 48 8B F1 8B F8 48 8B DA C1 EF 10 83 79 04 00", false },
    // --- THE AUDIO FUNNEL, all sigmake-verified 1-hit in BOTH exes. See game_syms.h for why this seam
    // is the right one and why the argument lists are known rather than guessed.
    // UReplayAudioManager::SpawnSoundAtLocation  Epic 0x340e120 / Steam 0x33d4fe0
    { "SndSpawnAtLoc",        "48 8B C4 48 89 58 10 55 56 41 54 41 56 41 57 48 8D 68 D1 48 81 EC 00 01 00 00 F2 41 0F 10 01 49 8B D9", false },
    // UReplayAudioManager::SpawnSoundAttached    Epic 0x340e400 / Steam 0x33d52c0
    { "SndSpawnAttached",     "48 8B C4 48 89 58 10 48 89 70 18 55 41 54 41 55 41 56 41 57 48 8D 68 B8 48 81 EC 20 01 00 00 48 8B 75 70", false },
    // UGameplayStatics::SpawnSoundAtLocation     Epic 0x2c5bff0 / Steam 0x2c1e7d0
    { "GsSpawnAtLoc",         "40 53 55 56 57 41 57 48 81 EC 10 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 F0 00 00 00", false },
    // UGameplayStatics::SpawnSoundAttached       Epic 0x2c5c220 / Steam 0x2c1ea00
    { "GsSpawnAttached",      "4C 8B DC 4D 89 43 18 55 53 56 57 41 54 41 56 48 8D 6C 24 98 48 81 EC 68 01 00 00 48 8B 05 ?? ?? ?? ??", false },
    // UAudioComponent::SetIntParameter           Epic 0x2af1a30 / Steam 0x2ab4270
    { "AcSetIntParam",        "48 89 54 24 10 53 55 41 57 48 81 EC 80 00 00 00 48 8B DA 48 8B E9 8B CB 33 D2 45 8B F8 E8 ?? ?? ?? ??", false },
    // SetPitchMultiplier and SetVolumeMultiplier are the same function body writing a DIFFERENT field
    // -- the last four bytes (+0x258 vs +0x238) are the only thing that tells them apart, and that
    // displacement IS the identity. Do not shorten these two or wildcard their tails.
    { "AcSetPitch",           "40 53 48 81 EC 90 00 00 00 F6 81 8A 00 00 00 01 48 8B D9 0F 29 B4 24 80 00 00 00 0F 28 F1 F3 0F 11 B1 58 02 00 00", false },
    { "AcSetVolume",          "40 53 48 81 EC 90 00 00 00 F6 81 8A 00 00 00 01 48 8B D9 0F 29 B4 24 80 00 00 00 0F 28 F1 F3 0F 11 B1 38 02 00 00", false },
    // RANGE MARKER only: UAnimNotify_PlaySoundRecorded::PlaySound  Epic 0x3406cd0 / Steam 0x33cdb90
    { "NotifyPlaySound",      "4C 8B DC 53 48 81 EC 90 00 00 00 F6 41 48 01 48 8B D9 F2 0F 10 05 ?? ?? ?? ?? 8B 05 ?? ?? ?? ??", false },
    // FName::FName(const ANSICHAR*, EFindName)   Epic 0x132d4e0 / Steam 0x12ee7a0
    { "FNameCtor",            "48 89 5C 24 08 57 48 83 EC 30 41 8B F8 4C 8B CA 48 8B D9 48 85 D2 ?? ?? 48 C7 C0 FF FF FF FF 90", false },
    // HOOK TARGET: ASkaterCharacter::OnReplayModeChanged  Epic 0xffaa40 / Steam 0xfba870.
    // The replay editor broadcasts a mode change to EVERY subscribed skater, and each one re-parents a
    // component of its own -- `this->[0xa68]->AttachToComponent(<manager>->RootComponent | this->[0xa50])`.
    // On a PROXY one of those pointers is null, so opening the editor with a second skater in the world
    // is a hard AV at +0xc0 inside USceneComponent::AttachToComponent. The guard makes proxies ignore
    // the broadcast, which is also the correct behaviour -- a wire-driven skater is not part of your
    // replay. The derived handler TAIL-JUMPS into ASkaterCharacterBase::OnReplayModeChanged, so one
    // guard covers both halves.
    { "SkaterReplayMode",     "48 89 5C 24 08 57 48 83 EC 20 33 C0 0F B6 FA 48 89 44 24 40 48 8B D9 80 FA 02 ?? ?? 48 8B 0D ?? ?? ?? ??", false },
    // USoundBase::GetConcurrencyHandles  Epic 0x2fc8970 / Steam 0x2f8b450 -- see game_syms.h. Used to
    // raise MaxCount on whatever concurrency a rolling cue actually uses: the stock assets are built
    // for ONE skater, so a second one steals the first's loop instead of playing alongside it.
    { "GetConcHandles",       "48 89 5C 24 18 48 89 74 24 20 55 57 41 56 48 8D 6C 24 B9 48 81 EC 90 00 00 00 48 8B DA 48 8B F1 E8 ?? ?? ?? ?? 48 8B F8 48 83 B8 18 01 00 00 00", false },
    // ASessionReplayManager::GetInstance  Epic 0x10fa110 / Steam 0x10ba500 -- the route to the replay
    // camera: instance -> _replayInputController (+0x280) -> _replayCamera (+0x260).
    { "ReplayMgrInstance",    "40 53 48 83 EC 20 48 8B 1D ?? ?? ?? ?? 48 85 DB ?? ?? E8 ?? ?? ?? ?? 48 8B 4B 10 48 83 C0 30 48 63 50 08 3B 51 38 ?? ??", false },
    // AReplayManager::SaveReplay  Epic 0x340b9d0 / Steam 0x33d2890 -- the peer sidecar is written
    // after it. LoadReplayInternal  Epic 0x3401c70 / Steam 0x33c8b30 -- and read after this.
    // GetReplayFilename  Epic 0x33fbc80 / Steam 0x33c2b40 -- names the file both of them use.
    { "ReplaySave",           "48 89 54 24 10 55 57 41 57 48 8D AC 24 80 FE FF FF 48 81 EC 80 02 00 00 83 7A 08 01 48 8B FA 4C 8B F9 ?? ??", false },
    { "ReplayLoadInt",        "40 55 53 41 54 41 56 41 57 48 8D AC 24 00 FF FF FF 48 81 EC 00 02 00 00 80 89 A9 02 00 00 08 45 33 E4 48 8B 81 78 02 00 00", false },
    { "ReplayFilename",       "40 57 48 83 EC 30 48 89 5C 24 40 48 8B F9 33 DB 4C 89 74 24 58 48 89 19 4C 8B F2 48 89 59 08 41 83 78 08 01", false },
    // AReplayCamera::SetCameraType  Epic 0x340c080 / Steam 0x33d2f40.
    { "ReplayCamSetType",     "40 53 48 83 EC 70 F6 81 D4 08 00 00 01 48 8B D9 0F 84 ?? ?? ?? ?? 48 89 BC 24 80 00 00 00", false },
    // HOOK TARGET: UCameraReplayComponent::Replaying  Epic 0x340a090 / Steam 0x33d0f50.
    // Clamped, not replaced -- see game_syms.h for why the game reads past its own array.
    { "CamReplaying",         "48 8B C4 53 48 81 EC D0 00 00 00 83 79 50 02 48 8B D9 0F 8C ?? ?? ?? ?? 4C 8B 51 48", false },
    // HOOK TARGET: the derived float-track Replaying override  Epic 0x1158a80 / Steam 0x1118f50.
    // It calls the base above FIRST (which the CamReplaying clamp protects), then lerps ITS OWN
    // float array with its own UNCLAMPED index copies -- count at [this+0xa0], data [this+0x98] --
    // so a track shorter than the manager timeline (a peer who joined after recording began) reads
    // past the allocation. Clamped by the same guard shape as the base.
    { "FloatTrackReplaying",  "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 40 0F 29 74 24 30 48 8B D9 F3 0F 10 74 24 70 49 63 F9 48 63 F2 44 8B CF 8B D6 F3 0F 11 74 24 20 E8 ?? ?? ?? ?? 83 BB A0 00 00 00 02", false },
    // HOOK TARGET: USkeletalMeshComponent::FinalizeBoneTransform  Epic 0x2b58280 / Steam 0x2b1aac0.
    // THE POSE SEAM. Its very first act is the buffer flip (USkinnedMeshComponent::FinalizeBoneTransform
    // -> FlipEditableSpaceBases), so at PRE-hook time the EDITABLE component-space array holds this
    // frame's finished pose and is about to be published. Overwriting it there is the last honest
    // moment to replace a proxy's pose -- the same "be the last writer before the consumer runs" rule
    // as the anim post-pass. PostAnimEvaluation is NOT the seam: it COPIES the evaluated pose into
    // BoneSpaceTransforms and only then fills component space, so anything written before it is simply
    // overwritten.
    { "MeshFinalizeBones",    "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? 48 8D 8B 20 0B 00 00", false },
    // --- THE GAME'S OWN PAUSE MENU, all sigmake-verified 1-hit in BOTH exes.
    // See game_syms.h for why CreatePageItems is the injection point and why the confirm is hooked at
    // the PAGE level rather than at UPauseMenuPageContainer.
    // UMenuPage::CreatePageItems        Epic 0x1071150 / Steam 0x10314d0
    { "MenuCreateItems",      "48 8B C4 44 88 40 18 55 41 55 41 57 48 8D 68 A1 48 81 EC C0 00 00 00 48 83 B9 D0 02 00 00 00", false },
    // UMenuPage::OnSelectionConfirmed   Epic 0x1090c80 / Steam 0x1051000
    // (23 bytes covers all but the tail `jmp Broadcast` of a 32-byte function -- the two displacements
    // in it, _activePageDefinition +0x298 and the delegate +0x3b0, ARE its identity.)
    { "MenuSelConfirmed",     "F6 81 B0 02 00 00 01 ?? ?? 48 8B 81 98 02 00 00 48 81 C1 B0 03 00 00", false },
    // UMenuPageContainer::HandlePageBackAction  Epic 0x1076df0 / Steam 0x1037170 -- the B button.
    // 76 bytes because it has a BYTE TWIN: HandlePageResetSettingsAction (Epic 0x1077cb0) is the same
    // "look this page up in the event-handler map, ask the handler, otherwise act" body and is
    // identical for its first 72 bytes. The first real divergence is the `je` at +0x48, which this
    // one encodes short (74) and the twin near (0F 84) -- so the sig has to reach that opcode, and
    // shortening it makes the mod hook the reset-settings action instead.
    { "MenuBackAction",       "48 89 5C 24 18 48 89 74 24 20 48 89 54 24 10 57 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 F0 00 00 00 48 8B 5A 30 48 8B F9 8B 81 20 03 00 00 48 8B F3 48 C1 EE 20 48 89 5C 24 20 3B 81 4C 03 00 00 ?? ?? 8B CB", false },
    // UMenuPage::RefreshItemsPanel      Epic 0x1096b70 / Steam 0x1056ef0
    { "MenuRefreshItems",     "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B 8B D0 02 00 00 48 8B 01", false },
    // UMenuPage::SetTitle               Epic 0x109ab60 / Steam 0x105aee0
    { "MenuSetTitle",         "40 53 48 83 EC 40 48 83 B9 D8 02 00 00 00 48 8D 5A 08 ?? ?? 48 8B 02 48 89 44 24 20", false },
    // UMenuPage::SetSelectedIndex       Epic 0x1099eb0 / Steam 0x105a230
    { "MenuSetSelIndex",      "85 D2 0F 88 ?? ?? ?? ?? 48 89 5C 24 10 48 89 6C 24 18 56 48 81 EC D0 00 00 00 8B 81 A8 02 00 00", false },
    // The VALUE-CHANGE funnels, the exact twins of OnSelectionConfirmed one row above: same
    // (page, params) shape, same "stamp the active definition then Broadcast" body, different
    // delegate offset (+0x380 / +0x398 vs +0x3b0) -- which is the identity, so it stays in the sig.
    // UMenuPage::OnMultiOptionItemSelectionChanged  Epic 0x10822e0 / Steam 0x1042660
    { "MenuMultiChanged",     "40 53 48 83 EC 20 F6 81 B0 02 00 00 01 48 8B D9 ?? ?? 48 8B 81 98 02 00 00", false },
    // UMenuPage::OnProgressBarValueChanged         Epic 0x1090c50 / Steam 0x1050fd0
    { "MenuProgressChanged",  "F6 81 B0 02 00 00 01 ?? ?? 48 8B 81 98 02 00 00 48 81 C1 98 03 00 00 48 89 02", false },
    // UMenuPage::UMenuPageItem::ProgressBarSetPercent  Epic 0x1096330 / Steam 0x10566b0.
    // The float is a NORMALISED 0..1 fraction, not the displayed number: the body clamps it to
    // [0,1] against a constant before touching the UProgressBar (+0x3b0). The displayed value comes
    // from the definition's _progressDisplayValueMinimum/Maximum, so the caller maps both ways.
    { "MenuProgressSetPct",   "48 8B C4 57 48 81 EC 10 01 00 00 F3 0F 10 15 ?? ?? ?? ?? 48 8B F9 48 8B 89 B0 03 00 00", false },
    // ASessionPlayerController::IsPauseMenuDisplayed  Epic 0xf8e7c0 / Steam 0xf4e5d0. Twelve bytes:
    // `cmp qword [rcx+0x710], 0 ; setne al`. It is the game's own answer to "is the pause menu on
    // screen", which is what makes it safe to keep refreshing a menu page from the frame pump.
    { "PauseMenuShown",       "48 83 B9 10 07 00 00 00 0F 95 C0 C3 CC CC CC CC 0F B6 81 70 01 00 00 24 01 C3", false },
    // UMenuPageItem::MultiOptionSetSelectedItemIndex  Epic 0x1078e80 / Steam 0x1039200. (this, int32)
    // -- 2 args. It BROADCASTS _onMultiOptionItemSelectionChanged (+0x278), so calling it merely to
    // display a value re-enters the mod's own change hook; the caller must guard for that.
    { "MenuMultiSetIndex",    "85 D2 0F 88 ?? ?? ?? ?? 4C 8B DC 56 48 81 EC C0 00 00 00 8B 81 D0 03 00 00", false },
    // --- THE GAME'S OWN POPUP. Session ships a TRX popup system and the controller-disconnected
    // dialog is one of its clients, so a mod message can look like the game's own rather than like
    // a mod's. UTRXPopupManager::CreatePopup  Epic 0xa80710 / Steam 0xa3ed00
    { "PopupCreate",          "48 89 5C 24 18 48 89 7C 24 20 41 56 48 83 EC 20 4C 8B 8A 88 00 00 00 33 FF 4C 8B F2 48 8B D9", false },
    // FSubsystemCollectionBase::GetSubsystemInternal  Epic 0x302a5a0 / Steam 0x2fed110. The popup
    // manager is a game-instance subsystem; this is how the game itself fetches it.
    { "GetSubsystem",         "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B DA 48 8B F9 4C 8B C2 48 83 C1 10 48 8D 54 24 30", false },
    // FTRXPopupCreationParameters::~FTRXPopupCreationParameters  Epic 0xa75870 / Steam 0xa33d80.
    // The params hold four FTexts and four delegates; CreatePopup takes them by POINTER and copies,
    // so the caller destructs its own. Leaking these would leak refcounted text every popup.
    { "PopupParamsDtor",      "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 33 FF 48 8B D9 39 B9 C8 00 00 00 ?? ?? 48 8B 89 C0 00 00 00", false },
    // CALL SITE, not a function (the MenuTextSite pattern): UTRXPopupManager::StaticClass cannot be
    // signatured -- every StaticClass in the engine is byte-identical apart from wildcarded
    // displacements. This is the head of UTRXDiscoPadManager::CreateDisconnectedPadPopup
    // (Epic 0xa7fc40 / Steam 0xa3e230) ending exactly on its `call StaticClass`, and the address is
    // decoded from that E8. The same function is the worked example the whole popup path came from.
    { "PopupClassSite",       "48 89 5C 24 10 48 89 74 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 50 FF FF FF 48 81 EC B0 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 A0 00 00 00 48 8B 01 48 8B F2 4C 8B F1 FF 90 ?? ?? ?? ?? 48 8B B8 80 01 00 00 E8 ?? ?? ?? ??", false },
    // --- THE VERSION TAG. See version_tag.h for why two of these are RANGE MARKERS.
    // USessionGameInstance::GetGameVersion             Epic 0x11807b0 / Steam 0x1140ed0 -- HOOKED
    { "GameVersion",          "40 53 48 83 EC 40 48 8B 0D ?? ?? ?? ?? 33 C0 48 89 44 24 30 48 8B DA 48 89 44 24 38", false },
    // RANGE MARKER: ASessionPlayerController::CreateIntroUI   Epic 0xf84090 / Steam 0xf43ea0
    { "IntroUiRange",         "48 89 5C 24 18 56 48 83 EC 50 48 83 B9 70 06 00 00 00 48 8B F2 48 8B D9 0F 85 ?? ?? ?? ??", false },
    // RANGE MARKER: UPauseMenuPageContainer::NativeOnInitialized  Epic 0x107a8a0 / Steam 0x103ac20
    { "PauseInitRange",       "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 50 48 8B F9 E8 ?? ?? ?? ??", false },
    // FMemory::Malloc  Epic 0x123e750 / Steam 0x11ff180   /   FMemory::Free  Epic 0x1231ff0 / Steam 0x11f29d0
    { "MemMalloc",            "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 8B DA 48 8B 0D ?? ?? ?? ?? 48 85 C9 ?? ??", false },
    { "MemFree",              "48 85 C9 ?? ?? 53 48 83 EC 20 48 8B D9 48 8B 0D ?? ?? ?? ?? 48 85 C9 ?? ?? E8 ?? ?? ?? ??", false },
    // NOT A FUNCTION START -- a CALL SITE. This is 61 bytes of
    // `FCustomizationMenuPageEventHandler::OnPageMultiOptionItemAutoGenerated` ending exactly on its
    // `call FText::FromName`, because FromName's own body cannot be sig'd (it is byte-identical to
    // FPackageName::GetShortName -- 2 hits in both exes at ANY length). The bind block decodes the
    // trailing E8's displacement to get the real address; verified from disk to land on Epic 0x126d3f0
    // and Steam 0x122ded0.  Site: Epic 0x108949b / Steam 0x104981b.
    { "MenuTextSite",         "49 8B CD E8 ?? ?? ?? ?? 48 8B C8 49 8D 56 08 E8 ?? ?? ?? ?? 48 85 C0 ?? ?? 0F B6 90 B0 00 00 00 48 8B 4D D7 E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 49 8B D6 48 8D 4D 0F E8 ?? ?? ?? ??", false },
    // --- THE FLOATING PLAYER NAMES. Both optional: without them no nameplate is ever drawn.
    // APlayerController::ProjectWorldLocationToScreenWithDistance  Epic 0x2ed3c00 / Steam 0x2e966e0
    { "ProjectToScreen",      "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 81 EC 20 01 00 00 48 8B 99 98 02 00 00 41 0F B6 F1 49 8B E8 48 8B FA", false },
    // APlayerController::GetViewportSize                           Epic 0x2ecd8a0 / Steam 0x2e90380
    { "GetViewportSize",      "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 33 C0 49 8B F8 89 02 48 8B F2 41 89 00 48 8B 99 98 02 00 00", false },
    // --- BOARD BREAKAGE. Both optional: without them a peer's break simply does not show.
    // ASkateboardEx::BreakBoard_Internal  Epic 0xf81580 / Steam 0xf41390 (sigmake)
    { "BreakBoardInternal",   "48 89 5C 24 18 88 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC C0 00 00 00 41 0F B6 F8 0F B6 F2 4C 8B F1", false },
    // ASkateboardEx::RebuildBrokenBoard   Epic 0xf965b0 / Steam 0xf563c0 (sigmake): keeps the
    // _currentBrokenBoardState displacement 0x3f1 concrete -- it IS the identity of the gate it opens with.
    { "RebuildBrokenBoard",   "44 88 44 24 18 88 54 24 10 48 89 4C 24 08 55 41 54 41 57 48 8D 6C 24 B9 48 81 EC B0 00 00 00 80 B9 F1 03 00 00 00 45 0F B6 E0", false },
    // --- CALL SITE, not a function (the MenuTextSite pattern): the Emplace call inside
    // ACharacterCustomization::SetProfileItem, whose E8 targets TMapBase<int,
    // FCustomizationProfileItem>::Emplace. The Emplace BODY cannot be sig'd -- 7+ template
    // instantiations are byte-twins once the helper rel32s are wildcarded. The site also proves the
    // ABI on its face: rcx = &map, rdx = &int32 key (rsp+0x30), r8 = &16-byte item (rsp+0x38).
    // Site: Epic 0x1034237 / Steam 0xff4497; target Epic 0x7dbb60 / Steam 0x895eb0.
    { "ProfileEmplaceSite",   "4C 8D 97 E0 02 00 00 49 8B 4F 18 48 89 4C 24 38 4C 8D 44 24 38 49 8B CA 44 88 6C 24 40 48 8D 54 24 30 44 89 64 24 44 E8 ?? ?? ?? ??", false },
    // HOOK TARGET: ASkaterCharacter::PopulateMarkerInfo  Epic 0xffe090 / Steam 0xfbdec0 (sigmake).
    // Keeps the -0x4f0 sub-object displacement concrete. See the Syms field comment for the guard.
    { "PopulateMarkerInfo",   "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 40 C6 02 01 48 8B DA 48 8B 81 10 FB FF FF 48 8B F9 48 85 C0 ?? ?? 0F B6 88 20 0E 00 00", false },
    // --- THE OBJECT DROPPER. All optional: without them dropped-object sync announces itself off.
    // The first two are DATA-REFERENCE SITES, not symbols we call: both are three-instruction
    // accessors whose whole body is a read of the static `AObjectDropperManager::_instance`, and the
    // bind block decodes each one's RIP displacement to get the global's address.
    // Deliberate exception to "never wildcard a displacement": the RIP disp is precisely the field
    // that differs between the two exes (Epic 0x3cca559 / Steam its own), so it MUST be wildcarded --
    // identity comes from the member displacements left concrete, 0x490 and 0x220, which are also the
    // two offsets the decode corroborates. Two independent sites are used rather than one because
    // they must agree: a decode that lands somewhere else is a mis-sig, and silence is not an option.
    // AObjectDropperManager::IsActive           Epic 0x10be780 / Steam 0x107eb70 (sigmake)
    { "DropperActiveSite",    "48 8B 05 ?? ?? ?? ?? 48 85 C0 ?? ?? C3 80 B8 90 04 00 00 00 0F 95 C0 C3", false },
    // AObjectDropperManager::GetObjectsDatabase Epic 0x10b8620 / Steam 0x1078a10 (sigmake)
    { "DropperDbSite",        "48 8B 05 ?? ?? ?? ?? 48 85 C0 ?? ?? C3 48 8B 80 20 02 00 00 C3", false },
    // UObjectDropperObjectsDatabase::GetObjectInformationByID  Epic 0x10b83a0 / Steam 0x1078790
    { "DropperObjInfoById",   "48 89 5C 24 20 48 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 30 48 8B DA 4C 8B E9 33 D2 89 54 24 70 39 51 38", false },
    // AObjectDropperManager::GetObjectDropperObjectComponent  Epic 0x10b80a0 / Steam 0x1078490
    { "DropperPickableOf",    "40 53 48 83 EC 20 48 8B D9 48 85 C9 ?? ?? E8 ?? ?? ?? ?? 48 8B D0 48 8B CB E8 ?? ?? ?? ?? 48 8B D8 48 85 C0 ?? ?? E8 ?? ?? ?? ??", false },
    // HOOK TARGETS, never called: the map-default seam. See the typedef comments.
    // UObjectDropperPersistentHandler::Load  Epic 0x10bf6c0 / Steam 0x107fab0 (sigmake)
    { "DropperLoad",          "4C 8B DC 55 57 41 57 49 8D AB B8 FE FF FF 48 81 EC 30 02 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 00 01 00 00", false },
    // UObjectDropperPersistentHandler::Save  Epic 0x10d2030 / Steam 0x1092420 (sigmake)
    { "DropperSave",          "4C 8B DC 55 56 41 56 49 8D 6B A1 48 81 EC B0 00 00 00 48 83 79 40 00 44 0F B6 F2 48 8B F1 0F 84 ?? ?? ?? ??", false },
    // AActor::SetActorLocation              Epic 0x29cdde0 / Steam 0x29906d0 (sigmake). Keeps the
    // RootComponent (+0x130) and ComponentToWorld (+0x1d0) displacements concrete -- they ARE the
    // identity of the function, and they corroborate off::kActorRootComp / kCompPos.
    { "ActorSetLocation",     "48 81 EC F8 00 00 00 48 8B 89 30 01 00 00 48 85 C9 0F 84 ?? ?? ?? ?? 0F 10 99 D0 01 00 00 F3 0F 10 02", false },
    // AActor::Destroy  Epic 0x29b7a70 / Steam 0x297a350 (sigmake)
    { "ActorDestroy",         "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 33 F6 41 0F B6 E8", false },
    // UAnimInstanceReplayComponent::RefreshCachedBones  Epic 0x3408200 / Steam 0x33cf0c0. Prologue +
    // the _skeletalMeshComp null test (+0x168) + the lea of _updatedBones (+0x108); the two field
    // displacements are the identity. Unique in both exes (sigmake).
    { "ReplayRefreshBones",   "41 56 48 83 EC 60 48 83 B9 68 01 00 00 00 4C 8B F1 0F 84 ?? ?? ?? ?? 48 89 5C 24 70 48 81 C1 08 01 00 00", false },
    // ASkaterCharacterBase::SetIsPhysicalAnimationEnabled (Epic 0x1004c40 / Steam 0xfc4a70, sigmake).
    // The +0x8c0 virtual call is the gate the setter early-outs on; the +0x711 store (and 0xef / shl 4
    // / or) is the physAnim bit it writes -- the tail displacement 11 07 00 00 is the identity.
    { "SetPhysAnimEnabled",   "48 89 5C 24 08 57 48 83 EC 20 48 8B 01 0F B6 FA 48 8B D9 FF 90 ?? ?? ?? ?? 40 3A C7 ?? ?? 44 0F B6 83 11 07 00 00", false },
    // ---- proximity voice (voice_audio.cpp). All sigmake, unique in both exes.
    // StaticConstructObject_Internal (Epic 0x152fef0 / Steam 0x14f1160): 40 bytes matched three
    // big-frame prologues; the reads of the params struct (Class [rcx], Outer [rcx+8], SetFlags
    // [rcx+18], Template [rcx+28]) are the identity.
    { "StaticConstructObject", "48 89 5C 24 10 48 89 74 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 50 FF FF FF 48 81 EC B0 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 A8 00 00 00 48 8B 39 4C 8D 25 ?? ?? ?? ?? 4C 8B 79 08 48 8B D9 8B 71 18 4C 8B 71 28", false },
    // USoundWaveProcedural::GeneratePCMData (Epic 0x2fc81f0 / Steam 0x2f8acd0) -- resolved for its
    // ADDRESS: the wave's vtable slot holding it is what gets rerouted. The bReset cmpxchg at +0x398
    // and the AudioBuffer lea at +0x388 are the identity.
    { "SoundGeneratePCM",      "48 89 54 24 10 53 56 57 41 55 41 56 48 83 EC 50 33 DB 48 8D B1 88 03 00 00 33 C0 45 8B E8 4C 8B F2 48 8B F9 F0 0F B1 99 98 03 00 00", false },
    // UGameplayStatics::SpawnSoundAttached (Epic 0x2c5c220 / Steam 0x2c1ea00)
    { "SpawnSoundAttached",    "4C 8B DC 4D 89 43 18 55 53 56 57 41 54 41 56 48 8D 6C 24 98 48 81 EC 68 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 30", false },
    // UAudioComponent::Stop / Play / SetVolumeMultiplier (Epic 0x2af3020 / 0x2aed420 / 0x2af28e0)
    { "AudioStop",             "40 53 48 83 EC 20 F6 81 8A 00 00 00 01 48 8B D9 ?? ?? E8 ?? ?? ?? ?? 48 85 C0 ?? ?? 48 8B 93 D0 07 00 00 48 8B C8 80 A3 8A 00 00 00 FE", false },
    { "AudioPlay",             "48 89 5C 24 08 48 89 7C 24 10 55 48 8B EC 48 81 EC 80 00 00 00 33 C0 F3 0F 11 4D A0 BF FF FF FF FF 48 89 45 B0 48 8D 55 A0", false },
    { "AudioSetVolume",        "40 53 48 81 EC 90 00 00 00 F6 81 8A 00 00 00 01 48 8B D9 0F 29 B4 24 80 00 00 00 0F 28 F1 F3 0F 11 B1 38 02 00 00 C7 81 34 02 00 00 00 00 80 3F", false },
    // --- BOARD WEAR. Optional: without them a peer's board simply keeps the look it was dressed with.
    // ACharacterCustomization::GetMaterialParameterNamesFromContactPart  Epic 0x1027170 / Steam 0xfe72e0
    // SHORT on purpose (24 B): past that the two builds diverge on a displacement sigmake does not
    // wildcard, and a longer pattern matched Epic and NOTHING on Steam. Verified unique in both.
    { "MatParamNames",         "33 C0 4C 8B C1 48 89 01 48 89 41 08 48 89 41 10 0F B6 C2 83 F8 0E ?? ??", false },
    // UMaterialInstanceDynamic::SetScalarParameterValue                  Epic 0x2d5ee20 / Steam 0x2d21690
    { "SetScalarParam",        "48 83 EC 38 48 89 54 24 20 48 8D 54 24 20 C6 44 24 28 02 C7 44 24 2C FF FF FF FF E8 ?? ?? ?? ?? 48 83 C4 38 C3 CC CC CC", false },
    // ASkateboardEx::RefreshVisuals                                      Epic 0xf96f80 / Steam 0xf56d90
    // The board's OWN visual rebuild. It is what builds _customizationItemContactPartsRef (+0x6e0),
    // the contact-part -> dynamic-material table the two calls above write through -- and a proxy
    // never runs it on its own, which is why a peer's board had no materials to scuff at all.
    { "BoardRefreshVisuals",   "40 57 48 83 EC 20 48 8B 3D ?? ?? ?? ?? 48 85 FF ?? ?? 48 89 5C 24 30 48 8D 99 80 02 00 00 48 8B 03 48 8B CB FF 90 F8 00 00 00", false },
    // ASkaterCharacterBase::SetTrick                                       Epic 0x1006d90 / Steam 0xfc6bc0
    // HOOKED (trick_pulse.cpp), never called: the owner's flick, counted for the wire.
    { "SetTrick",              "48 8B C4 53 56 48 81 EC 98 00 00 00 F6 81 10 07 00 00 04 48 8B F2 0F 29 70 D8 48 8B D9 0F 29 78 C8 0F 28 F2 0F 28 FB 0F 85 ?? ?? ?? ??", false },
    // ASkaterCharacterBase::BroadcastDisablePhysicalAnimation / ...Enable...    Epic 0xfec390 / Steam 0xfac1c0
    // HOOKED (pa_state.cpp), never called: the owner's body-physics lifecycle, counted for the wire.
    { "BcastPaDisable",        "48 89 5C 24 10 57 48 83 EC 20 48 83 B9 40 05 00 00 00 48 8B F9 ?? ?? 48 8B 01 48 89 74 24 30 FF 90 ?? ?? ?? ?? 48 8B B0 80 01 00 00", false },
    { "BcastPaEnable",         "40 55 53 48 8D 6C 24 B1 48 81 EC C8 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 27 48 8B 01 48 8B D9 FF 90 ?? ?? ?? ??", false },
    // USkaterAnimInstance::GetGrindBlendSpace                              Epic 0xf58450 / Steam 0xf18260
    // USkaterMovementComponent::IsFacingMoveDirection(const FVector&)      Epic 0xff7ed0 / Steam 0xfb7d00
    // HOOKED (grind_anim.cpp), never called: the grind pose's choice of mirror + stance, answered with
    // the OWNER's facing for a proxy (the proxy board's velocity is the drive's, not theirs).
    { "GrindBlendSpace",       "48 89 6C 24 20 57 41 54 41 56 48 83 EC 20 4C 8D B1 08 06 00 00 48 8B E9 49 8B 0E E8 ?? ?? ?? ??", false },
    { "IsFacingMoveDir",       "48 89 5C 24 08 57 48 83 EC 40 48 8B 81 28 0B 00 00 48 8B FA 48 8B D9 48 85 C0 0F 84 ?? ?? ?? ??", false },
    // UTransitMapWidget::SetOpenTransitMap                              Epic 0x1192890 / Steam 0x1153070
    // HOOKED (custom_maps.cpp), never called: the Select Map screen opening, where the custom maps
    // are added to its data. Optional: without it they simply do not appear.
    // UWorld::GetAudioDeviceRaw  Epic 0x30b0380 / Steam 0x3072ef0 (sigmake) -- the world's FAudioDevice, for
    // the voice-budget sample in audio.cpp (measurement only).
    { "WorldAudioDevice",      "40 53 48 83 EC 20 48 8D 99 60 01 00 00 48 8B CB E8 ?? ?? ?? ?? 84 C0 ?? ?? 48 8B CB 48 83 C4 20 5B E9 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ??", false },
    // FAudioDevice::GetMaxChannels  Epic 0x2a817c0 / Steam 0x2a44000 (sigmake) -- the EFFECTIVE voice limit:
    // MaxChannels, or the au.SetAudioChannelCount override when set, x the scale, capped at MaxSources.
    { "AudioGetMaxChannels",   "40 53 48 83 EC 30 0F 29 74 24 20 48 8B D9 E8 ?? ?? ?? ?? 84 C0 ?? ?? F3 0F 10 B3 9C 00 00 00 ?? ?? F3 0F 10 B3 A0 00 00 00", false },
    { "TransitOpenMap",        "48 8B C4 55 56 48 8B EC 48 83 EC 78 48 89 58 10 48 89 78 18 48 8B F9 48 8B 0D ?? ?? ?? ?? 4C 89 68 E8", false },
    // DATA-REFERENCE SITES for the static ATransitManager::_instance (Epic 0x4d89830) -- what the pause
    // menu's Select Map reads, and does nothing when it is null (see custom_maps.cpp). Decoded like the
    // dropper singleton: RIP displacements wildcarded, both must agree.
    // ATransitManager::BeginPlay (Epic 0x1173de0 / Steam 0x1134500): `mov [rip+disp],rbx` at +0x1d.
    { "TransitInstSetSite",    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB 48 89 1D ?? ?? ?? ?? E8 ?? ?? ?? ?? 8B 83 28 02 00 00", false },
    // ATransitManager::EndPlay (site Epic 0x117a7c7 / Steam 0x113aee7): `mov qword [rip+disp],0` at +0x16.
    { "TransitInstClearSite",  "48 8D 8B C0 05 00 00 48 8B D7 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 C7 05 ?? ?? ?? ?? 00 00 00 00 48 8B 01 FF 90 D0 01 00 00", false },
    // UActorComponent::DestroyComponent(bool bPromoteChildren)          Epic 0x2ae3280 / Steam 0x2aa5ac0
    // A proxy's looping sounds are spawned with bAutoDestroy off (they are updated while they play),
    // so stopping one left the component attached to the actor for the life of the world: one more
    // scene component per loop start, every one moved with the proxy every frame. Optional: without
    // it the leak is back, nothing else changes.
    { "CompDestroy",           "40 57 48 83 EC 40 0F B6 81 8B 00 00 00 48 8B F9 A8 02 0F 85 ?? ?? ?? ?? 0C 02 48 89 6C 24 60 4C 89 6C 24 30", false },
    // ---- UMG, for showing a game-native panel of our own (ui/nacon_panel.cpp). All five verified
    // UNIQUE in BOTH the Epic and Steam builds with tools/sigmake.py.
    { "WidgetCreate",          "48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 20 49 8B E8 48 8B DA 48 8B F1 48 85 D2", false },
    { "WidgetAddToViewport",   "48 8B 01 44 8B C2 33 D2 48 FF A0 ?? ?? ?? ?? CC 45 33 C0 41 8B D0 38 91 79 05 00 00 48 0F 45 D1", false },
    { "WidgetTreeFind",        "48 83 EC 48 48 8B 49 28 48 8D 44 24 50 48 C7 44 24 50 00 00 00 00 48 89 54 24 30 48 89 44 24 38", false },
    { "TextBlockSetText",      "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 50 48 8B F1 48 8B EA 48 81 C1 28 01 00 00 E8 ?? ?? ?? ??", false },
    // FText::ToString: Rebuild(), then ITextData::GetDisplayString at vtable+0x10.
    // Steam 0x1245020, verified from UKismetTextLibrary::Conv_TextToString's consumer.
    { "TextToString", "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B 0B 48 8B 01 48 83 C4 20 5B 48 FF 60 10", false },
    { "WidgetRemoveFromParent","40 57 48 83 EC 30 8B 41 08 48 8B F9 C1 E8 0F A8 01 0F 85 ?? ?? ?? ?? 48 83 B9 38 02 00 00 00 48 89 5C 24 40", false },
    { "WidgetSetPosInVp",      "40 57 48 83 EC 20 48 89 54 24 30 48 8B F9 45 84 C0 ?? ?? E8 ?? ?? ?? ?? F3 0F 10 0D ?? ?? ?? ??", false },
    { "WidgetSetSizeInVp",     "48 83 EC 28 48 89 54 24 30 0F 57 DB F3 0F 10 54 24 30 0F 2E 91 28 02 00 00 F3 0F 10 4C 24 34 ?? ??", false },
    { "WidgetSetAlignInVp",    "48 83 EC 28 66 48 0F 6E CA 0F 2E 89 30 02 00 00 F2 0F 11 4C 24 30 ?? ?? F3 0F 10 44 24 34 0F 2E 81 34 02 00 00", false },
    { "WidgetSetVisibility",   "40 53 48 83 EC 50 0F B6 DA 48 8D 54 24 20 88 99 C3 00 00 00 E8 ?? ?? ?? ?? 4C 8B 44 24 20 4D 85 C0", false },
    { "SlotSetSize",           "48 83 EC 58 48 8B 41 68 48 89 54 24 60 F3 0F 10 44 24 60 F3 0F 10 4C 24 64 F3 0F 11 41 40 F3 0F 11 49 44", false },
    { "SlotSetAnchors",        "48 83 EC 58 0F 10 02 0F 11 41 48 48 8B 49 68 48 85 C9 0F 84 ?? ?? ?? ?? 33 C0 48 89 5C 24 50 48 8D 51 48", false },
    { "TextSetAutoWrap",       "48 83 EC 48 0F B6 81 0D 01 00 00 24 FE 0A C2 88 81 0D 01 00 00 48 8B 89 98 02 00 00 48 85 C9 ?? ??", false },
    { "TextSyncProperties",    "48 8B C4 55 53 57 41 55 48 8D A8 58 FE FF FF 48 81 EC 88 02 00 00 48 89 70 18 48 8B D9 4C 89 60 D8", false },
    { "ScaleBoxSetStretch",    "88 91 20 01 00 00 48 8B 89 30 01 00 00 48 85 C9 0F 85 ?? ?? ?? ?? C3 CC", false },
    { "SlotSetPosition",       "48 83 EC 58 48 8B 41 68 48 89 54 24 60 F3 0F 10 44 24 60 F3 0F 10 4C 24 64 F3 0F 11 41 38 F3 0F 11 49 3C", false },
    // float UWidgetLayoutLibrary::GetViewportScale(UObject*) -- the DPI scale, returned in xmm0.
    // Pixels divided by it are SLATE units, which is the space a widget is positioned and a font
    // is sized in. SessionTweaks' prompt bar has relied on this same signature since it shipped.
    // UBackgroundBlur::SetBlurStrength(float) / ::SetBlurRadius(int32). WRITING THE PROPERTY IS
    // NOT ENOUGH: both of these store the value and then push it into the live SBackgroundBlur
    // through MyBackgroundBlur (+0x1c8), and there is no SynchronizeProperties to do it later
    // the way a text block has. A blur realised at strength 0 stays at 0 for ever otherwise.
    // bool UUserWidget::AddToPlayerScreen(int32 ZOrder). NOT the same layer as AddToViewport:
    // SGameLayerManager slots the per-player canvas AFTER the viewport overlay, so a widget added
    // this way draws ABOVE everything AddToViewport put down, whatever its z-order. That is what
    // the chat needs to sit over the game's own pause menu.
    { "WidgetAddToPlayer",     "48 89 5C 24 10 57 48 83 EC 70 48 8B 01 8B FA 48 8B D9 FF 90 ?? ?? ?? ??", false },
    { "BlurSetStrength",       "48 83 EC 48 F3 0F 11 89 34 01 00 00 48 8B 89 C8 01 00 00 48 85 C9", false },
    { "BlurSetRadius",         "48 83 EC 58 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 40 89 91 3C 01 00 00", false },
    { "ViewportScale",         "40 53 48 83 EC 30 8B 15 ?? ?? ?? ?? 48 8B D9 65 48 8B 04 25 58 00 00 00 B9 08 01 00 00 48 8B 04 D0 8B 04 01 39 05 ?? ?? ?? ?? 0F 8F ?? ?? ?? ??", false },
    // UWidget::SetIsEnabled                                              Epic 0x27b7a20 / Steam 0x2779db0
    // Greys a menu row and refuses its input -- how "Teleport to them" says no when there is nowhere
    // to go. Optional: without it the row still declines in its status text.
    { "WidgetSetEnabled",      "40 53 48 83 EC 60 44 0F B6 81 B4 00 00 00 0F B6 C2 41 80 E0 FB C0 E0 02 44 0A C0 4C 89 AC 24 88 00 00 00", false },
    // --- PEER BODY TRIM (peer_bodies.cpp). All optional: without them a peer keeps the whole
    // simulated asset, which is what shipped before.
    // FBodyInstance::SetInstanceSimulatePhysics       Epic 0x2e57d00 / Steam 0x2e1a760
    { "BodySetSimulate",       "4C 8B DC 55 53 49 8D 6B A1 48 81 EC A8 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 27 4D 89 63 20 48 8B D9 4D 89 6B E8", false },
    // FBodyInstance::SetResponseToChannel             Epic 0x2e58450 / Steam 0x2e1aeb0
    { "BodySetResponse",       "40 53 48 83 EC 20 48 8B D9 48 83 C1 78 E8 ?? ?? ?? ?? 84 C0 ?? ?? 48 8B 05 ?? ?? ?? ?? 48 8D 4C 24 30 33 D2 48 89 43 6C", false },
    // FBodyInstance::UpdatePhysicsFilterData          Epic 0x2e5d730 / Steam 0x2e20190
    { "BodyUpdateFilter",      "40 53 48 83 EC 30 48 8B 81 F0 00 00 00 48 8B D9 48 85 C0 ?? ?? 66 66 66 0F 1F 84 00 00 00 00 00 48 8B D8 48 8B 80 F0 00 00 00", false },
    // FPhysicsCommand_PhysX::ExecuteWrite             Epic 0x2e99e80 / Steam 0x2e5c960
    // The FF 90 58 03 00 00 near the end is call [rax+0x358] = the scene's lockWrite, and it is
    // deliberately NOT wildcarded: the read twin is byte-identical up to that one displacement.
    { "PhysExecuteWrite",      "48 89 5C 24 10 57 48 83 EC 20 48 8B F9 48 8B DA 48 8B 09 48 85 C9 ?? ?? 48 8B 01 48 89 74 24 30 ?? ?? ?? 48 8B F0 48 85 C0 ?? ?? 48 8B 00 45 33 C0 33 D2 48 8B CE FF 90 58 03 00 00 48 8B 03 48 8B D7 48 8B 4B 08", false },
    // FPhysicsInterface_PhysX::SetSolverPositionIterationCount_AssumesLocked  Epic 0x2ea5000 / Steam 0x2e67ae0
    { "SetSolverPosIters",     "40 57 48 83 EC 20 48 8B 01 8B FA 48 85 C0 ?? ?? 33 C9 48 89 5C 24 38 66 83 78 08 06 8B D9 48 0F 44 D8 48 85 DB ?? ?? 48 8B 03 4C 8D 44 24 30 89 4C 24 40 48 8D 54 24 40 89 4C 24 30 48 8B CB FF 90 ?? ?? ?? ?? 48 8B 03 8B D7 44 8B 44 24 30 48 8B CB", false },
    // FPhysicsInterface_PhysX::SetSolverVelocityIterationCount_AssumesLocked  Epic 0x2ea5070 / Steam 0x2e67b50
    { "SetSolverVelIters",     "40 57 48 83 EC 20 48 8B 01 8B FA 48 85 C0 ?? ?? 33 C9 48 89 5C 24 38 66 83 78 08 06 8B D9 48 0F 44 D8 48 85 DB ?? ?? 48 8B 03 4C 8D 44 24 40 89 4C 24 30 48 8D 54 24 30 89 4C 24 40 48 8B CB FF 90 ?? ?? ?? ?? 48 8B 03 44 8B C7 8B 54 24 30 48 8B CB", false },
    // --- CALL SITE, not a function (the MenuTextSite pattern): 56 bytes of
    // FImgMediaFactoryModule::CanPlayUrl ending exactly on its `call FText::FromString(const FString&)`.
    // WHY A CALL SITE: FromString's body is byte-identical to FText::AsCultureInvariant (both 0x175
    // bytes, 2 hits at any length), so a body signature is a coin flip between them -- harmless here,
    // as it happens, since they do the same thing, but the decode costs nothing and is not a bet.
    // WHY THIS OVERLOAD: FromString comes in const-ref and rvalue-ref twins, and picking the rvalue
    // one by accident means the engine STEALS the buffer we pass and we double-free it. This one was
    // read from disk: it allocates and memcpys the characters (Epic 0x126d560), so it COPIES, and the
    // caller keeps ownership of its FString and frees it afterwards.
    // Site: Epic 0xe86740 / Steam 0xe45e50, verified unique in both.
    { "TextFromStringSite",    "85 C0 0F 94 C0 84 C0 0F 85 ?? ?? ?? ?? 48 83 C3 10 48 3B DF ?? ?? 4D 85 E4 0F 84 ?? ?? ?? ?? 4C 89 AC 24 50 01 00 00 48 8D 54 24 40 48 8D 4D F0 4C 89 BC 24 40 01 00 00 E8 ?? ?? ?? ??", false },
    // UImage::SetColorAndOpacity(const FLinearColor&)  Epic 0x27b4c20 / Steam 0x2776fb0 (sigmake).
    // A TINT the image is multiplied by -- how the release-notes panel darkens its own background
    // without touching the blueprint's artwork. Writing ColorAndOpacity (+0x1a0) directly would not
    // reach the live SImage, the same way WrapTextAt does not reach a live text block.
    { "ImageSetColor",         "48 83 EC 38 0F 10 02 0F 11 81 A0 01 00 00", false },
    // USizeBox::SetHeightOverride / ::SetMaxDesiredHeight  Epic 0x27b6c50, 0x27b8c10 (sigmake; unique
    // in both). The two are the same eleven bytes apart from the OVERRIDE BIT they set -- 0x02 for the
    // height, 0x20 for the max -- which is why a sig this short still tells them apart. The news
    // article's description sits in a SizeBox that caps its height to one article's worth; both are
    // raised so a long changelog uses the whole panel.
    { "SizeBoxSetHeight",      "48 83 EC 48 80 89 50 01 00 00 02", false },
    { "SizeBoxSetMaxHeight",   "48 83 EC 48 80 89 50 01 00 00 20", false },
    // float UPlayerInput::GetKeyValue(FKey) const   Epic 0x308b010 / Steam 0x304db80, unique in both.
    // HOW FAR A KEY IS HELD, asked of the ENGINE rather than of XInput. This game is played on a pad,
    // and a DualSense reports NOTHING to XInput without a translation layer -- which is why the release
    // notes could not be scrolled with a stick or a d-pad while our own reader kept reporting zero
    // (field 2026-09-20). The engine's key-state map holds every key's value whatever backend read the
    // pad, and SessionTweaks already reads the right trigger this way for the same reason.
    // The FKey is 24 bytes by pointer (FName + a TSharedPtr of details); the map looks up by NAME
    // alone, so one with null details is a whole key and the callee has nothing to release.
    { "PlayerInputKeyValue",   "40 53 48 83 EC 30 0F 29 74 24 20 48 8B DA 4C 8B C2 48 89 7C 24 48 48 8D B9 60 02 00 00 48 8B CF 48 8D 54 24 40 E8 ?? ?? ?? ??", false },
    // void UWidget::SetKeyboardFocus()  Epic 0x27b8490 / Steam 0x277a820 (sigmake; unique in both).
    // WHO GETS THE BUTTONS. A scroll box only answers the stick while it HAS focus, and whatever holds
    // focus swallows the menu's X -- so focus is HANDED BETWEEN them: to the notes while the stick is
    // moving, back to the intro screen the moment it stops.
    { "WidgetSetKeyboardFocus", "40 53 48 83 EC 40 48 8D 54 24 20 48 8B D9", false },
};
static const int kSigN = (int)(sizeof(kSigs) / sizeof(kSigs[0]));

int             SigCount()      { return kSigN; }
const SigEntry& SigAt(int i)    { return kSigs[i]; }

static Syms g_syms;
const Syms& Get() { return g_syms; }

#ifdef _WIN32
// FName -> ASCII. The FString buffer is deliberately leaked, exactly as in audio.cpp/pause_menu.cpp:
// this runs when a lobby is advertised or browsed, not per frame.
static bool fnameToAscii(const void* fnamePtr, char* out, int cap) {
    out[0] = 0;
    if (!g_syms.FNameToString || !fnamePtr) return false;
    __try {
        struct FStr { wchar_t* d; int n; int max; } fs{};
        g_syms.FNameToString(fnamePtr, &fs);
        if (!fs.d || fs.n <= 0) return false;
        int k = 0;
        for (; k < fs.n && k < cap - 1 && fs.d[k]; k++) out[k] = (char)(fs.d[k] < 128 ? fs.d[k] : '?');
        out[k] = 0;
        return k > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}
bool FNameAscii(const void* fnamePtr, char* out, int cap) {
    if (!out || cap <= 0) return false;
    return fnameToAscii(fnamePtr, out, cap);
}
bool ObjectName(const void* obj, char* out, int cap) {
    if (out && cap) out[0] = 0;
    if (!obj || !out || cap <= 0) return false;
    return fnameToAscii((const uint8_t*)obj + off::kObjNamePrivate, out, cap);
}
void* SkaterMeshOf(void* skaterActor) {
    if (!skaterActor) return nullptr;
    __try { return *(void**)((uint8_t*)skaterActor + off::kSkaterMesh); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// CACHED, because the caller polls. Resolving a name goes through FName::ToString, which allocates
// an FString this code deliberately leaks -- a one-shot habit from the lobby/audio paths, and a
// 2 Hz caller would turn it into ~190 leaked strings a second for an answer that only changes when
// the character is rebuilt. The key is (mesh, bone count): reading the count is a plain integer
// load, so the common case costs one deref and a memcpy, and a re-dress -- which produces a
// different merged mesh, and usually a different bone count -- misses the cache and re-reads.
struct BoneHashCache { void* mesh; int32_t num; int n; uint32_t hash[96]; };
static BoneHashCache g_boneCache[4];
static int g_boneCacheNext = 0;

bool SkeletonBoneName(void* meshComp, int idx, char* out, int cap) {
    if (out && cap > 0) out[0] = 0;
    if (!meshComp || !out || cap <= 0 || idx < 0) return false;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return false;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || idx >= a.num || a.num <= 0 || a.num > 4096) return false;
        return fnameToAscii(a.data + (size_t)idx * off::kMeshBoneInfoStride, out, cap);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void SkeletonDump(void* skaterActor, void (*logf)(const char*)) {
    if (!skaterActor || !logf) return;
    __try {
        // OwnedComponents is a TSet: sparse-array data at +0, Num at +8, an allocation bitmap
        // (inline up to 128 bits, else heap), 16-byte elements with the pointer at +0.
        const uint8_t* set  = (const uint8_t*)skaterActor + off::kActorOwnedComps;
        const uint8_t* data = *(const uint8_t* const*)set;
        const int num     = *(const int*)(set + 8);
        const int maxBits = *(const int*)(set + 0x2c);
        const uint32_t* bits = (maxBits <= 128) ? (const uint32_t*)(set + 0x10)
                                                : *(const uint32_t* const*)(set + 0x20);
        if (!data || !bits || num <= 0 || num > 512) { logf("[skel] dump: no components to read"); return; }
        int meshes = 0;
        for (int i = 0; i < num; i++) {
            if (!((bits[i >> 5] >> (i & 31)) & 1u)) continue;
            void* c = *(void* const*)(data + (size_t)i * 16);
            if (!c || ((uintptr_t)c & 7)) continue;
            if (!IsObjectOfClass(c, "SkinnedMeshComponent")) continue;
            meshes++;
            void* skelMesh = *(void**)((uint8_t*)c + off::kMeshSkeletalMesh);
            char comp[96] = {}, asset[128] = {};
            ObjectName(c, comp, sizeof(comp));
            if (skelMesh) ObjectName(skelMesh, asset, sizeof(asset));
            const int bones = SkeletonBoneCount(c);
            struct TArr { void* const* data; int32_t num; int32_t max; } ma{};
            if (skelMesh) memcpy(&ma, (const uint8_t*)skelMesh + off::kSkelMeshMorphTargets, sizeof(ma));
            if (!ma.data || ma.num < 0 || ma.num > 1024 || ma.max < ma.num) ma.num = 0;
            char line[512];
            snprintf(line, sizeof(line), "[skel] mesh '%s' asset '%s': %d bone(s), %d morph target(s)",
                     comp, asset[0] ? asset : "(none)", bones, ma.num);
            logf(line);
            int at = 0, n = 0;
            for (int b = 0; b < bones; b++) {
                char nm[64];
                if (!SkeletonBoneName(c, b, nm, sizeof(nm))) continue;
                if (n == 0) at = snprintf(line, sizeof(line), "[skel]   bones from %d: ", b);
                at += snprintf(line + at, sizeof(line) - (size_t)at, "%s%s", n ? ", " : "", nm);
                if (++n == 12 || at > 400) { logf(line); n = 0; at = 0; }
            }
            if (n) logf(line);
            at = 0; n = 0;
            for (int k = 0; k < ma.num; k++) {
                char nm[64];
                if (!ma.data[k] || !ObjectName(ma.data[k], nm, sizeof(nm))) continue;
                if (n == 0) at = snprintf(line, sizeof(line), "[skel]   morph targets from %d: ", k);
                at += snprintf(line + at, sizeof(line) - (size_t)at, "%s%s", n ? ", " : "", nm);
                if (++n == 12 || at > 400) { logf(line); n = 0; at = 0; }
            }
            if (n) logf(line);
        }
        if (!meshes) logf("[skel] dump: no skinned mesh component on the skater");
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf("[skel] dump faulted -- stopped"); }
}

// FMeshBoneInfo is { FName Name; int32 ParentIndex; } -- the parent sits at +8 of the 12-byte stride.
int SkeletonBoneParents(void* meshComp, int16_t* out, int cap) {
    if (!meshComp || !out || cap <= 0) return 0;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return 0;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || a.num <= 0 || a.num > 4096 || a.max < a.num) return 0;
        const int n = a.num < cap ? a.num : cap;
        for (int i = 0; i < n; i++) {
            const int32_t p = *(const int32_t*)(a.data + (size_t)i * off::kMeshBoneInfoStride + 8);
            out[i] = (p >= 0 && p < n) ? (int16_t)p : (int16_t)-1;
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

int SkeletonBoneHashes(void* meshComp, uint32_t* out, int cap) {
    if (!meshComp || !out || cap <= 0) return 0;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return 0;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || a.num <= 0 || a.num > 4096 || a.max < a.num) return 0;
        for (const auto& c : g_boneCache) {
            if (c.mesh != meshComp || c.num != a.num || c.n <= 0) continue;
            const int k = c.n < cap ? c.n : cap;
            memcpy(out, c.hash, sizeof(uint32_t) * (size_t)k);
            return k;
        }
        int n = 0;
        for (int i = 0; i < a.num && n < cap; i++) {
            char nm[96];
            if (!fnameToAscii(a.data + (size_t)i * off::kMeshBoneInfoStride, nm, sizeof(nm))) return 0;
            // Lowercased: the same bone must hash identically whatever an exporter capitalised it as.
            uint32_t h = 2166136261u;
            for (const char* p = nm; *p; p++) {
                const unsigned char c = (unsigned char)((*p >= 'A' && *p <= 'Z') ? (*p + 32) : *p);
                h ^= c; h *= 16777619u;
            }
            out[n++] = h ? h : 1;             // 0 is the "no name" sentinel the mapper tests for
        }
        if (n > 0) {
            BoneHashCache& c = g_boneCache[g_boneCacheNext++ & 3];
            c.mesh = meshComp; c.num = a.num;
            c.n = n < (int)(sizeof(c.hash) / sizeof(c.hash[0])) ? n : (int)(sizeof(c.hash) / sizeof(c.hash[0]));
            memcpy(c.hash, out, sizeof(uint32_t) * (size_t)c.n);
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Three derefs and an integer load: no names resolved, nothing allocated. Bounds are checked
// because a read taken mid-re-dress can land on a half-built mesh, and 0 means "do not know",
// which every caller treats as "change nothing".
int SkeletonBoneCount(void* meshComp) {
    if (!meshComp) return 0;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return 0;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || a.num <= 0 || a.num > 4096 || a.max < a.num) return 0;
        return a.num;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
bool RefreshProxyReplayBones(void* proxyActor, void (*logf)(const char*)) {
    if (!proxyActor || !g_syms.ReplayRefreshBones) return false;
    void* mesh = SkaterMeshOf(proxyActor);
    const int bones = SkeletonBoneCount(mesh);
    if (!mesh || bones <= 0) return false;
    __try {
        // OwnedComponents is a TSet: sparse-array data at +0, Num at +8, 16-byte elements with the
        // pointer at +0. Free slots hold garbage, so every pointer is IDENTIFIED before it is read --
        // the same class gate the audio cues go through.
        const uint8_t* set  = (const uint8_t*)proxyActor + off::kActorOwnedComps;
        const uint8_t* data = *(const uint8_t* const*)set;
        const int32_t  num  = *(const int32_t*)(set + 8);
        if (!data || num <= 0 || num > 512) return false;
        uint8_t* rc = nullptr;
        for (int i = 0; i < num; i++) {
            void* c = *(void* const*)(data + (size_t)i * 16);
            if (!c || ((uintptr_t)c & 7)) continue;
            if (IsObjectOfClass(c, "AnimInstanceReplayComponent")) { rc = (uint8_t*)c; break; }
        }
        if (!rc) return false;
        auto scan = [&](int* nOut, int* minOut, int* maxOut) {
            const uint8_t* arr = *(const uint8_t* const*)(rc + off::kAirReplayUpdated);
            const int32_t  n   = *(const int32_t*)(rc + off::kAirReplayUpdated + 8);
            int mn = 0x7fffffff, mx = -0x7fffffff;
            for (int i = 0; arr && i < n && i < 4096; i++) {
                const int32_t bi = *(const int32_t*)(arr + (size_t)i * 32 + off::kAirReplayDataBoneIdx);
                if (bi < mn) mn = bi;
                if (bi > mx) mx = bi;
            }
            *nOut = n; *minOut = (n > 0 ? mn : 0); *maxOut = (n > 0 ? mx : -1);
        };
        int n0, mn0, mx0; scan(&n0, &mn0, &mx0);
        // Exactly what the game's rebuild does before it refreshes: the component follows the mesh
        // the actor wears now, and every bone of that mesh is registered -- by the mesh's own names.
        *(void**)(rc + off::kAirReplayMeshComp) = mesh;
        *(uint8_t*)(rc + off::kAirReplayAddAllBones) = 1;
        g_syms.ReplayRefreshBones(rc);
        int n1, mn1, mx1; scan(&n1, &mn1, &mx1);
        const bool bad = (n1 > 0) && (mn1 < 0 || mx1 >= bones);
        if (bad) {
            // Should be impossible with all-bones-from-this-mesh; if it happens, an empty list is the
            // one state that cannot write outside the pose. Num is lowered, storage left alone.
            *(int32_t*)(rc + off::kAirReplayUpdated + 8) = 0;
        }
        if (logf) {
            char m[300];
            snprintf(m, sizeof(m), "[replay] proxy bone cache re-synced to its %d-bone mesh: before %d entr%s"
                                   " (index %d..%d)%s -> after %d (index %d..%d)%s",
                     bones, n0, n0 == 1 ? "y" : "ies", mn0, mx0,
                     (n0 > 0 && (mn0 < 0 || mx0 >= bones)) ? " *** OUTSIDE THE POSE: this is what crashed the replay editor ***" : "",
                     n1, mn1, mx1, bad ? " *** STILL OUTSIDE -- entries emptied ***" : "");
            logf(m);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (logf) logf("[replay] proxy bone cache re-sync FAULTED (nothing changed)");
        return false;
    }
}
int SkeletonTransportBoneCount(void* meshComp, bool alsoBoard) {
    const int total = SkeletonBoneCount(meshComp);
    if (total <= 0) return 0;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return total;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || a.num != total) return total;
        // Walk BACK from the end while the bone is a terminator. Trailing-only on purpose: the pose
        // travels as a PREFIX of the skeleton, so trimming the tail needs no index remapping and no
        // change to the name fingerprint -- a shorter prefix simply leaves the rest to the receiver's
        // own graph, which is already what it does for a bone the sender does not have. An
        // interleaved terminator is therefore not skipped; that costs a few bytes, never correctness.
        int n = total;
        while (n > 0) {
            const uint8_t* bi = a.data + (size_t)(n - 1) * off::kMeshBoneInfoStride;
            char nm[128];
            if (!fnameToAscii(bi, nm, sizeof(nm))) break;
            const size_t len = strlen(nm);
            const bool terminator = (len >= 4 && strcmp(nm + len - 4, "_end") == 0);
            const bool boardRig   = (alsoBoard && strncmp(nm, "SKXX_", 5) == 0);
            if (!terminator && !boardRig) break;
            n--;
        }
        return n > 0 ? n : total;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return total; }
}
void DumpSkeletonBones(void* meshComp, void (*logf)(const char*)) {
    if (!meshComp || !logf) return;
    __try {
        void* skelMesh = *(void**)((uint8_t*)meshComp + off::kMeshSkeletalMesh);
        if (!skelMesh) return;
        const uint8_t* refSkel = (const uint8_t*)skelMesh + off::kSkelMeshRefSkeleton;
        struct TArr { const uint8_t* data; int32_t num; int32_t max; } a{};
        memcpy(&a, refSkel + off::kRefSkelFinalBoneInfo, sizeof(a));
        if (!a.data || a.num <= 0 || a.num > 4096 || a.max < a.num) return;
        char m[220];
        snprintf(m, sizeof(m), "[bones] merged skeleton: %d bone(s) -- index, name, parent", (int)a.num);
        logf(m);
        for (int i = 0; i < a.num; i++) {
            const uint8_t* bi = a.data + (size_t)i * off::kMeshBoneInfoStride;
            char nm[128];
            if (!fnameToAscii(bi, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "?");
            const int32_t parent = *(const int32_t*)(bi + 8);      // FMeshBoneInfo { FName; int32 }
            snprintf(m, sizeof(m), "[bones] %3d  %-48s parent=%d", i, nm, (int)parent);
            logf(m);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool LocalSkaterName(void* pawn, char* out, int cap) {
    if (out && cap) out[0] = 0;
    if (!pawn || !g_syms.GetGameInstance || !out) return false;
    __try {
        void* gi = g_syms.GetGameInstance(pawn);
        if (!gi) return false;
        // The look (and the name) live on the GAME INSTANCE, not the skater.
        const uint8_t* inst = (const uint8_t*)gi + off::kGiSkaterInstance;
        return fnameToAscii(inst + off::kSkInstName, out, cap);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// ---- pretty map labels -------------------------------------------------------------------------------
static void* g_mapData = nullptr;
bool HaveMapSelectData() { return g_mapData != nullptr; }
bool CacheMapSelectData(void* pawn) {
    if (g_mapData) return true;
    if (!pawn || !g_syms.GetGameInstance) return false;
    __try {
        void* gi = g_syms.GetGameInstance(pawn);
        if (!gi) return false;
        void* a = *(void**)((uint8_t*)gi + off::kGiMapSelectData);
        if (!a) return false;
        // Believe it only if it looks like the array the consumer bounds-checks: a sane count and a
        // non-null buffer. A wrong pointer here would be read as an array of 120-byte structs and
        // have its FTexts called through -- worth one cheap sanity test.
        const void*   arr = *(const void* const*)((const uint8_t*)a + off::kMapDataMaps);
        const int32_t num = *(const int32_t*)((const uint8_t*)a + off::kMapDataMaps + 8);
        if (!arr || num <= 0 || num > 512) return false;
        g_mapData = a;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// FText -> ASCII, with NO new symbol. Both `FText::ToString` and `FTextInspector::GetDisplayString`
// disassemble to the same three instructions: take the FText's TextData pointer, walk its vtable, and
// tail-jump slot +0x10 = ITextData::GetDisplayString(), which returns a const FString*. A vtable slot
// beats a signature whenever the body is this small and this shared -- `GetDisplayString` is even
// COMDAT-folded with an unrelated function in this build, so it cannot be sig'd at all.
static bool ftextToAscii(const void* ftext, char* out, int cap) {
    out[0] = 0;
    if (!ftext) return false;
    __try {
        void* textData = *(void**)ftext;
        if (!textData) return false;
        void** vt = *(void***)textData;
        if (!vt) return false;
        using GetDispFn = const void* (*)(void*);
        const void* fstr = ((GetDispFn)vt[2])(textData);         // vtbl + 0x10 = slot 2
        if (!fstr) return false;
        struct FStr { const wchar_t* d; int n; int max; };
        const FStr* s = (const FStr*)fstr;
        if (!s->d || s->n <= 0) return false;
        int k = 0;
        for (; k < s->n && k < cap - 1 && s->d[k]; k++) out[k] = (char)(s->d[k] < 128 ? s->d[k] : '?');
        out[k] = 0;
        return k > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}

// ---- LABELS HARVESTED FROM THE SELECT MAP SCREEN --------------------------------------------------
// Fixed storage, no allocation: this is read on the game thread from paths that must not fault.
struct MapLabel { char level[64]; char label[64]; };
static MapLabel g_labels[256];
static int      g_nLabels = 0;

// A level id as the wire carries it against one a transit node holds. The wire carries the UWorld
// object's own name (CAL01_WTP_Persistent, which is exactly the persistent .umap), and a node's
// LevelID is what the level load opens -- the same string on every map checked. The _Persistent tail
// is tolerated on either side anyway, because one of them not carrying it would otherwise mean no
// label at all, silently, which is the failure this whole thing exists to end.
static bool sameLevelId(const char* a, const char* b) {
    if (!a || !b || !*a || !*b) return false;
    if (_stricmp(a, b) == 0) return true;
    static const char kTail[] = "_Persistent";
    const size_t la = strlen(a), lb = strlen(b), lt = sizeof(kTail) - 1;
    size_t ca = la, cb = lb;
    if (ca > lt && _stricmp(a + ca - lt, kTail) == 0) ca -= lt;
    if (cb > lt && _stricmp(b + cb - lt, kTail) == 0) cb -= lt;
    return ca == cb && ca > 0 && _strnicmp(a, b, ca) == 0;
}

static bool lookupHarvested(const char* internalName, char* out, int cap) {
    for (int i = 0; i < g_nLabels; i++)
        if (sameLevelId(g_labels[i].level, internalName)) {
            strncpy_s(out, (size_t)cap, g_labels[i].label, _TRUNCATE);
            return out[0] != 0;
        }
    return false;
}

int MapLabelsKnown() { return g_nLabels; }

void HarvestTransitLabels(void* transitAsset) {
    if (!transitAsset) return;
    // ONCE PER ASSET. fnameToAscii leaks the FString FName::ToString allocates (see LocalMapName), so
    // walking every node on every Select Map open would leak a little each time for an answer that
    // cannot have changed -- the node list only moves when DLC is installed, which needs a restart.
    // Our own custom-map nodes are injected before this runs, so they come along with the rest.
    // ...and again only if the list has GROWN: nodes can arrive after the first look (our own custom
    // maps are injected when Select Map opens, and a DLC's entries need not be there the moment the
    // asset loads). Bounded by how often that can happen, which is a handful of times a session.
    static void* s_done = nullptr;
    static int32_t s_num = -1;
    int32_t num = 0;
    __try {
        num = *(const int32_t*)((const uint8_t*)transitAsset + off::kTransitAssetNodes + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (s_done == transitAsset && num <= s_num) return;
    s_done = transitAsset; s_num = num;
    __try {
        const uint8_t* arr = *(const uint8_t* const*)((const uint8_t*)transitAsset + off::kTransitAssetNodes);
        if (!arr || num <= 0 || num > 1024) return;
        for (int i = 0; i < num && g_nLabels < (int)(sizeof(g_labels) / sizeof(g_labels[0])); i++) {
            const uint8_t* n = arr + (size_t)i * off::kTransitNodeStride;
            char level[64], label[64];
            if (!fnameToAscii(n + off::kTransitNodeLevel, level, sizeof(level)) || !level[0]) continue;
            if (!ftextToAscii(n + off::kTransitNodeDisplay, label, sizeof(label)) || !label[0]) continue;
            bool have = false;
            for (int k = 0; k < g_nLabels && !have; k++) have = sameLevelId(g_labels[k].level, level);
            if (have) continue;
            // THE NETWORK, in front. A node's City is the network's own short code (NYC, PHL, SFC --
            // the same codes the screen's PBP_TransitMapCity_* widgets are named by), so it is shown
            // as it stands, except the Extra Network, which is where the DLC maps live and reads
            // better as "DLC". Our own custom maps (CST) get no tag: the name is the map's, and a
            // made-up network in front of it would be noise.
            char city[16] = {0}, full[64];
            const char* tag = nullptr;
            if (fnameToAscii(n + off::kTransitNodeCity, city, sizeof(city)) && city[0]) {
                if      (!_stricmp(city, "EXT")) tag = "DLC";
                else if (!_stricmp(city, "CST")) tag = nullptr;
                else                             tag = city;
            }
            if (tag) snprintf(full, sizeof(full), "%s - %s", tag, label);
            else     strncpy_s(full, sizeof(full), label, _TRUNCATE);
            strncpy_s(g_labels[g_nLabels].level, sizeof(g_labels[0].level), level, _TRUNCATE);
            strncpy_s(g_labels[g_nLabels].label, sizeof(g_labels[0].label), full, _TRUNCATE);
            g_nLabels++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { }
}

// THE ASSET, WITHOUT THE SCREEN. StaticFindObject only FINDS -- it never loads -- so this costs one
// lookup and answers the moment the menu that references the asset has brought it in. That is well
// before a lobby list is on screen, which is where the raw level names were being seen.
// If it is somehow never resident, the Select Map hook still harvests the same table: this is the
// early path, not the only one.
bool LoadTransitLabels() {
    if (g_nLabels) return true;
    const Syms& S = Get();
    if (!S.StaticFindObject) return false;
    void* asset = nullptr;
    __try {
        asset = S.StaticFindObject(nullptr, (void*)(intptr_t)-1,
                                   L"/Game/Transit/TransitDataAsset.TransitDataAsset", 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!asset) return false;
    HarvestTransitLabels(asset);
    return g_nLabels > 0;
}

bool PrettyMapName(const char* internalName, char* out, int cap) {
    if (!out || cap <= 0) return false;
    out[0] = 0;
    if (!internalName || !*internalName) return false;
    strncpy_s(out, (size_t)cap, internalName, _TRUNCATE);         // fall back to the name given
    // THE SCREEN'S OWN WORDS FIRST. The player asked for "the same names they use in the map select
    // menu", and this table was taken off that screen -- base, DLC and custom maps in one place.
    // UMapSelectDataAsset below stays as the answer before the screen has been opened this run.
    if (lookupHarvested(internalName, out, cap)) return true;
    if (!g_mapData) return false;
    __try {
        // UMapSelectDataAsset::_maps at +0x30; FMapSelectData is 120 bytes with MapName at +0x00 and
        // MapLabel (FText) at +0x10 -- all PDB-exact.
        const uint8_t* arr = *(const uint8_t* const*)((const uint8_t*)g_mapData + off::kMapDataMaps);
        const int32_t  num = *(const int32_t*)((const uint8_t*)g_mapData + off::kMapDataMaps + 8);
        if (!arr || num <= 0 || num > 512) return false;
        for (int i = 0; i < num; i++) {
            const uint8_t* e = arr + (size_t)i * off::kMapDataStride;
            char nm[64];
            if (!fnameToAscii(e + off::kMapDataName, nm, sizeof(nm))) continue;
            if (_stricmp(nm, internalName) != 0) continue;
            char label[64];
            if (ftextToAscii(e + off::kMapDataLabel, label, sizeof(label)) && label[0])
                strncpy_s(out, (size_t)cap, label, _TRUNCATE);
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { }
    return false;
}

// CACHED ON THE WORLD POINTER, AND IT MUST STAY THAT WAY. `fnameToAscii` leaks the FString that
// FName::ToString allocates (there is no Free for it), so it is only safe on one-time or cached paths.
// Calling this per frame leaks an engine allocation 60-120 times a second and hammers FMallocBinned2
// until the renderer dies inside it. The world pointer changes exactly when the map does, so this
// recomputes precisely as often as the answer can change: once per level load.
bool LocalMapName(void* pawn, char* out, int cap) {
    if (out && cap) out[0] = 0;
    if (!pawn || !g_syms.GetWorld || !out) return false;
    static void* s_world = nullptr;
    static char  s_name[64] = {0};
    __try {
        void* w = g_syms.GetWorld(pawn);
        if (!w) return false;
        if (w != s_world) {
            s_world = w;
            s_name[0] = 0;
            fnameToAscii((const uint8_t*)w + off::kObjNamePrivate, s_name, sizeof(s_name));
        }
        if (!s_name[0]) return false;
        strncpy_s(out, (size_t)cap, s_name, _TRUNCATE);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool ProbePhysAnim(void* sk, PhysAnimProbe* out) {
    if (!sk || !out) return false;
    *out = PhysAnimProbe{};
    __try {
        void* mesh = SkaterMeshOf(sk);
        out->physOn = *((const uint8_t*)sk + off::kSkaterPhysAnimOn);
        // The component: Blueprint-created and instance arrays, then the owned set (the walk
        // RefreshProxyReplayBones does). One bound to THIS mesh wins; else any -- the game unbinds
        // it while rolling fast and rebinds after, the object persists.
        void* any = nullptr; const char* anyHow = "";
        auto consider = [&](void* c, const char* how) -> bool {
            if (!c || ((uintptr_t)c & 7) || !IsObjectOfClass(c, "PhysicalAnimationComponent")) return false;
            if (mesh && *(void**)((uint8_t*)c + off::kPaMeshComp) == mesh) {
                out->comp = c; out->how = how; out->bound = true; return true;
            }
            if (!any) { any = c; anyHow = how; }
            return false;
        };
        const int lists[2] = { off::kActorBpComps, off::kActorInstComps };
        const char* const names[2] = { "BlueprintCreatedComponents", "InstanceComponents" };
        for (int l = 0; l < 2 && !out->comp; l++) {
            void** arr = *(void***)((uint8_t*)sk + lists[l]);
            const int n = *(int*)((uint8_t*)sk + lists[l] + 8);
            if (!arr || n <= 0 || n > 512) continue;
            for (int i = 0; i < n && !consider(arr[i], names[l]); i++) {}
        }
        if (!out->comp) {
            const uint8_t* set  = (const uint8_t*)sk + off::kActorOwnedComps;
            const uint8_t* data = *(const uint8_t* const*)set;
            const int num     = *(const int*)(set + 8);
            const int maxBits = *(const int*)(set + 0x2c);
            const uint32_t* bits = (maxBits <= 128) ? (const uint32_t*)(set + 0x10)
                                                    : *(const uint32_t* const*)(set + 0x20);
            if (data && bits && num > 0 && num <= 512) {
                for (int i = 0; i < num; i++) {
                    if (!((bits[i >> 5] >> (i & 31)) & 1u)) continue;
                    if (consider(*(void* const*)(data + (size_t)i * 16), "OwnedComponents")) break;
                }
            }
        }
        if (!out->comp && any) { out->comp = any; out->how = anyHow; }
        if (mesh) {
            const uint8_t* const* arr = *(const uint8_t* const* const*)((const uint8_t*)mesh + off::kMeshBodies);
            const int n = *(const int*)((const uint8_t*)mesh + off::kMeshBodies + 8);
            if (arr && n > 0 && n <= 256) {
                float sum = 0.f;
                for (int i = 0; i < n; i++) {
                    const uint8_t* bi = arr[i];
                    if (!bi) continue;
                    out->bodies++;
                    if ((bi[off::kBodySimByte] >> off::kBodySimBit) & 1) out->simBodies++;
                    switch (bi[off::kBodyCollisionEnabled]) {
                        case 2: case 3: out->physColl++;  break;   // physics: this one can push things
                        case 1:         out->queryColl++; break;   // traces only
                        default:        out->noColl++;    break;
                    }
                    const float w = *(const float*)(bi + off::kBodyBlendWeight);
                    if (w > 0.01f) out->liveBodies++;
                    sum += w;
                    if (w > out->maxBlend) out->maxBlend = w;
                }
                if (out->bodies) out->avgBlend = sum / (float)out->bodies;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
#else
bool ObjectName(const void*, char* o, int c) { if (o && c) o[0] = 0; return false; }
bool FNameAscii(const void*, char* o, int c)  { if (o && c) o[0] = 0; return false; }
void* SkaterMeshOf(void*)      { return nullptr; }
bool  ProbePhysAnim(void*, PhysAnimProbe*) { return false; }
int   SkeletonBoneCount(void*) { return 0; }
void  SkeletonDump(void*, void (*)(const char*)) {}
int   SkeletonBoneParents(void*, int16_t*, int) { return 0; }
bool  SkeletonBoneName(void*, int, char* o, int c) { if (o && c) o[0] = 0; return false; }
int   SkeletonBoneHashes(void*, uint32_t*, int) { return 0; }
bool LocalSkaterName(void*, char* o, int c) { if (o && c) o[0] = 0; return false; }
bool LocalMapName(void*, char* o, int c)    { if (o && c) o[0] = 0; return false; }
#endif

#ifdef _WIN32
// ---- pattern scan over the loaded image's executable sections ----------------------------------------
// A pattern is capped at kPatMax bytes and SILENTLY TRUNCATED past it -- a truncated sig is a sig
// that may no longer be unique, which is the one failure mode the sig table cannot detect at runtime.
// 96 leaves room above the longest entry (MenuBackAction, 76 bytes, which needs every one of them:
// it has a byte twin for its first 72). Raise this, not the entry, if a sig ever needs more.
static const int kPatMax = 96;
struct Pat { uint8_t b[kPatMax]; bool wild[kPatMax]; int n; };
static bool parsePat(const char* sig, Pat& p) {
    p.n = 0;
    for (const char* c = sig; *c && p.n < kPatMax; ) {
        if (*c == ' ') { c++; continue; }
        if (c[0] == '?') { p.wild[p.n] = true; p.b[p.n] = 0; p.n++; c += (c[1] == '?') ? 2 : 1; continue; }
        unsigned v = 0; int k = 0;
        while (k < 2 && ((c[k] >= '0' && c[k] <= '9') || (c[k] >= 'A' && c[k] <= 'F') || (c[k] >= 'a' && c[k] <= 'f'))) {
            const char h = c[k];
            v = v * 16 + (unsigned)((h <= '9') ? h - '0' : ((h | 32) - 'a' + 10)); k++;
        }
        if (!k) return false;
        p.wild[p.n] = false; p.b[p.n] = (uint8_t)v; p.n++; c += k;
    }
    return p.n > 0;
}
static void* scanRange(const uint8_t* base, size_t len, const Pat& p, int* hits) {
    void* first = nullptr;
    if (p.n == 0 || len < (size_t)p.n) return nullptr;
    for (size_t i = 0; i + p.n <= len; i++) {
        int k = 0;
        for (; k < p.n; k++) if (!p.wild[k] && base[i + k] != p.b[k]) break;
        if (k == p.n) { if (hits) (*hits)++; if (!first) first = (void*)(base + i); }
    }
    return first;
}

// ---- WHICH GAME BUILD IS THIS? ------------------------------------------------------------------
// Every signature and every offset in this file was verified against two specific executables. When
// the game updates, some of them stop being true -- and the ones that stop SILENTLY are the offsets:
// the mod reads a neighbouring field and behaves oddly, or reads a pointer that is not one and dies
// somewhere unrelated. Neither looks like "the game was patched" in a bug report.
//
// So the build is identified out of its own PE header (link timestamp + image size -- two fields,
// already in memory, no symbols needed) and named in the log. A build nobody has verified against
// still runs EXACTLY as before: this only writes a line. Disabling the mod on an unknown build would
// turn a maybe-fine situation into a definitely-broken one, and the point here is to make the first
// line of the log answer the first question anyone will ask.
struct KnownBuild { uint32_t stamp; uint32_t image; const char* name; };
static const KnownBuild kKnownBuilds[] = {
    { 0x69ca6d05u, 0x054a1000u, "Epic"  },      // link 2026-03-30 12:31:01Z
    { 0x69c6963du, 0x05457000u, "Steam" },      // link 2026-03-27 14:37:49Z
};

const Syms& Resolve(void (*logf)(const char*)) {
    // ONCE. The scan now runs from the mod CONSTRUCTOR -- the game's boot-time level load applies
    // the world-prop save ~7 s after process start, and the seams that must observe it used to
    // install at unreal-init, ~8 s in: a sub-second COIN FLIP, field-measured landing both ways
    // across one day's logs. Resolving at construction makes the race unlosable; the later
    // unreal-init call gets the cached table.
    static bool resolved = false;
    if (resolved) return g_syms;
    resolved = true;
    auto say = [&](const char* s) { if (logf) logf(s); };
    uint8_t* base = (uint8_t*)GetModuleHandleA(nullptr);
    auto* dos = (IMAGE_DOS_HEADER*)base;
    auto* nt  = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);

    void* found[kSigN] = {};
    int   hits [kSigN] = {};
    for (int i = 0; i < kSigN; i++) {
        Pat p;
        if (!parsePat(kSigs[i].sig, p)) continue;
        for (int s = 0; s < nt->FileHeader.NumberOfSections; s++) {
            if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            void* f = scanRange(base + sec[s].VirtualAddress, sec[s].Misc.VirtualSize, p, &hits[i]);
            if (f && !found[i]) found[i] = f;
        }
        char m[220];
        snprintf(m, sizeof(m), "[sym] %-22s %s exe+%p (hits=%d)%s", kSigs[i].name,
                 found[i] ? "->" : "!! NOT FOUND", found[i] ? (void*)((uint8_t*)found[i] - base) : nullptr,
                 hits[i], hits[i] > 1 ? "  *** AMBIGUOUS -- sig needs lengthening" : "");
        say(m);
    }
    // bind -- BY NAME. This block was positional (a cursor walking the table), so an entry placed in
    // the table somewhere other than where its assignment sits broke every later symbol. It happened
    // twice: two entries ahead of AudioSetVolume once left the board-wear write calling an audio volume
    // setter, and WorldAudioDevice ahead of TransitOpenMap (1.3.2 dev) nulled 36 symbols -- the news
    // panel lost its text call and the what's-new notes fell back to the update popup, re-shown every
    // second. Each line names its table entry, and the name is what is looked up now: order no longer
    // matters, and the check below still says out loud when a name is missing or an entry is unbound.
    int i = 0;                                   // distinct table entries bound
    bool taken[kSigN] = {};
    const char* takeBad = nullptr;               // the first name the table does not have
    auto take = [&](const char* want) -> void* {
        for (int k = 0; k < kSigN; k++)
            if (!strcmp(kSigs[k].name, want)) {
                if (!taken[k]) { taken[k] = true; i++; }
                return found[k];
            }
        if (!takeBad) takeBad = want;
        return nullptr;
    };
    g_syms.SpawnActor         = (SpawnActorFn)      take("SpawnActor");
    g_syms.GetWorld           = (GetWorldFn)        take("GetWorld");
    g_syms.GetGameInstance    = (GetGameInstFn)     take("GetGameInstance");
    g_syms.GetCustomizationItem = (GetCustomItemFn) take("GetCustomizationItem");
    g_syms.SoftPathTryLoad    = (TryLoadFn)         take("SoftPathTryLoad");
    g_syms.SetActorHidden     = (SetHiddenFn)       take("SetActorHidden");
    g_syms.SetActorCollision  = (SetCollisionFn)    take("SetActorCollision");
    g_syms.SetActorTick       = (SetActorTickFn)    take("SetActorTick");
    g_syms.SetReplicates      = (SetReplicatesFn)   take("SetReplicates");
    g_syms.SetActorLocRot     = (SetActorLocRotFn)  take("SetActorLocRot");
    g_syms.SetWorldRotQuat    = (SetWorldRotQFn)    take("SetWorldRotQuat");
    g_syms.RefreshVisuals     = (RefreshVisualsFn)  take("RefreshVisuals");
    g_syms.IsLocallyControlled= (IsLocallyCtrlFn)   take("IsLocallyControlled");
    g_syms.BoardTeleport      = (BoardTeleportFn)   take("BoardTeleport");
    g_syms.BoardSetRot        = (BoardSetRotFn)     take("BoardSetRot");
    g_syms.SetSimulatePhysics = (SetSimPhysFn)      take("SetSimulatePhysics");
    g_syms.CompSetSimPhys     = (CompSetSimPhysFn)  take("CompSetSimPhys");
    g_syms.BoardSetLinVel     = (BoardSetLinVelFn)  take("BoardSetLinVel");
    g_syms.Bail               = (BailFn)            take("Bail");
    g_syms.ResetRagDoll       = (ResetRagDollFn)    take("ResetRagDoll");
    g_syms.SaveFootTrans      = (SaveFootTransFn)   take("SaveFootTrans");
    g_syms.AllowPausing       =                     take("AllowPausing");   // patched, never called
    g_syms.EngineTick         =                     take("EngineTick");   // hooked, never called directly
    g_syms.StaticFindObject   = (SFOFn)             take("StaticFindObject");
    g_syms.RenameObj          =                     take("RenameObj");   // hooked, never called directly
    g_syms.AnimUpdate         =                     take("AnimUpdate");   // hooked, never called directly
    g_syms.SetPushState       = (SetPushStateFn)    take("SetPushState");
    g_syms.StartBraking       = (BrakeRpcFn)        take("StartBraking");
    g_syms.StopBraking        = (BrakeRpcFn)        take("StopBraking");
    g_syms.FNameToString      = (FNameToStringFn)   take("FNameToString");
    g_syms.SndSpawnAtLoc      = (SpawnSndAtLocFn)   take("SndSpawnAtLoc");
    g_syms.SndSpawnAttached   = (SpawnSndAttFn)     take("SndSpawnAttached");
    g_syms.GsSpawnAtLoc       = (SpawnSndAtLocFn)   take("GsSpawnAtLoc");
    g_syms.GsSpawnAttached    = (SpawnSndAttFn)     take("GsSpawnAttached");
    g_syms.AcSetIntParam      = (AcSetIntFn)        take("AcSetIntParam");
    g_syms.AcSetPitch         = (AcSetFloatFn)      take("AcSetPitch");
    g_syms.AcSetVolume        = (AcSetFloatFn)      take("AcSetVolume");
    g_syms.NotifyPlaySound    =                     take("NotifyPlaySound");   // range marker, never called
    g_syms.FNameCtor          = (FNameCtorFn)       take("FNameCtor");
    g_syms.SkaterReplayMode   =                     take("SkaterReplayMode");   // hooked, never called directly
    g_syms.GetConcHandles     = (GetConcHandlesFn)  take("GetConcHandles");
    g_syms.ReplayMgrInstance  = (GetReplayMgrFn)    take("ReplayMgrInstance");
    g_syms.ReplaySave         = (ReplaySaveFn)      take("ReplaySave");         // hooked, never called
    g_syms.ReplayLoadInt      = (ReplayLoadIntFn)   take("ReplayLoadInt");      // hooked, never called
    g_syms.ReplayFilename     = (ReplayFilenameFn)  take("ReplayFilename");
    g_syms.ReplayCamSetType   = (SetCamTypeFn)      take("ReplayCamSetType");
    g_syms.CamReplaying       =                     take("CamReplaying");   // hooked, never called directly
    g_syms.FloatTrackReplaying =                    take("FloatTrackReplaying");   // hooked, never called directly
    g_syms.MeshFinalizeBones  =                     take("MeshFinalizeBones");   // hooked, never called directly
    g_syms.MenuCreateItems    =                     take("MenuCreateItems");   // hooked, never called directly
    g_syms.MenuSelConfirmed   =                     take("MenuSelConfirmed");   // hooked, never called directly
    g_syms.MenuBackAction     =                     take("MenuBackAction");   // hooked, never called directly
    g_syms.MenuRefreshItems   = (MenuRefreshFn)     take("MenuRefreshItems");
    g_syms.MenuSetTitle       = (MenuSetTitleFn)    take("MenuSetTitle");
    g_syms.MenuSetSelIndex    = (MenuSetSelIdxFn)   take("MenuSetSelIndex");
    g_syms.MenuMultiChanged   =                     take("MenuMultiChanged");   // hooked, never called directly
    g_syms.MenuProgressChanged=                     take("MenuProgressChanged");   // hooked, never called directly
    g_syms.MenuProgressSetPct = (MenuProgSetPctFn)  take("MenuProgressSetPct");
    g_syms.PauseMenuShown     = (PauseShownFn)      take("PauseMenuShown");
    g_syms.MenuMultiSetIndex  = (MenuMultiSetIdxFn) take("MenuMultiSetIndex");
    g_syms.PopupCreate        = (PopupCreateFn)     take("PopupCreate");
    g_syms.GetSubsystem       = (GetSubsystemFn)    take("GetSubsystem");
    g_syms.PopupParamsDtor    = (PopupDtorFn)       take("PopupParamsDtor");
    // The popup manager's UClass, decoded from a call site exactly like FText::FromName below.
    {
        const int clsIdx = i;
        const uint8_t* site = (const uint8_t*)take("PopupClassSite");
        Pat sp;
        if (site && parsePat(kSigs[clsIdx].sig, sp) && sp.n >= 5) {
            const uint8_t* call = site + sp.n - 5;
            if (*call == 0xE8) {
                int32_t rel = 0; memcpy(&rel, call + 1, 4);
                g_syms.PopupMgrClass = (void*)(call + 5 + rel);
            }
        }
        char m[160];
        snprintf(m, sizeof(m), "[sym] %-22s %s exe+%p (decoded from PopupClassSite)",
                 "UTRXPopupManager class", g_syms.PopupMgrClass ? "->" : "!! NOT DECODED",
                 g_syms.PopupMgrClass ? (void*)((uint8_t*)g_syms.PopupMgrClass - base) : nullptr);
        say(m);
    }
    g_syms.GameVersion        =                     take("GameVersion");   // hooked, never called directly
    g_syms.IntroUiRange       =                     take("IntroUiRange");   // range marker, never called
    g_syms.PauseInitRange     =                     take("PauseInitRange");   // range marker, never called
    g_syms.MemMalloc          = (MemMallocFn)       take("MemMalloc");
    g_syms.MemFree            = (MemFreeFn)         take("MemFree");
    // The one entry whose match is NOT the target function: MenuTextSite is a CALL SITE, so the symbol
    // is the target of the `E8 rel32` in its last five bytes. Decoding beats a body sig here because
    // FText::FromName has an exact byte twin (see the table comment). The opcode must actually BE an
    // E8 -- if the pattern ever matches something else, no address is taken at all.
    {
        const int siteIdx = i;
        const uint8_t* site = (const uint8_t*)take("MenuTextSite");
        // Length comes from re-parsing the entry's OWN sig, never a hardcoded 61: lengthening the
        // pattern later would otherwise silently decode the wrong five bytes.
        Pat sp;
        if (site && parsePat(kSigs[siteIdx].sig, sp) && sp.n >= 5) {
            const uint8_t* call = site + sp.n - 5;
            if (*call == 0xE8) {
                int32_t rel = 0; memcpy(&rel, call + 1, 4);
                g_syms.TextFromName = (TextFromNameFn)(call + 5 + rel);
            }
        }
        char m[160];
        snprintf(m, sizeof(m), "[sym] %-22s %s exe+%p (decoded from MenuTextSite)", "FText::FromName",
                 g_syms.TextFromName ? "->" : "!! NOT DECODED",
                 g_syms.TextFromName ? (void*)((uint8_t*)g_syms.TextFromName - base) : nullptr);
        say(m);
    }
    // Appended AFTER the MenuTextSite block on purpose: that block consumes its own slot with
    // `found[i++]`, so the positional run continues here and the table stays append-only.
    g_syms.ProjectToScreen    = (ProjectToScreenFn) take("ProjectToScreen");
    g_syms.GetViewportSize    = (ViewportSizeFn)    take("GetViewportSize");
    g_syms.BreakBoardInternal = (BreakBoardIntFn)   take("BreakBoardInternal");
    g_syms.RebuildBrokenBoard = (RebuildBoardFn)    take("RebuildBrokenBoard");
    // ProfileEmplaceSite is a CALL SITE like MenuTextSite: the symbol is the E8 target in its last
    // five bytes. Same guard -- if the last opcode is not an E8, no address is taken at all.
    {
        const int siteIdx = i;
        const uint8_t* site = (const uint8_t*)take("ProfileEmplaceSite");
        Pat sp;
        if (site && parsePat(kSigs[siteIdx].sig, sp) && sp.n >= 5) {
            const uint8_t* call = site + sp.n - 5;
            if (*call == 0xE8) {
                int32_t rel = 0; memcpy(&rel, call + 1, 4);
                g_syms.ProfileEmplace = (ProfileEmplaceFn)(call + 5 + rel);
            }
        }
        char m[160];
        snprintf(m, sizeof(m), "[sym] %-22s %s exe+%p (decoded from ProfileEmplaceSite)", "ProfileEmplace",
                 g_syms.ProfileEmplace ? "->" : "!! NOT DECODED",
                 g_syms.ProfileEmplace ? (void*)((uint8_t*)g_syms.ProfileEmplace - base) : nullptr);
        say(m);
    }
    g_syms.PopulateMarkerInfo = take("PopulateMarkerInfo");
    // The dropper singleton: two DATA-REFERENCE SITES, each `mov rax,[rip+disp32]` (48 8B 05) as its
    // first instruction, so the global is at site + 7 + disp. Both are decoded and must AGREE -- one
    // site could match the wrong three-instruction accessor in a future build and still look fine on
    // its own; two that disagree say so out loud and neither is used.
    {
        const uint8_t* siteA = (const uint8_t*)take("DropperActiveSite");   // IsActive
        const uint8_t* siteB = (const uint8_t*)take("DropperDbSite");   // GetObjectsDatabase
        auto decodeRip = [](const uint8_t* p) -> void** {
            if (!p || p[0] != 0x48 || p[1] != 0x8B || p[2] != 0x05) return nullptr;
            int32_t disp = 0; memcpy(&disp, p + 3, 4);
            return (void**)(p + 7 + disp);
        };
        void** a = decodeRip(siteA);
        void** b = decodeRip(siteB);
        char m[220];
        if (a && b && a == b) {
            g_syms.DropperInstance = a;
            snprintf(m, sizeof(m), "[sym] %-22s -> exe+%p (decoded, both sites agree)",
                     "DropperInstance", (void*)((uint8_t*)a - base));
        } else if (a || b) {
            snprintf(m, sizeof(m), "[sym] %-22s !! SITES DISAGREE (%p vs %p) -- dropper sync stays off",
                     "DropperInstance", (void*)a, (void*)b);
        } else {
            snprintf(m, sizeof(m), "[sym] %-22s !! NOT DECODED -- dropper sync stays off", "DropperInstance");
        }
        say(m);
    }
    g_syms.DropperObjInfoById = (ObjInfoByIdFn)   take("DropperObjInfoById");
    g_syms.DropperPickableOf  = (PickableOfFn)    take("DropperPickableOf");
    g_syms.DropperLoad        =                     take("DropperLoad");   // hooked, never called directly
    g_syms.DropperSave        =                     take("DropperSave");   // hooked, never called directly
    g_syms.ActorSetLocation   =                     take("ActorSetLocation");   // hooked, never called directly
    g_syms.ActorDestroy       = (ActorDestroyFn)  take("ActorDestroy");
    g_syms.ReplayRefreshBones = (ReplayRefreshBonesFn) take("ReplayRefreshBones");
    g_syms.SetPhysAnimEnabled = (SetPhysAnimEnabledFn) take("SetPhysAnimEnabled");
    g_syms.StaticConstructObject = (SCOFn)          take("StaticConstructObject");
    g_syms.SoundGeneratePCM   =                     take("SoundGeneratePCM");   // address only, never called
    g_syms.SpawnSoundAttached = (SpawnSoundAttachedFn) take("SpawnSoundAttached");
    g_syms.AudioStop          = (AudioStopFn)       take("AudioStop");
    g_syms.AudioPlay          = (AudioPlayFn)       take("AudioPlay");
    g_syms.AudioSetVolume     = (AudioSetVolFn)     take("AudioSetVolume");
    g_syms.MatParamNames      = (MatParamNamesFn)   take("MatParamNames");
    g_syms.SetScalarParam     = (SetScalarParamFn)  take("SetScalarParam");
    g_syms.BoardRefreshVisuals = (BoardRefreshVisFn) take("BoardRefreshVisuals");
    g_syms.SetTrick           =                     take("SetTrick");             // hooked, never called
    g_syms.BcastPaDisable     =                     take("BcastPaDisable");       // hooked, never called
    g_syms.BcastPaEnable      =                     take("BcastPaEnable");        // hooked, never called
    g_syms.GrindBlendSpace    =                     take("GrindBlendSpace");      // hooked, never called
    g_syms.IsFacingMoveDir    =                     take("IsFacingMoveDir");      // hooked, never called
    g_syms.TransitOpenMap     =                     take("TransitOpenMap");       // hooked, never called
    g_syms.WorldAudioDevice   = (WorldAudioDevFn)   take("WorldAudioDevice");
    g_syms.AudioGetMaxChannels= (AudioMaxChFn)      take("AudioGetMaxChannels");
    // ATransitManager::_instance, decoded from the two sites (see their table note) and used only when
    // they agree. The set site's `48 89 1D disp32` sits 0x1d into its pattern (7 bytes); the clear
    // site's `48 C7 05 disp32 imm32` 0x16 into its pattern (11 bytes).
    {
        const uint8_t* a = (const uint8_t*)take("TransitInstSetSite");
        const uint8_t* b = (const uint8_t*)take("TransitInstClearSite");
        void** ga = nullptr; void** gb = nullptr;
        if (a && a[0x1d] == 0x48 && a[0x1e] == 0x89 && a[0x1f] == 0x1D) {
            int32_t d = 0; memcpy(&d, a + 0x20, 4); ga = (void**)(a + 0x1d + 7 + d);
        }
        if (b && b[0x16] == 0x48 && b[0x17] == 0xC7 && b[0x18] == 0x05) {
            int32_t d = 0; memcpy(&d, b + 0x19, 4); gb = (void**)(b + 0x16 + 11 + d);
        }
        char m[220];
        if (ga && gb && ga == gb) {
            g_syms.TransitInstance = ga;
            snprintf(m, sizeof(m), "[sym] %-22s -> exe+%p (decoded, both sites agree)",
                     "TransitInstance", (void*)((uint8_t*)ga - base));
        } else if (ga || gb) {
            snprintf(m, sizeof(m), "[sym] %-22s !! SITES DISAGREE (%p vs %p) -- Select Map on custom maps stays off",
                     "TransitInstance", (void*)ga, (void*)gb);
        } else {
            snprintf(m, sizeof(m), "[sym] %-22s !! NOT DECODED -- Select Map on custom maps stays off", "TransitInstance");
        }
        say(m);
    }
    g_syms.CompDestroy        = (CompDestroyFn)     take("CompDestroy");
    g_syms.WidgetCreate       = (WidgetCreateFn)    take("WidgetCreate");
    g_syms.WidgetAddToViewport= (WidgetAddViewFn)   take("WidgetAddToViewport");
    g_syms.WidgetTreeFind     = (WidgetTreeFindFn)  take("WidgetTreeFind");
    g_syms.TextBlockSetText   = (TextSetTextFn)     take("TextBlockSetText");
    g_syms.TextToString       = (TextToStringFn)    take("TextToString");
    g_syms.WidgetRemoveParent = (WidgetRemoveFn)    take("WidgetRemoveFromParent");
    g_syms.WidgetSetPosInVp   = (WidgetVec2Fn)     take("WidgetSetPosInVp");
    g_syms.WidgetSetSizeInVp  = (WidgetVec2NoFlagFn)take("WidgetSetSizeInVp");
    g_syms.WidgetSetAlignInVp = (WidgetVec2NoFlagFn)take("WidgetSetAlignInVp");
    g_syms.WidgetSetVisible   = (WidgetSetVisFn)   take("WidgetSetVisibility");
    g_syms.SlotSetSize        = (WidgetVec2NoFlagFn)take("SlotSetSize");
    g_syms.SlotSetAnchors     = (SlotAnchorsFn)    take("SlotSetAnchors");
    g_syms.TextSetAutoWrap    = (WidgetSetVisFn)   take("TextSetAutoWrap");
    g_syms.TextSyncProps      = (WidgetRemoveFn)   take("TextSyncProperties");
    g_syms.ScaleBoxSetStretch = (WidgetSetVisFn)   take("ScaleBoxSetStretch");
    g_syms.SlotSetPosition    = (WidgetVec2NoFlagFn)take("SlotSetPosition");
    g_syms.WidgetAddToPlayer  = (WidgetAddPlayerFn)take("WidgetAddToPlayer");
    g_syms.BlurSetStrength    = (BlurStrengthFn)   take("BlurSetStrength");
    g_syms.BlurSetRadius      = (BlurRadiusFn)     take("BlurSetRadius");
    g_syms.ViewportScale      = (ViewportScaleFn)  take("ViewportScale");
    g_syms.WidgetSetEnabled   = (WidgetSetEnabledFn) take("WidgetSetEnabled");
    g_syms.BodySetSimulate    = (BodySetSimulateFn)  take("BodySetSimulate");
    g_syms.BodySetResponse    = (BodySetResponseFn)  take("BodySetResponse");
    g_syms.BodyUpdateFilter   = (BodyUpdateFilterFn) take("BodyUpdateFilter");
    g_syms.PhysExecuteWrite   = (PhysExecuteWriteFn) take("PhysExecuteWrite");
    g_syms.SetSolverPosIters  = (SetSolverItersFn)   take("SetSolverPosIters");
    g_syms.SetSolverVelIters  = (SetSolverItersFn)   take("SetSolverVelIters");
    // A CALL SITE, like MenuTextSite above: the symbol is the target of the `E8 rel32` in its last
    // five bytes, and the opcode must actually BE an E8 or nothing is taken at all.
    {
        const int siteIdx = i;
        const uint8_t* site = (const uint8_t*)take("TextFromStringSite");
        Pat sp;
        if (site && parsePat(kSigs[siteIdx].sig, sp) && sp.n >= 5) {
            const uint8_t* call = site + sp.n - 5;
            if (*call == 0xE8) {
                int32_t rel = 0; memcpy(&rel, call + 1, 4);
                g_syms.TextFromString = (TextFromStringFn)(call + 5 + rel);
            }
        }
        char m[160];
        snprintf(m, sizeof(m), "[sym] %-22s %s exe+%p (decoded from TextFromStringSite)", "FText::FromString",
                 g_syms.TextFromString ? "->" : "!! NOT DECODED",
                 g_syms.TextFromString ? (void*)((uint8_t*)g_syms.TextFromString - base) : nullptr);
        say(m);
    }
    g_syms.ImageSetColor      = (ImageSetColorFn)    take("ImageSetColor");
    g_syms.SizeBoxSetHeight   = (SizeBoxSetFloatFn) take("SizeBoxSetHeight");
    g_syms.SizeBoxSetMaxHeight= (SizeBoxSetFloatFn) take("SizeBoxSetMaxHeight");
    g_syms.PlayerInputKeyValue= (KeyValueFn)       take("PlayerInputKeyValue");
    g_syms.WidgetSetFocus     = (WidgetVoidFn)     take("WidgetSetKeyboardFocus");

    // COMPLETENESS CHECK. A name the table does not have (a typo, or a table entry removed) binds that one
    // symbol to null; a table entry nobody takes is dead weight or a forgotten assignment. Neither can
    // shift anything any more, but both are mistakes, and both are said loudly at startup.
    if (i != kSigN || takeBad) {
        const char* unbound = nullptr;
        for (int k = 0; k < kSigN && !unbound; k++) if (!taken[k]) unbound = kSigs[k].name;
        char mm[300];
        snprintf(mm, sizeof(mm),
                 "[sym] *** SIG TABLE/BINDING INCOMPLETE: %d of %d table entries bound%s%s%s%s -- fix before shipping.",
                 i, kSigN, takeBad ? ", name not in the table: " : "", takeBad ? takeBad : "",
                 unbound ? ", first unbound entry: " : "", unbound ? unbound : "");
        say(mm);
    }

    g_syms.total = kSigN; g_syms.resolved = 0;
    int missingRequired = 0;
    for (int k = 0; k < kSigN; k++) {
        if (found[k]) g_syms.resolved++;
        else if (kSigs[k].required) missingRequired++;
    }
    char m[260];
    snprintf(m, sizeof(m), "[sym] resolved %d/%d%s", g_syms.resolved, g_syms.total,
             missingRequired ? "  *** REQUIRED SYMBOLS MISSING -- overlay will not drive proxies" : "");
    say(m);

    // Name the build, so an update never has to be inferred from the symptoms (see kKnownBuilds).
    {
        const uint8_t* mb = (const uint8_t*)GetModuleHandleA(nullptr);
        const char* which = nullptr;
        uint32_t stamp = 0, image = 0;
        if (mb) {
            const IMAGE_DOS_HEADER* dh = (const IMAGE_DOS_HEADER*)mb;
            if (dh->e_magic == IMAGE_DOS_SIGNATURE) {
                const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(mb + dh->e_lfanew);
                if (nt->Signature == IMAGE_NT_SIGNATURE) {
                    stamp = nt->FileHeader.TimeDateStamp;
                    image = nt->OptionalHeader.SizeOfImage;
                    for (const KnownBuild& b : kKnownBuilds)
                        if (b.stamp == stamp && b.image == image) { which = b.name; break; }
                }
            }
        }
        if (which)
            snprintf(m, sizeof(m), "[sym] game build: %s, the one this mod was verified against", which);
        else
            snprintf(m, sizeof(m),
                     "[sym] *** UNRECOGNISED GAME BUILD (stamp 0x%08x, image 0x%08x). This mod was"
                     " built against a different one -- if the game has updated, expect trouble and"
                     " see docs/game-update.md. Nothing is disabled; this is a warning.",
                     stamp, image);
        say(m);
    }

    // A resolved COUNT cannot report a symbol that has no table entry at all, and a hand-picked
    // readiness triple can silently exclude one. Readiness is therefore derived from the FIELDS THE
    // SPAWN PATH ACTUALLY DEREFERENCES, named one by one: a check that enumerates its own dependencies
    // cannot drift out of date.
    struct Dep { const char* name; const void* p; };
    const Dep deps[] = {
        { "SpawnActor",     (const void*)g_syms.SpawnActor },
        { "GetWorld",       (const void*)g_syms.GetWorld },
        { "SetReplicates",  (const void*)g_syms.SetReplicates },
        { "SetActorTick",   (const void*)g_syms.SetActorTick },
        { "SetActorLocRot", (const void*)g_syms.SetActorLocRot },
        { "BoardSetLinVel", (const void*)g_syms.BoardSetLinVel },
        { "IsLocallyControlled", (const void*)g_syms.IsLocallyControlled },
        // Not dereferenced by the spawn CODE, but a spawn without the rename guard is a GUARANTEED
        // LowLevelFatalError (the game renames every new skater onto the taken name "Skater") -- so the
        // guard's two symbols are spawn-path dependencies in the only sense that matters.
        { "StaticFindObject", (const void*)g_syms.StaticFindObject },
        { "RenameObj",      (const void*)g_syms.RenameObj },
    };
    char missing[200] = {0};
    for (const Dep& d : deps) {
        if (d.p) continue;
        if (missing[0]) strncat_s(missing, ", ", _TRUNCATE);
        strncat_s(missing, d.name, _TRUNCATE);
    }
    if (missing[0]) snprintf(m, sizeof(m), "[sym] *** PROXIES DISABLED -- spawn path needs: %s", missing);
    else            snprintf(m, sizeof(m), "[sym] spawn path complete (%d dependencies present)", (int)(sizeof(deps)/sizeof(deps[0])));
    say(m);
    return g_syms;
}

// See the rationale in game_syms.h. Idempotent: re-running it re-reads the bytes and no-ops if the
// patch is already in place, so a second call (a level change, a re-arm) can never corrupt the head.
bool DisablePause(void (*logf)(const char*)) {
    uint8_t* p = (uint8_t*)g_syms.AllowPausing;
    if (!p) {
        if (logf) logf("[pause] AllowPausing not resolved -- pause still freezes the world");
        return false;
    }
    if (p[0] == 0x30 && p[1] == 0xC0 && p[2] == 0xC3) return true;      // already patched
    DWORD old = 0;
    if (!VirtualProtect(p, 3, PAGE_EXECUTE_READWRITE, &old)) {
        if (logf) logf("[pause] VirtualProtect failed -- NOT patched");
        return false;
    }
    p[0] = 0x30; p[1] = 0xC0; p[2] = 0xC3;                             // xor al,al ; ret  => return false
    VirtualProtect(p, 3, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 3);
    if (logf) {
        char m[200];
        snprintf(m, sizeof(m), "[pause] world-freeze DISABLED (AGameModeBase::AllowPausing -> false at %p)"
                               " -- the pause menu still opens", (void*)p);
        logf(m);
    }
    return true;
}
#else
const Syms& Resolve(void (*)(const char*)) { return g_syms; }
bool DisablePause(void (*)(const char*)) { return false; }
#endif

// =====================================================================================================
// LIVE PROXY REGISTRY. See game_syms.h for how entry lifetime is keyed.
// =====================================================================================================
static uint8_t g_localReplayMode = 0;
static uint8_t g_lastLiveReplayMode = 1;    // what "live" is on this build; every non-playback
                                            // mode the local skater reports refreshes it
void    SetLocalReplayMode(uint8_t m) { g_localReplayMode = m; if (m != 2) g_lastLiveReplayMode = m; }
uint8_t LocalReplayMode() { return g_localReplayMode; }

// The scrub clock: CurrentPlayTime/TotalPlayTime in seconds off the live manager's active instance
// data. Pure reads under SEH -- the manager getter and both pointers are game-owned and may be down
// during loads.
bool ReplayClipRange(float* start, float* end, float* total) {
    const Syms& S = Get();
    if (!S.ReplayMgrInstance) return false;
#ifdef _WIN32
    __try {
        void* mgr = S.ReplayMgrInstance();
        if (!mgr) return false;
        const uint8_t* inst = *(uint8_t**)((uint8_t*)mgr + off::kReplayMgrActiveInst);
        if (!inst) return false;
        const float t    = *(const float*)(inst + off::kReplayInstTotalTime);
        const float real = *(const float*)(inst + off::kReplayInstRealTotal);
        const float cs   = *(const float*)(inst + off::kReplayInstClipStart);
        const float ce   = *(const float*)(inst + off::kReplayInstClipEnd);
        if (!(t > 0.f && t < 1e6f) || !(real >= 0.f && real < 1e6f)) return false;
        const float shift = real - t;                       // what the head of the recording has lost
        auto conv = [&](float marker, float unset) {
            if (!(marker == marker) || fabsf(marker - (-1.0f)) <= 1e-8f) return unset;
            float v = marker - shift;
            if (v < 0.f) v = 0.f;
            if (v > t) v = t;
            return v;
        };
        float a = conv(cs, 0.f), b = conv(ce, t);
        if (b < a) b = a;
        if (start) *start = a;
        if (end)   *end = b;
        if (total) *total = t;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    return false;
#endif
}

bool ReplayPlayTime(float* cur, float* total) {
    const Syms& S = Get();
    if (!S.ReplayMgrInstance) return false;
#ifdef _WIN32
    __try {
        void* mgr = S.ReplayMgrInstance();
        if (!mgr) return false;
        void* inst = *(void**)((uint8_t*)mgr + off::kReplayMgrActiveInst);
        if (!inst) return false;
        const float c = *(const float*)((uint8_t*)inst + off::kReplayInstCurTime);
        const float t = *(const float*)((uint8_t*)inst + off::kReplayInstTotalTime);
        if (!(c >= 0.f && c < 1e6f) || !(t > 0.f && t < 1e6f)) return false;
        if (cur) *cur = c;
        if (total) *total = t;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    return false;
#endif
}
uint8_t LastLiveReplayMode() { return g_lastLiveReplayMode; }

// The loader owns the MinHook trampoline for ASkaterCharacterBase's replay-mode handler; it registers
// it here so game-side code can invoke the game's OWN transition on a specific skater -- the full
// restore (GlobalAnimRateScale back to 1, component states, all of it), not a hand-rebuilt subset.
static void (*g_skaterReplayModeFn)(void*, uint8_t) = nullptr;
void SetSkaterReplayModeCaller(void (*fn)(void*, uint8_t)) { g_skaterReplayModeFn = fn; }
bool CallSkaterReplayMode(void* skater, uint8_t mode) {
    if (!g_skaterReplayModeFn || !skater) return false;
#ifdef _WIN32
    __try { g_skaterReplayModeFn(skater, mode); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    return false;
#endif
}

static const int kProxyRefs = 16;                       // the peer cap
struct ProxyRef { void* actor = nullptr; void* board = nullptr; };
static ProxyRef g_proxyRefs[kProxyRefs];

// NO EXPIRY -- see the header. An entry lives exactly as long as the proxy actor does.
void NoteProxyActor(void* actor, void* board) {
    if (!actor) return;
    ProxyRef* free_ = nullptr;
    for (auto& p : g_proxyRefs) {
        if (p.actor == actor) { p.board = board; return; }      // refresh the board link, idempotent
        if (!free_ && !p.actor) free_ = &p;
    }
    if (free_) { free_->actor = actor; free_->board = board; }
}
void DropProxyActor(void* actor) {
    if (!actor) return;
    for (auto& p : g_proxyRefs) if (p.actor == actor) { p.actor = nullptr; p.board = nullptr; }
}
bool IsProxyActor(void* a) {
    if (!a) return false;
    for (const auto& p : g_proxyRefs)
        if (p.actor && (p.actor == a || (p.board && p.board == a))) return true;
    return false;
}
// The SKATER an actor belongs to: itself, or the rider if `a` is a proxy's board. The canonical key
// for anything stored per peer -- a board and its rider are one player.
void* ProxyOwnerOf(void* a) {
    if (!a) return nullptr;
    for (const auto& p : g_proxyRefs)
        if (p.actor && (p.actor == a || (p.board && p.board == a))) return p.actor;
    return nullptr;
}
void* ProxyBoardOf(void* skater) {
    if (!skater) return nullptr;
    for (const auto& p : g_proxyRefs) if (p.actor == skater) return p.board;
    return nullptr;
}
int ProxyRefCount() { return kProxyRefs; }
bool ProxyRefAt(int i, void** actor, void** board) {
    if (i < 0 || i >= kProxyRefs) return false;
    const ProxyRef& p = g_proxyRefs[i];
    if (!p.actor) return false;
    if (actor) *actor = p.actor;
    if (board) *board = p.board;
    return true;
}

// =====================================================================================================
// CRANK DEF <-> INDEX. The FCrankDefinition the skater points at lives in the tricks database's
// _crankList (heap TArray inside a shared asset); its INDEX is the only identity that survives the
// wire. Resolution runs through the LOCAL controller on both ends.
// =====================================================================================================
static void* g_localController = nullptr;
void SetLocalController(void* pc) { g_localController = pc; }
// Is the game's pause menu on screen right now? The one liveness signal the menu code has -- without
// it, refreshing a page from the frame pump means touching a widget pointer that may be long gone.
bool PauseMenuOpen() {
    if (!g_syms.PauseMenuShown || !g_localController) return false;
    __try { return g_syms.PauseMenuShown(g_localController); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// =====================================================================================================
// WORLD -> SCREEN. Everything the floating player names need to know about the camera, asked of the
// engine rather than reconstructed: a hand-rolled projection would have to reproduce the game's FOV,
// aspect handling and any constrained view rect, and would be wrong the first time one of them changed.
// =====================================================================================================
bool ViewportSize(int* outW, int* outH) {
    if (!g_syms.GetViewportSize || !g_localController) return false;
    int x = 0, y = 0;
    __try { g_syms.GetViewportSize(g_localController, &x, &y); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (x <= 0 || y <= 0) return false;                 // the function's own "cannot know yet"
    if (outW) *outW = x;
    if (outH) *outH = y;
    return true;
}

bool ProjectWorldToViewport(const float world[3], float outPx[2], float* outDistCm) {
    if (!g_syms.ProjectToScreen || !g_localController || !world) return false;
    float xyd[3] = {0, 0, 0};
    bool ok = false;
    // viewportRelative = false: the answer wanted is a position in the viewport the game is actually
    // rendering, which is what the caller normalises against the viewport SIZE above.
    __try { ok = g_syms.ProjectToScreen(g_localController, world, xyd, false); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!ok) return false;                              // behind the camera, or no view to project into
    if (outPx) { outPx[0] = xyd[0]; outPx[1] = xyd[1]; }
    if (outDistCm) *outDistCm = xyd[2];
    return true;
}

// Same projection data as ProjectToScreen, but keep the signed direction when W <= 0.
// ULocalPlayer::GetProjectionData fills FSceneViewProjectionData: origin at 0,
// rotation matrix at 0x10, projection at 0x50, constrained rect at 0xa0.
// These are the existing ProjectToScreen call's engine ABI, not skater state.
bool ProjectNameToEdge(const float world[3], float outPx[2], float* outDistCm) {
    if (!g_localController || !world || !outPx) return false;
    __try {
        void* player = *(void**)((uint8_t*)g_localController + off::kPcLocalPlayer);
        if (!player || !IsObjectOfClass(player, "LocalPlayer")) return false;
        uint8_t* client = *(uint8_t**)((uint8_t*)player + off::kLocalViewportClient);
        if (!client) return false;
        void* viewport = *(void**)(client + off::kClientViewport);
        if (!viewport) return false;
        alignas(16) uint8_t data[0xb0] = {};
        using ProjectionFn = bool (*)(void*, void*, int, void*);
        auto getProjection = (ProjectionFn)(*(void***)player)[off::kProjectionVtable / 8];
        if (!getProjection(player, viewport, 0, data)) return false;
        const float* origin = (const float*)(data + off::kProjectionOrigin);
        const float* rotation = (const float*)(data + off::kProjectionRotation);
        const float* projection = (const float*)(data + off::kProjectionMatrix);
        return NameEdgeProjection(world, origin, rotation, projection,
                                  (const int*)(data + off::kProjectionRect), outPx, outDistCm);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool ActorHeadPoint(void* actor, float headroomCm, float out[3]) {
    if (!actor || !out) return false;
    __try {
        void* root = *(void**)((uint8_t*)actor + off::kActorRootComp);
        if (!root) return false;
        memcpy(out, (uint8_t*)root + off::kCompPos, 12);
        float half = *(float*)((uint8_t*)root + off::kCapsuleHalfHeight);
        // A skater capsule is on the order of a metre. Anything else means the root is not a capsule
        // (or the read went somewhere it should not have), so fall back rather than trust it -- the
        // plate ends up in roughly the right place either way.
        if (!(half > 20.0f && half < 300.0f)) half = 90.0f;
        out[2] += half + headroomCm;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

#ifdef _WIN32
// data ptr + sane count of the local DB's _crankList, or false. One SEH frame around the whole walk.
static bool crankList(uint8_t** dataOut, int* numOut) {
    __try {
        if (!g_localController) return false;
        uint8_t* db = *(uint8_t**)((uint8_t*)g_localController + off::kPcTricksDb);
        if (!db) return false;
        uint8_t* data = *(uint8_t**)(db + off::kDbCrankList);
        const int num = *(int*)(db + off::kDbCrankList + 8);
        if (!data || num <= 0 || num > 256) return false;   // a handful of stances is the real shape
        *dataOut = data; *numOut = num;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

int CrankIndexFromPtr(void* crankDef) {
    uint8_t* data; int num;
    if (!crankDef || !crankList(&data, &num)) return -1;
    const intptr_t d = (intptr_t)((uint8_t*)crankDef - data);
    if (d < 0 || d % off::kCrankDefSize != 0) return -1;
    const intptr_t idx = d / off::kCrankDefSize;
    return (idx < num) ? (int)idx : -1;
}

void* CrankPtrFromIndex(int idx) {
    uint8_t* data; int num;
    if (idx < 0 || !crankList(&data, &num) || idx >= num) return nullptr;
    return data + (intptr_t)idx * off::kCrankDefSize;
}

// ---- TYPE IDENTITY -----------------------------------------------------------------------------------
// The class chain walk. Depth is capped because the input is attacker-influenced: if a wrong-typed hit
// happens to make SuperStruct point into garbage, the walk must end rather than wander. UE class
// hierarchies here are a handful deep, so 16 is generous by an order of magnitude.
// MEMOISED BY CLASS POINTER, and it has to be: `fnameToAscii` LEAKS its FString by design, which is
// fine for a one-off but not for the audio path, which validates a cue every time a sound starts.
// A process contains a bounded number of classes, so caching pointer -> name makes the leak one FString
// per distinct UClass ever seen. A full cache stops caching rather than evicting: a wrong answer would
// be worse than a slow one.
static struct { void* cls; char name[96]; } g_classNames[96];
static int g_nClassNames = 0;
static const char* classNameCached(void* cls) {
    for (int i = 0; i < g_nClassNames; i++) if (g_classNames[i].cls == cls) return g_classNames[i].name;
    if (g_nClassNames >= (int)(sizeof(g_classNames)/sizeof(g_classNames[0]))) return nullptr;
    char name[96];
    if (!fnameToAscii((uint8_t*)cls + off::kObjNamePrivate, name, sizeof(name))) return nullptr;
    g_classNames[g_nClassNames].cls = cls;
    strncpy_s(g_classNames[g_nClassNames].name, name, _TRUNCATE);
    return g_classNames[g_nClassNames++].name;
}

bool IsObjectOfClass(void* obj, const char* className) {
    const Syms& S = Get();
    if (!obj || !className || !*className || !S.FNameToString) return false;
    __try {
        void* cls = *(void**)((uint8_t*)obj + off::kObjClassPrivate);
        // Depth is capped because the input is attacker-influenced: if a wrong-typed hit makes
        // SuperStruct point into garbage, the walk must END rather than wander. Real hierarchies here
        // are a handful deep.
        for (int depth = 0; cls && depth < 16; depth++) {
            const char* name = classNameCached(cls);
            if (name && !_stricmp(name, className)) return true;
            cls = *(void**)((uint8_t*)cls + off::kStructSuperStruct);
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// data ptr + sane count of the local DB's _flipTricks, or false. Mirrors crankList exactly.
static bool flipTrickList(void*** dataOut, int* numOut) {
    __try {
        if (!g_localController) return false;
        uint8_t* db = *(uint8_t**)((uint8_t*)g_localController + off::kPcTricksDb);
        if (!db) return false;
        void** data = *(void***)(db + off::kDbFlipTricks);
        const int num = *(int*)(db + off::kDbFlipTricks + 8);
        if (!data || num <= 0 || num > 4096) return false;
        *dataOut = data; *numOut = num;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool FlipTrickListAvailable() { void** d; int n; return flipTrickList(&d, &n); }

// ---- the self-check registry. Tiny and fixed: one entry per expectation the mod holds.
//
// A SUCCESS is final: the expectation is proven and nothing later can un-prove it. A FAILURE is not,
// and must not be, because the sample can be meaningless through no fault of the expectation --
// `_currentGrindDef` and `_targetGrindDef` only hold a real definition WHILE GRINDING, and outside a
// grind they keep a stale pointer to a destroyed object. Reading its class gives garbage, and
// condemning the gate on that one read disabled grind-name checking for the entire session, every
// session. So a failure only counts once it has repeated: a wrong expectation fails every time and
// still gets caught, while one stale read costs nothing.
static struct GateState { const char* what; bool trusted; bool checked; int fails; } g_gates[] = {
    { "FlipTrickDefinition",    true, false, 0 },
    { "GrindOrSlideDefinition", true, false, 0 },
    { "SoundBase",              true, false, 0 },
};
static const int kGateFailsToCondemn = 4;
static GateState* gateFind(const char* what) {
    if (!what) return nullptr;
    for (auto& g : g_gates) if (!strcmp(g.what, what)) return &g;
    return nullptr;
}
bool GateTrusted(const char* what) {
    const GateState* g = gateFind(what);
    return g ? g->trusted : true;            // an unregistered gate is nobody's business to veto
}
void GateSelfCheck(const char* what, bool localPassed, void (*logf)(const char*)) {
    GateState* g = gateFind(what);
    if (!g || g->checked) return;            // already settled; this runs on a hot path
    if (localPassed) {                       // proven -- final, and say nothing
        g->checked = true;
        return;
    }
    if (++g->fails < kGateFailsToCondemn) return;   // one bad sample is not evidence
    g->checked = true;
    g->trusted = false;
    if (logf) {
        char m[320];
        snprintf(m, sizeof(m),
                 "[gate] *** '%s' REJECTED THE LOCAL PLAYER'S OWN OBJECT %d times -- the expectation is "
                 "wrong, not the peer. Gate DISABLED for this run (peer names of this kind go "
                 "unchecked). Fix the class name or the lookup.", what, g->fails);
        logf(m);
    }
}

bool IsKnownFlipTrickDef(void* obj) {
    void** data; int num;
    if (!obj || !flipTrickList(&data, &num)) return false;
    __try {
        for (int i = 0; i < num; i++) if (data[i] == obj) return true;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

int BoardMovementMode(void* board) {
    if (!board) return -1;
    __try {
        // The accessor pair ASkateboardEx::Tick's own audio gate uses, reproduced exactly:
        //   iface = board + 0x280 ; move = iface->vtbl[0x108]() ; mode = move->vtbl[0x1b0]()
        void*  iface = (uint8_t*)board + off::kBoardIface;
        void** ivt   = *(void***)iface;
        if (!ivt) return -1;
        using GetMoveFn = void* (*)(void*);
        void* mv = ((GetMoveFn)ivt[off::kIVtblGetBoardMove / 8])(iface);
        if (!mv) return -1;
        void** mvt = *(void***)mv;
        if (!mvt) return -1;
        using GetModeFn = uint8_t (*)(void*);
        return (int)((GetModeFn)mvt[off::kMVtblGetMoveMode / 8])(mv);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // Fallback: the derived offset off the movement component. Unknown (-1) if even that fails --
    // callers treat unknown as "not in hand", the harmless direction.
    __try {
        void* mv = *(void**)((uint8_t*)board + off::kBoardMoveComp);
        if (mv) return (int)*(uint8_t*)((uint8_t*)mv + off::kBoardMoveMode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return -1;
}
#else
int   CrankIndexFromPtr(void*) { return -1; }
void* CrankPtrFromIndex(int) { return nullptr; }
int   BoardMovementMode(void*) { return -1; }
#endif

void FormatPhysAnimProbe(const PhysAnimProbe& p, char* out, int cap) {
    char comp[64];
    if (!p.comp) snprintf(comp, sizeof(comp), "NONE");
    else snprintf(comp, sizeof(comp), "%s(%s)", p.bound ? "bound" : "UNBOUND", p.how);
    snprintf(out, cap, "physOn=%d comp=%s bodies=%d sim=%d live=%d coll=%d/%d/%d(phys/query/none) "
                       "blend avg=%.2f max=%.2f",
             p.physOn, comp, p.bodies, p.simBodies, p.liveBodies,
             p.physColl, p.queryColl, p.noColl, p.avgBlend, p.maxBlend);
}

}} // namespace omp::game
