"""The "Racing: intensity" preset and the battle settings (0.3.0). Run once on the 0.2.0 db/racecraft.json:
    python intensity.py
It skips a file that already has intensity ops. Works on the existing ops instead of the game database, because the
database in the game folder is the one Swofty built (other addons' rows in it, some stock rows renamed).

1. Battles (option "battles": stock / hard / wild): how hard AI drivers fight for a place. Per driver (ai_driver_config)
   and per car (ai_vehicle_config), every value = stock x level, and with "drivers differ" each driver's own style number
   a (-1 .. 1, from their row name, the same as before) moves it further for an aggressive driver (a > 0):
     overtake.close_range_car_lengths_to_start_overtake   1.5    starts a pass from further back
     overtake.close_range_car_lengths_to_continue_overtake 2.0   keeps going for it from further back
     overtake.braking_zone_abort_overtake_time            0.667 gives up a pass this long before braking (lower = commits)
     overtake.concede_slowdown_speed_diff                 1.75  needs a bigger speed loss before it concedes
     blocking.safe_blocking_distance (per car)            1.75  room the defender leaves (lower = squeezes)
     blocking.safe_blocking_distance_at_race_start        1.5
     blocking.need_to_leave_space_offset (per car)        2.0
   The defending distance (ai.blocking.max_blocking_distance) is NOT here: the DLL sets it live, and leaves it to Driver
   Momentum when that addon is loaded (it scales the same value by each driver's form).
   The per-car values get no per-driver spread (the game stores them per team car).
2. The intensity preset (Clean / Hard / Wild / Custom) sets gap, make room and battles together; Custom uses the three
   "Custom racing" settings. Same expansion as the AI spins preset (spin_presets.py).
"""
import json, os, sys

sys.path.insert(0, r"D:\02 Games\Mods\F1\Script\swofty-ref\tools")
import gamedb

HERE = os.path.dirname(os.path.abspath(__file__))
PATH = os.path.join(HERE, "..", "db", "racecraft.json")
VARIETY = {"small": 0.5, "medium": 1.0, "big": 1.5}
# field -> (stock, {level: factor}, direction for an aggressive driver (+1 bigger, -1 smaller), spread per unit of a, floor)
DRIVER = {
    "ai_driver_config.overtake.close_range_car_lengths_to_start_overtake": (1.5, {"hard": 1.33, "wild": 1.67}, +1, 0.3, 0.5),
    "ai_driver_config.overtake.close_range_car_lengths_to_continue_overtake": (2.0, {"hard": 1.25, "wild": 1.5}, +1, 0.3, 0.5),
    "ai_driver_config.overtake.braking_zone_abort_overtake_time": (0.6667, {"hard": 0.67, "wild": 0.45}, -1, 0.4, 0.15),
    "ai_driver_config.overtake.concede_slowdown_speed_diff": (1.75, {"hard": 1.3, "wild": 1.6}, +1, 0.3, 0.5),
}
VEHICLE = {
    "ai_vehicle_config.blocking.safe_blocking_distance": (1.75, {"hard": 0.71, "wild": 0.51}),
    "ai_vehicle_config.blocking.safe_blocking_distance_at_race_start": (1.5, {"hard": 0.8, "wild": 0.6}),
    "ai_vehicle_config.blocking.need_to_leave_space_offset": (2.0, {"hard": 0.75, "wild": 0.5}),
}
# The 0.2.0 file spread start / abort per driver with "drivers differ" only; those ops are replaced by the ones made here.
OLD_VARIETY_FIELDS = {"ai_driver_config.overtake.close_range_car_lengths_to_start_overtake",
                      "ai_driver_config.overtake.braking_zone_abort_overtake_time"}

PRESETS = {
    "clean": {"spacing": "0.25", "alongside": "0.5", "battles": "stock"},
    "hard": {"spacing": "0.15", "alongside": "0.7", "battles": "hard"},
    "wild": {"spacing": "0.08", "alongside": "0.85", "battles": "wild"},
}
KEYS = ("spacing", "alongside", "battles")


def num(x):
    return f"{x:.4f}".rstrip("0").rstrip(".") if x != int(x) else str(int(x))


def style(label):                                  # the same per-driver number as make_ops.py
    u = lambda salt: (gamedb.fnv1a64(f"{label}#{salt}".encode()) % 100000) / 99999.0
    return (u(1) + u(2)) - 1.0


def battle_ops(ops):
    drivers = sorted({o["select"] for o in ops if o["field"].endswith("alongside.min_presence_within_buffer")})
    vehicles = sorted({o["select"] for o in ops if o["field"].endswith("vehicle_buffer") and "safety_car" not in o["select"]})
    out = []
    for sel in drivers:
        label = sel.split("=", 1)[1].rstrip("]")
        a = 0.0 if label == "default_driver" else style(label)
        for field, (stock, levels, sign, k, floor) in DRIVER.items():
            for level in ("stock",) + tuple(levels):
                base = stock * levels.get(level, 1.0)
                for vlevel in ("off",) + tuple(VARIETY):
                    if level == "stock" and vlevel == "off":
                        continue           # the game's value
                    if level == "stock" and field not in OLD_VARIETY_FIELDS:
                        continue           # stock battles: "drivers differ" only spreads what it spread before
                    if level == "stock" and label == "default_driver":
                        continue           # as before: the default driver keeps the game's value
                    vs = VARIETY.get(vlevel, 0.0)
                    v = max(floor, base * (1 + sign * a * k * vs))
                    out.append({"op": "set", "select": sel, "field": field, "value": num(v),
                                "when": {"battles": level, "variety": vlevel}})
    for sel in vehicles:
        for field, (stock, levels) in VEHICLE.items():
            for level, f in levels.items():
                out.append({"op": "set", "select": sel, "field": field, "value": num(stock * f), "when": {"battles": level}})
    return out


def expand(ops):
    """Every op that depends on spacing / alongside / battles: once for Custom (as it is) and once per preset that picks
    those values, with the preset's values filled in."""
    out = []
    for op in ops:
        when = op.get("when") or {}
        gated = {k: v for k, v in when.items() if k in KEYS}
        tmpl = [k for k in KEYS if "{{%s}}" % k in op.get("value", "")]
        if not gated and not tmpl:
            out.append(op)
            continue
        out.append({**op, "when": {**when, "intensity": "custom"}})
        for p, vals in PRESETS.items():
            if any(vals[k] != v for k, v in gated.items()):
                continue
            value = op["value"]
            for k in tmpl:
                value = value.replace("{{%s}}" % k, vals[k])
            rest = {k: v for k, v in when.items() if k not in KEYS}
            out.append({**op, "value": value, "when": {**rest, "intensity": p}})
    return out


if __name__ == "__main__":
    doc = json.load(open(PATH, encoding="utf-8"))
    if any("intensity" in (op.get("when") or {}) for op in doc["ops"]):
        print("already done")
        sys.exit(0)
    n = len(doc["ops"])
    ops = [o for o in doc["ops"] if o["field"] not in OLD_VARIETY_FIELDS]
    ops += battle_ops(doc["ops"])
    doc["ops"] = expand(ops)
    json.dump(doc, open(PATH, "w", encoding="utf-8", newline="\n"), indent=1)
    print(f"{n} -> {len(doc['ops'])} ops")
