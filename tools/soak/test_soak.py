#!/usr/bin/env python3
"""Tests for soak.py. ctest runs them as soak_tests."""

import importlib.util
import types
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("soak", HERE / "soak.py")
soak = importlib.util.module_from_spec(spec)
spec.loader.exec_module(soak)

ARGS = types.SimpleNamespace(max_growth=10.0, must_play=False)
MUST_PLAY = types.SimpleNamespace(max_growth=10.0, must_play=True)
SHUTDOWN = {"crashed": False, "exit_code": 0, "late": 0, "dropped": 0}


def rows(anon_mb, swap_mb) -> list[dict]:
    """Two hours of memory.csv lines, one a minute. The arguments give the MB at an hour."""
    made = []
    for minute in range(121):
        row = {f"{kind}_mb": 0.0 for kind in soak.KINDS}
        row |= {"elapsed_s": minute * 60, "total_mb": 300.0, "total_shmem_mb": 20.0,
                "total_anon_mb": anon_mb(minute / 60), "total_swap_mb": swap_mb(minute / 60),
                "state": "playing", "sample_rate_hz": 48000, "stalled": False, "reloads": 0, "played_s": 60.0}
        made.append(row)
    return made


class MemoryVerdict(unittest.TestCase):
    def test_flat_memory_passes(self):
        text, passed = soak.summarize(rows(lambda h: 200.0, lambda h: 0.0), ARGS, SHUTDOWN)
        self.assertTrue(passed, text)
        self.assertIn("memory: flat (+0.00 MB/hour", text)

    def test_growing_memory_fails(self):
        text, passed = soak.summarize(rows(lambda h: 200 + 20 * h, lambda h: 0.0), ARGS, SHUTDOWN)
        self.assertFalse(passed, text)
        self.assertIn("memory grows: +20.00 MB/hour", text)

    def test_a_leak_that_is_swapped_out_fails(self):
        text, passed = soak.summarize(rows(lambda h: 200.0, lambda h: 20 * h), ARGS, SHUTDOWN)
        self.assertFalse(passed, text)

    def test_moving_to_swap_is_not_a_change(self):
        text, passed = soak.summarize(rows(lambda h: 200 - 50 * h, lambda h: 50 * h), ARGS, SHUTDOWN)
        self.assertTrue(passed, text)
        self.assertIn("memory: flat (+0.00 MB/hour", text)


class Shutdown(unittest.TestCase):
    def test_a_crash_after_the_last_line_fails(self):
        text, passed = soak.summarize(rows(lambda h: 200.0, lambda h: 0.0), ARGS, SHUTDOWN | {"exit_code": -11})
        self.assertFalse(passed, text)


class MustPlay(unittest.TestCase):
    def verdict(self, args=MUST_PLAY, **last_line):
        lines = rows(lambda h: 200.0, lambda h: 0.0)
        lines[-1] |= last_line
        return soak.summarize(lines, args, SHUTDOWN)[1]

    def test_playing_all_along_passes(self):
        self.assertTrue(self.verdict())

    def test_one_line_that_is_not_playing_fails(self):
        self.assertFalse(self.verdict(state="paused"))
        self.assertFalse(self.verdict(state="stopped"))

    def test_no_audio_output_or_no_status_fails(self):
        self.assertFalse(self.verdict(sample_rate_hz=0))
        self.assertFalse(self.verdict(state="", sample_rate_hz=""))

    def test_a_position_that_goes_backwards_fails(self):
        self.assertFalse(self.verdict(played_s=-3.0))

    def test_no_lines_fails(self):
        self.assertFalse(soak.summarize([], MUST_PLAY, SHUTDOWN)[1])

    def test_only_on_request(self):
        self.assertTrue(self.verdict(ARGS, state="paused"))


if __name__ == "__main__":
    unittest.main()
