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
// SessionTweaks -- FLIP STUDY (a measurement) and WHOLE-BOARD STEERING.
//
// The ridden board is several simulated bodies -- the deck (_flipper, the body the game steers), two trucks
// and four wheels -- joined by constraints. In the air the game steers it with
// USkateboardExMovementComponent::ApplyPIDRotation (an accel-change torque on the DECK, toward the trick's
// target), holds it under the rider with ApplyPIDLocation (an accel-change force on the deck), and moves the
// deck's centre of mass every tick in AdjustCenterOfMass (_lastPivotLocalOffset, comp+0x6f8: the pop pivot).
// Per flip this logs:
//   STEERING -- how much of the game's steering shows up in the deck's spin during the spin-up (the torque is
//     scaled by the deck's inertia, but the deck is only part of what has to turn), and how far the board lags
//     its target.
//   PIVOT -- the pivot offset and the deck's centre-of-mass nudge through the air, and how far the whole board's
//     angular momentum sits off the deck's long axis (off-axis = a wobble the steering has to fight).
//   HOLD -- the twist the position hold's force makes about the whole board's centre of mass, per axis, beside
//     the steering's own torque.
//   TRICK -- through any air with a flip or shove rate set: the flip and shove rates and their ratio, the air
//     frictions, the target rotator (_localAnimationRotator: pitch, shove = yaw, flip = roll) and the base
//     orientation the target is built on (comp+0x138's rotation: GetLocalAnimatorBoardQuat composes
//     base-up-yaw * base * pitch * roll) -- which of them drifts as a long trick spins.
//
// WHOLE-BOARD STEERING (WholeBoardSteer, on by default): the game's in-air steering asks for an angular
// acceleration and PhysX gives it to the DECK alone (accel-change: scaled by the deck's own inertia), but the deck
// is only ~30% of what has to turn -- about the flip axis 197 of the whole board's 664 kg cm2, measured -- so the
// board got ~25% of the spin asked for, ran behind its target (56-113 deg), and the catch yanked it back. Here the
// same acceleration also goes to every other part (trucks, wheels -- a wheel without the part along its axle, so the
// steering cannot spin it on its bearing) with the matching linear acceleration about the whole board's centre of
// mass, so the whole board turns the way the steering asks, with no strain through the joints (loose trucks keep
// their own lean). WholeBoardSteerPct scales the added part: 0 = the game's own, 100 = the whole board.
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "tweaks_common.h"
#include "ui/menu_ext.h"
#include "flip_study.h"
#include "catch_tweaks.h"    // CatchTweaks_Skater
#include "foot_place.h"      // FootPlace_AnimInstance
#include "MinHook.h"
#include <cmath>

static const char* SIG_APPLY_PID =          // USkateboardExMovementComponent::ApplyPIDRotation
    "48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC A0 00 00 00 0F 28 05 ?? ?? ?? ?? 48 8B DA 0F 57 C9 48 C7 40 B8 00 00 00 00 48 8B CB C7 40 C0 00 00 00 00";
static const char* SIG_BODY_MASS =          // FBodyInstance::GetBodyMass
    "48 83 EC 38 48 8D 44 24 40 C7 44 24 40 00 00 00 00 48 89 44 24 48 48 8D 54 24 20 48 8D 44 24 48 48 81 C1 20 01 00 00 48 89 44 24 28";
// FBodyInstance::GetBodyInertiaTensor and GetUnrealWorldAngularVelocityInRadians share this opening; the
// second is the call inside ApplyPIDRotation, so the inertia is whichever match is not that one.
static const char* SIG_INERTIA_TWIN =
    "40 53 48 83 EC 30 F2 0F 10 05 ?? ?? ?? ?? 48 8B DA F2 0F 11 02 48 81 C1 20 01 00 00 8B 05 ?? ?? ?? ?? 89 42 08 48 8D 44 24 40 48 89 44 24 28";
static const char* SIG_MASS_TO_WORLD =      // FBodyInstance::GetMassSpaceToWorldSpace (the centre of mass)
    "40 53 48 83 EC 30 0F 28 05 ?? ?? ?? ?? 48 8D 44 24 40 0F 29 02 48 8B DA 0F 28 0D ?? ?? ?? ?? 48 81 C1 20 01 00 00 0F 29 4A 10 0F 28 05 ?? ?? ?? ?? 48 89 44 24 28 48 8D 05 ?? ?? ?? ?? 0F 29 42 20";
// FBodyInstance::AddForce and ::AddTorqueInRadians share this prologue (body_feel.cpp's SIG_ADDFORCE, sigs.expect):
// the first match is AddForce.
static const char* SIG_ADDFORCE_TWIN =
    "4C 8B DC 45 88 4B 20 45 88 43 18 48 83 EC 58 49 8D 43 18 49 89 4B D8 49 89 43 E8 "
    "48 81 C1 ?? ?? 00 00 49 8D 43 20 49 89 53 E0";
enum {
    PID_CALL_STATE = 0x50,   // ApplyPIDRotation: the E8 to GetRigidBodyState
    PID_CALL_ANGVEL = 0x6c,  //                   the E8 to GetUnrealWorldAngularVelocityInRadians
    PID_CALL_TORQUE = 0xbd,  //                   the E8 to AddTorqueInRadians
    MC_CONFIG = 0x330, MC_BOARD = 0x338, MC_SKATER = 0x340, MC_PID_FLIP = 0x348, CFG_PID_AIR = 0x54,
    MC_MOVE_MODE = 0x534, MC_PIVOT = 0x6f8,                           // _movementMode, _lastPivotLocalOffset
    MC_FLIP_RATE = 0x774, MC_FLIP_CUR = 0x77c, MC_ROT_RATE = 0x780, MC_ROT_CUR = 0x78c,
    MC_ROTATOR = 0x620,                                               // _localAnimationRotator: pitch, yaw, roll
    MC_FRIC = 0x768, MC_FRIC_FLIP = 0x76c, MC_FRIC_ROT = 0x770,       // _boardAirFriction / Flip / Rotation
    MC_IFACE = 0x138, IFACE_BASE_QUAT = 0xa0, MC_FLAGS = 0x7e9,       // the base rotation getter; the flipping bits
    SK_CATCH_ORIENT = 0x63e, AN_BOARD_FLIPPING = 0x495,
    SB_MESHES = 0x610, PC_BODY = 0x2c8,                               // _skateboardMeshComponents; BodyInstance
    BI_SIM_BYTE = 0x10, BI_WELD_PARENT = 0xf0, BI_ACTOR = 0x120, BI_COM_NUDGE = 0xcc,
    RBS_POS = 0x00, RBS_QUAT = 0x10, RBS_LINVEL = 0x20, RBS_ANGVEL = 0x2c,   // FRigidBodyState (AngVel deg/s)
    PID_MAXOUT = 0x14, PID_SUBS = 0x20, PID_SUB_SIZE = 0x30,          // FPIDControllerBase::_maxOutAbs; the 4 subs
};
typedef void  (__fastcall* ApplyPidFn)(void* comp, void* body, void* pid, void* settings, void* target, float dt);
typedef bool  (__fastcall* GetStateFn)(void* body, void* out);
typedef float (__fastcall* GetMassFn)(void* body);
typedef void* (__fastcall* GetVecFn)(void* body, float out[3]);
typedef void  (__fastcall* AddVecFn)(void* body, const float* v, bool allowSubstepping, bool accelChange);
typedef void* (__fastcall* MassToWorldFn)(void* body, float* outTransform);   // out: FTransform, 16-aligned

static int g_on = 0;                     // FlipStudy -- the log (a line every 25 ms in the air: off unless measuring)
static int   g_whole = 1;                // WholeBoardSteer -- the in-air steering turns the whole board
static float g_wholePct = 100.0f;        // WholeBoardSteerPct -- how much of the rest of the board it drives
static int g_ok = 0;
static void*         g_orig = nullptr;
static void*         g_origTorque = nullptr;
static void*         g_origForce = nullptr;
static GetStateFn    g_getState = nullptr;
static GetMassFn     g_getMass = nullptr;
static GetVecFn      g_getInertia = nullptr;
static MassToWorldFn g_massToWorld = nullptr;
static AddVecFn      g_addForce = nullptr;       // FBodyInstance::AddForce, called without passing our hook

void FlipStudy_ReadConfig(const char* buf) {
    g_on = TwkIniInt(buf, "FlipStudy", 0) ? 1 : 0;
    g_whole = TwkIniInt(buf, "WholeBoardSteer", 1) ? 1 : 0;
    g_wholePct = (float)TwkIniInt(buf, "WholeBoardSteerPct", 100);
    if (g_wholePct < 0.0f) g_wholePct = 0.0f; else if (g_wholePct > 100.0f) g_wholePct = 100.0f;
    TwkLog("[flipstudy] whole-board steering %s (%.0f%%)", g_whole ? "ON" : "off", g_wholePct);
    TwkLog("[flipstudy] config: %s (a measurement: steering vs spin, the pivot, the position hold -- per flip)", g_on ? "ON" : "off");
}
void FlipStudy_SaveConfig(char* buf, size_t cap) {
    TwkIniSetInt(buf, cap, "FlipStudy", g_on);
    TwkIniSetInt(buf, cap, "WholeBoardSteer", g_whole);
    TwkIniSetInt(buf, cap, "WholeBoardSteerPct", (int)lroundf(g_wholePct));
}
void FlipStudy_ResetDefaults() { g_on = 0; g_whole = 1; g_wholePct = 100.0f; }

static double NowS() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return (double)q.QuadPart / (double)f.QuadPart;
}
static float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static float Len(const float* a) { return sqrtf(Dot(a, a)); }
static void Cross(const float* a, const float* b, float* o) {
    const float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z;
}
static float AngleOff(const float* q, const float* t) {
    float d = fabsf(q[0] * t[0] + q[1] * t[1] + q[2] * t[2] + q[3] * t[3]);
    return 2.0f * acosf(d > 1.0f ? 1.0f : d) * 57.2957795f;
}

// ---- the board's parts
enum { kMaxParts = 20 };
struct Part { uint8_t* b; float m; float c[3]; float rot[4]; float I[3]; float v[3]; float w[3]; };
static int Parts(void* comp, void* steered, Part out[]) {
    void* board = twkP(comp, MC_BOARD);
    if (!board || !g_massToWorld || !g_getMass) return 0;
    void* const* data = (void* const*)twkP(board, SB_MESHES);
    int num = *(const int*)((const uint8_t*)board + SB_MESHES + 8);
    if (!data || num < 0 || num > 64) num = 0;
    int n = 0;
    void* seen[kMaxParts] = {};
    auto add = [&](uint8_t* b) {
        if (!b || n >= kMaxParts || !(twkB(b, BI_SIM_BYTE) & 1) || twkP(b, BI_WELD_PARENT)) return;
        void* actor = twkP(b, BI_ACTOR);
        if (!actor) return;
        for (int k = 0; k < n; k++) if (seen[k] == actor) return;
        Part& p = out[n];
        p.b = b;
        p.m = g_getMass(b);
        alignas(16) float tm[12] = {};
        uint8_t st[64] = {};
        if (!(p.m > 0.0f) || !g_getState(b, st)) return;
        g_massToWorld(b, tm);
        memcpy(p.rot, tm, sizeof(p.rot)); memcpy(p.c, tm + 4, sizeof(p.c));
        p.I[0] = p.I[1] = p.I[2] = 0.0f;
        if (g_getInertia) g_getInertia(b, p.I);
        memcpy(p.v, st + RBS_LINVEL, sizeof(p.v));
        const float* w = (const float*)(st + RBS_ANGVEL);
        for (int i = 0; i < 3; i++) p.w[i] = w[i] * 0.0174532925f;
        seen[n] = actor; n++;
    };
    add((uint8_t*)steered);
    for (int i = 0; i < num; i++) if (data[i]) add((uint8_t*)data[i] + PC_BODY);
    return n;
}
static bool Inverse3(const float m[3][3], float o[3][3]) {
    const float c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2],
                c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const float det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!(fabsf(det) > 1e-6f)) return false;
    const float id = 1.0f / det;
    o[0][0] = c00 * id; o[1][0] = c01 * id; o[2][0] = c02 * id;
    o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
    o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
    o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
    o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
    o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
    o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
    return true;
}
// The whole board: centre of mass, its inertia there (world, kg cm2), its angular momentum there (kg cm2/s), and
// the balance axis (the principal axis nearest the deck's long axis, x).
struct Board { bool ok; float cs[3]; float I[3][3]; float L[3]; float axis[3]; float iDeck; float iBoard; };
static Board Assemble(const Part* p, int n, const float* x) {
    Board B = {};
    if (n <= 0) return B;
    float mt = 0.0f, vs[3] = {};
    for (int k = 0; k < n; k++) { mt += p[k].m; for (int i = 0; i < 3; i++) { B.cs[i] += p[k].m * p[k].c[i]; vs[i] += p[k].m * p[k].v[i]; } }
    for (int i = 0; i < 3; i++) { B.cs[i] /= mt; vs[i] /= mt; }
    for (int k = 0; k < n; k++) {
        float Ik[3][3] = {};
        for (int j = 0; j < 3; j++) {                                   // R diag(I) R^T
            const float e0[3] = { j == 0 ? 1.0f : 0.0f, j == 1 ? 1.0f : 0.0f, j == 2 ? 1.0f : 0.0f };
            float e[3]; TwkQuatRotate(p[k].rot, e0, e);
            for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) Ik[r][c] += p[k].I[j] * e[r] * e[c];
        }
        const float d[3] = { p[k].c[0] - B.cs[0], p[k].c[1] - B.cs[1], p[k].c[2] - B.cs[2] };
        const float dd = Dot(d, d);
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) {
            B.I[r][c] += Ik[r][c] + p[k].m * ((r == c ? dd : 0.0f) - d[r] * d[c]);
            B.L[r] += Ik[r][c] * p[k].w[c];                             // own spin
        }
        const float dv[3] = { p[k].v[0] - vs[0], p[k].v[1] - vs[1], p[k].v[2] - vs[2] };
        float o[3]; Cross(d, dv, o);                                    // orbit about the centre
        for (int i = 0; i < 3; i++) B.L[i] += p[k].m * o[i];
        if (k == 0) for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) B.iDeck += x[r] * Ik[r][c] * x[c];
    }
    float Ii[3][3];
    for (int i = 0; i < 3; i++) B.axis[i] = x[i];
    if (Inverse3(B.I, Ii)) {
        for (int it = 0; it < 40; it++) {
            float t[3];
            for (int r = 0; r < 3; r++) t[r] = Ii[r][0] * B.axis[0] + Ii[r][1] * B.axis[1] + Ii[r][2] * B.axis[2];
            const float tn = Len(t);
            if (!(tn > 1e-12f)) break;
            for (int r = 0; r < 3; r++) B.axis[r] = t[r] / tn;
        }
    }
    if (Dot(B.axis, x) < 0.0f) for (int r = 0; r < 3; r++) B.axis[r] = -B.axis[r];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) B.iBoard += x[r] * B.I[r][c] * x[c];
    B.ok = true;
    return B;
}

// ---- one air at a time (our board only)
static double s_lastAirT = 0.0, s_airT0 = 0.0, s_flipT = 0.0, s_sampleT = 0.0;
static bool   s_flipped = false, s_caught = false, s_said = false, s_mark50 = false, s_mark100 = false, s_mark150 = false;
static void*  s_board = nullptr;
static void*  s_comp = nullptr;
static bool   s_inGamePid = false;
static float  s_stepDt = 0.0f;
static float  s_prevW[3] = {};
static bool   s_havePrev = false;
static float  s_pushW[3] = {};           // deg/s: the steering's accel x dt since the last substep (the deck alone)
static float  s_steerTq[3] = {};         // kg cm2/s2: the steering's torque (deck inertia x accel) this substep
static float  s_holdTq[3] = {};          // the position hold's torque about the board's centre this substep
static float  s_holdF[3] = {};           // its force (kg cm/s2)
static float  s_curQ[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
static float  s_offBoard[3] = {};        // the deck's centre from the board's, world (for the hold's lever)
// per-flip sums
static float  s_spinCmd = 0.0f, s_spinGot = 0.0f;                  // flip axis, the spin-up window (flip start + 150 ms)
static float  s_offMax = 0.0f, s_off50 = -1.0f, s_off100 = -1.0f, s_off150 = -1.0f, s_offCatch = -1.0f;
static float  s_rate100 = 0.0f, s_game100 = 0.0f;
static float  s_lTiltSum = 0.0f, s_lTiltBalSum = 0.0f; static int s_lTiltN = 0;
static float  s_holdAbs[3] = {}, s_steerAbs[3] = {}, s_holdDir[3] = {}; static int s_tqN = 0;
static float  s_pivTake[2] = {}, s_pivFlip[2] = {}, s_piv100[2] = {}, s_pivCatch[2] = {};
static float  s_nudgeFlip[3] = {};

// ---- TRICK: a long spin's drift
typedef const float* (__fastcall* GetQuatFn)(void* iface);
static bool   s_trk = false;
static double s_trkT0 = 0.0, s_trkSampleT = 0.0;
static float  s_fr0 = 0.0f, s_rr0 = 0.0f, s_frN = 0.0f, s_rrN = 0.0f, s_ratio0 = 0.0f, s_ratioN = 0.0f;
static float  s_pitch0 = 0.0f, s_pitchN = 0.0f, s_pitchMin = 0.0f, s_pitchMax = 0.0f;
static float  s_tiltMax = 0.0f, s_movedMax = 0.0f, s_up0[3] = {};
static float  s_fric[3] = {};
static int    s_trkN = 0;

static bool BaseUp(void* comp, float up[3]) {
    void* iface = (uint8_t*)comp + MC_IFACE;
    void** vt = *(void***)iface;
    if (!vt) return false;
    const float* q = ((GetQuatFn)vt[IFACE_BASE_QUAT / 8])(iface);
    if (!q) return false;
    const float z[3] = { 0.0f, 0.0f, 1.0f };
    TwkQuatRotate(q, z, up);
    return true;
}
static void TrickReport() {
    if (!s_trk) return;
    TwkLog("[flipstudy] == trick over (%.0f ms, %d samples): flip %+.0f -> %+.0f deg/s, shove %+.0f -> %+.0f (ratio flip/shove "
           "%.2f -> %.2f) | frictions: shared %.3f, flip %.3f, shove %.3f | pitch %+.1f -> %+.1f (range %+.1f .. %+.1f) | the "
           "base's up: tilted up to %.1f deg from vertical, moved up to %.1f deg from where it started",
           (s_lastAirT - s_trkT0) * 1000.0, s_trkN, s_fr0, s_frN, s_rr0, s_rrN, s_ratio0, s_ratioN, s_fric[0], s_fric[1],
           s_fric[2], s_pitch0, s_pitchN, s_pitchMin, s_pitchMax, s_tiltMax, s_movedMax);
}
static void TrickStep(void* comp, double now) {
    const float fr = twkF(comp, MC_FLIP_RATE), rr = twkF(comp, MC_ROT_RATE);
    if (!s_trk) {
        if (!(fabsf(fr) > 1.0f || fabsf(rr) > 1.0f)) return;
        s_trk = true; s_trkT0 = now; s_trkSampleT = 0.0; s_trkN = 0;
        s_fr0 = fr; s_rr0 = rr; s_ratio0 = fabsf(rr) > 1.0f ? fr / rr : 0.0f;
        s_pitch0 = s_pitchMin = s_pitchMax = twkF(comp, MC_ROTATOR);
        s_tiltMax = s_movedMax = 0.0f;
        if (!BaseUp(comp, s_up0)) { s_up0[0] = s_up0[1] = 0.0f; s_up0[2] = 1.0f; }
        s_fric[0] = twkF(comp, MC_FRIC); s_fric[1] = twkF(comp, MC_FRIC_FLIP); s_fric[2] = twkF(comp, MC_FRIC_ROT);
    }
    const float pitch = twkF(comp, MC_ROTATOR), yaw = twkF(comp, MC_ROTATOR + 4), roll = twkF(comp, MC_ROTATOR + 8);
    s_frN = fr; s_rrN = rr;
    if (fabsf(rr) > 1.0f) s_ratioN = fr / rr;
    if (s_ratio0 == 0.0f && fabsf(rr) > 1.0f && fabsf(fr) > 1.0f) s_ratio0 = fr / rr;
    s_pitchN = pitch;
    if (pitch < s_pitchMin) s_pitchMin = pitch;
    if (pitch > s_pitchMax) s_pitchMax = pitch;
    float up[3] = { 0.0f, 0.0f, 1.0f };
    const bool haveUp = BaseUp(comp, up);
    const float tilt = acosf(fminf(1.0f, fabsf(up[2]) / fmaxf(Len(up), 1e-6f))) * 57.2957795f;
    const float moved = acosf(fminf(1.0f, Dot(up, s_up0) / fmaxf(Len(up) * Len(s_up0), 1e-6f))) * 57.2957795f;
    if (haveUp) { if (tilt > s_tiltMax) s_tiltMax = tilt; if (moved > s_movedMax) s_movedMax = moved; }
    if (now - s_trkSampleT >= 0.025) {
        s_trkSampleT = now; s_trkN++;
        TwkLog("[flipstudy] trick %4.0f ms | flip %+6.0f/s (at %+7.0f) shove %+5.0f/s (at %+6.0f) ratio %+5.2f | frictions "
               "%.3f %.3f %.3f | rotator pitch %+6.1f yaw %+7.1f roll %+7.1f | base up tilt %4.1f, moved %4.1f | flags %02x",
               (now - s_trkT0) * 1000.0, fr, twkF(comp, MC_FLIP_CUR), rr, twkF(comp, MC_ROT_CUR),
               fabsf(rr) > 1.0f ? fr / rr : 0.0f, twkF(comp, MC_FRIC), twkF(comp, MC_FRIC_FLIP), twkF(comp, MC_FRIC_ROT),
               pitch, yaw, roll, tilt, moved, twkB(comp, MC_FLAGS));
    }
}

static void ResetAir() {
    s_trk = false;
    s_flipped = s_caught = s_mark50 = s_mark100 = s_mark150 = false; s_havePrev = false; s_sampleT = 0.0;
    s_spinCmd = s_spinGot = 0.0f; s_offMax = 0.0f; s_off50 = s_off100 = s_off150 = s_offCatch = -1.0f;
    s_rate100 = s_game100 = 0.0f; s_lTiltSum = s_lTiltBalSum = 0.0f; s_lTiltN = 0; s_tqN = 0;
    for (int i = 0; i < 3; i++) { s_holdAbs[i] = s_steerAbs[i] = s_holdDir[i] = 0.0f; s_pushW[i] = s_steerTq[i] = s_holdTq[i] = s_holdF[i] = 0.0f; }
}
static void Report() {
    TwkLog("[flipstudy] == flip over (%s) == whole-board steering %s", s_offCatch >= 0.0f ? "caught" : "not caught",
           g_whole ? "ON" : "off");
    TwkLog("[flipstudy]    STEERING: of the spin the game's steering asked for in the first 150 ms (%+.0f deg/s), the "
           "deck got %+.0f = %.0f%% | the board off its target: %.0f deg at 50 ms, %.0f at 100, %.0f at 150, most %.0f, "
           "at the catch %.0f | flip at 100 ms %+.0f deg/s vs the game's %+.0f", s_spinCmd, s_spinGot,
           fabsf(s_spinCmd) > 1.0f ? 100.0f * s_spinGot / s_spinCmd : 0.0f, s_off50, s_off100, s_off150, s_offMax,
           s_offCatch, s_rate100, s_game100);
    TwkLog("[flipstudy]    PIVOT (cm, board frame x=along y=across): at takeoff %+.1f %+.1f, at the flip %+.1f %+.1f "
           "(deck nudge %+.1f %+.1f %+.1f), 100 ms in %+.1f %+.1f, at the catch %+.1f %+.1f | the board's angular momentum "
           "off the deck's long axis: %.1f deg on average (off its balance axis %.1f)", s_pivTake[0], s_pivTake[1],
           s_pivFlip[0], s_pivFlip[1], s_nudgeFlip[0], s_nudgeFlip[1], s_nudgeFlip[2], s_piv100[0], s_piv100[1],
           s_pivCatch[0], s_pivCatch[1], s_lTiltN ? s_lTiltSum / s_lTiltN : 0.0f, s_lTiltN ? s_lTiltBalSum / s_lTiltN : 0.0f);
    const float n = s_tqN ? (float)s_tqN : 1.0f;
    const float fl = Len(s_holdDir);
    TwkLog("[flipstudy]    HOLD vs STEERING, mean |torque| about the board's centre (kg cm2/s2; deck axes flip / pitch / "
           "yaw): the position hold %.0f / %.0f / %.0f, the steering %.0f / %.0f / %.0f | the hold pushes along %+.2f %+.2f "
           "%+.2f (deck axes)", s_holdAbs[0] / n, s_holdAbs[1] / n, s_holdAbs[2] / n, s_steerAbs[0] / n, s_steerAbs[1] / n,
           s_steerAbs[2] / n, fl > 0.0f ? s_holdDir[0] / fl : 0.0f, fl > 0.0f ? s_holdDir[1] / fl : 0.0f,
           fl > 0.0f ? s_holdDir[2] / fl : 0.0f);
}

static void Once(void* comp, void* pid, const Board& B) {
    if (s_said) return;
    s_said = true;
    char mo[128] = "?";
    if (pid) {
        _snprintf(mo, sizeof(mo), "%.0f | the 4 parts %.0f %.0f %.0f %.0f", twkF(pid, PID_MAXOUT),
                  twkF(pid, PID_SUBS + 0 * PID_SUB_SIZE + PID_MAXOUT), twkF(pid, PID_SUBS + 1 * PID_SUB_SIZE + PID_MAXOUT),
                  twkF(pid, PID_SUBS + 2 * PID_SUB_SIZE + PID_MAXOUT), twkF(pid, PID_SUBS + 3 * PID_SUB_SIZE + PID_MAXOUT));
    }
    TwkLog("[flipstudy] the steering's output limit: %s", mo);
    if (B.ok)
        TwkLog("[flipstudy] the flip axis: the deck's own inertia %.0f kg cm2, the whole board's %.0f -- a torque sized "
               "for the deck turns the whole board %.0f%% as fast", B.iDeck, B.iBoard,
               B.iBoard > 0.0f ? 100.0f * B.iDeck / B.iBoard : 0.0f);
}

static void __fastcall hkApplyPid(void* comp, void* body, void* pid, void* settings, void* target, float dt) {
    bool mine = false;
    __try {
        void* sk = comp ? twkP(comp, MC_SKATER) : nullptr;
        void* cfg = comp ? twkP(comp, MC_CONFIG) : nullptr;
        if (body && target && sk && cfg && settings == (uint8_t*)cfg + CFG_PID_AIR && sk == CatchTweaks_Skater()) {
            mine = true;
            s_board = body; s_comp = comp; s_stepDt = dt;
        }
        if (mine && g_on) {
            const double now = NowS();
            const float* piv = (const float*)((const uint8_t*)comp + MC_PIVOT);
            if (now - s_lastAirT > 0.1) {                               // a new air
                if (s_flipped) Report();
                TrickReport();
                ResetAir();
                s_airT0 = now;
                s_pivTake[0] = piv[0]; s_pivTake[1] = piv[1];
            }
            s_lastAirT = now;
            __try { TrickStep(comp, now); } __except (EXCEPTION_EXECUTE_HANDLER) { s_trk = false; }
            void* an = FootPlace_AnimInstance();
            if (!s_flipped && an && twkB(an, AN_BOARD_FLIPPING)) {
                s_flipped = true; s_flipT = now;
                s_pivFlip[0] = piv[0]; s_pivFlip[1] = piv[1];
                for (int i = 0; i < 3; i++) s_nudgeFlip[i] = twkF(body, BI_COM_NUDGE + 4 * i);
            }
            uint8_t st[64] = {};
            if (s_flipped && g_getState(body, st)) {
                const float* q = (const float*)(st + RBS_QUAT);
                const float* w = (const float*)(st + RBS_ANGVEL);
                memcpy(s_curQ, q, sizeof(s_curQ));
                const float x0[3] = { 1.0f, 0.0f, 0.0f };
                float x[3]; TwkQuatRotate(q, x0, x);
                const double tf = (now - s_flipT) * 1000.0;
                const float off = AngleOff(q, (const float*)target);
                if (!s_caught && twkB(sk, SK_CATCH_ORIENT)) { s_caught = true; s_offCatch = off; s_pivCatch[0] = piv[0]; s_pivCatch[1] = piv[1]; }
                if (!s_caught) {
                    if (off > s_offMax) s_offMax = off;
                    if (!s_mark50 && tf >= 50.0) { s_mark50 = true; s_off50 = off; }
                    if (!s_mark100 && tf >= 100.0) {
                        s_mark100 = true; s_off100 = off; s_piv100[0] = piv[0]; s_piv100[1] = piv[1];
                        s_rate100 = Dot(w, x); s_game100 = twkF(comp, MC_FLIP_RATE);
                    }
                    if (!s_mark150 && tf >= 150.0) { s_mark150 = true; s_off150 = off; }
                }
                // STEERING: last substep's commanded accel vs what the deck's spin did, on the flip axis.
                if (s_havePrev && !s_caught && tf <= 150.0) {
                    const float dW[3] = { w[0] - s_prevW[0], w[1] - s_prevW[1], w[2] - s_prevW[2] };
                    s_spinCmd += Dot(s_pushW, x);
                    s_spinGot += Dot(dW, x);
                }
                // The torques of the last substep, in deck axes.
                if (s_havePrev && !s_caught) {
                    float hl[3], sl[3], fl[3];
                    TwkQuatInvRotate(q, s_holdTq, hl); TwkQuatInvRotate(q, s_steerTq, sl); TwkQuatInvRotate(q, s_holdF, fl);
                    for (int i = 0; i < 3; i++) { s_holdAbs[i] += fabsf(hl[i]); s_steerAbs[i] += fabsf(sl[i]); s_holdDir[i] += fl[i]; }
                    s_tqN++;
                }
                // PIVOT / the whole board: its angular momentum vs the deck's long axis and its balance axis.
                Part parts[kMaxParts];
                const int np = Parts(comp, body, parts);
                const Board B = Assemble(parts, np, x);
                Once(comp, pid, B);
                float lTilt = -1.0f, lBal = -1.0f;
                if (B.ok) {
                    for (int i = 0; i < 3; i++) s_offBoard[i] = parts[0].c[i] - B.cs[i];
                    const float ll = Len(B.L);
                    if (ll > 1.0f) {
                        lTilt = acosf(fminf(1.0f, fabsf(Dot(B.L, x)) / ll)) * 57.2957795f;
                        lBal = acosf(fminf(1.0f, fabsf(Dot(B.L, B.axis)) / ll)) * 57.2957795f;
                        if (!s_caught && tf >= 30.0) { s_lTiltSum += lTilt; s_lTiltBalSum += lBal; s_lTiltN++; }
                    }
                }
                if (now - s_sampleT >= 0.025) {
                    s_sampleT = now;
                    float wl[3], hl[3], sl[3];
                    TwkQuatInvRotate(q, w, wl); TwkQuatInvRotate(q, s_holdTq, hl); TwkQuatInvRotate(q, s_steerTq, sl);
                    TwkLog("[flipstudy] %4.0f ms %s | flip %+6.0f pitch %+5.0f yaw %+5.0f (game's %+6.0f/s) | off target %5.1f | "
                           "momentum off the deck axis %5.1f, off the balance axis %5.1f | pivot %+5.1f %+5.1f | torque flip/pitch/yaw: "
                           "hold %+6.0f %+6.0f %+6.0f, steering %+7.0f %+7.0f %+7.0f", tf, s_caught ? "CATCH" : "flip ",
                           wl[0], wl[1], wl[2], twkF(comp, MC_FLIP_RATE), off, lTilt, lBal, piv[0], piv[1],
                           hl[0], hl[1], hl[2], sl[0], sl[1], sl[2]);
                }
                for (int i = 0; i < 3; i++) { s_prevW[i] = w[i]; s_pushW[i] = s_steerTq[i] = s_holdTq[i] = s_holdF[i] = 0.0f; }
                s_havePrev = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { mine = false; }
    s_inGamePid = mine;
    ((ApplyPidFn)g_orig)(comp, body, pid, settings, target, dt);
    s_inGamePid = false;
}

// The rest of the board, driven with the steering's own angular acceleration (see the header). Each part gets it
// about its own centre (a wheel without its axle's part), and every part, the deck included, the linear acceleration
// that turning about the whole board's centre of mass gives it: summed, the whole board's inertia times the
// acceleration, and no net force.
static void WholeBoard(const float* alpha) {
    static bool said = false;
    if (!g_addForce || !g_origTorque || !s_comp || !(g_wholePct > 0.0f)) return;
    Part parts[kMaxParts];
    const int n = Parts(s_comp, s_board, parts);
    if (n < 2) return;
    void* board = twkP(s_comp, MC_BOARD);
    float mt = 0.0f, cs[3] = {};
    for (int k = 0; k < n; k++) { mt += parts[k].m; for (int i = 0; i < 3; i++) cs[i] += parts[k].m * parts[k].c[i]; }
    for (int i = 0; i < 3; i++) cs[i] /= mt;
    const float f = g_wholePct / 100.0f;
    const float y0[3] = { 0.0f, 1.0f, 0.0f };
    float axle[3]; TwkQuatRotate(s_curQ, y0, axle);                     // the wheels' axles: across the deck
    int wheels = 0;
    for (int k = 0; k < n; k++) {
        const float d[3] = { parts[k].c[0] - cs[0], parts[k].c[1] - cs[1], parts[k].c[2] - cs[2] };
        float lin[3]; Cross(alpha, d, lin);
        for (int i = 0; i < 3; i++) lin[i] *= f;
        g_addForce(parts[k].b, lin, false, true);
        if (k == 0) continue;                                           // the deck already has the steering itself
        bool wheel = false;
        for (int off = 0x510; off <= 0x528 && board; off += 8) {
            uint8_t* c = (uint8_t*)twkP(board, off);
            if (c && c + PC_BODY == parts[k].b) { wheel = true; break; }
        }
        float a[3] = { alpha[0] * f, alpha[1] * f, alpha[2] * f };
        if (wheel) {
            const float along = Dot(a, axle);
            for (int i = 0; i < 3; i++) a[i] -= along * axle[i];
            wheels++;
        }
        ((AddVecFn)g_origTorque)(parts[k].b, a, false, true);
    }
    if (!said) {
        said = true;
        TwkLog("[flipstudy] whole-board steering: %d parts (%d wheels), %.1f kg, at %.0f%%", n, wheels, mt, g_wholePct);
    }
}

// The steering's torque on the deck: accel-change, so PhysX scales it by the DECK's inertia (tau = I_deck alpha).
static void __fastcall hkAddTorque(void* body, const float* tq, bool sub, bool accel) {
    __try {
        if (g_whole && s_inGamePid && body && body == s_board && tq && accel) {
            uint8_t st[64] = {};
            if (g_getState(body, st)) memcpy(s_curQ, st + RBS_QUAT, sizeof(s_curQ));
            WholeBoard(tq);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try {
        if (g_on && s_inGamePid && body && body == s_board && tq && accel && s_flipped) {
            for (int i = 0; i < 3; i++) s_pushW[i] += tq[i] * s_stepDt * 57.2957795f;
            float I[3] = {};
            alignas(16) float tm[12] = {};
            if (g_getInertia && g_massToWorld) {
                g_getInertia(body, I);
                g_massToWorld(body, tm);
                float al[3], tl[3], tw[3];
                TwkQuatInvRotate(tm, tq, al);
                for (int i = 0; i < 3; i++) tl[i] = I[i] * al[i];
                TwkQuatRotate(tm, tl, tw);
                for (int i = 0; i < 3; i++) s_steerTq[i] += tw[i];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((AddVecFn)g_origTorque)(body, tq, sub, accel);
}
// The position hold: an accel-change force on the deck (F = m_deck a) at the deck's centre of mass, which is off the
// whole board's -- so about the board's centre it is also a torque, (deck centre - board centre) x F.
static void __fastcall hkAddForce(void* body, const float* f, bool sub, bool accel) {
    __try {
        if (g_on && body && body == s_board && f && accel && s_flipped && !s_caught && g_getMass &&
            NowS() - s_lastAirT < 0.02) {
            const float m = g_getMass(body);
            const float F[3] = { f[0] * m, f[1] * m, f[2] * m };
            float t[3]; Cross(s_offBoard, F, t);
            for (int i = 0; i < 3; i++) { s_holdTq[i] += t[i]; s_holdF[i] += F[i]; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((AddVecFn)g_origForce)(body, f, sub, accel);
}

static void* CallTarget(uint8_t* at) {                                  // the target of an E8 rel32 call
    if (!at || at[0] != 0xE8) return nullptr;
    int32_t rel; memcpy(&rel, at + 1, 4);
    return at + 5 + rel;
}
static bool Hook(void* at, void* fn, void** orig, const char* name) {
    if (!at) { TwkLog("[flipstudy] %s not found -- off", name); return false; }
    if (MH_CreateHook(at, fn, orig) != MH_OK || MH_EnableHook(at) != MH_OK) {
        *orig = nullptr; TwkLog("[flipstudy] hook failed on %s -- off", name); return false;
    }
    return true;
}

void FlipStudy_Install() {
    uint8_t* at = TwkScanExe(SIG_APPLY_PID);
    if (!at) { TwkLog("[flipstudy] ApplyPIDRotation not found (game updated?) -- off"); return; }
    g_getState = (GetStateFn)CallTarget(at + PID_CALL_STATE);
    void* angvel = CallTarget(at + PID_CALL_ANGVEL);
    void* addTorque = CallTarget(at + PID_CALL_TORQUE);
    g_getMass = (GetMassFn)TwkScanExe(SIG_BODY_MASS);
    for (int i = 0; i < 2 && !g_getInertia; i++) {
        uint8_t* m = TwkScanExeNth(SIG_INERTIA_TWIN, i);
        if (m && m != angvel) g_getInertia = (GetVecFn)m;
    }
    g_massToWorld = (MassToWorldFn)TwkScanExe(SIG_MASS_TO_WORLD);
    uint8_t* addForce = TwkScanExeNth(SIG_ADDFORCE_TWIN, 0);            // the twins, by order: see sigs.expect
    if (!g_getState || !addTorque) { TwkLog("[flipstudy] the calls inside ApplyPIDRotation are not where expected -- off"); return; }
    if (!Hook(addTorque, (void*)&hkAddTorque, &g_origTorque, "AddTorqueInRadians")) return;
    if (!Hook(at, (void*)&hkApplyPid, &g_orig, "ApplyPIDRotation")) return;
    if (addForce && addForce != (uint8_t*)addTorque) {
        Hook(addForce, (void*)&hkAddForce, &g_origForce, "AddForce");
        g_addForce = (AddVecFn)(g_origForce ? g_origForce : (void*)addForce);
    } else TwkLog("[flipstudy] AddForce not resolved -- no position-hold numbers and no whole-board steering");
    g_ok = 1;
    TwkLog("[flipstudy] installed: ApplyPIDRotation @ %p | mass %p, inertia %p, centre of mass %p, AddForce %s", at,
           (void*)g_getMass, (void*)g_getInertia, (void*)g_massToWorld, g_origForce ? "hooked" : "NOT hooked");
}

void FlipStudy_DrawMenu(const OmpMenuApi* api) {
    if (!api) return;
    bool wb = g_whole != 0;
    if (api->Checkbox("Whole-board steering", &wb)) { g_whole = wb ? 1 : 0; TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled(g_ok && g_addForce ? "(the game's in-air steering turns the whole board, not just the deck: flips keep up with the trick, less snap at the catch)"
                                                         : "(not available)");
    if (g_whole) {
        float v = g_wholePct;
        if (api->SliderFloat("Whole-board steering strength (%)", &v, 0.0f, 100.0f, "%.0f")) { g_wholePct = v; TwkMarkDirty(); }
        api->SameLine(); api->TextDisabled("(0 = the game's own, 100 = the whole board)");
    }
    bool on = g_on != 0;
    if (api->Checkbox("Flip study log", &on)) { g_on = on ? 1 : 0; TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled(g_ok ? "(a measurement, changes nothing: per flip, how the game's steering, the pop pivot and the position hold act on the board -- in the log)"
                                            : "(not available)");
}
