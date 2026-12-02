#!/usr/bin/env python3
"""Write comparable stock-handheld CPU test settings, without changing clocks.

Copy one generated file beside the NRO as sa2.toml. The CPU comparison keeps
scene resolution and helper scheduling fixed; physics scheduling is a separate
experiment. Existing unrelated user settings are preserved.
"""
import argparse
from pathlib import Path
import re
import tomllib

ROOT = Path(__file__).resolve().parents[1]
MATH = ["sincos", "mat4_mul", "vec4_mat4", "vec4_mat4_b", "rot_y", "rot_z"]


def render(source, settings):
    for key, value in settings.items():
        pattern = rf"(?m)^{re.escape(key)}\s*=.*$"
        line = f"{key} = {value}"
        if re.search(pattern, source):
            source = re.sub(pattern, lambda _: line, source)
        else:
            source += "\n" + line + "\n"
    tomllib.loads(source)
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=ROOT / "out/nx/perf-configs")
    args = parser.parse_args()
    source = (ROOT / "app/sa2_switch.toml").read_text(encoding="utf-8")
    fixed = {
        "wwe2k14_stage_prof": "10",
        "wwe2k14_helper_boost": '\"\"',
        "wwe2k14_helper_boost_ab": "0",
        "wwe2k14_physics_core0": "false",
        "wwe2k14_heavy_scene_scale": "100",
        "wwe2k14_heavy_scene_draws": "0",
        "wwe2k14_scene_scale_auto": "false",
        "sa2_cpu_verify": "false",
        "wwe2k14_resolve_chain_verify": "false",
        "sa2_renut_chain_reuse_verify": "false",
    }
    candidate = {
        **fixed,
        "wwe2k14_native_cmdplay": "true",  # repaired verifier lookup; console startup checked
        "wwe2k14_resolve_chain": "true",
        "wwe2k14_draw_run": "true",
        "wwe2k14_draw_kick": "400",
        "wwe2k14_draw_kick_first": "200",
        "wwe2k14_render_item_counts": "true",
        "wwe2k14_lean_timing": "true",
        **{f"sa2_cpu_native_math_{name}": "true" for name in MATH},
    }
    profiles = {
        "cpu-candidate": candidate,
        "cpu-control": {
            **candidate,
            "wwe2k14_native_cmdplay": "false",
            "wwe2k14_resolve_chain": "false",
            "wwe2k14_draw_run": "false",
            "wwe2k14_draw_kick": "200",
            "wwe2k14_draw_kick_first": "0",
            "wwe2k14_lean_timing": "false",
            **{f"sa2_cpu_native_math_{name}": "false" for name in MATH},
        },
        "verify": {
            **candidate,
            "sa2_cpu_verify": "true",
            "wwe2k14_native_cmdplay_verify": "1",
            "wwe2k14_resolve_chain_verify": "true",
            "sa2_renut_chain_reuse_verify": "true",
        },
        "physics-ab": {
            **candidate,
            "wwe2k14_helper_boost": '\"physics,rope\"',
            "wwe2k14_helper_boost_ab": "600",
            "wwe2k14_physics_core0": "true",
        },
    }
    args.out.mkdir(parents=True, exist_ok=True)
    for name, settings in profiles.items():
        path = args.out / f"{name}.toml"
        path.write_text(render(source, settings), encoding="utf-8")
        print(path)


if __name__ == "__main__":
    main()
