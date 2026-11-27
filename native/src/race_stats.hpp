// SPDX-License-Identifier: MIT
// Race stats (0.3.6): how the AI raced, from Swofty's live state (the core export SwoftyCoreLive, standard library
// 1.9, table version 1+), so settings can be compared from the log instead of by eye. Every 0.25 s while a race runs
// (cars moving faster than 50 km/h, no safety car / formation lap): overtakes (a car gains a place on the car it was behind and neither is in the pit
// lane), the gap of every car to the car ahead (gap_ahead_ms), and pairs side by side (neighbours in road order less
// than 5 m apart along the lap). Collisions are the core's telemetry.collision events. One line every 30 s and the
// totals since the race start. The structs below copy the layout of swofty_api.h 1.9 (SwoftyLiveCar / Session / Live),
// which the SDK this addon builds with does not have yet.
#pragma once
#include <windows.h>

#include <atomic>
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace race_stats {

struct LiveCar {
    uint32_t version, size;
    uint64_t have;
    uint32_t vehicle, participant;
    uint8_t flags, ers_class, pad[2];
    float speed, rpm, rpm_limit;
    int32_t gear;
    float throttle, brake, clutch, steer, g_lat, g_long;
    float world_pos[3], world_vel[3];
    float ers_store, ers_capacity, ers_deploy, ers_harvest_k, ers_harvest_h, ers_max_deploy;
    float ers_harvested_lap, ers_deployed_lap, ers_harvest_limit_lap;
    int32_t ers_mode, lap;
    float lap_m, total_m;
    int32_t position;
    uint8_t result_status, pit_state, tyre_visual, tyre_actual;
    float time_penalty_s;
    int32_t gap_leader_ms, gap_ahead_ms;
    uint8_t drive_through, stop_go, warnings, track_limit_warnings;
    char tyre_letter;
    uint8_t sector, drs, pad2, pit_status, pit_stops, pad3[2];
    uint32_t reserved[7];
};

struct LiveSession {
    uint32_t version, size;
    uint64_t have;
    uint32_t type, cars, racers;
    int32_t player, watched, subject;
    uint32_t generation, subject_generation;
    float track_length_m;
    uint8_t safety_car, red_flag, yellow_sectors, chequered, game_mode, spectator_gap_mode, pad[2];
    char track_name[48];
    float sector_end_m[8];
    uint32_t sector_count;
    uint32_t order[32];
    uint32_t classified;
    uint32_t road_order[32];
    uint32_t on_track;
    uint32_t reserved[8];
};

struct Live {
    uint32_t version;
    int (*available)(void);
    int (*session)(LiveSession *out);
    int (*car)(uint32_t vehicle, LiveCar *out);
};

constexpr uint64_t HAVE_GAP_AHEAD = 1ull << 25, HAVE_PROGRESS = 1ull << 11, HAVE_PIT = 1ull << 14;
constexpr uint64_t SHAVE_ROAD_ORDER = 1ull << 12, SHAVE_SAFETY_CAR = 1ull << 5;

inline const Live *table()
{
    static const Live *t = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE core = GetModuleHandleW(L"swofty_core.dll");
        using Fn = const Live *(*)();
        auto get = core ? reinterpret_cast<Fn>(GetProcAddress(core, "SwoftyCoreLive")) : nullptr;
        t = get ? get() : nullptr;
        if (t && t->version < 1)
            t = nullptr;
    }
    return t;
}

struct Totals {
    int overtakes = 0, collisions = 0, close = 0, samples = 0, near1 = 0, swaps = 0, game_ovtk = 0, game_coll = 0, game_rtmt = 0;
    double gap_sum = 0, side_s = 0;
};

class Stats {
public:
    std::atomic<int> collisions{0};               // telemetry.collision events (any thread)

    // Every 0.25 s from the worker. Returns true when a race is running.
    bool tick()
    {
        const Live *t = table();
        LiveSession s{};
        if (!t || !t->session || !t->available || !t->available() || t->session(&s) != 0 || !s.cars)
            return false;
        uint32_t n = s.cars < 32 ? s.cars : 32;
        LiveCar c[32] = {};
        float fastest = 0;                          // 0.3.10: racing = cars moving (lap 1 counts: the live lap starts at 0)
        for (uint32_t i = 0; i < n; i++)
            if (t->car(i, &c[i]) == 0 && c[i].speed > fastest)
                fastest = c[i].speed;
        if (s.generation != gen_) {               // a new session: start over
            gen_ = s.generation;
            race_ = last_ = Totals{};
            for (auto &pd : pending_)
                pd.ticks = 0;
            for (auto &p : prev_pos_)
                p = 0;
            started_ = false;
        }
        // safety_car is 3 on the formation lap, so the formation lap is left out like a safety car period
        bool racing = fastest > 50.0f && !((s.have & SHAVE_SAFETY_CAR) && s.safety_car) && !s.red_flag && !s.chequered;
        if (!racing)
            return false;
        if (!started_) {
            started_ = true;
            for (uint32_t i = 0; i < n; i++)
                prev_pos_[i] = c[i].position;
            return true;
        }
        int gaps = 0, close = 0, near1 = 0;
        double gsum = 0;
        for (uint32_t i = 0; i < n; i++) {
            bool pit = (c[i].have & HAVE_PIT) && c[i].pit_status;
            if (c[i].position > 1 && (c[i].have & HAVE_GAP_AHEAD) && c[i].gap_ahead_ms > 0 && c[i].gap_ahead_ms < 5000 && !pit) {
                gaps++, gsum += c[i].gap_ahead_ms / 1000.0;
                close += c[i].gap_ahead_ms < 500;
                near1 += c[i].gap_ahead_ms < 1000;
            }
            // an overtake: this car moved up and the car now just behind it was ahead of it before, neither pitting
            if (prev_pos_[i] > 0 && c[i].position > 0 && c[i].position < prev_pos_[i] && !pit)
                for (uint32_t k = 0; k < n; k++)
                    if (k != i && c[k].position == c[i].position + 1 && prev_pos_[k] == c[i].position &&
                        !((c[k].have & HAVE_PIT) && c[k].pit_status)) {
                        last_.swaps++, race_.swaps++;
                        add_pending(i, k);
                        break;
                    }
        }
        // 0.3.7: a pass counts when it still holds 3 s later (0.3.6 counted every swap: cars side by side swap places at the
        // timing points back and forth, 115 "overtakes" in a 5-lap race)
        for (auto &pd : pending_)
            if (pd.ticks > 0 && --pd.ticks == 0 && pd.a < n && pd.b < n && c[pd.a].position > 0 && c[pd.a].position < c[pd.b].position)
                last_.overtakes++, race_.overtakes++;
        for (uint32_t i = 0; i < n; i++)
            prev_pos_[i] = c[i].position;
        int side = 0;
        if (s.have & SHAVE_ROAD_ORDER)
            for (uint32_t r = 0; r + 1 < s.on_track && r + 1 < 32; r++) {
                uint32_t a = s.road_order[r], b = s.road_order[r + 1];
                if (a < n && b < n && std::fabs(c[a].total_m - c[b].total_m) < 5.0f)
                    side++;
            }
        for (Totals *x : {&last_, &race_}) {
            x->samples++;
            x->gap_sum += gaps ? gsum / gaps : 0;
            x->close += close, x->near1 += near1;
            x->side_s += side * 0.25;
        }
        return true;
    }

    // Every 30 s: the line for the last 30 s and the race so far.
    template <class Log> void report(Log log)
    {
        int col = collisions.exchange(0);
        last_.collisions += col, race_.collisions += col;
        // 0.3.8: the game's own OVTK / COLL events, counted by the spectator addon (it holds the UDP port)
        using UdpFn = void (*)(int *, int *);
        using Udp3Fn = void (*)(int *, int *, int *);  // Spectator HUD 0.2.7: retirements too
        static UdpFn udp = nullptr;
        static Udp3Fn udp3 = nullptr;
        if (!udp && !udp3)
            if (HMODULE m = GetModuleHandleA("kizi_spectator_hud.dll")) {
                udp3 = reinterpret_cast<Udp3Fn>(GetProcAddress(m, "kizi_udp_counts3"));
                udp = reinterpret_cast<UdpFn>(GetProcAddress(m, "kizi_udp_counts"));
            }
        if (udp || udp3) {
            int o = 0, c = 0, r = 0;
            udp3 ? udp3(&o, &c, &r) : udp(&o, &c);
            if (udp_seen_) {
                int dov = std::max(0, o - udp_ovtk_), dco = std::max(0, c - udp_coll_), drt = std::max(0, r - udp_rtmt_);
                last_.game_ovtk += dov, race_.game_ovtk += dov, last_.game_coll += dco, race_.game_coll += dco;
                last_.game_rtmt += drt, race_.game_rtmt += drt;
            }
            udp_seen_ = true, udp_ovtk_ = o, udp_coll_ = c, udp_rtmt_ = r;
        }
        if (!last_.samples)
            return;
        auto line = [](const Totals &x, char *b, size_t cap) {
            snprintf(b, cap, "game: %d overtake(s), %d contact(s), %d retirement(s) | %d pass(es) held 3 s (%d place swap(s)), average gap to the car ahead %.2f s, %.1f car(s) within 0.5 s / %.1f "
                     "within 1 s on average, %.0f s side by side",
                     x.game_ovtk, x.game_coll, x.game_rtmt, x.overtakes, x.swaps, x.gap_sum / x.samples, double(x.close) / x.samples, double(x.near1) / x.samples,
                     x.side_s);
        };
        char a[300], b[300];
        line(last_, a, sizeof a), line(race_, b, sizeof b);
        log(a, b, race_.samples / 4);
        last_ = Totals{};
    }

private:
    struct Pending {
        uint32_t a = 0, b = 0;
        int ticks = 0;                             // 0.25 s steps left before the pass is checked
    };
    Pending pending_[64];
    void add_pending(uint32_t a, uint32_t b)
    {
        for (auto &pd : pending_)
            if (pd.ticks > 0 && pd.a == a && pd.b == b)
                return;                            // the same pass already waits
        for (auto &pd : pending_)
            if (pd.ticks == 0) {
                pd = {a, b, 12};
                return;
            }
    }
    uint32_t gen_ = 0xffffffff;
    bool udp_seen_ = false;
    int udp_ovtk_ = 0, udp_coll_ = 0, udp_rtmt_ = 0;
    bool started_ = false;
    int prev_pos_[32] = {};
    Totals last_, race_;
};

}  // namespace race_stats
