"""Verify the gate-to-street milestone from a ue3_snapshot end capture.

This does not certify Stage 00 completion. Sequential dumps are not atomic;
capture while the player is visible, and inspect the corresponding screenshot.
"""
from pathlib import Path
import argparse
import json
import math
from ue3_snapshot import Snapshot


def verify(directory: Path) -> dict:
    snapshot = Snapshot(directory)
    objects = {snapshot.path(o): o for o in snapshot.objects}

    def fields(path: str, *names: str) -> dict:
        # Do not traverse unrelated live arrays to check scalar milestone state.
        # Required objects/fields still fail closed if absent or unreadable.
        return {k: v["value"] for k, v in snapshot.fields(objects[path], names=set(names)).items()}

    pawn = fields("START_PL.TheWorld.PersistentLevel.ASH_JulietPawn_0", "Mesh", "bHidden")
    mesh = fields(pawn["Mesh"], "LastSubmitTime", "LastRenderTime", "HiddenGame")
    streaming = fields("STAGE00_PL.TheWorld.LevelStreamingKismet_45", "PackageName",
                       "bShouldBeLoaded", "bShouldBeVisible", "LoadedLevel",
                       "bIsVisible", "bHasLoadRequestPending")
    sequence = "St00_Sec01_Area_0_KIS.TheWorld.PersistentLevel.Main_Sequence."
    triggered = [fields(sequence + f"ASH_SeqEvent_Used_{i}", "TriggerCount")["TriggerCount"] for i in (4, 5)]
    submit, render = mesh["LastSubmitTime"], mesh["LastRenderTime"]
    checks = {
        "correct_street_package": streaming["PackageName"] == "St00_Sec01_Area_0_1_KIS",
        "street_requested": streaming["bShouldBeLoaded"] and streaming["bShouldBeVisible"],
        "street_loaded": streaming["LoadedLevel"] == "St00_Sec01_Area_0_1_KIS.TheWorld.PersistentLevel",
        "street_visible": streaming["bIsVisible"],
        "street_load_completed": not streaming["bHasLoadRequestPending"],
        "normal_gate_interactions": all(count >= 1 for count in triggered),
        "player_not_hidden": not pawn["bHidden"] and not mesh["HiddenGame"],
        "player_recently_rendered": math.isfinite(render) and math.isfinite(submit)
            and render >= 0 and abs(submit - render) < 1.0,
    }
    return {"passed": all(checks.values()), "checks": checks,
            "last_submit": submit, "last_render": render, "gate_trigger_counts": triggered}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path)
    args = parser.parse_args()
    result = verify(args.snapshot)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["passed"] else 1)
