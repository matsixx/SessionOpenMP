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
// =====================================================================================================
// SessionTweaks -- gameplay fixes & improvements for Session, one module per concern:
//   scoop_speed   scoop (shove-it) speed from how fast the stick was actually swept
//   catch_tweaks  wider MANUAL catch window + darkslide-aware eaten-catch fix
//   run_out       low-air missed-trick bails become the native run-out
//   catch_level   board levels out when it hits your foot (restores a removed feature)
//   catch_sound   a catch sound on every catch (flip-trick anims carry no sound notify at all)
//   pitch_range   spreads board pitch over the whole flick range, not just its first third
//   foot_place    why the shoe sits off the deck (probe + one default-off clamp override)
//   foot_steer    mid-trick foot control: the thumbsticks move the feet while you are in the air
//   grind_pop     read-only probe on the grind-exit pop pipeline (measurement, changes nothing)
//
// A SEPARATE UE4SS C++ mod (Mods\SessionTweaks\dlls\main.dll), deliberately not part of the
// multiplayer mod: gameplay feel and co-op ship together by the user's distribution choice, but they
// enable/disable independently. Its menu section rides SessionOpenMP's F1 window through the
// menu_ext.h seam; WITHOUT the MP mod it still works fully, configured by SessionTweaks.ini alone.
//
// This TU owns only the shell: the log file, the ini read (one file, each module parses its own
// keys), the shared MinHook instance, the F1 host probe, and the UE4SS mod class. All game
// knowledge -- offsets, sigs, hooks, knobs -- lives in the module that owns it.
// =====================================================================================================
#define _CRT_SECURE_NO_WARNINGS
#define PSAPI_VERSION 2          // K32EnumProcessModules from kernel32 -- no psapi.lib dependency
#include <windows.h>
#include <psapi.h>
#include <cstdarg>
#include "tweaks_common.h"
#include "tweaks_mod.h"
#include "scoop_speed.h"
#include "flip_speed.h"
#include "pad_sampler.h"
#include "catch_tweaks.h"
#include "run_out.h"
#include "catch_level.h"
#include "catch_sound.h"
#include "cloth_merge.h"
#include "cloth_sim.h"
#include "pitch_range.h"
#include "foot_place.h"
#include "board_stance.h"
#include "foot_steer.h"
#include "carve.h"
#include "flip_study.h"
#include "body_spin.h"
#include "board_end.h"
#include "catch_keep.h"
#include "foot_return.h"
#include "rtflip.h"
#include "grind_pop.h"
#include "grind_rock.h"
#include "grind_lean.h"
#include "camera_height.h"
#include "cam_fp.h"
#include "sit.h"
#include "radial.h"
#include "emote.h"
#include "radio.h"
#include "pop_probe.h"
#include "body_feel.h"
#include "proxy_body_feel.h"
#include "upscale.h"
#include "max_detail.h"
#include "upscale_fsr.h"
#include "MinHook.h"
#include "ue4ss_abi.h"
#include "ui/menu_ext.h"

#define TWEAKS_VERSION "3.19.642"
#define TWK_WIDEN(x) STR(x)   // STR() prepends L before the macro expands; expand first

// ------------------------------------------------------------------ log (own file, fresh per launch)
static FILE* g_log = nullptr;
void TwkLog(const char* fmt, ...) {
    if (!g_log) return;
    char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, b);
    fflush(g_log);
}

// ------------------------------------------------------------------ ini (one file, modules own keys)
static char g_iniPath[MAX_PATH] = {0};
// Debounced auto-save: F1 changes mark dirty (render thread); once quiet for 2 s the game thread
// rewrites JUST the values in the ini (comments preserved by TwkIniSetInt's line splicing).
static volatile LONG     g_dirty = 0;
static volatile LONGLONG g_dirtyMs = 0;
void TwkMarkDirty() {
    InterlockedExchange64(&g_dirtyMs, (LONGLONG)GetTickCount64());
    InterlockedExchange(&g_dirty, 1);
}
static void saveSettings() {
    if (!g_iniPath[0]) return;
    static char buf[65536]; buf[0] = 0;
    FILE* f = fopen(g_iniPath, "r");
    if (f) { size_t n = fread(buf, 1, sizeof(buf) - 1, f); buf[n] = 0; fclose(f); }
    ScoopSpeed_SaveConfig(buf, sizeof(buf));
    FlipSpeed_SaveConfig(buf, sizeof(buf));
    PadSampler_SaveConfig(buf, sizeof(buf));
    CatchTweaks_SaveConfig(buf, sizeof(buf));
    RunOut_SaveConfig(buf, sizeof(buf));
    CatchLevel_SaveConfig(buf, sizeof(buf));
    CatchSound_SaveConfig(buf, sizeof(buf));
    ClothMerge_SaveConfig(buf, sizeof(buf));
    ClothSim_SaveConfig(buf, sizeof(buf));
    PitchRange_SaveConfig(buf, sizeof(buf));
    FootPlace_SaveConfig(buf, sizeof(buf));
    FootSteer_SaveConfig(buf, sizeof(buf));
    Carve_SaveConfig(buf, sizeof(buf));
    FlipStudy_SaveConfig(buf, sizeof(buf));
    BodySpin_SaveConfig(buf, sizeof(buf));
    BoardEnd_SaveConfig(buf, sizeof(buf));
    CatchKeep_SaveConfig(buf, sizeof(buf));
    FootReturn_SaveConfig(buf, sizeof(buf));
    RtFlip_SaveConfig(buf, sizeof(buf));
    Stance_SaveConfig(buf, sizeof(buf));
    GrindPop_SaveConfig(buf, sizeof(buf));
    GrindRock_SaveConfig(buf, sizeof(buf));
    GrindLean_SaveConfig(buf, sizeof(buf));
    PopProbe_SaveConfig(buf, sizeof(buf));
    BodyFeel_SaveConfig(buf, sizeof(buf));
    CameraHeight_SaveConfig(buf, sizeof(buf));
    Sit_SaveConfig(buf, sizeof(buf));
    Radial_SaveConfig(buf, sizeof(buf));
    Emote_SaveConfig(buf, sizeof(buf));
    Radio_SaveConfig(buf, sizeof(buf));
    Upscale_SaveConfig(buf, sizeof(buf));
    MaxDetail_SaveConfig(buf, sizeof(buf));
    f = fopen(g_iniPath, "w");
    if (!f) { TwkLog("[tweaks] settings save FAILED (cannot write %s)", g_iniPath); return; }
    fwrite(buf, 1, strlen(buf), f);
    fclose(f);
    TwkLog("[tweaks] settings saved to SessionTweaks.ini");
}

static void readConfig(const char* dir) {
    char p[MAX_PATH];
    snprintf(p, sizeof(p), "%sSessionTweaks.ini", dir);
    snprintf(g_iniPath, sizeof(g_iniPath), "%s", p);
    // Generous buffer, and truncation is REPORTED: a config reader that silently drops settings is
    // worse than one that refuses.
    static char buf[65536]; buf[0] = 0;
    FILE* f = fopen(p, "r");
    const bool existed = (f != nullptr);
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f); buf[n] = 0;
        fclose(f);
        if (n == sizeof(buf) - 1) TwkLog("[tweaks] WARNING: SessionTweaks.ini exceeds 16 KB and was truncated -- settings past the cut are IGNORED");
    }
    // Each module parses its own keys and echoes every one, so a value that failed to parse is
    // visible at load time.
    ScoopSpeed_ReadConfig(buf);
    FlipSpeed_ReadConfig(buf);
    PadSampler_ReadConfig(buf);
    CatchTweaks_ReadConfig(buf);
    RunOut_ReadConfig(buf);
    CatchLevel_ReadConfig(buf);
    CatchSound_ReadConfig(buf);
    ClothMerge_ReadConfig(buf);
    ClothSim_ReadConfig(buf);
    PitchRange_ReadConfig(buf);
    FootPlace_ReadConfig(buf);
    FootSteer_ReadConfig(buf);
    Carve_ReadConfig(buf);
    FlipStudy_ReadConfig(buf);
    BodySpin_ReadConfig(buf);
    BoardEnd_ReadConfig(buf);
    CatchKeep_ReadConfig(buf);
    FootReturn_ReadConfig(buf);
    RtFlip_ReadConfig(buf);
    Stance_ReadConfig(buf);
    GrindPop_ReadConfig(buf);
    GrindRock_ReadConfig(buf);
    GrindLean_ReadConfig(buf);
    PopProbe_ReadConfig(buf);
    BodyFeel_ReadConfig(buf);
    CameraHeight_ReadConfig(buf);
    Sit_ReadConfig(buf);
    Radial_ReadConfig(buf);
    Emote_ReadConfig(buf);
    Radio_ReadConfig(buf);
    Upscale_ReadConfig(buf);
    MaxDetail_ReadConfig(buf);
    // No ini yet: write one holding the defaults just loaded. Without the multiplayer mod there is
    // no menu to change a setting through, so the file IS the interface -- and a file that lists
    // every key at its current value is the only way to discover what can be configured. Writing it
    // from the live values also means it can never drift from the code the way a hand-kept sample
    // would. (TwkIniSetInt appends any key it does not find, so an empty buffer yields a full file.)
    if (!existed) {
        TwkLog("[tweaks] no SessionTweaks.ini -- writing one with the built-in defaults");
        saveSettings();
    }
}

// ------------------------------------------------------------------ F1 menu (host seam)
// Every module's shipped defaults. For the scoop those are the measured calibration (VelMin 350 /
// VelMax 1600), so this restores tuned values rather than blanking them.
static void resetAllDefaults() {
    ScoopSpeed_ResetDefaults();
    FlipSpeed_ResetDefaults();
    PadSampler_ResetDefaults();
    CatchTweaks_ResetDefaults();
    RunOut_ResetDefaults();
    CatchLevel_ResetDefaults();
    CatchSound_ResetDefaults();
    ClothMerge_ResetDefaults();
    ClothSim_ResetDefaults();
    PitchRange_ResetDefaults();
    FootPlace_ResetDefaults();
    FootSteer_ResetDefaults();
    Carve_ResetDefaults();
    FlipStudy_ResetDefaults();
    BodySpin_ResetDefaults();
    BoardEnd_ResetDefaults();
    CatchKeep_ResetDefaults();
    FootReturn_ResetDefaults();
    RtFlip_ResetDefaults();
    Stance_ResetDefaults();
    GrindPop_ResetDefaults();
    GrindRock_ResetDefaults();
    GrindLean_ResetDefaults();
    PopProbe_ResetDefaults();
    BodyFeel_ResetDefaults();
    CameraHeight_ResetDefaults();
    Sit_ResetDefaults();
    Radial_ResetDefaults();
    Upscale_ResetDefaults();
    MaxDetail_ResetDefaults();
    TwkLog("[tweaks] settings reset to defaults");
}

// The F1 section, in the SAME categories as the pause-menu pages. It used to be all fourteen modules
// one after another with separators between -- every module reasonable on its own, the whole thing a
// screenful you had to read to navigate. The pause menu already had the right taxonomy; this is only
// the F1 surface catching up to it, so a setting is in the same place whichever surface you opened.
//
// The groups need host API v3. An older host has no BeginGroup, so the flat layout stays as the
// fallback rather than the section going missing: the seam's whole promise is that either side can be
// older than the other.
static void drawSection(const OmpMenuApi* api, void*) {
    if (!api || api->version < 1) return;

    const bool grouped = (api->version >= 3 && api->BeginGroup && api->EndGroup);
    // Open a category, draw its modules, close it. Written as a lambda over a small table rather than
    // repeated eight times, so adding a module is one line in one place.
    const auto group = [&](const char* title, void (*const* fns)(const OmpMenuApi*), int n) {
        if (grouped) {
            if (api->BeginGroup(title)) {
                for (int i = 0; i < n; i++) { if (i) api->Separator(); fns[i](api); }
            }
            api->EndGroup();                       // once per BeginGroup, whatever it returned
        } else {
            api->Separator();
            api->Text(title);
            for (int i = 0; i < n; i++) fns[i](api);
        }
    };

    typedef void (*DrawFn)(const OmpMenuApi*);
    static DrawFn const kPop[]    = { PopProbe_DrawMenu, RtFlip_DrawMenu };
    static DrawFn const kBoard[]  = { FlipSpeed_DrawMenu, ScoopSpeed_DrawMenu, PitchRange_DrawMenu, Carve_DrawMenu,
                                      BodySpin_DrawMenu, FlipStudy_DrawMenu };
    static DrawFn const kCatch[]  = { CatchTweaks_DrawMenu, BoardEnd_DrawMenu, CatchKeep_DrawMenu, CatchLevel_DrawMenu, CatchSound_DrawMenu,
                                      RunOut_DrawMenu };
    static DrawFn const kGrind[]  = { GrindPop_DrawMenu, GrindRock_DrawMenu, GrindLean_DrawMenu };
    static DrawFn const kFeet[]   = { FootPlace_DrawMenu, FootSteer_DrawMenu, Stance_DrawMenu, FootReturn_DrawMenu };
    static DrawFn const kCamera[] = { CameraHeight_DrawMenu };
    static DrawFn const kCloth[]  = { ClothMerge_DrawMenu, ClothSim_DrawMenu };
    static DrawFn const kSit[]    = { Sit_DrawMenu, Radial_DrawMenu };
    static DrawFn const kGfx[]    = { MaxDetail_DrawMenu };
    // The board tap's hand, joint by joint. It started as a dev page for correcting a pose that kept
    // coming out wrong, and stayed because posing your own hand on the board is a thing people want.
    static DrawFn const kTapHand[] = { Emote_DrawTapHandMenu };
    #define TWK_GROUP(title, arr) group(title, arr, (int)(sizeof(arr) / sizeof(arr[0])))
    TWK_GROUP("Pop control",    kPop);
    TWK_GROUP("Board & tricks", kBoard);
    TWK_GROUP("Catch & bail",   kCatch);
    TWK_GROUP("Grinds",         kGrind);
    TWK_GROUP("Feet",           kFeet);
    TWK_GROUP("Camera",         kCamera);
    TWK_GROUP("Clothing",       kCloth);
    TWK_GROUP("Sitting",        kSit);
    TWK_GROUP("Graphics",       kGfx);
    TWK_GROUP("Board tap hand", kTapHand);
    #undef TWK_GROUP

    // The same reset the pause menu offers, so neither surface is the only way to get back.
    if (api->version >= 2 && api->Button) {
        api->Separator();
        if (api->Button("Reset to defaults")) resetAllDefaults();
    }
}
// ------------------------------------------------------------------ pause-menu page (host seam #2)
// The same master switches, reachable from the game's own pause menu. Both callbacks below run on
// the GAME THREAD, inside the engine's menu code -- the opposite contract from drawSection above,
// which is a render-thread ImGui callback. The module accessors they call are plain int
// reads/writes, safe from either.
static const char* const kTwkScoop = "TwkScoop";
static const char* const kTwkCatch = "TwkCatch";
static const char* const kTwkRunOut = "TwkRunOut";

static const char* const kTwkDrop     = "TwkRunOutDrop";
static const char* const kTwkVelMin   = "TwkScoopVelMin";
static const char* const kTwkVelMax   = "TwkScoopVelMax";
static const char* const kTwkCatchX   = "TwkCatchWindowDeg";
static const char* const kTwkOverBail = "TwkCatchOverBailDeg";
static const char* const kTwkShoveFix  = "TwkCatchShoveFixes";
static const char* const kTwkDsZone   = "TwkDarkslideZone";
static const char* const kTwkSndVol   = "TwkCatchSoundVol";
static const char* const kTwkLevel    = "TwkCatchLevel";
static const char* const kTwkLevelMs  = "TwkCatchLevelMs";
static const char* const kTwkGPitch   = "TwkGrindPitch";
static const char* const kTwkGPitchAmt = "TwkGrindPitchAmt";
static const char* const kTwkGSwing   = "TwkGrindSwing";
static const char* const kTwkGSwingAmt = "TwkGrindSwingAmt";
static const char* const kTwkGRock    = "TwkGrindRock";
static const char* const kTwkGRockDeg = "TwkGrindRockDeg";
static const char* const kTwkGRockCrv = "TwkGrindRockCurve";
static const char* const kTwkGRockSway = "TwkGrindRockSway";
static const char* const kTwkGLean     = "TwkGrindLean";
static const char* const kTwkGLeanAmt  = "TwkGrindLeanAmt";
static const char* const kTwkGLeanRoll = "TwkGrindLeanRoll";
static const char* const kTwkGLeanGive = "TwkGrindLeanGive";
static const char* const kTwkGLeanFric = "TwkGrindLeanFric";
static const char* const kTwkPitch    = "TwkPitchRange";
static const char* const kTwkPitchAmt = "TwkPitchSpread";
static const char* const kTwkClickCat = "TwkCatchClickToCatch";
static const char* const kTwkCloth     = "TwkCloth";
static const char* const kTwkClothMove = "TwkClothMove";
static const char* const kTwkClothHem  = "TwkClothHemLift";
static const char* const kTwkClothHemUp = "TwkClothHemLiftReach";
static const char* const kTwkClothCuff = "TwkClothCuffGrip";
static const char* const kTwkClothSpike = "TwkClothSpikePasses";
static const char* const kTwkClothSettle = "TwkClothSettle";
static const char* const kTwkCamFollow    = "TwkCamFollow";
static const char* const kTwkCamPitchDrop = "TwkCamPitchDrop";
static const char* const kTwkCamPitch  = "TwkCamPitch";
static const char* const kTwkCamFp     = "TwkCamFirstPerson";
static const char* const kTwkCamAim      = "TwkCamAim";
static const char* const kTwkCamAimIn    = "TwkCamAimIn";
static const char* const kTwkCamAimSide  = "TwkCamAimSide";
static const char* const kTwkCamAimUp    = "TwkCamAimUp";
static const char* const kTwkCamAimZoom  = "TwkCamAimZoom";
static const char* const kTwkCamFootDist = "TwkCamFootDist";
static const char* const kTwkCamFootUp   = "TwkCamFootUp";
static const char* const kTwkCamFootSide = "TwkCamFootSide";
static const char* const kTwkCamFootFov  = "TwkCamFootFov";
static const char* const kTwkCamFootTilt = "TwkCamFootTilt";
static const char* const kTwkCamSitDist  = "TwkCamSitDist";
static const char* const kTwkCamSitUp    = "TwkCamSitUp";
static const char* const kTwkCamSitSide  = "TwkCamSitSide";
static const char* const kTwkCamSitFov   = "TwkCamSitFov";
static const char* const kTwkCamSitTilt  = "TwkCamSitTilt";
static const char* const kTwkSitFp       = "TwkSitFp";
static const char* const kTwkSitFpFov    = "TwkSitFpFov";
static const char* const kTwkSitLookSpd  = "TwkSitLookSpd";
static const char* const kTwkSitLookInv  = "TwkSitLookInv";
static const char* const kTwkSitLookYaw  = "TwkSitLookYaw";
static const char* const kTwkSitLookUp   = "TwkSitLookUp";
static const char* const kTwkSitLookDown = "TwkSitLookDown";
static const char* const kTwkFlip     = "TwkFlipSpeed";
static const char* const kTwkFlipMin  = "TwkFlipVelMin";
static const char* const kTwkFlipMax  = "TwkFlipVelMax";
static const char* const kTwkSteer    = "TwkFootSteer";
static const char* const kTwkSteerCmF = "TwkFootSteerReachFront";
static const char* const kTwkSteerCmB = "TwkFootSteerReachBack";
static const char* const kTwkSteerMsF = "TwkFootSteerResponseFront";
static const char* const kTwkSteerMsB = "TwkFootSteerResponseBack";
static const char* const kTwkSteerAxX = "TwkFootSteerAxisX";
static const char* const kTwkSteerAxY = "TwkFootSteerAxisY";
static const char* const kTwkSteerTwF = "TwkFootSteerTwistFront";
static const char* const kTwkSteerTwB = "TwkFootSteerTwistBack";
static const char* const kTwkSteerTwA = "TwkFootSteerTwistAxis";
static const char* const kTwkBone     = "TwkBoneScalePct";
static const char* const kTwkBoneX    = "TwkBoneAddX";
static const char* const kTwkBoneY    = "TwkBoneAddY";
static const char* const kTwkBoneZ    = "TwkBoneAddZ";
static const char* const kTwkBodyFeel  = "TwkBodyFeel";
static const char* const kTwkBodyAmt   = "TwkBodyFeelAmount";
static const char* const kTwkBrace     = "TwkBodyBrace";
static const char* const kTwkArmPow    = "TwkBodyArmPct";
static const char* const kTwkFallPow   = "TwkBodyFallPct";
static const char* const kTwkReachPow  = "TwkBodyReachPct";
static const char* const kTwkCarryPow  = "TwkBodyCarryPct";
static const char* const kTwkFlailLen  = "TwkBodyFlailMs";
static const char* const kTwkFlailDel  = "TwkBodyFlailDelayMs";
static const char* const kTwkFlailPow  = "TwkBodyFlailPct";
static const char* const kTwkGrabLen   = "TwkBodyGrabMs";
static const char* const kTwkGrabDel   = "TwkBodyGrabDelayMs";
static const char* const kTwkGrabPow   = "TwkBodyGrabPct";
// "Graphics"
static const char* const kTwkRenderScale = "TwkUpscaleRenderScale";
static const char* const kTwkFsr         = "TwkUpscaleFsr";
static const char* const kTwkFsrSharp    = "TwkUpscaleFsrSharp";
static const char* const kTwkFsr4        = "TwkUpscaleFsr4";
// "Max detail"
static const char* const kTwkDetTex      = "TwkDetailTextures";
static const char* const kTwkDetShadow   = "TwkDetailShadows";
static const char* const kTwkDetDist     = "TwkDetailDistance";
static const char* const kTwkDetRefl     = "TwkDetailReflections";
static const char* const kTwkDetFog      = "TwkDetailFog";
static const char* const kTwkDetMax      = "TwkDetailMax";
static const char* const kTwkFsrNA       = "TwkFsrUnavailable";
// "Sitting"
static const char* const kTwkSit         = "TwkSit";
static const char* const kTwkSitFloor    = "TwkSitFloor";
static const char* const kTwkSitMaxLedge = "TwkSitMaxLedge";
static const char* const kTwkSitReach    = "TwkSitReach";
static const char* const kTwkSitLean     = "TwkSitLean";
static const char* const kTwkHeadLook    = "TwkHeadLook";
static const char* const kTwkSitKnock    = "TwkSitBoardKnockdown";
static const char* const kTwkRadial      = "TwkRadial";
static const char* const kTwkRadialLeft  = "TwkRadialLeft";
// "Style settings"
static const char* const kTwkArmLoose   = "TwkBodyArmLoosePct";
static const char* const kTwkArmHold    = "TwkBodyArmHoldPct";
static const char* const kTwkArmDamp    = "TwkBodyArmDampPct";
static const char* const kTwkArmInert   = "TwkBodyArmInertiaPct";
static const char* const kTwkArmSpread  = "TwkBodyArmSpread";
static const char* const kTwkArmLand    = "TwkBodyArmLandDrop";
static const char* const kTwkTorso      = "TwkBodyTorso";
static const char* const kTwkTorsoLoose = "TwkBodyTorsoLoosePct";
static const char* const kTwkTorsoHold  = "TwkBodyTorsoHoldPct";
static const char* const kTwkTorsoDamp  = "TwkBodyTorsoDampPct";
static const char* const kTwkTorsoLean  = "TwkBodyTorsoLeanPct";
static const char* const kTwkHeadLoose  = "TwkBodyHeadLoosePct";
static const char* const kTwkHeadLag    = "TwkBodyHeadLagPct";
static const char* const kTwkPop       = "TwkPopControl";
static const char* const kTwkPopWin    = "TwkPopWindow";
static const char* const kTwkPopGate   = "TwkPopGate";
static const char* const kTwkPopVisLo  = "TwkPopVisStart";
static const char* const kTwkPopVisHi  = "TwkPopVisBottom";
static const char* const kTwkPopVisSm  = "TwkPopVisSmooth";
static const char* const kTwkPopFlick  = "TwkPopFlick";
static const char* const kTwkDecouple  = "TwkDecoupleBoardBody";
static const char* const kTwkCarve     = "TwkCarve";
static const char* const kTwkCarveLean = "TwkCarveLean";
static const char* const kTwkCarveCurv = "TwkCarveCurve";
static const char* const kTwkCarveFlow = "TwkCarveFlow";
static const char* const kTwkPopFlHold = "TwkPopFlickHold";
static const char* const kTwkPopFlStart = "TwkPopFlickStart";
static const char* const kTwkPopFlFull = "TwkPopFlickFull";
static const char* const kTwkPopFlSlow = "TwkPopFlickSlow";
static const char* const kTwkPopFlMin  = "TwkPopFlickMin";
static const char* const kTwkReset    = "TwkResetDefaults";

// An ACTION row on the page: pressed, not adjusted.
static void pageSelect(const char* key, void*) {
    if (!key) return;
    if      (!strcmp(key, kTwkReset))  resetAllDefaults();
    else if (!strcmp(key, kTwkDetMax)) MaxDetail_ApplyPreset();
}

// A toggle or slider CHANGED. `iv` is the option index, `fv` the slider's value in the units the
// page registered.
// Camera > Sitting (537), its own chain: pageValue/pageGet's else-if chains are at MSVC's nesting limit (C1061).
static bool pageValueSitCam(const char* key, int iv, float fv) {
    if      (!strcmp(key, kTwkCamSitDist))  CameraHeight_SetSitDist(fv);
    else if (!strcmp(key, kTwkCamSitUp))    CameraHeight_SetSitUp(fv);
    else if (!strcmp(key, kTwkCamSitSide))  CameraHeight_SetSitSide(fv);
    else if (!strcmp(key, kTwkCamSitFov))   CameraHeight_SetSitFov(fv);
    else if (!strcmp(key, kTwkCamSitTilt))  CameraHeight_SetSitTilt(fv);
    else if (!strcmp(key, kTwkSitFp))       Sit_SetFpEnabled(iv != 0);
    else if (!strcmp(key, kTwkSitFpFov))    Sit_SetFpFov(fv);
    else if (!strcmp(key, kTwkSitLookSpd))  Sit_SetLookSpeed(fv);
    else if (!strcmp(key, kTwkSitLookInv))  Sit_SetLookInvertY(iv != 0);
    else if (!strcmp(key, kTwkSitLookYaw))  Sit_SetLookYawDeg(fv);
    else if (!strcmp(key, kTwkSitLookUp))   Sit_SetLookUpDeg(fv);
    else if (!strcmp(key, kTwkSitLookDown)) Sit_SetLookDownDeg(fv);
    else return false;
    return true;
}
static int pageGetSitCam(const char* key, int* oi, float* of) {
    if      (!strcmp(key, kTwkCamSitDist))  *of = CameraHeight_SitDist();
    else if (!strcmp(key, kTwkCamSitUp))    *of = CameraHeight_SitUp();
    else if (!strcmp(key, kTwkCamSitSide))  *of = CameraHeight_SitSide();
    else if (!strcmp(key, kTwkCamSitFov))   *of = CameraHeight_SitFov();
    else if (!strcmp(key, kTwkCamSitTilt))  *of = CameraHeight_SitTilt();
    else if (!strcmp(key, kTwkSitFp))       *oi = Sit_FpEnabled() ? 1 : 0;
    else if (!strcmp(key, kTwkSitFpFov))    *of = Sit_FpFov();
    else if (!strcmp(key, kTwkSitLookSpd))  *of = Sit_LookSpeed();
    else if (!strcmp(key, kTwkSitLookInv))  *oi = Sit_LookInvertY() ? 1 : 0;
    else if (!strcmp(key, kTwkSitLookYaw))  *of = Sit_LookYawDeg();
    else if (!strcmp(key, kTwkSitLookUp))   *of = Sit_LookUpDeg();
    else if (!strcmp(key, kTwkSitLookDown)) *of = Sit_LookDownDeg();
    else return 0;
    return 1;
}
static bool pageValuePop(const char* key, int iv, float fv) {
    if      (!strcmp(key, kTwkPop))       PopProbe_SetSchemeEnabled(iv != 0);
    else if (!strcmp(key, kTwkPopWin))    PopProbe_SetTrickWindowMs(fv);
    else if (!strcmp(key, kTwkPopGate))   PopProbe_SetCrouchGatePct(fv);
    else if (!strcmp(key, kTwkPopVisLo))  PopProbe_SetCrankVisMinMs(fv);
    else if (!strcmp(key, kTwkPopVisHi))  PopProbe_SetCrankVisTimeMs(fv);
    else if (!strcmp(key, kTwkPopVisSm))  PopProbe_SetCrankVisSmoothMs(fv);
    else if (!strcmp(key, kTwkPopFlick))  PopProbe_SetFlickPop(iv != 0);
    else if (!strcmp(key, kTwkPopFlHold)) PopProbe_SetFlickHoldMs(fv);
    else if (!strcmp(key, kTwkPopFlStart)) PopProbe_SetFlickStartPct(fv);
    else if (!strcmp(key, kTwkPopFlFull)) PopProbe_SetFlickFullPct(fv);
    else if (!strcmp(key, kTwkPopFlSlow)) PopProbe_SetFlickSlowMs(fv);
    else if (!strcmp(key, kTwkPopFlMin))  PopProbe_SetFlickMinPct(fv);
    else if (!strcmp(key, kTwkDecouple))  BodySpin_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkCarve))     Carve_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkCarveLean)) Carve_SetLeanMs(fv);
    else if (!strcmp(key, kTwkCarveCurv)) Carve_SetCurvePct(fv);
    else if (!strcmp(key, kTwkCarveFlow)) Carve_SetFlowPct(fv);
    else return false;
    return true;
}
static int pageGetPop(const char* key, int* oi, float* of) {
    if      (!strcmp(key, kTwkPop))       *oi = PopProbe_SchemeEnabled() ? 1 : 0;
    else if (!strcmp(key, kTwkPopWin))    *of = PopProbe_TrickWindowMs();
    else if (!strcmp(key, kTwkPopGate))   *of = PopProbe_CrouchGatePct();
    else if (!strcmp(key, kTwkPopVisLo))  *of = PopProbe_CrankVisMinMs();
    else if (!strcmp(key, kTwkPopVisHi))  *of = PopProbe_CrankVisTimeMs();
    else if (!strcmp(key, kTwkPopVisSm))  *of = PopProbe_CrankVisSmoothMs();
    else if (!strcmp(key, kTwkPopFlick))  *oi = PopProbe_FlickPop() ? 1 : 0;
    else if (!strcmp(key, kTwkPopFlHold)) *of = PopProbe_FlickHoldMs();
    else if (!strcmp(key, kTwkPopFlStart)) *of = PopProbe_FlickStartPct();
    else if (!strcmp(key, kTwkPopFlFull)) *of = PopProbe_FlickFullPct();
    else if (!strcmp(key, kTwkPopFlSlow)) *of = PopProbe_FlickSlowMs();
    else if (!strcmp(key, kTwkPopFlMin))  *of = PopProbe_FlickMinPct();
    else if (!strcmp(key, kTwkDecouple))  *oi = BodySpin_Enabled() ? 1 : 0;
    else if (!strcmp(key, kTwkCarve))     *oi = Carve_Enabled() ? 1 : 0;
    else if (!strcmp(key, kTwkCarveLean)) *of = Carve_LeanMs();
    else if (!strcmp(key, kTwkCarveCurv)) *of = Carve_CurvePct();
    else if (!strcmp(key, kTwkCarveFlow)) *of = Carve_FlowPct();
    else return 0;
    return 1;
}
static void pageValue(const char* key, int iv, float fv, void*) {
    if (!key) return;
    if (pageValueSitCam(key, iv, fv)) return;
    if (pageValuePop(key, iv, fv)) return;
    if      (!strcmp(key, kTwkScoop))  ScoopSpeed_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkCatch))  CatchTweaks_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkRunOut)) RunOut_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkDrop))   RunOut_SetMaxDropCm(fv);
    else if (!strcmp(key, kTwkVelMin)) ScoopSpeed_SetVelMin(fv * 10.0f);   // shown in tens
    else if (!strcmp(key, kTwkVelMax)) ScoopSpeed_SetVelMax(fv * 10.0f);
    else if (!strcmp(key, kTwkCatchX)) CatchTweaks_SetManualTolDeg(fv);
    else if (!strcmp(key, kTwkOverBail)) CatchTweaks_SetOverBailDeg(fv);
    else if (!strcmp(key, kTwkShoveFix))  CatchTweaks_SetShoveFixes(iv != 0);
    else if (!strcmp(key, kTwkDsZone)) CatchTweaks_SetDarkslideZoneDeg(fv);
    else if (!strcmp(key, kTwkSndVol))   CatchSound_SetVolumePct(fv);
    else if (!strcmp(key, kTwkLevel))    CatchLevel_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkLevelMs))  CatchLevel_SetResponseMs(fv);
    else if (!strcmp(key, kTwkClickCat)) CatchTweaks_SetClickToCatch(iv != 0);
    else if (!strcmp(key, kTwkGPitch))    GrindPop_SetPitchEnabled(iv != 0);
    else if (!strcmp(key, kTwkGPitchAmt)) GrindPop_SetPitchScale(fv);
    else if (!strcmp(key, kTwkGSwing))    GrindPop_SetSwingEnabled(iv != 0);
    else if (!strcmp(key, kTwkGSwingAmt)) GrindPop_SetSwingBlend(fv);
    else if (!strcmp(key, kTwkGRock))     GrindRock_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkGRockDeg))  GrindRock_SetMaxDeg(fv);
    else if (!strcmp(key, kTwkGRockCrv))  GrindRock_SetSoftness(fv);
    else if (!strcmp(key, kTwkGRockSway)) GrindRock_SetSwayDeg(fv);
    else if (!strcmp(key, kTwkGLean))     GrindLean_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkGLeanAmt))  GrindLean_SetStrength(fv);
    else if (!strcmp(key, kTwkGLeanRoll)) GrindLean_SetRollPct(fv);
    else if (!strcmp(key, kTwkGLeanGive)) GrindLean_SetTruckGive(fv);
    else if (!strcmp(key, kTwkGLeanFric)) GrindLean_SetFriction(fv);
    else if (!strcmp(key, kTwkPitch))     PitchRange_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkPitchAmt))  PitchRange_SetMaxAngleDeg(fv);
    else if (!strcmp(key, kTwkFlip))      FlipSpeed_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkFlipMin))   FlipSpeed_SetVelMin(fv);
    else if (!strcmp(key, kTwkFlipMax))   FlipSpeed_SetVelMax(fv);
    else if (!strcmp(key, kTwkSteer))     FootSteer_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkSteerCmF))  FootSteer_SetReachCm(0, fv);
    else if (!strcmp(key, kTwkSteerCmB))  FootSteer_SetReachCm(1, fv);
    else if (!strcmp(key, kTwkSteerMsF))  FootSteer_SetResponseMs(0, fv);
    else if (!strcmp(key, kTwkSteerMsB))  FootSteer_SetResponseMs(1, fv);
    else if (!strcmp(key, kTwkSteerAxX))  FootSteer_SetAxisX(fv);
    else if (!strcmp(key, kTwkSteerAxY))  FootSteer_SetAxisY(fv);
    else if (!strcmp(key, kTwkSteerTwF))  FootSteer_SetTwistDeg(0, fv);
    else if (!strcmp(key, kTwkSteerTwB))  FootSteer_SetTwistDeg(1, fv);
    else if (!strcmp(key, kTwkSteerTwA))  FootSteer_SetTwistAxis(fv);
    else if (!strcmp(key, kTwkBone))      CatchTweaks_SetBoneScalePct(fv);
    else if (!strcmp(key, kTwkBoneX))     CatchTweaks_SetBoneAdd(0, fv);
    else if (!strcmp(key, kTwkBoneY))     CatchTweaks_SetBoneAdd(1, fv);
    else if (!strcmp(key, kTwkBoneZ))     CatchTweaks_SetBoneAdd(2, fv);
    else if (!strcmp(key, kTwkCloth))     ClothSim_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkClothMove)) ClothSim_SetTravelCm(fv);
    else if (!strcmp(key, kTwkClothHem))  ClothSim_SetHemPushMm(fv);
    else if (!strcmp(key, kTwkClothHemUp)) ClothSim_SetHemPushBandPct(fv);
    else if (!strcmp(key, kTwkClothCuff)) ClothSim_SetCuffGripPct(fv);
    else if (!strcmp(key, kTwkClothSpike)) ClothSim_SetSpikePasses(fv);
    else if (!strcmp(key, kTwkClothSettle)) ClothSim_SetSettleTime(fv);
    else if (!strcmp(key, kTwkCamFollow))    CameraHeight_SetFollowEnabled(iv != 0);
    else if (!strcmp(key, kTwkCamPitchDrop)) CameraHeight_SetPitchOnDropEnabled(iv != 0);
    else if (!strcmp(key, kTwkCamPitch))  CameraHeight_SetPitchDeg(fv);
    else if (!strcmp(key, kTwkCamFp))     CamFp_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkCamAim))      CameraHeight_SetAimOn(iv != 0);
    else if (!strcmp(key, kTwkCamAimIn))    CameraHeight_SetAimIn(fv);
    else if (!strcmp(key, kTwkCamAimSide))  CameraHeight_SetAimSide(fv);
    else if (!strcmp(key, kTwkCamAimUp))    CameraHeight_SetAimUp(fv);
    else if (!strcmp(key, kTwkCamAimZoom))  CameraHeight_SetAimZoom(fv);
    else if (!strcmp(key, kTwkCamFootDist)) CameraHeight_SetFootDist(fv);
    else if (!strcmp(key, kTwkCamFootUp))   CameraHeight_SetFootUp(fv);
    else if (!strcmp(key, kTwkCamFootSide)) CameraHeight_SetFootSide(fv);
    else if (!strcmp(key, kTwkCamFootFov))  CameraHeight_SetFootFov(fv);
    else if (!strcmp(key, kTwkCamFootTilt)) CameraHeight_SetFootTilt(fv);
    else if (!strcmp(key, kTwkBodyFeel))  BodyFeel_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkBodyAmt))   BodyFeel_SetAmountPct(fv);
    else if (!strcmp(key, kTwkBrace))     BodyFeel_SetBraceEnabled(iv != 0);
    else if (!strcmp(key, kTwkArmPow))    BodyFeel_SetArmPct(fv);
    else if (!strcmp(key, kTwkFallPow))   BodyFeel_SetFallPct(fv);
    else if (!strcmp(key, kTwkReachPow))  BodyFeel_SetReachPct(fv);
    else if (!strcmp(key, kTwkCarryPow))  BodyFeel_SetCarryPct(fv);
    else if (!strcmp(key, kTwkFlailLen))  BodyFeel_SetFlailMs(fv);
    else if (!strcmp(key, kTwkFlailDel))  BodyFeel_SetFlailDelayMs(fv);
    else if (!strcmp(key, kTwkFlailPow))  BodyFeel_SetFlailPct(fv);
    else if (!strcmp(key, kTwkGrabLen))   BodyFeel_SetGrabMs(fv);
    else if (!strcmp(key, kTwkGrabDel))   BodyFeel_SetGrabDelayMs(fv);
    else if (!strcmp(key, kTwkGrabPow))   BodyFeel_SetGrabPct(fv);
    else if (!strcmp(key, kTwkRenderScale)) Upscale_SetRenderScalePct(fv);
    else if (!strcmp(key, kTwkFsr))         UpscaleFsr_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkFsrSharp))    UpscaleFsr_SetSharpnessPct(fv);
    else if (!strcmp(key, kTwkFsr4))        UpscaleFsr_SetPreferFsr4(iv != 0);
    else if (!strcmp(key, kTwkDetTex))      MaxDetail_SetTextures((int)fv);
    else if (!strcmp(key, kTwkDetShadow))   MaxDetail_SetShadows((int)fv);
    else if (!strcmp(key, kTwkDetDist))     MaxDetail_SetDistance((int)fv);
    else if (!strcmp(key, kTwkDetRefl))     MaxDetail_SetReflections((int)fv);
    else if (!strcmp(key, kTwkDetFog))      MaxDetail_SetFog((int)fv);
    else if (!strcmp(key, kTwkSit))         Sit_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkSitFloor))    Sit_SetFloorEnabled(iv != 0);
    else if (!strcmp(key, kTwkSitMaxLedge)) Sit_SetMaxLedgeCm(fv);
    else if (!strcmp(key, kTwkSitReach))    Sit_SetReachCm(fv);
    else if (!strcmp(key, kTwkSitLean))     Sit_SetLeanDeg(fv);
    else if (!strcmp(key, kTwkHeadLook))    Sit_SetHeadLook(iv != 0);
    else if (!strcmp(key, kTwkSitKnock))    Sit_SetBoardKnockdown(iv != 0);
    else if (!strcmp(key, kTwkRadial))      Radial_SetEnabled(iv != 0);
    else if (!strcmp(key, kTwkRadialLeft))  Radial_SetLeftStick(iv != 0);
    else if (!strcmp(key, kTwkArmLoose))   BodyFeel_SetArmLoosePct(fv);
    else if (!strcmp(key, kTwkArmHold))    BodyFeel_SetArmHoldPct(fv);
    else if (!strcmp(key, kTwkArmDamp))    BodyFeel_SetArmDampPct(fv);
    else if (!strcmp(key, kTwkArmInert))   BodyFeel_SetArmInertiaPct(fv);
    else if (!strcmp(key, kTwkArmSpread))  BodyFeel_SetArmSpread(fv);
    else if (!strcmp(key, kTwkArmLand))    BodyFeel_SetArmLandDrop(fv);
    else if (!strcmp(key, kTwkTorso))      BodyFeel_SetTorsoEnabled(iv != 0);
    else if (!strcmp(key, kTwkTorsoLoose)) BodyFeel_SetTorsoLoosePct(fv);
    else if (!strcmp(key, kTwkTorsoHold))  BodyFeel_SetTorsoHoldPct(fv);
    else if (!strcmp(key, kTwkTorsoDamp))  BodyFeel_SetTorsoDampPct(fv);
    else if (!strcmp(key, kTwkTorsoLean))  BodyFeel_SetTorsoLeanPct(fv);
    else if (!strcmp(key, kTwkHeadLoose))  BodyFeel_SetHeadLoosePct(fv);
    else if (!strcmp(key, kTwkHeadLag))    BodyFeel_SetHeadLagPct(fv);
}
// ...and what it is set to RIGHT NOW, so a row opens showing the truth instead of a default.
static int pageGet(const char* key, int* oi, float* of, void*) {
    if (!key) return 0;
    if (pageGetSitCam(key, oi, of)) return 1;
    if (pageGetPop(key, oi, of)) return 1;
    if      (!strcmp(key, kTwkScoop))  { *oi = ScoopSpeed_Enabled()  ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkCatch))  { *oi = CatchTweaks_Enabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkRunOut)) { *oi = RunOut_Enabled()      ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkDrop))   { *of = RunOut_MaxDropCm();           return 1; }
    else if (!strcmp(key, kTwkVelMin)) { *of = ScoopSpeed_VelMin() / 10.0f;  return 1; }
    else if (!strcmp(key, kTwkVelMax)) { *of = ScoopSpeed_VelMax() / 10.0f;  return 1; }
    else if (!strcmp(key, kTwkCatchX)) { *of = CatchTweaks_ManualTolDeg();   return 1; }
    else if (!strcmp(key, kTwkOverBail)) { *of = CatchTweaks_OverBailDeg();  return 1; }
    else if (!strcmp(key, kTwkShoveFix))  { *oi = CatchTweaks_ShoveFixes() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkDsZone)) { *of = CatchTweaks_DarkslideZoneDeg(); return 1; }
    else if (!strcmp(key, kTwkSndVol))   { *of = CatchSound_VolumePct();       return 1; }
    else if (!strcmp(key, kTwkLevel))    { *oi = CatchLevel_Enabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkLevelMs))  { *of = CatchLevel_ResponseMs();      return 1; }
    else if (!strcmp(key, kTwkClickCat)) { *oi = CatchTweaks_ClickToCatch() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkGPitch))    { *oi = GrindPop_PitchEnabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkGPitchAmt)) { *of = GrindPop_PitchScale();           return 1; }
    else if (!strcmp(key, kTwkGSwing))    { *oi = GrindPop_SwingEnabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkGSwingAmt)) { *of = GrindPop_SwingBlend();           return 1; }
    else if (!strcmp(key, kTwkGRock))     { *oi = GrindRock_Enabled() ? 1 : 0;     return 1; }
    else if (!strcmp(key, kTwkGRockDeg))  { *of = GrindRock_MaxDeg();              return 1; }
    else if (!strcmp(key, kTwkGRockCrv))  { *of = GrindRock_Softness();            return 1; }
    else if (!strcmp(key, kTwkGRockSway)) { *of = GrindRock_SwayDeg();             return 1; }
    else if (!strcmp(key, kTwkGLean))     { *oi = GrindLean_Enabled() ? 1 : 0;     return 1; }
    else if (!strcmp(key, kTwkGLeanAmt))  { *of = GrindLean_Strength();            return 1; }
    else if (!strcmp(key, kTwkGLeanRoll)) { *of = GrindLean_RollPct();             return 1; }
    else if (!strcmp(key, kTwkGLeanGive)) { *of = GrindLean_TruckGive();           return 1; }
    else if (!strcmp(key, kTwkGLeanFric)) { *of = GrindLean_Friction();            return 1; }
    else if (!strcmp(key, kTwkPitch))     { *oi = PitchRange_Enabled() ? 1 : 0;    return 1; }
    else if (!strcmp(key, kTwkPitchAmt))  { *of = PitchRange_MaxAngleDeg();        return 1; }
    else if (!strcmp(key, kTwkFlip))      { *oi = FlipSpeed_Enabled() ? 1 : 0;     return 1; }
    else if (!strcmp(key, kTwkFlipMin))   { *of = FlipSpeed_VelMin();              return 1; }
    else if (!strcmp(key, kTwkFlipMax))   { *of = FlipSpeed_VelMax();              return 1; }
    else if (!strcmp(key, kTwkSteer))     { *oi = FootSteer_Enabled() ? 1 : 0;     return 1; }
    else if (!strcmp(key, kTwkSteerCmF))  { *of = FootSteer_ReachCm(0);            return 1; }
    else if (!strcmp(key, kTwkSteerCmB))  { *of = FootSteer_ReachCm(1);            return 1; }
    else if (!strcmp(key, kTwkSteerMsF))  { *of = FootSteer_ResponseMs(0);         return 1; }
    else if (!strcmp(key, kTwkSteerMsB))  { *of = FootSteer_ResponseMs(1);         return 1; }
    else if (!strcmp(key, kTwkSteerAxX))  { *of = FootSteer_AxisX();              return 1; }
    else if (!strcmp(key, kTwkSteerAxY))  { *of = FootSteer_AxisY();              return 1; }
    else if (!strcmp(key, kTwkSteerTwF))  { *of = FootSteer_TwistDeg(0);          return 1; }
    else if (!strcmp(key, kTwkSteerTwB))  { *of = FootSteer_TwistDeg(1);          return 1; }
    else if (!strcmp(key, kTwkSteerTwA))  { *of = FootSteer_TwistAxis();          return 1; }
    else if (!strcmp(key, kTwkCloth))     { *oi = ClothSim_Enabled() ? 1 : 0;    return 1; }
    else if (!strcmp(key, kTwkClothMove)) { *of = ClothSim_TravelCm();            return 1; }
    else if (!strcmp(key, kTwkClothHem))  { *of = ClothSim_HemPushMm();           return 1; }
    else if (!strcmp(key, kTwkClothHemUp)) { *of = ClothSim_HemPushBandPct();     return 1; }
    else if (!strcmp(key, kTwkClothCuff)) { *of = ClothSim_CuffGripPct();         return 1; }
    else if (!strcmp(key, kTwkClothSpike)) { *of = ClothSim_SpikePasses();        return 1; }
    else if (!strcmp(key, kTwkClothSettle)) { *of = ClothSim_SettleTime();        return 1; }
    else if (!strcmp(key, kTwkCamFollow))    { *oi = CameraHeight_FollowEnabled()      ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkCamPitchDrop)) { *oi = CameraHeight_PitchOnDropEnabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkCamPitch))  { *of = CameraHeight_PitchDeg();            return 1; }
    else if (!strcmp(key, kTwkCamFp))     { *oi = CamFp_Enabled() ? 1 : 0;            return 1; }
    else if (!strcmp(key, kTwkCamAim))      { *oi = CameraHeight_AimOn() ? 1 : 0;       return 1; }
    else if (!strcmp(key, kTwkCamAimIn))    { *of = CameraHeight_AimIn();               return 1; }
    else if (!strcmp(key, kTwkCamAimSide))  { *of = CameraHeight_AimSide();             return 1; }
    else if (!strcmp(key, kTwkCamAimUp))    { *of = CameraHeight_AimUp();               return 1; }
    else if (!strcmp(key, kTwkCamAimZoom))  { *of = CameraHeight_AimZoom();             return 1; }
    else if (!strcmp(key, kTwkCamFootDist)) { *of = CameraHeight_FootDist();            return 1; }
    else if (!strcmp(key, kTwkCamFootUp))   { *of = CameraHeight_FootUp();              return 1; }
    else if (!strcmp(key, kTwkCamFootSide)) { *of = CameraHeight_FootSide();            return 1; }
    else if (!strcmp(key, kTwkCamFootFov))  { *of = CameraHeight_FootFov();             return 1; }
    else if (!strcmp(key, kTwkCamFootTilt)) { *of = CameraHeight_FootTilt();            return 1; }
    else if (!strcmp(key, kTwkBone))      { *of = CatchTweaks_BoneScalePct();          return 1; }
    else if (!strcmp(key, kTwkBoneX))     { *of = CatchTweaks_BoneAdd(0);              return 1; }
    else if (!strcmp(key, kTwkBoneY))     { *of = CatchTweaks_BoneAdd(1);              return 1; }
    else if (!strcmp(key, kTwkBoneZ))     { *of = CatchTweaks_BoneAdd(2);              return 1; }
    else if (!strcmp(key, kTwkBodyFeel))  { *oi = BodyFeel_Enabled() ? 1 : 0;          return 1; }
    else if (!strcmp(key, kTwkBodyAmt))   { *of = BodyFeel_AmountPct();                return 1; }
    else if (!strcmp(key, kTwkBrace))     { *oi = BodyFeel_BraceEnabled() ? 1 : 0;     return 1; }
    else if (!strcmp(key, kTwkArmPow))    { *of = BodyFeel_ArmPct();                   return 1; }
    else if (!strcmp(key, kTwkFallPow))   { *of = BodyFeel_FallPct();                  return 1; }
    else if (!strcmp(key, kTwkReachPow))  { *of = BodyFeel_ReachPct();                 return 1; }
    else if (!strcmp(key, kTwkCarryPow))  { *of = BodyFeel_CarryPct();                 return 1; }
    else if (!strcmp(key, kTwkFlailLen))  { *of = BodyFeel_FlailMs();                  return 1; }
    else if (!strcmp(key, kTwkFlailDel))  { *of = BodyFeel_FlailDelayMs();             return 1; }
    else if (!strcmp(key, kTwkFlailPow))  { *of = BodyFeel_FlailPct();                 return 1; }
    else if (!strcmp(key, kTwkGrabLen))   { *of = BodyFeel_GrabMs();                   return 1; }
    else if (!strcmp(key, kTwkGrabDel))   { *of = BodyFeel_GrabDelayMs();              return 1; }
    else if (!strcmp(key, kTwkGrabPow))   { *of = BodyFeel_GrabPct();                  return 1; }
    else if (!strcmp(key, kTwkRenderScale)) { *of = Upscale_RenderScalePct();         return 1; }
    else if (!strcmp(key, kTwkFsr))         { *oi = UpscaleFsr_Enabled() ? 1 : 0;      return 1; }
    else if (!strcmp(key, kTwkFsrSharp))    { *of = UpscaleFsr_SharpnessPct();         return 1; }
    else if (!strcmp(key, kTwkFsr4))        { *oi = UpscaleFsr_PreferFsr4() ? 1 : 0;   return 1; }
    else if (!strcmp(key, kTwkDetTex))      { *of = (float)MaxDetail_Textures();      return 1; }
    else if (!strcmp(key, kTwkDetShadow))   { *of = (float)MaxDetail_Shadows();       return 1; }
    else if (!strcmp(key, kTwkDetDist))     { *of = (float)MaxDetail_Distance();      return 1; }
    else if (!strcmp(key, kTwkDetRefl))     { *of = (float)MaxDetail_Reflections();   return 1; }
    else if (!strcmp(key, kTwkDetFog))      { *of = (float)MaxDetail_Fog();           return 1; }
    else if (!strcmp(key, kTwkSit))         { *oi = Sit_Enabled() ? 1 : 0;              return 1; }
    else if (!strcmp(key, kTwkSitFloor))    { *oi = Sit_FloorEnabled() ? 1 : 0;         return 1; }
    else if (!strcmp(key, kTwkSitMaxLedge)) { *of = Sit_MaxLedgeCm();                   return 1; }
    else if (!strcmp(key, kTwkSitReach))    { *of = Sit_ReachCm();                      return 1; }
    else if (!strcmp(key, kTwkSitLean))     { *of = Sit_LeanDeg();                      return 1; }
    else if (!strcmp(key, kTwkHeadLook))    { *oi = Sit_HeadLook() ? 1 : 0;             return 1; }
    else if (!strcmp(key, kTwkSitKnock))    { *oi = Sit_BoardKnockdown() ? 1 : 0;       return 1; }
    else if (!strcmp(key, kTwkRadial))      { *oi = Radial_Enabled() ? 1 : 0;           return 1; }
    else if (!strcmp(key, kTwkRadialLeft))  { *oi = Radial_LeftStick() ? 1 : 0;          return 1; }
    else if (!strcmp(key, kTwkArmLoose))   { *of = BodyFeel_ArmLoosePct();    return 1; }
    else if (!strcmp(key, kTwkArmHold))    { *of = BodyFeel_ArmHoldPct();     return 1; }
    else if (!strcmp(key, kTwkArmDamp))    { *of = BodyFeel_ArmDampPct();     return 1; }
    else if (!strcmp(key, kTwkArmInert))   { *of = BodyFeel_ArmInertiaPct();  return 1; }
    else if (!strcmp(key, kTwkArmSpread))  { *of = BodyFeel_ArmSpread();      return 1; }
    else if (!strcmp(key, kTwkArmLand))    { *of = BodyFeel_ArmLandDrop();    return 1; }
    else if (!strcmp(key, kTwkTorso))      { *oi = BodyFeel_TorsoEnabled() ? 1 : 0; return 1; }
    else if (!strcmp(key, kTwkTorsoLoose)) { *of = BodyFeel_TorsoLoosePct();  return 1; }
    else if (!strcmp(key, kTwkTorsoHold))  { *of = BodyFeel_TorsoHoldPct();   return 1; }
    else if (!strcmp(key, kTwkTorsoDamp))  { *of = BodyFeel_TorsoDampPct();   return 1; }
    else if (!strcmp(key, kTwkTorsoLean))  { *of = BodyFeel_TorsoLeanPct();   return 1; }
    else if (!strcmp(key, kTwkHeadLoose))  { *of = BodyFeel_HeadLoosePct();   return 1; }
    else if (!strcmp(key, kTwkHeadLag))    { *of = BodyFeel_HeadLagPct();     return 1; }
    return 0;
}
// Every slider's units are chosen so its INTEGER readout is meaningful -- the pause menu's progress
// row prints "%d" (cm, deg/s, deg, percent), unlike the F1 sliders which can format floats.
// The page is SPLIT into categories rather than run as one long list. A guest page does not scroll:
// the engine's scroll math reads the real page's own definitions array, not the one we hand the row
// builder, so a list longer than its ~14-row window is simply cut off at the bottom. Categories cost
// one registration each, keep every page readable at a glance, and grow indefinitely.
static const OmpPageItem2 kTwkRootItems[] = {
    { OMP_ITEM_PAGE, "Pop control",    "Pop control",     "Crouch to any depth and pop from it -- deeper means higher" },
    { OMP_ITEM_PAGE, "Board & tricks", "Board & tricks",  "Scoop and flip speed, board pitch control, decoupling, carving" },
    { OMP_ITEM_PAGE, "Catch & bail",   "Catch & bail",    "Catch window, catch sound, running out of a bail" },
    { OMP_ITEM_PAGE, "Grinds",         "Grinds",          "Pitch control and pop swing coming out of a grind" },
    { OMP_ITEM_PAGE, "Feet",           "Feet",            "Move your feet with the sticks while you are in the air" },
    { OMP_ITEM_PAGE, "Camera",         "Camera",          "Make the camera's height follow your skater everywhere" },
    { OMP_ITEM_PAGE, "Clothing",       "Clothing",        "Cloth physics on your shirt and trousers" },
    { OMP_ITEM_PAGE, "Physical animation", "Physical animation", "The reactive body and ragdoll bails: bracing, grabbing what hurt, the landing flail" },
    { OMP_ITEM_PAGE, "Graphics",       "Graphics",        "Upscaling, and quality past the end of the game's own sliders" },
    { OMP_ITEM_PAGE, "Style settings", "Style settings", "How your arms, torso and head carry while riding. Needs Reactive body on." },
    { OMP_ITEM_PAGE, "Sitting",        "Sitting",         "Sit on a ledge or the ground while off the board" },
    // Kept on the front page deliberately: it resets EVERY Session Tweaks setting, not one category.
    // Held, like the game's Exit to desktop (step < 0 = the same hold length): a stray press on the
    // last row of the front page must not wipe every setting.
    { OMP_ITEM_ACTION, kTwkReset,  "Reset to defaults",   "Hold to restore every Session Tweaks setting to its shipped value",
      nullptr, nullptr, 0.0f, 0.0f, -1.0f },
};
static const OmpPageItem2 kTwkBoardItems[] = {
    { OMP_ITEM_TOGGLE, kTwkScoop,  "Scoop speed fix",         "Stick speed drives how fast the board scoops" },
    // Shown in TENS of deg/s only here: the pause menu's value field clips at four digits, and this
    // range runs to 3000. The F1 menu and the ini keep real deg/s -- only the display is scaled.
    { OMP_ITEM_SLIDER, kTwkVelMin, "  Slowest at (x10 deg/s)", "Stick speed that gives the slowest scoop",
      nullptr, nullptr, 5.0f, 150.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkVelMax, "  Fastest at (x10 deg/s)", "Stick speed that gives the fastest scoop",
      nullptr, nullptr, 20.0f, 300.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkFlip,    "Flip speed from the flick", "How fast you flick sets how fast the board flips" },
    // These bounds MUST cover the shipped defaults (150 / 500), and every value here has to stay
    // UNDER 1000 -- the pause menu's value field clips at four digits.
    { OMP_ITEM_SLIDER, kTwkFlipMin, "  Slowest flip at",      "Flick speed that gives the slowest flip",
      nullptr, nullptr, 20.0f, 400.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkFlipMax, "  Fastest flip at",      "Flick speed that gives the fastest flip",
      nullptr, nullptr, 50.0f, 800.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkPitch,    "Wider board pitch control", "Spreads board pitch over the whole flick instead of its first third" },
    { OMP_ITEM_SLIDER, kTwkPitchAmt, "  Pitch spread (deg)",  "65 = stock; higher means full pitch needs a bigger flick",
      nullptr, nullptr, 65.0f, 89.0f, 1.0f },
    { OMP_ITEM_TOGGLE, kTwkDecouple,  "Decouple board and body", "Spinning your body in the air no longer turns a flipping board: a 180 flip needs the shove too" },
    { OMP_ITEM_TOGGLE, kTwkCarve,     "Carve turning",          "Your lean builds into the turn with weight and flows back out, instead of snapping to the trigger" },
    { OMP_ITEM_SLIDER, kTwkCarveLean, "  Lean-in time (ms)",     "How long it takes to lean all the way into a turn",
      nullptr, nullptr, 60.0f, 1200.0f, 20.0f },
    { OMP_ITEM_SLIDER, kTwkCarveCurv, "  Trigger curve (%)",     "100 = as pulled; higher = gentle at first, and the end of the pull tightens the carve",
      nullptr, nullptr, 100.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkCarveFlow, "  Flow (%)",              "Lower swings through more when you let off the trigger; 100 and up settles without it",
      nullptr, nullptr, 30.0f, 150.0f, 5.0f },
};
static const OmpPageItem2 kTwkCatchItems[] = {
    { OMP_ITEM_TOGGLE, kTwkCatch,  "Wider manual catch",      "Widens the catch window while Catch Mode is manual" },
    { OMP_ITEM_SLIDER, kTwkCatchX, "  Catch window (deg)",    "deck this far from flat at the press still catches; past it you bail (game: 120)",
      nullptr, nullptr, 30.0f, 180.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkOverBail, "  Over-rotation bail (deg)", "Bail if the board is caught after it rotates past this angle from flat; 0 = the catch window rules both sides",
      nullptr, nullptr, 0.0f, 180.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkDsZone, "  Dark slide zone (deg)", "How far from grip-down a dark slide is still reserved",
      nullptr, nullptr, 10.0f, 170.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkClickCat, "Click a stick to catch", "Press a stick instead of flicking; that foot catches. Only while you are on the board" },
    { OMP_ITEM_TOGGLE, kTwkLevel,   "Auto leveling on catch", "Eases the board flat when it hits your foot" },
    { OMP_ITEM_SLIDER, kTwkLevelMs, "  Ease speed (ms)",      "How fast that ease runs; higher is slower and more visible",
      nullptr, nullptr, 20.0f, 200.0f, 5.0f },
    { OMP_ITEM_TOGGLE, kTwkShoveFix,  "Shove over/under rotate", "Catch a shove that has not finished turning, or has turned too far" },
    { OMP_ITEM_SLIDER, kTwkSndVol,  "Catch sound (%)",        "Our replay-recorded catch sound; 100 = the cue's authored level",
      nullptr, nullptr, 50.0f, 300.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkRunOut, "Run out instead of bail", "Low missed tricks run out on foot (needs manual Catch Mode)" },
    { OMP_ITEM_SLIDER, kTwkDrop,   "  Real bail if drop over (cm)", "Above this drop a missed trick still bails",
      nullptr, nullptr, 50.0f, 600.0f, 25.0f },
    // Bug fixes have no row -- always on, ini kill-switch only, like CatchUnstick and CatchPlantFix:
    // CatchStopsFlip (catch ends the flip), CatchAnyRevolution (foot always attaches),
    // CatchFootLevelsBoard (over-rotation leveling). Twelve rows; the window is thirteen.
};
static const OmpPageItem2 kTwkGrindItems[] = {
    { OMP_ITEM_TOGGLE, kTwkGPitch,    "Pitch control out of grinds", "Board Control pitch works coming off a grind (set Board Control Mode to manual)" },
    { OMP_ITEM_SLIDER, kTwkGPitchAmt, "  Pitch amount (%)",   "How much of your input reaches the board out of a grind",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkGSwing,    "Pop swing out of grinds",   "The board drops its tail before popping out of a grind" },
    { OMP_ITEM_SLIDER, kTwkGSwingAmt, "  Swing amount (%)",   "100 = the trick's full pop swing",
      nullptr, nullptr, 0.0f, 100.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkGRock,     "Boardslide rocking",  "On a boardslide, ease off one stick and that end of the board rises" },
    { OMP_ITEM_SLIDER, kTwkGRockDeg,  "  Tilt strength",     "How far easing a stick tips the board at a full ease (4 = 45 degrees, the most)",
      nullptr, nullptr, 0.0f, 4.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkGRockCrv,  "  Softness",          "0 = linear. Higher = a slight ease barely tips the board and the lean builds toward a full release",
      nullptr, nullptr, 0.0f, 20.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkGRockSway, "  Natural rock (deg)", "The board teeters as a boardslide starts, then sways as you balance; 0 = none",
      nullptr, nullptr, 0.0f, 10.0f, 1.0f },
    { OMP_ITEM_TOGGLE, kTwkGLean,     "Grind lean", "Push the held stick a little to the side to lean your weight; on two-stick grinds push both sticks the same way" },
    { OMP_ITEM_SLIDER, kTwkGLeanAmt,  "  Lean strength (%)",  "100 = as far as the game leans you when carving",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkGLeanRoll, "  Board roll (%)",     "Extra roll at a full push, past your trucks' own max (looser trucks roll further); 0 = body only",
      nullptr, nullptr, 0.0f, 400.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkGLeanGive, "  Truck give (%)",     "The grinding truck loosens as you lean so the deck rolls over it (wheel bite); your tightness returns after",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkGLeanFric, "  Grind friction (%)", "Ledges: lean into it to dig in and slow down, away to ride light. Rails: leaning either way slows you",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
};
static const OmpPageItem2 kTwkFeetItems[] = {
    { OMP_ITEM_TOGGLE, kTwkSteer,    "Mid-trick foot control", "The sticks move your feet in the air; fast flicks are still the catch" },
    // Per foot: front = the leading foot, back = the trailing one, following goofy and switch.
    { OMP_ITEM_SLIDER, kTwkSteerCmF, "  Front foot reach (cm)", "How far a fully pushed stick moves the leading foot. Past the leg's reach the foot stops travelling and buzzes",
      nullptr, nullptr, 2.0f, 80.0f, 2.0f },
    { OMP_ITEM_SLIDER, kTwkSteerCmB, "  Back foot reach (cm)",  "How far a fully pushed stick moves the trailing foot. Past the leg's reach the foot stops travelling and buzzes",
      nullptr, nullptr, 2.0f, 80.0f, 2.0f },
    // Lower is quicker AND closer to a flick, so these sliders are the discriminator: they decide
    // whether a catch flick can drag that foot before the veto catches it.
    { OMP_ITEM_SLIDER, kTwkSteerMsF, "  Front foot response (ms)", "Stick to full reach for the leading foot; lower is quicker but closer to a flick",
      nullptr, nullptr, 100.0f, 800.0f, 25.0f },
    { OMP_ITEM_SLIDER, kTwkSteerMsB, "  Back foot response (ms)",  "Stick to full reach for the trailing foot; lower is quicker but closer to a flick",
      nullptr, nullptr, 100.0f, 800.0f, 25.0f },
    // The three axis-mapping sliders stay in F1 and the ini only: they are dialled in once and then
    // never touched, and the page has no room for rows nobody adjusts.
    { OMP_ITEM_SLIDER, kTwkSteerTwF, "  Front foot twist (deg)", "Push up and the leading toe swings forward, pull back and it swings back; 0 = move only",
      nullptr, nullptr, 0.0f, 20.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkSteerTwB, "  Back foot twist (deg)",  "Push up and the trailing toe swings forward, pull back and it swings back; 0 = move only",
      nullptr, nullptr, 0.0f, 20.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkBone,     "Boned ollie (%)",      "The game's own bone: 100 is stock, 0 removes it, higher shoves the board further",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkBoneX,    "  Bone add X (cm)",    "Added on top of the scaled bone",
      nullptr, nullptr, -100.0f, 100.0f, 2.0f },
    { OMP_ITEM_SLIDER, kTwkBoneY,    "  Bone add Y (cm)",    "Added on top of the scaled bone",
      nullptr, nullptr, -100.0f, 100.0f, 2.0f },
    { OMP_ITEM_SLIDER, kTwkBoneZ,    "  Bone add Z (cm)",    "Added on top of the scaled bone -- raise whichever axis lifts the deck",
      nullptr, nullptr, -100.0f, 100.0f, 2.0f },
};
static const OmpPageItem2 kTwkClothItems[] = {
    { OMP_ITEM_TOGGLE, kTwkCloth,     "Cloth physics",        "Your shirt and trousers move instead of being painted on" },
    { OMP_ITEM_SLIDER, kTwkClothMove, "  Movement (cm)",      "How far the loose part of a garment may swing from the body",
      nullptr, nullptr, 1.0f, 15.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkClothCuff, "  Cuff tightness (%)", "How firmly trouser cuffs are held to the ankle; higher shows less gap",
      nullptr, nullptr, 50.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkClothHem,  "  Shirt hem lift (mm)","Holds a shirt's bottom edge clear of your trousers instead of clipping through",
      nullptr, nullptr, 0.0f, 30.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkClothHemUp,"  Hem lift reach (%)", "How far up the shirt the lift reaches. Low only lifts the bottom edge; higher flares more of the garment",
      nullptr, nullptr, 10.0f, 80.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkClothSpike,"  Spike guard passes", "How hard cloth is held in line with its neighbours -- stops points poking out at the elbows. More = firmer, 0 = off",
      nullptr, nullptr, 0.0f, 30.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkClothSettle,"  Settle time (s)",   "A held pose settles onto the garment's own shape; only movement shows. Lower = sooner, 0 = off",
      nullptr, nullptr, 0.0f, 1.5f, 0.05f },
};
static const OmpPageItem2 kTwkPhysItems[] = {
    { OMP_ITEM_TOGGLE, kTwkBodyFeel, "Reactive body",
      "The body braces at speed, loosens in the air, coils into the crouch and absorbs landings" },
    { OMP_ITEM_SLIDER, kTwkBodyAmt,  "  Body reactivity (%)",
      "Master strength for everything on this page; 0 = stock stiffness everywhere",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkArmPow,   "  Arm reactivity (%)",
      "Scales the arm forces on the Style settings page (spread, landing drop, inertia); they ship at 0",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkBrace,    "Bail reactions",
      "Ragdolls brace the fall, grab what hurt and flail on landing instead of going limp" },
    { OMP_ITEM_SLIDER, kTwkFallPow,  "  Fall weight (%)",
      "Extra downward pull on the falling ragdoll; 0 = the game's own gravity only",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkReachPow, "  Mid-air reach (%)",
      "Arms thrown toward the landing while still in the air",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkCarryPow, "  Momentum keep (%)",
      "How much pre-bail speed the ragdoll holds through the fall; 0 leaves whatever the game gives",
      nullptr, nullptr, 0.0f, 150.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkFlailDel, "  Flail delay (ms)",
      "How long after the bail starts the legs begin kicking -- in the air, before landing",
      nullptr, nullptr, 0.0f, 2000.0f, 50.0f },
    { OMP_ITEM_SLIDER, kTwkFlailLen, "  Flail time (ms)",
      "How long the legs pedal after touching down before settling into the curl",
      nullptr, nullptr, 0.0f, 4000.0f, 100.0f },
    { OMP_ITEM_SLIDER, kTwkFlailPow, "  Flail strength (%)",
      "How hard the legs kick during the flail",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkGrabDel,  "  Reaction delay (ms)",
      "Beat after touching down before the grab, curl and flail start -- room for the natural scorpion flop",
      nullptr, nullptr, 0.0f, 2000.0f, 50.0f },
    { OMP_ITEM_SLIDER, kTwkGrabLen,  "  Grab time (ms)",
      "How long the hands keep clutching the part that hit the ground",
      nullptr, nullptr, 500.0f, 9900.0f, 250.0f },
    { OMP_ITEM_SLIDER, kTwkGrabPow,  "  Grab strength (%)",
      "How hard the hands reach for the hurt",
      nullptr, nullptr, 0.0f, 300.0f, 10.0f },
};
static const OmpPageItem2 kTwkPhys2Items[] = {
    { OMP_ITEM_SLIDER, kTwkArmLoose,   "Arm looseness (%)",
      "How much of each arm is physics while riding; higher shows more swing and lag",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkArmHold,    "Arm hold (%)",
      "Muscle tone holding the arm to the animation; 100 is stock, lower swings and lags more",
      nullptr, nullptr, 5.0f, 200.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkArmDamp,    "Arm damping (%)",
      "How quickly an arm swing settles; raise it if the arms wobble, lower it for more follow-through",
      nullptr, nullptr, 20.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkArmInert,   "Arm inertia (%)",
      "How hard the arms lag a carve, a brake or a landing, on top of what the tone lets through",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkArmSpread,  "Air and rail spread",
      "How far the arms spread up and out for balance in the air and on rails",
      nullptr, nullptr, 0.0f, 2000.0f, 100.0f },
    { OMP_ITEM_SLIDER, kTwkArmLand,    "Landing arm drop",
      "How hard the arms drop when you land; scales with the size of the landing",
      nullptr, nullptr, 0.0f, 2000.0f, 100.0f },
    { OMP_ITEM_TOGGLE, kTwkTorso,      "Torso and head tone",
      "The chest leans into carves and compresses on landings and the head lags; the legs are never touched" },
    { OMP_ITEM_SLIDER, kTwkTorsoLoose, "  Torso looseness (%)",
      "How much of the torso is physics when the game blends it; higher shows more lean",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkTorsoHold,  "  Torso hold (%)",
      "Muscle tone holding the spine to the animation; 100 is stock, lower leans more",
      nullptr, nullptr, 5.0f, 200.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkTorsoDamp,  "  Torso damping (%)",
      "How quickly a lean settles; raise it if the torso wobbles",
      nullptr, nullptr, 20.0f, 300.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkTorsoLean,  "  Torso lean (%)",
      "How hard the chest leans against a carve, a brake or a landing",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkHeadLoose,  "  Head looseness (%)",
      "How much of the head and neck is physics; keep it under the torso's or it bobbles",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkHeadLag,    "  Head lag (%)",
      "How much the head lags an acceleration",
      nullptr, nullptr, 0.0f, 200.0f, 10.0f },
};
// ONE graphics page. The upscaler and its own settings first, then the detail levels, which is the
// order they are decided in. Temporal upsampling used to be a row of its own; it is not a choice --
// it is what makes rendering below native produce a full-resolution image -- so it follows the
// upscaler now and cannot be left in the wrong position.
static const OmpPageItem2 kTwkGfxItems[] = {
    { OMP_ITEM_TOGGLE, kTwkFsr,         "FSR upscaling",
      "AMD FidelityFX Super Resolution in place of the engine's upsampler: FSR 4 on RDNA4 cards, FSR 3.1 elsewhere" },
    { OMP_ITEM_SLIDER, kTwkRenderScale, "  Render scale (%)",
      "Internal render resolution; 100 is native. Lower is faster and FSR fills in the rest",
      nullptr, nullptr, 50.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkFsrSharp,    "  FSR sharpness (%)",
      "Sharpening after the upscale; FSR 4 is soft by design, raise this if edges look smooth",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
    { OMP_ITEM_TOGGLE, kTwkFsr4,        "  Prefer FSR 4",
      "Use the FSR 4 provider when the GPU and driver offer it; off forces FSR 3.1" },
    { OMP_ITEM_SLIDER, kTwkDetTex,      "Texture sharpness",
      "Anisotropic filtering and the streaming pool: ground textures stay sharp along the camera instead of blurring. Costs video memory, not frames",
      nullptr, nullptr, 0.0f, 3.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetShadow,   "Shadows",
      "Higher shadow resolution, more cascades, further out, and small objects cast too. Costs some frames",
      nullptr, nullptr, 0.0f, 3.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetDist,     "Draw distance (%)",
      "How far detail is kept before it drops to a lower model or vanishes. 100 is the game's own. The most expensive setting here",
      nullptr, nullptr, 100.0f, 400.0f, 25.0f },
    { OMP_ITEM_SLIDER, kTwkDetRefl,     "Reflections",
      "Sharper, fuller-resolution screen space reflections on wet ground and polished concrete",
      nullptr, nullptr, 0.0f, 2.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetFog,      "Volumetric fog",
      "A finer fog grid: light shafts get an edge instead of a staircase. Costs memory",
      nullptr, nullptr, 0.0f, 2.0f, 1.0f },
    { OMP_ITEM_ACTION, kTwkDetMax,      "Detail settings to maximum",
      "Every detail setting above to its highest, draw distance to 250%" },
};
// THE SAME PAGE ON A DIRECTX 11 LAUNCH, with the four FSR rows replaced by one that says why they are
// not there. The seam has no "greyed out" flag for an injected row -- greying is done on the WIDGET,
// which only the host's own pages reach -- so the honest equivalent is to not offer a control that
// cannot work and to say so in its place. The render scale stays: it is a console variable, it works
// on either renderer, and temporal upsampling follows it now.
static const OmpPageItem2 kTwkGfxItemsDx11[] = {
    { OMP_ITEM_ACTION, kTwkFsrNA,       "FSR upscaling needs DirectX 12",
      "The game is running DirectX 11. Remove -dx11 from the launch options to use FSR" },
    { OMP_ITEM_SLIDER, kTwkRenderScale, "Render scale (%)",
      "Internal render resolution; 100 is native. Lower is faster and the engine's own temporal upsampler fills in the rest",
      nullptr, nullptr, 50.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkDetTex,      "Texture sharpness",
      "Anisotropic filtering and the streaming pool: ground textures stay sharp along the camera instead of blurring. Costs video memory, not frames",
      nullptr, nullptr, 0.0f, 3.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetShadow,   "Shadows",
      "Higher shadow resolution, more cascades, further out, and small objects cast too. Costs some frames",
      nullptr, nullptr, 0.0f, 3.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetDist,     "Draw distance (%)",
      "How far detail is kept before it drops to a lower model or vanishes. 100 is the game's own. The most expensive setting here",
      nullptr, nullptr, 100.0f, 400.0f, 25.0f },
    { OMP_ITEM_SLIDER, kTwkDetRefl,     "Reflections",
      "Sharper, fuller-resolution screen space reflections on wet ground and polished concrete",
      nullptr, nullptr, 0.0f, 2.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkDetFog,      "Volumetric fog",
      "A finer fog grid: light shafts get an edge instead of a staircase. Costs memory",
      nullptr, nullptr, 0.0f, 2.0f, 1.0f },
    { OMP_ITEM_ACTION, kTwkDetMax,      "Detail settings to maximum",
      "Every detail setting above to its highest, draw distance to 250%" },
};
static const OmpPageItem2 kTwkSitItems[] = {
    { OMP_ITEM_TOGGLE, kTwkSit,         "Sit down",
      "Off the board, press B to sit on the edge of the ledge you are facing or standing at; press it again to stand" },
    { OMP_ITEM_TOGGLE, kTwkSitFloor,    "  Sit on the ground",
      "When there is nothing to sit on, sit down where you stand" },
    { OMP_ITEM_SLIDER, kTwkSitMaxLedge, "  Tallest ledge (cm)",
      "Ledges taller than this are walls, not seats",
      nullptr, nullptr, 30.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkSitReach,    "  Reach (cm)",
      "How far ahead a ledge is looked for",
      nullptr, nullptr, 40.0f, 200.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkSitLean,     "  Torso lean (deg)",
      "Extra lean while seated: positive leans forward, negative back",
      nullptr, nullptr, -25.0f, 25.0f, 1.0f },
    { OMP_ITEM_TOGGLE, kTwkSitKnock,    "Thrown boards knock you over",
      "Someone else's board hitting you bails you. Off: you still hear it and it bounces off you, but you stay on your feet" },
    { OMP_ITEM_TOGGLE, kTwkHeadLook,    "Head follows the camera",
      "Off the board, the head turns to look where the camera looks -- as far as a neck goes, then it holds, then it comes back" },
    { OMP_ITEM_TOGGLE, kTwkRadial,      "Radial menu",
      "Off the board, click a stick for a wheel of things to do: point with the right stick, A to pick, B to go back. You can keep walking" },
    { OMP_ITEM_TOGGLE, kTwkRadialLeft,  "Radial on the left stick",
      "Open the wheel by clicking the LEFT stick instead of the right. The right stick still points at the entries",
      "Right stick", "Left stick" },
};
static const OmpPageItem2 kTwkPopItems[] = {
    { OMP_ITEM_TOGGLE, kTwkPop,       "Pop control scheme",
      "Crouch on one stick and pop with the other: how deep you "
      "go is how high you pop. Mirrored for nollie and switch." },
    { OMP_ITEM_SLIDER, kTwkPopWin,    "  Trick window (ms)",
      "How long after the pop your trick flick may arrive. Longer is more forgiving; running out "
      "pops a plain ollie",
      nullptr, nullptr, 60.0f, 600.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkPopGate,   "  Crouch starts at (%)",
      "How far the stick travels before you start crouching. Everything past this point is pop height",
      nullptr, nullptr, 20.0f, 80.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkPopVisLo,  "  Shallowest crouch",
      "How low the character sits the moment the crouch takes hold. Raise it if a light pull only "
      "shuffles the back foot",
      nullptr, nullptr, 0.0f, 800.0f, 25.0f },
    { OMP_ITEM_SLIDER, kTwkPopVisHi,  "  Deepest crouch",
      "How low a fully pulled stick sits. Lower it if you bottom out early, raise it if full stick "
      "never reaches a full crouch",
      nullptr, nullptr, 300.0f, 1500.0f, 25.0f },
    { OMP_ITEM_SLIDER, kTwkPopVisSm,  "  Crouch smoothing (ms)",
      "How heavily the body follows the stick. Higher is lazier and smoother, 0 tracks your thumb "
      "exactly",
      nullptr, nullptr, 0.0f, 400.0f, 10.0f },
#if TWK_FLICK_POP
    { OMP_ITEM_TOGGLE, kTwkPopFlick,  "Flick pop",
      "Crouch as normal, let the stick go and flick it straight back to pop: the further it goes, "
      "the higher the pop. Takes the place of the pop control scheme while on" },
    { OMP_ITEM_SLIDER, kTwkPopFlHold, "  Let-go window (ms)",
      "How long the crouch waits for the flick back after you let go. Past it you stand up",
      nullptr, nullptr, 60.0f, 500.0f, 10.0f },
    { OMP_ITEM_SLIDER, kTwkPopFlStart, "  Shortest flick back (%)",
      "How far the stick has to come back to pop. A flick back this far pops at the lowest height",
      nullptr, nullptr, 35.0f, 85.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkPopFlFull, "  Full pop at (%)",
      "A flick back this far pops full height",
      nullptr, nullptr, 45.0f, 100.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkPopFlSlow, "  Slowest flick (ms)",
      "The slowest push back that still pops. Slower just crouches again",
      nullptr, nullptr, 10.0f, 300.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkPopFlMin,  "  Lowest pop (%)",
      "How high the shortest flick back pops",
      nullptr, nullptr, 0.0f, 100.0f, 5.0f },
#endif
};
// The Camera page (524): first person, then ON BOARD (the riding camera) and OFF BOARD (walking around,
// which the game gives no settings for) as their own pages.
static const OmpPageItem2 kTwkCameraItems[] = {
    { OMP_ITEM_TOGGLE, kTwkCamFp, "First person",
      "See through your skater's eyes. Switches back to third person when you bail" },
    { OMP_ITEM_PAGE, "On board",  "On board",  "The riding camera: height follow, the drop pitch, the pitch while you ride" },
    { OMP_ITEM_PAGE, "Off board", "Off board", "The walking camera, and the over-the-shoulder view while you aim a board throw" },
    // Titled "Sitting camera": "Sitting" is already the sit page's title, and pages are claimed by title (537).
    { OMP_ITEM_PAGE, "Sitting camera", "Sitting", "The camera while you sit: where it sits, and the first-person view (A)" },
};
static const OmpPageItem2 kTwkCamOnBoardItems[] = {
    { OMP_ITEM_TOGGLE, kTwkCamFollow, "Camera always follows height",
      "The camera tracks your height on every air, not just onto obstacles higher than you" },
    // Named for what the GAME does, so ON is stock -- the module disables drop detection when this
    // is off. Do not "correct" the apparent inversion in camera_height.cpp; the label is the contract.
    { OMP_ITEM_TOGGLE, kTwkCamPitchDrop, "Pitch camera before drop",
      "Stock behaviour: the camera tilts down at the edge of a drop instead of descending with you" },
    { OMP_ITEM_SLIDER, kTwkCamPitch, "Pitch on the board (deg)",
      "Tilts the camera while you are riding: positive looks up, negative looks down. 0 is the stock camera, and so is walking around",
      nullptr, nullptr, -30.0f, 30.0f, 1.0f },
};
static const OmpPageItem2 kTwkCamOffBoardItems[] = {
    { OMP_ITEM_SLIDER, kTwkCamFootDist, "Distance (%)",
      "How far back the walking camera sits: 100 is the game's own, lower is closer, higher is further",
      nullptr, nullptr, 50.0f, 200.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamFootUp, "Height (cm)",
      "Moves the walking camera straight up (or down)", nullptr, nullptr, -60.0f, 120.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamFootSide, "Side (cm)",
      "Moves the walking camera to the right (or left)", nullptr, nullptr, -80.0f, 80.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamFootFov, "Field of view (deg)",
      "Added to the game's own field of view while walking", nullptr, nullptr, -20.0f, 30.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkCamFootTilt, "Tilt (deg)",
      "Tilts the walking camera: positive looks up", nullptr, nullptr, -20.0f, 20.0f, 1.0f },
    { OMP_ITEM_TOGGLE, kTwkCamAim, "Throw aim over the shoulder",
      "Holding LT to throw the board puts the camera over your shoulder" },
    { OMP_ITEM_SLIDER, kTwkCamAimIn, "  Aim: in toward you (%)",
      "How far the aim view comes in toward you", nullptr, nullptr, 0.0f, 70.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkCamAimSide, "  Aim: over the shoulder (cm)",
      "How far to the side, away from the throwing arm", nullptr, nullptr, 0.0f, 90.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkCamAimUp, "  Aim: raise straight up (cm)",
      "How far the aim view rises, straight up", nullptr, nullptr, 0.0f, 80.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkCamAimZoom, "  Aim: zoom (deg)",
      "How much the aim view narrows the field of view", nullptr, nullptr, 0.0f, 20.0f, 1.0f },
};
// Camera > Sitting (537): the seated camera on top of the walking one, then the seated first person.
static const OmpPageItem2 kTwkCamSitItems[] = {
    { OMP_ITEM_SLIDER, kTwkCamSitDist, "Distance (%)",
      "How far back the camera sits while you are seated: 100 is the walking camera's, lower is closer",
      nullptr, nullptr, 30.0f, 200.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamSitUp, "Height (cm)",
      "Moves the seated camera straight up (or down) from the walking camera", nullptr, nullptr, -80.0f, 120.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamSitSide, "Side (cm)",
      "Moves the seated camera to the right (or left) of the walking camera", nullptr, nullptr, -80.0f, 80.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkCamSitFov, "Field of view (deg)",
      "Added to the walking camera's field of view while seated", nullptr, nullptr, -20.0f, 30.0f, 1.0f },
    { OMP_ITEM_SLIDER, kTwkCamSitTilt, "Tilt (deg)",
      "Tilts the seated camera: positive looks up", nullptr, nullptr, -20.0f, 20.0f, 1.0f },
    { OMP_ITEM_TOGGLE, kTwkSitFp, "First person (A)",
      "While seated, A puts the camera at your eyes; A again goes back" },
    { OMP_ITEM_SLIDER, kTwkSitFpFov, "  First person: field of view (deg)",
      "The field of view at the eyes. 0 keeps the game's own", nullptr, nullptr, 0.0f, 120.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkSitLookSpd, "  First person: look speed",
      "How fast the stick turns your head (degrees a second at full stick)", nullptr, nullptr, 40.0f, 400.0f, 10.0f },
    { OMP_ITEM_TOGGLE, kTwkSitLookInv, "  First person: invert up/down",
      "Pushing the stick up looks down" },
    { OMP_ITEM_SLIDER, kTwkSitLookYaw, "  First person: look left/right (deg)",
      "How far the head turns either way", nullptr, nullptr, 20.0f, 160.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkSitLookUp, "  First person: look up (deg)",
      "How far the head tips up", nullptr, nullptr, 5.0f, 80.0f, 5.0f },
    { OMP_ITEM_SLIDER, kTwkSitLookDown, "  First person: look down (deg)",
      "How far the head tips down", nullptr, nullptr, 5.0f, 85.0f, 5.0f },
};
// Every page must stay inside the host's cap AND inside the engine's visible window -- the host
// truncates the TAIL, so an over-long page loses its Back row, not the row just added.
static_assert(sizeof(kTwkRootItems)  / sizeof(kTwkRootItems[0])  <= 13 &&
              sizeof(kTwkBoardItems) / sizeof(kTwkBoardItems[0]) <= 13 &&
              sizeof(kTwkCatchItems) / sizeof(kTwkCatchItems[0]) <= 13 &&
              sizeof(kTwkGrindItems) / sizeof(kTwkGrindItems[0]) <= 13 &&
              sizeof(kTwkFeetItems)  / sizeof(kTwkFeetItems[0])  <= 13 &&
              sizeof(kTwkCameraItems) / sizeof(kTwkCameraItems[0]) <= 13 &&
              sizeof(kTwkCamOnBoardItems)  / sizeof(kTwkCamOnBoardItems[0])  <= 13 &&
              sizeof(kTwkCamOffBoardItems) / sizeof(kTwkCamOffBoardItems[0]) <= 13 &&
              sizeof(kTwkCamSitItems) / sizeof(kTwkCamSitItems[0]) <= 13 &&
              sizeof(kTwkClothItems)  / sizeof(kTwkClothItems[0])  <= 13 &&
              sizeof(kTwkPopItems)    / sizeof(kTwkPopItems[0])    <= 13 &&
              sizeof(kTwkPhysItems)   / sizeof(kTwkPhysItems[0])   <= 13 &&
              sizeof(kTwkPhys2Items)  / sizeof(kTwkPhys2Items[0])  <= 13 &&
              sizeof(kTwkGfxItems)    / sizeof(kTwkGfxItems[0])    <= 13 &&
              sizeof(kTwkGfxItemsDx11) / sizeof(kTwkGfxItemsDx11[0]) <= 13 &&
              sizeof(kTwkSitItems)    / sizeof(kTwkSitItems[0])    <= 13,
              "A Session Tweaks page exceeds the engine's visible-row window (14 incl. the Back row "
              "the host appends). Split it into another category page rather than raising this.");

typedef int (*OmpMenuRegisterPage2Fn)(const char*, const OmpPageItem2*, int, OmpPageSelectFn,
                                      OmpPageValueFn, OmpPageGetFn, OmpPageStatusFn, void*);
static bool g_pageRegistered = false;

static bool g_menuRegistered = false;
typedef int (*OmpMenuRegisterFn)(const char*, OmpMenuDrawFn, void*);
// Every UE4SS mod DLL is named main.dll, so the host is found by EXPORT, not by name: enumerate
// loaded modules and probe each for OmpMenu_Register. Retried from the frame pump -- mods.txt order
// decides who loads first, and the seam must work either way.
static bool tryRegisterMenu() {
    if (g_menuRegistered && g_pageRegistered) return true;
    HMODULE mods[512]; DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return false;
    int n = (int)(needed / sizeof(HMODULE)); if (n > 512) n = 512;
    for (int i = 0; i < n; i++) {
        if (!g_menuRegistered) {
            auto reg = (OmpMenuRegisterFn)GetProcAddress(mods[i], "OmpMenu_Register");
            if (reg && reg("Session Tweaks", &drawSection, nullptr)) {
                g_menuRegistered = true;
                TwkLog("[tweaks] registered in the F1 menu (host found: SessionOpenMP)");
            }
        }
        // The pause-menu seam is probed SEPARATELY: an older host DLL exports the F1 one and not
        // this, and losing the in-game page must never cost the F1 section (or vice versa).
        if (!g_pageRegistered) {
            auto regp = (OmpMenuRegisterPage2Fn)GetProcAddress(mods[i], "OmpMenu_RegisterPage2");
            // The FRONT page registers FIRST. Child pages are claimed by TITLE at draw time,
            // so order never affects the hierarchy -- but the host's page table has a cap, and
            // if anything is refused it must be a category (one inert row), never the front
            // page: an unclaimed category spills into the pause-menu root (field-hit when the
            // 8th category pushed the front page past the old cap of 8).
            if (regp) {
                if (regp("Session Tweaks", kTwkRootItems,
                         (int)(sizeof(kTwkRootItems) / sizeof(kTwkRootItems[0])),
                         &pageSelect, &pageValue, &pageGet, nullptr, nullptr)) {
                    g_pageRegistered = true;
                    TwkLog("[tweaks] registered the pause-menu page (the front page + 14 category pages)");
                }
                #define TWK_SUBPAGE(title, arr)                     regp(title, arr, (int)(sizeof(arr) / sizeof(arr[0])),                          &pageSelect, &pageValue, &pageGet, nullptr, nullptr)
                TWK_SUBPAGE("Pop control",    kTwkPopItems);
                TWK_SUBPAGE("Board & tricks", kTwkBoardItems);
                TWK_SUBPAGE("Catch & bail",   kTwkCatchItems);
                TWK_SUBPAGE("Grinds",         kTwkGrindItems);
                TWK_SUBPAGE("Feet",           kTwkFeetItems);
                TWK_SUBPAGE("Camera",         kTwkCameraItems);
                TWK_SUBPAGE("On board",       kTwkCamOnBoardItems);   // reached through Camera's rows (524)
                TWK_SUBPAGE("Off board",      kTwkCamOffBoardItems);
                TWK_SUBPAGE("Sitting camera", kTwkCamSitItems);       // Camera > Sitting (537)
                TWK_SUBPAGE("Clothing",       kTwkClothItems);
                TWK_SUBPAGE("Physical animation", kTwkPhysItems);
                TWK_SUBPAGE("Style settings",     kTwkPhys2Items);
                if (Twk_GraphicsIsD3D11()) TWK_SUBPAGE("Graphics", kTwkGfxItemsDx11);
                else                       TWK_SUBPAGE("Graphics", kTwkGfxItems);
                TWK_SUBPAGE("Sitting",            kTwkSitItems);
                #undef TWK_SUBPAGE
            }
        }
        if (g_menuRegistered && g_pageRegistered) return true;
    }
    return false;
}
void Tweaks_PumpFrame() {
    RunOut_PumpFrame();              // the armed post-conversion fall watch + facing
    PadSampler_PumpFrame();          // the controller sampler's status line (time-throttled)
    CatchTweaks_PumpFrame();         // per-trick board-rotation watch
    CatchLevel_PumpFrame();          // catch-triggered board leveling
    CatchSound_PumpFrame();
    ClothMerge_PumpFrame();
    ClothSim_PumpFrame();
    FootPlace_PumpFrame();
    FootSteer_PumpFrame();           // liveness only: it applies from inside foot_place's hook
    GrindPop_PumpFrame();            // grind-exit pop records: names resolved and logged out here
    GrindRock_PumpFrame();           // a boardslide tilt left behind when the grind ends eases out
    PopProbe_PumpFrame();            // AFTER grind_pop: its drain feeds PopProbe_OnJump first
    BodyFeel_PumpFrame();            // breathes the physical-animation stiffness (after pop_probe: reads its crouch depth)
    Upscale_PumpFrame();             // render-scale console variables + the FSR health line
    MaxDetail_PumpFrame();           // ...and the detail variables, held against the settings screen
    Sit_PumpFrame();                 // the sit/stand state machine
    Radial_PumpFrame();              // the radial menu (after sit: it borrows the prompt bar)
    Emote_PumpFrame();               // gestures (after the radial menu, which is what asks for them)
    Radio_PumpFrame();               // the radio prop (after the gestures: it is put where the carry pose wants it)
    // A skeleton posed outside the animation graph travels to other players as a held pose
    // (SessionOpenMP): a seat, or a gesture -- fingers and all, for as long as it lasts.
    Twk_SetPoseHold(Sit_PoseHeld() || Emote_PoseHeld());
    ProxyBodyFeel_PumpFrame();       // the same riding body on remote players' proxies, with THEIR settings (SessionOpenMP bridge)
    if (g_dirty && (LONGLONG)GetTickCount64() - g_dirtyMs > 2000) {
        InterlockedExchange(&g_dirty, 0);
        saveSettings();
    }
    if (g_menuRegistered && g_pageRegistered) return;
    static uint64_t lastTry = 0;
    const uint64_t ms = GetTickCount64();
    if (ms - lastTry > 2000) { lastTry = ms; tryRegisterMenu(); Twk_BindProxyQuery(); }
}

// ------------------------------------------------------------------ UE4SS shell
class SessionTweaks : public RC::CppUserModBase
{
public:
    SessionTweaks() {
        ModName = STR("SessionTweaks");
        // Version history is kept with the releases, not in the source. ONE definition -- the log
        // banner used to carry its own copy and silently drifted five versions behind.
        ModVersion = TWK_WIDEN(TWEAKS_VERSION);
        ModDescription = STR("Gameplay fixes: real-stick-sweep scoop speed, wider manual catch window, darkslide-aware catch fix, run out on missed tricks");
        ModAuthors = STR("matsix");
        char dir[MAX_PATH]{};
        GetModuleFileNameA(nullptr, dir, MAX_PATH);
        if (char* slash = strrchr(dir, '\\')) *(slash + 1) = 0;
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%sSessionTweaks.log", dir);
        g_log = fopen(path, "w");
        TwkLog("=== SessionTweaks " TWEAKS_VERSION " loading (UE4SS C++ mod) ===");
        readConfig(dir);
    }
    ~SessionTweaks() override {
        PadSampler_Stop();
        TwkLog("=== SessionTweaks unloaded ===");
        if (g_log) { fclose(g_log); g_log = nullptr; }
    }
    // The exe is fully mapped by unreal-init, so the sig scans run here. This mod uses its own
    // statically linked MinHook instance; SessionOpenMP's is a separate instance hooking DIFFERENT
    // functions, so there is no conflict. Each module's install is per-symbol non-fatal: a game
    // update degrades to "feature off", never to a hook on the wrong function.
    auto on_unreal_init() -> void override {
        if (MH_Initialize() != MH_OK) { TwkLog("[tweaks] *** MinHook init failed -- mod inactive"); return; }
        ScoopSpeed_Install();
    FlipSpeed_Install();
        CatchTweaks_Install();
        CatchLevel_Install();
        CatchSound_Install();
    ClothMerge_Install();
    ClothSim_Install();
        PitchRange_Install();
        FootPlace_Install();
        FootSteer_Install();
        GrindPop_Install();
        GrindRock_Install();
        GrindLean_Install();
        Carve_Install();
        FlipStudy_Install();
        BodySpin_Install();
        BoardEnd_Install();
        CatchKeep_Install();
        RtFlip_Install();
        CameraHeight_Install();
        Upscale_Install();
        Sit_Install();
        Radial_Install();
        RunOut_Install();
        PopProbe_Install();
        PadSampler_Start();              // after PopProbe_Install: it reads the pad through those hooks' trampolines
        // Registration is attempted once now (host usually loaded already; mods.txt order) and
        // re-offered from the frame pump until the host appears, or forever if it never does:
        // without SessionOpenMP this mod still works fully, configured by the ini alone.
        if (!tryRegisterMenu())
            TwkLog("[tweaks] F1 menu host not found yet -- will keep offering (ini config active meanwhile)");
    }
    // UE4SS event-loop thread: nothing that touches the game may live here.
    auto on_update() -> void override {}
};

#define TWEAKS_MOD_API __declspec(dllexport)
extern "C" {
    TWEAKS_MOD_API RC::CppUserModBase* start_mod()           { return new SessionTweaks(); }
    TWEAKS_MOD_API void uninstall_mod(RC::CppUserModBase* m) { delete m; }
}

