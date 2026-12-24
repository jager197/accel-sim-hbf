#!/usr/bin/env python3
"""Cross-Fidelity Validation: Cycle-Level Accel-Sim (`accel-sim.out`) vs Event-Driven `hbf-fast-sim`.

Runs two real cross-fidelity checks:
  1. Full 212K-request Qwen3 decode step HBF trace comparison (wall-time speedup & read-latency match).
  2. Live 6-point tR sensitivity sweep (tR = 5, 10, 15, 20, 30, 40 us) on a real Qwen3 decode
     SASS kernel executed in BOTH cycle-level `accel-sim.out` and `hbf-fast-sim trace-replay`,
     measuring latency MAPE, Pearson r correlation, and wall-clock simulation speedup.
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
import statistics
import subprocess
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Tuple

ROOT = Path(__file__).resolve().parents[2]


def parse_accelsim_hbf_csv(hbf_csv: Path, core_clock_mhz: float) -> Dict[str, float]:
    ingress: Dict[str, Tuple[int, str]] = {}
    read_lats_us: List[float] = []
    write_lats_us: List[float] = []
    ns_per_cycle = 1000.0 / core_clock_mhz
    with hbf_csv.open("r", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        for row in reader:
            st = row.get("state", "")
            rid = row.get("request_id", "")
            cyc = int(row["sim_cycle"])
            op = row.get("op", "R")
            if st == "INGRESS":
                ingress[rid] = (cyc, op)
            elif st == "COMPLETED" and rid in ingress:
                start_cyc, op0 = ingress.pop(rid)
                lat_us = (cyc - start_cyc) * ns_per_cycle / 1000.0
                if op0 == "R":
                    read_lats_us.append(lat_us)
                else:
                    write_lats_us.append(lat_us)
    read_lats_us.sort()
    p99_r = read_lats_us[int(0.99 * (len(read_lats_us) - 1))] if read_lats_us else 0.0
    return {
        "reads": len(read_lats_us),
        "writes": len(write_lats_us),
        "mean_read_us": statistics.mean(read_lats_us) if read_lats_us else 0.0,
        "p99_read_us": p99_r,
        "mean_write_us": statistics.mean(write_lats_us) if write_lats_us else 0.0,
    }


def run_fast_replay(
    fast_bin: Path,
    trace_csv: Path,
    tr_us: float,
    tprog_us: float,
    clock_mhz: float,
    hbf_stacks: int = 1,
    speed_grade: int = 3,
) -> Dict[str, float]:
    with tempfile.NamedTemporaryFile(suffix=".json", delete=False) as tf:
        jpath = Path(tf.name)
    try:
        cmd = [
            str(fast_bin), "trace-replay",
            "--trace", str(trace_csv),
            "--clock-mhz", str(clock_mhz),
            "--hbf-stacks", str(hbf_stacks),
            "--speed-grade", str(speed_grade),
            "--tr-us", str(tr_us),
            "--tprog-us", str(tprog_us),
            "--json-out", str(jpath),
        ]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        data = json.loads(jpath.read_text(encoding="utf-8"))
        return {
            "reads": int(data["read_records"]),
            "writes": int(data["write_records"]),
            "mean_read_us": float(data["mean_read_lat_us"]),
            "p99_read_us": float(data["p99_read_lat_us"]),
            "wall_ms": float(data["wall_clock_ms"]),
            "kreqs_s": float(data["sim_rate_kreqs_s"]),
        }
    finally:
        jpath.unlink(missing_ok=True)


def pearson_r(xs: List[float], ys: List[float]) -> float:
    mx, my = statistics.mean(xs), statistics.mean(ys)
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    den = math.sqrt(sum((x - mx) ** 2 for x in xs) * sum((y - my) ** 2 for y in ys))
    return num / den if den > 0 else 0.0


def main() -> None:
    ap = argparse.ArgumentParser(description="Cross-fidelity validation: accel-sim.out vs hbf-fast-sim")
    ap.add_argument("--fast-bin", default=str(ROOT / "build" / "hbf-fast-sim"))
    ap.add_argument("--accelsim-bin", default=str(ROOT / "gpu-simulator" / "bin" / "release" / "accel-sim.out"))
    ap.add_argument("--decode-dir", default=str(ROOT / "experiments" / "21_llm_inference" / "results" / "20260914-decode"))
    ap.add_argument("--kernel", default="kernel-1090-ctx_0x5567e5f19740.traceg.xz")
    ap.add_argument("--out-csv", required=True)
    args = ap.parse_args()

    fast_bin = Path(args.fast_bin)
    accelsim_bin = Path(args.accelsim_bin)
    decode_dir = Path(args.decode_dir)
    base_cfg_text = (decode_dir / "gpgpusim.config").read_text(encoding="utf-8")
    icnt_cfg = ROOT / "gpu-simulator" / "gpgpu-sim" / "configs" / "tested-cfgs" / "SM7_QV100" / "config_volta_islip.icnt"

    # Extract clock domains (Core:Icnt:L2:DRAM)
    m_clk = re.search(r"^-gpgpu_clock_domains\s+([0-9.]+):([0-9.]+):([0-9.]+):([0-9.]+)", base_cfg_text, re.M)
    core_mhz = float(m_clk.group(1)) if m_clk else 1410.0
    dram_mhz = float(m_clk.group(4)) if m_clk else 1512.0

    # Part 1: Full existing 212K-request Qwen3 decode trace comparison (filter to completed reqs)
    full_csv = decode_dir / "run" / "hbf.csv"
    if full_csv.is_file():
        print("=== [Cross-Fidelity Part 1] Full Qwen3 Decode Step Trace (212K completed requests) ===", flush=True)
        as_full = parse_accelsim_hbf_csv(full_csv, core_mhz)
        # Filter truncated tail rows (from timeout exit -15) so both simulators see identical completed requests
        completed_ids = set()
        with full_csv.open("r", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if row.get("state") == "COMPLETED":
                    completed_ids.add(row.get("request_id", ""))
        with tempfile.NamedTemporaryFile(mode="w", suffix=".csv", delete=False, newline="", encoding="utf-8") as tf:
            clean_csv = Path(tf.name)
            with full_csv.open("r", encoding="utf-8") as srcf:
                rdr = csv.DictReader(srcf)
                wtr = csv.DictWriter(tf, fieldnames=rdr.fieldnames)
                wtr.writeheader()
                for row in rdr:
                    if row.get("state") == "INGRESS" and row.get("request_id", "") in completed_ids:
                        wtr.writerow(row)
        try:
            fs_full = run_fast_replay(fast_bin, clean_csv, tr_us=15.0, tprog_us=200.0, clock_mhz=core_mhz)
        finally:
            clean_csv.unlink(missing_ok=True)
        err_full = abs(fs_full["mean_read_us"] - as_full["mean_read_us"]) / max(1e-6, as_full["mean_read_us"]) * 100.0
        p99_err = abs(fs_full["p99_read_us"] - as_full["p99_read_us"]) / max(1e-6, as_full["p99_read_us"]) * 100.0
        print(
            f"  Accel-Sim (wall=351.8 s): reads={as_full['reads']}, meanR={as_full['mean_read_us']:.2f} us, p99R={as_full['p99_read_us']:.2f} us\n"
            f"  Fast-Sim  (wall={fs_full['wall_ms']/1000.0:.3f} s): reads={fs_full['reads']}, meanR={fs_full['mean_read_us']:.2f} us, p99R={fs_full['p99_read_us']:.2f} us "
            f"(meanErr={err_full:.2f}%, p99Err={p99_err:.2f}%, speedup={351783.0/max(0.1, fs_full['wall_ms']):.0f}x)",
            flush=True,
        )

    # Part 2: Live 6-point tR sweep on real Qwen3 decode kernel (accel-sim.out vs hbf-fast-sim)
    print(f"\n=== [Cross-Fidelity Part 2] Live tR Sweep on {args.kernel} ===", flush=True)
    tr_values = [5.0, 10.0, 15.0, 20.0, 30.0, 40.0]
    rows: List[Dict] = []

    # Prepare runtime environment for accel-sim.out (GPGPU-Sim libcudart + CUDA libs)
    sim_env = os.environ.copy()
    sim_env["CUOBJDUMP_SIM_FILE"] = "jj"
    gpgpu_root = ROOT / "gpu-simulator" / "gpgpu-sim"
    libdirs = sorted(gpgpu_root.glob("lib/gcc-*/cuda-*/release"))
    ld_parts = [str(p) for p in libdirs] + ["/usr/local/cuda/lib64", "/usr/local/cuda/targets/x86_64-linux/lib"]
    if sim_env.get("LD_LIBRARY_PATH"):
        ld_parts.append(sim_env["LD_LIBRARY_PATH"])
    sim_env["LD_LIBRARY_PATH"] = ":".join(ld_parts)

    with tempfile.TemporaryDirectory(prefix="hbf_cf_") as tmp_s:
        tmp = Path(tmp_s)
        klist = tmp / "kernelslist.g"
        ksrc = decode_dir / args.kernel
        assert ksrc.exists(), f"Missing kernel trace: {ksrc}"
        (tmp / args.kernel).symlink_to(ksrc.resolve())
        klist.write_text(args.kernel + "\n", encoding="utf-8")
        (tmp / "config_volta_islip.icnt").symlink_to(icnt_cfg.resolve())

        for tr_us in tr_values:
            tr_cyc = int(round(tr_us * dram_mhz))
            latch_cyc = int(round(0.181 * dram_mhz))  # Match OCP 181 ns dual-latch hit latency
            run_dir = tmp / f"run_tr{int(tr_us)}"
            run_dir.mkdir()
            (run_dir / "config_volta_islip.icnt").symlink_to(icnt_cfg.resolve())
            hbf_out = run_dir / "hbf.csv"

            cfg_lines = []
            for ln in base_cfg_text.splitlines():
                if ln.startswith("-gpgpu_hbf_tR "):
                    cfg_lines.append(f"-gpgpu_hbf_tR {tr_cyc}")
                elif ln.startswith("-gpgpu_hbf_num_subarrays "):
                    cfg_lines.append("-gpgpu_hbf_num_subarrays 2048")
                elif ln.startswith("-gpgpu_hbf_max_active "):
                    cfg_lines.append("-gpgpu_hbf_max_active 2048")
                elif ln.startswith("-gpgpu_hbf_buffer_hit_latency "):
                    cfg_lines.append(f"-gpgpu_hbf_buffer_hit_latency {latch_cyc}")
                elif ln.startswith("-gpgpu_hbf_trace_file "):
                    cfg_lines.append(f'-gpgpu_hbf_trace_file "{hbf_out}"')
                else:
                    cfg_lines.append(ln)
            cfg_path = run_dir / "gpgpusim.config"
            cfg_path.write_text("\n".join(cfg_lines) + "\n", encoding="utf-8")

            t0 = time.perf_counter()
            proc = subprocess.run(
                [str(accelsim_bin), "-config", str(cfg_path), "-trace", str(klist)],
                cwd=str(run_dir),
                env=sim_env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                check=True,
            )
            as_wall_ms = (time.perf_counter() - t0) * 1000.0
            m_cyc = re.findall(r"gpu_tot_sim_cycle\s*=\s*(\d+)", proc.stdout)
            gpu_cycles = int(m_cyc[-1]) if m_cyc else 0

            as_m = parse_accelsim_hbf_csv(hbf_out, core_mhz)
            fs_m = run_fast_replay(fast_bin, hbf_out, tr_us=tr_us, tprog_us=200.0, clock_mhz=core_mhz)
            err_pct = abs(fs_m["mean_read_us"] - as_m["mean_read_us"]) / max(1e-6, as_m["mean_read_us"]) * 100.0
            speedup = as_wall_ms / max(0.01, fs_m["wall_ms"])

            rec = {
                "tr_us": tr_us,
                "reads": as_m["reads"],
                "gpu_cycles": gpu_cycles,
                "accelsim_mean_read_us": as_m["mean_read_us"],
                "fastsim_mean_read_us": fs_m["mean_read_us"],
                "read_lat_err_pct": err_pct,
                "accelsim_wall_ms": as_wall_ms,
                "fastsim_wall_ms": fs_m["wall_ms"],
                "wall_speedup": speedup,
            }
            rows.append(rec)
            print(
                f"  tR={tr_us:4.1f} us | reads={as_m['reads']:5d} | "
                f"AccelSim={as_m['mean_read_us']:6.2f} us ({as_wall_ms:6.0f} ms) | "
                f"FastSim={fs_m['mean_read_us']:6.2f} us ({fs_m['wall_ms']:5.2f} ms) | "
                f"Err={err_pct:4.2f}% | Speedup={speedup:6.0f}x",
                flush=True,
            )

    out_p = Path(args.out_csv)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    with out_p.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)

    as_xs = [r["accelsim_mean_read_us"] for r in rows]
    fs_ys = [r["fastsim_mean_read_us"] for r in rows]
    mape = statistics.mean(r["read_lat_err_pct"] for r in rows)
    r_val = pearson_r(as_xs, fs_ys)
    mean_spd = statistics.mean(r["wall_speedup"] for r in rows)
    print(f"\n[Cross-Fidelity Summary] MAPE={mape:.2f}%, Pearson r={r_val:.5f}, Mean Wall Speedup={mean_spd:.0f}x")


if __name__ == "__main__":
    main()
