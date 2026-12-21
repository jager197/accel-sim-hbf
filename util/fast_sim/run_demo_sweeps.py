#!/usr/bin/env python3
"""Ready-to-run batch experiment sweeps for HBF-Sim Fast Simulator (`hbf-fast-sim`).

Suites:
  1. paradigms : Flat vs Virtual Memory Paging (OS / HW) vs Async Prefetch (Beside / Cascaded)
  2. layouts   : MoE expert_striped vs expert_channel_bound, KV layer_major vs token_interleaved,
                 and Hot-Expert HBM Pinning
  3. prefetch  : None vs HBFetch Lookahead (0us GPU CopyList vs 25us CPU DMA) vs
                 SlipStream Paced Staging (16MB/40MB) vs H3 Unpaced Stream (16MB/320MB)
"""
from __future__ import annotations

import argparse
import csv
import subprocess
from pathlib import Path
from typing import List, Tuple

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_BIN = ROOT / "build" / "hbf-fast-sim"
SAMPLE_REQ_TRACE = ROOT / "util" / "fast_sim" / "sample_traces" / "sharegpt_multi_turn.csv"


def run_case(bin_path: Path, csv_out: Path, tag: str, extra_args: List[str]) -> None:
    cmd = [str(bin_path), "llm-serve", "--tag", tag, "--csv-out", str(csv_out)] + extra_args
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)


def print_table(csv_path: Path) -> None:
    with csv_path.open("r", encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        return
    print(f"\n=== Results: {csv_path} ===")
    hdr = (
        f"{'Tag':<26} {'Output(tok/s)':>13} {'TTFT(ms)':>10} {'TPOT(ms)':>10} "
        f"{'MeanR(us)':>10} {'MeanW(us)':>10} {'HBMHit%':>8} {'ChImb':>7} {'KVAmp':>7}"
    )
    print(hdr)
    print("-" * len(hdr))
    for r in rows:
        print(
            f"{r['tag']:<26} {float(r['output_tok_s']):>13.2f} "
            f"{float(r['mean_ttft_ms']):>10.2f} {float(r['mean_tpot_ms']):>10.2f} "
            f"{float(r['mean_read_us']):>10.2f} {float(r['mean_write_us']):>10.2f} "
            f"{float(r['hbm_hit_pct']):>7.1f}% {float(r['ch_imbalance']):>6.2f}x "
            f"{float(r['kv_read_amp']):>6.2f}x"
        )


def sweep_paradigms(bin_path: Path, out_dir: Path) -> None:
    csv_out = out_dir / "sweep_paradigms.csv"
    if csv_out.exists():
        csv_out.unlink()
    common = [
        "--model", "qwen3-235b-a22b", "--gpu", "h200",
        "--request-trace", str(SAMPLE_REQ_TRACE),
        "--sim-layers", "12", "--max-sim-pages", "1024",
    ]
    cases: List[Tuple[str, List[str]]] = [
        ("Flat_KV_in_HBF",       ["--paradigm", "flat", "--kv-in-hbf", "1", "--hbm-stacks", "4", "--hbf-stacks", "2"]),
        ("Flat_KV_in_HBM",       ["--paradigm", "flat", "--kv-in-hbf", "0", "--hbm-stacks", "4", "--hbf-stacks", "2"]),
        ("Paging_OS_15u_3u",     ["--paradigm", "paging", "--kv-in-hbf", "1", "--fault-us", "15", "--tlb-us", "3", "--expert-cache-gib", "12"]),
        ("Paging_HW_2u_1u",      ["--paradigm", "paging", "--kv-in-hbf", "1", "--fault-us", "2", "--tlb-us", "1", "--expert-cache-gib", "12"]),
        ("AsyncPF_Beside_4_2",   ["--paradigm", "async-prefetch", "--prefetch", "layer_lookahead", "--topology", "beside", "--hbm-stacks", "4", "--hbf-stacks", "2"]),
        ("AsyncPF_Cascaded_4_2", ["--paradigm", "async-prefetch", "--prefetch", "layer_lookahead", "--topology", "cascaded", "--hbm-stacks", "4", "--hbf-stacks", "2"]),
        ("AsyncPF_Cascaded_6_6", ["--paradigm", "async-prefetch", "--prefetch", "layer_lookahead", "--topology", "cascaded", "--hbm-stacks", "6", "--hbf-stacks", "6"]),
    ]
    for tag, args in cases:
        run_case(bin_path, csv_out, tag, common + args)
    print_table(csv_out)


def sweep_layouts(bin_path: Path, out_dir: Path) -> None:
    csv_out = out_dir / "sweep_layouts.csv"
    if csv_out.exists():
        csv_out.unlink()
    common = [
        "--model", "qwen3-235b-a22b", "--gpu", "h200", "--tp", "4",
        "--num-reqs", "8", "--arrival-rps", "0", "--prompt-len", "512", "--output-len", "12",
        "--sim-layers", "12", "--max-sim-pages", "1024",
    ]
    cases: List[Tuple[str, List[str]]] = [
        ("Expert_Striped",        ["--layout", "expert_striped", "--kv-in-hbf", "0"]),
        ("Expert_ChannelBound",   ["--layout", "expert_channel_bound", "--kv-in-hbf", "0"]),
        ("HotExpert_Pin20pct",    ["--layout", "expert_striped", "--pin-hot-experts", "0.20", "--kv-in-hbf", "0"]),
        ("KV_LayerMajor_HBF",     ["--layout", "kv_layer_major", "--kv-in-hbf", "1"]),
        ("KV_TokenInterleaved",   ["--layout", "kv_token_interleaved", "--kv-in-hbf", "1"]),
    ]
    for tag, args in cases:
        run_case(bin_path, csv_out, tag, common + args)
    print_table(csv_out)


def sweep_prefetch(bin_path: Path, out_dir: Path) -> None:
    csv_out = out_dir / "sweep_prefetch.csv"
    if csv_out.exists():
        csv_out.unlink()
    common = [
        "--model", "qwen3.5-397b", "--gpu", "h200",
        "--num-reqs", "6", "--arrival-rps", "0", "--prompt-len", "512", "--output-len", "12",
        "--sim-layers", "12", "--max-sim-pages", "1024", "--speed-grade", "2",
    ]
    cases: List[Tuple[str, List[str]]] = [
        ("No_Prefetch_Flat",      ["--paradigm", "flat", "--prefetch", "none"]),
        ("Lookahead_CPU_DMA_25u", ["--paradigm", "async-prefetch", "--prefetch", "layer_lookahead", "--sw-launch-us", "25", "--interf-sched", "0"]),
        ("Lookahead_GPU_CopyList",["--paradigm", "async-prefetch", "--prefetch", "layer_lookahead", "--sw-launch-us", "0", "--interf-sched", "1"]),
        ("H3_Unpaced_16MB",       ["--prefetch", "unpaced_stream", "--staging-mb", "16"]),
        ("SlipStream_Paced_16MB", ["--prefetch", "paced_staging", "--staging-mb", "16"]),
        ("SlipStream_Paced_40MB", ["--prefetch", "paced_staging", "--staging-mb", "40"]),
    ]
    for tag, args in cases:
        run_case(bin_path, csv_out, tag, common + args)
    print_table(csv_out)


def main() -> None:
    ap = argparse.ArgumentParser(description="Run HBF-Sim v0.8.0 fast-sim batch experiment sweeps")
    ap.add_argument("--bin", default=str(DEFAULT_BIN), help="Path to hbf-fast-sim binary")
    ap.add_argument("--out-dir", default=str(ROOT / "artifact_runs" / "fast_sim_demo"),
                    help="Output directory for sweep CSVs")
    ap.add_argument("--suite", choices=["all", "paradigms", "layouts", "prefetch"], default="all")
    args = ap.parse_args()

    bin_path = Path(args.bin)
    if not bin_path.is_file():
        raise SystemExit(f"Binary not found: {bin_path}. Run `make build-fast` first.")
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.suite in ("all", "paradigms"):
        sweep_paradigms(bin_path, out_dir)
    if args.suite in ("all", "layouts"):
        sweep_layouts(bin_path, out_dir)
    if args.suite in ("all", "prefetch"):
        sweep_prefetch(bin_path, out_dir)


if __name__ == "__main__":
    main()
