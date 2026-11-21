// VR-34/VR-57: the sole owner of the new controller aim ray, in XR LOCAL metres.
#pragma once
#include <stdint.h>
#include <cmath>
#include "core/util/xr_math.h"
#include "core/vr/aim_visual.h"
namespace dvr::status { class Writer; }
// VR-57: the hand calibration and grip pose the trim transport needs, published by
// the unity translation unit that owns them. aim_ray.cpp is its own TU and must not
// reach into those statics, nor copy the calibration/default/trim selection logic -
// one accessor keeps the lock, the parity handling and the "which grip does the draw
// actually use" decision in exactly one place.
namespace dvr::hands {
struct TrimSnapshot {
    float    R_C[9];          // grip orientation, XR LOCAL, row major
    float    p0[3];           // grip position, XR LOCAL metres: the untrimmed palm origin
    float    G[9];            // the grip calibration the DRAW uses, parity included
    float    trimRdeg[3];
    float    trimTm[3];       // metres, palm frame
    float    headPos[3]={};
    float    handToWorldScale=1; // palette UU/metre divided by world UU/metre
    uint32_t revision = 0;
    bool     ok = false;      // false = unusable; `why` says which input was missing
    const char* why = "not sampled";
};
// Present lane. Copies scalars under the publisher's lock and returns; it does no
// XR work, no logging and no engine work while holding it.
TrimSnapshot trim_snapshot(int hand);
struct ModelRaySnapshot {
    float originPalm[3]={}, dirPalm[3]={}; // metres, corrected palm frame
    uint64_t sampleMs=0;   // when it was published; NOT a validity window, see latched
    // A LATCHED AXIS IS A CONSTANT, NOT A SAMPLE.
    //
    // The palm-frame ray does not depend on the pose, so once measured it is true for
    // the rest of the session and cannot go stale. Treating it as a sample with a
    // 250 ms window meant it "expired" whenever no weapon draw happened to reach the
    // measurement code, and the guide vanished until the next shot drew a bolt again.
    // The live part of the final ray is the grip pose and trim, which carry their own
    // validity; this part is fixed.
    bool latched=false;
    bool ok=false;
};
ModelRaySnapshot model_ray_snapshot(int hand);
// VR-57: PERSIST THE MEASURED AXIS ACROSS LAUNCHES.
//
// The axis can only be measured from a drawn crossbow bolt, so a session that never
// equips the crossbow never gets one - loading a save with the pistol out left no
// guide at all. The measured ray is a palm-frame constant, which is exactly the kind
// of thing that can be written down, so it is saved on first measurement and
// restored at startup as the fallback.
//
// It survives hand tuning, because it is expressed in the palm frame and that frame
// is rebuilt from the CURRENT trim every time it is used. It does NOT survive a grip
// recalibration, which redefines the frame itself, so the grip it was measured
// against is stored with it and a mismatch discards it.
void preload_model_ray(int hand, const float* originPalm, const float* dirPalm, int who = 0);   // who 0 Corvo, 1 Daud
// Playing as Daud AND his own wristbow axis is measured (not borrowed from Corvo's).
bool model_ray_is_daud_own(int hand);
void forget_model_ray(const char* why);
// VR-189: what the aiming hand holds. 0 = unknown, 1 = a pistol or a crossbow (any
// ammunition, any upgrade, the DLC crossbow), 2 = anything else. Present lane.
int aim_item_kind(int hand);
// The aiming hand holds the crossbow specifically (Corvo's or Daud's), not the pistol.
bool aim_item_is_crossbow(int hand);
// The player pawn is Daud's (the story DLCs). Separate crossbow offsets per character.
bool player_is_daud();
// What the aiming hand holds, as dvr::aim::ItemCat (-1 unknown, 6 the crossbow).
int aim_item_category(int hand);
} // namespace dvr::hands
namespace dvr::aim {
struct Ray {
    bool ok = false;
    int hand = 0;
    float originXr[3] = {}, dirXr[3] = {};
    float upXr[3] = {0, 1, 0};   // VR-181: the controller's own up, for a full hand basis (carried objects)
    // The ray BEFORE the other-items reticle offset, and the controller axes that offset turns
    // about. A consumer that must not move when the reticle is re-tuned (the carried object's
    // hold) rebuilds its own direction from these. baseOk = false when the aim pose was invalid.
    bool baseOk = false;
    float baseDirXr[3] = {}, offRightXr[3] = {1, 0, 0}, offUpXr[3] = {0, 1, 0};
    uint32_t gen = 0;
    uint64_t sampleMs = 0;
    const char* why = "no sample";
};
// Consumers: fixed-distance crosshair endpoint and beam points, by shared DATA.
// Future consumers: projectile, Blink and powers. None is connected in VR-57.
// Game-space conversion and a measured barrel axis do not exist here yet.
inline Ray from_pose(int hand, bool valid, const float pos[3], const float quat[4],
                     uint32_t gen, uint64_t sampleMs, uint64_t now) {
    Ray r; r.hand = hand; r.gen = gen; r.sampleMs = sampleMs;
    if (hand < 0 || hand > 1) { r.why = "invalid hand"; return r; }
    if (!valid) { r.why = "aim pose unavailable"; return r; }
    if (!gen || !sampleMs || now < sampleMs || now - sampleMs > 250) {
        r.why = "input sample stale"; return r;
    }
    float norm = 0;
    for (int i = 0; i < 3; ++i) if (!std::isfinite(pos[i])) {
        r.why = "nonfinite position"; return r;
    }
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(quat[i])) { r.why = "nonfinite orientation"; return r; }
        norm += quat[i] * quat[i];
    }
    if (!std::isfinite(norm) || norm < 0.25f || norm > 4.0f) {
        r.why = "invalid quaternion norm"; return r;
    }
    const float inv = 1.0f / std::sqrt(norm), fwd[3] = {0, 0, -1};
    dvr::xrmath::quat_rotate(quat[0]*inv, quat[1]*inv, quat[2]*inv, quat[3]*inv, fwd, r.dirXr);
    const float up[3] = {0, 1, 0};
    dvr::xrmath::quat_rotate(quat[0]*inv, quat[1]*inv, quat[2]*inv, quat[3]*inv, up, r.upXr);
    for (int i = 0; i < 3; ++i) r.originXr[i] = pos[i];
    r.ok = true; r.why = "ready"; return r;
}
inline void visual_append(dvr::vr::AimVisualConfig& out, const Ray& ray, bool dot,
                          bool beam, float distance, float size);

inline dvr::vr::AimVisualConfig visual(const Ray& ray, bool dot, bool beam,
                                      float distance, float size) {
    dvr::vr::AimVisualConfig out;
    out.enabled = dot || beam; out.valid = ray.ok;
    out.generation = ray.gen; out.sampleMs = ray.sampleMs;
    if (!out.enabled || !out.valid) return out;
    if (!std::isfinite(distance) || distance < 0.5f || distance > 50.0f ||
        !std::isfinite(size) || size < 0.05f || size > 2.0f) { out.valid = false; return out; }
    auto point = [&](float along, float angular, bool endpoint) {
        auto& p = out.points[out.count++]; p.dot = endpoint; p.sizeDeg = angular;
        for (int a = 0; a < 3; ++a) p.pos[a] = ray.originXr[a] + along * ray.dirXr[a];
    };
    if (dot) point(distance, size, true);
    if (beam) for (int i = 0; i < 4; ++i) {
        // End before the endpoint so the two don't overlap. No second pose read.
        const float along = 0.25f * std::pow((distance * 0.8f) / 0.25f, i / 3.0f);
        point(along, size * 0.5f, false);
    }
    return out;
}
// The SECOND ray, for the pose A/B. Same geometry, appended into the same
// publication so both beams are one layer budget and one freshness stamp.
// The tester reports the beam pointing nowhere near the controller while the
// shot derived from the same pose lands roughly right, and reading the code
// has not settled it: drawing the runtime's OTHER pose beside it lets the
// headset name the correct one in one look.
inline void visual_append(dvr::vr::AimVisualConfig& out, const Ray& ray, bool dot,
                          bool beam, float distance, float size) {
    if (!ray.ok || !(dot || beam)) return;
    if (!std::isfinite(distance) || distance < 0.5f || distance > 50.0f ||
        !std::isfinite(size) || size < 0.05f || size > 2.0f) return;
    auto point = [&](float along, float angular, bool endpoint) {
        if (out.count >= dvr::vr::kAimVisualPoints) return;
        auto& p = out.points[out.count++]; p.dot = endpoint; p.sizeDeg = angular;
        for (int a = 0; a < 3; ++a) p.pos[a] = ray.originXr[a] + along * ray.dirXr[a];
    };
    if (dot) point(distance, size, true);
    if (beam) for (int i = 0; i < 4; ++i) {
        const float along = 0.25f * std::pow((distance * 0.8f) / 0.25f, i / 3.0f);
        point(along, size * 0.5f, false);
    }
}

// The other-items offset: turn v about the controller's up by -xDeg, then about its right by yDeg
// (+x right, +y up). One definition, so the ray and anything that re-derives it agree.
inline void turn_offset(float v[3], const float right[3], const float up[3], float xDeg, float yDeg) {
    auto turn = [v](const float* k, float deg) {
        const float a = deg * 0.0174532925f, c = std::cos(a), s = std::sin(a);
        const float kv = k[0]*v[0] + k[1]*v[1] + k[2]*v[2];
        const float x[3] = { k[1]*v[2] - k[2]*v[1], k[2]*v[0] - k[0]*v[2], k[0]*v[1] - k[1]*v[0] };
        for (int i = 0; i < 3; ++i) v[i] = v[i]*c + x[i]*s + k[i]*kv*(1 - c);
    };
    turn(up, -xDeg);
    turn(right, yDeg);
}
// The crossbow's offset: Y first, then X about the up axis TILTED BY THAT Y, so X
// moves the dot straight sideways however far Y has tilted it. turn_offset turns X
// first about the controller's own up; with a large Y that up no longer stands across
// the aim, and X slid the dot diagonally (2026-11-17, the tester: "skewed").
inline void turn_offset_yx(float v[3], const float right[3], const float up[3], float xDeg, float yDeg) {
    auto turn = [](float* w, const float* k, float deg) {
        const float a = deg * 0.0174532925f, c = std::cos(a), s = std::sin(a);
        const float kv = k[0]*w[0] + k[1]*w[1] + k[2]*w[2];
        const float x[3] = { k[1]*w[2] - k[2]*w[1], k[2]*w[0] - k[0]*w[2], k[0]*w[1] - k[1]*w[0] };
        for (int i = 0; i < 3; ++i) w[i] = w[i]*c + x[i]*s + k[i]*kv*(1 - c);
    };
    float u[3] = { up[0], up[1], up[2] };
    turn(v, right, yDeg);
    turn(u, right, yDeg);
    turn(v, u, -xDeg);
}

struct Config { bool dot = false, laser = false; int hand = 0; float distanceM = 8, sizeDeg = 0.69f;   // run490: the tester's size
                int rgb[3] = {255, 255, 255};   // VR-141: dot/beam colour, white by default
                bool bothPoses = false;      // draw the GRIP ray too, at half size
                bool controlDot = false; 
                // VR-57: transport the hand trim onto this ray, so tuning the hand
                // carries the guide and the shot. Off = the AIM pose, untouched.
                bool modelRay = false; bool followHandTrim = false;
                // VR-189: one global reticle offset for everything EXCEPT the pistol and
                // the crossbow, degrees in the controller's frame (+x right, +y up). It
                // turns the shared ray, so the dot and the aim move together.
                float otherXDeg = 0.0f, otherYDeg = -48.0f;
                // The crossbow's own aim offset, per character ([0] Corvo, [1] Daud), degrees
                // in the controller's frame (+x right, +y up). Turns the shared ray while the
                // crossbow is held, so the dot and the bolt move together.
                float xbowXDeg[2] = {0.0f, 0.0f}, xbowYDeg[2] = {0.0f, 0.0f};
                // Per-item aim offsets, per character ([who][ItemCat]). An item whose
                // `own` flag is off keeps the other-items offset (the pistol: none).
                bool itemOwn[2][6] = {}; float itemXDeg[2][6] = {}, itemYDeg[2][6] = {};
                // 2026-11-22 ONE AIM FOR EVERYTHING (the tester's design): the controller's own
                // pointing axis, turned by one offset, for every weapon and power and both
                // characters. Overrides the measured model axis and every per-item offset; the
                // hands are then angled to match it (F10 Hands, ADJUST HAND ANGLE).
                bool unifiedAim = false; float unifiedXDeg = 0.0f, unifiedYDeg = 0.0f; };
// The per-item categories, in ini/UI order. The crossbow (6) has its own keys above.
enum ItemCat { kItemPistol = 0, kItemGrenade, kItemGadget, kItemHeart, kItemPower, kItemEmpty, kItemCats };
inline const char* item_cat_key(int c) {
    static const char* const k[kItemCats] = { "Pistol", "Grenade", "Gadget", "Heart", "Power", "EmptyHand" };
    return (c >= 0 && c < kItemCats) ? k[c] : "?";
}
inline const char* item_cat_label(int c) {
    static const char* const k[kItemCats] = { "Pistol", "Grenades and smoke bombs", "Gadgets (razors, arc mines)",
                                              "The Heart", "Powers (Blink, Pull, Windblast...)", "Empty hand (grab, use)" };
    return (c >= 0 && c < kItemCats) ? k[c] : "?";
}   // the tester's tuned position (2026-09-22, fourth pass)  // VR-57 test 1: the HEAD-anchored control
                                             // dot, which no controller enters. See
                                             // core/vr/aim_visual.h for what it settles.
Config config();
// 2026-11-21: after delayMs, set the held item's offset (this character) so the dot lies on
// the controller's own pointing axis. take_align_save() tells the script lane to write it.
void request_align(uint32_t delayMs);
// Arm instead of a timer: the next grip squeeze (pad bridge) captures. windowMs to give up.
void arm_align(uint32_t windowMs, int mode = 0);   // mode 0 the item's aim, 1 the hand's position
bool take_hand_align(float* rDeg);                  // script lane: the solved left-hand trim rotation
bool align_armed();
void fire_align();
bool align_pending();
bool take_align_save();
const char* align_message();
bool model_ray_requested();
void configure(const Config& cfg, const char* origin);
bool draw_reticle_ui();   // VR-141: the reticle's look, in the F10 HUD tab; true = changed (the caller saves)
Ray ray(); // most recent present-thread snapshot, no recomputation
// One publication for the visual ray and native firing consumer. The head
// basis is sampled on the present lane alongside the hand, not fetched at fire.
struct FireFrame {
    Ray ray;
    bool headValid = false;
    float headPos[3] = {}, headQuat[4] = {};
    float distanceM = 8;
};
FireFrame fire_frame();
void request_fire_ray(bool enabled); // sampling independent of Dot/Laser toggles
// VR-36: Blink is a second engine consumer of the published ray, and it must be able
// to keep the ray sampled on its own. A single shared request flag would have the two
// consumers overwrite each other's arming, so each owns its own and the tick ORs them.
void request_blink_ray(bool enabled);
// VR-166: interaction is a third engine consumer of the same ray, with its own arming.
void request_interact_ray(bool enabled);
// 2026-10-05: the ray's hand for the duration of a carry (0 left, 1 right, -1 = the configured hand).
void set_hand_override(int hand);
int hand_override();
void request_throw_ray(bool enabled);      // VR-166: grenades and other throws
void request_power_ray(bool enabled);      // VR-44: Windblast, Possession, Devouring Swarm
void tick(bool gameplay, bool projectionWanted);
void command(const char* args);
void draw_ui();
void status(dvr::status::Writer& w);
} // namespace dvr::aim
