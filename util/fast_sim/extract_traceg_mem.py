#!/usr/bin/env python3
"""Extract warp-coalesced global-memory accesses from Accel-Sim .traceg / .traceg.xz
traces into a compact CSV consumable directly by `hbf-fast-sim trace-replay`.

Supports all Accel-Sim SASS trace formats (v1-v5, with or without lineinfo/TB prefix),
active warp thread masks, and all 3 NVBit address compression modes:
  0 = explicit list of per-lane hex addresses
  1 = base hex address + signed byte stride across active lanes
  2 = base hex address + (active_lanes - 1) signed byte deltas

Optional `--l2-cache-mb` adds an LRU L2 cache filter so only L2 read misses and
global writes reach off-chip HBM/HBF.

Example:
  python3 util/fast_sim/extract_traceg_mem.py \
      --input experiments/21_llm_inference/results/20260914-decode \
      --output /tmp/qwen_decode_mem.csv --max-ops 50000 --l2-cache-mb 4
  ./build/hbf-fast-sim trace-replay --trace /tmp/qwen_decode_mem.csv --layout page_stripe
"""
from __future__ import annotations

import argparse
from collections import OrderedDict
import csv
import lzma
import re
from pathlib import Path
from typing import Dict, Iterator, List, Optional, Tuple

MASK_RE = re.compile(r"^[0-9a-fA-F]{8}$")
HEX_RE = re.compile(r"^0[xX][0-9a-fA-F]+$")
GLOBAL_LD_RE = re.compile(r"^(LDG|LDGSTS)(?:\.|$)", re.IGNORECASE)
GLOBAL_ST_RE = re.compile(r"^STG(?:\.|$)", re.IGNORECASE)
GENERIC_LD_RE = re.compile(r"^LD(?:\.|$)", re.IGNORECASE)
GENERIC_ST_RE = re.compile(r"^ST(?:\.|$)", re.IGNORECASE)
LOCAL_SHARED_RE = re.compile(
    r"^(LDS|STS|LDL|STL|LD\.SHARED|ST\.SHARED|LD\.LOCAL|ST\.LOCAL)", re.IGNORECASE
)


class SimpleLruFilter:
    """Optional sector/line-granularity LRU L2 cache filter in front of HBM/HBF."""

    def __init__(self, size_mb: float, line_bytes: int) -> None:
        self.capacity = max(0, int((size_mb * 1024.0 * 1024.0) // max(64, line_bytes)))
        self.lines: "OrderedDict[int, None]" = OrderedDict()
        self.hits = 0
        self.misses = 0

    def access_read_hit(self, line_addr: int) -> bool:
        if self.capacity <= 0:
            return False
        if line_addr in self.lines:
            self.lines.move_to_end(line_addr)
            self.hits += 1
            return True
        self.misses += 1
        if len(self.lines) >= self.capacity:
            self.lines.popitem(last=False)
        self.lines[line_addr] = None
        return False

    def record_write(self, line_addr: int) -> None:
        if self.capacity <= 0:
            return
        if line_addr in self.lines:
            self.lines.move_to_end(line_addr)
        else:
            if len(self.lines) >= self.capacity:
                self.lines.popitem(last=False)
            self.lines[line_addr] = None


def open_trace_lines(path: Path) -> Iterator[str]:
    if path.suffix == ".xz":
        with lzma.open(path, "rt", encoding="utf-8", errors="ignore") as f:
            for line in f:
                yield line
    else:
        with path.open("r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                yield line


def discover_trace_files(target: Path, max_kernels: int) -> List[Path]:
    if target.is_file():
        return [target]
    files = sorted(
        p
        for p in target.rglob("*")
        if p.is_file() and (p.name.endswith(".traceg") or p.name.endswith(".traceg.xz"))
    )
    if max_kernels > 0:
        files = files[:max_kernels]
    return files


def find_mask_index(tokens: List[str]) -> int:
    # In Accel-Sim .traceg:
    #   v4/v5 no-lineinfo : PC mask dest_num ...           (mask at idx 1)
    #   v4/v5 lineinfo    : line PC mask dest_num ...      (mask at idx 2)
    #   v1-v3 TB-prefixed : tbx tby tbz wid PC mask dest_num ... (mask at idx 5)
    for idx in (1, 2, 5):
        if idx + 2 < len(tokens) and MASK_RE.match(tokens[idx]):
            try:
                dest_num = int(tokens[idx + 1])
            except ValueError:
                continue
            op_idx = idx + 2 + dest_num
            if 0 <= dest_num <= 8 and op_idx < len(tokens) and tokens[op_idx][0].isalpha():
                return idx
    return -1


def parse_traceg_global_inst(
    tokens: List[str], assume_global: bool
) -> Optional[Tuple[bool, int, List[int]]]:
    """Return `(is_write, mem_width_bytes, per_lane_addresses)` or None if non-global."""
    mask_idx = find_mask_index(tokens)
    if mask_idx < 0:
        return None
    active_mask = int(tokens[mask_idx], 16)
    if active_mask == 0:
        return None  # Predicated-off warp instruction issues zero memory traffic

    dest_num = int(tokens[mask_idx + 1])
    op_idx = mask_idx + 2 + dest_num
    opcode = tokens[op_idx]
    if LOCAL_SHARED_RE.match(opcode):
        return None

    is_ld = bool(GLOBAL_LD_RE.match(opcode)) or (assume_global and bool(GENERIC_LD_RE.match(opcode)))
    is_st = False if is_ld else (
        bool(GLOBAL_ST_RE.match(opcode)) or (assume_global and bool(GENERIC_ST_RE.match(opcode)))
    )
    if not (is_ld or is_st):
        return None

    if op_idx + 1 >= len(tokens):
        return None
    try:
        src_num = int(tokens[op_idx + 1])
        mw_idx = op_idx + 2 + src_num
        if mw_idx >= len(tokens):
            return None
        mem_width = int(tokens[mw_idx])
    except ValueError:
        return None
    if mem_width <= 0:
        return None

    active_lanes = bin(active_mask).count("1")
    c_idx = mw_idx + 1
    if c_idx >= len(tokens):
        return None

    lane_addrs: List[int] = []
    if HEX_RE.match(tokens[c_idx]):
        # Uncompressed trace without explicit compression mode integer
        for tok in tokens[c_idx:]:
            if HEX_RE.match(tok):
                val = int(tok, 16)
                if val != 0:
                    lane_addrs.append(val)
    else:
        try:
            cmode = int(tokens[c_idx])
        except ValueError:
            return None
        if cmode == 0:
            for tok in tokens[c_idx + 1 :]:
                if HEX_RE.match(tok):
                    val = int(tok, 16)
                    if val != 0:
                        lane_addrs.append(val)
                        if len(lane_addrs) >= active_lanes:
                            break
        elif cmode == 1:
            # Base address + constant stride across active lanes
            if c_idx + 2 >= len(tokens) or not HEX_RE.match(tokens[c_idx + 1]):
                return None
            base = int(tokens[c_idx + 1], 16)
            if base == 0:
                return None
            stride = int(tokens[c_idx + 2])
            for k in range(active_lanes):
                addr = base + k * stride
                if addr > 0:
                    lane_addrs.append(addr)
        elif cmode == 2:
            # Base address + (active_lanes - 1) signed deltas
            if c_idx + 1 >= len(tokens) or not HEX_RE.match(tokens[c_idx + 1]):
                return None
            cur = int(tokens[c_idx + 1], 16)
            if cur == 0:
                return None
            lane_addrs.append(cur)
            max_deltas = min(active_lanes - 1, len(tokens) - (c_idx + 2))
            for j in range(max_deltas):
                tok = tokens[c_idx + 2 + j]
                if HEX_RE.match(tok):
                    cur = int(tok, 16)
                else:
                    try:
                        cur += int(tok)
                    except ValueError:
                        break
                if cur > 0:
                    lane_addrs.append(cur)

    if not lane_addrs:
        return None
    return (is_st, mem_width, lane_addrs)


def extract_traces(
    files: List[Path],
    out_csv: Path,
    max_ops: int,
    inst_step_ns: float,
    coalesce_bytes: int,
    assume_global: bool = False,
    l2_cache_mb: float = 0.0,
) -> Tuple[int, Optional[SimpleLruFilter]]:
    out_csv.parent.mkdir(parents=True, exist_ok=True)
    emitted = 0
    now_ns = 0.0
    l2 = SimpleLruFilter(l2_cache_mb, coalesce_bytes) if l2_cache_mb > 0.0 else None

    with out_csv.open("w", newline="", encoding="utf-8") as wf:
        writer = csv.writer(wf)
        writer.writerow(["timestamp_ns", "op", "addr", "bytes", "region"])

        for tf in files:
            for raw in open_trace_lines(tf):
                line = raw.strip()
                if not line or line[0] in ("#", "-"):
                    continue
                if line.startswith(("thread block", "warp", "insts")):
                    continue
                now_ns += inst_step_ns
                tokens = line.split()
                parsed = parse_traceg_global_inst(tokens, assume_global)
                if parsed is None:
                    continue
                is_st, lane_bytes, lane_addrs = parsed

                # Coalesce warp lane addresses at `coalesce_bytes` cache-line boundary
                seen_lines: Dict[int, int] = {}
                for val in lane_addrs:
                    base = (val // coalesce_bytes) * coalesce_bytes
                    seen_lines[base] = min(
                        coalesce_bytes, seen_lines.get(base, 0) + max(4, lane_bytes)
                    )

                op_str = "WRITE" if is_st else "READ"
                reg_str = "kv" if is_st else "expert"
                for base_addr, bcnt in seen_lines.items():
                    if l2 is not None:
                        if not is_st and l2.access_read_hit(base_addr):
                            continue
                        if is_st:
                            l2.record_write(base_addr)
                    req_bytes = max(64, min(4096, ((bcnt + 63) // 64) * 64))
                    writer.writerow([f"{now_ns:.1f}", op_str, hex(base_addr), req_bytes, reg_str])
                    emitted += 1
                    if 0 < max_ops <= emitted:
                        return emitted, l2
            now_ns += 2500.0
    return emitted, l2


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Extract warp-coalesced global memory CSV from Accel-Sim .traceg/.traceg.xz"
    )
    ap.add_argument("--input", required=True, help="Path to a .traceg/.traceg.xz file or directory")
    ap.add_argument("--output", required=True, help="Output CSV path for hbf-fast-sim trace-replay")
    ap.add_argument("--max-kernels", type=int, default=32, help="Max kernel files to scan (0=all)")
    ap.add_argument("--max-ops", type=int, default=100000, help="Max memory requests to emit (0=all)")
    ap.add_argument("--inst-step-ns", type=float, default=2.0, help="Nominal ns spacing per traced inst")
    ap.add_argument("--coalesce-bytes", type=int, default=128, help="Warp coalescing line size in bytes")
    ap.add_argument(
        "--l2-cache-mb",
        type=float,
        default=0.0,
        help="Optional LRU L2 cache filter size in MiB before HBM/HBF (0=disabled)",
    )
    ap.add_argument(
        "--assume-global",
        action="store_true",
        help="Treat generic LD/ST instructions as global memory accesses",
    )
    args = ap.parse_args()

    files = discover_trace_files(Path(args.input), args.max_kernels)
    if not files:
        raise SystemExit(f"No .traceg or .traceg.xz files found under {args.input}")
    cnt, l2 = extract_traces(
        files,
        Path(args.output),
        args.max_ops,
        args.inst_step_ns,
        max(64, args.coalesce_bytes),
        args.assume_global,
        args.l2_cache_mb,
    )
    l2_msg = ""
    if l2 is not None and (l2.hits + l2.misses) > 0:
        hit_pct = 100.0 * l2.hits / (l2.hits + l2.misses)
        l2_msg = f" (L2 filter {args.l2_cache_mb:.1f} MiB: read hits={l2.hits}, misses={l2.misses}, hit={hit_pct:.1f}%)"
    print(
        f"Extracted {cnt} coalesced global memory requests from {len(files)} kernel file(s) -> {args.output}{l2_msg}"
    )


if __name__ == "__main__":
    main()
