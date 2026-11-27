// SPDX-License-Identifier: MIT
// AI Driver Behaviour, in-game part: the AI's reaction time and (0.3.0) its defending distance. The other options of this
// addon are database edits (db/racecraft.json), applied by Swofty while the game boots.
//
// From 0.2.0 everything about how the AI DRIVES is in this addon and everything about what happens to a CAR (contact,
// walls, aero, damage) is in Contact Physics. The two reaction options moved here from Contact Physics 0.7.3:
//  - AI reaction to slides: the game's AI catches a slide in the same frame it starts, so even with exit mistakes it
//    practically never spins. A real driver needs about 0.15 - 0.4 s to react to oversteer. When an AI car's slip angle
//    passes 7 degrees above 15 m/s, its steering and throttle stay where they were for that long (+-30 % random), so the
//    slide can grow before the AI corrects it: most are still caught, some end in a spin. Set by the "AI spins" preset
//    (or "Custom spins: reaction to slides").
//  - AI reaction after a hit: after a car-to-car hit the AI's steering is held at its value from the moment of the hit, so
//    the hit can turn the car. Contact Physics finds the hits and calls kizi_ai_hit() below; without it this does nothing.
//
// Every car has a ControllerSet (+0x28 its AI controller). Each frame the AI controller's update (vtable slot 1) copies
// the AI's decision for car [ctrl+0x18] into the car's input record [ctrl+8]: +0x0c brake, +0x14 steering, +0x18 throttle
// (0.4.3: until 0.4.2 this addon called +0x0c the throttle; the 0.4.2 test log settled it, see below).
// All AI controllers get a copy of their vtable whose slot 1 calls the game's update and then, while that car's driver
// "has not reacted yet", puts the held steering (and throttle) back.
//
// Retiring AI cars (0.3.1): when an AI car's suspension breaks the game declares it terminally damaged about 1 s later and
// its behaviour tree switches to BehaviourRetire (slow to pre_retirement_speed_limit, look for a pull-off spot on the track's
// retire lines after retire.time_before_looking_for_retirement_gate = 5 s). Seen in game: the car brakes to a crawl in 2 - 3 s
// (about 1.9 g) and sits on the racing line. The 0.4.2 test log settled why: for all 4 s after the break the AI's own record
// asks for full brake (+0x0c = 1) and no throttle (+0x18 = 0); the car applies exactly that (throttle +0x188 = 0, brake
// +0x190 = 1, as Terminal Damage found +0x188 to be the throttle) and the game's override flags stay 0. So the AI itself
// stops the car. "Limp on" (0.4.3) therefore overrides the AI's own pedals for 5 s after a break: no brake, at least half
// throttle (ctrl_update_hook). The pull-off part is database edits (db/racecraft.json): look for the spot after 1 s, speed
// limit x2. The override-flag stubs of 0.4.2 (hook_limp) stay as a safety net; they skipped only zeros in the test.
//
// The two "Pace" grip-layer options were removed in 0.1.7 (the AI could not judge corner entries on tight tracks); the
// grip-layer code lives on in common/kizi_grip.hpp for a later, track-aware version.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <swofty/db.hpp>
#include <swofty/events.hpp>
#include <swofty/mixin.hpp>
#include "kizi_grip.hpp"
#include "kizi_mem.hpp"
#include "race_stats.hpp"

SWOFTY_SETTING(std::string_view, ai_spins, "more");          // db option: the preset (read once, like its database edits)
SWOFTY_SETTING(std::string_view, slide_reaction, "normal");  // used with ai_spins = custom
SWOFTY_SETTING(std::string_view, hit_reaction, "0.4");
SWOFTY_SETTING(std::string_view, intensity, "hard");         // db option: Racing intensity (read once)
SWOFTY_SETTING(std::string_view, battles, "hard");           // db option: used with intensity = custom
SWOFTY_SETTING(std::string_view, retiring, "limp");
SWOFTY_SETTING(std::string_view, street, "calm");           // native: intensity on street circuits (0.3.4)          // db option + native: how a broken AI car retires

namespace {

uintptr_t g_vehicles;                              // vehicle table (index = vehicle id)
uintptr_t g_sets_global;                           // ControllerSet manager pointer
uint8_t g_sets_vec;                                // manager + this = vector of ControllerSet*
using CtrlUpdate = uint64_t (*)(void *);
CtrlUpdate g_ctrl_update;
uint64_t *g_ctrl_vt;                               // our vtable copy (slot 0 at index 1; index 0 = RTTI locator)
uintptr_t g_ctrl_vt_orig;
std::string_view g_preset = "more";                // ai_spins at load

struct Hold {
    std::atomic<DWORD> until{0};
    std::atomic<float> steer{0};
    std::atomic<float> brake{-1};                  // >= 0: brake (record +0x0c) held too - a slide the driver has not reacted to
};                                                 // yet (0.4.3: was named "throttle"; it always held +0x0c, behaviour unchanged)
Hold g_hold[32];
std::atomic<int> g_hits{0}, g_slides{0};
std::atomic<uint32_t> g_hit_ms_sum{0}, g_hit_ms_max{0}, g_slide_ms_sum{0};
std::atomic<float> g_impact_max{0};

// Retiring AI cars: the break time per car, and the AI's own pedals of the last frame (logged after a break).
constexpr DWORD LIMP_MS = 5000, WATCH_MS = 4000;
constexpr float LIMP_THROTTLE = 0.5f;              // limp on: at least this much throttle, no brake (0.4.3)
struct Broken {
    std::atomic<DWORD> t0{0};
    std::atomic<float> brake{0}, throttle{0};      // the AI's own record +0x0c / +0x18, before limp on
    std::atomic<int> frames{0};
};
Broken g_broken[32];
std::atomic<int> g_rolls{0};

// Limp on (0.4.2): per vehicle id, whether the game's pedal overrides are skipped (read by the two stubs on the game thread,
// see hook_limp) and how many times a stub skipped one (for the log: proves the hook sees that car).
struct LimpTable {
    volatile uint8_t on[32];
    volatile uint32_t frames[32];                  // at +32: the stubs use [table + id*4 + 32]
};
alignas(16) LimpTable g_limp;
bool g_limp_hooked = false;
std::atomic<uint32_t> g_limp_pedal[32];            // 0.4.3: frames limp on overrode the AI's own pedals, per vehicle id
std::atomic<int> g_lost{0};                        // 0.4.2: AI cars that lost the car in a spin (kizi_ai_lost), for the log

bool holding(int idx) { return g_hold[idx].until.load() && int(g_hold[idx].until.load() - GetTickCount()) > 0; }

uint64_t ctrl_update_hook(void *self)
{
    uint64_t r = g_ctrl_update(self);
    auto c = static_cast<uint8_t *>(self);
    uint8_t idx = c[0x18];
    auto out = idx < 32 ? *reinterpret_cast<uint8_t **>(c + 8) : nullptr;
    if (!out)
        return r;
    if (g_broken[idx].t0.load()) {
        DWORD age = GetTickCount() - g_broken[idx].t0.load();
        if (int(age) >= 0 && age < WATCH_MS) {
            g_broken[idx].brake = *reinterpret_cast<float *>(out + 0x0c);   // the AI's own pedals, before limp on below
            g_broken[idx].throttle = *reinterpret_cast<float *>(out + 0x18);
            g_broken[idx].frames++;
        }
    }
    if (holding(idx)) {
        *reinterpret_cast<float *>(out + 0x14) = g_hold[idx].steer;
        float br = g_hold[idx].brake;
        if (br >= 0)
            *reinterpret_cast<float *>(out + 0x0c) = br;
    }
    if (g_limp.on[idx]) {                          // 0.4.3: limp on - the AI wants to stop the broken car; it drives on instead
        *reinterpret_cast<float *>(out + 0x0c) = 0.0f;
        float &throttle = *reinterpret_cast<float *>(out + 0x18);
        throttle = std::max(throttle, LIMP_THROTTLE);
        g_limp_pedal[idx]++;
    }
    return r;
}

// The AI controller of car idx, or 0.
uintptr_t ai_ctrl(int idx)
{
    uint64_t mgr = 0, b = 0, e = 0, set = 0, ai = 0;
    if (!g_sets_global || idx < 0 || !kizi::read(g_sets_global, mgr) || !mgr || !kizi::read(mgr + g_sets_vec, b) ||
        !kizi::read(mgr + g_sets_vec + 8, e) || b + 8 * idx >= e || !kizi::read(b + 8 * idx, set) || !set ||
        !kizi::read(set + 0x28, ai))
        return 0;
    return ai;
}

// Put our vtable on every AI controller that still has the game's (new sessions make new controllers).
void wrap_controllers()
{
    for (int i = 0; i < 32; i++) {
        uintptr_t ai = ai_ctrl(i);
        uint64_t vt = 0;
        if (!ai || !kizi::read(ai, vt) || !vt)
            continue;
        if (!g_ctrl_vt) {                          // first controller: make the copy from its vtable
            uint64_t slot1 = 0;
            if (!kizi::in_image(vt) || !kizi::read(vt + 8, slot1) || !kizi::in_image(slot1))
                return;
            auto copy = new uint64_t[17];
            if (!kizi::read(vt - 8, copy, 17 * 8))
                return;
            g_ctrl_update = reinterpret_cast<CtrlUpdate>(slot1);
            copy[2] = reinterpret_cast<uint64_t>(&ctrl_update_hook);
            g_ctrl_vt_orig = vt, g_ctrl_vt = copy;
        }
        if (vt == g_ctrl_vt_orig) {
            uint64_t nv = reinterpret_cast<uint64_t>(g_ctrl_vt + 1);
            kizi::write(ai, &nv, 8);
        }
    }
}

std::atomic<bool> g_on_street{false};             // this session is on a street circuit (street_apply below)

// Slide reaction from the preset: stock = off, some = quick, more = normal, lots = slow, custom = its own option.
// 0.4.1: off on street circuits unless "Racing: on street circuits" is Same: with no run-off a 0.25 s late catch ends in a
// wall (a Monaco log: 10+ late catches per 30 s in the rain, AI cars in the barriers).
DWORD slide_ms()
{
    if (g_on_street && street.get() != "same")
        return 0;
    std::string_view v = g_preset == "custom" ? slide_reaction.get()
                         : g_preset == "some" ? "quick"
                         : g_preset == "more" ? "normal"
                         : g_preset == "lots" ? "slow"
                                              : "off";
    return v == "quick" ? 150 : v == "normal" ? 250 : v == "slow" ? 400 : 0;
}

// How long the AI keeps its steering after a hit. Fixed (0.2 / 0.4 / 0.6 s), or "scaled": a light nudge is caught almost at
// once and a big hit takes longer, from 0.1 s at a closing speed of 1 m/s or less to 1.0 s at 10 m/s or more (smooth curve).
DWORD hit_ms(float impact)
{
    std::string_view v = hit_reaction.get();
    if (v == "scaled") {
        float t = std::clamp((impact - 1.0f) / 9.0f, 0.0f, 1.0f);
        return DWORD(100.0f + 900.0f * t * t * (3.0f - 2.0f * t));
    }
    return v == "0.2" ? 200 : v == "0.4" ? 400 : v == "0.6" ? 600 : 0;
}

bool read_inputs(int idx, float &steer, float &brake)
{
    uintptr_t ai = ai_ctrl(idx);
    uint64_t out = 0;
    return ai && kizi::read(ai + 8, out) && out && kizi::read(out + 0x14, steer) && kizi::read(out + 0x0c, brake);
}

uint32_t g_rng = 0x2545F491u;

void slide_hold(int idx)
{
    DWORD base = slide_ms();
    float steer = 0, brake = 0;
    if (!base || holding(idx) || !read_inputs(idx, steer, brake))
        return;                                    // off, already reacting late (a hit), or no AI controller
    g_rng ^= g_rng << 13, g_rng ^= g_rng >> 17, g_rng ^= g_rng << 5;
    DWORD ms = DWORD(float(base) * (0.7f + 0.6f * float(g_rng & 0xFFFF) / 65535.0f));
    g_hold[idx].steer = steer, g_hold[idx].brake = std::clamp(brake, 0.0f, 1.0f);
    g_hold[idx].until = GetTickCount() + ms;
    g_slides++, g_slide_ms_sum += ms;
}

bool human(uint64_t veh)                           // collision mass factor (physics +0x3e4): human 50, AI 45
{
    uint64_t phys = 0;
    float m = 0;
    return veh && kizi::read(veh + 0x558, phys) && phys && kizi::read(phys + 0x3e4, m) && m > 47.5f;
}

uint64_t body_of(uint64_t veh)                     // [[vehicle+0x558]+0x340]+0x18
{
    uint64_t phys = 0, rb = 0, body = 0;
    return veh && kizi::read(veh + 0x558, phys) && phys && kizi::read(phys + 0x340, rb) && rb && kizi::read(rb + 0x18, body)
               ? body
               : 0;
}

// Slip angle of every AI car at 20 Hz (between where it points and where it goes, on the car's ground plane); a slide
// starts when it passes 7 degrees above 15 m/s.
void watch_slides()
{
    static uint64_t veh_of[32], body[32];
    static float prev[32];
    if (!g_vehicles || !slide_ms())
        return;
    for (int i = 0; i < 32; i++) {
        uint64_t veh = 0;
        float beta = 0;
        if (kizi::read(g_vehicles + i * 8, veh) && veh) {
            if (!body[i] || veh_of[i] != veh)
                veh_of[i] = veh, body[i] = body_of(veh);
            float b[0x9c / 4] = {};                // body +0x190 .. +0x22c: left, up, fwd .. velocity
            if (body[i] && kizi::read(body[i] + 0x190, b, sizeof b)) {
                float up[3] = {b[4], b[5], b[6]}, fwd[3] = {b[8], b[9], b[10]};
                const float *vel = b + (0x220 - 0x190) / 4;
                float ul = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
                if (ul > 0.5f) {
                    for (float &u : up)
                        u /= ul;
                    float vu = vel[0] * up[0] + vel[1] * up[1] + vel[2] * up[2];
                    float fu = fwd[0] * up[0] + fwd[1] * up[1] + fwd[2] * up[2];
                    float vh[3], fh[3], sp = 0, fl = 0, d = 0;
                    for (int k = 0; k < 3; k++)
                        vh[k] = vel[k] - up[k] * vu, fh[k] = fwd[k] - up[k] * fu, sp += vh[k] * vh[k], fl += fh[k] * fh[k],
                        d += vh[k] * fh[k];
                    sp = std::sqrt(sp), fl = std::sqrt(fl);
                    if (sp > 15.0f && fl > 0.3f)
                        beta = std::acos(std::clamp(d / (sp * fl), -1.0f, 1.0f)) * 57.2958f;
                }
            } else
                body[i] = 0;
        }
        if (beta >= 7.0f && beta < 120.0f && prev[i] < 7.0f && !human(veh))
            slide_hold(i);                         // an AI car starts to slide: the driver reacts late
        prev[i] = beta;
    }
}

// Every 0.25 s for 4 s after a break: the AI's own throttle / brake (before the roll-on hold) and how many frames its
// controller ran (0 = the game took the car away from this controller).
void watch_broken(int tick)
{
    static char line[32][1400];
    static int n[32];
    static DWORD seen[32];
    if (tick % 5)
        return;
    for (int i = 0; i < 32; i++) {
        DWORD t0 = g_broken[i].t0.load();
        if (!t0)
            continue;
        DWORD age = GetTickCount() - t0;
        if (seen[i] != t0)
            seen[i] = t0, line[i][0] = 0, n[i] = 0;
        if (n[i] >= 0 && age < WATCH_MS) {
            // 0.4.2: the AI's own record (+0x0c / +0x18), the car's applied values (+0x188 / +0x190) and the game's override flags
            // for them (+0x1f0 / +0x1f4): one break in a test shows which pedal is which and how the game stops the car
            uint64_t veh = 0;
            float a188 = -1, a190 = -1;
            uint32_t f0 = 0, f4 = 0;
            if (g_vehicles && kizi::read(g_vehicles + i * 8, veh) && veh)
                kizi::read(veh + 0x188, a188), kizi::read(veh + 0x190, a190), kizi::read(veh + 0x1f0, f0), kizi::read(veh + 0x1f4, f4);
            size_t l = strlen(line[i]);
            snprintf(line[i] + l, sizeof line[i] - l, "%sai %.2f/%.2f car %.2f/%.2f ov %x/%x (%d)", n[i]++ ? " | " : "",
                     double(g_broken[i].brake.load()), double(g_broken[i].throttle.load()), double(a190), double(a188), f0, f4,
                     g_broken[i].frames.exchange(0));
        } else if (n[i] >= 0) {
            swofty::log("[ai-driver-behaviour] broken car %d every 0.25 s - ai = what its AI asks, brake/throttle; car = what the car "
                        "applies, brake/throttle; ov = override flags (frames): %s", i, line[i]);
            n[i] = -1;                             // logged
        }
        if (g_limp.on[i] && age >= LIMP_MS) {
            g_limp.on[i] = 0;
            swofty::log("[ai-driver-behaviour] limp on: car %d drove on for 5 s after the break - no brake, throttle %.1f or more "
                        "(%u frame(s); %u override load(s) skipped)", i, double(LIMP_THROTTLE), unsigned(g_limp_pedal[i].exchange(0)),
                        unsigned(g_limp.frames[i]));
            g_limp.frames[i] = 0;
        }
        if (age >= std::max(WATCH_MS, LIMP_MS) + 250)
            g_broken[i].t0 = 0;
    }
}

race_stats::Stats g_race;                          // 0.3.6: how the AI raced (race_stats.hpp)

void worker()
{
    for (int tick = 1;; tick++) {
        Sleep(50);
        watch_slides();
        watch_broken(tick);
        if (tick % 5 == 0)
            g_race.tick();
        if (tick % 600 == 0)
            g_race.report([](const char *last, const char *race, int secs) {
                swofty::log("[ai-driver-behaviour] race stats, last 30 s: %s | race so far (%d s): %s", last, secs, race);
            });
        if (tick % 20 == 0)
            wrap_controllers();
        if (tick % 600 == 0 && g_slides) {
            int n = g_slides.exchange(0);
            swofty::log("[ai-driver-behaviour] slide reaction, last 30 s: %d AI slide(s) caught late, average %u ms", n,
                        g_slide_ms_sum.exchange(0) / unsigned(n));
        }
        if (tick % 600 == 0 && g_lost)
            swofty::log("[ai-driver-behaviour] lost control, last 30 s: %d AI car(s) in a spin they could not catch (steering held)",
                        g_lost.exchange(0));
        if (tick % 600 == 0 && g_rolls)
            swofty::log("[ai-driver-behaviour] retiring AI cars, last 30 s: %d broken car(s) limped on (%.*s)", g_rolls.exchange(0),
                        int(retiring.get().size()), retiring.get().data());
        if (tick % 600 == 0 && g_hits) {
            int n = g_hits.exchange(0);
            swofty::log("[ai-driver-behaviour] reaction after a hit, last 30 s: %d AI car(s), average %u ms, longest %u ms, "
                        "hardest hit %.1f m/s", n, g_hit_ms_sum.exchange(0) / unsigned(n), g_hit_ms_max.exchange(0),
                        double(g_impact_max.exchange(0)));
        }
    }
}

}  // namespace

// Called by Contact Physics (0.8.0 or newer) on its physics thread at the first record of a touch, once per AI car in it:
// idx = the car's vehicle id, impact = closing speed along the contact normal (m/s). Only writes this car's hold.
extern "C" __declspec(dllexport) void kizi_ai_hit(int idx, float impact)
{
    DWORD ms = hit_ms(impact);
    float steer = 0, brake = 0;
    if (!ms || idx < 0 || idx >= 32 || !read_inputs(idx, steer, brake))
        return;
    if (!holding(idx))
        g_hold[idx].steer = steer, g_hold[idx].brake = -1.0f;      // a new hold freezes the steering of this moment
    g_hold[idx].until = GetTickCount() + ms;
    g_hits++;
    g_hit_ms_sum += ms;
    if (ms > g_hit_ms_max)
        g_hit_ms_max = ms;
    if (impact > g_impact_max)
        g_impact_max = impact;
}

// Called by Contact Physics (0.9.8 or newer) when it breaks an AI car's suspension (idx = vehicle id).
extern "C" __declspec(dllexport) void kizi_ai_broken(int idx)
{
    if (idx < 0 || idx >= 32 || g_broken[idx].t0.load())
        return;
    g_broken[idx].frames = 0;
    if (retiring.get() == "limp" && g_limp_hooked) {
        g_limp.frames[idx] = 0;
        g_limp.on[idx] = 1;
        g_rolls++;
    }
    DWORD now = GetTickCount();
    g_broken[idx].t0 = now ? now : 1;              // 0.3.2: was "| 1", up to 1 ms in the future = 49 days old: nothing ran
}

// Called by Contact Physics (1.2.3 or newer) about every 0.1 s while an AI car is in a spin it cannot catch (slip 30 deg or
// more, or turning 70 deg/s or more): the driver has lost the car. Its steering stays where it was when the spin began until
// ms after the last call, then the AI takes over again (Russell, Silverstone 2022: several turns before he caught it). The
// game's AI otherwise counter-steers perfectly from the first frame and pulls most spins straight within a few metres. Off
// with "AI spins: Stock". Pedals are left to the AI.
extern "C" __declspec(dllexport) void kizi_ai_lost(int idx, int ms)
{
    if (idx < 0 || idx >= 32 || ms <= 0 || g_preset == "stock")
        return;
    if (!holding(idx)) {
        float steer = 0, brake = 0;
        if (!read_inputs(idx, steer, brake))
            return;
        g_hold[idx].steer = steer, g_hold[idx].brake = -1.0f;
    }
    static std::atomic<DWORD> last[32];            // 0.4.3: one count per spin (calls under 1 s apart), also when a hit hold
    DWORD now = GetTickCount(), was = last[idx].exchange(now ? now : 1);   // already held the steering (0.4.2 missed those)
    if (!was || int(now - was) > 1000)
        g_lost++;
    DWORD until = GetTickCount() + DWORD(ms);
    if (int(until - g_hold[idx].until.load()) > 0)
        g_hold[idx].until = until;
}

// Defending distance (0.3.0). How far behind a car can be before the AI starts to defend (ai.blocking.max_blocking_distance,
// the game's 18 m) is the one battle value Driver Momentum also changes: it scales it by each driver's form (x0.5 .. x2) with a
// live layer. So this addon sets it live too (Hard x1.4 = 25 m, Wild x1.67 = 30 m) and only while Driver Momentum is NOT
// loaded; with it, the value is left to Driver Momentum and the two never stack. Checked every second, so it follows that
// addon being loaded later.
float g_defend = 1.0f;                             // from the intensity at load, like its database edits

// --- Street circuits (0.3.4) ----------------------------------------------------------------------------------------------
// On Monaco, Baku, Singapore, Jeddah and Las Vegas a harder AI ends most battles in a wall. "Racing: on street circuits"
// (Clean / Stock / Same as other tracks) puts the intensity values back for that session. They are database values the AI
// reads through its pointers into the game database (Swofty: a car's AI record holds 8-byte slots pointing at the cells), so
// this addon rewrites the cells themselves at session.start, through the game's own lookup Gdb_Lookup_Key (found by the same
// bytes Swofty's core uses; returns the value slot, the value object's float at +8), and puts every value back at the next
// session.start on another track. Per driver (entrants.drivers.driver_N.ai_driver_config): the four battle values to the
// game's (1.5, 2.0, 0.6667, 1.75) and alongside.min_presence_within_buffer (a flat curve) to 0.5 (Clean) or 0.33 (Stock);
// per car (entrants.vehicles.vehicle_N.ai_vehicle_config): the three blocking values to the game's (1.75, 1.5, 2.0) and
// buffer_space_settings.vehicle_buffer (a flat curve) to 0.25 or 0.35. A curve is changed by finding its repeated y value in
// the value object (or one pointer down) and writing the new one over each copy. The defending distance layer is 1 there.
using LookupFn = void **(*)(const char *path);
LookupFn g_lookup;
std::mutex g_street_mx;
struct Saved {
    uintptr_t at;
    float was;
};
std::vector<Saved> g_saved;                        // every float this addon changed, to put back

bool street_track(std::string_view id)
{
    for (std::string_view t : {"monaco", "baku", "singapore", "marina", "jeddah", "vegas"})
        if (id.find(t) != std::string_view::npos)
            return true;
    return false;
}

bool put(uintptr_t at, float v)
{
    float was = 0;
    if (!kizi::read(at, was) || !std::isfinite(was) || was == v)
        return false;
    g_saved.push_back({at, was});
    return kizi::write(at, &v, 4);
}

uintptr_t value_of(const char *path)
{
    void **slot = g_lookup ? g_lookup(path) : nullptr;
    uint64_t obj = 0, vt = 0;
    if (!slot || !kizi::read(uintptr_t(slot), obj) || !obj || !kizi::read(obj, vt) || !kizi::in_image(vt))
        return 0;                                  // missing key (the game's not-found pointer is not readable)
    return uintptr_t(obj);
}

// A flat curve: its y value repeated (3+ times) somewhere in the object's first 0x100 bytes or one pointer down.
int curve_set(uintptr_t obj, float to)
{
    auto try_at = [&](uintptr_t base) {
        float f[64];
        if (!kizi::read(base, f, sizeof f))
            return 0;
        for (int i = 0; i < 64; i++) {
            float v = f[i];
            if (!(v > 0.01f && v < 0.99f))
                continue;
            int same = 0;
            for (int k = 0; k < 64; k++)
                same += f[k] == v;
            if (same < 3)
                continue;
            int n = 0;
            for (int k = 0; k < 64; k++)
                if (f[k] == v && put(base + 4 * k, to))
                    n++;
            return n ? n : -1;                     // -1: found, already this value
        }
        return 0;
    };
    if (int n = try_at(obj + 8))
        return n;
    for (int q = 1; q < 32; q++) {
        uint64_t ptr = 0;
        if (kizi::read(obj + 8 * q, ptr) && ptr > 0x10000 && ptr < 0x7fffffffffffull && !kizi::in_image(ptr))
            if (int n = try_at(uintptr_t(ptr)))
                return n;
    }
    return 0;
}

void street_apply(bool on, std::string_view track)
{
    std::lock_guard<std::mutex> g(g_street_mx);
    int back = int(g_saved.size());
    for (auto it = g_saved.rbegin(); it != g_saved.rend(); ++it)
        kizi::write(it->at, &it->was, 4);
    g_saved.clear();
    g_on_street = on;
    std::string_view mode = street.get();
    if (!on || mode == "same" || !g_lookup) {
        if (back)
            swofty::log("[ai-driver-behaviour] street circuits: %.*s is not one, %d value(s) back to your intensity",
                        int(track.size()), track.data(), back);
        return;
    }
    bool stock = mode == "stock", calm = mode == "calm";
    int64_t nd = 0, nv = 0;
    swofty::db::int_at("entrants.drivers._driver_instancecount_", &nd);
    swofty::db::int_at("entrants.vehicles._vehicle_instancecount_", &nv);
    // value = {the game's (Clean, Stock), Calm}. Calm (0.3.9, the default): attack only from close (1.2 / 1.6 car lengths),
    // give a pass up earlier (0.9 s before braking), concede sooner (1.4), leave more room when defending (2.2 / 1.9 / 2.5).
    struct F {
        const char *key;
        float v, calm;
    };
    static const F DRV[] = {{"overtake.close_range_car_lengths_to_start_overtake", 1.5f, 1.2f},
                            {"overtake.close_range_car_lengths_to_continue_overtake", 2.0f, 1.6f},
                            {"overtake.braking_zone_abort_overtake_time", 0.6667f, 0.9f},
                            {"overtake.concede_slowdown_speed_diff", 1.75f, 1.4f}};
    static const F VEH[] = {{"blocking.safe_blocking_distance", 1.75f, 2.2f},
                            {"blocking.safe_blocking_distance_at_race_start", 1.5f, 1.9f},
                            {"blocking.need_to_leave_space_offset", 2.0f, 2.5f}};
    char path[256];
    int floats = 0, curves = 0, missed = 0;
    for (int i = 0; i < nd && i < 4096; i++) {
        for (const F &f : DRV) {
            snprintf(path, sizeof path, "entrants.drivers.driver_%d.ai_driver_config.%s", i, f.key);
            if (uintptr_t o = value_of(path); o && put(o + 8, calm ? f.calm : f.v))
                floats++;
        }
        snprintf(path, sizeof path, "entrants.drivers.driver_%d.ai_driver_config.alongside.min_presence_within_buffer", i);
        if (uintptr_t o = value_of(path)) {
            int n = curve_set(o, stock ? 0.33f : calm ? 0.25f : 0.5f);   // make room: Calm earlier than the game
            n > 0 ? curves++ : n == 0 ? missed++ : 0;
        }
    }
    for (int i = 0; i < nv && i < 4096; i++) {
        const char *label = nullptr;
        snprintf(path, sizeof path, "entrants.vehicles.vehicle_%d._metadata_", i);
        if (swofty::db::string_at(path, &label) == swofty::db::Result::ok && label && strstr(label, "safety_car"))
            continue;
        for (const F &f : VEH) {
            snprintf(path, sizeof path, "entrants.vehicles.vehicle_%d.ai_vehicle_config.%s", i, f.key);
            if (uintptr_t o = value_of(path); o && put(o + 8, calm ? f.calm : f.v))
                floats++;
        }
        snprintf(path, sizeof path, "entrants.vehicles.vehicle_%d.ai_vehicle_config.buffer_space_settings.vehicle_buffer", i);
        if (uintptr_t o = value_of(path)) {
            int n = curve_set(o, stock ? 0.35f : calm ? 0.45f : 0.25f);  // gap: Calm wider than the game
            n > 0 ? curves++ : n == 0 ? missed++ : 0;
        }
    }
    swofty::log("[ai-driver-behaviour] street circuits: %.*s -> %.*s for this session (%lld drivers, %lld cars: %d value(s), "
                "%d curve(s) set, %d curve(s) not understood)", int(track.size()), track.data(), int(mode.size()), mode.data(),
                (long long)nd, (long long)nv, floats, curves, missed);
}

void street_start()
{
    if (uintptr_t at = kizi::scan_code("56 57 55 53 49 B8 25 23 22 84 E4 9C F2 CB", "ai-driver-behaviour: database lookup"))
        g_lookup = reinterpret_cast<LookupFn>(at);
    auto r = swofty::events::on("session.start").after([](std::span<const std::byte>, const swofty::events::Context &ctx) {
        std::string id;
        if (const auto &sv = ctx.session())
            id = std::string(sv->track.id());
        if (id.empty())
            if (const auto &wv = ctx.weekend())
                id = std::string(wv->track.id());
        bool on = street_track(id);
        std::thread([on, id] { street_apply(on, id.empty() ? std::string_view("unknown track") : std::string_view(id)); }).detach();
    });
    swofty::log("[ai-driver-behaviour] street circuits: %.*s (database lookup %s, session.start %s)", int(street.get().size()),
                street.get().data(), g_lookup ? "found" : "NOT found", swofty::events::name(r));
}

float defend_factor(uint32_t, uint32_t)
{
    static bool dm_logged = false;
    if (GetModuleHandleA("driver_momentum.dll")) {
        if (!dm_logged)
            dm_logged = true, swofty::log("[ai-driver-behaviour] Driver Momentum is loaded: defending distance left to it");
        return 1.0f;
    }
    if (g_on_street && street.get() != "same")
        return street.get() == "calm" ? 0.7f : 1.0f;   // Calm: defends from closer (13 m, game 18 m)
    return g_defend;
}

// Limp on (0.4.2 rewrite). The car's applied pedal values are written once per frame by the vehicle input update (r12 = the
// car, byte [r12+0xe8] = its vehicle id, r15 = the input record): +0x188 from record +0x18 and +0x190 from record +0x0c, each
// through a word of override flags, +0x1f0 and +0x1f4: 0 = the driver's own input (clamped 0..1); bit 0 / bit 1 = one of
// two override values (+0x200/+0x204, +0x208/+0x20c); any other bit = 0. The game stops a terminally damaged car while its AI
// still asks to drive, so it presumably does that through these overrides (the broken-car log now shows them). 0.3.3 - 0.4.1
// hooked the blend of the override path only (its normal path jumps past it, so it never ran - "0 frames"), used the AI's
// other pedal as the value, and sat inside the bytes Terminal Damage looks for to hook the store itself ("store has 0 hits").
// Now the two flag loads, mov r9d,[r12+0x1f0] and mov r8d,[r12+0x1f4] (8 bytes each, well before Terminal Damage's bytes),
// jump to stubs that load 0 instead for a car marked in g_limp.on (and count it): for 5 s after a break the car gets exactly
// what its AI asks for, so it drives / slides on on three wheels before it retires.
//   push rax; movzx eax,byte [r12+0xe8]; cmp eax,31; ja orig; mov rX,&g_limp; cmp byte [rX+rax],0; je orig;
//   inc dword [rX+rax*4+32]; xor rXd,rXd; pop rax; jmp back      orig: pop rax; <the game's load>; jmp back
bool hook_flag_load(const char *pattern, int at_off, uint8_t reg, const uint8_t (&load)[8], const char *what)
{
    uintptr_t hit = kizi::scan_code(pattern, what);
    if (!hit)
        return false;
    uintptr_t at = hit + at_off, back = at + 8;
    uint8_t orig[8];
    if (!kizi::read(at, orig, 8) || memcmp(orig, load, 8) != 0)
        return false;                              // not the expected load (changed by another addon)
    uint8_t *st = kizi::alloc_near(at, 96);
    if (!st)
        return false;
    uint8_t *p = st;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put64 = [&](uint64_t v) { memcpy(p, &v, 8), p += 8; };
    put({0x50});                                                       // push rax
    put({0x41, 0x0F, 0xB6, 0x84, 0x24, 0xE8, 0x00, 0x00, 0x00});       // movzx eax, byte [r12+0xe8]
    put({0x83, 0xF8, 0x1F, 0x77, 0x28});                               // cmp eax, 31; ja orig (+40)
    put({0x49, uint8_t(0xB8 | reg)});                                  // mov rX, &g_limp
    put64(reinterpret_cast<uint64_t>(&g_limp));
    put({0x41, 0x80, 0x3C, reg, 0x00, 0x74, 0x17});                    // cmp byte [rX+rax], 0; je orig (+23)
    put({0x41, 0xFF, 0x44, uint8_t(0x80 | reg), 0x20});                // inc dword [rX+rax*4+32]
    put({0x45, 0x31, uint8_t(0xC0 | reg << 3 | reg)});                 // xor rXd, rXd
    put({0x58, 0xFF, 0x25, 0, 0, 0, 0});                               // pop rax; jmp [rip+0]
    put64(back);
    put({0x58});                                                       // orig: pop rax
    for (uint8_t b : load)
        *p++ = b;                                                      // the game's load
    put({0xFF, 0x25, 0, 0, 0, 0});                                     // jmp [rip+0]
    put64(back);
    FlushInstructionCache(GetCurrentProcess(), st, size_t(p - st));
    uint8_t patch[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    int32_t rel = int32_t(int64_t(uintptr_t(st)) - int64_t(at + 5));
    memcpy(patch + 1, &rel, 4);
    return kizi::patch_code(at, patch, 8);
}

void hook_limp()
{
    static const uint8_t load_1f0[8] = {0x45, 0x8B, 0x8C, 0x24, 0xF0, 0x01, 0x00, 0x00};   // mov r9d, [r12+0x1f0]
    static const uint8_t load_1f4[8] = {0x45, 0x8B, 0x84, 0x24, 0xF4, 0x01, 0x00, 0x00};   // mov r8d, [r12+0x1f4]
    bool a = hook_flag_load("C4 C1 7A 11 8C 24 94 01 00 00 45 8B 8C 24 F0 01 00 00 45 85 C9 74 ??", 10, 1, load_1f0,
                            "ai-driver-behaviour: pedal override +0x1f0");
    bool b = hook_flag_load("8B 48 10 45 8B 84 24 F4 01 00 00 45 85 C0 74 ??", 3, 0, load_1f4,
                            "ai-driver-behaviour: pedal override +0x1f4");
    g_limp_hooked = a && b;
    swofty::log("[ai-driver-behaviour] limp on %s (override loads: +0x1f0 %s, +0x1f4 %s)", g_limp_hooked ? "ready" : "NOT ready",
                a ? "hooked" : "not hooked", b ? "hooked" : "not hooked");
}

SWOFTY_ON_LOAD
{
    std::string_view p = ai_spins.get();
    g_preset = p == "stock" ? "stock" : p == "some" ? "some" : p == "lots" ? "lots" : p == "custom" ? "custom" : "more";
    if (uintptr_t hit = kizi::scan_code("48 8D 05 ?? ?? ?? ?? 48 8B 0C F8 48 85 C9 0F 84 ?? ?? ?? ?? 4C 8B B1",
                                        "ai-driver-behaviour: vehicle table")) {
        int32_t d = 0;
        if (kizi::read(hit + 3, d))
            g_vehicles = hit + 7 + d;
    }
    // ControllerSet table (vehicle input code): mov rcx,[rip+G] ... mov rcx,[rcx+V]; mov rcx,[rcx+rdx*8]; mov edx,[rcx+M]
    if (uintptr_t hit = kizi::scan_code("48 8B 49 ?? 48 8B 0C D1 8B 51 ?? 33 51 ??", "ai-driver-behaviour: controller sets")) {
        for (uintptr_t a = hit - 8; a >= hit - 32; a--) {
            uint8_t op[3] = {};
            int32_t d = 0;
            if (kizi::read(a, op, 3) && op[0] == 0x48 && op[1] == 0x8B && op[2] == 0x0D && kizi::read(a + 3, d)) {
                g_sets_global = a + 7 + d;
                kizi::read(hit + 3, g_sets_vec);
                break;
            }
        }
    }
    swofty::log("[ai-driver-behaviour] AI reaction %s: AI spins %.*s (slide reaction %u ms), after a hit %.*s (hits come from "
                "Contact Physics)", g_sets_global && g_vehicles ? "ready" : "NOT available", int(g_preset.size()), g_preset.data(),
                unsigned(slide_ms()), int(hit_reaction.get().size()), hit_reaction.get().data());
    if (g_sets_global)
        std::thread(worker).detach();
    if (retiring.get() == "limp")
        hook_limp();
    street_start();
    {
        auto r = swofty::events::on("telemetry.collision").after(
            [](std::span<const std::byte>, const swofty::events::Context &) { g_race.collisions++; });
        swofty::log("[ai-driver-behaviour] race stats: live state %s, collisions %s", race_stats::table() ? "found" : "NOT found",
                    swofty::events::name(r));
    }
    {
        std::string_view i = intensity.get(), b = i == "custom" ? battles.get() : i == "clean" ? "stock" : i;
        g_defend = b == "wild" ? 1.67f : b == "hard" ? 1.4f : 1.0f;
    }
    (new kizi::grip::Layers("ai-driver-behaviour", defend_factor, "ai.blocking.max_blocking_distance", 1.0f, 2.0f))->start();
    swofty::log("[ai-driver-behaviour] racing intensity %.*s (battles %.*s)", int(intensity.get().size()), intensity.get().data(),
                int(battles.get().size()), battles.get().data());
}

SWOFTY_ADDON()
