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
// SessionTweaks -- FOOT RETURN (CatchOtherFootReturnMs; 0 = the game's own)
//
// The game catches with BOTH feet. Which stick you catch with only decides which foot goes first: the catch
// pose is one whole-body animation, and both feet's CatchRatio run to 1 within a few frames of each other
// (measured: the "other" foot's ratio at 1.00 some 30-50 ms after the catch). So a kickflip caught with the back
// foot snaps the kicked-out front foot in to the board at the same moment.
//
// Here that foot comes back over CatchOtherFootReturnMs instead. The leg's last finished pose before the catch
// is kept, and from the catch on the leg is blended from the foot's place in it to the game's pose, eased, over
// that time -- at the seam sitting and the emotes write (FlipEditableSpaceBases: after the animation graph,
// before the buffers flip), so nothing in the graph or the foot IK is fought, and the game goes on believing
// both feet are caught. Nothing is held: the return always runs to the end. Landing, a dark slide, the orient
// state going back to 0, or the catch becoming anything but the one-foot catch it began as -- above all BOTH
// sticks pushed, whose first stick registers as a one-foot catch a few frames before the two-stick state
// arrives -- finish it in 80 ms; a bail drops it. (The orient state goes back to 0 some 100-230 ms
// into most catches, so in practice most returns are finished there, well inside the slider's time.)
//
// THE FOOT IS STILL YOURS ON THE WAY. Mid-trick foot control (foot_steer) goes on adding its offset to that
// foot's socket, so the game's end of the blend already follows the stick; the kept end is moved by the CHANGE
// in that offset since the catch, so both ends do, and the stick steers the foot all the way back.
//
// The kept end is a two-bone solve from the hip (which stays where the game has it): the foot at its kept place,
// the knee on the side of the leg it was on, the foot's kept rotation, the toes riding. The blend is done bone
// by bone in each bone's PARENT frame and the leg rebuilt from the hip, so no bone changes length on the way.
// The leg is found without bone names beyond "foot": everything under the highest ancestor of a foot that is
// not an ancestor of the other.
//
// Only for a real trick, a one-foot catch (orient state 1 or 2) and manual catch. "A real trick" is asked of
// the trick itself (FootSteer_AirTrick: the definition's name), not of the board's flipping / rotating flags: an
// ollie popped out of a pocket is flagged rotating, and pushing a stick to orient it into a grind is a one-foot
// catch orient -- which left the other foot behind while the board moved under it.
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "tweaks_common.h"
#include "ui/menu_ext.h"
#include "foot_return.h"
#include "catch_tweaks.h"    // CatchTweaks_Skater
#include "foot_steer.h"      // FootSteer_Offset: the returning foot still answers its stick; FootSteer_AirTrick
#include "grind_pop.h"       // GrindPop_FNameToString
#include <cmath>

enum {
    CH_MESH = 0x280,                                  // ACharacter::Mesh
    SK_BOARD = 0x568, BD_MOVECOMP = 0x298,            // ASkaterCharacterBase::_skateboard -> ::_skateboardMovement
    SK_CATCH_MODE = 0x63d,                            // ECatchMode: 2 = manual
    SK_CATCH_ORIENT = 0x63e,                          // ECatchOrientState: 1 left foot, 2 right foot, 5/10/11 both, 7-9 dark slide
    SK_FLAGS = 0x710, SKF_RAGDOLL = 0x02,
    MC_MOVE_MODE = 0x534,                             // 3 = in the air
    MC_FLAGS = 0x7e9, FL_FLIPPING = 0x08,             // the fallback when the trick cannot be asked: flipping only
    SKM_MESH = 0x480,                                 // USkinnedMeshComponent::SkeletalMesh
    SKM_CST = 0x4b0, SKM_EDIT = 0x4f0,                // ComponentSpaceTransformsArray[2], CurrentEditableComponentTransforms
    SM_REFSKEL = 0x1b0, RS_FINAL_INFO = 0x20,         // USkeletalMesh::RefSkeleton -> FinalRefBoneInfo {FName, int parent}
    MAXB = 400,
};

static int g_ms = 300;                   // CatchOtherFootReturnMs -- 0 = off, the game's own return

void FootReturn_ReadConfig(const char* buf) {
    g_ms = TwkIniInt(buf, "CatchOtherFootReturnMs", 300);
    if (g_ms < 0) g_ms = 0; else if (g_ms > 2000) g_ms = 2000;
    if (g_ms) TwkLog("[footreturn] config: on a one-foot catch the other foot comes back over %d ms", g_ms);
    else      TwkLog("[footreturn] config: off (the game's own return)");
}
void FootReturn_SaveConfig(char* buf, size_t cap) { TwkIniSetInt(buf, cap, "CatchOtherFootReturnMs", g_ms); }
void FootReturn_ResetDefaults() { g_ms = 300; }

static double NowS() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return (double)q.QuadPart / (double)f.QuadPart;
}
static float Len3(const float* v) { return sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]); }

// ---- the rig: each leg's bones, parents first
struct Rig { void* skel; int n; int root[2]; int foot[2]; int calf[2]; bool ik[2]; bool ok; };
static Rig   s_rig = {};
static int   s_parent[MAXB];
static bool  s_inLeg[2][MAXB];

static bool Resolve(void* mesh) {
    void* skel = twkP(mesh, SKM_MESH);
    if (!skel) return false;
    if (skel == s_rig.skel) return s_rig.ok;
    static ULONGLONG s_retryAt = 0;                                     // names can be unreadable at spawn: try again
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs < s_retryAt) return false;
    s_retryAt = nowMs + 1000;
    Rig r = { nullptr, 0, { -1, -1 }, { -1, -1 }, { -1, -1 }, { false, false }, false };
    const uint8_t* rs = (const uint8_t*)skel + SM_REFSKEL;
    const uint8_t* info = *(const uint8_t* const*)(rs + RS_FINAL_INFO);
    const int n = *(const int*)(rs + RS_FINAL_INFO + 8);
    if (!info || n <= 0 || n > MAXB) return false;
    static char names[MAXB][48];
    for (int i = 0; i < n; i++) {
        char nb[96];
        if (!GrindPop_FNameToString(info + i * 12, nb, sizeof(nb))) nb[0] = 0;
        for (char* c = nb; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
        snprintf(names[i], sizeof(names[i]), "%s", nb);
        const int p = *(const int*)(info + i * 12 + 8);
        s_parent[i] = (p >= 0 && p < i) ? p : -1;
    }
    for (int sd = 0; sd < 2; sd++)
        for (int i = 0; i < n; i++) {
            const char* nm = names[i];
            const size_t l = strlen(nm);
            const bool side = sd ? (strstr(nm, "_r_") || (l > 2 && !strcmp(nm + l - 2, "_r")))
                                 : (strstr(nm, "_l_") || (l > 2 && !strcmp(nm + l - 2, "_l")));
            if (side && strstr(nm, "foot") && !strstr(nm, "anchor") && !strstr(nm, "_end")) { r.foot[sd] = i; break; }
        }
    if (r.foot[0] < 0 || r.foot[1] < 0) return false;                   // not kept: retried
    // A leg starts at the highest ancestor of its foot that is not an ancestor of the other foot.
    static bool anc[2][MAXB];
    for (int sd = 0; sd < 2; sd++) {
        for (int i = 0; i < n; i++) anc[sd][i] = false;
        for (int b = r.foot[sd]; b >= 0; b = s_parent[b]) anc[sd][b] = true;
    }
    for (int sd = 0; sd < 2; sd++)
        for (int b = r.foot[sd]; b >= 0 && !anc[1 - sd][b]; b = s_parent[b]) r.root[sd] = b;
    if (r.root[0] < 0 || r.root[1] < 0 || s_parent[r.root[0]] < 0 || s_parent[r.root[1]] < 0) return false;
    int cnt[2] = { 0, 0 };
    for (int sd = 0; sd < 2; sd++) {
        for (int i = 0; i < n; i++) {
            s_inLeg[sd][i] = (i == r.root[sd]) || (s_parent[i] >= 0 && s_inLeg[sd][s_parent[i]]);
            if (s_inLeg[sd][i]) cnt[sd]++;
        }
        r.calf[sd] = s_parent[r.foot[sd]];                              // hip > knee > foot, nothing between: solvable
        r.ik[sd] = r.calf[sd] >= 0 && s_parent[r.calf[sd]] == r.root[sd];
    }
    r.skel = skel; r.n = n; r.ok = true;
    s_rig = r;
    TwkLog("[footreturn] rig: left leg from '%s' (%d bones, foot '%s'), right leg from '%s' (%d bones, foot '%s'), under '%s'",
           names[r.root[0]], cnt[0], names[r.foot[0]], names[r.root[1]], cnt[1], names[r.foot[1]], names[s_parent[r.root[0]]]);
    if (!r.ik[0] || !r.ik[1])
        TwkLog("[footreturn] rig: a leg is not hip > knee > foot -- that foot returns from its kept rotations and does not follow its stick");
    return true;
}

static float* EditPose(void* mesh, int* n) {
    const int idx = *(const int*)((const uint8_t*)mesh + SKM_EDIT);
    if (idx < 0 || idx > 1) return nullptr;
    const uint8_t* arr = (const uint8_t*)mesh + SKM_CST + idx * 0x10;
    *n = *(const int*)(arr + 8);
    return *(float* const*)arr;
}

static void Nlerp(const float* a, const float* b, float t, float* o) {      // a -> b, the short way
    const float d = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3];
    const float s = d < 0.0f ? -1.0f : 1.0f;
    float m = 0.0f;
    for (int i = 0; i < 4; i++) { o[i] = a[i] + (b[i] * s - a[i]) * t; m += o[i] * o[i]; }
    m = sqrtf(m);
    if (m > 1e-6f) for (int i = 0; i < 4; i++) o[i] /= m;
    else { o[0] = a[0]; o[1] = a[1]; o[2] = a[2]; o[3] = a[3]; }
}

// The shortest turn that takes direction a onto direction b.
static void QFromTo(const float* a, const float* b, float* q) {
    const float la = Len3(a), lb = Len3(b);
    q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f;
    if (la < 1e-4f || lb < 1e-4f) return;
    const float u[3] = { a[0]/la, a[1]/la, a[2]/la }, v[3] = { b[0]/lb, b[1]/lb, b[2]/lb };
    const float d = u[0]*v[0] + u[1]*v[1] + u[2]*v[2];
    if (d > 0.99999f) return;
    if (d < -0.99999f) {                                                 // half a turn: about anything across u
        const float e[3] = { fabsf(u[0]) < 0.9f ? 1.0f : 0.0f, fabsf(u[0]) < 0.9f ? 0.0f : 1.0f, 0.0f };
        const float c[3] = { u[1]*e[2] - u[2]*e[1], u[2]*e[0] - u[0]*e[2], u[0]*e[1] - u[1]*e[0] };
        const float lc = Len3(c);
        if (lc > 1e-6f) { q[0] = c[0]/lc; q[1] = c[1]/lc; q[2] = c[2]/lc; q[3] = 0.0f; }
        return;
    }
    q[0] = u[1]*v[2] - u[2]*v[1]; q[1] = u[2]*v[0] - u[0]*v[2]; q[2] = u[0]*v[1] - u[1]*v[0]; q[3] = 1.0f + d;
    const float m = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    for (int i = 0; i < 4; i++) q[i] /= m;
}

// ---- where the trick had the legs: the last finished frame with no catch in it
static float  s_cap[MAXB][7];            // per bone: rotation, position (component space)
static float  s_capD[2][3];              // what foot_steer was adding to each foot on that frame
static bool   s_capOk = false;
static double s_capT = 0.0;
static void*  s_capSkel = nullptr;

static void Capture(const float* data, int n, double now) {
    for (int b = 0; b < n; b++) {
        if (!s_inLeg[0][b] && !s_inLeg[1][b]) continue;
        const float* t = data + b * 12;
        s_cap[b][0] = t[0]; s_cap[b][1] = t[1]; s_cap[b][2] = t[2]; s_cap[b][3] = t[3];
        s_cap[b][4] = t[4]; s_cap[b][5] = t[5]; s_cap[b][6] = t[6];
    }
    for (int sd = 0; sd < 2; sd++)
        if (!FootSteer_Offset(sd, s_capD[sd])) s_capD[sd][0] = s_capD[sd][1] = s_capD[sd][2] = 0.0f;
    s_capOk = true; s_capT = now; s_capSkel = s_rig.skel;
}

// The kept leg in full (s_hq / s_hp, component space): the hip where the game has it now, the foot at `foot` (its
// kept place, moved by the stick) by a two-bone solve -- or, with an unsolvable leg, the kept rotations.
static float s_hq[MAXB][4], s_hp[MAXB][3];
static void BuildKept(const float* data, int n, int sd, const float* foot) {
    const int root = s_rig.root[sd], c = s_rig.calf[sd], f = s_rig.foot[sd];
    const float* H = data + root * 12 + 4;
    bool solved = false;
    if (s_rig.ik[sd]) {
        const float* cr = s_cap[root]; const float* cc = s_cap[c]; const float* cf = s_cap[f];
        const float thigh[3] = { cc[4]-cr[4], cc[5]-cr[5], cc[6]-cr[6] }, shin[3] = { cf[4]-cc[4], cf[5]-cc[5], cf[6]-cc[6] };
        const float legv[3] = { cf[4]-cr[4], cf[5]-cr[5], cf[6]-cr[6] };
        const float L1 = Len3(thigh), L2 = Len3(shin), Lc = Len3(legv);
        const float v[3] = { foot[0]-H[0], foot[1]-H[1], foot[2]-H[2] };
        const float d = Len3(v);
        if (L1 > 5.0f && L2 > 5.0f && Lc > 5.0f && d > 5.0f) {
            const float lo = fabsf(L1 - L2) + 0.5f, hi = L1 + L2 - 0.5f;
            const float dc = d < lo ? lo : d > hi ? hi : d;
            const float u[3] = { v[0]/d, v[1]/d, v[2]/d }, cu[3] = { legv[0]/Lc, legv[1]/Lc, legv[2]/Lc };
            const float along = (L1*L1 - L2*L2 + dc*dc) / (2.0f * dc);
            const float side = sqrtf(fmaxf(L1*L1 - along*along, 0.0f));
            // The knee's side of the leg: where it was off the hip-foot line, carried round with that line.
            const float kd = thigh[0]*cu[0] + thigh[1]*cu[1] + thigh[2]*cu[2];
            const float pole0[3] = { thigh[0] - cu[0]*kd, thigh[1] - cu[1]*kd, thigh[2] - cu[2]*kd };
            float qr[4], pole[3];
            QFromTo(cu, u, qr);
            TwkQuatRotate(qr, pole0, pole);
            const float pd = pole[0]*u[0] + pole[1]*u[1] + pole[2]*u[2];
            for (int i = 0; i < 3; i++) pole[i] -= u[i] * pd;
            const float pl = Len3(pole);
            if (pl > 1e-3f) {
                float K[3], F[3], q[4];
                for (int i = 0; i < 3; i++) { K[i] = H[i] + u[i]*along + pole[i]/pl*side; F[i] = H[i] + u[i]*dc; }
                const float nt[3] = { K[0]-H[0], K[1]-H[1], K[2]-H[2] }, ns[3] = { F[0]-K[0], F[1]-K[1], F[2]-K[2] };
                QFromTo(thigh, nt, q); TwkQuatMul(q, cr, s_hq[root]);
                QFromTo(shin, ns, q);  TwkQuatMul(q, cc, s_hq[c]);
                for (int i = 0; i < 4; i++) s_hq[f][i] = cf[i];
                for (int i = 0; i < 3; i++) { s_hp[root][i] = H[i]; s_hp[c][i] = K[i]; s_hp[f][i] = F[i]; }
                solved = true;
            }
        }
    }
    if (!solved) {
        for (int i = 0; i < 4; i++) s_hq[root][i] = s_cap[root][i];
        for (int i = 0; i < 3; i++) s_hp[root][i] = H[i];
    }
    // Everything else rides its parent as it did on the kept frame.
    for (int b = root + 1; b < n; b++) {
        if (!s_inLeg[sd][b] || (solved && (b == c || b == f))) continue;
        const int p = s_parent[b];
        const float inv[4] = { -s_cap[p][0], -s_cap[p][1], -s_cap[p][2], s_cap[p][3] };
        const float dv[3] = { s_cap[b][4]-s_cap[p][4], s_cap[b][5]-s_cap[p][5], s_cap[b][6]-s_cap[p][6] };
        float lq[4], lt[3], tw[3];
        TwkQuatMul(inv, s_cap[b], lq);
        TwkQuatRotate(inv, dv, lt);
        TwkQuatMul(s_hq[p], lq, s_hq[b]);
        TwkQuatRotate(s_hq[p], lt, tw);
        for (int i = 0; i < 3; i++) s_hp[b][i] = s_hp[p][i] + tw[i];
    }
}

// Write the leg w of the way from the game's pose to the kept one (1 = the kept leg itself). Below 1 the blend is
// in each bone's parent frame, rebuilt from the hip. Returns how far the foot ends up from the game's (cm).
static float Apply(float* data, int n, int sd, float w) {
    static float gq[MAXB][4], gp[MAXB][3], nq[MAXB][4], np[MAXB][3];
    const int root = s_rig.root[sd], f = s_rig.foot[sd];
    const float g0[3] = { data[f*12+4], data[f*12+5], data[f*12+6] };
    if (w >= 0.999f) {
        for (int b = root; b < n; b++) {
            if (!s_inLeg[sd][b]) continue;
            float* t = data + b * 12;
            for (int i = 0; i < 4; i++) t[i] = s_hq[b][i];
            for (int i = 0; i < 3; i++) t[4 + i] = s_hp[b][i];
        }
    } else {
        for (int b = root; b < n; b++) {
            if (!s_inLeg[sd][b]) continue;
            const float* t = data + b * 12;
            for (int i = 0; i < 4; i++) gq[b][i] = t[i];
            for (int i = 0; i < 3; i++) gp[b][i] = t[4 + i];
        }
        Nlerp(gq[root], s_hq[root], w, nq[root]);
        for (int i = 0; i < 3; i++) np[root][i] = gp[root][i];
        for (int b = root + 1; b < n; b++) {
            if (!s_inLeg[sd][b]) continue;
            const int p = s_parent[b];
            const float gInv[4] = { -gq[p][0], -gq[p][1], -gq[p][2], gq[p][3] };
            const float hInv[4] = { -s_hq[p][0], -s_hq[p][1], -s_hq[p][2], s_hq[p][3] };
            float lg[4], lh[4], ln[4], tl[3], tw[3];
            TwkQuatMul(gInv, gq[b], lg);
            TwkQuatMul(hInv, s_hq[b], lh);
            Nlerp(lg, lh, w, ln);
            const float d[3] = { gp[b][0] - gp[p][0], gp[b][1] - gp[p][1], gp[b][2] - gp[p][2] };
            TwkQuatRotate(gInv, d, tl);                                 // the bone's own offset from its parent: kept
            TwkQuatMul(nq[p], ln, nq[b]);
            TwkQuatRotate(nq[p], tl, tw);
            for (int i = 0; i < 3; i++) np[b][i] = np[p][i] + tw[i];
        }
        for (int b = root; b < n; b++) {
            if (!s_inLeg[sd][b]) continue;
            float* t = data + b * 12;
            for (int i = 0; i < 4; i++) t[i] = nq[b][i];
            for (int i = 0; i < 3; i++) t[4 + i] = np[b][i];
        }
    }
    const float e[3] = { data[f*12+4] - g0[0], data[f*12+5] - g0[1], data[f*12+6] - g0[2] };
    return Len3(e);
}

// ---- the return
static const float kHurryS = 0.08f;      // what is left of a return is finished in this once it must be over
static bool      s_trick = false;        // a flip or shove has run in this air
static int       s_prevState = 0;
static bool      s_run = false;
static int       s_side = 0;             // the returning leg: 0 left, 1 right
static int       s_state0 = 0;           // the one-foot orient state the return began on
static float     s_w = 0.0f;             // how much of the way back is still to go: 1 at the catch, 0 on the board
static float     s_dur = 0.3f;
static const char* s_hurry = nullptr;
static double    s_t0 = 0.0, s_lastT = 0.0;
static float     s_far0 = 0.0f;          // how far the foot was from the game's at the catch (cm)
static float     s_steerMax = 0.0f;      // how far its stick moved it on the way (cm)

static void Step(void* mesh, void* sk) {
    void* board = twkP(sk, SK_BOARD);
    void* comp = board ? twkP(board, BD_MOVECOMP) : nullptr;
    if (!comp || !Resolve(mesh)) { s_run = false; s_capOk = false; return; }
    int n = 0;
    float* data = EditPose(mesh, &n);
    if (!data || n != s_rig.n) { s_run = false; s_capOk = false; return; }

    const double now = NowS();
    float dt = (float)(now - s_lastT);
    if (!(dt > 0.0f) || dt > 0.05f) dt = 0.05f;
    s_lastT = now;

    const int mode = twkB(comp, MC_MOVE_MODE), fl = twkB(comp, MC_FLAGS), state = twkB(sk, SK_CATCH_ORIENT);
    const bool air = mode == 3, rag = (twkB(sk, SK_FLAGS) & SKF_RAGDOLL) != 0;
    {
        const int t = FootSteer_AirTrick();
        s_trick = air && (t >= 0 ? t == 1 : (s_trick || (fl & FL_FLIPPING)));
    }

    bool first = false;
    if (!s_run) {
        if (air && s_trick && !rag && (state == 1 || state == 2) && s_prevState == 0 && twkB(sk, SK_CATCH_MODE) == 2 &&
            s_capOk && s_capSkel == s_rig.skel && now - s_capT < 0.1) {
            s_run = true; first = true; s_w = 1.0f; s_t0 = now; s_hurry = nullptr; s_steerMax = 0.0f; s_far0 = 0.0f;
            s_dur = (float)g_ms * 0.001f;
            s_side = state == 1 ? 1 : 0;                                // state 1 = the left foot caught
            s_state0 = state;
        } else if (air && s_trick && state == 0 && !rag) Capture(data, n, now);
        else if (!air) s_capOk = false;
    }
    s_prevState = state;
    if (!s_run) return;

    if (rag) { s_run = false; s_capOk = false; return; }
    if (!first) {
        if (!s_hurry) {
            s_hurry = !air ? "landed" : (state >= 7 && state <= 9) ? "dark slide" : state == 0 ? "the catch ended"
                    : (state == 5 || state == 10 || state == 11) ? "both feet caught (two sticks)"
                    : state != s_state0 ? "the catch changed" : nullptr;
            if (s_hurry && s_w > 0.02f)
                TwkLog("[footreturn]   %s %.0f ms in with %.0f%% of the way still to go -- finishing in %.0f ms", s_hurry,
                       (now - s_t0) * 1000.0, s_w * 100.0f, kHurryS * 1000.0f);
        }
        s_w -= dt / ((s_hurry && s_dur > kHurryS) ? kHurryS : s_dur);
        if (s_w <= 0.0f) {
            TwkLog("[footreturn] the %s foot is back after %.0f ms (it started %.0f cm from the board's spot; its stick moved "
                   "it up to %.0f cm on the way)", s_side ? "RIGHT" : "LEFT", (now - s_t0) * 1000.0, s_far0, s_steerMax);
            s_run = false; s_w = 0.0f; s_capOk = false;
            return;
        }
    }
    // The kept end of the blend: where the foot was, moved by what its stick has changed since.
    float dNow[3], foot[3];
    const float* cf = s_cap[s_rig.foot[s_side]];
    if (!FootSteer_Offset(s_side, dNow)) { dNow[0] = s_capD[s_side][0]; dNow[1] = s_capD[s_side][1]; dNow[2] = s_capD[s_side][2]; }
    const float dd[3] = { dNow[0] - s_capD[s_side][0], dNow[1] - s_capD[s_side][1], dNow[2] - s_capD[s_side][2] };
    for (int i = 0; i < 3; i++) foot[i] = cf[4 + i] + dd[i];
    BuildKept(data, n, s_side, foot);
    const float off = Apply(data, n, s_side, s_w * s_w * (3.0f - 2.0f * s_w));
    const float sm = Len3(dd);
    if (sm > s_steerMax) s_steerMax = sm;
    if (first) {
        s_far0 = off;
        TwkLog("[footreturn] catch on the %s foot (state %d): the %s foot comes back over %d ms from %.0f cm away (pose taken "
               "%.0f ms ago, its stick had it %.0f cm out)", state == 1 ? "LEFT" : "RIGHT", state, s_side ? "RIGHT" : "LEFT",
               g_ms, off, (now - s_capT) * 1000.0, Len3(s_capD[s_side]));
    }
}

void FootReturn_OnFlip(void* mesh) {
    if (g_ms <= 0 || !mesh) { s_run = false; return; }
    __try {
        void* sk = CatchTweaks_Skater();
        if (!sk || twkP(sk, CH_MESH) != mesh) return;
        Step(mesh, sk);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s_run = false; s_capOk = false; s_rig.skel = nullptr;
        TwkLog("[footreturn] fault in the pose -- the leg stays the game's");
    }
}

void FootReturn_DrawMenu(const OmpMenuApi* api) {
    if (!api) return;
    float v = (float)g_ms;
    if (api->SliderFloat("Other foot returns over (ms)", &v, 0.0f, 2000.0f, "%.0f")) { g_ms = (int)lroundf(v); TwkMarkDirty(); }
    api->SameLine(); api->TextDisabled("(on a one-foot catch, how long the foot you did not catch with takes to come back to the board; your stick still moves it on the way. 0 = the game's own, at once. Manual catch only)");
}
