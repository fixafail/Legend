# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

"""Offline contract tests for route acceptance and A/B grouping."""
from copy import deepcopy
from pathlib import Path
import unittest

import legend_bridge as bridge


def sample(gameplay=False):
    mode = " mode=gameplay" if gameplay else ""
    valid = " valid=true" if gameplay else ""
    return {
        "meta": {"bench_flight": "r.flight", "exit_code": 0, "route_sha256": "abc"},
        "bench_flight": bridge.parse_bench_flight([
            f"[bench-flight] BENCHMARK_START route=r{mode} duration_s=60.00",
            "[bench-flight] BENCHMARK_METRICS route=r frames=2100 avg_fps=35.0",
            f"[bench-flight] BENCHMARK_END route=r{mode} elapsed_s=60.001 dist_m=62.10{valid}",
        ]),
    }


class Acceptance(unittest.TestCase):
    def test_input_file_is_the_one_the_child_opens(self):
        env = {}
        key = "LARP_INPUT_SCRIPT"
        self.assertEqual((None, None), bridge.benchmark_input(env, key))
        env[key] = str(Path(__file__).with_name("missing-input.pad"))
        with self.assertRaises(FileNotFoundError):
            bridge.benchmark_input(env, key)
        env[key] = __file__
        path, digest = bridge.benchmark_input(env, key)
        self.assertEqual(str(Path(__file__).resolve()), env[key])
        self.assertEqual(path, env[key])
        self.assertEqual(bridge.sha256_file(Path(path)), digest)

    def test_native_movement_rejection_overrides_clean_exit(self):
        run = sample(True)
        self.assertEqual(0, bridge.run_status(run))
        for value in ("false", None, 1):
            run["bench_flight"]["end"]["valid"] = value
            self.assertEqual(2, bridge.run_status(run))
            self.assertTrue(bridge.comparison_issues(run, sample(True)))

    def test_player_flight_needs_confirmed_return_and_behind_samples(self):
        run = sample()
        markers = [
            "[bench-flight] BENCHMARK_START route=r mode=player_flight duration_s=60",
            "[bench-flight] BENCHMARK_METRICS route=r frames=2100",
            "[bench-flight] BENCHMARK_END route=r mode=player_flight elapsed_s=60 ticks=2000",
        ]
        run["bench_flight"] = bridge.parse_bench_flight(markers)
        self.assertEqual(2, bridge.run_status(run))
        result = "[bench-flight] PLAYER_RESTORED valid=true restored=true samples=2001 min_behind_m=2.53"
        run["bench_flight"] = bridge.parse_bench_flight(markers + [result])
        self.assertEqual(0, bridge.run_status(run))
        self.assertIn("different camera modes", bridge.comparison_issues(run, sample()))
        for key, bad in [("valid", "false"), ("restored", "false"),
                         ("samples", 2000), ("min_behind_m", 0.1)]:
            other = deepcopy(run)
            other["bench_flight"]["player_return"][key] = bad
            self.assertEqual(2, bridge.run_status(other))

    def test_incomplete_or_inconsistent_flight(self):
        self.assertEqual(0, bridge.run_status(sample()))
        for part in ("start", "metrics", "end"):
            run = sample()
            run["bench_flight"][part]["route"] = "elsewhere"
            self.assertEqual(2, bridge.run_status(run))
            del run["bench_flight"][part]
            self.assertEqual(2, bridge.run_status(run))
        for part, key, bad in [
            ("metrics", "frames", 0), ("end", "elapsed_s", 59.98),
            ("end", "elapsed_s", "invalid"), ("start", "duration_s", None),
            ("end", "mode", "gameplay"),
        ]:
            run = sample()
            run["bench_flight"][part][key] = bad
            self.assertEqual(2, bridge.run_status(run))
        run = sample()
        run["bench_flight"]["end"]["elapsed_s"] = 59.996
        self.assertEqual(0, bridge.run_status(run))

    def test_timeout_and_process_failure(self):
        run = sample()
        run["meta"]["exit_code"] = 7
        self.assertEqual(7, bridge.run_status(run))
        run["meta"].update(timed_out=True, exit_code=0)
        self.assertEqual(124, bridge.run_status(run))
        self.assertTrue(bridge.comparison_issues(run, sample()))
        del run["meta"]["bench_flight"]
        self.assertEqual(0, bridge.run_status(run))

    def test_hover_survey_has_no_timed_metrics(self):
        run = sample()
        run["bench_flight"] = {"end": {"route": "spots", "hovers": 2}}
        self.assertEqual(0, bridge.run_status(run))
        run["bench_flight"]["end"]["hovers"] = 0
        self.assertEqual(2, bridge.run_status(run))

    def test_compare_inputs_and_modes(self):
        a = sample()
        b = deepcopy(a)
        b["meta"]["exe_sha256"] = "candidate"
        self.assertEqual([], bridge.comparison_issues(a, b))
        self.assertIn("different camera modes", bridge.comparison_issues(a, sample(True)))
        for key in ("route_sha256", "input_sha256", "mode", "card_times", "recorded",
                    "display_mode", "capture_keyframes", "bench_weather", "bench_time",
                    "frame_rate", "upscaler", "card_budget_mb"):
            other = deepcopy(a)
            other["meta"][key] = "changed"
            self.assertIn(f"{key} differs", bridge.comparison_issues(a, other))

    def test_env_overrides_are_kept_sorted_and_only_the_named_ones(self):
        self.assertEqual({}, bridge.parse_env_overrides(None))
        pairs = bridge.parse_env_overrides(["LARP_RR=on", " LARP_A = 1=2 ", "LARP_RR=off", "LARP_B="])
        self.assertEqual([("LARP_A", "1=2"), ("LARP_B", ""), ("LARP_RR", "off")], list(pairs.items()))
        self.assertEqual("LARP_A=1=2 LARP_B= LARP_RR=off", bridge.format_env_overrides(pairs))
        for bad in ("LARP_RR", "=on", " =on"):
            with self.assertRaises(ValueError):
                bridge.parse_env_overrides([bad])

    def test_env_override_names_are_upper_case_and_one_name_is_given_once(self):
        # Windows does not tell them apart: the child must not get both.
        self.assertEqual({"LARP_RR": "on", "PATH": "x"}, bridge.parse_env_overrides(["larp_rr=on", "Path=x"]))
        self.assertEqual({"LARP_RR": "off"}, bridge.parse_env_overrides(["larp_rr=on", "larp_rr=off"]))
        with self.assertRaises(ValueError):
            bridge.parse_env_overrides(["LARP_RR=on", "larp_rr=off"])
        with self.assertRaises(ValueError):
            bridge.parse_env_overrides(["LARP_RR=on", "Larp_Rr=on"])

    def test_compare_env_overrides(self):
        def run(overrides):
            s = sample()
            s["meta"]["env_overrides"] = overrides
            return s

        none, on, off = run({}), run({"LARP_RR": "on"}), run({"LARP_RR": "off"})
        self.assertEqual([], bridge.comparison_issues(none, run({})))
        self.assertEqual([], bridge.comparison_issues(on, run({"LARP_RR": "on"})))
        for other in (none, off):
            self.assertEqual(["env_overrides differs (LARP_RR)"], bridge.comparison_issues(on, other))
            # An A/B test of that very variable says so.
            self.assertEqual([], bridge.comparison_issues(on, other, ("LARP_RR",)))
        both = run({"LARP_RR": "off", "LARP_X": "1"})
        self.assertEqual(["env_overrides differs (LARP_X)"], bridge.comparison_issues(on, both, ("LARP_RR",)))
        # A run from before they were recorded: nothing is known of it.
        old = sample()
        self.assertEqual([], bridge.comparison_issues(old, sample()))
        self.assertEqual(["env_overrides not recorded in A"], bridge.comparison_issues(old, on))
        self.assertEqual(["env_overrides not recorded in B"], bridge.comparison_issues(none, old))

    def test_recorded_env_names_compare_whatever_their_case(self):
        def run(overrides):
            s = sample()
            s["meta"]["env_overrides"] = overrides
            return s

        on, off = run({"LARP_RR": "on"}), run({"LARP_RR": "off"})
        # Recorded before the names were upper-cased.
        self.assertEqual([], bridge.comparison_issues(run({"larp_rr": "on"}), on))
        self.assertEqual(["env_overrides differs (LARP_RR)"], bridge.comparison_issues(run({"larp_rr": "on"}), off))
        self.assertEqual([], bridge.comparison_issues(on, off, ("larp_rr",)))
        # Both spellings, with one value: that is the one the run had.
        self.assertEqual([], bridge.comparison_issues(run({"LARP_RR": "on", "larp_rr": "on"}), on))
        # With two: which one the run had is not known.
        both = run({"LARP_RR": "on", "larp_rr": "off"})
        self.assertEqual(["env_overrides ambiguous in A (LARP_RR)"], bridge.comparison_issues(both, on))
        self.assertEqual(["env_overrides ambiguous in B (LARP_RR)"], bridge.comparison_issues(on, both))
        self.assertEqual([], bridge.comparison_issues(both, off, ("LARP_RR",)))

    def test_historical_routes_need_matching_names(self):
        a = sample()
        del a["meta"]["route_sha256"]
        self.assertTrue(bridge.comparison_issues(a, sample()))
        b = deepcopy(a)
        self.assertEqual([], bridge.comparison_issues(a, b))
        for marker in b["bench_flight"].values():
            if isinstance(marker, dict):
                marker["route"] = "another"
        self.assertIn("different routes", bridge.comparison_issues(a, b))


if __name__ == "__main__":
    unittest.main()
