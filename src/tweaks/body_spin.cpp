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
// SessionTweaks -- DECOUPLE BOARD AND BODY (BodySpinFreeBoard, off by default)
//
// The game spins the rider and the board together. USkaterMovementComponent::UpdateInAirRotation turns the
// skater's capsule by the spin rate (SkaterConfig's BodyRotationCurveSkater) and, through the board movement
// component's RotateBody, the board's base orientation (_boardControllerQuat, BodyRotationCurveBoard). The board's
// in-air target is built on that base -- GetLocalAnimatorBoardQuat: base-up-yaw(_localAnimationRotator.Yaw) *
// base * pitch * roll -- so the board turns with the body through any flip, and a kickflip under a body 180 is a
// 180 kickflip for free.
//
// With this on, from the moment the board leaves the feet in an air (a flip or a shove has started) until it is
// caught, the yaw the body's spin adds to the base is taken back out of the rotator's yaw. That slot is the shove's, about the same axis, so
// the two cancel exactly: the board keeps its own heading and only a shove turns it. The base still follows the
// body, which keeps every later step on a state the game already knows -- the board sits where a shove of (shove
// minus body spin) would have left it. The landing rounds that to the nearest half turn against the body and
// rebuilds the base from the real board (OnMovementModeChanged), so a board left behind by a body 180 lands
// reversed under a switch stance, the same as a body varial.
//
// The catch ends it: BodySpinCatchWindowMs after the catch begins (0 = at once) the feet are on the board, and
// the body's spin turns it as the game does. Inside that window the board is never carried across sideways
// against the rider -- the feet took their ends at the catch (board_end).
//
// Left alone: a plain ollie (the board never leaves the feet, so it turns with the body -- _isBoardRolling is set
// through an ollie and does not count as leaving the feet), the game's own catch-orient and leg-work turns of the
// base (they pass false for RotateBody's second argument), and its align-to-travel turn
// (_isMatchingRotationToMovementDirection).
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "tweaks_common.h"
#include "ui/menu_ext.h"
#include "body_spin.h"
#include "catch_tweaks.h"    // CatchTweaks_Skater
#include "board_end.h"       // BoardEnd_AirState -- the air's trick state, watched every frame
#include "MinHook.h"
#include <cmath>

static const char* SIG_ROTATE_BODY =        // USkateboardExMovementComponent::RotateBody
    "48 89 5C 24 08 57 48 83 EC 70 F3 0F 10 A9 8C 04 00 00 48 8B C2 F3 0F 10 A1 88 04 00 00 48 8D 54 24 20";
enum {
    MC_IFACE = 0x138,          // the interface RotateBody is called on sits here inside the movement component
    MC_SKATER = 0x340,
    MC_MOVE_MODE = 0x534,      // _movementMode: 3 = in the air
    MC_ROTATOR = 0x620,        // _localAnimationRotator: pitch, yaw (the shove), roll (the flip)
    MC_INAIR_TIME = 0x798,     // _inAirTime: counts up through an air, zeroed on a mode change
    MC_FLAGS = 0x7e9,          // bit 2 catching, 3 flipping, 4 rolling (set through a plain ollie), 5 rotating
    MC_FLAGS2 = 0x7ea,         // bit 2 _isMatchingRotationToMovementDirection
    FL_FREE = 0x28, FL_CATCHING = 0x04,       // off the feet = flipping or rotating, until the catch
    FL_MATCH_TRAVEL = 0x04,
};
typedef void (__fastcall* RotateBodyFn)(void* iface, const float* rot, bool withCatchBase);

static int   g_on = 0;                   // BodySpinFreeBoard
static int   g_windowMs = 60;            // BodySpinCatchWindowMs -- how long past the catch the board stays its own
static int   g_ok = 0;
static void* g_orig = nullptr;

void BodySpin_ReadConfig(const char* buf) {
    g_on = TwkIniInt(buf, "BodySpinFreeBoard", 0) ? 1 : 0;
    g_windowMs = TwkIniInt(buf, "BodySpinCatchWindowMs", 60);
    if (g_windowMs < 0) g_windowMs = 0; else if (g_windowMs > 1000) g_windowMs = 1000;
    TwkLog("[freeboard] config: %s (the body's in-air spin leaves a board that is off the feet alone; %d ms past the catch)",
           g_on ? "ON" : "off", g_windowMs);
}
void BodySpin_SaveConfig(char* buf, size_t cap) {
    TwkIniSetInt(buf, cap, "BodySpinFreeBoard", g_on);
    TwkIniSetInt(buf, cap, "BodySpinCatchWindowMs", g_windowMs);
}
void BodySpin_ResetDefaults() { g_on = 0; g_windowMs = 60; }
bool BodySpin_Enabled() { return g_on != 0; }
void BodySpin_SetEnabled(bool on) { g_on = on ? 1 : 0; TwkMarkDirty(); }

static double NowS() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return (double)q.QuadPart / (double)f.QuadPart;
}

static bool   s_free = false;            // a flip or shove has run in this air: the board has left the feet
static int    s_serial = -1;             // board_end's air count at the last step
static float  s_airT = 0.0f;             // the last _inAirTime seen
static double s_airStart = 0.0;          // wall clock minus _inAirTime: the same value all through one air
static bool   s_catchSeen = false;       // this hook's own catch edge, used when board_end is not watching
static double s_catchT = 0.0;
static float  s_taken = 0.0f;            // deg of body spin kept off the board in this air
static double s_logT = 0.0;

static void Step(void* comp, const float* q) {
    if (twkB(comp, MC_MOVE_MODE) != 3) { s_free = false; s_catchSeen = false; s_taken = 0.0f; return; }
    const double now = NowS();
    const float airT = twkF(comp, MC_INAIR_TIME);
    const int fl = twkB(comp, MC_FLAGS);
    const bool catching = (fl & FL_CATCHING) != 0;
    int serial = 0; bool trick = false; double catchAge = -1.0;
    if (BoardEnd_AirState(&serial, &trick, &catchAge)) {
        if (serial != s_serial) { s_serial = serial; s_free = false; s_taken = 0.0f; }
        if (catching && catchAge < 0.0) catchAge = 0.0;                 // this call saw the catch first
    } else {
        // Not watched from board_end: this hook only runs while the body is spinning, so the air is told apart by
        // when it began (_inAirTime counts up through an air, so now - _inAirTime holds still inside one), and the
        // catch is timed from the first call that sees it.
        const double start = now - (double)airT;
        if (airT < s_airT || fabs(start - s_airStart) > 0.15) { s_free = false; s_catchSeen = false; s_taken = 0.0f; }
        s_airStart = start;
        if (!catching) s_catchSeen = false;
        else if (!s_catchSeen) { s_catchSeen = true; s_catchT = now; }
        catchAge = catching ? now - s_catchT : -1.0;
    }
    s_airT = airT;
    if ((fl & FL_FREE) || trick) s_free = true;
    if (!s_free) return;
    if (catching && catchAge * 1000.0 >= (double)g_windowMs) return;     // caught: the board turns with the body again
    if (twkB(comp, MC_FLAGS2) & FL_MATCH_TRAVEL) return;
    // The yaw RotateBody turned the base by: the same FQuat::Rotator yaw the game takes from this quat.
    const float yaw = atan2f(2.0f * (q[3] * q[2] + q[0] * q[1]), 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2])) * 57.2957795f;
    if (!(yaw == yaw) || fabsf(yaw) > 60.0f) return;                    // one frame's turn, never a jump
    float* ry = (float*)((uint8_t*)comp + MC_ROTATOR + 4);
    const float y0 = *ry;
    float y = fmodf(y0 - yaw, 360.0f);
    if (y < 0.0f) y += 360.0f;                                          // the game keeps this yaw in [0, 360)
    // Caught: each foot has its end of the board, so the board is not carried across sideways under them.
    if (catching && (cosf(y0 * 0.0174532925f) < 0.0f) != (cosf(y * 0.0174532925f) < 0.0f)) return;
    *ry = y;
    s_taken += yaw;
    if (now - s_logT >= 0.1) {
        s_logT = now;
        char c[48] = "";
        if (catching) snprintf(c, sizeof(c), " | caught %.0f ms ago", catchAge * 1000.0);
        TwkLog("[freeboard] air %.2f s: body spin kept off the board %+.1f deg so far | the board's yaw against the body %.1f | "
               "flags %02x%s", airT, s_taken, y, fl, c);
    }
}

static void __fastcall hkRotateBody(void* iface, const float* rot, bool withCatchBase) {
    ((RotateBodyFn)g_orig)(iface, rot, withCatchBase);
    if (!g_on || !withCatchBase || !iface || !rot) return;
    __try {
        void* comp = (uint8_t*)iface - MC_IFACE;
        void* sk = twkP(comp, MC_SKATER);
        if (sk && sk == CatchTweaks_Skater()) Step(comp, rot);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void BodySpin_Install() {
    uint8_t* at = TwkScanExe(SIG_ROTATE_BODY);
    if (!at) { TwkLog("[freeboard] RotateBody not found (game updated?) -- off"); return; }
    if (MH_CreateHook(at, (void*)&hkRotateBody, &g_orig) != MH_OK || MH_EnableHook(at) != MH_OK) {
        g_orig = nullptr; TwkLog("[freeboard] hook failed on RotateBody -- off"); return;
    }
    g_ok = 1;
    TwkLog("[freeboard] installed: RotateBody @ %p", at);
}

void BodySpin_DrawMenu(const OmpMenuApi* api) {
    if (!api) return;
    bool on = g_on != 0;
    if (api->Checkbox("Decouple board and body", &on)) { g_on = on ? 1 : 0; TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled(g_ok ? "(from a flip or shove until you catch it, spinning your body does not turn the board: a 180 flip needs the shove; ollies and a caught board still turn with you)"
                                            : "(not available)");
    if (g_on) {
        float w = (float)g_windowMs;
        if (api->SliderFloat("Board stays its own after the catch (ms)", &w, 0.0f, 1000.0f, "%.0f")) { g_windowMs = (int)lroundf(w); TwkMarkDirty(); }
        api->SameLine(); api->TextDisabled("(how long past the catch your spin still leaves the board alone; 0 = it turns with you the moment you catch)");
    }
}
