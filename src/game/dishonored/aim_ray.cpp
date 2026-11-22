#include "game/dishonored/anim_state.h"
#define DVR_CAT ::dvr::log::Cat::present
#include "game/dishonored/aim_ray.h"
#include "game/dishonored/hands/bolt_axis.h"
#include "game/dishonored/hands/hand_frame.h"   // VR-57: follow_trim_ray
#include "core/vr/openxr_runtime.h"
#include "core/gfx/hud_layout.h"   // VR-166: centred gauges ride the dot
#include "core/vr/openxr_input.h"
#include "core/framework/status.h"
#include "core/util/log.h"
#include "core/ui/ovl_ui.h"   // VR-196
#include <windows.h>
#include <imgui.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <atomic>

namespace dvr::aim {
namespace {
std::atomic<int> g_handOverride{-1};
Config g_config;
Ray g_ray;
std::mutex g_fireMutex;
FireFrame g_fireFrame;
std::atomic<bool> g_fireRequested{false};
std::atomic<bool> g_blinkRequested{false};
std::atomic<bool> g_interactRequested{false};   // VR-166
std::atomic<bool> g_throwRequested{false};      // VR-166
std::atomic<bool> g_powerRequested{false};      // VR-44
std::atomic<bool> g_modelRequested{false};
const char* g_lastWhy = "";
uint64_t g_lastBeat = 0;
dvr::vr::AimVisualStats g_previous;
// VR-57 FollowHandTrim: why the transport did or did not happen, and which
// calibration revision it used. Present lane only.
const char* g_followWhy = g_config.modelRay ? "model geometry overrides trim transport" : "off";
bool        g_followUsed = false;
uint32_t    g_followRev = 0;
bool        g_modelRayUsed = false;   // the measured axis supplied this frame's ray
// 2026-11-21 ALIGN: "this item aims where my controller points". The tester could not tune
// each item by eye with the panel in the way; one request captures the controller's own
// pointing axis after a countdown and solves this item's offset so the dot lies on it.
std::atomic<uint64_t> g_alignAtMs{0};
std::atomic<uint64_t> g_alignArmedUntil{0};
std::atomic<int>      g_alignMode{0};         // 0 aim to controller, 3 (retired) solved hand, 4 hand angle freeze, 5 aim at the locked dot
bool                  g_lockHave = false;     // mode 5: the reticle point locked at the arm
float                 g_lockP[3] = {};
std::atomic<bool>     g_handAlignReady{false};
float                 g_handAlignR[3] = {};   // the solved trim rotation, degrees   // armed: the next grip squeeze captures (2026-11-21, tester's idea)
std::atomic<bool>     g_alignSave{false};
char                  g_alignMsg[192] = "";
void log_status() {
    const auto s = dvr::vr::aim_visual_stats();
    const auto c = dvr::vr::control_dot_stats();
    DVR_INFO("crosshair: control dot=%d - frames %u, dots drawn %u, refused: noproj=%u "
             "noviews=%u notex=%u budget=%u geom=%u (frames counts PRESENTS while it is "
             "armed, dots counts QUADS submitted, so dots is about twice frames when both "
             "distances build; all zero while it is off, by design)",
             g_config.controlDot, c.frames, c.dots, c.refusedNoProjection,
             c.refusedNoViews, c.refusedNoTexture, c.refusedBudget, c.refusedGeometry);
    DVR_INFO("crosshair: dot=%d laser=%d hand=%s fixed=%.2fm size=%.2fdeg ray=%s "
             "gen=%u renderer=%s publishes=%u submitted=%u dotFrames=%u beamFrames=%u "
             "runtimeLayerLimit=%u; fixed-distance guide; FireFromHand separately controls native launch",
             g_config.dot, g_config.laser, g_config.hand ? "right" : "left",
             g_config.distanceM, g_config.sizeDeg, g_ray.why, g_ray.gen,
             dvr::vr::aim_visual_result_name(s.last), s.publishes, s.submitted,
             s.dotFrames, s.beamFrames, s.layerLimit);
}
} // namespace
Config config() { return g_config; }
void set_hand_override(int hand) {
    const int h = (hand == 0 || hand == 1) ? hand : -1;
    if (g_handOverride.exchange(h) != h)
        DVR_INFO("crosshair: ray hand %s", h < 0 ? "back to the configured hand" : h ? "RIGHT for a carry (the hand that grabbed it)" : "LEFT for a carry (the hand that grabbed it)");
}
int hand_override() { return g_handOverride.load(); }
bool model_ray_requested() { return g_modelRequested.load(); }
FireFrame fire_frame() { std::lock_guard<std::mutex> lock(g_fireMutex); return g_fireFrame; }
Ray ray() { return fire_frame().ray; }
void request_fire_ray(bool enabled) { g_fireRequested.store(enabled); }
void request_align(uint32_t delayMs) {
    g_alignAtMs.store(GetTickCount64() + delayMs);
    _snprintf(g_alignMsg, sizeof(g_alignMsg), "point the controller... (%u s)", delayMs / 1000);
}
void arm_align(uint32_t windowMs, int mode) {
    g_alignMode.store(mode);
    g_lockHave = false;
    g_alignArmedUntil.store(GetTickCount64() + windowMs);
    _snprintf(g_alignMsg, sizeof(g_alignMsg), "armed: aim, then squeeze the grip (%u s)", windowMs / 1000);
}
bool align_armed() {
    const uint64_t until = g_alignArmedUntil.load();
    if (!until) return false;
    if (GetTickCount64() > until) {
        g_alignArmedUntil.store(0);
        _snprintf(g_alignMsg, sizeof(g_alignMsg), "align timed out - nothing changed");
        return false;
    }
    return true;
}
void fire_align() { g_alignArmedUntil.store(0); request_align(0); }
bool align_pending() { return g_alignAtMs.load() != 0 || g_alignArmedUntil.load() != 0; }
bool take_align_save() { return g_alignSave.exchange(false); }
bool take_hand_align(float* rDeg) {
    if (!g_handAlignReady.exchange(false)) return false;
    for (int i = 0; i < 3; ++i) rDeg[i] = g_handAlignR[i];
    return true;
}
const char* align_message() { return g_alignMsg; }
void request_blink_ray(bool enabled) { g_blinkRequested.store(enabled); }
void request_interact_ray(bool enabled) { g_interactRequested.store(enabled); }
void request_throw_ray(bool enabled) { g_throwRequested.store(enabled); }
void request_power_ray(bool enabled) { g_powerRequested.store(enabled); }
void configure(const Config& cfg, const char* origin) {
    if (cfg.hand < 0 || cfg.hand > 1 || !std::isfinite(cfg.distanceM) ||
        !std::isfinite(cfg.sizeDeg) || cfg.distanceM < 0.5f || cfg.distanceM > 50 ||
        cfg.sizeDeg < 0.05f || cfg.sizeDeg > 2) {
        DVR_WARN("crosshair: refused config from %s (hand=%d distance=%g size=%g); "
                 "keeping existing values, require left/right, 0.5..50m, 0.05..2deg",
                 origin, cfg.hand, cfg.distanceM, cfg.sizeDeg); return;
    }
    g_config = cfg;
    // VR-199: retired player options, including values from older ini files.
    g_config.hand = 0;
    g_config.laser = false;
    for (float* o : { &g_config.otherXDeg, &g_config.otherYDeg })
        *o = std::isfinite(*o) ? (*o < -90 ? -90 : *o > 90 ? 90 : *o) : 0;
    for (float* o : { &g_config.xbowXDeg[0], &g_config.xbowYDeg[0], &g_config.xbowXDeg[1], &g_config.xbowYDeg[1] })
        *o = std::isfinite(*o) ? (*o < -90 ? -90 : *o > 90 ? 90 : *o) : 0;
    for (float* o : { &g_config.unifiedXDeg, &g_config.unifiedYDeg })
        *o = std::isfinite(*o) ? (*o < -90 ? -90 : *o > 90 ? 90 : *o) : 0;
    for (int w = 0; w < 2; ++w) for (int c = 0; c < kItemCats; ++c)
        for (float* o : { &g_config.itemXDeg[w][c], &g_config.itemYDeg[w][c] })
            *o = std::isfinite(*o) ? (*o < -90 ? -90 : *o > 90 ? 90 : *o) : 0;
    g_modelRequested.store(cfg.modelRay);
    g_ray = Ray{};
    { std::lock_guard<std::mutex> lock(g_fireMutex); g_fireFrame = {}; }
    dvr::vr::set_aim_visual({}); // discard prior hand/config immediately, even mid-frame F10
    // The control dot is head-anchored and lives entirely in the runtime: it must
    // keep drawing when the hand ray is refused, which is half of what it is for.
    dvr::vr::set_control_dot({cfg.controlDot, 1.5f, cfg.distanceM, cfg.sizeDeg});
    int rgb[3];
    for (int i = 0; i < 3; ++i) rgb[i] = cfg.rgb[i] < 0 ? 0 : cfg.rgb[i] > 255 ? 255 : cfg.rgb[i];
    dvr::vr::set_aim_dot_color((uint8_t)rgb[0], (uint8_t)rgb[1], (uint8_t)rgb[2]);
    g_lastWhy = "";
    DVR_INFO("crosshair: colour %d/%d/%d (RGB)", rgb[0], rgb[1], rgb[2]);
    DVR_INFO("crosshair: other-items offset x %+.1f y %+.1f deg (everything but the pistol and the crossbow; "
             "the dot and the aim move together)", g_config.otherXDeg, g_config.otherYDeg);
    DVR_INFO("crosshair: crossbow offset Corvo x %+.1f y %+.1f, Daud x %+.1f y %+.1f deg "
             "(the dot and the bolt move together)", g_config.xbowXDeg[0], g_config.xbowYDeg[0],
             g_config.xbowXDeg[1], g_config.xbowYDeg[1]);
    DVR_INFO("crosshair: config from %s Dot=%d Laser=%d Hand=%s DistanceM=%.2f SizeDeg=%.2f "
             "ControlDot=%d (XR LOCAL fixed-distance guide; FireFromHand independently controls launch%s)",
             origin, g_config.dot, g_config.laser, g_config.hand ? "right" : "left", cfg.distanceM,
             cfg.sizeDeg, cfg.controlDot,
             cfg.controlDot ? "; the CONTROL dot is head-anchored straight ahead at "
                              "1.50 m and DistanceM, no controller in it - it must land on "
                              "the centre of the game's own image"
                            : "");
}
void tick(bool gameplay, bool projectionWanted) {
    // 2026-10-05: a carry in the hand that grabbed it ([Aim] CarryInGrabHand) points this ray at that
    // hand for the carry's duration, so the hold and the throw follow it (one ray). -1 = the config's hand.
    const int over = g_handOverride.load();
    const int hand = over >= 0 ? over : g_config.hand;
    const auto now = GetTickCount64();
    const bool armed = g_config.dot || g_config.laser || g_config.controlDot ||
                       g_fireRequested.load() || g_blinkRequested.load() ||
                       g_interactRequested.load() || g_throwRequested.load() ||
                       g_powerRequested.load();
    dvr::vr::HandAimSample sample;
    g_ray = Ray{}; g_ray.hand = hand;
    if (!armed) g_ray.why = "off";
    else if (!dvr::vr::session_live()) g_ray.why = "no XR session";
    else if (!gameplay) g_ray.why = "menu/cinematic/gameplay unavailable";
    else if (!projectionWanted) g_ray.why = "method not requesting projection";
    else {
#if DVR_WITH_OPENXR
        sample = dvr::vr::input_hand_aim_sample(hand);
#endif
        g_ray = from_pose(hand, sample.aimValid, sample.aimPos, sample.aimQuat,
                          sample.generation, sample.stampMs, now);
    }
    // VR-57: THE TRANSPORT. One place, before BOTH publications, so the visual and
    // fire_frame() cannot diverge and no consumer re-reads the AIM pose to rebuild
    // the old ray behind our back.
    //
    // R_C and the untrimmed palm origin come from g_devPose[3+hand], the GRIP pose
    // the hand is actually built from - not the AIM pose this ray is seeded with.
    // They are 60 degrees apart on this hardware and substituting one silently
    // rotates everything.
    g_followWhy = "off";
    g_followUsed = false;
    // THE LADDER, in precedence order, and it never ends at head aim.
    //
    // 1. the measured model axis, when the weapon has one
    // 2. the controller ray carried by the hand trim, when it does not
    //
    // Falling back to the engine's own HEAD aim was the old behaviour and it was
    // wrong as a fallback: a weapon with no measurable geometry is still held in a
    // tracked hand, so the hand's own ray is always a better answer than the head's.
    // The pistol is the case that proves it - its loaded bullet has no usable
    // transform and its body mesh is far past the geometry reader's limits, so it
    // will never have a measured axis, and it should still aim where it is pointed.
    bool modelUsed = false;
    if (g_config.modelRay && !g_config.unifiedAim && g_ray.ok) {
        const auto model=dvr::hands::model_ray_snapshot(hand);
        const auto cal=dvr::hands::trim_snapshot(hand);
        dvr::hf::Mat3 rc,g;
        for(int i=0;i<9;++i){rc.m[i]=cal.R_C[i];g.m[i]=cal.G[i];}
        float mo[3],md[3];
        if(cal.ok && std::isfinite(cal.handToWorldScale) && cal.handToWorldScale>0 &&
           // NO FRESHNESS TEST on a latched axis. It is a palm-frame constant, so it
           // cannot go stale, and requiring it to be re-published within 250 ms made
           // the guide disappear whenever no weapon draw reached the measurement code -
           // until the next shot drew a bolt and revived it. The live inputs are the
           // grip pose and the trim, which are validated through `cal` above.
           model.ok && model.latched &&
           dvr::hf::palm_ray_to_xr(rc,g,cal.p0,cal.trimRdeg,cal.trimTm,
                                   model.originPalm,model.dirPalm,mo,md)) {
            for(int i=0;i<3;++i){
                g_ray.originXr[i]=cal.headPos[i]+cal.handToWorldScale*(mo[i]-cal.headPos[i]);
                g_ray.dirXr[i]=md[i];
            }
            g_ray.why="measured model axis";
            modelUsed = true;
            // 2026-11-21 HAND ALIGN: turn this hand's active trim so the measured axis (the
            // held item's barrel line, which rides the trim) points where the controller points.
            const uint64_t at = g_alignAtMs.load();
            if (at && now >= at && g_alignMode.load() == 3 && hand == 0 && sample.aimValid) {
                g_alignAtMs.store(0);
                float q[4] = { sample.aimQuat[0], sample.aimQuat[1], sample.aimQuat[2], sample.aimQuat[3] };
                const float qn = std::sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
                for (float& c : q) c /= qn;
                const float fz[3] = {0, 0, -1};
                float t[3]; dvr::xrmath::quat_rotate(q[0], q[1], q[2], q[3], fz, t);
                const dvr::hf::Mat3 Q = dvr::hf::mul3(rc, g);
                float tp[3];                                     // target in the grip frame: Q^T t
                for (int c = 0; c < 3; ++c) tp[c] = Q.m[0*3+c]*t[0] + Q.m[1*3+c]*t[1] + Q.m[2*3+c]*t[2];
                const dvr::hf::Mat3 Rc = dvr::hf::euler_xyz_deg_to_mat(cal.trimRdeg[0], cal.trimRdeg[1], cal.trimRdeg[2]);
                float a[3]; dvr::hf::mulv3(Rc, model.dirPalm, a);
                auto nrm = [](float* v) { const float n = std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]); if (n > 1e-6f) for (int i=0;i<3;++i) v[i]/=n; };
                nrm(a); nrm(tp);
                const float v[3] = { a[1]*tp[2]-a[2]*tp[1], a[2]*tp[0]-a[0]*tp[2], a[0]*tp[1]-a[1]*tp[0] };
                const float c = a[0]*tp[0] + a[1]*tp[1] + a[2]*tp[2];
                if (c > -0.999f) {
                    const float k = 1.0f / (1.0f + c);
                    dvr::hf::Mat3 Rm;                             // minimal rotation a -> tp (Rodrigues)
                    Rm.m[0] = 1 + k*(-v[2]*v[2]-v[1]*v[1]); Rm.m[1] = -v[2] + k*(v[0]*v[1]);        Rm.m[2] =  v[1] + k*(v[0]*v[2]);
                    Rm.m[3] =  v[2] + k*(v[0]*v[1]);        Rm.m[4] = 1 + k*(-v[2]*v[2]-v[0]*v[0]); Rm.m[5] = -v[0] + k*(v[1]*v[2]);
                    Rm.m[6] = -v[1] + k*(v[0]*v[2]);        Rm.m[7] =  v[0] + k*(v[1]*v[2]);        Rm.m[8] = 1 + k*(-v[1]*v[1]-v[0]*v[0]);
                    const dvr::hf::Mat3 Rn = dvr::hf::mul3(Rm, Rc);
                    float ex, ey, ez; dvr::hf::mat_to_euler_xyz_deg(Rn, &ex, &ey, &ez);
                    g_handAlignR[0] = ex; g_handAlignR[1] = ey; g_handAlignR[2] = ez;
                    g_handAlignReady.store(true);
                    // The hand now carries the aim: this item's own aim offset goes back to zero.
                    const int who = dvr::hands::player_is_daud() ? 1 : 0;
                    const int cat = dvr::hands::aim_item_category(hand);
                    if (cat == 6) { g_config.xbowXDeg[who] = g_config.xbowYDeg[who] = 0; }
                    else if (cat >= 0 && cat < kItemCats) {
                        g_config.itemOwn[who][cat] = true; g_config.itemXDeg[who][cat] = g_config.itemYDeg[who][cat] = 0;
                    }
                    g_alignSave.store(true);
                    _snprintf(g_alignMsg, sizeof(g_alignMsg), "%s's hand turned %.1f deg so the item points along the controller "
                              "(trim %+.1f %+.1f %+.1f); its aim offset reset to 0", who ? "Daud" : "Corvo",
                              std::acos(c < -1 ? -1 : c > 1 ? 1 : c) * 57.2957795f, ex, ey, ez);
                } else {
                    _snprintf(g_alignMsg, sizeof(g_alignMsg), "hand align refused: the item points backwards (over 177 deg)");
                }
                DVR_INFO("crosshair/align: %s", g_alignMsg);
            }
        }
    }
    {   // a hand align that could not use a measured axis this frame
        const uint64_t at = g_alignAtMs.load();
        if (at && now >= at && g_alignMode.load() == 3) {
            g_alignAtMs.store(0);
            _snprintf(g_alignMsg, sizeof(g_alignMsg), "hand align: no measured aim line for this hand yet "
                      "(equip the crossbow with normal bolts once) - nothing changed");
            DVR_INFO("crosshair/align: %s", g_alignMsg);
        }
    }
    // 2026-10-05: a RIGHT-hand carry (CarryInGrabHand). The hold was tuned on the left hand's ray, which is
    // its measured model axis; the right hand has none of its own while carrying a bottle, and waiting for one
    // left the carry without a ray (the hold stopped, the throw took the head). So the right hand gets the LEFT
    // hand's ray mirrored: expressed in the left grip's own frame, reflected across its x axis (left and right
    // controllers are mirror images in local coordinates), and placed on the right grip.
    if (over == 1 && g_config.modelRay && !g_config.unifiedAim && g_ray.ok && !modelUsed) {
        const auto modelL = dvr::hands::model_ray_snapshot(0);
        const auto calL = dvr::hands::trim_snapshot(0), calR = dvr::hands::trim_snapshot(1);
#if DVR_WITH_OPENXR
        const dvr::vr::HandAimSample sL = dvr::vr::input_hand_aim_sample(0);
#else
        dvr::vr::HandAimSample sL;
#endif
        dvr::hf::Mat3 rc, g;
        for (int i = 0; i < 9; ++i) { rc.m[i] = calL.R_C[i]; g.m[i] = calL.G[i]; }
        float mo[3], md[3];
        if (calL.ok && calR.ok && modelL.ok && modelL.latched && sL.gripValid && sample.gripValid &&
            std::isfinite(calR.handToWorldScale) && calR.handToWorldScale > 0 &&
            dvr::hf::palm_ray_to_xr(rc, g, calL.p0, calL.trimRdeg, calL.trimTm, modelL.originPalm, modelL.dirPalm, mo, md)) {
            auto unrot = [](const float* q, const float* v, float* o) { dvr::xrmath::quat_rotate(-q[0], -q[1], -q[2], q[3], v, o); };
            auto rot = [](const float* q, const float* v, float* o) { dvr::xrmath::quat_rotate(q[0], q[1], q[2], q[3], v, o); };
            float rel[3] = { mo[0] - sL.gripPos[0], mo[1] - sL.gripPos[1], mo[2] - sL.gripPos[2] }, lo[3], ld[3], wo[3], wd[3];
            unrot(sL.gripQuat, rel, lo); unrot(sL.gripQuat, md, ld);
            lo[0] = -lo[0]; ld[0] = -ld[0];                          // the mirror
            rot(sample.gripQuat, lo, wo); rot(sample.gripQuat, ld, wd);
            for (int i = 0; i < 3; ++i) {
                const float o = sample.gripPos[i] + wo[i];
                g_ray.originXr[i] = calR.headPos[i] + calR.handToWorldScale * (o - calR.headPos[i]);
                g_ray.dirXr[i] = wd[i];
            }
            g_ray.why = "carry: the left hand's measured ray, mirrored onto the right hand";
            modelUsed = true;
        } else {
            g_ray.why = "carry: the right controller's own ray (the left hand's axis is not measured yet)";
            modelUsed = true;                                        // never wait during a carry
        }
    }
    g_modelRayUsed = modelUsed;

    // WAITING FOR THE AXIS IS NOT A REASON TO SHOW THE OTHER RAY.
    //
    // The controller ray carries the AIM-pose baseline offset, so showing it while the
    // model axis is still settling guarantees a visible jump the moment the axis
    // latches - which is exactly what the tester saw: correct for a second, then far
    // to the left for four or five, then correct again as the latch landed. The
    // apparent "correction" was the latch arriving, not a fault healing.
    //
    // So the controller ray is the fallback for ModelRay being OFF, not for ModelRay
    // being on and not yet ready. While it is pending, no guide is shown at all. No
    // guide is honest; a guide in the wrong place that later moves is not, and the
    // stated requirement is that a laser which starts correct must never move.
    // ONE AIM (2026-11-22) never waits for the axis: it is the controller ray by design. Without
    // this the toggle hid the guide and left every shot on head aim (the tester's run).
    if (g_config.modelRay && !g_config.unifiedAim && !modelUsed && g_ray.ok) {
        g_ray.ok = false;
        g_ray.why = "waiting for the shared bolt axis to settle (equip the crossbow "
                    "with ordinary bolts once; no guide is shown until it is measured, "
                    "so it cannot appear in the wrong place and then move)";
    }
    if (!modelUsed && !g_config.modelRay && !g_config.unifiedAim && g_config.followHandTrim && g_ray.ok) {
        const int h = hand;
        const dvr::hands::TrimSnapshot cal = dvr::hands::trim_snapshot(h);
        if (!cal.ok) {
            g_followWhy = cal.why;
            g_ray.ok = false; g_ray.why = cal.why;
        } else {
            dvr::hf::FollowTrimIn in;
            for (int i = 0; i < 9; i++) { in.R_C.m[i] = cal.R_C[i]; in.G.m[i] = cal.G[i]; }
            for (int r = 0; r < 3; r++) {
                in.p0[r]       = cal.p0[r];
                in.trimRdeg[r] = cal.trimRdeg[r];
                in.trimTm[r]   = cal.trimTm[r];
                in.origin0[r]  = g_ray.originXr[r];
                in.dir0[r]     = g_ray.dirXr[r];
            }
            dvr::hf::FollowTrimOut outT;
            if (!dvr::hf::follow_trim_ray(in, outT)) {
                g_followWhy = outT.why;
                // REFUSE the ray rather than publish the untransported one while the
                // mode claims to follow the hand. A guide that silently shows the
                // controller while firing consumes something else is worse than no
                // guide, and the native fire hook keeps native aim through its own
                // guards when the ray is invalid.
                g_ray.ok = false;
                g_ray.why = "follow-hand-trim refused";
            } else {
                for (int r = 0; r < 3; r++) {
                    g_ray.originXr[r] = outT.origin[r];
                    g_ray.dirXr[r]    = outT.dir[r];
                }
                g_followUsed = !outT.identity;
                g_followRev  = cal.revision;
                g_followWhy  = outT.identity ? "zero trim, ray unchanged"
                                             : "following the hand trim";
            }
        }
        if (!g_followUsed && g_ray.ok && std::strcmp(g_followWhy, "zero trim, ray unchanged"))
            DVR_LOG_EVERY_MS(DVR_CAT, ::dvr::log::Level::Warn, 5000,
                "crosshair/follow: FollowHandTrim is on but the ray is NOT following "
                "the hand - %s. The shared ray is unavailable; "
                "native firing retains its original direction.",
                g_followWhy);
    }

    // VR-189: THE OTHER-ITEMS OFFSET. Everything but the pistol and the crossbow
    // aims along the ray turned by one global angle in the controller's own frame.
    // Turned HERE, before both publications, so the dot and the shot stay one ray.
    {
        static int kindWas = -1; static bool usedWas = false;
        static int xbowWas = -1;
        const int kind = dvr::hands::aim_item_kind(hand);
        const int who = dvr::hands::player_is_daud() ? 1 : 0;
        const bool xbow = kind == 1 && dvr::hands::aim_item_is_crossbow(hand);
        const float xbX = g_config.xbowXDeg[who], xbY = g_config.xbowYDeg[who];
        int xbowUsed = 0;
        const int cat = dvr::hands::aim_item_category(hand);
        bool own = cat >= 0 && cat < kItemCats && g_config.itemOwn[who][cat];
        const bool want = g_config.otherXDeg != 0 || g_config.otherYDeg != 0;
        bool used = false;
        g_ray.baseOk = false;
        if (g_ray.ok && sample.aimValid) {
            float q[4] = { sample.aimQuat[0], sample.aimQuat[1], sample.aimQuat[2], sample.aimQuat[3] };
            const float n = std::sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
            if (n > 0.5f) {
                for (float& c : q) c /= n;
                const float ax[3] = {1, 0, 0}, ay[3] = {0, 1, 0};
                dvr::xrmath::quat_rotate(q[0], q[1], q[2], q[3], ax, g_ray.offRightXr);
                dvr::xrmath::quat_rotate(q[0], q[1], q[2], q[3], ay, g_ray.offUpXr);
                for (int i = 0; i < 3; ++i) g_ray.baseDirXr[i] = g_ray.dirXr[i];
                g_ray.baseOk = true;   // published whether or not the offset applies (the carry hold uses it)
                const uint64_t alignAt = g_alignAtMs.load();
                if (alignAt && now >= alignAt && g_alignMode.load() == 4) {
                    g_alignAtMs.store(0);   // hand angle: the script lane applies it (g_mpFreezeGrab)
                    const int who = dvr::hands::player_is_daud() ? 1 : 0;
                    if (g_config.unifiedAim) {}   // the one aim stays; only the hand turned
                    else if (xbow) { g_config.xbowXDeg[who] = g_config.xbowYDeg[who] = 0; }
                    else if (cat >= 0 && cat < kItemCats) {
                        g_config.itemOwn[who][cat] = true; g_config.itemXDeg[who][cat] = g_config.itemYDeg[who][cat] = 0;
                    }
                    g_alignSave.store(true);
                    _snprintf(g_alignMsg, sizeof(g_alignMsg), "%s's hand angle set from your controller; that item's aim offset reset to 0",
                              who ? "Daud" : "Corvo");
                }
                const int amode = g_alignMode.load();
                if (alignAt && now >= alignAt && amode == 0) {
                    g_alignAtMs.store(0);
                    const float fz[3] = {0, 0, -1};
                    float t[3];
                    if (amode == 5) {   // toward the locked dot, from where the ray starts now
                        for (int i = 0; i < 3; ++i) t[i] = g_lockP[i] - g_ray.originXr[i];
                        const float tn = std::sqrt(t[0]*t[0] + t[1]*t[1] + t[2]*t[2]);
                        for (int i = 0; i < 3; ++i) t[i] /= (tn > 1e-4f ? tn : 1.0f);
                    } else
                    dvr::xrmath::quat_rotate(q[0], q[1], q[2], q[3], fz, t);   // where the controller points
                    // Solve X/Y so that turn_offset_yx(base) lands on t: coarse grid, then a fine one.
                    auto err = [&](float x, float y) {
                        float v[3] = { g_ray.baseDirXr[0], g_ray.baseDirXr[1], g_ray.baseDirXr[2] };
                        turn_offset_yx(v, g_ray.offRightXr, g_ray.offUpXr, x, y);
                        return v[0]*t[0] + v[1]*t[1] + v[2]*t[2];
                    };
                    float bx = 0, by = 0, best = -2;
                    for (int y = -90; y <= 90; ++y) for (int x = -90; x <= 90; ++x) {
                        const float d = err((float)x, (float)y);
                        if (d > best) { best = d; bx = (float)x; by = (float)y; }
                    }
                    const float cx = bx, cy = by;
                    for (int j = -20; j <= 20; ++j) for (int i = -20; i <= 20; ++i) {
                        const float x = cx + i * 0.05f, y = cy + j * 0.05f, d = err(x, y);
                        if (d > best) { best = d; bx = x; by = y; }
                    }
                    const float missDeg = std::acos(best < -1 ? -1 : best > 1 ? 1 : best) * 57.2957795f;
                    bx = std::round(bx * 10.0f) / 10.0f; by = std::round(by * 10.0f) / 10.0f;
                    if (g_config.unifiedAim) { g_config.unifiedXDeg = bx; g_config.unifiedYDeg = by; }
                    else if (xbow) { g_config.xbowXDeg[who] = bx; g_config.xbowYDeg[who] = by; }
                    else if (cat >= 0 && cat < kItemCats) {
                        g_config.itemOwn[who][cat] = true;
                        g_config.itemXDeg[who][cat] = bx; g_config.itemYDeg[who][cat] = by;
                    }
                    const char* what = g_config.unifiedAim ? "ONE aim for everything" : xbow ? "crossbow" :
                                       (cat >= 0 && cat < kItemCats) ? item_cat_key(cat) : "nothing (item unknown)";
                    _snprintf(g_alignMsg, sizeof(g_alignMsg), "%s's %s aligned: X %+.1f Y %+.1f (residual %.2f deg)",
                              who ? "Daud" : "Corvo", what, bx, by, missDeg);
                    DVR_INFO("crosshair/align: %s - the dot now lies on the controller's own pointing axis", g_alignMsg);
                    if (g_config.unifiedAim || xbow || (cat >= 0 && cat < kItemCats)) g_alignSave.store(true);
                }
                own = cat >= 0 && cat < kItemCats && g_config.itemOwn[who][cat];
                if (g_config.unifiedAim) {
                    // ONE aim: the controller's axis and the one offset, nothing per item.
                    turn_offset_yx(g_ray.dirXr, g_ray.offRightXr, g_ray.offUpXr,
                                   g_config.unifiedXDeg, g_config.unifiedYDeg);
                } else if (own) {
                    // This item's own offset, for this character, instead of the
                    // other-items one. Y then X, so X stays sideways (the crossbow's rule).
                    turn_offset_yx(g_ray.dirXr, g_ray.offRightXr, g_ray.offUpXr,
                                   g_config.itemXDeg[who][cat], g_config.itemYDeg[who][cat]);
                } else if (want && kind == 2) {
                    turn_offset(g_ray.dirXr, g_ray.offRightXr, g_ray.offUpXr, g_config.otherXDeg, g_config.otherYDeg);
                    used = true;
                }
                // The crossbow's own offset, per character. The bolt is launched at the
                // dot, so turning the ray here moves both.
                if (!g_config.unifiedAim && xbow && (g_config.xbowXDeg[who] != 0 || g_config.xbowYDeg[who] != 0)) {
                    turn_offset_yx(g_ray.dirXr, g_ray.offRightXr, g_ray.offUpXr, g_config.xbowXDeg[who], g_config.xbowYDeg[who]);
                    xbowUsed = 1 + who;
                }
            }
        }
        if (kind != kindWas || used != usedWas) {
            DVR_INFO("crosshair: the aiming hand holds %s - the other-items offset (%+.1f, %+.1f deg) is %s",
                     kind == 1 ? "a PISTOL or a CROSSBOW" : kind == 2 ? "another item" : "an UNKNOWN item (no equipment read yet)",
                     g_config.otherXDeg, g_config.otherYDeg,
                     used ? "APPLIED" : !want ? "zero" : kind == 1 ? "skipped (their aim is kept)" :
                     kind == 0 ? "skipped until the item is known" : "not applied (no valid ray)");
            kindWas = kind; usedWas = used;
        }
        {
            static int ownWas = -2;
            const int ownNow = own ? who * 16 + cat : -1;
            if (ownNow != ownWas) {
                if (own) DVR_INFO("crosshair: %s's own aim for '%s' APPLIED (%+.1f, %+.1f deg)", who ? "Daud" : "Corvo",
                                  item_cat_key(cat), g_config.itemXDeg[who][cat], g_config.itemYDeg[who][cat]);
                else DVR_INFO("crosshair: no per-item aim for this item (category %d) - the shared rule applies", cat);
                ownWas = ownNow;
            }
        }
        if (xbowUsed != xbowWas) {
            DVR_INFO("crosshair: crossbow offset %s", xbowUsed == 0 ? "not applied" :
                     xbowUsed == 2 ? "APPLIED for Daud" : "APPLIED for Corvo");
            xbowWas = xbowUsed;
        }
    }

    FireFrame frame;
    frame.ray = g_ray; frame.distanceM = g_config.distanceM;
    dvr::vr::HeadPose fireHead;
    if (g_ray.ok && dvr::vr::peek_head_pose(fireHead)) {
        frame.headValid = true;
        frame.headPos[0] = fireHead.px; frame.headPos[1] = fireHead.py; frame.headPos[2] = fireHead.pz;
        frame.headQuat[0] = fireHead.qx; frame.headQuat[1] = fireHead.qy;
        frame.headQuat[2] = fireHead.qz; frame.headQuat[3] = fireHead.qw;
    }
    { std::lock_guard<std::mutex> lock(g_fireMutex); g_fireFrame = frame; }
    // controlDot never reaches this publication: it is built in the runtime from the
    // located views, so it cannot borrow the hand ray's freshness or its validity.
    // VR-166: the reticle row (the cook ring) rides this dot; while it draws, the dot
    // steps aside so the gauge is not covered.
    {
        float pt[3] = { g_ray.originXr[0] + g_config.distanceM * g_ray.dirXr[0],
                        g_ray.originXr[1] + g_config.distanceM * g_ray.dirXr[1],
                        g_ray.originXr[2] + g_config.distanceM * g_ray.dirXr[2] };
        dvr::hudlayout::set_aim_point(g_ray.ok && gameplay, pt, g_config.distanceM, hand);
    }
    const bool gaugeUp = dvr::hudlayout::reticle_on_aim() &&
                         dvr::hudlayout::element_drawing(dvr::hudlayout::ElReticle);
    static bool gaugeWas = false;
    if (gaugeUp != gaugeWas) {
        gaugeWas = gaugeUp;
        DVR_INFO("crosshair: a centred HUD gauge is %s the aim dot - the dot is %s",
                 gaugeUp ? "ON" : "off", gaugeUp ? "hidden" : "back");
    }
    const bool dotNow = g_config.dot && !gaugeUp;
    auto out = visual(g_ray, dotNow, g_config.laser, g_config.distanceM, g_config.sizeDeg);
    if (g_config.bothPoses) {
        // BOTH rays, with the two ENDPOINTS published first so a tight layer
        // budget cannot drop the second one and hide half the comparison.
        // The fat dot and beam are the AIM pose, the small ones the GRIP pose.
        const Ray gripRay = from_pose(hand, sample.gripValid, sample.gripPos,
                                      sample.gripQuat, sample.generation, sample.stampMs, now);
        out = visual(g_ray, g_config.dot, false, g_config.distanceM, g_config.sizeDeg);
        visual_append(out, gripRay, g_config.dot, false, g_config.distanceM,
                      g_config.sizeDeg * 0.6f);
        visual_append(out, g_ray, false, g_config.laser, g_config.distanceM, g_config.sizeDeg);
        visual_append(out, gripRay, false, g_config.laser, g_config.distanceM,
                      g_config.sizeDeg * 0.6f);
        out.enabled = g_config.dot || g_config.laser;
        out.valid = g_ray.ok;
        out.generation = g_ray.gen; out.sampleMs = g_ray.sampleMs;
    }
    // A carry hands the arms back to the game (Arms.1.StatePlayerGrabMovable=1), which
    // used to blank the dot too. The carried object is thrown along this ray (VR-181),
    // so the dot stays while carrying; every other handback still hides it.
    {
        const dvr::anim::Snapshot s = dvr::anim::snapshot();
        bool carrying = false;
        for (int i = 0; s.valid && i < 3; ++i) carrying |= !std::strcmp(s.state[i], "StatePlayerGrabMovable");
        static bool carryWas = false;
        if (carrying != carryWas) {
            carryWas = carrying;
            DVR_INFO("crosshair: %s - the dot stays up while an object is carried (it is thrown along this ray)",
                     carrying ? "carrying an object" : "carry ended");
        }
        if (!carrying && (dvr::anim::active() || dvr::anim::weight() < 1.0f)) out = {};
    }
    // 2026-11-21 ALIGN TARGET: while an align is armed, show what it aligns TO. The small dot
    // and beam are the controller's own pointing axis; the big dot is the current aim. The
    // squeeze moves the big dot onto the small one. Shown even when the dot is off or an
    // animation owns the arms, because without it the tester could not see the target.
    if ((align_armed() || g_alignAtMs.load()) && g_alignMode.load() == 4) {
        // HAND ANGLE v2: the aim is locked - a dot and a line from the hand to it - and the hand turns.
        if (!g_lockHave && g_ray.ok) {
            for (int i = 0; i < 3; ++i) g_lockP[i] = g_ray.originXr[i] + g_config.distanceM * g_ray.dirXr[i];
            g_lockHave = true;
        }
        Ray line; line.ok = g_lockHave && g_ray.ok; line.gen = g_ray.gen; line.sampleMs = g_ray.sampleMs;
        float d[3], len = 0;
        for (int i = 0; i < 3; ++i) { d[i] = g_lockP[i] - g_ray.originXr[i]; len += d[i]*d[i]; }
        len = std::sqrt(len);
        for (int i = 0; i < 3; ++i) { line.originXr[i] = g_ray.originXr[i]; line.dirXr[i] = len > 1e-4f ? d[i] / len : g_ray.dirXr[i]; }
        const float dist = (len > 0.5f && len < 50.0f) ? len : g_config.distanceM;
        out = visual(line, true, true, dist, g_config.sizeDeg * 1.3f);
        out.enabled = true; out.valid = line.ok;
        out.generation = g_ray.gen; out.sampleMs = g_ray.sampleMs;
    } else if ((align_armed() || g_alignAtMs.load()) && g_alignMode.load() == 5) {
        // AIM: the dot is locked where it was; the small dot and beam are where the item aims now.
        if (!g_lockHave && g_ray.ok) {
            for (int i = 0; i < 3; ++i) g_lockP[i] = g_ray.originXr[i] + g_config.distanceM * g_ray.dirXr[i];
            g_lockHave = true;
        }
        Ray lock; lock.ok = g_lockHave; lock.gen = g_ray.gen; lock.sampleMs = g_ray.sampleMs;
        for (int i = 0; i < 3; ++i) { lock.dirXr[i] = g_ray.dirXr[i]; lock.originXr[i] = g_lockP[i] - g_config.distanceM * g_ray.dirXr[i]; }
        out = visual(lock, true, false, g_config.distanceM, g_config.sizeDeg * 1.4f);
        visual_append(out, g_ray, true, true, g_config.distanceM, g_config.sizeDeg * 0.6f);
        out.enabled = true; out.valid = g_lockHave;
        out.generation = g_ray.gen; out.sampleMs = g_ray.sampleMs;
        // 2026-11-22: the squeeze is solved HERE, beside the lock (the first version solved it in
        // the offset block and never ran in the tester's run: the dot stayed locked after the grip).
        const uint64_t at = g_alignAtMs.load();
        if (at && now >= at && g_lockHave && g_ray.baseOk) {
            g_alignAtMs.store(0);
            float t[3];
            for (int i = 0; i < 3; ++i) t[i] = g_lockP[i] - g_ray.originXr[i];
            const float tn = std::sqrt(t[0]*t[0] + t[1]*t[1] + t[2]*t[2]);
            for (int i = 0; i < 3; ++i) t[i] /= (tn > 1e-4f ? tn : 1.0f);
            auto err = [&](float x, float y) {
                float v[3] = { g_ray.baseDirXr[0], g_ray.baseDirXr[1], g_ray.baseDirXr[2] };
                turn_offset_yx(v, g_ray.offRightXr, g_ray.offUpXr, x, y);
                return v[0]*t[0] + v[1]*t[1] + v[2]*t[2];
            };
            float bx = 0, by = 0, best = -2;
            for (int y = -90; y <= 90; ++y) for (int x = -90; x <= 90; ++x) {
                const float d = err((float)x, (float)y);
                if (d > best) { best = d; bx = (float)x; by = (float)y; }
            }
            const float cx = bx, cy = by;
            for (int j = -20; j <= 20; ++j) for (int i = -20; i <= 20; ++i) {
                const float x = cx + i * 0.05f, y = cy + j * 0.05f, d = err(x, y);
                if (d > best) { best = d; bx = x; by = y; }
            }
            bx = std::round(bx * 10.0f) / 10.0f; by = std::round(by * 10.0f) / 10.0f;
            const int who = dvr::hands::player_is_daud() ? 1 : 0;
            const int cat = dvr::hands::aim_item_category(hand);
            const bool xbowNow = cat == 6;
            const char* what = "nothing (item unknown)";
            if (g_config.unifiedAim) { g_config.unifiedXDeg = bx; g_config.unifiedYDeg = by; what = "ONE aim for everything"; }
            else if (xbowNow) { g_config.xbowXDeg[who] = bx; g_config.xbowYDeg[who] = by; what = "crossbow"; }
            else if (cat >= 0 && cat < kItemCats) {
                g_config.itemOwn[who][cat] = true; g_config.itemXDeg[who][cat] = bx; g_config.itemYDeg[who][cat] = by;
                what = item_cat_key(cat);
            }
            const float missDeg = std::acos(best < -1 ? -1 : best > 1 ? 1 : best) * 57.2957795f;
            _snprintf(g_alignMsg, sizeof(g_alignMsg), "%s's %s aim set: X %+.1f Y %+.1f (residual %.2f deg)",
                      who ? "Daud" : "Corvo", what, bx, by, missDeg);
            DVR_INFO("crosshair/align: %s - aimed at the locked dot", g_alignMsg);
            if (std::strcmp(what, "nothing (item unknown)")) g_alignSave.store(true);
        }
    } else if (align_armed() || g_alignAtMs.load()) {
        const Ray target = from_pose(hand, sample.aimValid, sample.aimPos, sample.aimQuat,
                                     sample.generation, sample.stampMs, now);
        out = visual(g_ray, true, false, g_config.distanceM, g_config.sizeDeg * 1.3f);
        visual_append(out, target, true, false, g_config.distanceM, g_config.sizeDeg * 0.6f);
        visual_append(out, target, false, true, g_config.distanceM, g_config.sizeDeg * 0.6f);
        out.enabled = true;
        out.valid = g_ray.ok || target.ok;
        out.generation = g_ray.gen; out.sampleMs = g_ray.sampleMs;
    }
    {
        const uint64_t at = g_alignAtMs.load();
        if (at && now > at + 1500) {
            g_alignAtMs.store(0);
            _snprintf(g_alignMsg, sizeof(g_alignMsg), "adjust could not be applied (mode %d, ray %s, base %d, lock %d) - nothing changed",
                      g_alignMode.load(), g_ray.why, (int)g_ray.baseOk, (int)g_lockHave);
            DVR_WARN("crosshair/align: %s", g_alignMsg);
        }
    }
    dvr::vr::set_aim_visual(out);
    if (std::strcmp(g_lastWhy, g_ray.why)) {
        DVR_INFO("crosshair: ray %s (hand=%s, gen=%u); %s", g_ray.why,
                 hand ? "right" : "left", g_ray.gen,
                 !armed || !gameplay ? "zero visuals expected while off/in menus" : "renderer outcomes follow on beat");
        g_lastWhy = g_ray.why;
    }
    if (!armed || now - g_lastBeat < 1000) return;
    g_lastBeat = now;
    const Ray grip = from_pose(hand, sample.gripValid, sample.gripPos, sample.gripQuat,
                               sample.generation, sample.stampMs, now);
    float angle = -1;
    if (g_ray.ok && grip.ok) {
        float d = 0; for (int i = 0; i < 3; ++i) d += g_ray.dirXr[i] * grip.dirXr[i];
        angle = std::acos(d < -1 ? -1.0f : d > 1 ? 1.0f : d) * 57.2957795f;
    }
    const auto s = dvr::vr::aim_visual_stats();
    // The RAW XR direction is not what the eye measures: a dot placed in LOCAL
    // space appears at the angle off the HEAD, so the head-relative pair is the
    // number a report of "45 degrees left" can be compared against. A raw -34
    // with the head yawed 22 left is a head-relative -12 and the two readings
    // have been confused once already.
    // TWO head-relative bearings, because they are different quantities and the
    // difference between them matters:
    //   dirAz/dirEl  - where the controller POINTS, the ray turned into the head's
    //                  frame. This is what "point it straight ahead and it should
    //                  read zero" is about.
    //   dotAz/dotEl  - where the DOT APPEARS, the bearing of the dot's own position
    //                  seen from the head. The dot sits at the controller's position
    //                  plus the ray, and the controller is not at the eye, so this
    //                  differs from the pointing direction by the hand's offset -
    //                  up to about atan(|hand - head| / distance). THIS is the one
    //                  the tester's eyes measure against the control dot.
    // The head-anchored control dot is at bearing 0 by construction and has been
    // confirmed in a headset to sit on the game's own crosshair, so dotAz/dotEl is
    // the predicted separation between the two dots, in degrees, and the tester's
    // report either matches it or refutes it.
    float dirAz = 0, dirEl = 0, dotAz = 0, dotEl = 0; bool haveRel = false;
    dvr::vr::HeadPose head;
    if (g_ray.ok && dvr::vr::peek_head_pose(head)) {
        const float fwdLocal[3] = {0, 0, -1}, upW[3] = {0, 1, 0};
        float hf[3]; dvr::xrmath::quat_rotate(head.qx, head.qy, head.qz, head.qw, fwdLocal, hf);
        float right[3] = {hf[1]*upW[2]-hf[2]*upW[1], hf[2]*upW[0]-hf[0]*upW[2],
                          hf[0]*upW[1]-hf[1]*upW[0]};
        float rn = std::sqrt(right[0]*right[0]+right[1]*right[1]+right[2]*right[2]);
        if (rn > 0.2f) {
            for (int i = 0; i < 3; ++i) right[i] /= rn;
            float up[3] = {right[1]*hf[2]-right[2]*hf[1], right[2]*hf[0]-right[0]*hf[2],
                           right[0]*hf[1]-right[1]*hf[0]};
            const float headPos[3] = {head.px, head.py, head.pz};
            // The dot's position is exactly what visual() publishes for the endpoint.
            const float dotPos[3] = {
                g_ray.originXr[0] + g_config.distanceM * g_ray.dirXr[0],
                g_ray.originXr[1] + g_config.distanceM * g_ray.dirXr[1],
                g_ray.originXr[2] + g_config.distanceM * g_ray.dirXr[2]};
            float toDot[3] = {dotPos[0]-headPos[0], dotPos[1]-headPos[1], dotPos[2]-headPos[2]};
            const float dn = std::sqrt(toDot[0]*toDot[0]+toDot[1]*toDot[1]+toDot[2]*toDot[2]);
            auto bearing = [&](const float v[3], float& az, float& el) {
                float f = 0, rr = 0, uu = 0;
                for (int i = 0; i < 3; ++i) {
                    f += v[i]*hf[i]; rr += v[i]*right[i]; uu += v[i]*up[i];
                }
                az = std::atan2(rr, f) * 57.2957795f;
                el = std::asin(uu < -1 ? -1.0f : uu > 1 ? 1.0f : uu) * 57.2957795f;
            };
            bearing(g_ray.dirXr, dirAz, dirEl);
            if (dn > 0.05f) {
                for (int i = 0; i < 3; ++i) toDot[i] /= dn;
                bearing(toDot, dotAz, dotEl);
                haveRel = true;
            }
        }
    }
    DVR_INFO("crosshair: ray source = %s. The ladder is the measured model axis "
             "first, then the controller ray carried by the hand trim, and it never "
             "falls back to the head: a weapon with no measurable geometry is still "
             "held in a tracked hand. A weapon whose mesh the geometry reader cannot "
             "take - the pistol's is far past its vertex limit - therefore still aims "
             "where it is pointed.",
             g_modelRayUsed ? "MEASURED MODEL AXIS"
                            : (g_config.modelRay ? "controller ray (no measured axis "
                                                   "for this weapon)"
                                                 : "controller ray (model ray off)"));
    DVR_INFO("crosshair: follow-hand-trim %s - %s (calibration revision %u). When "
             "this is following, the dot, the beam and the native shot all move with "
             "the hand trim because they consume ONE published ray; when it is not, "
             "the shared ray may be refused. It does not make the beam and the bolt the "
             "same line: the bolt still starts at the engine's own spawn point.",
             g_config.followHandTrim ? "ENABLED" : "off",
             g_followUsed ? "following the hand" : g_followWhy, g_followRev);
    DVR_INFO("modelray: %s; ray=%s; model axis is derived from held bolt geometry, not AIM pose",
             g_config.modelRay ? "ENABLED" : "off", g_ray.why);
    DVR_INFO("crosshair: POINTS az %+.1f el %+.1f deg | DOT APPEARS az %+.1f el %+.1f deg "
             "(%s; positive az is the head's RIGHT, and the head-anchored control dot is "
             "at 0,0 by construction). DOT APPEARS is the separation between the two dots "
             "the headset shows, so it is the prediction this run can refute; POINTS is "
             "where the controller aims and should read near 0,0 when it is sighted along "
             "the line of sight. They differ by the hand's offset from the eye, which is "
             "geometry and not an error. Neither is the RAW XR direction below - that is "
             "in LOCAL space and carries the head's own yaw.",
             dirAz, dirEl, dotAz, dotEl,
             haveRel ? "measured" : "UNAVAILABLE - no ray, no head pose, or the dot is at "
                                    "the head: every number on this line is meaningless");
    DVR_INFO("crosshair: hand=%s gen=%u age=%llu ms ray=%s aim=(%+.3f,%+.3f,%+.3f) "
             "grip=(%+.3f,%+.3f,%+.3f) aimGripDeg=%.2f (-1=unavailable; near zero is possible, not proof of aliasing) "
             "fixed=%.2fm axisSource: see modelray status "
             "window publish=%u submit=%u dot=%u beam=%u renderer=%s",
             hand ? "right" : "left", g_ray.gen, sample.stampMs ? now-sample.stampMs : 0,
             g_ray.why, g_ray.dirXr[0], g_ray.dirXr[1], g_ray.dirXr[2],
             grip.dirXr[0], grip.dirXr[1], grip.dirXr[2], angle, g_config.distanceM,
             s.publishes-g_previous.publishes, s.submitted-g_previous.submitted,
             s.dotFrames-g_previous.dotFrames, s.beamFrames-g_previous.beamFrames,
             dvr::vr::aim_visual_result_name(s.last));
    // Bounded enumeration of all outcomes, so an intermittently refused builder
    // cannot hide behind a later successful present. No per-present log spam.
    char reasons[512] = {}; int used = 0;
    for (int i = 0; i < (int)dvr::vr::AimVisualResult::Count; ++i) {
        const uint32_t n = s.outcomes[i] - g_previous.outcomes[i];
        if (n && used < (int)sizeof(reasons)-80)
            used += std::snprintf(reasons+used, sizeof(reasons)-used, " %s=%u;",
                dvr::vr::aim_visual_result_name((dvr::vr::AimVisualResult)i), n);
    }
    DVR_INFO("crosshair: renderer window:%s (pair-await is expected; submitted counts successful xrEndFrame, not visibility)",
             reasons[0] ? reasons : " none; zero is expected with no submit opportunities");
    g_previous = s;
}
void command(const char* args) {
    char a[32] = {}, b[32] = {}, extra[32] = {};
    std::sscanf(args, "%31s %31s %31s", a, b, extra);
    auto cfg = config(); bool changed = false;
    if (!extra[0]) {
        if ((!std::strcmp(a,"dot") || !std::strcmp(a,"laser")) &&
            (!std::strcmp(b,"on") || !std::strcmp(b,"off"))) {
            (a[0]=='d' ? cfg.dot : cfg.laser) = !std::strcmp(b,"on"); changed = true;
        } else if (!std::strcmp(a,"follow") &&
               (!std::strcmp(b,"on") || !std::strcmp(b,"off"))) {
        cfg.followHandTrim = !std::strcmp(b,"on"); changed = true;
    } else if (!std::strcmp(a,"control") &&
                   (!std::strcmp(b,"on") || !std::strcmp(b,"off"))) {
            cfg.controlDot = !std::strcmp(b,"on"); changed = true;
        } else if (!std::strcmp(a,"hand") && (!std::strcmp(b,"left") || !std::strcmp(b,"right"))) {
            cfg.hand = !std::strcmp(b,"right"); changed = true;
        } else if ((!std::strcmp(a,"distance") || !std::strcmp(a,"size")) && b[0]) {
            char trailing; float value;
            if (std::sscanf(b,"%f%c",&value,&trailing)==1) {
                (a[0]=='d' ? cfg.distanceM : cfg.sizeDeg)=value; changed=true;
            }
        } else if ((!a[0] || !std::strcmp(a,"status")) && !b[0]) { log_status(); return; }
    }
    if (changed) configure(cfg,"command seam");
    else DVR_WARN("crosshair: status | dot on|off | laser on|off | control on|off | "
                  "follow on|off | "
                  "hand left|right | distance 0.5..50 | size 0.05..2");
    log_status();
}
// VR-141: the reticle's look lives in the HUD tab. Every change is saved at once.
bool draw_reticle_ui() {
    namespace ov = dvr::ovl;
    auto cfg = config(); bool changed = false;
    changed |= dvr::ovl::checkbox("Show the reticle", &cfg.dot);
    ov::tip("A dot at a fixed distance along where your hand aims. The aim follows it.");
    changed |= dvr::ovl::slider_float("Reticle distance (m)", &cfg.distanceM, 0.5f, 50.0f, "%.1f");
    ov::tip("How far along the aim the dot sits. It does not stop at walls.");
    changed |= dvr::ovl::slider_float("Reticle size (degrees)", &cfg.sizeDeg, 0.05f, 2.0f, "%.2f");
    ov::tip("How big the dot looks, whatever its distance.");
    changed |= dvr::ovl::slider_int("Red", &cfg.rgb[0], 0, 255);
    changed |= dvr::ovl::slider_int("Green", &cfg.rgb[1], 0, 255);
    changed |= dvr::ovl::slider_int("Blue", &cfg.rgb[2], 0, 255);
    ImGui::ColorButton("##reticle", ImVec4(cfg.rgb[0] / 255.f, cfg.rgb[1] / 255.f, cfg.rgb[2] / 255.f, 1.f));
    ImGui::SameLine();
    if (dvr::ovl::button("White")) { cfg.rgb[0] = cfg.rgb[1] = cfg.rgb[2] = 255; changed = true; }
    // VR-189: one position for every item except the two guns.
    ImGui::SeparatorText("Reticle position: everything but the pistol and crossbow");
    changed |= dvr::ovl::slider_float("Other items X (deg)", &cfg.otherXDeg, -90.0f, 90.0f, "%+.1f");
    ov::tip("Turns the aim left or right of the controller for powers, grenades, the sword and the "
            "rest. The pistol and crossbow keep their own aim.");
    changed |= dvr::ovl::slider_float("Other items Y (deg)", &cfg.otherYDeg, -90.0f, 90.0f, "%+.1f");
    if (dvr::ovl::button("Centre other items")) { cfg.otherXDeg = cfg.otherYDeg = 0; changed = true; }
    ImGui::SameLine();
    if (dvr::ovl::button("Reset to default")) { cfg.otherXDeg = 0.0f; cfg.otherYDeg = -48.0f; changed = true; }
    ov::tip("The tested position (0, -48).");
    // Per character: Daud's wrist crossbow (the story DLCs) sits differently from Corvo's.
    {
        const int who = dvr::hands::player_is_daud() ? 1 : 0;
        ImGui::SeparatorText("Crossbow aim offset (dot and bolt move together)");
        ImGui::TextDisabled("Playing as %s now. Each character keeps its own offset.", who ? "Daud" : "Corvo");
        if (who) ImGui::TextDisabled(dvr::hands::model_ray_is_daud_own(0) || dvr::hands::model_ray_is_daud_own(1)
                                     ? "Daud's wristbow line is measured from his own bolt."
                                     : "Daud's wristbow line is not measured yet (using Corvo's): load a regular bolt.");
        static const char* kWho[2] = { "Corvo", "Daud" };
        for (int c = 0; c < 2; ++c) {
            ImGui::PushID(c);
            char lx[64], ly[64];
            _snprintf(lx, sizeof(lx), "%s crossbow X (deg)%s", kWho[c], c == who ? "  <- now" : "");
            _snprintf(ly, sizeof(ly), "%s crossbow Y (deg)", kWho[c]);
            changed |= dvr::ovl::slider_float(lx, &cfg.xbowXDeg[c], -90.0f, 90.0f, "%+.1f");
            ov::tip("Positive moves the dot and the bolt to the right of where the crossbow points.");
            changed |= dvr::ovl::slider_float(ly, &cfg.xbowYDeg[c], -90.0f, 90.0f, "%+.1f");
            ov::tip("Positive moves the dot and the bolt up.");
            char lr[48]; _snprintf(lr, sizeof(lr), "Centre %s crossbow", kWho[c]);
            if (dvr::ovl::button(lr)) { cfg.xbowXDeg[c] = cfg.xbowYDeg[c] = 0; changed = true; }
            ImGui::PopID();
        }
    }
    ImGui::SeparatorText("One aim for everything");
    changed |= ov::checkbox("Use ONE aim for all weapons and powers", &cfg.unifiedAim);
    ov::tip("Every weapon, power and gadget, for Corvo and Daud, aims along your controller's own pointing "
            "direction plus the one offset below. Overrides the crossbow and per-item offsets (they are kept "
            "for when this is off). Then angle each hand or weapon to match with F10 Hands > ADJUST HAND ANGLE.");
    if (cfg.unifiedAim) {
        changed |= ov::slider_float("One aim X (deg)", &cfg.unifiedXDeg, -90.0f, 90.0f, "%+.1f");
        changed |= ov::slider_float("One aim Y (deg)", &cfg.unifiedYDeg, -90.0f, 90.0f, "%+.1f");
        if (ov::button("Back to the controller's own aim (0, 0)")) { cfg.unifiedXDeg = cfg.unifiedYDeg = 0; changed = true; }
        ImGui::TextDisabled("ADJUST AIM above now tunes this one aim.");
    }
    // Per item, per character: an item with "own aim" ticked uses its own offset
    // instead of the other-items one above.
    if (ImGui::CollapsingHeader("Advanced: aim per item and per character")) {
        static int editWho = -1;
        const int whoNow = dvr::hands::player_is_daud() ? 1 : 0;
        if (editWho < 0) editWho = whoNow;
        ImGui::TextDisabled("Editing:"); ImGui::SameLine();
        ov::radio_button("Corvo", &editWho, 0); ImGui::SameLine();
        ov::radio_button("Daud", &editWho, 1);
        ImGui::SameLine(); ImGui::TextDisabled("(playing as %s)", whoNow ? "Daud" : "Corvo");
        const int catNow = dvr::hands::aim_item_category(0);
        for (int c = 0; c < kItemCats; ++c) {
            ImGui::PushID(100 + c);
            char lb[96]; _snprintf(lb, sizeof(lb), "%s: own aim%s", item_cat_label(c),
                                   (editWho == whoNow && c == catNow) ? "  <- in hand" : "");
            changed |= ov::checkbox(lb, &cfg.itemOwn[editWho][c]);
            ov::tip("Off: uses the other-items position (the pistol: none). On: the two sliders below.");
            if (cfg.itemOwn[editWho][c]) {
                changed |= ov::slider_float("X (deg)", &cfg.itemXDeg[editWho][c], -90.0f, 90.0f, "%+.1f");
                ov::tip("Positive moves the dot and the aim to the right.");
                changed |= ov::slider_float("Y (deg)", &cfg.itemYDeg[editWho][c], -90.0f, 90.0f, "%+.1f");
                ov::tip("Positive moves the dot and the aim up.");
            }
            ImGui::PopID();
        }
    }
    if (changed) configure(cfg, "F10 Aim");
    return changed;
}
void draw_ui() {
    namespace ov = dvr::ovl;
    auto cfg = config(); bool changed = false;
    changed |= dvr::ovl::checkbox("Ray follows the hand trim", &cfg.followHandTrim);
    ov::tip("The dot and shot move with the hand position adjustments. Leave on.");
    changed |= dvr::ovl::checkbox("Ray from loaded bolt geometry", &cfg.modelRay);
    ov::tip("Aims along the measured crossbow bolt, so the dot lines up with the weapon. Leave on.");
    changed |= dvr::ovl::checkbox("Control dot (head-anchored, no controller)", &cfg.controlDot);
    ov::tip("An instrument: a larger dot straight ahead of your head, which must land on the centre "
            "of the game's image. Off for play.");
    if (changed) configure(cfg, "F10 Aim");
    ImGui::TextDisabled("Ray: %s. Renderer: %s.", g_ray.why,
        dvr::vr::aim_visual_result_name(dvr::vr::aim_visual_stats().last));
}
void status(dvr::status::Writer& w) {
    const auto s = dvr::vr::aim_visual_stats();
    w.obj("crosshair"); w.kv("dot",g_config.dot); w.kv("laser",g_config.laser);
    w.kv("hand",g_config.hand ? "right" : "left");
    w.kv("controlDot",g_config.controlDot);
    w.kv("followHandTrim",g_config.followHandTrim);
    w.kv("modelRay",g_config.modelRay);
    w.kv("modelRayUsed",g_modelRayUsed);
    w.kv("followingHand",g_followUsed); w.kv("followWhy",g_followWhy);
    {   const auto c = dvr::vr::control_dot_stats();
        w.kv("controlDotFrames",(unsigned long)c.frames);
        w.kv("controlDotsDrawn",(unsigned long)c.dots); }
    w.kv("distanceM",(double)g_config.distanceM); w.kv("sizeDeg",(double)g_config.sizeDeg);
    w.kv("ray",g_ray.why); w.kv("generation",(unsigned long)g_ray.gen);
    w.kv("renderer",dvr::vr::aim_visual_result_name(s.last));
    w.kv("submitted",(unsigned long)s.submitted); w.kv("dotFrames",(unsigned long)s.dotFrames);
    w.kv("beamFrames",(unsigned long)s.beamFrames); w.end_obj();
}
} // namespace dvr::aim
