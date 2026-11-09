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
// omp_looptest -- the replication loop rig as a pass/fail binary, with no game and no network.
// It simulates a skater (circle at riding speed, deck spinning through periodic "tricks"), packs at
// 60 Hz, delivers through an impaired wire (latency / jitter / loss / bursts), samples the Stream at
// a receiver clock with a DIFFERENT phase, and judges the OUTPUT by a straight-line prediction
// residual on what the eye would integrate, plus clock-health counters. It also runs the codec,
// audio-event and push-transition gates below. Run it with any argument for per-second clock
// internals on the clean profile.
#include "../../src/replication/replication.h"
#include "../../src/replication/replaysync.h"
#include "../../src/replication/dropsync.h"
#include "../../src/replication/sidecar.h"
#include "../../src/replication/trickfeed.h"
#include "../../src/game/name_projection.h"
#include "../../src/replication/anim_fields.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <random>

using namespace omp::repl;

struct Profile { const char* name; double latMs, jitMs; int lossPct; double burstEveryS, burstHoldMs; };
static const Profile kProfiles[] = {
    { "clean       ",  0,  0, 0, 0,   0 },
    { "internet    ", 30, 10, 0, 0,   0 },
    { "relay65     ", 65,  5, 0, 0,   0 },
    { "lossy5%     ", 65,  5, 5, 0,   0 },
    { "bursty      ", 30,  5, 0, 2.0, 250 },
};

struct Delivery { double dueS; std::vector<uint8_t> bytes; };

static double residual(const float p0[3], double t0, const float p1[3], double t1,
                       const float p2[3], double t2) {
    const double d01 = t1 - t0, d12 = t2 - t1;
    if (d01 < 1e-4 || d12 < 1e-4 || d01 > 0.2 || d12 > 0.2) return -1;
    const double k = d12 / d01;
    double s = 0;
    for (int i = 0; i < 3; i++) {
        const double e = (double)p2[i] - ((double)p1[i] + ((double)p1[i] - (double)p0[i]) * k);
        s += e * e;
    }
    return sqrt(s);
}

// ---- the CODEC gate. The quantized wire (OMP9) round-trips every section with adversarial values;
// the tolerances asserted here are the format's promises. It also fuzzes truncation, proving no
// prefix of a valid packet can ever parse -- the bounds cursor's guarantee against corrupt input.
static bool codecCheck() {
    State s{};
    s.bodyPosOk = 1; s.bodyPos[0] = 12345.67f; s.bodyPos[1] = -9876.5f; s.bodyPos[2] = 42.125f;
    s.deckPos[0] = s.bodyPos[0] + 31.25f; s.deckPos[1] = s.bodyPos[1] - 88.5f; s.deckPos[2] = s.bodyPos[2] - 90.f;
    const float q1[4] = { 0.1830127f, 0.6830127f, -0.1830127f, 0.6830127f };   // arbitrary unit quat
    const float q2[4] = { 0.5f, -0.5f, 0.5f, -0.5f };
    const float q3[4] = { 0.f, 0.99875f, 0.05f, 0.f };
    memcpy(s.deckQuat, q1, 16);
    s.bodyRotOk = 1; memcpy(s.bodyQuat, q2, 16);
    s.meshOk = 1;    memcpy(s.meshQuat, q3, 16);
    s.relOk = 1; s.relPos[0] = -12.5f; s.relPos[1] = 3.75f; s.relPos[2] = -91.0f;
    // THE ORIGINAL TRAP, RESTORED AND VINDICATED: feet flagged world but carrying small,
    // mesh-local-scale values. A rel-to-bodyPos encoding keyed off that flag shipped twice and broke
    // legs in the field twice -- the flag does not tell the truth about the space. The encoding is
    // now SELF-DESCRIBING (rel / abs-h16 / f32 chosen per frame from the measured values), and this
    // data forces the abs-h16 mode: values far from bodyPos yet small, exactly what the anim
    // instance actually produces.
    s.feetOk = 1; s.feetWorld = 1;
    for (int i = 0; i < 3; i++) {
        s.lFootPos[i] = 34.25f - 20.f * i;  s.rFootPos[i] = -12.5f + 15.f * i;
        s.lFootRot[i] = -179.5f + 10.f * i; s.rFootRot[i] = 44.25f * (i + 1);
    }
    // Hands force the REL mode: genuinely world-scale values at limb range off bodyPos. Both h16
    // modes are thereby exercised; the f32 escape is exercised by the fuzz below being unable to
    // produce a mode > 2 (Unpack rejects it).
    s.handOk = 1; s.handWorld = 1;
    for (int i = 0; i < 3; i++) {
        s.lHandPos[i] = s.bodyPos[i] - 55.5f + 11.f * i;  s.rHandPos[i] = s.bodyPos[i] + 27.75f - 9.f * i;
        s.lHandRot[i] = 91.25f - 40.f * i;  s.rHandRot[i] = -133.5f + 22.f * i;
    }
    s.onBoard = 1; s.grounded = 1; s.bailing = 0;
    s.pushFlags = 0x40; s.pushState = 3; s.brakeState = 2;
    s.pushSpeed = 1.734f;                       // deliberately NOT 1.0 -- see the assertion below
    s.headYaw = -37; s.headPitch = 22;          // deliberately NOT 0 -- 0 is the neutral AND the fallback
    s.crankOn = 1; s.crankDefOff = 3; s.crankPocket = 0.7351f;
    strcpy_s(s.trickName, "TRICK_RGS_KickFlip");
    // Grind fields. Ratios deliberately NOT 0..1 (the codec must not assume a range, only clamp at
    // +/-1000), name at a different length than the trick's, board mode = the in-hand 9.
    strcpy_s(s.grindName, "GRIND_BS_5050_Regular_Long");
    s.grindPitch = -3.875f; s.grindYaw = 271.25f;
    s.boardMode = 9;
    // Broken state deliberately NOT 0 (the intact default and every failure path's fallback) and NOT
    // 1 (the only value the game currently sends) -- the byte must travel value-preserving.
    s.brokenState = 2;
    s.boardSim = 1;                             // a board loose on the ground, not one under an arm
    // The physics overlay: three bones, deliberately NOT bones 0..2, since the wire carries the
    // sender's own index and a receiver maps it by name.
    s.povN = 3;
    for (int i = 0; i < 3; i++) {
        s.povBone[i] = (uint8_t)(11 + i * 7);
        s.povRot[i][0] = 0.f; s.povRot[i][1] = 0.f;
        s.povRot[i][2] = (i == 1) ? 0.7071068f : 0.f;
        s.povRot[i][3] = (i == 1) ? 0.7071068f : 1.f;
        s.povPos[i][0] = 3.5f + i;  s.povPos[i][1] = -12.25f - i;  s.povPos[i][2] = 40.f + i * 2;
    }
    // anim blob: field-table-shaped, adversarial values -- zeros, ratios, a big magnitude that MUST
    // escape to f32, negatives, and byte fields.
    { int off = 0, i = 0;
      for (; i < AnimFieldCount(); i++) {
          const AnimField& f = AnimFieldAt(i);
          if (off + f.size > (int)sizeof(s.anim)) break;
          if (f.size == 1) s.anim[off] = (uint8_t)((i % 3 == 0) ? 0 : (i & 0x7f));
          else for (int c = 0; c < f.size / 4; c++) {
              float v = 0;
              switch (i % 5) { case 0: v = 0.f; break;           case 1: v = 0.73512f; break;
                               case 2: v = -123.456f; break;     case 3: v = 100000.123f; break;
                               case 4: v = 1e-4f; break; }
              memcpy(s.anim + off + c * 4, &v, 4);
          }
          off += f.size;
      }
      s.animLen = (uint16_t)off; }
    // ---- the AUDIO section, deliberately at its caps and full of values the encoding does NOT
    // promise to preserve exactly: names at the length limit, a negative parameter value, a pitch far
    // outside 0..1, a position beyond the f16 relative clamp. The format only promises a clamp, and
    // the assertions below state exactly that and nothing more.
    s.nLoops = kAudioMaxLoops; s.nEvents = kAudioMaxEvents;
    for (int i = 0; i < kAudioMaxLoops; i++) {
        AudioLoop& l = s.loops[i];
        l.slot = (uint8_t)(200 + i);                       // slot ids are the sender's, and they wrap
        l.attach = (uint8_t)(i % 4);
        // Names are filled to the LAST usable byte. A cue field one byte too short silently truncates
        // real names such as `SCU_Onboard_WheelSpinning_Looping` (33 chars) and every lookup for that
        // sound fails. A cap is only tested by a value that reaches it.
        for (int c = 0; c < kAudioCueLen - 1; c++) l.cue[c] = (char)('A' + ((c + i) % 26));
        l.cue[kAudioCueLen - 1] = 0;
        l.rel[0] = -18.5f + i; l.rel[1] = 4.25f; l.rel[2] = 3000.f;              // z beyond the clamp
        l.vol = 0.6875f + i * 0.01f; l.pitch = 3.5f;                             // pitch is NOT 0..1
        l.nParam = kAudioMaxParams;
        // `GrindDropHeightIndex` is exactly 20 chars -- a real name that a 20-byte field mangles.
        strcpy_s(l.param[0].name, "GrindDropHeightIndex"); l.param[0].value = (int16_t)-1234;
        for (int c = 0; c < kAudioParamLen - 1; c++) l.param[1].name[c] = (char)('a' + (c % 26));
        l.param[1].name[kAudioParamLen - 1] = 0;
        l.param[1].value = (int16_t)7;
    }
    for (int i = 0; i < kAudioMaxEvents; i++) {
        AudioEvent& e = s.events[i];
        e.id = (uint16_t)(65530 + i);                      // ids near the u16 wrap
        e.attach = (uint8_t)(i % 4);
        for (int c = 0; c < kAudioCueLen - 1; c++) e.cue[c] = (char)('a' + ((c * 3 + i) % 26));
        e.cue[kAudioCueLen - 1] = 0;
        e.rel[0] = 11.f * i; e.rel[1] = -55.5f; e.rel[2] = 2.25f;
        e.vol = 1.25f; e.pitch = 0.875f; e.start = 0.5f; e.ageMs = (uint16_t)(37 + i * 400);
    }
    // Headroom for the appended trailer (minor >= 1). This check is about FIDELITY -- every field
    // round-trips exactly -- so it must not sit on the bare 1 KB ceiling, where a maximal packet
    // rightly drops its last audio event to fit the trailer. The ceiling itself is poseSliceCheck's.
    // Sized past the trailer's MAXIMUM (16 B since minor 4's articulation); 8 covered minor 2's 3 B.
    uint8_t pkt[1024 + 32];
    const int n = Pack(s, 123456789ull, pkt, sizeof(pkt));
    if (n <= 0) { printf("  codec: Pack failed\n"); return false; }
    State o; uint64_t su = 0;
    if (!Unpack(pkt, n, o, &su)) { printf("  codec: Unpack failed\n"); return false; }
    // The timestamp travels in 0.25 ms units; the promise is +/-250 us, far inside the ~16 ms
    // snapshot spacing the playback clock interpolates across.
    if (su > 123456789ull || 123456789ull - su > 250) {
        printf("  codec: senderUs %llu not within 250us of sent\n", (unsigned long long)su); return false; }
    int bad = 0;
    auto near1 = [&](float a, float b, float tol, const char* what) {
        if (fabsf(a - b) > tol) { printf("  codec: %s %.6f != %.6f (tol %.4f)\n", what, a, b, tol); bad++; } };
    auto qNear = [&](const float* a, const float* b, const char* what) {
        float d = 0; for (int i = 0; i < 4; i++) d += a[i] * b[i];
        if (fabsf(d) < 0.9999905f) { printf("  codec: quat %s dot=%.7f\n", what, d); bad++; } };  // <0.25 deg
    for (int i = 0; i < 3; i++) {
        near1(o.bodyPos[i], s.bodyPos[i], 0.0f, "bodyPos");                    // the anchor is exact
        near1(o.deckPos[i], s.deckPos[i], 0.15f, "deckPos");
        near1(o.relPos[i], s.relPos[i], 0.1f, "relPos");
        near1(o.lFootPos[i], s.lFootPos[i], 0.1f, "lFootPos");    // abs-h16 mode: small values as-is
        near1(o.rFootPos[i], s.rFootPos[i], 0.1f, "rFootPos");
        near1(o.lFootRot[i], s.lFootRot[i], 0.25f, "lFootRot");
        near1(o.rFootRot[i], s.rFootRot[i], 0.25f, "rFootRot");
        near1(o.lHandPos[i], s.lHandPos[i], 0.15f, "lHandPos");   // rel mode: h16 offset off bodyPos
        near1(o.rHandPos[i], s.rHandPos[i], 0.15f, "rHandPos");
        near1(o.lHandRot[i], s.lHandRot[i], 0.25f, "lHandRot");
        near1(o.rHandRot[i], s.rHandRot[i], 0.25f, "rHandRot");
    }
    qNear(o.deckQuat, s.deckQuat, "deck"); qNear(o.bodyQuat, s.bodyQuat, "body"); qNear(o.meshQuat, s.meshQuat, "mesh");
    if (strcmp(o.trickName, s.trickName)) { printf("  codec: trickName '%s'\n", o.trickName); bad++; }
    if (strcmp(o.grindName, s.grindName)) { printf("  codec: grindName '%s'\n", o.grindName); bad++; }
    near1(o.grindPitch, s.grindPitch, 0.01f, "grindPitch");
    near1(o.grindYaw,   s.grindYaw,   0.25f, "grindYaw");     // f16 at ~271: quantum ~0.25
    if (o.boardMode != 9) { printf("  codec: boardMode %d\n", o.boardMode); bad++; }
    if (o.brokenState != 2) { printf("  codec: brokenState %d\n", o.brokenState); bad++; }
    if (o.boardSim != 1) { printf("  codec: boardSim %d\n", o.boardSim); bad++; }
    if (o.povN != 3) { printf("  codec: povN %d\n", (int)o.povN); bad++; }
    else for (int i = 0; i < 3; i++) {
        if (o.povBone[i] != s.povBone[i]) { printf("  codec: povBone[%d] %d\n", i, (int)o.povBone[i]); bad++; }
        qNear(o.povRot[i], s.povRot[i], "povRot");
        for (int c = 0; c < 3; c++) near1(o.povPos[i][c], s.povPos[i][c], 0.15f, "povPos");
    }

    // A BOARD THAT HAS ROLLED AWAY. The deck used to travel only as a body-relative h16 delta clamped
    // to 20 m, on the reasoning that a board further than that from its rider was garbage anyway --
    // true until sitting let one be set down and roll. Past the clamp the delta saturated and every
    // observer pinned the board 20 m from its owner while the real one kept going. A LOOSE board now
    // travels absolute, so 50 m has to come back exactly; a RIDDEN one keeps the delta, and this
    // pins that too, so the cheap encoding cannot be lost by accident either.
    {
        State f{}; f.deckQuat[3] = 1.f; f.bodyPosOk = 1;
        f.bodyPos[0] = 12345.67f; f.bodyPos[1] = -9876.5f; f.bodyPos[2] = 42.125f;
        f.deckPos[0] = f.bodyPos[0] + 5000.f;      // 50 m away: well past the old clamp
        f.deckPos[1] = f.bodyPos[1] - 3000.f;
        f.deckPos[2] = f.bodyPos[2] + 250.f;
        f.boardSim = 1;
        uint8_t fb[4096];
        const int fn = Pack(f, 123456789ull, fb, sizeof(fb));
        State fo;
        if (fn <= 0 || !Unpack(fb, fn, fo, nullptr)) { printf("  codec: loose-board pack/unpack failed\n"); bad++; }
        else for (int i = 0; i < 3; i++)
            near1(fo.deckPos[i], f.deckPos[i], 0.15f, "loose deckPos at 50 m");

        f.boardSim = 0;                            // ridden: the delta, and the clamp is expected
        const int rn = Pack(f, 123456789ull, fb, sizeof(fb));
        State ro;
        if (rn <= 0 || !Unpack(fb, rn, ro, nullptr)) { printf("  codec: ridden-board pack/unpack failed\n"); bad++; }
        else if (rn >= fn) { printf("  codec: ridden board is not cheaper (%d >= %d)\n", rn, fn); bad++; }
    }

    // THE OVERLAY'S INTERPOLATION RULE. The set of bones physics is moving turns over as the game
    // hands weight from one body to another, so two snapshots do not always describe the same bones.
    // Same set: blend. DIFFERENT set: step, because bone A's physics pose must never be blended
    // toward bone B's -- that is a skeleton being torn between two unrelated targets.
    {
        State a{}, b{}, o2{};
        a.deckQuat[3] = 1.f; b.deckQuat[3] = 1.f;
        a.povN = b.povN = 2;
        for (int i = 0; i < 2; i++) {
            a.povBone[i] = b.povBone[i] = (uint8_t)(20 + i);
            a.povRot[i][3] = b.povRot[i][3] = 1.f;
            a.povPos[i][0] = 0.f;   b.povPos[i][0] = 10.f;
        }
        InterpStates(a, b, 0.5f, o2);
        for (int i = 0; i < 2; i++)
            near1(o2.povPos[i][0], 5.0f, 0.001f, "overlay blends a matching set");

        b.povBone[1] = 99;                       // the set turned over between the two snapshots
        State o3{};
        InterpStates(a, b, 0.5f, o3);
        for (int i = 0; i < 2; i++)
            near1(o3.povPos[i][0], 0.0f, 0.001f, "overlay STEPS when the set changes");
    }
    if (o.crankDefOff != 3 || !o.crankOn) { printf("  codec: crank fields\n"); bad++; }
    near1(o.crankPocket, s.crankPocket, 0.001f, "crankPocket");
    if (o.pushFlags != 0x40 || o.pushState != 3 || o.brakeState != 2) { printf("  codec: push/brake\n"); bad++; }
    // PushSpeedMultiplier is asserted with a value that is NOT 1.0, because 1.0 is both the neutral
    // rate and every failure path's fallback -- a gate that tested 1.0 would pass on a field that
    // never made it onto the wire at all.
    near1(o.pushSpeed, s.pushSpeed, 0.005f, "pushSpeed");
    if (o.headYaw != -37 || o.headPitch != 22) { printf("  codec: head look %d/%d\n", (int)o.headYaw, (int)o.headPitch); bad++; }
    if (o.animLen != s.animLen) { printf("  codec: animLen %d != %d\n", o.animLen, s.animLen); bad++; }
    { int off = 0;
      for (int i = 0; i < AnimFieldCount(); i++) {
          const AnimField& f = AnimFieldAt(i);
          if (off + f.size > (int)o.animLen) break;
          if (f.size == 1) { if (o.anim[off] != s.anim[off]) { printf("  codec: anim byte fld %d\n", i); bad++; } }
          else for (int c = 0; c < f.size / 4; c++) {
              float a, b; memcpy(&a, s.anim + off + c * 4, 4); memcpy(&b, o.anim + off + c * 4, 4);
              if (fabsf(a - b) > 0.0015f + 0.0015f * fabsf(a)) { printf("  codec: anim fld %d %.6f != %.6f\n", i, a, b); bad++; }
          }
          off += f.size;
      } }
    // ---- audio. The promise is: every record that fits survives whole, identity (slot/id/name/
    // parameter) is exact, and magnitudes survive to f16 precision within the stated clamps.
    if (o.nLoops != s.nLoops)   { printf("  codec: nLoops %d != %d\n", o.nLoops, s.nLoops); bad++; }
    if (o.nEvents != s.nEvents) { printf("  codec: nEvents %d != %d\n", o.nEvents, s.nEvents); bad++; }
    for (int i = 0; i < o.nLoops && i < s.nLoops; i++) {
        const AudioLoop& a = s.loops[i]; const AudioLoop& b = o.loops[i];
        if (b.slot != a.slot || b.attach != a.attach) { printf("  codec: loop %d slot/attach\n", i); bad++; }
        if (strcmp(a.cue, b.cue)) { printf("  codec: loop %d cue '%s' != '%s'\n", i, b.cue, a.cue); bad++; }
        // A cue name that reaches the cap must arrive WHOLE. A truncated name is not a shorter name,
        // it is a DIFFERENT identity that can never resolve on the receiver.
        if ((int)strlen(b.cue) != kAudioCueLen - 1) {
            printf("  codec: loop %d cue truncated to %d (cap allows %d)\n", i, (int)strlen(b.cue), kAudioCueLen - 1); bad++; }
        for (int p = 0; p < b.nParam && p < a.nParam; p++)
            if (strlen(b.param[p].name) != strlen(a.param[p].name)) {
                printf("  codec: loop %d param %d name truncated\n", i, p); bad++; }
        near1(b.vol, a.vol, 0.001f, "loop vol");
        near1(b.pitch, a.pitch, 0.01f, "loop pitch");         // 3.5 survives: the clamp is +/-100
        near1(b.rel[0], a.rel[0], 0.05f, "loop rel.x");
        near1(b.rel[2], 2000.f, 1.0f, "loop rel.z clamp");    // the promise is a CLAMP, not the value
        if (b.nParam != a.nParam) { printf("  codec: loop %d nParam\n", i); bad++; }
        for (int p = 0; p < b.nParam && p < a.nParam; p++) {
            if (strcmp(a.param[p].name, b.param[p].name) || a.param[p].value != b.param[p].value) {
                printf("  codec: loop %d param %d '%s'=%d\n", i, p, b.param[p].name, b.param[p].value); bad++; }
        }
    }
    for (int i = 0; i < o.nEvents && i < s.nEvents; i++) {
        const AudioEvent& a = s.events[i]; const AudioEvent& b = o.events[i];
        if (b.id != a.id || b.attach != a.attach) { printf("  codec: event %d id/attach\n", i); bad++; }
        if (strcmp(a.cue, b.cue)) { printf("  codec: event %d cue '%s' != '%s'\n", i, b.cue, a.cue); bad++; }
        if (b.ageMs != a.ageMs) { printf("  codec: event %d ageMs %u != %u\n", i, b.ageMs, a.ageMs); bad++; }
        near1(b.vol, a.vol, 0.001f, "event vol");
        near1(b.start, a.start, 0.001f, "event start");
    }
    // A driver packet must carry NO pose -- the two lanes are alternatives, never both.
    if (o.poseN != 0) { printf("  codec: driver packet carried a pose (%u)\n", o.poseN); bad++; }
    // `replaying` rides a SPARE BIT of f2 alongside four existing flags, which is the shape of bug
    // where a new bit lands on top of an old one. `s.replaying` is false here, so this asserts the
    // default does not leak on while its four neighbours (checked above) are set.
    if (o.replaying) { printf("  codec: replaying set on a packet that never asked for it\n"); bad++; }
    // `typing` rides f2 bit 128, the same spare-bit shape: assert both directions so a new bit can
    // neither appear from nothing nor land on top of a neighbour.
    if (o.typing) { printf("  codec: typing set on a packet that never asked for it\n"); bad++; }
    {
        State t = s; t.typing = 1;
        uint8_t tp[1400]; uint64_t tu = 0; State to{};
        const int tn = Pack(t, 7, tp, sizeof(tp));
        if (tn <= 0 || !Unpack(tp, tn, to, &tu) || !to.typing || to.replaying) {
            printf("  codec: typing bit did not round-trip cleanly\n"); bad++;
        }
    }

    // ---- THE POSE LANE, tested in the shape it actually ships in. When the sender has a pose it
    // drops the driver blob and feet, which are inert during replay playback, so "full drivers AND a
    // full skeleton" is a packet that cannot occur and asserting it would assert a fiction. What is
    // asserted: the skeleton survives WHOLE, and the lane is ALL OR NOTHING (half a skeleton is not a
    // degraded pose, it is a scrambled one).
    {
        State p = s;
        p.animLen = 0; p.feetOk = 0;                       // exactly what pose::Capture does
        p.replaying = true;                                // and the flag that asks for it
        p.poseN = 70;                                      // the measured skater rig
        for (int b = 0; b < p.poseN; b++) {
            const float a = 0.017f * (b + 1);              // deliberately NOT axis-aligned: a
            float q[4] = { sinf(a) * 0.4f, cosf(a) * 0.5f, sinf(a * 2.f) * 0.3f, 0.f };
            float l2 = q[0]*q[0] + q[1]*q[1] + q[2]*q[2];
            q[3] = sqrtf(1.f - (l2 > 0.9f ? 0.9f : l2));   // smallest-three flatters axis-aligned quats
            const float n = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
            for (int c = 0; c < 4; c++) p.poseRot[b][c] = q[c] / n;
            p.posePos[b][0] = -37.5f + b * 1.25f;
            p.posePos[b][1] = 12.75f;
            p.posePos[b][2] = (b == 3) ? 5000.f : (float)b * -0.5f;   // one beyond the clamp
        }
        uint8_t ppkt[1024];
        const int pn = Pack(p, 42ull, ppkt, sizeof(ppkt));
        if (pn <= 0) { printf("  codec: pose Pack failed\n"); bad++; }
        else {
            State po; uint64_t psu = 0;
            if (!Unpack(ppkt, pn, po, &psu)) { printf("  codec: pose Unpack failed\n"); bad++; }
            else {
                if (po.poseN != p.poseN) { printf("  codec: poseN %u != %u\n", po.poseN, p.poseN); bad++; }
                for (int b = 0; b < po.poseN && b < p.poseN; b++) {
                    qNear(po.poseRot[b], p.poseRot[b], "poseRot");
                    near1(po.posePos[b][0], p.posePos[b][0], 0.05f, "posePos.x");
                    near1(po.posePos[b][1], p.posePos[b][1], 0.05f, "posePos.y");
                }
                if (po.poseN > 3) near1(po.posePos[3][2], 1000.f, 1.0f, "posePos clamp");
                if (po.animLen != 0) { printf("  codec: pose packet carried a driver blob\n"); bad++; }
                if (!po.replaying) { printf("  codec: replaying lost in transit\n"); bad++; }
                // The four f2 neighbours must survive the new bit -- this catches a bit that lands on
                // one of them.
                if (!po.grounded || !po.crankOn || !po.trickName[0] || !po.grindName[0]) {
                    printf("  codec: replaying clobbered an f2 neighbour\n"); bad++; }
                for (int L = 0; L < pn; L++) { State t; if (Unpack(ppkt, L, t, nullptr)) {
                    printf("  codec: truncated POSE packet parsed at %d/%d\n", L, pn); bad++; break; } }
                printf("codec pose lane: %d bytes for a %u-bone skeleton\n", pn, po.poseN);
            }
        }
    }
    // The same hostile-string rule on the SNAPSHOT lane. These two names are logged verbatim by the
    // proxy ("trick def '%s' -> RESOLVED"), so a newline here forges log lines just as well.
    {
        State hs = s;
        snprintf(hs.trickName, sizeof(hs.trickName), "Trick\n[proxy] forged\x1b");
        snprintf(hs.grindName, sizeof(hs.grindName), "Grind\r\x7f\xc3\xa9");
        uint8_t hb[1024]; State ho;
        const int hn = Pack(hs, 7ull, hb, sizeof(hb));
        if (hn <= 0 || !Unpack(hb, hn, ho, nullptr)) {
            printf("  codec: hostile-name snapshot failed to round-trip\n"); bad++;
        } else {
            const char* names[2] = { ho.trickName, ho.grindName };
            const char* sent[2]  = { hs.trickName, hs.grindName };
            for (int i = 0; i < 2; i++) {
                for (const char* p = names[i]; *p; p++) {
                    const unsigned char u = (unsigned char)*p;
                    if (u < 0x20 || u > 0x7e) {
                        printf("  codec: %s name kept a non-printable byte 0x%02x\n",
                               i ? "grind" : "trick", u); bad++; break;
                    }
                }
                if (strlen(names[i]) != strlen(sent[i])) {
                    printf("  codec: %s name length changed\n", i ? "grind" : "trick"); bad++;
                }
            }
        }
    }

    // truncation fuzz: NO strict prefix of a valid packet may parse.
    for (int L = 0; L < n; L++) { State t; if (Unpack(pkt, L, t, nullptr)) { printf("  codec: truncated packet parsed at len %d/%d\n", L, n); bad++; break; } }

    // ---- the COSMETICS message type (its own magic on the same transport).
    {
        CosmeticSet cs{};
        cs.stance = 1; cs.modDigest = 0xDEADBEEFCAFEF00Dull;
        strcpy_s(cs.skaterName, "SkaterMale01");
        strcpy_s(cs.visualDef, "SVD_Male_Default_Long_Asset_Name_Here");
        cs.nChar = 24; cs.nBoard = 16;                       // deliberately FULL: exercises the cap logic
        for (int i = 0; i < cs.nChar; i++) {
            cs.chr[i].cat = i * 7 - 3;                       // negative + sparse category keys
            cs.chr[i].inst = (uint8_t)(i * 3);
            cs.chr[i].variant = (i % 2) ? -i : i * 1000;
            snprintf(cs.chr[i].name, sizeof(cs.chr[i].name), "Item_Clothing_%02d_LongIshName", i);
        }
        for (int i = 0; i < cs.nBoard; i++) {
            cs.brd[i].cat = i; cs.brd[i].inst = 1; cs.brd[i].variant = i;
            snprintf(cs.brd[i].name, sizeof(cs.brd[i].name), "Deck_Graphic_%02d", i);
        }
        for (int i = 0; i < cs.nChar; i++) {                 // colours on every slot
            cs.chr[i].instVariant = i - 2; cs.chr[i].sockHeight = (uint8_t)(i & 3);
            cs.chr[i].nColors = 3;
            for (int k = 0; k < 3; k++) {
                snprintf(cs.chr[i].colors[k].key, sizeof(cs.chr[i].colors[k].key), "Slot_%02d_%d", i, k);
                cs.chr[i].colors[k].enabled = (uint8_t)(k & 1);
                for (int q = 0; q < 4; q++) cs.chr[i].colors[k].rgba[q] = 0.125f * (float)(k + q);
            }
        }
        cs.chr[5].name[0] = 0;                               // an empty slot must survive the round trip
        // Per-SECTION packets: the whole point is that a full wardrobe cannot let clothing starve the
        // board slots, so the gate asserts BOTH sections survive a full set.
        uint8_t cpkt[2][1000]; int cn[2] = {0,0};
        CosmeticSet merged{};
        bool cosOk = true;
        for (uint8_t sec = kCosClothing; sec <= kCosBoard; sec++) {
            cn[sec] = PackCosmetics(cs, sec, cpkt[sec], sizeof(cpkt[sec]));
            if (cn[sec] <= 0) { printf("  codec: PackCosmetics(section %d) failed\n", sec); bad++; cosOk = false; continue; }
            if (!IsCosmeticsPacket(cpkt[sec], cn[sec]) || IsCosmeticsPacket(pkt, n)) {
                printf("  codec: cosmetics/snapshot magics not distinguishable\n"); bad++; }
            CosmeticSet co; uint8_t got = 0xff;
            if (!UnpackCosmetics(cpkt[sec], cn[sec], co, &got) || got != sec) {
                printf("  codec: UnpackCosmetics(section %d) failed\n", sec); bad++; cosOk = false; continue; }
            if (co.stance != cs.stance || co.modDigest != cs.modDigest) { printf("  codec: cos scalars\n"); bad++; }
            if (strcmp(co.skaterName, cs.skaterName) || strcmp(co.visualDef, cs.visualDef)) {
                printf("  codec: cos names\n"); bad++; }
            if (sec == kCosBoard) { memcpy(merged.brd, co.brd, sizeof(merged.brd)); merged.nBoard = co.nBoard; }
            else                  { memcpy(merged.chr, co.chr, sizeof(merged.chr)); merged.nChar  = co.nChar;  }
            for (int L = 0; L < cn[sec]; L++) {
                CosmeticSet t;
                if (UnpackCosmetics(cpkt[sec], L, t, nullptr)) {
                    printf("  codec: truncated cosmetics parsed at %d/%d\n", L, cn[sec]); bad++; break; }
            }
        }
        if (cosOk) {
            // The regression this gate exists for: a single-packet encoding fits 24 clothing slots
            // and only 2 of 16 board slots, silently starving board graphics. The per-section split
            // prevents that, so the BOARD section must survive whole no matter how heavy clothing
            // gets. WITHIN a section, overflow is allowed and must be GRACEFUL: whole trailing slots
            // are dropped (a prefix) and the count written is reported. Asserting "all 24 fit" would
            // be asserting a packet SIZE, not the format's promise.
            if (merged.nBoard != cs.nBoard) {
                printf("  codec: board section starved by clothing (%d/%d)\n",
                       (int)merged.nBoard, (int)cs.nBoard); bad++; }
            if (merged.nChar > cs.nChar) { printf("  codec: clothing count grew\n"); bad++; }
            for (int i = 0; i < merged.nChar; i++) {
                if (merged.chr[i].cat != cs.chr[i].cat || merged.chr[i].inst != cs.chr[i].inst ||
                    merged.chr[i].variant != cs.chr[i].variant || strcmp(merged.chr[i].name, cs.chr[i].name)) {
                    printf("  codec: cos clothing %d\n", i); bad++; break; }
            }
            for (int i = 0; i < merged.nBoard; i++) {
                if (merged.brd[i].cat != cs.brd[i].cat || merged.brd[i].variant != cs.brd[i].variant ||
                    strcmp(merged.brd[i].name, cs.brd[i].name)) {
                    printf("  codec: cos board %d\n", i); bad++; break; }
            }
            // A snapshot packet must never decode as cosmetics, or vice versa.
            { CosmeticSet t; State t2;
              if (UnpackCosmetics(pkt, n, t, nullptr) || Unpack(cpkt[0], cn[0], t2, nullptr)) {
                  printf("  codec: cross-type decode accepted\n"); bad++; } }
            // ---- HOSTILE STRINGS. A length-bounded string is still an ARBITRARY BYTE STRING, and
            // every one of these is drawn in the world or written to the log. The gate feeds bytes a
            // legitimate sender can never produce -- controls, an ESC, a DEL, and high bytes -- and
            // asserts that nothing outside printable ASCII survives the trip.
            {
                CosmeticSet h{};
                h.stance = 1;
                // "Bad\n[mp] forged" is the attack that matters: a newline lets a peer's NAME write
                // what looks like a genuine mod log line into the log used for diagnosis.
                snprintf(h.skaterName, sizeof(h.skaterName), "Bad\n[mp] forged\r\x1b[31m\x7f\xc3\xa9");
                snprintf(h.mapName,    sizeof(h.mapName),    "Map\nname");
                snprintf(h.visualDef,  sizeof(h.visualDef),  "Vis\tdef");
                h.nChar = 1;
                h.chr[0].cat = 3; h.chr[0].inst = 1; h.chr[0].variant = 0;
                snprintf(h.chr[0].name, sizeof(h.chr[0].name), "Item\nName");
                h.chr[0].nColors = 1;
                snprintf(h.chr[0].colors[0].key, sizeof(h.chr[0].colors[0].key), "Key\x01\x02");
                h.chr[0].colors[0].enabled = 1;

                uint8_t hp[1000]; CosmeticSet ho; uint8_t hsec = 0;
                const int hn = PackCosmetics(h, kCosClothing, hp, sizeof(hp));
                if (hn <= 0 || !UnpackCosmetics(hp, hn, ho, &hsec)) {
                    printf("  codec: hostile-string cosmetics packet failed to round-trip\n"); bad++;
                } else {
                    struct { const char* what; const char* got; const char* sent; } chk[] = {
                        { "skaterName", ho.skaterName, h.skaterName },
                        { "mapName",    ho.mapName,    h.mapName    },
                        { "visualDef",  ho.visualDef,  h.visualDef  },
                        { "item name",  ho.nChar ? ho.chr[0].name : "", h.chr[0].name },
                        { "colour key", ho.nChar ? ho.chr[0].colors[0].key : "", h.chr[0].colors[0].key },
                    };
                    for (const auto& c : chk) {
                        for (const char* p = c.got; *p; p++) {
                            const unsigned char u = (unsigned char)*p;
                            if (u < 0x20 || u > 0x7e) {
                                printf("  codec: %s kept a non-printable byte 0x%02x\n", c.what, u);
                                bad++; break;
                            }
                        }
                        // Sanitising must REPLACE, not drop: a shortened string would mean the filter
                        // is silently editing content rather than neutralising it.
                        if (strlen(c.got) != strlen(c.sent)) {
                            printf("  codec: %s length changed %d -> %d\n", c.what,
                                   (int)strlen(c.sent), (int)strlen(c.got)); bad++;
                        }
                    }
                    // The legitimate leading run must be untouched -- the filter neutralises, it does
                    // not mangle names that were fine.
                    if (strncmp(ho.skaterName, "Bad", 3)) { printf("  codec: sanitiser ate clean ASCII\n"); bad++; }
                }
                // ...and a name that fills the field to the cap still arrives WHOLE; silent
                // truncation of names at the cap is exactly the gap this closes.
                CosmeticSet full{};
                for (int i = 0; i < (int)sizeof(full.skaterName) - 1; i++) full.skaterName[i] = 'A';
                uint8_t fp[1000]; CosmeticSet fo;
                const int fn = PackCosmetics(full, kCosClothing, fp, sizeof(fp));
                if (fn <= 0 || !UnpackCosmetics(fp, fn, fo, nullptr) ||
                    strcmp(fo.skaterName, full.skaterName)) {
                    printf("  codec: a name at the field cap did not survive (%d chars)\n",
                           fn > 0 ? (int)strlen(fo.skaterName) : -1); bad++;
                }
            }
            // A REALISTIC loadout must fit COMPLETELY -- truncation is the safety valve for absurd
            // input, never the shipping path. This is the case that actually protects players.
            {
                CosmeticSet real{};
                strcpy_s(real.skaterName, "SkaterMale01");
                strcpy_s(real.visualDef, "SVD_Male_Default");
                real.nChar = 8; real.nBoard = 4;
                for (int i = 0; i < real.nChar; i++) {
                    real.chr[i].cat = 1 << i; real.chr[i].nColors = 3; real.chr[i].instVariant = i;
                    snprintf(real.chr[i].name, sizeof(real.chr[i].name), "CIT_AMXX_GEN_Item_%02d", i);
                    for (int k = 0; k < 3; k++) {
                        snprintf(real.chr[i].colors[k].key, sizeof(real.chr[i].colors[k].key), "Color_%d", k);
                        for (int q = 0; q < 4; q++) real.chr[i].colors[k].rgba[q] = 0.25f * (float)(k + 1);
                    }
                }
                for (int i = 0; i < real.nBoard; i++) {
                    real.brd[i].cat = 128 << i; real.brd[i].nColors = 2;
                    snprintf(real.brd[i].name, sizeof(real.brd[i].name), "CIT_DG_Deck_%02d", i);
                }
                uint8_t rp[1000]; CosmeticSet ro; uint8_t sec2 = 0;
                for (uint8_t sec = kCosClothing; sec <= kCosBoard; sec++) {
                    const int rn = PackCosmetics(real, sec, rp, sizeof(rp));
                    if (rn <= 0 || !UnpackCosmetics(rp, rn, ro, &sec2)) {
                        printf("  codec: realistic loadout pack/unpack failed\n"); bad++; break; }
                    const int got  = (sec == kCosBoard) ? ro.nBoard   : ro.nChar;
                    const int want = (sec == kCosBoard) ? real.nBoard : real.nChar;
                    if (got != want) {
                        printf("  codec: a REALISTIC loadout did not fit (%d/%d in section %d, %d bytes)\n",
                               got, want, sec, rn); bad++; }
                    if (sec == kCosClothing && (ro.chr[0].nColors != 3 ||
                        fabsf(ro.chr[0].colors[1].rgba[0] - 0.5f) > 0.002f ||
                        ro.chr[3].instVariant != 3)) {
                        printf("  codec: colour/instance round-trip\n"); bad++; }
                }
            }
            if (!bad) printf("codec cosmetics: PASS (%d + %d bytes, %d clothing + %d board slots)\n",
                             cn[0], cn[1], (int)merged.nChar, (int)merged.nBoard);
        }
    }
    // ---- CHAT. It is the only wire field a STRANGER types, so this gate is about hostile input as
    // much as round-tripping: a truncated packet, a control character and an empty message must be
    // refused or cleaned rather than reaching a text renderer.
    {
        int cbad = 0;
        uint8_t cp[256];
        ChatMsg m; m.id = 0x12345678u;
        strcpy_s(m.name, "matsix");
        strcpy_s(m.text, "kickflip that rail, i dare you");
        const int cn = PackChat(m, cp, sizeof(cp));
        if (cn <= 0) { printf("  chat: PackChat failed\n"); cbad++; }
        else {
            if (!IsChatPacket(cp, cn))       { printf("  chat: own packet not recognised\n"); cbad++; }
            if (IsCosmeticsPacket(cp, cn))   { printf("  chat: MAGIC COLLIDES with cosmetics\n"); cbad++; }
            if (IsChatPacket(pkt, n))        { printf("  chat: a POSE packet parsed as chat\n"); cbad++; }
            ChatMsg o;
            if (!UnpackChat(cp, cn, o))      { printf("  chat: round-trip failed\n"); cbad++; }
            else if (o.id != m.id || strcmp(o.name, m.name) || strcmp(o.text, m.text)) {
                printf("  chat: round-trip mismatch ('%s' / '%s')\n", o.name, o.text); cbad++; }
            for (int k = 0; k < cn; k++) {          // every truncation REFUSED, never half-parsed
                ChatMsg t;
                if (UnpackChat(cp, k, t)) { printf("  chat: accepted a %d-byte truncation\n", k); cbad++; break; }
            }
        }
        ChatMsg ctl; ctl.id = 1;
        strcpy_s(ctl.name, "x");
        strcpy_s(ctl.text, "a\x01" "b\x1b" "c");
        const int ctn = PackChat(ctl, cp, sizeof(cp));
        ChatMsg ctlOut;
        if (ctn > 0 && UnpackChat(cp, ctn, ctlOut)) {
            for (const char* q = ctlOut.text; *q; q++)
                if ((unsigned char)*q < 0x20) { printf("  chat: a control character survived\n"); cbad++; break; }
        }
        ChatMsg empty; empty.id = 2; strcpy_s(empty.name, "x");
        if (PackChat(empty, cp, sizeof(cp)) != 0) { printf("  chat: packed an EMPTY message\n"); cbad++; }
        bad += cbad;
        if (!cbad) printf("codec chat: PASS (%d bytes; truncation, control chars, magic isolation)\n", cn);
    }
    if (!bad) printf("codec round-trip + truncation fuzz: PASS (%d bytes packed, was ~%d raw)\n", n, 363 + (int)s.animLen);
    return bad == 0;
}

// =====================================================================================================
// THE AUDIO EVENT QUEUE. A different test shape from the rest of this harness: everything else judges
// a continuous signal by its residual, but a one-shot sound is judged by IDENTITY and TIME. The three
// properties that matter, and the failure each one guards against:
//   1. EXACTLY ONCE -- events are deliberately repeated in several packets to survive loss, so a
//      receiver that plays each copy would machine-gun the sound.
//   2. NOT LOST TO A PLAYHEAD JUMP -- Sample() skips whole snapshots on resync/starve/teleport, which
//      is why events do not ride the sampled State. This proves the queue survives that case.
//   3. NEVER PLAYED EARLY -- an event must wait for the playback clock to reach the moment it fired,
//      or a peer's pop arrives ahead of the animation that caused it.
// =====================================================================================================
// =====================================================================================================
// THE PUSH-TRANSITION QUEUE. Same shape as the audio gate, one property stronger: pushes are a STATE
// MACHINE, so ORDER is part of correctness, not just identity and time.
// The failure it guards: pushing is a TAP (faster tapping = more pushes/second) and the receiver's
// SetPushState is edge-triggered, so a transition that lives entirely between two snapshots is lost
// forever if the edge is read from a SAMPLED State. The test therefore taps FASTER than the publish
// rate, which a sampled path cannot represent at all.
// =====================================================================================================
static bool pushQueueCheck() {
    int bad = 0;
    Stream st{};
    State s{};
    s.deckQuat[3] = 1.f; s.bodyPosOk = 1;
    // 60 Hz publish, a push cycle every OTHER packet: 0,1,0,1,... i.e. a transition every 16.7 ms.
    // Sampling at a receiver that is a whole buffer-delay behind cannot see these as level changes.
    // Push and Sample must be INTERLEAVED, as the session does it: the stream maps a local clock to a
    // sender clock, so filing every packet first and only then sampling presents a local time that
    // has run backwards past every packet, and everything reads as lost. Draining every frame also
    // keeps the queue well inside its 12 slots, which is the load the shipping code sees.
    const int kTaps = 40;
    uint8_t expect[kTaps * 2]; int nExpect = 0;
    uint8_t got[kTaps * 4];    int nGot = 0;
    uint64_t now = 1000000ull;
    auto drain = [&]() {
        uint8_t b[8];
        const int n = st.DrainPushStates(b, 8);
        for (int i = 0; i < n && nGot < (int)sizeof(got); i++) got[nGot++] = b[i];
    };
    for (int i = 0; i < kTaps * 2; i++) {
        s.pushState = (uint8_t)(i & 1);                  // a transition every 16.7 ms
        if (nExpect == 0 || expect[nExpect - 1] != s.pushState) expect[nExpect++] = s.pushState;
        st.Push(s, now, now);
        State out; st.Sample(now, out);
        drain();
        now += 16700ull;
    }
    // Let the playback clock run past the tail -- it trails by the jitter buffer, so the last few
    // transitions are still queued when the packets stop.
    for (int f = 0; f < 60; f++) { State out; st.Sample(now, out); drain(); now += 8000ull; }
    // ORDER + COMPLETENESS. Every transition the sender made, in the order it made them. A gate that
    // only counted them would pass on a queue that shuffled the state machine.
    if (nGot < nExpect) {
        printf("  push: only %d of %d transitions arrived (fast taps are being lost)\n", nGot, nExpect);
        bad++;
    }
    const int cmp = nGot < nExpect ? nGot : nExpect;
    for (int i = 0; i < cmp; i++) {
        if (got[i] != expect[i]) {
            printf("  push: transition %d was %u, expected %u (queue reordered the state machine)\n",
                   i, got[i], expect[i]);
            bad++; break;
        }
    }
    // NEVER EARLY: nothing may be released before the playback clock reaches it. A fresh stream whose
    // playhead has not started must hand back nothing at all.
    {
        Stream st2{}; State s2{}; s2.deckQuat[3] = 1.f; s2.bodyPosOk = 1;
        s2.pushState = 1; st2.Push(s2, 5000000ull, 5000000ull);
        uint8_t b[4];
        if (st2.DrainPushStates(b, 4) != 0) { printf("  push: released with no playback clock\n"); bad++; }
    }
    // A REPEAT of the state already held is not an edge and must not be filed -- otherwise a steady
    // 60 Hz stream of "still pushing" would fire a push every packet.
    {
        Stream st3{}; State s3{}; s3.deckQuat[3] = 1.f; s3.bodyPosOk = 1;
        uint64_t t = 1000000ull;
        int total = 0;
        s3.pushState = 1;
        for (int i = 0; i < 30; i++) {
            st3.Push(s3, t, t);
            State o; st3.Sample(t, o);
            uint8_t b[8]; total += st3.DrainPushStates(b, 8);
            t += 16700ull;
        }
        for (int f = 0; f < 60; f++) {
            State o; st3.Sample(t, o);
            uint8_t b[8]; total += st3.DrainPushStates(b, 8);
            t += 8000ull;
        }
        if (total != 1) { printf("  push: a held state fired %d times, expected 1\n", total); bad++; }
    }
    if (!bad) printf("push transitions: PASS (%d fast taps, order preserved, none early)\n", nExpect);
    return bad == 0;
}

static bool audioEventCheck() {
    int bad = 0;
    // --- 1 + 2: repeats through a lossy wire. Each of 40 events is sent in 4 consecutive packets.
    // The two properties are NOT equally strong, and the gate states which is which:
    //   * EXACTLY-ONCE is absolute. It is a property of the id ring and holds at ANY loss rate.
    //   * DELIVERY is best-effort by construction -- 4 repeats through p loss leaves p^4. At 5% that
    //     is 6 in a million, so perfection is demanded. At 60% it is 13%, where demanding perfection
    //     would assert a coin flip rather than a behaviour. Assert the mechanism, not a lucky number.
    auto lossRun = [&](int lossPct, int demandDeliveredPct, const char* label) {
        Stream st{};
        State s{};
        s.bodyPosOk = 1; s.deckQuat[3] = 1.f;
        std::mt19937 rng(99);
        int played[64] = {};
        const uint64_t t0 = 1000000ull;
        int pending[8] = {}, repeats[8] = {}, nPend = 0, nextId = 1;
        // 60 tail frames with no new events: the playback clock runs a buffer-delay BEHIND the
        // sender, so the last events are still in flight when the sending stops. A test that stopped
        // with the sender would score its own impatience as packet loss.
        for (int frame = 0; frame < 260; frame++) {
            const uint64_t now = t0 + (uint64_t)frame * 16667ull;
            if (frame < 200 && frame % 5 == 0 && nextId <= 40 && nPend < 8) {
                pending[nPend] = nextId++; repeats[nPend] = 4; nPend++;
            }
            s.nEvents = 0;
            for (int i = 0; i < nPend && s.nEvents < kAudioMaxEvents; i++) {
                if (repeats[i] <= 0) continue;
                AudioEvent& e = s.events[s.nEvents++];
                e = AudioEvent{};
                e.id = (uint16_t)pending[i];
                strcpy_s(e.cue, "SC_Test");
                e.ageMs = (uint16_t)((4 - repeats[i]) * 17);   // it fired when the FIRST copy went out
                repeats[i]--;
            }
            int k = 0;
            for (int i = 0; i < nPend; i++) if (repeats[i] > 0) { pending[k] = pending[i]; repeats[k] = repeats[i]; k++; }
            nPend = k;
            if ((int)(rng() % 100) >= lossPct) st.Push(s, now, now);
            State out;
            st.Sample(now, out);
            AudioEvent got[8];
            const int n = st.DrainAudio(got, 8);
            for (int i = 0; i < n; i++) if (got[i].id < 64) played[got[i].id]++;
        }
        int delivered = 0, dupes = 0;
        for (int id = 1; id <= 40; id++) {
            if (played[id] == 1) delivered++;
            else if (played[id] > 1) dupes++;
        }
        // EXACTLY-ONCE: absolute, at any loss rate.
        if (dupes) { printf("  audio [%s]: %d event(s) played MORE THAN ONCE\n", label, dupes); bad++; }
        const int pct = delivered * 100 / 40;
        if (pct < demandDeliveredPct) {
            printf("  audio [%s]: only %d%% delivered (expected >= %d%%)\n", label, pct, demandDeliveredPct);
            bad++;
        }
    };
    lossRun(5,  100, "5% loss");     // realistic: 4 repeats make loss vanish
    lossRun(60,  75, "60% loss");    // extreme: exactly-once still absolute, delivery degrades gracefully
    // --- 3: an event must not fire before the playback clock reaches it. Push one stamped in the
    // sender's FUTURE relative to where the playhead will be, and demand silence.
    {
        Stream st{};
        State s{};
        s.bodyPosOk = 1; s.deckQuat[3] = 1.f;
        const uint64_t t0 = 5000000ull;
        for (int frame = 0; frame < 6; frame++) {              // prime the clock with plain snapshots
            const uint64_t now = t0 + (uint64_t)frame * 16667ull;
            s.nEvents = 0;
            st.Push(s, now, now);
            State out; st.Sample(now, out);
        }
        s.nEvents = 1;
        s.events[0] = AudioEvent{};
        s.events[0].id = 777; strcpy_s(s.events[0].cue, "SC_Late"); s.events[0].ageMs = 0;
        const uint64_t tNow = t0 + 6 * 16667ull;
        st.Push(s, tNow, tNow);
        AudioEvent got[4];
        State out; st.Sample(tNow, out);                        // playhead sits BEHIND by the buffer delay
        if (st.DrainAudio(got, 4) != 0) { printf("  audio: event fired BEFORE its playback time\n"); bad++; }
        // ...and it must arrive once the clock gets there.
        int seen = 0;
        for (int frame = 7; frame < 40 && !seen; frame++) {
            const uint64_t now = t0 + (uint64_t)frame * 16667ull;
            s.nEvents = 0; st.Push(s, now, now);
            State o2; st.Sample(now, o2);
            seen += st.DrainAudio(got, 4);
        }
        if (!seen) { printf("  audio: event never fired at all\n"); bad++; }
    }
    printf("audio one-shot queue (loss + repeats + ordering): %s\n", bad ? "FAIL" : "PASS");
    return bad == 0;
}


// ---- EXTRAPOLATION COHERENCE. When the sender goes quiet the stream projects position forward, and
// every world-space part of the skater must move by the SAME displacement. The deck and body always
// did; the world-space IK targets did not, so a projected ollie rendered as the body rising out of
// its own feet -- the limbs were not lagging, they were anchored to a position the body had left.
// The invariant is rigid: foot-to-deck and hand-to-deck offsets are whatever was last RECEIVED, and
// extrapolation may not change them by so much as a millimetre.
static bool extrapCoherenceCheck() {
    Stream st;
    State a{}; State b{};
    auto fill = [](State& s, float x) {
        s.bodyPosOk = 1; s.feetOk = 1; s.feetWorld = 1; s.handOk = 1; s.handWorld = 1;
        s.deckPos[0] = x;        s.deckPos[1] = 0; s.deckPos[2] = 0;
        s.bodyPos[0] = x;        s.bodyPos[1] = 0; s.bodyPos[2] = 90.f;
        s.lFootPos[0] = x - 15;  s.lFootPos[1] = 0; s.lFootPos[2] = 5.f;
        s.rFootPos[0] = x + 15;  s.rFootPos[1] = 0; s.rFootPos[2] = 5.f;
        s.lHandPos[0] = x - 25;  s.lHandPos[1] = 0; s.lHandPos[2] = 60.f;
        s.rHandPos[0] = x + 25;  s.rHandPos[1] = 0; s.rHandPos[2] = 60.f;
        s.deckQuat[3] = 1; s.bodyQuat[3] = 1;
    };
    fill(a, 0.f); fill(b, 100.f);                    // 100 cm in 100 ms = 10 m/s, a real skating speed
    st.Push(a,      0, 0);
    st.Push(b, 100000, 100000);

    // Sample far enough past the newest packet that the stream must project rather than interpolate.
    State out{};
    bool sawExtrap = false;
    for (int i = 0; i < 400 && !sawExtrap; i++) {
        st.Sample(200000 + (uint64_t)i * 5000, out);
        sawExtrap = st.stats().extrap > 0;
    }
    if (!sawExtrap) { printf("  extrap coherence: stream never extrapolated -- test is not exercising it\n"); return false; }

    struct Pair { const char* what; const float* p; };
    const Pair parts[] = {
        { "bodyPos", out.bodyPos }, { "lFootPos", out.lFootPos }, { "rFootPos", out.rFootPos },
        { "lHandPos", out.lHandPos }, { "rHandPos", out.rHandPos },
    };
    const Pair truth[] = {
        { "bodyPos", b.bodyPos }, { "lFootPos", b.lFootPos }, { "rFootPos", b.rFootPos },
        { "lHandPos", b.lHandPos }, { "rHandPos", b.rHandPos },
    };
    int bad = 0;
    for (int k = 0; k < 5; k++) {
        for (int i = 0; i < 3; i++) {
            const float wantOff = truth[k].p[i] - b.deckPos[i];   // offset as last RECEIVED
            const float gotOff  = parts[k].p[i] - out.deckPos[i]; // offset after projection
            if (fabsf(gotOff - wantOff) > 0.01f) {
                printf("  extrap coherence: %s[%d] offset drifted %.2f cm from the deck "
                       "(extrapolation moved the deck without it)\n",
                       parts[k].what, i, (double)(gotOff - wantOff));
                bad++;
            }
        }
    }
    if (!bad) printf("  extrap coherence: deck, body, feet and hands project as one rigid body  PASS\n");
    return bad == 0;
}

// ---- ANIM-BLOB INTERPOLATION. Continuous anim fields (floats and FVector deltas) must ride the
// same interpolation t as the positions; a blob stepped whole from the older snapshot renders the
// body rising into a pop before the pose plays it. Bools must keep STEPPING -- a lerped enum is a
// corrupted enum.
static bool animLerpCheck() {
    Stream st;
    State a{}; State b{};
    a.deckQuat[3] = a.bodyQuat[3] = 1; b.deckQuat[3] = b.bodyQuat[3] = 1;
    a.bodyPosOk = b.bodyPosOk = 1;
    // A real-shaped blob, filled to the table's full length. The first field is a float (blob
    // position 0); the first size-1 field proves stepping.
    int total = 0, boolPos = -1;
    for (int i = 0; i < AnimFieldCount(); i++) {
        const AnimField& f = AnimFieldAt(i);
        if (boolPos < 0 && f.size == 1) boolPos = total;
        total += f.size;
    }
    a.animLen = b.animLen = (uint16_t)total;
    // A steady 10 Hz stream so the playback clock locks and the playhead actually lands between
    // snapshots. The float field carries the SNAPSHOT INDEX, so a fractional read proves
    // interpolation and its integer part names the bracket; the bool flips with index parity, so
    // the stepped expectation is decidable from the same read.
    // Interleave pushes and samples the way live operation does, so the playback clock locks and
    // the playhead genuinely lands between snapshots.
    State out{};
    float got = -1, frac = 0;
    bool found = false;
    int pushed = 0;
    for (uint64_t us = 0; us < 3000000 && !found; us += 2000) {
        while (pushed < 20 && (uint64_t)pushed * 100000 <= us) {
            State s2 = a;
            const float v = (float)pushed;
            memcpy(s2.anim, &v, 4);
            s2.anim[boolPos] = (uint8_t)(pushed & 1);
            st.Push(s2, (uint64_t)pushed * 100000, (uint64_t)pushed * 100000);
            pushed++;
        }
        if (!st.Sample(us, out)) continue;
        memcpy(&got, out.anim, 4);
        frac = got - (float)(int)got;
        if (got > 0.5f && frac > 0.25f && frac < 0.75f) found = true;
    }
    bool ok = true;
    if (!found) {
        printf("  anim lerp: float field never read fractional (last %.3f) -- the blob is not "
               "riding the interpolation\n", (double)got);
        ok = false;
    } else if (out.anim[boolPos] != (uint8_t)((int)got & 1)) {
        printf("  anim lerp: BOOL field failed to step (lerped enums are corrupted enums)\n");
        ok = false;
    }
    if (ok) printf("  anim lerp: floats ride the position timeline (read %.2f), bools step  PASS\n",
                   (double)got);
    return ok;
}


// ==== REPLAY SYNC TRANSFER =========================================================================
// The whole protocol, offline: an "owner" ring of packed snapshots is requested by a "requester"
// over a loopback send that DROPS a deterministic slice of chunks; the NAK loop must recover, the
// blob must validate, and SampleAt must reproduce the original states exactly at their own
// timestamps and interpolate between them. Fails loudly at each stage.
static int  g_syncDropMod = 7;                  // every 7th chunk is dropped on first send
static int  g_syncChunksSeen = 0;
static bool g_syncLoopback = true;
static void syncLoopSend(int peerIdx, const void* data, int len, bool) {
    if (!g_syncLoopback) return;
    // Chunks are type 3 at byte 4; drop a deterministic slice on FIRST delivery only. Resends are
    // recognizable because the drop counter keeps advancing -- every index eventually gets through.
    const uint8_t* d = (const uint8_t*)data;
    if (len > 4 && d[4] == 3) {
        g_syncChunksSeen++;
        if (g_syncDropMod > 0 && (g_syncChunksSeen % g_syncDropMod) == 0) return;   // lost
    }
    // deliver to the OTHER end: both ends live in this process, peer index is just echoed back
    omp::replaysync::OnPacket(peerIdx, d, len, 0, nullptr);
}

static bool syncTransferCheck() {
    using namespace omp::replaysync;
    SetSendFn(&syncLoopSend);
    // ---- the owner's ring: 600 packed snapshots at 60 Hz, deck X = the snapshot index
    State src{}; src.deckQuat[3] = src.bodyQuat[3] = 1; src.bodyPosOk = 1;
    uint8_t pkt[1024];
    const int N = 600;
    src.poseN = 2; src.poseRot[0][3] = 1; src.poseRot[1][3] = 1;
    for (int i = 0; i < N; i++) {
        src.deckPos[0] = (float)i;
        src.bodyPos[0] = (float)i * 2;
        src.posePos[1][0] = (float)i * 3;    // a bone rides the index too: asserts the pose BLENDS
        // ONE-SHOTS THE WAY THE SENDER REALLY EMITS THEM: one event, repeated across 4 CONSECUTIVE
        // snapshots so a lost packet cannot lose a sound. A gate that files each sound once would
        // agree with a receiver that plays it four times -- which is exactly the bug that shipped.
        // A sound every 50 snapshots, id 900+k, riding snapshots [50k, 50k+4).
        src.nEvents = 0;
        if ((i % 50) < 4) {
            src.events[0] = AudioEvent{};
            src.events[0].id = (uint16_t)(900 + i / 50);
            snprintf(src.events[0].cue, sizeof(src.events[0].cue), "GateOneShot_%d", i / 50);
            src.events[0].vol = 1.f; src.events[0].pitch = 1.f;
            src.nEvents = 1;
        }
        const uint64_t us = 1000000ull + (uint64_t)i * 16667;
        const int n = Pack(src, us, pkt, sizeof(pkt));
        if (n <= 0) { printf("  sync: Pack failed at %d\n", i); return false; }
        RecordOwn(pkt, n, us);
    }
    // ---- request as "peer 3" and pump both ends until Ready (Tick paces chunks + NAKs)
    g_syncChunksSeen = 0;
    if (!RequestSync(3, 5000000ull)) { printf("  sync: RequestSync refused\n"); return false; }
    uint64_t us = 5000000ull;
    SyncState st = SyncState::None;
    for (int it = 0; it < 20000; it++) {
        Tick(us, nullptr);
        us += 16000;
        st = PeerSyncState(3, nullptr);
        if (st == SyncState::Ready || st == SyncState::Failed) break;
    }
    if (st != SyncState::Ready) {
        printf("  sync: transfer never completed (state %d, %d chunk sends)\n", (int)st, g_syncChunksSeen);
        return false;
    }
    // ---- exact reproduction at an entry's own timestamp, interpolation between entries
    const uint64_t oldest = BufferOldestUs(3), newest = BufferNewestUs(3);
    if (!(oldest == 1000000ull && newest == 1000000ull + (uint64_t)(N - 1) * 16667)) {
        printf("  sync: window wrong (%llu..%llu)\n",
               (unsigned long long)oldest, (unsigned long long)newest);
        return false;
    }
    State out{};
    if (!SampleAt(3, 1000000ull + 100 * 16667, out) || out.deckPos[0] != 100.f) {
        printf("  sync: exact sample wrong (deckX %.3f, want 100)\n", (double)out.deckPos[0]);
        return false;
    }
    if (!SampleAt(3, 1000000ull + 100 * 16667 + 8333, out) ||
        out.deckPos[0] < 100.4f || out.deckPos[0] > 100.6f ||
        out.bodyPos[0] < 200.8f || out.bodyPos[0] > 201.2f) {
        printf("  sync: midpoint sample wrong (deckX %.3f want ~100.5, bodyX %.3f want ~201)\n",
               (double)out.deckPos[0], (double)out.bodyPos[0]);
        return false;
    }
    if (out.poseN != 2 || out.posePos[1][0] < 301.2f || out.posePos[1][0] > 301.8f) {
        printf("  sync: midpoint BONE wrong (poseN %d, x %.3f want ~301.5 -- stepped bones judder)\n",
               (int)out.poseN, (double)out.posePos[1][0]);
        return false;
    }
    // clamped ends: before the window holds the oldest state
    if (!SampleAt(3, 0, out) || out.deckPos[0] != 0.f) {
        printf("  sync: pre-window clamp wrong (deckX %.3f, want 0)\n", (double)out.deckPos[0]);
        return false;
    }
    // ---- ONE-SHOTS ARE PLAYED EXACTLY ONCE WHILE SCRUBBING FORWARD.
    // The recorded history holds four copies of every sound (see the ring above). Walking the whole
    // window one scrub frame at a time must yield each id exactly once -- not four times, which is
    // what "the synced replay audio doubles" sounded like.
    {
        AudioEvent ev[32];
        int seen[16] = {};
        int total = 0;
        uint64_t cur = oldest;
        const uint64_t step = 33333;                    // ~30 Hz of scrubbing
        while (cur < newest) {
            const uint64_t to = cur + step;
            const int got = AudioEventsBetween(3, cur, to, ev, 32);
            for (int i = 0; i < got; i++) {
                const int k = (int)ev[i].id - 900;
                if (k >= 0 && k < 16) seen[k]++;
                total++;
            }
            cur = to;
        }
        int wrong = 0, delivered = 0;
        for (int k = 0; k < (N + 49) / 50 && k < 16; k++) {
            if (seen[k] == 1) delivered++;
            else { wrong++;
                   printf("  sync audio: id %d fired %d time(s), want exactly 1\n", 900 + k, seen[k]); }
        }
        if (wrong || delivered < 1) {
            printf("  sync audio: %d of %d one-shots wrong (%d events total)\n",
                   wrong, delivered + wrong, total);
            return false;
        }
        // ---- REWINDING AND WATCHING IT AGAIN MUST PLAY IT AGAIN. The dedup is a repeat filter, not
        // a play-once-per-session rule; a window far from where a sound already fired re-arms it.
        const uint64_t back = oldest;
        const int again = AudioEventsBetween(3, back, back + step * 6, ev, 32);
        if (again < 1) {
            printf("  sync audio: rewind replayed nothing -- the dedup outlived its window\n");
            return false;
        }
        printf("  sync audio: %d one-shot(s) x4 recorded copies -> exactly once, rewind re-arms  PASS\n",
               delivered);
    }
    DropAll();
    SetSendFn(nullptr);
    printf("  sync transfer: %d chunk sends incl. drops+resends, window+exact+lerp+clamp  PASS\n",
           g_syncChunksSeen);
    return true;
}

// ---- the DROPPED-OBJECT gate (OMPL). Its data deliberately VIOLATES the codec's assumptions rather
// than illustrating them -- the round-352 lesson, whose gate invented feet near the body and so shared
// the very assumption it existed to check. So: a FULL 256-object set (many parts), names at the length
// cap, many distinct names (a name table per part), coordinates kilometres out and negative,
// non-identity quats, and objects sitting exactly on top of each other. Then the things that go wrong
// on a real wire: a missing part (which must NOT complete an assembly, because a partial set applies
// as "everything else was deleted"), a generation change, and truncation.
static std::vector<std::vector<uint8_t>> g_dropPkts;
static void dropLoopSend(int, const void* data, int len, bool) {
    g_dropPkts.emplace_back((const uint8_t*)data, (const uint8_t*)data + len);
}
static void dropMakeRec(omp::dropsync::Rec& r, int i) {
    // 63 characters: the cap, so a name one byte longer would be refused and this one must not be.
    snprintf(r.id, sizeof(r.id), "BP_ObjectDropper_LongAssetNameForTheCap_%019d_C", i % 37);
    r.localId = (uint16_t)(i + 1);
    // Coincident every 8th, and far out with mixed signs: nothing here may be inferred from position.
    const float k = (float)((i / 8) * 137);
    r.loc[0] = (i % 2 ? -1.f : 1.f) * (120000.f + k);
    r.loc[1] = -843210.5f + k;
    r.loc[2] = (float)(i % 5) * 0.25f;
    const float a = (float)i * 0.37f;
    r.quat[0] = sinf(a) * 0.5f; r.quat[1] = cosf(a) * 0.5f;
    r.quat[2] = sinf(a * 2.f) * 0.5f;
    float n = r.quat[0]*r.quat[0] + r.quat[1]*r.quat[1] + r.quat[2]*r.quat[2];
    r.quat[3] = sqrtf(n < 1.f ? 1.f - n : 0.f);
}
static bool dropSyncCheck() {
    using namespace omp::dropsync;
    SetSendFn(&dropLoopSend);
    ResetAll();

    Rec set[kMaxSetRecords];
    for (int i = 0; i < kMaxSetRecords; i++) dropMakeRec(set[i], i);

    // ---- a full set: every part must parse alone, and only the LAST may complete the assembly.
    g_dropPkts.clear();
    const int parts = SendSet(0, 7, 0xABCDEF0123456789ull, set, kMaxSetRecords, 0);
    if (parts < 2) { printf("  drop: a 256-object set should need several parts, got %d\n", parts); return false; }
    Update up; int completedAt = -1;
    for (size_t i = 0; i < g_dropPkts.size(); i++) {
        if (!OnPacket(0, g_dropPkts[i].data(), (int)g_dropPkts[i].size(), up)) {
            printf("  drop: part %d of a set we built ourselves did not parse\n", (int)i); return false;
        }
        if (!up.haveAuth || up.authKey != 0xABCDEF0123456789ull) {
            printf("  drop: authority key lost on part %d\n", (int)i); return false;
        }
        if (up.setReady) completedAt = (int)i;
    }
    if (completedAt != (int)g_dropPkts.size() - 1) {
        printf("  drop: set completed at part %d of %d -- an incomplete set must never apply\n",
               completedAt, (int)g_dropPkts.size()); return false;
    }
    int n = 0; const Rec* got = SetRecords(0, &n);
    if (!got || n != kMaxSetRecords) { printf("  drop: assembled %d of %d records\n", n, kMaxSetRecords); return false; }
    for (int i = 0; i < n; i++) {
        if (strcmp(got[i].id, set[i].id) != 0 || got[i].localId != set[i].localId) {
            printf("  drop: record %d identity wrong ('%s' id %u)\n", i, got[i].id, got[i].localId); return false;
        }
        for (int k = 0; k < 3; k++) if (got[i].loc[k] != set[i].loc[k]) {
            // f32 on the wire, so this is EXACT equality on purpose: a placed object has to land
            // where its owner put it, and "close enough" is how a rail ends up half inside a ledge.
            printf("  drop: record %d position %d changed (%.4f -> %.4f)\n", i, k,
                   (double)set[i].loc[k], (double)got[i].loc[k]); return false;
        }
        for (int k = 0; k < 4; k++) if (fabsf(got[i].quat[k] - set[i].quat[k]) > 1e-6f) {
            printf("  drop: record %d rotation %d changed\n", i, k); return false;
        }
    }

    // ---- the EMPTY set. A peer who calls back their last object must be able to say so, or it
    // stands in everyone else's world forever.
    g_dropPkts.clear();
    if (SendSet(1, 3, 1, nullptr, 0, 0) != 1) { printf("  drop: an empty set must still be one packet\n"); return false; }
    if (!OnPacket(1, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || !up.setReady) {
        printf("  drop: the empty set did not complete\n"); return false;
    }
    SetRecords(1, &n);
    if (n != 0) { printf("  drop: the empty set assembled %d records\n", n); return false; }

    // ---- A MISSING PART. Reliable transport should not lose one, but a set applied half-received
    // deletes everything the missing part carried, so the assembly must simply refuse to finish.
    g_dropPkts.clear();
    SendSet(2, 1, 5, set, kMaxSetRecords, 0);
    const size_t nParts = g_dropPkts.size();
    bool ready = false;
    for (size_t i = 0; i < nParts; i++) {
        if (i == 1) continue;                                  // dropped
        OnPacket(2, g_dropPkts[i].data(), (int)g_dropPkts[i].size(), up);
        if (up.setReady) ready = true;
    }
    if (ready) { printf("  drop: an incomplete set COMPLETED -- it would have deleted the missing part\n"); return false; }
    for (size_t i = 0; i < nParts; i++) {                      // the resend heals it
        OnPacket(2, g_dropPkts[i].data(), (int)g_dropPkts[i].size(), up);
        ready = ready || up.setReady;
    }
    if (!ready) { printf("  drop: a complete resend after a loss never completed\n"); return false; }

    // ---- generation change: the receiver must be TOLD, before anything in the packet is applied.
    g_dropPkts.clear();
    SendSet(2, 2, 5, set, 4, 0);
    if (!OnPacket(2, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || !up.genReset) {
        printf("  drop: a new generation did not report genReset\n"); return false;
    }

    // ---- the deltas.
    g_dropPkts.clear();
    if (SendPlace(3, 9, set[5]) != 1) { printf("  drop: SendPlace failed\n"); return false; }
    if (!OnPacket(3, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || up.nPlace != 1 ||
        strcmp(up.place[0].id, set[5].id) != 0 || up.place[0].localId != set[5].localId) {
        printf("  drop: place round-trip wrong\n"); return false;
    }
    g_dropPkts.clear();
    if (SendMove(3, 9, set, 40) != 2) { printf("  drop: 40 moves should batch into 2 packets\n"); return false; }
    int moved = 0;
    for (auto& p : g_dropPkts) { if (OnPacket(3, p.data(), (int)p.size(), up)) moved += up.nMove; }
    if (moved != 40) { printf("  drop: %d of 40 moves arrived\n", moved); return false; }
    g_dropPkts.clear();
    uint16_t ids[3] = { 1, 2, 65535 };
    if (SendRemove(3, 9, ids, 3) != 1) { printf("  drop: SendRemove failed\n"); return false; }
    if (!OnPacket(3, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || up.nRemove != 3 ||
        up.remove[2] != 65535) { printf("  drop: remove round-trip wrong\n"); return false; }

    // ---- THE LEVEL'S OWN PROPS. The layout is the host's arrangement: posed records, assembled
    // from parts with the same all-or-nothing rule as kSet -- a half-received layout would move a
    // joiner's furniture to the wrong place, not merely miss some. An unsendable name is skipped
    // record-by-record; the empty layout is a real message and must round-trip.
    {
        static WorldRec wr[kMaxWorldRecords];
        const int wn = 37;                                   // > 3 parts at 10 records each
        for (int i = 0; i < wn; i++) {
            snprintf(wr[i].name, sizeof(wr[i].name), "STM_NYC_Bench_%02d", i);
            for (int k = 0; k < 3; k++) wr[i].loc[k] = (float)(i * 100 + k);
            wr[i].quat[0] = wr[i].quat[1] = wr[i].quat[2] = 0; wr[i].quat[3] = 1;
        }
        strncpy_s(wr[2].name, sizeof(wr[2].name), "Bench With Spaces_2", _TRUNCATE);   // legal: printable
        g_dropPkts.clear();
        ForgetPeer(7);
        const int wparts = SendWorldSet(7, 3, "NYC01_LP_Persistent", wr, wn, 0);
        if (wparts != 4) { printf("  drop: 37 world records should take 4 parts, took %d\n", wparts); return false; }
        bool wready = false;
        for (auto& p : g_dropPkts)
            if (OnPacket(7, p.data(), (int)p.size(), up) && up.worldSetReady) wready = true;
        int gotN = 0;
        const char* gotMap = nullptr;
        const WorldRec* got = WorldSetRecords(7, &gotN, &gotMap);
        if (!wready || !got || gotN != wn) {
            printf("  drop: world layout did not assemble (%d of %d)\n", gotN, wn); return false;
        }
        if (!gotMap || strcmp(gotMap, "NYC01_LP_Persistent") != 0) {
            printf("  drop: the layout's map did not travel\n"); return false;
        }
        if (strcmp(got[2].name, wr[2].name) != 0 || got[11].loc[1] != wr[11].loc[1]) {
            printf("  drop: world layout content wrong\n"); return false;
        }
        // A DROPPED PART must not complete -- and the storage must keep the LAST complete layout.
        g_dropPkts.clear();
        SendWorldSet(7, 3, "NYC01_LP_Persistent", wr, wn, 0);
        g_dropPkts.erase(g_dropPkts.begin() + 1);
        wready = false;
        for (auto& p : g_dropPkts)
            if (OnPacket(7, p.data(), (int)p.size(), up) && up.worldSetReady) wready = true;
        if (wready) { printf("  drop: a world layout with a missing part completed\n"); return false; }
        if (!WorldSetRecords(7, &gotN) || gotN != wn) {
            printf("  drop: the previous complete layout was lost to a failed assembly\n"); return false;
        }
        // THE EMPTY LAYOUT is a real answer ("the host moved nothing") and must arrive as one.
        g_dropPkts.clear();
        if (SendWorldSet(7, 3, "NYC01_LP_Persistent", nullptr, 0, 0) != 1) { printf("  drop: empty world layout did not send\n"); return false; }
        wready = false;
        for (auto& p : g_dropPkts)
            if (OnPacket(7, p.data(), (int)p.size(), up) && up.worldSetReady) wready = true;
        if (!wready || !WorldSetRecords(7, &gotN) || gotN != 0) {
            printf("  drop: empty world layout did not round-trip\n"); return false;
        }
        const char* q[1] = { "STM_NYC_TrashCan_9" };
        const float wl[3] = { -1234.5f, 6789.25f, 12.5f };
        const float wq[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
        g_dropPkts.clear();
        if (SendWorldMove(7, 3, q[0], wl, wq, true) != 1) { printf("  drop: world move did not send\n"); return false; }
        if (!OnPacket(7, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || !up.haveWorldMove ||
            !up.worldMoveClaim || strcmp(up.worldMoveName, q[0]) != 0) {
            printf("  drop: world move round-trip wrong\n"); return false;
        }
        for (int k = 0; k < 3; k++) if (up.worldMoveLoc[k] != wl[k]) {
            printf("  drop: world move position %d changed\n", k); return false;
        }
        // A release must be distinguishable from a hold: it is the packet that hands the prop back.
        g_dropPkts.clear();
        SendWorldMove(7, 3, q[0], wl, wq, false);
        if (!OnPacket(7, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || up.worldMoveClaim) {
            printf("  drop: a released world prop still reads as claimed\n"); return false;
        }
        // ...and a hostile pose must not reach a spawn.
        g_dropPkts.clear();
        const float badQ[4] = { 1.9f, 0.f, 0.f, 0.f };
        SendWorldMove(7, 3, q[0], wl, badQ, false);
        ForgetPeer(7);
        if (!g_dropPkts.empty() && OnPacket(7, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up)) {
            printf("  drop: a non-unit world rotation was accepted\n"); return false;
        }
    }

    // ---- A SET BIGGER THAN ONE TICK'S BUDGET. 1024 objects is 103 parts and every backend's budget is
    // 32 or 64, so "send it all or send nothing" would mean a big park never syncs at all. It goes out
    // across ticks instead. What must hold: the parts still arrive in order, the receiver still applies
    // ONLY when the last one lands, and a set that changes mid-flight starts again rather than splicing
    // its tail onto the new one.
    {
        ResetAll();
        const int budget = 32;
        g_dropPkts.clear();
        int calls = 0, sentTotal = 0;
        do {
            const int sent = SendSet(3, 9, 77ull, set, kMaxSetRecords, budget);
            if (sent <= 0) { printf("  drop: a chunked set stalled after %d parts\n", sentTotal); return false; }
            if (sent > budget) { printf("  drop: a chunked set ignored the budget (%d > %d)\n", sent, budget); return false; }
            sentTotal += sent;
            if (++calls > 40) { printf("  drop: a chunked set never finished\n"); return false; }
        } while (SetSendInProgress(3));
        if (calls < 2) { printf("  drop: a 1024-object set fitted one tick -- this check proves nothing\n"); return false; }

        // ONE completion, on the LAST packet: a set half-arrived must never look ready.
        Update u4; int ready = 0, readyAt = -1;
        for (size_t i = 0; i < g_dropPkts.size(); i++) {
            if (!OnPacket(3, g_dropPkts[i].data(), (int)g_dropPkts[i].size(), u4)) {
                printf("  drop: part %d of a chunked set did not parse\n", (int)i); return false;
            }
            if (u4.setReady) { ready++; readyAt = (int)i; }
        }
        if (ready != 1 || readyAt != (int)g_dropPkts.size() - 1) {
            printf("  drop: a chunked set completed %d time(s), at part %d of %d\n", ready, readyAt, (int)g_dropPkts.size()); return false;
        }
        int cn = 0; const Rec* cs = SetRecords(3, &cn);
        if (!cs || cn != kMaxSetRecords || SetHash(cs, cn) != SetHash(set, kMaxSetRecords)) {
            printf("  drop: a chunked set did not arrive intact (%d records)\n", cn); return false;
        }

        // CHANGED MID-FLIGHT: the tail of the old set must not be sent as if it belonged to the new one.
        ResetAll();
        g_dropPkts.clear();
        SendSet(3, 9, 77ull, set, kMaxSetRecords, budget);              // ...only the first chunk
        if (!SetSendInProgress(3)) { printf("  drop: setup for the mid-flight change did not leave one in flight\n"); return false; }
        Rec other[64];
        for (int i = 0; i < 64; i++) { other[i] = set[i]; other[i].localId = (uint16_t)(9000 + i); }
        g_dropPkts.clear();
        SendSet(3, 9, 77ull, other, 64, budget);                        // a DIFFERENT set, same peer
        if (SetSendInProgress(3)) { printf("  drop: the new set did not replace the one in flight\n"); return false; }
        Update u5; int ready2 = 0;
        for (auto& pk : g_dropPkts) if (OnPacket(3, pk.data(), (int)pk.size(), u5) && u5.setReady) ready2++;
        int n2 = 0; const Rec* s2 = SetRecords(3, &n2);
        if (ready2 != 1 || !s2 || n2 != 64 || SetHash(s2, n2) != SetHash(other, 64)) {
            printf("  drop: the set after a mid-flight change is wrong (%d records)\n", n2); return false;
        }
        ResetAll();
    }

    // ---- THE HEARTBEAT. The 6 s beat carries a HASH, not the set, so what has to hold is: a peer
    // holding the same set says nothing, a peer holding a different one (or none, or one from another
    // generation) asks, and the ask is what the sender turns into a set. That last part is the healing
    // the blind re-send used to give for free, and losing it quietly is how this change could go wrong
    // -- so it is checked from the far side, on a peer whose set was forgotten.
    {
        ResetAll();
        g_dropPkts.clear();
        SendSet(2, 5, 1234ull, set, 40, 0);
        Update u2;
        for (auto& pk : g_dropPkts) OnPacket(2, pk.data(), (int)pk.size(), u2);
        int haveN = 0;
        if (!SetRecords(2, &haveN) || haveN != 40) { printf("  drop: ping setup set did not assemble\n"); return false; }

        // the hash is of what TRAVELLED: both ends compute the same number from the same records
        const uint32_t h = SetHash(set, 40);
        int gotN = 0; const Rec* got = SetRecords(2, &gotN);
        if (SetHash(got, gotN) != h) { printf("  drop: the received set hashes differently from the sent one\n"); return false; }
        if (SetHash(set, 40) == SetHash(set, 39)) { printf("  drop: the hash ignores the record count\n"); return false; }

        // MATCHING: nothing goes back.
        g_dropPkts.clear();
        if (SendSetPing(2, 5, h, 40) != 1) { printf("  drop: a ping did not send\n"); return false; }
        std::vector<std::vector<uint8_t>> beat = g_dropPkts;
        if (beat.size() != 1 || beat[0].size() > 16) { printf("  drop: a ping is not small\n"); return false; }
        g_dropPkts.clear();
        if (!OnPacket(2, beat[0].data(), (int)beat[0].size(), u2)) { printf("  drop: a ping did not parse\n"); return false; }
        if (!g_dropPkts.empty()) { printf("  drop: a peer holding the SAME set still asked for it\n"); return false; }

        // A DELTA MUST NOT DESYNC THE CACHE. This is the one the field found, and the gate above
        // could never have caught it: it only ever pinged a set that nothing had touched. The
        // heartbeat compares the sender's LIVE hash against the set the receiver last assembled, and
        // a move used to change the objects without touching that copy -- so the first nudge of any
        // prop made the two disagree forever. An ask on every ping, answered with a whole set, and
        // every set is a destroy-and-respawn sweep on the receiver: objects flashing, at the publish
        // rate, on props nobody was touching.
        {
            Rec moved[40];
            memcpy(moved, set, sizeof(moved));
            moved[7].loc[0] += 12.5f; moved[7].loc[2] -= 3.25f;
            Rec mv = moved[7]; mv.id[0] = 0;                     // a move carries no class name
            g_dropPkts.clear();
            SendMove(2, 5, &mv, 1);
            std::vector<std::vector<uint8_t>> mvp = g_dropPkts;
            g_dropPkts.clear();
            Update um;
            for (auto& pk : mvp) OnPacket(2, pk.data(), (int)pk.size(), um);
            if (um.nMove != 1) { printf("  drop: the move did not arrive\n"); return false; }
            int mn = 0; const Rec* ms = SetRecords(2, &mn);
            if (!ms || mn != 40 || SetHash(ms, mn) != SetHash(moved, 40)) {
                printf("  drop: after a move the held set no longer hashes like the sender's\n");
                return false;
            }
            g_dropPkts.clear();
            SendSetPing(2, 5, SetHash(moved, 40), 40);
            std::vector<std::vector<uint8_t>> pb = g_dropPkts;
            g_dropPkts.clear();
            OnPacket(2, pb[0].data(), (int)pb[0].size(), um);
            if (!g_dropPkts.empty()) {
                printf("  drop: after a move a peer asked for a set it already holds -- the loop\n");
                return false;
            }
        }

        // ...and a REMOVAL, the same way round: what is gone must leave the cache with it.
        {
            int bn0 = 0; const Rec* bs0 = SetRecords(2, &bn0);
            if (!bs0 || bn0 != 40) { printf("  drop: removal setup lost the set\n"); return false; }
            const uint16_t goneId = bs0[3].localId;
            g_dropPkts.clear();
            SendRemove(2, 5, &goneId, 1);
            std::vector<std::vector<uint8_t>> rmp = g_dropPkts;
            g_dropPkts.clear();
            Update ur;
            for (auto& pk : rmp) OnPacket(2, pk.data(), (int)pk.size(), ur);
            if (ur.nRemove != 1) { printf("  drop: the removal did not arrive\n"); return false; }
            int rn = 0; const Rec* rs = SetRecords(2, &rn);
            if (!rs || rn != 39) { printf("  drop: a removal did not shrink the held set\n"); return false; }
            for (int i = 0; i < rn; i++) if (rs[i].localId == goneId) {
                printf("  drop: the removed object is still in the held set\n"); return false;
            }
            g_dropPkts.clear();
            SendSetPing(2, 5, SetHash(rs, rn), 39);
            std::vector<std::vector<uint8_t>> rb = g_dropPkts;
            g_dropPkts.clear();
            OnPacket(2, rb[0].data(), (int)rb[0].size(), ur);
            if (!g_dropPkts.empty()) {
                printf("  drop: after a removal a peer asked for a set it already holds\n");
                return false;
            }
        }

        // A RECORD THE WIRE REFUSES IS NOT IN THE ANSWER. buildSetPart drops a record whose name it
        // cannot carry, so the set that assembles is smaller than the one published -- and a
        // heartbeat that counts the published one compares against a number the other end can never
        // report. That is an ask on every ping for as long as the object exists.
        {
            ResetAll();
            Rec bad[8];
            memcpy(bad, set, sizeof(bad));
            bad[5].id[0] = 0;                                    // a name the wire will not take
            if (SendableCount(bad, 8) != 7) { printf("  drop: SendableCount counted the unsendable\n"); return false; }
            g_dropPkts.clear();
            SendSet(2, 5, 1234ull, bad, 8, 0);
            std::vector<std::vector<uint8_t>> bp = g_dropPkts;
            g_dropPkts.clear();
            Update ub;
            for (auto& pk : bp) OnPacket(2, pk.data(), (int)pk.size(), ub);
            int bn = 0; const Rec* bs = SetRecords(2, &bn);
            if (!bs || bn != 7) { printf("  drop: the unsendable record was not dropped in transit\n"); return false; }
            if (SetHash(bad, 8) != SetHash(bs, bn)) {
                printf("  drop: the published set and the arrived set hash differently\n"); return false;
            }
            g_dropPkts.clear();
            SendSetPing(2, 5, SetHash(bad, 8), (uint16_t)SendableCount(bad, 8));
            std::vector<std::vector<uint8_t>> bb = g_dropPkts;
            g_dropPkts.clear();
            OnPacket(2, bb[0].data(), (int)bb[0].size(), ub);
            if (!g_dropPkts.empty()) {
                printf("  drop: an unsendable record left the heartbeat permanently unsatisfiable\n");
                return false;
            }
            // put the rig back the way the checks below expect it
            ResetAll();
            g_dropPkts.clear();
            SendSet(2, 5, 1234ull, set, 40, 0);
            Update ur2;
            for (auto& pk : g_dropPkts) OnPacket(2, pk.data(), (int)pk.size(), ur2);
            g_dropPkts.clear();
        }

        // A DIFFERENT SET OF THE SAME SIZE: the hash is the only thing that can tell, and it must.
        g_dropPkts.clear();
        SendSetPing(2, 5, h ^ 0x5A5A5A5Au, 40);
        std::vector<std::vector<uint8_t>> odd = g_dropPkts;
        g_dropPkts.clear();
        OnPacket(2, odd[0].data(), (int)odd[0].size(), u2);
        if (g_dropPkts.size() != 1) { printf("  drop: a peer holding a DIFFERENT set did not ask\n"); return false; }

        // ...and the ask reaches the other end as exactly that, and nothing more.
        Update u3;
        if (!OnPacket(2, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), u3) || !u3.setWanted) {
            printf("  drop: the ask did not arrive as setWanted\n"); return false;
        }
        if (u3.setReady || u3.nPlace || u3.nRemove) { printf("  drop: an ask carried more than an ask\n"); return false; }

        // THE HEALING CASE: a peer that never completed a set asks, even when the answer is EMPTY --
        // an empty set is a real answer ("I have nothing") and a joiner has to receive it.
        ForgetPeer(2);
        g_dropPkts.clear();
        SendSetPing(2, 5, SetHash(nullptr, 0), 0);
        std::vector<std::vector<uint8_t>> empt = g_dropPkts;
        g_dropPkts.clear();
        OnPacket(2, empt[0].data(), (int)empt[0].size(), u2);
        if (g_dropPkts.size() != 1) { printf("  drop: a peer with NO set did not ask for one\n"); return false; }

        // AN ASK MUST NOT TELL THE OTHER SIDE THEY RESET. The header's generation field means "the
        // sender's generation" to every receiver, and an ask used to put the PINGER's generation
        // there instead -- so asking a peer for their set told them WE thought THEY had reset, and a
        // reset throws away every object we hold for them. Field (1.2.7): a joiner whose world had
        // changed (generation 1) against a host who had not (generation 0) destroyed and respawned
        // the host's 318 objects on every six-second heartbeat, for as long as they stayed. Restarting
        // the client fixed it because a fresh process is back at generation 0 and the two agreed.
        {
            ResetAll();
            g_dropPkts.clear();
            SendSet(2, 0, 1234ull, set, 40, 0);            // peer 2 lives at generation 0
            Update u;
            for (auto& pk : g_dropPkts) OnPacket(2, pk.data(), (int)pk.size(), u);
            g_dropPkts.clear();

            // THEIR ping carries THEIR generation (0 -- it is their packet). The hash does not match
            // what we hold, so we ask them for it. WE are at generation 7, having changed level.
            SetOwnGen(7);
            SendSetPing(2, 0, SetHash(set, 40) ^ 0x1234u, 40);
            std::vector<std::vector<uint8_t>> ping = g_dropPkts;
            g_dropPkts.clear();
            OnPacket(2, ping[0].data(), (int)ping[0].size(), u);
            if (g_dropPkts.size() != 1) { printf("  drop: a mismatched ping did not produce an ask\n"); return false; }
            std::vector<uint8_t> ask = g_dropPkts[0];
            g_dropPkts.clear();
            if (ask.size() < 6 || ask[5] != 7) {
                printf("  drop: an ask carries generation %d, not our own (7)\n", ask.size() >= 6 ? ask[5] : -1);
                return false;
            }

            // ...and receiving an ask NEVER resets, whatever generation it claims -- so a peer still
            // on an older build cannot throw our copy of their park away either.
            Update ur;
            uint8_t oldAsk[8] = { 0 };
            memcpy(oldAsk, ask.data(), ask.size() < 8 ? ask.size() : 8);
            oldAsk[5] = 99;                                 // an older build's ask: somebody else's gen
            if (!OnPacket(2, oldAsk, (int)ask.size(), ur)) { printf("  drop: the ask did not parse\n"); return false; }
            if (ur.genReset) { printf("  drop: an ask was allowed to reset the peer's generation\n"); return false; }
            if (!ur.setWanted) { printf("  drop: the ask stopped being an ask\n"); return false; }
            int keptN = 0; const Rec* kept = SetRecords(2, &keptN);
            if (!kept || keptN != 40) { printf("  drop: an ask threw away the set we hold\n"); return false; }
            SetOwnGen(0);
        }

        // A GENERATION CHANGE is a different set by definition: their ids stopped meaning what they meant.
        ResetAll();
        g_dropPkts.clear();
        SendSet(2, 5, 1234ull, set, 40, 0);
        for (auto& pk : g_dropPkts) OnPacket(2, pk.data(), (int)pk.size(), u2);
        g_dropPkts.clear();
        SendSetPing(2, 6, h, 40);                                    // same hash, NEW generation
        std::vector<std::vector<uint8_t>> gen2 = g_dropPkts;
        g_dropPkts.clear();
        OnPacket(2, gen2[0].data(), (int)gen2[0].size(), u2);
        if (g_dropPkts.size() != 1) { printf("  drop: a new generation did not ask for the set\n"); return false; }
        ResetAll();
    }

    // ---- TRUNCATION. No strict prefix of a valid packet may ever parse, and no packet with trailing
    // bytes may either -- the bounds cursor's whole promise against hostile input.
    g_dropPkts.clear();
    SendSet(4, 1, 5, set, 12, 0);
    SendPlace(4, 1, set[0]);
    SendMove(4, 1, set, 6);
    SendRemove(4, 1, ids, 3);
    { static WorldRec w2[2];
      strncpy_s(w2[0].name, sizeof(w2[0].name), "STM_NYC_TrashCan_9", _TRUNCATE);
      strncpy_s(w2[1].name, sizeof(w2[1].name), "PBP_OBJ_AveBench_C", _TRUNCATE);
      for (int i = 0; i < 2; i++) { for (int k = 0; k < 3; k++) w2[i].loc[k] = 1.f;
          w2[i].quat[0]=w2[i].quat[1]=w2[i].quat[2]=0; w2[i].quat[3]=1; }
      SendWorldSet(4, 1, "NYC01_LP_Persistent", w2, 2, 0);
      const float wl2[3] = {1.f,2.f,3.f}, wq2[4] = {0.f,0.f,0.f,1.f};
      SendWorldMove(4, 1, w2[0].name, wl2, wq2, true); }
    int prefixesTried = 0;
    for (auto& p : g_dropPkts) {
        for (int cut = 1; cut < (int)p.size(); cut++) {
            ForgetPeer(9);
            prefixesTried++;
            if (OnPacket(9, p.data(), cut, up)) {
                printf("  drop: a %d-byte PREFIX of a %d-byte packet parsed\n", cut, (int)p.size());
                return false;
            }
        }
        std::vector<uint8_t> fat = p; fat.push_back(0x5a);
        ForgetPeer(9);
        if (OnPacket(9, fat.data(), (int)fat.size(), up)) {
            printf("  drop: a packet with a trailing byte parsed\n"); return false;
        }
    }

    // ---- HOSTILE VALUES. Each one is what an object would be spawned FROM, so each must be refused
    // at the codec rather than at the spawn.
    {
        Rec bad = set[0];
        const uint32_t nanBits = 0x7fc00000u;                  // quiet NaN, built from bits: the
        float nanF; memcpy(&nanF, &nanBits, 4);                // compiler rejects a literal 0.0f/0.0f
        bad.loc[1] = nanF;
        g_dropPkts.clear(); SendPlace(5, 1, bad);
        ForgetPeer(5);
        if (!g_dropPkts.empty() && OnPacket(5, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up)) {
            printf("  drop: a NaN position was accepted\n"); return false;
        }
        bad = set[0]; bad.loc[0] = 5.0e9f;                     // far outside any level
        g_dropPkts.clear(); SendPlace(5, 1, bad);
        ForgetPeer(5);
        if (!g_dropPkts.empty() && OnPacket(5, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up)) {
            printf("  drop: a position 50000 km out was accepted\n"); return false;
        }
        bad = set[0]; bad.quat[0] = 1.9f; bad.quat[1] = bad.quat[2] = bad.quat[3] = 0.f;
        g_dropPkts.clear(); SendPlace(5, 1, bad);
        ForgetPeer(5);
        if (!g_dropPkts.empty() && OnPacket(5, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up)) {
            printf("  drop: a non-unit quaternion was accepted\n"); return false;
        }
        // A control character in the name. Printable ASCII is allowed on purpose (a real asset can be
        // called "Bench 01"), so this is the line that must still hold.
        bad = set[0]; snprintf(bad.id, sizeof(bad.id), "BP_Evil%c_C", 0x01);
        g_dropPkts.clear();
        if (SendPlace(5, 1, bad) != 0) { printf("  drop: a name with a control byte was SENT\n"); return false; }
        // ...and a legitimately odd one must NOT be refused, or one such object silently takes the
        // whole set with it.
        Rec spaced = set[0]; snprintf(spaced.id, sizeof(spaced.id), "BP_Bench 01-Flat_C");
        g_dropPkts.clear();
        ForgetPeer(5);
        if (SendPlace(5, 1, spaced) != 1 ||
            !OnPacket(5, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || up.nPlace != 1 ||
            strcmp(up.place[0].id, spaced.id) != 0) {
            printf("  drop: a name with a space and a dash was refused\n"); return false;
        }
    }

    // ---- ONE UNSENDABLE RECORD MUST NOT TAKE THE SET WITH IT. The receiver rejects a whole packet
    // over one bad name, and the authority key rides in that packet, so the sender drops just the
    // record. This is the asymmetry that made a single odd object look like "sharing does not work".
    {
        Rec mixed[8];
        for (int i = 0; i < 8; i++) dropMakeRec(mixed[i], i);
        snprintf(mixed[3].id, sizeof(mixed[3].id), "BP_Bad%c_C", 0x07);
        g_dropPkts.clear();
        ForgetPeer(6);
        if (SendSet(6, 4, 99, mixed, 8, 0) != 1) { printf("  drop: the mixed set did not send\n"); return false; }
        if (!OnPacket(6, g_dropPkts[0].data(), (int)g_dropPkts[0].size(), up) || !up.setReady) {
            printf("  drop: a set carrying one unsendable record was REJECTED WHOLE\n"); return false;
        }
        SetRecords(6, &n);
        if (n != 7) { printf("  drop: mixed set assembled %d records, want 7\n", n); return false; }
        if (!up.haveAuth || up.authKey != 99) { printf("  drop: the authority key was lost with it\n"); return false; }
    }

    ResetAll();
    SetSendFn(nullptr);
    printf("  drop sync: %d-object set in %d parts, empty set, lost part, deltas, %d prefixes, "
           "hostile values  PASS\n", kMaxSetRecords, parts, prefixesTried);
    return true;
}

// ---- POSE SLICING -----------------------------------------------------------------------------
// A whole 95-bone pose is 951 B against the 1024 B wire mailbox and NEVER fit: the codec's
// all-or-nothing write dropped it silently every frame, so a scrubbing player wearing a garment that
// carries its own rig transmitted no skeleton at all and observers watched them freeze -- position
// and rotation tracking, every joint dead. Nothing reports that but the frozen skater itself, which
// is exactly why it needs a gate. Pack the same skeleton frame after frame at the REAL wire cap,
// accumulate the slices the way game::pose::Note does, and require every bone to arrive, at the
// right index, within a few frames -- for a 70-bone rig (fits whole) and a 95-bone one (must slice).
static bool poseSliceCheck() {
    printf("\n-- pose slicing (a skeleton too big for one packet) --\n");
    bool ok = true;
    // The last two cases squeeze the mailbox deliberately. An empty test State has almost no
    // preamble, so 95 bones happen to fit a 1024 B packet whole -- in the real game the drivers,
    // transforms and audio written ahead of the pose push it over, which is the case that was
    // silently dropping. Shrinking the cap reproduces that pressure, and is the only way this gate
    // exercises reassembly at all rather than the single-packet path.
    const int totals[4] = { 70, 95, 95, 95 };
    const int caps[4]   = { 1024, 1024, 512, 320 };
    for (int ti = 0; ti < 4; ti++) {
        const int total = totals[ti];
        const int cap   = caps[ti];
        omp::repl::State s{};
        s.poseN = (uint8_t)total;
        for (int b = 0; b < total; b++) {                 // a distinct, recoverable value per bone
            s.poseRot[b][0] = 0.f; s.poseRot[b][1] = 0.f; s.poseRot[b][2] = 0.f; s.poseRot[b][3] = 1.f;
            s.posePos[b][0] = (float)b;
            s.posePos[b][1] = (float)(-b);
            s.posePos[b][2] = 0.5f * (float)b;
        }
        bool  covered[omp::repl::kPoseMaxBones] = {};
        float gotX[omp::repl::kPoseMaxBones]    = {};
        int cursor = 0, frames = 0, packets = 0;
        bool broke = false;
        for (; frames < 16; frames++) {
            s.poseFirst = (uint8_t)cursor;
            uint8_t pkt[1024];                            // the REAL wire cap, not a generous one
            int wrote = 0;
            const int n = omp::repl::Pack(s, 1000ull * (uint64_t)frames, pkt, cap, &wrote);
            if (n <= 0 || n > cap) {
                printf("  pack returned %d bytes for a %d B mailbox\n", n, cap);
                ok = false; broke = true; break;
            }
            if (wrote > 0) { packets++; cursor = (cursor + wrote >= total) ? 0 : cursor + wrote; }
            omp::repl::State r{};
            if (!omp::repl::Unpack(pkt, n, r, nullptr)) { printf("  unpack FAILED\n"); ok = false; broke = true; break; }
            if (r.poseN != (uint8_t)total) {
                printf("  total mangled on the wire: %d\n", (int)r.poseN); ok = false; broke = true; break;
            }
            for (int b = r.poseFirst; b < r.poseFirst + r.poseCount; b++) {
                covered[b] = true; gotX[b] = r.posePos[b][0];
            }
            bool whole = true;
            for (int b = 0; b < total && whole; b++) whole = covered[b];
            if (whole) break;
        }
        if (broke) continue;
        int missing = 0, wrong = 0;
        for (int b = 0; b < total; b++) {
            if (!covered[b]) { missing++; continue; }
            if (gotX[b] < (float)b - 0.6f || gotX[b] > (float)b + 0.6f) wrong++;   // h16 quantisation
        }
        const bool pass = (missing == 0 && wrong == 0);
        printf("  %2d bones in a %4d B packet: whole skeleton within %d frame(s), %d packet(s)   %s\n",
               total, cap, frames + 1, packets, pass ? "PASS" : "FAIL");
        if (missing) printf("    %d bone(s) NEVER arrived -- a slice is being dropped\n", missing);
        if (wrong)   printf("    %d bone(s) landed at the wrong index -- slices mis-assembled\n", wrong);
        ok = ok && pass;
    }
    return ok;
}

// ---- SKELETON FINGERPRINT ----------------------------------------------------------------------
// The fingerprint is what lets a pose be applied by bone NAME instead of by index, which is the only
// mapping that survives two players merging their characters differently. If the codec loses or
// reorders a hash the map silently points at the wrong bones and the peer deforms -- indistinguishable
// from the index-keyed bug it exists to fix, so it is worth proving the round trip exactly.
static bool skelPrintCheck() {
    printf("\n-- skeleton fingerprint (bone names on the wire) --\n");
    bool ok = true;
    const int sizes[3] = { 70, 95, omp::repl::kPoseMaxBones };
    for (int si = 0; si < 3; si++) {
        const int n = sizes[si];
        omp::repl::SkelPrint a;
        a.n = (uint8_t)n;
        for (int i = 0; i < n; i++) a.hash[i] = 2166136261u ^ (uint32_t)(i * 2654435761u);
        uint8_t pkt[600];
        const int len = omp::repl::PackSkeleton(a, pkt, (int)sizeof(pkt));
        if (len <= 0) { printf("  %d bones: pack FAILED\n", n); ok = false; continue; }
        if (!omp::repl::IsSkeletonPacket(pkt, len)) { printf("  %d bones: not recognised by magic\n", n); ok = false; continue; }
        omp::repl::SkelPrint b;
        if (!omp::repl::UnpackSkeleton(pkt, len, b)) { printf("  %d bones: unpack FAILED\n", n); ok = false; continue; }
        bool same = (b.n == a.n);
        for (int i = 0; i < n && same; i++) same = (b.hash[i] == a.hash[i]);
        printf("  %3d bones: %d B, round trip %s\n", n, len, same ? "exact   PASS" : "CORRUPT  FAIL");
        ok = ok && same;
    }
    // A skeleton packet must never be mistaken for a snapshot, and vice versa -- they share a
    // transport and are told apart by magic alone.
    uint8_t junk[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    if (omp::repl::IsSkeletonPacket(junk, (int)sizeof(junk))) {
        printf("  a foreign packet was accepted as a fingerprint   FAIL\n"); ok = false;
    }
    omp::repl::SkelPrint tooBig; tooBig.n = 0;
    if (omp::repl::PackSkeleton(tooBig, junk, (int)sizeof(junk)) != 0) {
        printf("  an empty fingerprint packed anyway   FAIL\n"); ok = false;
    }
    return ok;
}

// ---- NAME INTERNING ----------------------------------------------------------------------------
// Loop cue/param names and trick names now travel only on change + refresh; every packet between
// relies on the receiver's AudioNameCache. A bug here is SILENT audio or a missing trick def in the
// field, so the sequence is proven here: named packet teaches, nameless packet restores, and a
// nameless packet with NO cache (the joiner) yields an empty cue -- the skip signal, never garbage.
static bool internCheck() {
    printf("\n-- name interning (loops + trick names across packets) --\n");
    using namespace omp::repl;
    bool ok = true;
    auto mk = [](State& s, bool names) {
        s = State{};
        s.bodyPosOk = 1; s.bodyPos[0] = 100.f; s.bodyPos[1] = 200.f; s.bodyPos[2] = 50.f;
        s.deckPos[0] = 110.f; s.deckPos[1] = 195.f; s.deckPos[2] = 40.f;
        const float q[4] = { 0.f, 0.f, 0.f, 1.f };
        memcpy(s.deckQuat, q, 16);
        s.onBoard = 1; s.grounded = 1; s.pushSpeed = 1.f;
        s.nLoops = 2;
        for (int i = 0; i < 2; i++) {
            AudioLoop& l = s.loops[i];
            l.slot = (uint8_t)(40 + i); l.attach = 1; l.sendNames = names ? 1 : 0;
            strcpy_s(l.cue, i ? "SCU_Onboard_WheelSpinning_Looping" : "SCU_IdleRolling");
            l.vol = 0.5f + 0.25f * i; l.pitch = 1.f;
            l.nParam = 1;
            strcpy_s(l.param[0].name, "SurfaceTypeIndex");
            l.param[0].value = (int16_t)(3 + i);
        }
        strcpy_s(s.trickName, "TRICK_RGS_Treflip");
        s.trickNamed = names ? 1 : 0;
    };
    uint8_t p1[1024], p2[1024];
    State a; mk(a, true);
    State b; mk(b, false);
    const int n1 = Pack(a, 1000ull, p1, sizeof(p1));
    const int n2 = Pack(b, 2000ull, p2, sizeof(p2));
    if (n1 <= 0 || n2 <= 0) { printf("  pack failed\n"); return false; }
    printf("  named packet %d B, interned packet %d B (%d B saved per packet)\n", n1, n2, n1 - n2);
    if (n2 >= n1) { printf("  interning saved nothing   FAIL\n"); ok = false; }

    State ra, rb; uint64_t su = 0;
    if (!Unpack(p1, n1, ra, &su) || !Unpack(p2, n2, rb, &su)) { printf("  unpack failed\n"); return false; }
    AudioNameCache cache;
    cache.Resolve(ra);                                   // teaches
    cache.Resolve(rb);                                   // restores
    bool good = true;
    for (int i = 0; i < 2; i++) {
        if (strcmp(rb.loops[i].cue, a.loops[i].cue)) good = false;
        if (strcmp(rb.loops[i].param[0].name, a.loops[i].param[0].name)) good = false;
        if (rb.loops[i].param[0].value != a.loops[i].param[0].value) good = false;
    }
    if (strcmp(rb.trickName, a.trickName)) good = false;
    printf("  cache restore (cues, param names, values, trick)   %s\n", good ? "PASS" : "FAIL");
    ok = ok && good;

    // The joiner: nameless packet, empty cache. Cues must stay EMPTY (the skip signal), values intact.
    State rj; AudioNameCache fresh;
    if (!Unpack(p2, n2, rj, &su)) { printf("  unpack failed\n"); return false; }
    fresh.Resolve(rj);
    const bool joiner = (rj.loops[0].cue[0] == 0) && (rj.loops[1].cue[0] == 0) &&
                        rj.loops[0].param[0].value == a.loops[0].param[0].value;
    printf("  joiner with no cache: cues empty, values intact    %s\n", joiner ? "PASS" : "FAIL");
    ok = ok && joiner;
    return ok;
}

// ---- THE VERSIONED SNAPSHOT HEADER ------------------------------------------------------------
// The rule this gate holds to (replication.cpp, "THE VERSION RULE"): a different MAJOR is rejected,
// a different MINOR is not. The second half is the part worth testing, because it is the part that
// is easy to lose: the whole reason the version exists is that peers one minor apart keep seeing
// each other, and nothing else in the suite would notice that regressing to a hard compare.
static bool wireVersionCheck() {
    printf("\nwire version header\n");
    bool ok = true;
    State s{};
    s.bodyPosOk = 1; s.bodyPos[0] = 100.f; s.bodyPos[1] = -200.f; s.bodyPos[2] = 30.f;
    s.deckPos[0] = 110.f; s.deckPos[1] = -190.f; s.deckPos[2] = 20.f;
    s.deckQuat[0] = 0.f; s.deckQuat[1] = 0.f; s.deckQuat[2] = 0.f; s.deckQuat[3] = 1.f;
    s.onBoard = 1; s.grounded = 1;

    uint8_t pkt[2048];
    const int n = Pack(s, 1234567, pkt, sizeof(pkt));
    if (n <= 0) { printf("  pack FAILED\n"); return false; }

    // The header is where the rule says it is: magic, then major, then minor.
    const bool hdr = pkt[0] == 'O' && pkt[1] == 'M' && pkt[2] == 'P' && pkt[3] == 'Z'
                  && pkt[4] == kWireMajor && pkt[5] == kWireMinor;
    printf("  header is OMPZ + v%u.%u                              %s\n",
           kWireMajor, kWireMinor, hdr ? "PASS" : "FAIL");
    if (!hdr) ok = false;

    State r{};
    if (!Unpack(pkt, n, r, nullptr)) { printf("  own packet rejected                                FAIL\n"); return false; }

    // A MAJOR this build does not know must be refused outright -- the fixed layout may have moved
    // under it, and parsing on regardless is the misparse the magic was always there to stop.
    { uint8_t bad[2048]; memcpy(bad, pkt, n); bad[4] = (uint8_t)(kWireMajor + 1);
      State d{};
      const bool refused = !Unpack(bad, n, d, nullptr);
      printf("  a newer MAJOR is refused                           %s\n", refused ? "PASS" : "FAIL");
      if (!refused) ok = false; }

    // A newer MINOR must still parse, and parse to the SAME state: a minor only ever appends, so
    // everything this build reads sits exactly where it did.
    { uint8_t nxt[2048]; memcpy(nxt, pkt, n); nxt[5] = (uint8_t)(kWireMinor + 3);
      State d{};
      const bool parsed = Unpack(nxt, n, d, nullptr);
      const bool same = parsed && d.onBoard == r.onBoard && d.grounded == r.grounded
                     && fabsf(d.deckPos[0] - r.deckPos[0]) < 0.5f
                     && fabsf(d.bodyPos[1] - r.bodyPos[1]) < 0.5f;
      printf("  a newer MINOR still parses, identically            %s\n", same ? "PASS" : "FAIL");
      if (!same) ok = false; }

    // ...including the bytes such a sender would have appended. This is the forward-compatibility
    // promise in its literal form: unknown trailing data is ignored, not treated as corruption.
    { uint8_t ext[2048]; memcpy(ext, pkt, n); ext[5] = (uint8_t)(kWireMinor + 1);
      for (int i = 0; i < 24; i++) ext[n + i] = (uint8_t)(0xA5 + i);
      State d{};
      const bool parsed = Unpack(ext, n + 24, d, nullptr);
      const bool same = parsed && d.onBoard == r.onBoard
                     && fabsf(d.deckPos[2] - r.deckPos[2]) < 0.5f;
      printf("  appended bytes from a newer MINOR are ignored      %s\n", same ? "PASS" : "FAIL");
      if (!same) ok = false; }

    // And the peek, which is what turns a refusal into a sentence naming who has to update.
    { uint8_t maj = 0, min = 0;
      const bool good = PeekWire(pkt, n, &maj, &min) == kWireOk
                     && maj == kWireMajor && min == kWireMinor;
      uint8_t skew[2048]; memcpy(skew, pkt, n); skew[4] = (uint8_t)(kWireMajor + 2);
      uint8_t sm = 0, sn = 0;
      const bool skewed = PeekWire(skew, n, &sm, &sn) == kWireMajorSkew && sm == (uint8_t)(kWireMajor + 2);
      // A pre-OMPZ build's snapshot: same namespace, the previous letter, no version bytes at all.
      uint8_t old[2048]; memcpy(old, pkt, n); old[3] = 'Y';
      const bool older = PeekWire(old, n, nullptr, nullptr) == kWireOtherMagic;
      const uint8_t junk[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
      const bool foreign = PeekWire(junk, 8, nullptr, nullptr) == kWireForeign
                        && PeekWire(pkt, 5, nullptr, nullptr) == kWireForeign;
      const bool all = good && skewed && older && foreign;
      printf("  peek reports ok / major skew / older / foreign     %s\n", all ? "PASS" : "FAIL");
      if (!all) ok = false; }

    // THE FIRST APPENDED FIELD, and the promise made for it: it round-trips, and a packet from a
    // minor-0 sender -- which has no such byte -- parses with the field at its default instead of
    // reading one byte past its own end.
    { State g = s; g.spare1 = 1;
      uint8_t gp[2048]; const int gn = Pack(g, 1234567, gp, sizeof(gp));
      State rt{}; const bool round = gn > 0 && Unpack(gp, gn, rt, nullptr) && rt.spare1 == 1;
      uint8_t old[2048]; memcpy(old, gp, (size_t)(gn - 1)); old[5] = 0;   // minor 0: the byte is not there
      State ro{}; const bool older = Unpack(old, gn - 1, ro, nullptr) && ro.spare1 == 0;
      const bool both = round && older;
      printf("  minor-1 byte round-trips; a minor-0 packet reads it 0  %s\n", both ? "PASS" : "FAIL");
      if (!both) ok = false; }

    // THE SECOND: minor 2's two bytes, the trick serial and the owner's PA state. Both round-trip; a
    // minor-1 packet has neither and reads 0 for both (0 = "not said", so the receiver keeps its own).
    { State g = s; g.trickSerial = 77; g.paSerial = 0x57;
      uint8_t gp[2048]; const int gn = Pack(g, 1234567, gp, sizeof(gp));
      State rt{}; const bool round = gn > 0 && Unpack(gp, gn, rt, nullptr) && rt.trickSerial == 77 && rt.paSerial == 0x57;
      uint8_t old[2048]; memcpy(old, gp, (size_t)(gn - 2)); old[5] = 1;   // minor 1: the bytes are not there
      State ro{}; const bool older = Unpack(old, gn - 2, ro, nullptr) && ro.trickSerial == 0 && ro.paSerial == 0;
      const bool both = round && older;
      printf("  minor-2 bytes round-trip; a minor-1 packet reads both 0    %s\n", both ? "PASS" : "FAIL");
      if (!both) ok = false; }

    // THE THIRD: minor 4's articulation -- a flag, then three quats only when it is set. They
    // round-trip within the smallest-three step; a minor-3 reader never reaches for them; and a
    // board with no articulation costs ONE byte, not thirteen.
    { State g = s; g.artOk = 2;
      const float tb[4] = { 0.026f, 0.0f, 0.0f, 0.99966f }, tf[4] = { -0.026f, 0.0f, 0.0f, 0.99966f };
      const float wh[4] = { 0.0f, 0.6f, 0.0f, 0.8f };
      memcpy(g.truckB, tb, 16); memcpy(g.truckF, tf, 16); memcpy(g.wheelBL, wh, 16);
      uint8_t gp[2048]; const int gn = Pack(g, 1234567, gp, sizeof(gp));
      State rt{}; bool round = gn > 0 && Unpack(gp, gn, rt, nullptr) && rt.artOk == 2;
      for (int k = 0; k < 4 && round; k++)
          round = fabsf(rt.truckB[k] - tb[k]) < 0.003f && fabsf(rt.truckF[k] - tf[k]) < 0.003f && fabsf(rt.wheelBL[k] - wh[k]) < 0.003f;
      uint8_t old[2048]; memcpy(old, gp, (size_t)gn); old[5] = 3;        // a minor-3 reader: same bytes, never read
      State ro{}; const bool older = Unpack(old, gn, ro, nullptr) && ro.artOk == 0 && ro.truckB[3] == 1.f;
      State none = s; none.artOk = 0;
      uint8_t np[2048]; const int nn = Pack(none, 1234567, np, sizeof(np));
      const bool cheap = nn > 0 && gn - nn == 12;
      const bool all = round && older && cheap;
      printf("  minor-4 articulation round-trips; minor 3 ignores it; 1 B when absent  %s\n", all ? "PASS" : "FAIL");
      if (!all) ok = false; }

    // THE FOURTH: minor 5's grind-pose inputs, the owner's stance byte (+1) and grind facing. Both are
    // VALUES the receiver writes into game state, so out-of-range ones must arrive as "not sent".
    { State g = s; g.footPosP1 = 5; g.grindFace = 2;                        // Switch, not facing
      uint8_t gp[2048]; const int gn = Pack(g, 1234567, gp, sizeof(gp));
      State rt{}; const bool round = gn > 0 && Unpack(gp, gn, rt, nullptr) && rt.footPosP1 == 5 && rt.grindFace == 2;
      uint8_t old[2048]; memcpy(old, gp, (size_t)gn); old[5] = 4;         // a minor-4 reader: never read
      State ro{}; const bool older = Unpack(old, gn, ro, nullptr) && ro.footPosP1 == 0 && ro.grindFace == 0;
      State bad = s; bad.footPosP1 = 9; bad.grindFace = 7;                  // a hostile or corrupt sender
      uint8_t bp[2048]; const int bn = Pack(bad, 1234567, bp, sizeof(bp));
      State rb{}; const bool clamped = bn > 0 && Unpack(bp, bn, rb, nullptr) && rb.footPosP1 == 0 && rb.grindFace == 0;
      const bool all = round && older && clamped;
      printf("  minor-5 grind-pose bytes round-trip; minor 4 ignores them; bad values read unsent  %s\n", all ? "PASS" : "FAIL");
      if (!all) ok = false; }

    return ok;
}

// ---- REPLAY SIDECAR ------------------------------------------------------------------------------
// A saved replay's peers: a history goes OUT as the entry stream a transfer assembles, into the
// sidecar with its wardrobe and anchor, and comes BACK through the transfer's own validation into a
// buffer SampleAt reads. Tampered files are refused, never misread.
static bool sidecarCheck() {
    printf("\n-- replay sidecar: export -> pack -> unpack -> inject -> sample --\n");
    using namespace omp;
    bool ok = true;
    auto check = [&](bool c, const char* what) { printf("  %-62s %s\n", what, c ? "PASS" : "FAIL"); if (!c) ok = false; };
    // three snapshots a second apart, x = 100, 200, 300
    std::vector<uint8_t> stream;
    for (int i = 0; i < 3; i++) {
        State s{}; s.deckQuat[3] = s.bodyQuat[3] = 1; s.bodyPosOk = 1;
        s.bodyPos[0] = 100.f * (float)(i + 1); s.bodyPos[2] = -52.f; s.onBoard = 1; s.grounded = 1; s.animLen = 229;
        uint8_t pkt[2048];
        const int n = Pack(s, (uint64_t)(i + 1) * 1000000ull, pkt, sizeof(pkt));
        const uint16_t len = (uint16_t)n; const uint64_t us = (uint64_t)(i + 1) * 1000000ull;
        const size_t w = stream.size(); stream.resize(w + 10 + (size_t)n);
        memcpy(&stream[w], &len, 2); memcpy(&stream[w + 2], &us, 8); memcpy(&stream[w + 10], pkt, (size_t)n);
    }
    check(replaysync::InjectBuffer(100, stream.data(), (uint32_t)stream.size(), 3, nullptr), "a well-formed entry stream injects");
    uint32_t cnt = 0;
    const uint32_t need = replaysync::ExportBuffer(100, nullptr, 0, &cnt);
    check(need == (uint32_t)stream.size() && cnt == 3, "export size query matches what went in");
    std::vector<uint8_t> ex(need);
    check(replaysync::ExportBuffer(100, ex.data(), need, &cnt) == need && memcmp(ex.data(), stream.data(), need) == 0,
          "export round-trips the entry stream byte for byte");
    sidecar::Peer p;
    strcpy_s(p.name, "Tester"); p.cosmetics.nChar = 2; p.cosmetics.stance = 1;
    p.haveSkel = true; p.skel.n = 3; p.skel.hash[0] = 7; p.skel.hash[2] = 9;
    p.anchorEndUs = 3000000ull; p.entryCount = 3; p.entries = ex.data(); p.entriesLen = need;
    const uint32_t size = sidecar::Pack(&p, 1, nullptr, 0);
    std::vector<uint8_t> file((size_t)size);
    check(size > need && sidecar::Pack(&p, 1, file.data(), size) == size, "sidecar packs");
    sidecar::Peer out[8]; int n = 0; char why[120] = {};
    check(sidecar::Unpack(file.data(), size, out, 8, &n, why, sizeof(why)) && n == 1, "sidecar unpacks");
    check(!strcmp(out[0].name, "Tester") && out[0].cosmetics.nChar == 2 && out[0].cosmetics.stance == 1
          && out[0].haveSkel && out[0].skel.n == 3 && out[0].skel.hash[2] == 9 && out[0].anchorEndUs == 3000000ull
          && out[0].entryCount == 3 && out[0].entriesLen == need, "name, wardrobe, skeleton and anchor survive");
    check(replaysync::InjectBuffer(101, out[0].entries, out[0].entriesLen, out[0].entryCount, nullptr), "the unpacked history injects");
    State s{};
    check(replaysync::SampleAt(101, 2500000ull, s) && fabsf(s.bodyPos[0] - 250.f) < 1.f, "sampling half a second before the anchor interpolates");
    // tampering
    file[0] ^= 1;
    check(!sidecar::Unpack(file.data(), size, out, 8, &n, why, sizeof(why)), "a wrong magic is refused");
    file[0] ^= 1;
    check(!sidecar::Unpack(file.data(), size - 5, out, 8, &n, why, sizeof(why)), "a truncated file is refused");
    file[6] ^= 1;
    check(!sidecar::Unpack(file.data(), size, out, 8, &n, why, sizeof(why)) && strstr(why, "wire") != nullptr, "another wire major is refused, and named");
    file[6] ^= 1;
    { std::vector<uint8_t> bad(stream); bad[0] = 0; bad[1] = 0x10;   // an entry length past the buffer
      check(!replaysync::InjectBuffer(102, bad.data(), (uint32_t)bad.size(), 3, nullptr), "a corrupt entry stream is refused"); }
    replaysync::CancelSync(100); replaysync::CancelSync(101);
    check(!replaysync::HasBuffer(100) && !replaysync::HasBuffer(101), "cancel drops an injected buffer");
    return ok;
}

static bool trickNoticeCheck() {
    using namespace omp::trickfeed;
    Event e; e.serial=1; e.us=1000000; strcpy(e.text,"Kickflip");
    uint8_t wire[kPacket]; const int n=Pack(e,wire,sizeof(wire)); Event decoded;
    if(!n || !Unpack(wire,n,decoded) || strcmp(decoded.text,e.text) || decoded.us!=e.us) return false;
    for(int i=0;i<n;++i) if(Unpack(wire,i,decoded)) return false;
    wire[17]=0xff; if(Unpack(wire,n,decoded)) return false;
    e.text[0]='\n'; if(Pack(e,wire,sizeof(wire))) return false;
    strcpy(e.text,"Kickflip");
    History h; Line lines[kLines];
    if(!h.Push(e) || h.Push(e) || h.Sample(e.us-1,lines)!=0) return false;
    if(h.Sample(e.us,lines)!=1 || lines[0].alpha!=1) return false;
    e.serial=2; e.us+=1000000; // identical consecutive tricks are distinct events
    if(!h.Push(e) || h.Sample(e.us+180000,lines)!=2 || lines[1].row!=1 || lines[1].scale>=1) return false;
    if(h.Sample(6000000,lines)!=1 || h.Sample(7000000,lines)!=0) return false;
    h.Clear(); if(h.Sample(7000000,lines)) return false;
    e.serial=1; e.us=kClockPeriod*3+1000000; h.Push(e);
    if(h.Sample(1100000,lines)!=1) return false; // full sender QPC vs truncated snapshot time
    h.Clear(); e.us=kClockPeriod-50000; h.Push(e);
    if(h.Sample(50000,lines)!=1) return false; // clock wrap
    h.Clear();
    for(int i=1;i<=12;++i) { e.serial=i; e.us=1000000+i*1000; if(!h.Push(e)) return false; }
    if(h.Sample(e.us,lines)!=kLines) return false;
    strcpy(e.text,"\xe8\x84\x9a\xe8\xb8\xa2\xe7\xbf\xbb\xe6\x9d\xbf");
    if(!Pack(e,wire,sizeof(wire)) || !Unpack(wire,Pack(e,wire,sizeof(wire)),decoded)) return false;
    printf("TRICK NOTICES PASS (codec, UTF-8, duplicate/repeated tricks, clock, expiry, bounded history)\n");
    return true;
}

static bool nameEdgeCheck() {
    const float origin[3]={0,0,0};
    const float identity[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    // X/Y are the camera's right/up axes; Z is depth, projected W = Z.
    const float projection[16]={1,0,0,0, 0,1,0,0, 0,0,1,1, 0,0,0,0};
    const int rect[4]={100,50,1700,950};
    float out[2], dist=0;
    auto test=[&](float x,float y,float z,float sx,float sy) {
        float world[3]={x,y,z};
        return omp::game::NameEdgeProjection(world,origin,identity,projection,rect,out,&dist)
            && fabsf(out[0]-sx)<0.01f && fabsf(out[1]-sy)<0.01f;
    };
    if (!test(10,0,1,1700,500) || !test(-10,0,1,100,500)
        || !test(0,10,1,900,50) || !test(0,-10,1,900,950)) return false;
    // Behind the camera keeps the same bearing; exactly behind uses the bottom edge.
    if (!test(10,0,-1,1700,500) || !test(-10,0,-1,100,500)
        || !test(0,0,-10,900,950) || fabsf(dist-10)>0.01f) return false;
    if (!test(2,1,1,1700,275)) return false;
    const int invalid[4]={0,0,0,900}; float world[3]={1,1,1};
    if (omp::game::NameEdgeProjection(world,origin,identity,projection,invalid,out,&dist)) return false;
    printf("NAME EDGE PASS: directions, behind-camera bearing, aspect, viewport origin, distance\n");
    return true;
}

int main(int argc, char**) {
    if (!nameEdgeCheck()) { printf("NAME EDGE FAIL\n"); return 1; }
    if (!trickNoticeCheck()) { printf("TRICK NOTICES FAIL\n"); return 1; }
    const bool dbg = argc > 1;                      // any arg = per-second clock internals, clean profile
    printf("SessionOpenMP replication loop test\n");
    if (!codecCheck()) { printf("\nCODEC FAIL\n"); return 1; }
    if (!audioEventCheck()) { printf("\nAUDIO EVENT FAIL\n"); return 1; }
    if (!pushQueueCheck())  { printf("\nPUSH QUEUE FAIL\n");  return 1; }
    if (!extrapCoherenceCheck()) { printf("\nEXTRAP COHERENCE FAIL\n"); return 1; }
    if (!animLerpCheck()) { printf("\nANIM LERP FAIL\n"); return 1; }
    if (!syncTransferCheck()) { printf("\nSYNC TRANSFER FAIL\n"); return 1; }
    if (!dropSyncCheck()) { printf("\nDROP SYNC FAIL\n"); return 1; }
    if (!poseSliceCheck()) { printf("\nPOSE SLICE FAIL\n"); return 1; }
    if (!skelPrintCheck()) { printf("\nSKEL PRINT FAIL\n"); return 1; }
    if (!internCheck()) { printf("\nINTERN FAIL\n"); return 1; }
    if (!wireVersionCheck()) { printf("\nWIRE VERSION FAIL\n"); return 1; }
    if (!sidecarCheck()) { printf("\nSIDECAR FAIL\n"); return 1; }
    printf("%-13s %8s %8s %8s %6s %7s %7s %7s %7s\n",
           "profile", "outEwma", "outMax", "delay", "alpha", "starve", "resync", "extrap", "verdict");
    bool allPass = true;

    for (const Profile& pf : kProfiles) {
        std::mt19937 rng(1234);
        std::uniform_real_distribution<double> jit(-pf.jitMs, pf.jitMs);
        std::uniform_int_distribution<int> loss(0, 99);
        Stream::Tuning tun{};                       // library defaults -- the test judges THOSE
        Stream stream(tun);
        std::vector<Delivery> wire;

        // sender state: circle r=500cm at ~800cm/s; every 3s a 0.6s "trick" spins the deck 500 deg/s
        double sendClock = 0, recvClock = 1000.0;   // absurd epoch offset on purpose: epochs never compare
        double ewma = 0, mx = 0; int ewmaN = 0;
        float prev[2][3]; double prevT[2]; int prevN = 0;
        uint64_t nanFail = 0;

        const double dtSend = 1.0 / 60.0, dtRecv = 1.0 / 59.3;  // deliberately unequal rates
        double nextSend = 0, nextRecv = 0.0043;                 // and phases
        double burstUntil = -1, nextBurst = pf.burstEveryS > 0 ? pf.burstEveryS : 1e18;

        for (double now = 0; now < 30.0; now += 0.0005) {
            if (now >= nextSend) {
                const double sendT = nextSend;                  // stamp the SCHEDULED time: the 0.5 ms sim
                nextSend += dtSend;                             // grid otherwise aliases the cadence EWMA
                const double a = 800.0 / 500.0 * sendT;         // omega = v/r
                State s{};
                s.deckPos[0] = 500.f * (float)cos(a); s.deckPos[1] = 500.f * (float)sin(a); s.deckPos[2] = -52.f;
                const double trickPhase = fmod(sendT, 3.0);
                const double roll = (trickPhase < 0.6) ? trickPhase * 500.0 : 0.0;   // the flip
                const float yaw = (float)(a * 57.29578 + 90.0);
                const float cr = (float)cos(roll * 0.00872665), sr = (float)sin(roll * 0.00872665);
                const float cy = (float)cos(yaw * 0.00872665),  sy = (float)sin(yaw * 0.00872665);
                s.deckQuat[0] = sr * cy; s.deckQuat[1] = sr * sy; s.deckQuat[2] = cr * sy; s.deckQuat[3] = cr * cy;
                { float n = 0; for (int i = 0; i < 4; i++) n += s.deckQuat[i]*s.deckQuat[i];
                  n = 1.f / sqrtf(n); for (int i = 0; i < 4; i++) s.deckQuat[i] *= n; }
                s.bodyPosOk = 1; memcpy(s.bodyPos, s.deckPos, 12); s.bodyPos[2] += 92;
                s.bodyRotOk = 1; s.bodyYaw = yaw;
                s.onBoard = 1; s.animLen = 229;                 // realistic payload size
                uint8_t pkt[900];
                const int n = Pack(s, (uint64_t)((sendClock + sendT) * 1e6), pkt, sizeof(pkt));
                // the wire
                if (now >= nextBurst) { burstUntil = now + pf.burstHoldMs / 1000.0; nextBurst += pf.burstEveryS; }
                const bool held = now < burstUntil;
                if (pf.lossPct == 0 || loss(rng) >= pf.lossPct) {
                    const double due = (held ? burstUntil : now) + (pf.latMs + jit(rng)) / 1000.0;
                    wire.push_back({ due, std::vector<uint8_t>(pkt, pkt + n) });
                }
            }
            for (auto& d : wire) {
                if (d.dueS >= 0 && now >= d.dueS) {
                    State s; uint64_t su = 0;
                    if (Unpack(d.bytes.data(), (int)d.bytes.size(), s, &su))
                        stream.Push(s, su, (uint64_t)((recvClock + now) * 1e6));
                    d.dueS = -1;
                }
            }
            static double nextDbg = 1.0;
            if (dbg && &pf == &kProfiles[0] && now >= nextDbg) {
                nextDbg += 1.0;
                const Stream::Stats d = stream.stats();
                printf("  t=%4.1fs lead=%+7.2fms delay=%5.1fms alpha=%4.2f rate=%.3f..%.3f starve=%u gapAvg=%.2f\n",
                       now, d.leadMs, d.delayMs, d.alpha, d.rateMin, d.rateMax, d.starved, d.gapAvgMs);
            }
            if (now >= nextRecv) {
                nextRecv += dtRecv;
                State out;
                if (stream.Sample((uint64_t)((recvClock + now) * 1e6), out)) {
                    for (int i = 0; i < 3; i++) if (!std::isfinite(out.deckPos[i])) nanFail++;
                    if (prevN >= 2) {
                        const double r = residual(prev[0], prevT[0], prev[1], prevT[1], out.deckPos, now);
                        if (r >= 0) { ewma += (r - ewma) * 0.05; if (ewmaN > 60 && r > mx) mx = r; ewmaN++; }
                        if (dbg && r > 20 && ewmaN > 60) {
                            const Stream::Stats d = stream.stats();
                            printf("  [%s] JUMP %6.1fcm t=%7.4fs out=(%7.1f,%7.1f) prev=(%7.1f,%7.1f) "
                                   "lead=%+7.1fms delay=%5.1fms alpha=%4.2f starve=%u resync=%u\n",
                                   pf.name, r, now, out.deckPos[0], out.deckPos[1], prev[1][0], prev[1][1],
                                   d.leadMs, d.delayMs, d.alpha, d.starved, d.resyncs);
                        }
                    }
                    memcpy(prev[0], prev[1], 12); prevT[0] = prevT[1];
                    memcpy(prev[1], out.deckPos, 12); prevT[1] = now;
                    if (prevN < 2) prevN++;
                }
            }
        }
        const Stream::Stats st = stream.stats();
        // Verdicts: real motion at these speeds contributes ~0.1 cm to the residual; the thresholds are
        // generous multiples so only a real mechanism failure (clock wobble, double-writer, unclamped
        // extrapolation) trips them. Bursty is allowed its holds -- that IS the designed behaviour.
        const double maxEwma = (pf.burstEveryS > 0) ? 3.0 : (pf.lossPct > 0 ? 1.5 : 0.8);
        const double maxPeak = (pf.burstEveryS > 0) ? 40.0 : (pf.lossPct > 0 ? 25.0 : 8.0);
        const bool pass = nanFail == 0 && ewma < maxEwma && mx < maxPeak && st.resyncs <= 2;
        allPass = allPass && pass;
        printf("%-13s %7.2fcm %7.2fcm %7.1fms %6.2f %7u %7u %7u   %s\n",
               pf.name, ewma, mx, st.delayMs, st.alpha, st.starved, st.resyncs, st.extrap,
               pass ? "PASS" : "*** FAIL ***");
    }
    printf(allPass ? "\nALL PROFILES PASS\n" : "\n*** FAILURES -- the clock or interpolation regressed ***\n");
    return allPass ? 0 : 1;
}
