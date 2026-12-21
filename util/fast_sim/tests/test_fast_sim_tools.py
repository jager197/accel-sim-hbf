#!/usr/bin/env python3
"""Unit tests for util/fast_sim trace extraction and fast-sim toolkit."""
from __future__ import annotations

import csv
import importlib.util
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
EXTRACTOR_PATH = ROOT / "util" / "fast_sim" / "extract_traceg_mem.py"


def load_extractor():
    spec = importlib.util.spec_from_file_location("extract_traceg_mem", EXTRACTOR_PATH)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class FastSimTraceExtractorTests(unittest.TestCase):
    def test_parses_v3_tb_prefix_and_v5_delta_and_predicated_off(self) -> None:
        mod = load_extractor()
        sample_trace = "\n".join(
            [
                "-kernel name = sample_kernel",
                "-accelsim tracer version = 5",
                "#BEGIN_TB",
                "thread block = 0,0,0",
                "warp = 0",
                "insts = 5",
                # Predicated-off instruction (mask=00000000) -> must be ignored
                "00d0 00000000 1 R0 LDG.E.CONSTANT 1 R6 4 1 0x0 0 0",
                # Mode 1 (base + stride=4 across 32 lanes = 128B single coalesced line)
                "0090 ffffffff 1 R0 LDG.E 1 R2 4 1 0x7f8a09601200 4 0",
                # Mode 2 (base + jump delta across two 128B lines)
                "0700 00000003 1 R4 LDG.E 1 R6 4 2 0x4000000000 1024 0",
                # Store instruction (v1-v3 TB-prefixed format, 16 active lanes * 4B = 64B)
                "0 0 0 0 0290 ffff0000 0 STG.E 2 R2 R3 4 1 0x00007fe033702880 4",
                # Shared memory instruction -> must be ignored
                "0300 ffffffff 1 R8 LDS.U.128 1 R9 16 1 0x1000 16 0",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            tfile = Path(tmp) / "sample.traceg"
            out_csv = Path(tmp) / "out.csv"
            tfile.write_text(sample_trace + "\n", encoding="utf-8")

            cnt, _ = mod.extract_traces([tfile], out_csv, max_ops=0, inst_step_ns=2.0, coalesce_bytes=128)
            self.assertEqual(cnt, 4)
            with out_csv.open("r", encoding="utf-8") as f:
                rows = list(csv.DictReader(f))
            self.assertEqual(len(rows), 4)
            self.assertEqual(rows[0]["op"], "READ")
            self.assertEqual(rows[0]["bytes"], "128")
            self.assertEqual(rows[0]["addr"], "0x7f8a09601200")
            self.assertEqual(rows[1]["addr"], "0x4000000000")
            self.assertEqual(rows[2]["addr"], "0x4000000400")
            self.assertEqual(rows[3]["op"], "WRITE")
            self.assertEqual(rows[3]["bytes"], "64")
            self.assertEqual(rows[3]["region"], "kv")

    def test_l2_filter_suppresses_repeated_read_hits(self) -> None:
        mod = load_extractor()
        sample_trace = "\n".join(
            [
                "0090 ffffffff 1 R0 LDG.E 1 R2 4 1 0x7f8a09601200 4 0",
                "00a0 ffffffff 1 R1 LDG.E 1 R2 4 1 0x7f8a09601200 4 0",
                "00b0 ffffffff 1 R2 LDG.E 1 R2 4 1 0x7f8a09601200 4 0",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            tfile = Path(tmp) / "repeat.traceg"
            out_csv = Path(tmp) / "out.csv"
            tfile.write_text(sample_trace + "\n", encoding="utf-8")

            cnt, l2 = mod.extract_traces(
                [tfile], out_csv, max_ops=0, inst_step_ns=2.0, coalesce_bytes=128, l2_cache_mb=1.0
            )
            self.assertEqual(cnt, 1)
            self.assertIsNotNone(l2)
            assert l2 is not None
            self.assertEqual(l2.misses, 1)
            self.assertEqual(l2.hits, 2)


if __name__ == "__main__":
    unittest.main()
