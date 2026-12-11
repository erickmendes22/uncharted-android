#!/usr/bin/env python3
"""Synthetic tests only. No user capture or game data is included."""
import importlib.util
import itertools
import random
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("compare_elden_logs", ROOT / "scripts/compare_elden_logs.py")
comparison = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(comparison)


def window(draws, fps=50, before_idle=False):
    idle = (f"Idle stats over 5.0 s: {fps:.1f} frames/s; guest SubmitDone -> GPU idle 10.0 ms "
            "(decode 4.0, OnSubmit+Flush 6.0 [draw pipe 5.5: 200 packets, 8 us each; "
            "OnSubmit 0.1, Flush 0.4], draw pipe drain 0.0, deferred signals 0.0); "
            "guest waited 2 times, 0.1 ms/frame\n")
    result = (
        f"Frame stats: {fps:.1f} FPS, worst frame 32.0 ms (vblank 480 Hz); "
        "0 shader/pipeline compiles, 0.0 ms; 250 recorder syncs; 200 write faults/s; "
        f"GPU thread 4.0 us/draw, {draws} draws/frame, idle 20.0%; blocked: recorder 0.1%, "
        "host copies 0.2% (1/frame), copy threads 0.0%, GPU ticks 0.3%\n"
        "Elden costs per presented frame (thread-ms, nested): protect 0.500 (40.0 calls), "
        "write fault 0.600, read fault 0.000, resident 0.001 (allocate 0.000), refresh 0.010, "
        "bind 5.000 (buffers 1.000, textures 3.000)\n"
        "Elden work per presented frame: residency 1.00 requests -> 0.00 allocs, 1.00 KiB bound; "
        "image cache 1000.0 hits / 1000.0 misses; scatter 10.0 ranges, 0.0 saved, "
        "0.0 candidates / 0.0 eligible; scene stream 900.0 KiB; midframe flush 0.00\n"
        "Elden fault split (thread-ms/frame, includes non-fault invalidations): drain 0.001 "
        "buffer 0.500 texture 0.010; combined windows 20.0; T# decode hits 1000.0 misses 100.0\n"
        f"CPU load compute: 0.400 thread-ms/frame, {draws/12:.1f} binds/frame\n"
        f"CPU load depth-only: 0.600 thread-ms/frame, {draws/4:.1f} binds/frame\n"
        f"CPU load G-buffer: 3.000 thread-ms/frame, {draws/2:.1f} binds/frame\n"
        f"CPU load other graphics: 1.000 thread-ms/frame, {draws/4:.1f} binds/frame\n"
        "Elden G-buffer stream budget: 2.0 dirty candidates/frame rejected, 80.0 KiB/frame "
        "(before GPU/alias checks)\n"
        "Frame pacing: median 20.00 ms, stddev 2.00 ms, p99 30.00 ms, 1 frames over 1.5x median\n"
    )
    return idle + result if before_idle else result + idle


class LogComparisonTests(unittest.TestCase):
    def parse(self, contents):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "synthetic.log"
            path.write_text(contents)
            return comparison.parse(path)

    def test_interleaved_idle_keeps_its_window(self):
        parsed = self.parse(window(1200, 50, before_idle=True) + window(1240, 48))
        self.assertEqual(len(parsed["windows"]), 2)
        first, second = parsed["windows"]
        self.assertEqual((first["idle_fps"], second["idle_fps"]), (50, 48))
        self.assertLess(first["idle_distance"], 0)
        self.assertGreater(second["idle_distance"], 0)
        self.assertEqual(first["gbuffer_binds"], 600)
        self.assertEqual(first["p99_ms"], 30)
        self.assertEqual(first["fault_buffer_ms"], .5)
        self.assertEqual(first["stream_kib"], 900)

    def test_epochs_follow_load_not_fixed_lines(self):
        loads = [10, 1200, 989, 1400, 400, 1300]
        text = "unrelated diagnostic\n" * 100 + "".join(window(n) for n in loads)
        parsed = self.parse(text)
        self.assertEqual([w["scene_epoch"] for w in parsed["windows"]], [0, 1, 1, 1, 0, 2])
        self.assertEqual([w["scene_position"] for w in parsed["windows"]], [0, 1, 2, 3, 0, 1])

    def test_missing_gpu_profile_stays_missing(self):
        parsed = self.parse(window(1200))
        self.assertEqual(parsed["profiles"], [])
        self.assertNotIn("gpu_active_ms", parsed["windows"][0])

    def test_elapsed_labels_preserve_old_metrics_and_optional_lock_data(self):
        legacy = self.parse(window(1200))["windows"][0]
        text = window(1200).replace("thread-ms", "elapsed-ms")
        text += ("Elden buffer invalidation lock: 64.0 requests/frame, "
                 "8.0 contended/frame, 0.125 elapsed-ms/frame waiting\n")
        text += ("Elden extended T# decode cache: 80.0 hits/frame, "
                 "20.0 misses/frame (subset of total T#)\n")
        text += ("Elden exact-alias image reuse: 120.0 hits/frame, "
                 "90.0 render-target hits/frame (subsets of cache hits)\n")
        text += ("Elden CPU execution process: 80.000 on-CPU-ms/frame, 400.0% of one core\n"
                 "Elden CPU execution stage A: 4.000 on-CPU-ms/frame, 20.0% of one core\n"
                 "Elden CPU execution stage B: 6.000 on-CPU-ms/frame, 30.0% of one core\n"
                 "Elden image region lookup (sampled 1/64 misses): 32 samples, "
                 "8.00 entries/lookup, 2.00 unique overlaps/lookup, 50.0% exact, "
                 "25.0% aliased exact\n")
        build_label = "0.9.0 (100900), package example.synthetic"
        parsed = self.parse("Installed build: " + build_label + "\n" + text)
        self.assertEqual(parsed["startup"]["installed_build"]["value"], build_label)
        current = parsed["windows"][0]
        for key in ("bind_ms", "bind_buffers_ms", "bind_textures_ms", "protect_ms",
                    "fault_buffer_ms", "gbuffer_binds", "gbuffer_bind_ms"):
            self.assertEqual(legacy[key], current[key])
        # Older captures did not measure contention. Missing is not zero.
        self.assertNotIn("fault_lock_wait_ms", legacy)
        self.assertEqual(current["fault_lock_requests"], 64)
        self.assertEqual(current["fault_lock_contended"], 8)
        self.assertEqual(current["fault_lock_wait_ms"], .125)
        self.assertNotIn("process_on_cpu_ms", legacy)
        self.assertEqual(current["process_on_cpu_ms"], 80)
        self.assertEqual(current["stage_a_on_cpu_ms"], 4)
        self.assertEqual(current["stage_b_on_cpu_ms"], 6)
        self.assertEqual(current["process_single_core_pct"], 400)
        self.assertEqual(current["region_samples"], 32)
        self.assertEqual(current["region_overlaps_per_lookup"], 2)
        self.assertEqual(current["region_aliased_exact_pct"], 25)
        self.assertEqual(current["decode_extended_hits"], 80)
        self.assertEqual(current["decode_extended_misses"], 20)
        self.assertNotIn("rt_alias_hits", legacy)
        self.assertEqual(current["image_alias_hits"], 120)
        self.assertEqual(current["rt_alias_hits"], 90)
        self.assertNotIn("decode_extended_hits", legacy)
        # Optional metrics are summarized only when both captures measured them.
        mixed = comparison.summarize([{"old": legacy, "new": current}])
        self.assertNotIn("fault_lock_wait_ms", mixed)
        self.assertNotIn("process_on_cpu_ms", mixed)
        measured = comparison.summarize([{"old": current, "new": current}])
        self.assertEqual(measured["fault_lock_wait_ms"]["n"], 1)
        self.assertEqual(measured["stage_b_on_cpu_ms"]["paired_median_delta"], 0)
        self.assertEqual(measured["region_overlaps_per_lookup"]["old_median"], 2)

    @staticmethod
    def record(line, draws, epoch=1, fps=50):
        return {"line": line, "index": line, "run": 1, "scene_epoch": epoch, "fps": fps,
                "draws": draws, "gbuffer_binds": draws / 2, "depth_binds": draws / 4,
                "compute_binds": draws / 12, "other_graphics_binds": draws / 4}

    def test_completion_cpu_and_wall_and_route_metrics_are_separate_and_optional(self):
        old = self.parse(window(1200))["windows"][0]
        text = window(1200) + (
            "Elden completion host-copy: 2.00 waits/frame, 4.000 elapsed-ms/frame, 0.050 on-CPU-ms/frame, 1.50 parks/frame\n"
            "Elden completion ordered-signal: 3.00 waits/frame, 1.000 elapsed-ms/frame, 0.200 on-CPU-ms/frame, 0.75 parks/frame\n"
            "Elden descriptor recording: deferred 900.0 calls/frame, 7200.0 writes/frame, 640.0 KiB/frame, 7200.0 payloads/frame; direct 20.0, sets 30.0, pack fallback 4.0 calls/frame\n"
            "Elden depth read-only: 40.0 STORE_NONE passes/frame, 800.0 sampled read-only draws/frame\n")
        current = self.parse(text)["windows"][0]
        self.assertEqual(current["host_completion_wall_ms"], 4)
        self.assertEqual(current["host_completion_cpu_ms"], .05)
        self.assertEqual(current["host_completion_parks"], 1.5)
        self.assertEqual(current["signal_completion_calls"], 3)
        self.assertEqual(current["signal_completion_cpu_ms"], .2)
        self.assertEqual(current["descriptor_deferred_calls"], 900)
        self.assertEqual(current["descriptor_set_calls"], 30)
        self.assertEqual(current["descriptor_fallbacks"], 4)
        self.assertEqual(current["depth_store_none_passes"], 40)
        self.assertEqual(current["depth_sampled_readonly_draws"], 800)
        mixed = comparison.summarize([{"old": old, "new": current}])
        self.assertNotIn("host_completion_cpu_ms", mixed)
        self.assertNotIn("depth_store_none_passes", mixed)
        measured = comparison.summarize([{"old": current, "new": current}])
        self.assertEqual(measured["host_completion_cpu_ms"]["paired_median_delta"], 0)
        self.assertEqual(measured["descriptor_deferred_calls"]["n"], 1)

    def test_compact_coverage_and_quality_are_optional(self):
        old = self.parse(window(1200))["windows"][0]
        text = window(1200) + (
            "Elden draw coverage/frame: shadow 100.0 (FS elided 80.0), other depth 50.0 (FS elided 20.0), G-buffer 600.0 (VRS 400.0), other color 450.0\n"
            "Elden hot PS draws/frame (VRS/total): 455f6cb8=10.0/20.0 9c0e8998=0.0/10.0 b572822e=5.0/5.0 8fb80459=2.0/2.0\n"
            "Elden draw work/frame: direct depth candidates 5.0 skipped 0.0; graphics binds attempted 1200.0 redundant 400.0 skipped 400.0\n"
            "Elden graphics bind CPU sample: 100 calls (1/64), 0.600 us/call inclusive clock overhead\n"
            "Elden direct depth first blocker/frame: fragment/target=20.0 redirect/debug=0.0 attachment=80.0 vertex=1.0 metadata=2.0 scope/hazard=12.0\n"
            "Elden exact texture sets/frame: hits 50.0 misses 100.0 (generation 80.0), image bindings reused 200.0\n"
            "GPU profile: 20.00 ms/sampled display interval over 15 samples (60 sampled ms/s), 100 labels; frames not ready 0, intervals out of order 0\n"
            "GPU profile quality: stride 1/16, window 5.00 s, valid 15, discarded 2, dropped marks 32 (incomplete samples excluded)\n"
            "GPU load G-buffer: 8.000 ms/sample, 90.0 segments/sample\n"
            "GPU detail shadow atlas 4096 D16: 2.500 ms/sample, 60.0 segments/sample\n"
            "GPU detail other depth: 1.200 ms/sample, 20.0 segments/sample\n"
            "GPU detail remaining labels: 90, 3.000 ms/sample\n"
            "GPU hot PS labels (ms/sample, segments/sample): 455f6cb8=2.000/20.0 9c0e8998=0.100/1.0\n")
        current = self.parse(text)["windows"][0]
        self.assertEqual(current["graphics_bind_cpu_us"], .6)
        self.assertEqual(current["graphics_bind_candidates"], 400)
        self.assertEqual(current["depth_draw_skipped"], 0)
        self.assertEqual(current["ps_455f6cb8_vrs_draws"], 10)
        self.assertEqual(current["depth_block_scope_hazard"], 12)
        self.assertEqual(current["texture_set_generation_misses"], 80)
        self.assertEqual(current["gpu_valid_samples"], 15)
        self.assertEqual(current["gpu_discarded_samples"], 2)
        self.assertEqual(current["gpu_shadow_atlas_ms"], 2.5)
        self.assertEqual(current["gpu_ps_455f6cb8_ms"], 2)
        self.assertEqual(current["gpu_ps_455f6cb8_segments"], 20)
        self.assertNotIn("graphics_bind_cpu_us", old)
        self.assertNotIn("gpu_valid_samples", old)
        self.assertNotIn("graphics_bind_cpu_us", self.parse(window(1200) +
            "Elden graphics bind CPU sample: unavailable in this window\n")["windows"][0])
        self.assertNotIn("graphics_bind_cpu_us", comparison.summarize([{"old": old, "new": current}]))

    def test_matching_uses_workload_not_fps(self):
        old = [self.record(1, 1200, fps=30), self.record(2, 1600, fps=60)]
        new = [self.record(3, 1600, fps=30), self.record(4, 1200, fps=60)]
        pairs = comparison.match(old, new)
        self.assertEqual([(p["old_line"], p["new_line"]) for p in pairs], [(2, 3), (1, 4)])

    def test_bounds_epochs_and_one_to_one_assignment(self):
        old = [self.record(1, 1200)]
        self.assertEqual(comparison.match(old, [self.record(2, 1200, epoch=2)]), [])
        self.assertEqual(len(comparison.match(old, [self.record(2, 1200, epoch=2)], same_run=False)), 1)
        self.assertEqual(comparison.match(old, [self.record(2, 1700)]), [])
        pairs = comparison.match(old, [self.record(2, 1200), self.record(3, 1210)])
        self.assertEqual(len(pairs), 1)
        self.assertEqual(pairs[0]["new_line"], 2)

    def test_assignment_cost_matches_exhaustive_reference(self):
        random_source = random.Random(47)
        for _ in range(50):
            n = 1 + random_source.randrange(4)
            m = n + random_source.randrange(3)
            costs = [[random_source.randrange(20) / 3 for _ in range(m)] for _ in range(n)]
            rows, cols = comparison.linear_assignment(costs)
            actual = sum(costs[i][j] for i, j in zip(rows, cols))
            expected = min(sum(costs[i][j] for i, j in enumerate(order))
                           for order in itertools.permutations(range(m), n))
            self.assertAlmostEqual(actual, expected, places=9)


if __name__ == "__main__":
    unittest.main()
