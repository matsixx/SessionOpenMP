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
// SessionTweaks -- BOARD END (CatchEndFromTarget, on by default)
//
// Each foot's catch socket is a fixed point on the deck (ASkateboardEx::_catchFootSocket_L / _R), and the left
// foot always takes the left one (USkaterAnimInstance::UpdateFootAnchors). Which END of the board that puts a
// foot on is decided inside ASkateboardEx::GetFlipperTransform: it asks the movement component's IsBoardReversed
// and, when true, hands the deck transform back turned half a turn. IsBoardReversed is a sign test, taken fresh
// on every call: forward(the REAL board) . forward(the base, _boardControllerQuat) < 0.
//
// The real board trails its target and wobbles as it settles, so a board caught near sideways -- 90 deg of yaw
// against the rider -- crosses that zero during the catch: back and forth (the socket leaps between the two
// ends), or once as the board settles (the foot is carried across to the far end).
//
// The landing does not use that test. OnMovementModeChanged rounds the TARGET yaw (_localAnimationRotator.Yaw,
// the yaw of the steering target against the base) to the nearest half turn and rebuilds the base from the real
// board, which makes "reversed" exactly "the rounded yaw is an odd half turn". So through a catch the two rules
// can disagree, and near sideways they do.
//
// With this on, IsBoardReversed is answered ONCE per catch, by the landing's rule -- cos(target yaw) < 0 at the
// moment the catch begins -- and that answer is held to the touchdown. The feet go to one end each and stay
// there: the lagging board has nothing to cross, and nothing that moves the target after the catch can swap
// them. At the touchdown the game's own test takes over. Manual catch only, like the rest of the catch fixes;
// outside a live catch the game's own answer is passed through untouched.
//
// THE FEET'S MEMORY. USkaterAnimInstance::UpdateFootAnchors does not place a foot on its target, it eases there:
// _lastLeftFootTargetLocation / _lastRightFootTargetLocation step a fraction (_footLeftIKSmoothing) of the way
// each frame, and the socket rotations slerp from their previous value by the same fraction. Both ends of the
// board swap places when the answer changes, so a foot whose eased target was built on the old answer starts the
// catch at the OTHER foot's end and glides across. The game has a one-frame switch for exactly this,
// _resetFeetIK: with it set, that frame's step is the whole way (and the function clears it). So when a catch
// begins on a different answer from the one the feet had been getting -- or the one they got changed a moment
// ago and the glide is still running -- the switch is set, and each foot starts from its own end.
//
// This hook runs every frame, so it also keeps the air's trick state for body_spin (whose own hook only runs
// while the body spins): the air count, whether a flip or shove has run in it, and how long ago the catch began.
//
// While this is on, foot_place's sideways socket hold -- a workaround for the same fault -- stands down.
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "tweaks_common.h"
#include "ui/menu_ext.h"
#include "board_end.h"
#include "catch_tweaks.h"    // CatchTweaks_Skater
#include "foot_place.h"      // FootPlace_AnimInstance -- the local skater's USkaterAnimInstance
#include "MinHook.h"
#include <cmath>
#include <intrin.h>

static const char* SIG_IS_BOARD_REVERSED =  // USkateboardExMovementComponent::IsBoardReversed
    "40 53 48 81 EC B0 00 00 00 48 8B D9 48 8B 89 00 02 00 00 48 81 C1 88 02 00 00 48 8B 01";
// ASkateboardEx::GetFlipperTransform -- the caller that turns the answer into the feet's ends (never hooked: its
// address tells which calls of IsBoardReversed are the feet's).
static const char* SIG_FLIPPER_TRANSFORM =
    "48 89 5C 24 08 57 48 83 EC 40 48 8B 01 48 8B FA 48 8D 54 24 30 48 8B D9 ?? ?? ?? 48 8B 03 48 8B CB";
enum {
    FLIPPER_FN_SIZE = 0x13c,
    AN_SKATER = 0x608, AN_RESET_FEET_IK = 0x5f8,   // USkaterAnimInstance::_skater, ::_resetFeetIK
    MC_IFACE = 0x138,          // IsBoardReversed is called on the interface inside the movement component
    MC_SKATER = 0x340,
    MC_MOVE_MODE = 0x534,      // _movementMode: 3 = in the air
    MC_ROTATOR = 0x620,        // _localAnimationRotator: pitch, yaw, roll
    MC_FLAGS = 0x7e9, FL_CATCHING = 0x04, FL_FREE = 0x28,   // catching; flipping | rotating = off the feet
    SK_CATCH_MODE = 0x63d,     // ECatchMode: 2 = manual
};
typedef bool (__fastcall* IsReversedFn)(void* iface);

static int   g_on = 1;                   // CatchEndFromTarget
static int   g_ok = 0;
static void* g_orig = nullptr;
static uint8_t* g_flipperFn = nullptr;

void BoardEnd_ReadConfig(const char* buf) {
    g_on = TwkIniInt(buf, "CatchEndFromTarget", 1) ? 1 : 0;
    TwkLog("[boardend] config: %s (through a catch, the feet take the ends the landing will give them)", g_on ? "ON" : "off");
}
void BoardEnd_SaveConfig(char* buf, size_t cap) { TwkIniSetInt(buf, cap, "CatchEndFromTarget", g_on); }
void BoardEnd_ResetDefaults() { g_on = 1; }
bool BoardEnd_On() { return g_on != 0 && g_ok != 0; }

static double NowS() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return (double)q.QuadPart / (double)f.QuadPart;
}

// ---- the air's trick state (for body_spin)
static int    s_airSerial = 0;           // counts airs
static bool   s_inAir = false, s_trickSeen = false, s_catching = false;
static double s_catchT = 0.0, s_seenT = 0.0;

bool BoardEnd_AirState(int* airSerial, bool* trickSeen, double* catchAgeSec) {
    const double now = NowS();
    if (!g_ok || !s_inAir || now - s_seenT > 0.25) return false;
    if (airSerial) *airSerial = s_airSerial;
    if (trickSeen) *trickSeen = s_trickSeen;
    if (catchAgeSec) *catchAgeSec = s_catching ? now - s_catchT : -1.0;
    return true;
}

// ---- the feet's memory: the answer GetFlipperTransform last got, and when that last changed
static const double kFeetSettleS = 0.25;         // an eased foot target is still on its way for about this long
static bool   s_feetKnown = false, s_feetAns = false;
static double s_feetChangeT = 0.0;

static bool ResetFeetIK(void* sk) {
    void* an = FootPlace_AnimInstance();
    if (!an || twkP(an, AN_SKATER) != sk) return false;
    *((uint8_t*)an + AN_RESET_FEET_IK) = 1;
    return true;
}

// One line per catch: what was answered, and how the game's own test behaved over the same calls.
static bool  s_live = false, s_answer = false;
static int   s_calls = 0, s_disagree = 0, s_rawChanges = 0, s_offSide = 0;
static bool  s_rawLast = false, s_sideLast = false;
static float s_yaw0 = 0.0f, s_yawN = 0.0f;

static void Report() {
    TwkLog("[boardend] catch over: %d calls, answered %s from the catch to the touchdown | target yaw %.1f -> %.1f%s | "
           "the game's own test disagreed on %d call%s and changed its answer %d time%s",
           s_calls, s_answer ? "REVERSED" : "not reversed", s_yaw0, s_yawN,
           s_sideLast != s_answer ? " -- ENDED ON THE OTHER SIDE OF SIDEWAYS: the landing rounds the other way" : "",
           s_disagree, s_disagree == 1 ? "" : "s", s_rawChanges, s_rawChanges == 1 ? "" : "s");
    if (s_offSide) TwkLog("[boardend]   (the target was on the other side of sideways on %d of those calls)", s_offSide);
}

static bool Decide(void* iface, bool raw, bool fromFeet) {
    void* comp = (uint8_t*)iface - MC_IFACE;
    void* sk = twkP(comp, MC_SKATER);
    if (!sk || sk != CatchTweaks_Skater()) return raw;
    const int mode = twkB(comp, MC_MOVE_MODE), fl = twkB(comp, MC_FLAGS);
    const double now = NowS();
    if (mode != 3) { s_inAir = false; s_trickSeen = false; s_catching = false; }
    else {
        if (!s_inAir) { s_inAir = true; s_airSerial++; s_trickSeen = false; s_catching = false; }
        if (fl & FL_FREE) s_trickSeen = true;
        const bool c = (fl & FL_CATCHING) != 0;
        if (c && !s_catching) s_catchT = now;
        s_catching = c;
    }
    s_seenT = now;

    const bool live = g_on && mode == 3 && (fl & FL_CATCHING) && twkB(sk, SK_CATCH_MODE) == 2;
    bool out = raw;
    if (!live) {
        if (s_live) { s_live = false; Report(); }
    } else {
        const float yaw = twkF(comp, MC_ROTATOR + 4);
        if (!(yaw == yaw) || fabsf(yaw) > 100000.0f) out = s_live ? s_answer : raw;
        else {
            const bool side = cosf(yaw * 0.0174532925f) < 0.0f;         // where the target is on this call
            if (!s_live) {
                s_live = true; s_answer = side; s_calls = s_disagree = s_rawChanges = s_offSide = 0;
                s_yaw0 = yaw; s_rawLast = raw;
                // The feet's eased targets were built on what the feet had been told: start them over if that
                // was the other answer, or if it changed so recently that the glide is still running.
                const bool other = s_feetKnown && s_feetAns != s_answer;
                const double since = s_feetKnown ? now - s_feetChangeT : 1e9;
                const bool reset = (other || since < kFeetSettleS) && ResetFeetIK(sk);
                char f[96];
                if (other) snprintf(f, sizeof(f), "the feet had the other answer");
                else if (since < kFeetSettleS) snprintf(f, sizeof(f), "the feet's answer changed %.0f ms ago", since * 1000.0);
                else snprintf(f, sizeof(f), "the feet already had it");
                TwkLog("[boardend] catch: target yaw %.1f against the rider -> %s, held to the touchdown (the game's own test "
                       "says %s) | %s%s", yaw, side ? "REVERSED" : "not reversed", raw ? "reversed" : "not reversed", f,
                       reset ? " -> feet started over on their own ends" : "");
            }
            s_calls++; s_yawN = yaw; s_sideLast = side;
            if (side != s_answer) s_offSide++;
            if (raw != s_answer) s_disagree++;
            if (raw != s_rawLast) { s_rawChanges++; s_rawLast = raw; }
            out = s_answer;
        }
    }
    if (fromFeet) {
        if (s_feetKnown && out != s_feetAns) s_feetChangeT = now;
        s_feetAns = out; s_feetKnown = true;
    }
    return out;
}

static bool __fastcall hkIsBoardReversed(void* iface) {
    const bool raw = ((IsReversedFn)g_orig)(iface);
    if (!iface) return raw;
    // Which calls are the feet's: the ones made from inside GetFlipperTransform. Unknown = all of them.
    const uint8_t* ra = (const uint8_t*)_ReturnAddress();
    const bool fromFeet = !g_flipperFn || (ra >= g_flipperFn && ra < g_flipperFn + FLIPPER_FN_SIZE);
    bool out = raw;
    __try { out = Decide(iface, raw, fromFeet); } __except (EXCEPTION_EXECUTE_HANDLER) { out = raw; }
    return out;
}

void BoardEnd_Install() {
    uint8_t* at = TwkScanExe(SIG_IS_BOARD_REVERSED);
    if (!at) { TwkLog("[boardend] IsBoardReversed not found (game updated?) -- off"); return; }
    if (MH_CreateHook(at, (void*)&hkIsBoardReversed, &g_orig) != MH_OK || MH_EnableHook(at) != MH_OK) {
        g_orig = nullptr; TwkLog("[boardend] hook failed on IsBoardReversed -- off"); return;
    }
    g_flipperFn = TwkScanExe(SIG_FLIPPER_TRANSFORM);
    g_ok = 1;
    TwkLog("[boardend] installed: IsBoardReversed @ %p, GetFlipperTransform @ %p%s", at, (void*)g_flipperFn,
           g_flipperFn ? "" : " (not found: every call counts as the feet's)");
}

void BoardEnd_DrawMenu(const OmpMenuApi* api) {
    if (!api) return;
    bool on = g_on != 0;
    if (api->Checkbox("Feet take the end the board will land on", &on)) { g_on = on ? 1 : 0; TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled(g_ok ? "(each foot's end of the board is decided once, as you catch, and held until you land; manual catch only)"
                                            : "(not available)");
}
