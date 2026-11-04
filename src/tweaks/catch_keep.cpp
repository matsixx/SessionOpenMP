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
//
// =====================================================================================================
// SessionTweaks -- CAUGHT FOOT STAYS CAUGHT (CatchKeepFoot, on by default)
//
// USkateboardExMovementComponent::UpdateFeetCatchInfo picks the catching foot every frame. While the orient state
// names a foot, that is the foot your stick asked for. When the state goes back to 0 -- the stick let go, some 100 ms
// into most catches, with the catch itself running on to the touchdown -- it falls back to the foot the trick's
// definition names (UFlipTrickDefinition +0x50). The catching foot's ratio is 1 and the other foot's is
// _catchTotalTime / OtherFootCatchTime (0.15 s). So if you caught with the foot the trick does not name, the two swap
// at that moment: your foot falls from 1 to about 0.3-0.6, leaves the board for its animated pose and climbs back,
// while the other foot snaps on. RGS_HardFlip names the left foot, so a frontside flip caught with the back foot
// shows it every time.
//
// With this on, for the length of that one call the definition names the foot you caught with, so the game's own
// rule keeps it caught and the other foot keeps ramping. The definition is a shared asset: it goes back straight
// after the call. Manual catch and one-foot catches only (orient state 1 or 2), so grind and manual orients and
// two-stick catches stay the game's, and an ollie's orient is left alone.
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "tweaks_common.h"
#include "ui/menu_ext.h"
#include "catch_keep.h"
#include "catch_tweaks.h"    // CatchTweaks_Skater
#include "foot_place.h"      // FootPlace_AnimInstance
#include "foot_steer.h"      // FootSteer_AirTrick -- an ollie is asked of the trick, not of the board's flags
#include "MinHook.h"
#include <cmath>

static const char* SIG_UPDATE_FEET_CATCH_INFO =   // USkateboardExMovementComponent::UpdateFeetCatchInfo
    "40 57 48 81 EC D0 00 00 00 48 83 B9 40 03 00 00 00 48 8B F9 44 0F 29 4C 24 70 44 0F 28 C9 0F 84";
enum {
    MC_SKATER = 0x340,
    MC_MOVE_MODE = 0x534, MOVEMENT_MODE_AIR = 3,
    MC_LEFT_FOOT_TYPE = 0x538, MC_LEFT_FOOT_RATIO = 0x53c,       // _leftFootCatchInfo
    MC_RIGHT_FOOT_TYPE = 0x540, MC_RIGHT_FOOT_RATIO = 0x544,     // _rightFootCatchInfo
    MC_FLAGS = 0x7e9, FLAG_CATCHING = 0x04,                      // _isBoardCatching runs to the touchdown
    SK_CURRENT_TRICK = 0x590,
    SK_CATCH_MODE = 0x63d, CATCH_MODE_MANUAL = 2,
    SK_CATCH_ORIENT = 0x63e,                                     // ECatchOrientState: 1 left foot, 2 right foot
    TRICK_CATCH_FOOT = 0x50,                                     // the definition's catching foot, as a regular rider
    AN_SKATER = 0x608, AN_IS_GOOFY = 0x304,
    FOOT_NONE = 0, FOOT_LEFT = 1, FOOT_RIGHT = 2,
};
typedef void (__fastcall* UpdateFeetCatchInfoFn)(void* movement, float deltaTime);

static int   g_on = 1;                   // CatchKeepFoot
static int   g_hooked = 0;
static void* g_original = nullptr;

void CatchKeep_ReadConfig(const char* buf) {
    g_on = TwkIniInt(buf, "CatchKeepFoot", 1) ? 1 : 0;
    TwkLog("[catchfoot] config: %s (the foot you caught with keeps the board when your stick lets go)", g_on ? "ON" : "off");
}
void CatchKeep_SaveConfig(char* buf, size_t cap) { TwkIniSetInt(buf, cap, "CatchKeepFoot", g_on); }
void CatchKeep_ResetDefaults() { g_on = 1; }

static double NowSeconds() {
    static LARGE_INTEGER frequency = {};
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER counter; QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
}
static const char* FootName(int foot) { return foot == FOOT_LEFT ? "LEFT" : "RIGHT"; }

static int    s_caughtFoot = FOOT_NONE;  // the foot the game raised first under your stick, this catch
static bool   s_stickLetGo = false;      // the orient state has gone back to 0 since
static bool   s_trickNamesOther = false; // ...and the trick names the other foot, so this catch is one worth reporting
static float  s_lowestRatio = 1.0f;      // your foot's lowest ratio from the let-go on
static float  s_lastLeftRatio = 0.0f, s_lastRightRatio = 0.0f;
static double s_catchStart = 0.0;

static bool CatchIsLive(void* movement, void* skater) {
    return twkB(movement, MC_MOVE_MODE) == MOVEMENT_MODE_AIR && (twkB(movement, MC_FLAGS) & FLAG_CATCHING) &&
           twkB(skater, SK_CATCH_MODE) == CATCH_MODE_MANUAL && FootSteer_AirTrick() != 0;
}

// The foot the trick names on this rider: ConvertCatchFootToStance swaps left and right for a goofy one.
static int ToStance(int foot, void* anim) {
    return (twkB(anim, AN_IS_GOOFY) && (foot == FOOT_LEFT || foot == FOOT_RIGHT)) ? 3 - foot : foot;
}
static void* StanceAnim(void* skater) {
    void* anim = FootPlace_AnimInstance();
    return (anim && twkP(anim, AN_SKATER) == skater) ? anim : nullptr;
}

static uint8_t* BeforeCall(void* movement, uint8_t* savedFoot) {
    void* skater = twkP(movement, MC_SKATER);
    if (!g_on || !skater || skater != CatchTweaks_Skater()) return nullptr;
    if (s_caughtFoot == FOOT_NONE || twkB(skater, SK_CATCH_ORIENT) != 0 || !CatchIsLive(movement, skater)) return nullptr;
    void* trick = twkP(skater, SK_CURRENT_TRICK);
    void* anim = StanceAnim(skater);
    if (!trick || !anim) return nullptr;
    uint8_t* trickFoot = (uint8_t*)trick + TRICK_CATCH_FOOT;
    *savedFoot = *trickFoot;
    *trickFoot = (uint8_t)ToStance(s_caughtFoot, anim);
    return trickFoot;
}

static void AfterCall(void* movement) {
    void* skater = twkP(movement, MC_SKATER);
    if (!skater || skater != CatchTweaks_Skater()) return;
    if (!CatchIsLive(movement, skater)) {
        if (s_stickLetGo && s_trickNamesOther)
            TwkLog("[catchfoot]   the %s foot's lowest ratio from the let-go to the landing: %.2f", FootName(s_caughtFoot), s_lowestRatio);
        s_caughtFoot = FOOT_NONE; s_stickLetGo = false; s_trickNamesOther = false;
        return;
    }
    const int state = twkB(skater, SK_CATCH_ORIENT);
    const float leftRatio = twkF(movement, MC_LEFT_FOOT_RATIO), rightRatio = twkF(movement, MC_RIGHT_FOOT_RATIO);
    if (state == 1 || state == 2) {
        // The game holds the other foot at 0 until the catching foot is on, and ramps it after, so the higher ratio
        // names the catching foot in any stance. Equal says nothing: keep what was seen.
        if (twkB(movement, MC_LEFT_FOOT_TYPE) && twkB(movement, MC_RIGHT_FOOT_TYPE)) {
            const int higher = rightRatio > leftRatio ? FOOT_RIGHT : leftRatio > rightRatio ? FOOT_LEFT : s_caughtFoot;
            if (s_caughtFoot == FOOT_NONE && higher != FOOT_NONE) s_catchStart = NowSeconds();
            s_caughtFoot = higher;
        }
        s_stickLetGo = false;
    } else if (state != 0) {
        s_caughtFoot = FOOT_NONE; s_stickLetGo = false; s_trickNamesOther = false;   // two sticks, a grind, a dark slide
    } else if (s_caughtFoot != FOOT_NONE) {
        const float caughtRatio = s_caughtFoot == FOOT_LEFT ? leftRatio : rightRatio;
        if (!s_stickLetGo) {
            s_stickLetGo = true;
            s_lowestRatio = caughtRatio;
            void* trick = twkP(skater, SK_CURRENT_TRICK);
            void* anim = StanceAnim(skater);
            const int trickFoot = (trick && anim) ? ToStance(twkB(trick, TRICK_CATCH_FOOT), anim) : s_caughtFoot;
            s_trickNamesOther = trickFoot != s_caughtFoot;
            if (s_trickNamesOther)
                TwkLog("[catchfoot] your stick let go %.0f ms into the catch: you caught with the %s foot, the trick names the %s -- %s "
                       "| ratios L %.2f R %.2f -> L %.2f R %.2f", (NowSeconds() - s_catchStart) * 1000.0, FootName(s_caughtFoot),
                       FootName(trickFoot), g_on ? "your foot stays caught" : "the game swaps them", s_lastLeftRatio, s_lastRightRatio,
                       leftRatio, rightRatio);
        } else if (caughtRatio < s_lowestRatio) s_lowestRatio = caughtRatio;
    }
    s_lastLeftRatio = leftRatio; s_lastRightRatio = rightRatio;
}

static void __fastcall hkUpdateFeetCatchInfo(void* movement, float deltaTime) {
    uint8_t* trickFoot = nullptr;
    uint8_t  savedFoot = 0;
    __try { trickFoot = BeforeCall(movement, &savedFoot); } __except (EXCEPTION_EXECUTE_HANDLER) { trickFoot = nullptr; }
    ((UpdateFeetCatchInfoFn)g_original)(movement, deltaTime);
    if (trickFoot) *trickFoot = savedFoot;
    __try { AfterCall(movement); } __except (EXCEPTION_EXECUTE_HANDLER) { s_caughtFoot = FOOT_NONE; }
}

void CatchKeep_Install() {
    uint8_t* at = TwkScanExe(SIG_UPDATE_FEET_CATCH_INFO);
    if (!at) { TwkLog("[catchfoot] UpdateFeetCatchInfo not found (game updated?) -- off"); return; }
    if (MH_CreateHook(at, (void*)&hkUpdateFeetCatchInfo, &g_original) != MH_OK || MH_EnableHook(at) != MH_OK) {
        g_original = nullptr; TwkLog("[catchfoot] hook failed on UpdateFeetCatchInfo -- off"); return;
    }
    g_hooked = 1;
    TwkLog("[catchfoot] installed: UpdateFeetCatchInfo @ %p", at);
}

void CatchKeep_DrawMenu(const OmpMenuApi* api) {
    if (!api) return;
    bool on = g_on != 0;
    if (api->Checkbox("Caught foot stays caught", &on)) { g_on = on ? 1 : 0; TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled(g_hooked ? "(off: when your stick lets go the game hands the catch to the foot the trick names, and your foot comes off the board for a moment; manual catch only)"
                                                : "(not available)");
}
