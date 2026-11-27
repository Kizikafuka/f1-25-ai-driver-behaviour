# Retiring AI cars (0.3.1): adds the "retiring" database edits to db/racecraft.json (run once; skips if already there).
# A terminally damaged AI car slows to speed_limit_settings.pre_retirement_speed_limit (30 on every car) and looks for a
# pull-off spot on the track's retire lines after retire.time_before_looking_for_retirement_gate (5 s). "Pull off" and
# "Roll on" look after 1 s with the speed limit x2, so a broken car leaves the racing line sooner instead of crawling on it.
# The vehicle list is taken from the existing puncture edits (the game folder's database is Swofty-built, see make_ops.py).
import json, os
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "db", "racecraft.json")
d = json.load(open(out, encoding="utf-8"))
ops = d["ops"]
if any(o.get("when", {}).get("retiring") for o in ops):
    print("already there")
    raise SystemExit
sels = []
for o in ops:
    if o["field"].endswith("puncture_speed_limit") and o["when"] == {"damaged_driving": "pushing"} and "safety_car" not in o["select"]:
        sels.append(o["select"])
for level in ("pull_off", "roll"):
    for sel in sels:
        ops.append({"op": "set", "select": sel, "field": "ai_vehicle_config.speed_limit_settings.pre_retirement_speed_limit",
                    "value": "60", "when": {"retiring": level}})
        ops.append({"op": "set", "select": sel, "field": "ai_vehicle_config.retire.time_before_looking_for_retirement_gate",
                    "value": "1", "when": {"retiring": level}})
json.dump(d, open(out, "w", encoding="utf-8", newline="\n"), indent=1)
print(f"{len(sels)} cars, {len(ops)} ops")
