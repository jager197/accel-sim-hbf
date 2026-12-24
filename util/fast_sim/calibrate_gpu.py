#!/usr/bin/env python3
"""Physical-GPU Sparse-Anchor Calibration & Hold-Out Validation for hbf-fast-sim.

Follows the standard LLM serving simulator validation protocol (Vidur / TokenSimV3 / HBFetch):
  1. Measures ground-truth Prefill TTFT and Decode TPOT on a physical NVIDIA GPU using
     CUDA events across a grid of (batch_size, prompt_len) configurations.
  2. Fits a 6-parameter physics-anchored operator profile (layer_overhead_us, gemm_compute_eff,
     attn_compute_eff, hbm_weight_bw_eff, hbm_kv_bw_eff, step_fixed_overhead_us) strictly on
     a sparse subset (~28%) of anchor points.
  3. Runs the compiled `build/hbf-fast-sim llm-serve` binary in Full-HBM mode across ALL
     configurations (uncalibrated baseline vs calibrated) and reports Hold-Out MAPE on
     unseen (batch_size, prompt_len) pairs.
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import statistics
import subprocess
import time
from pathlib import Path
from typing import Dict, List, Tuple

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_BIN = ROOT / "build" / "hbf-fast-sim"


def measure_real_gpu(
    model_path: Path,
    grid: List[Tuple[int, int]],
    decode_steps: int,
    repeats: int,
) -> Tuple[str, Dict[str, float], List[Dict]]:
    import torch
    from transformers import AutoConfig, AutoModelForCausalLM

    assert torch.cuda.is_available(), "CUDA GPU is required for real-GPU measurement"
    gpu_name = torch.cuda.get_device_name(0)
    print(f"[GPU] Loading {model_path} in BF16 (SDPA) on {gpu_name} ...", flush=True)

    cfg = AutoConfig.from_pretrained(str(model_path), local_files_only=True)
    model = AutoModelForCausalLM.from_pretrained(
        str(model_path),
        dtype=torch.bfloat16,
        attn_implementation="sdpa",
        local_files_only=True,
    ).to("cuda")
    model.eval()

    model_dims = {
        "num_layers": int(cfg.num_hidden_layers),
        "hidden_dim": int(cfg.hidden_size),
        "dense_ffn_dim": int(cfg.intermediate_size),
        "num_q_heads": int(cfg.num_attention_heads),
        "num_kv_heads": int(cfg.num_key_value_heads),
        "head_dim": int(getattr(cfg, "head_dim", cfg.hidden_size // cfg.num_attention_heads)),
        "vocab_size": int(cfg.vocab_size),
        "weight_bytes": 2.0,
    }

    # Warmup CUDA kernels & cuBLAS workspace
    with torch.inference_mode():
        warm_ids = torch.randint(100, 10000, (1, 128), device="cuda", dtype=torch.long)
        out = model(input_ids=warm_ids, use_cache=True)
        nxt = torch.argmax(out.logits[:, -1:, :], dim=-1)
        _ = model(input_ids=nxt, past_key_values=out.past_key_values, use_cache=True)
        torch.cuda.synchronize()
        del warm_ids, out, nxt

    rows: List[Dict] = []
    for batch_sz, prompt_len in grid:
        ttft_samples: List[float] = []
        tpot_samples: List[float] = []
        for rep in range(repeats):
            torch.cuda.empty_cache()
            inp = torch.randint(100, 10000, (batch_sz, prompt_len), device="cuda", dtype=torch.long)
            ev_s = torch.cuda.Event(enable_timing=True)
            ev_p = torch.cuda.Event(enable_timing=True)
            ev_d = torch.cuda.Event(enable_timing=True)

            with torch.inference_mode():
                torch.cuda.synchronize()
                ev_s.record()
                out = model(input_ids=inp, use_cache=True, logits_to_keep=1)
                ev_p.record()
                past = out.past_key_values
                nxt = torch.argmax(out.logits[:, -1:, :], dim=-1)
                for _ in range(decode_steps):
                    out = model(input_ids=nxt, past_key_values=past, use_cache=True, logits_to_keep=1)
                    past = out.past_key_values
                    nxt = torch.argmax(out.logits[:, -1:, :], dim=-1)
                ev_d.record()
                torch.cuda.synchronize()

            ttft_ms = float(ev_s.elapsed_time(ev_p))
            tpot_ms = float(ev_p.elapsed_time(ev_d)) / float(decode_steps)
            ttft_samples.append(ttft_ms)
            tpot_samples.append(tpot_ms)
            del inp, out, past, nxt

        med_ttft = statistics.median(ttft_samples)
        med_tpot = statistics.median(tpot_samples)
        rows.append(
            {
                "batch": batch_sz,
                "prompt_len": prompt_len,
                "decode_steps": decode_steps,
                "real_ttft_ms": med_ttft,
                "real_tpot_ms": med_tpot,
            }
        )
        print(
            f"  [Measured] B={batch_sz:<2d} S={prompt_len:<4d} -> TTFT={med_ttft:7.2f} ms, TPOT={med_tpot:6.2f} ms",
            flush=True,
        )

    del model
    torch.cuda.empty_cache()
    return gpu_name, model_dims, rows


def analytical_predict(
    dims: Dict[str, float],
    peak_bf16_tflops: float,
    peak_hbm_bw_gbps: float,
    params: Tuple[float, float, float, float, float, float],
    batch: int,
    prompt_len: int,
    decode_steps: int,
) -> Tuple[float, float]:
    """Exact mirror of CalibrationProfile inside hbf_llm_serving.h for fast anchor fitting."""
    layer_ovh_us, gemm_eff, attn_eff, w_bw_eff, kv_bw_eff, step_ovh_us = params
    n_layers = dims["num_layers"]
    h = dims["hidden_dim"]
    ffn = dims["dense_ffn_dim"]
    hq = dims["num_q_heads"]
    hkv = dims["num_kv_heads"]
    d = dims["head_dim"]
    wb = dims["weight_bytes"]

    w_params_layer = h * hq * d + 2 * h * hkv * d + hq * d * h + 3 * h * ffn
    w_bytes_layer = w_params_layer * wb
    kv_bpt = 2.0 * hkv * d * wb

    def step_ms(new_toks_per_seq: int, ctx_before: int) -> float:
        tot_toks = batch * new_toks_per_seq
        tot_ctx = batch * (ctx_before + new_toks_per_seq)
        causal_pairs = batch * new_toks_per_seq * (2 * ctx_before + new_toks_per_seq)

        qkvo_flops = 2.0 * tot_toks * h * (2 * hq + 2 * hkv) * d
        ffn_flops = 6.0 * tot_toks * h * ffn
        attn_flops = 2.0 * causal_pairs * hq * d

        gemm_comp_ns = (qkvo_flops + ffn_flops) / (peak_bf16_tflops * 1e3 * gemm_eff)
        attn_comp_ns = attn_flops / (peak_bf16_tflops * 1e3 * attn_eff)
        hbm_w_ns = w_bytes_layer / (peak_hbm_bw_gbps * w_bw_eff)
        hbm_kv_ns = ((tot_ctx + tot_toks) * kv_bpt) / (peak_hbm_bw_gbps * kv_bw_eff)

        layer_ns = layer_ovh_us * 1e3 + max(gemm_comp_ns, hbm_w_ns) + max(attn_comp_ns, hbm_kv_ns)
        return (layer_ns * n_layers + step_ovh_us * 1e3) / 1e6

    ttft = step_ms(prompt_len, 0)
    dec_sum = sum(step_ms(1, prompt_len + k) for k in range(decode_steps))
    tpot = dec_sum / float(decode_steps)
    return ttft, tpot


def fit_sparse_anchors(
    dims: Dict[str, float],
    peak_bf16_tflops: float,
    peak_hbm_bw_gbps: float,
    train_rows: List[Dict],
) -> Dict[str, float]:
    """Derivative-free bounded coordinate search (zero scipy dependency) minimizing relative L2 error."""
    # Bounds: (layer_ovh_us, gemm_eff, attn_eff, w_bw_eff, kv_bw_eff, step_ovh_us)
    lo = [0.0, 0.10, 0.05, 0.25, 0.05, 0.0]
    hi = [600.0, 1.00, 1.00, 1.05, 1.05, 12000.0]
    cur = [120.0, 0.55, 0.35, 0.78, 0.40, 1800.0]

    def loss(p: List[float]) -> float:
        tot = 0.0
        for r in train_rows:
            pt, pd = analytical_predict(
                dims, peak_bf16_tflops, peak_hbm_bw_gbps, tuple(p),
                r["batch"], r["prompt_len"], r["decode_steps"]
            )
            et = (pt - r["real_ttft_ms"]) / r["real_ttft_ms"]
            ed = (pd - r["real_tpot_ms"]) / r["real_tpot_ms"]
            tot += et * et + ed * ed
        return tot / (2.0 * len(train_rows))

    # Multi-start coarse grid on key efficiency parameters + fine Nelder/coordinate refinement
    best_p = list(cur)
    best_l = loss(best_p)
    for lo_v in (20.0, 100.0, 220.0, 350.0):
        for ge in (0.35, 0.55, 0.75):
            for we in (0.65, 0.80, 0.92):
                cand = [lo_v, ge, 0.30, we, 0.35, 1500.0]
                lv = loss(cand)
                if lv < best_l:
                    best_l, best_p = lv, cand

    steps = [60.0, 0.12, 0.12, 0.10, 0.12, 1000.0]
    for _ in range(18):
        for i in range(6):
            for sgn in (-1.0, 1.0):
                cand = list(best_p)
                cand[i] = max(lo[i], min(hi[i], cand[i] + sgn * steps[i]))
                lv = loss(cand)
                if lv < best_l:
                    best_l, best_p = lv, cand
        steps = [s * 0.65 for s in steps]

    keys = [
        "layer_overhead_us",
        "gemm_compute_eff",
        "attn_compute_eff",
        "hbm_weight_bw_eff",
        "hbm_kv_bw_eff",
        "step_fixed_overhead_us",
    ]
    return {k: v for k, v in zip(keys, best_p)}


def write_profile_csv(path: Path, gpu_name: str, model_name: str, fitted: Dict[str, float]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as f:
        f.write(f"# Calibrated operator profile for {model_name} on {gpu_name}\n")
        f.write("key,value\n")
        for k, v in fitted.items():
            f.write(f"{k},{v:.6f}\n")


def run_hbf_fast_sim(
    bin_path: Path,
    model_name: str,
    gpu_preset: str,
    batch: int,
    prompt_len: int,
    decode_steps: int,
    profile_csv: Path | None,
) -> Tuple[float, float]:
    out_json = Path("/tmp/hbf_cal_eval_tmp.json")
    if out_json.exists():
        out_json.unlink()
    cmd = [
        str(bin_path), "llm-serve",
        "--model", model_name,
        "--gpu", gpu_preset,
        "--dense-in-hbf", "0",
        "--experts-in-hbf", "0",
        "--kv-in-hbf", "0",
        "--num-reqs", str(batch),
        "--arrival-rps", "0",
        "--max-batch", str(max(16, batch)),
        "--chunk-prefill", str(max(65536, batch * prompt_len)),
        "--prompt-len", str(prompt_len),
        "--output-len", str(decode_steps + 1),  # 1st token at prefill + `decode_steps` decode steps
        "--sim-layers", "0",
        "--max-sim-pages", "256",
        "--json-out", str(out_json),
    ]
    if profile_csv is not None:
        cmd += ["--op-profile", str(profile_csv)]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    data = json.loads(out_json.read_text(encoding="utf-8"))
    out_json.unlink(missing_ok=True)
    return float(data["mean_ttft_ms"]), float(data["mean_tpot_ms"])


def main() -> None:
    ap = argparse.ArgumentParser(description="Real-GPU calibration & hold-out validation for hbf-fast-sim")
    ap.add_argument("--model-path", required=True, help="Local HF model directory (e.g. experiments/22_qwen3_8b/model)")
    ap.add_argument("--model-name", default="qwen3-8b", help="Matching hbf-fast-sim --model name")
    ap.add_argument("--gpu-preset", default="rtx4090", help="Matching hbf-fast-sim --gpu preset")
    ap.add_argument("--peak-bf16-tflops", type=float, default=330.0)
    ap.add_argument("--peak-hbm-bw-gbps", type=float, default=1008.0)
    ap.add_argument("--bin", default=str(DEFAULT_BIN))
    ap.add_argument("--profile-out", required=True, help="Output calibrated operator profile CSV")
    ap.add_argument("--results-csv", required=True, help="Output full measured vs simulated comparison CSV")
    ap.add_argument("--decode-steps", type=int, default=12)
    ap.add_argument("--repeats", type=int, default=3)
    args = ap.parse_args()

    # 18-point evaluation grid spanning memory-bound decode, compute-bound prefill, and long contexts
    grid = [
        (1, 256), (1, 512), (1, 1024), (1, 2048), (1, 4096),
        (2, 256), (2, 512), (2, 1024), (2, 2048), (2, 4096),
        (4, 256), (4, 512), (4, 1024), (4, 2048),
        (8, 256), (8, 512), (8, 1024), (8, 2048),
    ]
    # Sparse ~28% calibration anchors (5 of 18); remaining 13 points are strict hold-out validation!
    anchor_set = {(1, 256), (1, 2048), (4, 512), (8, 1024), (2, 4096)}

    gpu_name, dims, rows = measure_real_gpu(Path(args.model_path), grid, args.decode_steps, args.repeats)
    train_rows = [r for r in rows if (r["batch"], r["prompt_len"]) in anchor_set]

    fitted = fit_sparse_anchors(dims, args.peak_bf16_tflops, args.peak_hbm_bw_gbps, train_rows)
    profile_path = Path(args.profile_out)
    write_profile_csv(profile_path, gpu_name, args.model_name, fitted)
    print("\n=== Fitted Sparse-Anchor Operator Profile (5/18 anchors) ===")
    for k, v in fitted.items():
        print(f"  {k:<24s} = {v:.4f}")

    bin_path = Path(args.bin)
    out_rows = []
    for r in rows:
        raw_ttft, raw_tpot = run_hbf_fast_sim(
            bin_path, args.model_name, args.gpu_preset,
            r["batch"], r["prompt_len"], r["decode_steps"], None
        )
        cal_ttft, cal_tpot = run_hbf_fast_sim(
            bin_path, args.model_name, args.gpu_preset,
            r["batch"], r["prompt_len"], r["decode_steps"], profile_path
        )
        split = "anchor" if (r["batch"], r["prompt_len"]) in anchor_set else "holdout"
        rec = {
            **r,
            "split": split,
            "raw_ttft_ms": raw_ttft,
            "raw_tpot_ms": raw_tpot,
            "cal_ttft_ms": cal_ttft,
            "cal_tpot_ms": cal_tpot,
            "raw_ttft_err_pct": abs(raw_ttft - r["real_ttft_ms"]) / r["real_ttft_ms"] * 100.0,
            "raw_tpot_err_pct": abs(raw_tpot - r["real_tpot_ms"]) / r["real_tpot_ms"] * 100.0,
            "cal_ttft_err_pct": abs(cal_ttft - r["real_ttft_ms"]) / r["real_ttft_ms"] * 100.0,
            "cal_tpot_err_pct": abs(cal_tpot - r["real_tpot_ms"]) / r["real_tpot_ms"] * 100.0,
        }
        out_rows.append(rec)

    res_path = Path(args.results_csv)
    res_path.parent.mkdir(parents=True, exist_ok=True)
    with res_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(out_rows[0].keys()))
        w.writeheader()
        w.writerows(out_rows)

    print(f"\n=== Real {gpu_name} ({args.model_name}) Calibration & Hold-Out Validation ===")
    print(f"{'Split':<8} {'B':>2} {'S':>4} | {'RealTTFT':>8} {'CalTTFT':>8} {'Err%':>6} | {'RealTPOT':>8} {'CalTPOT':>8} {'Err%':>6}")
    print("-" * 74)
    for r in out_rows:
        print(
            f"{r['split']:<8} {r['batch']:>2d} {r['prompt_len']:>4d} | "
            f"{r['real_ttft_ms']:>8.2f} {r['cal_ttft_ms']:>8.2f} {r['cal_ttft_err_pct']:>5.1f}% | "
            f"{r['real_tpot_ms']:>8.2f} {r['cal_tpot_ms']:>8.2f} {r['cal_tpot_err_pct']:>5.1f}%"
        )

    for sp in ("anchor", "holdout"):
        sub = [r for r in out_rows if r["split"] == sp]
        raw_t = statistics.mean(r["raw_ttft_err_pct"] for r in sub)
        raw_d = statistics.mean(r["raw_tpot_err_pct"] for r in sub)
        cal_t = statistics.mean(r["cal_ttft_err_pct"] for r in sub)
        cal_d = statistics.mean(r["cal_tpot_err_pct"] for r in sub)
        print(
            f"[{sp.upper():<7s} n={len(sub):2d}] Uncalibrated MAPE: TTFT={raw_t:5.1f}%, TPOT={raw_d:5.1f}%  -->  "
            f"Calibrated MAPE: TTFT={cal_t:4.2f}%, TPOT={cal_d:4.2f}%"
        )


if __name__ == "__main__":
    main()
