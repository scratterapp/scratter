#!/usr/bin/env python3
"""Tests for soak.py. ctest runs them as soak_tests."""

import importlib.util
import subprocess
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("soak", HERE / "soak.py")
soak = importlib.util.module_from_spec(spec)
spec.loader.exec_module(soak)

ARGS = types.SimpleNamespace(max_growth=10.0, max_handle_growth=100.0, must_play=False, songs=None)
MUST_PLAY = types.SimpleNamespace(max_growth=10.0, max_handle_growth=100.0, must_play=True, songs=None)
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


class Handles(unittest.TestCase):
    def verdict(self, handles):
        lines = rows(lambda h: 200.0, lambda h: 0.0)
        for line in lines:
            line["handles"] = handles(line["elapsed_s"] / 3600)
        return soak.summarize(lines, ARGS, SHUTDOWN)

    def test_a_steady_count_passes(self):
        text, passed = self.verdict(lambda h: 3700)
        self.assertTrue(passed, text)
        self.assertIn("open handles: 3700 -> 3700, +0 an hour", text)

    def test_a_growing_count_fails(self):
        text, passed = self.verdict(lambda h: 3700 + round(500 * h))
        self.assertFalse(passed, text)
        self.assertIn("open handles grow", text)

    def test_linux_does_not_count_them(self):
        text, passed = self.verdict(lambda h: "")
        self.assertTrue(passed, text)
        self.assertNotIn("handles", text)


class Measure(unittest.TestCase):
    def test_kinds(self):
        self.assertEqual(soak.kind_of("helper.exe --type=renderer --lang=en"), "renderer")
        self.assertEqual(soak.kind_of("helper --type=gpu-process"), "gpu")
        self.assertEqual(soak.kind_of("helper --type=crashpad-handler"), "other")
        self.assertEqual(soak.kind_of("scratterd --name x"), "other")

    def test_a_process_and_the_one_it_starts(self):
        child = "import sys; sys.stdin.read()"
        parent = (
            "import subprocess, sys; p = subprocess.Popen([sys.executable, '-c', "
            f"{child!r}, '--type=utility'], stdin=sys.stdin); print('up', flush=True); p.wait()"
        )
        with subprocess.Popen(
            [sys.executable, "-c", parent], stdin=subprocess.PIPE, stdout=subprocess.PIPE
        ) as started:
            started.stdout.readline()
            row = soak.measure(started.pid)
            started.stdin.close()
        self.assertGreaterEqual(row["processes"], 2)
        self.assertGreater(row["daemon_mb"], 1)
        self.assertGreater(row["total_mb"], row["daemon_mb"])
        self.assertGreater(row["total_anon_mb"], 0.5)
        if soak.WINDOWS:
            self.assertGreater(row["utility_mb"], 1)
            self.assertGreater(row["handles"], 20)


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


class Songs(unittest.TestCase):
    ARGS = types.SimpleNamespace(**vars(ARGS) | {"songs": ["1"]})

    def verdict(self, states):
        lines = rows(lambda h: 200.0, lambda h: 0.0)
        for line, state in zip(lines, states):
            line["state"] = state
        return soak.summarize(lines, self.ARGS, SHUTDOWN)

    def test_a_song_that_never_played_fails(self):
        text, passed = self.verdict(["stopped"] * 121)
        self.assertFalse(passed, text)
        self.assertIn("no song ever played", text)
        self.assertNotIn("played the whole time", text)

    def test_one_that_was_paused_by_hand_passes(self):
        text, passed = self.verdict(["paused"] * 5)
        self.assertTrue(passed, text)
        self.assertNotIn("played the whole time", text)

    def test_a_song_has_to_outlast_the_interval(self):
        self.assertIn("30 s long", soak.too_short(30.0, 60.0))
        self.assertNotEqual(soak.too_short(60.0, 60.0), "")
        self.assertEqual(soak.too_short(200.0, 60.0), "")

    def wait(self, statuses, running=True):
        daemon = types.SimpleNamespace(poll=lambda: None if running else 1)
        args = types.SimpleNamespace(name=None, interval=60.0)
        left = iter(statuses)
        with (
            mock.patch.object(soak, "playback_status", lambda *_: next(left, statuses[-1])),
            mock.patch.object(soak, "START_SECONDS", 0.05),
            mock.patch.object(soak.time, "sleep"),
        ):
            return soak.wait_until_playing(daemon, None, args)

    def test_the_run_waits_for_the_first_song(self):
        playing = {"state": "playing", "duration_micros": 200_000_000}
        self.assertEqual(self.wait([None, {"state": "buffering"}, playing]), "")
        self.assertIn("30 s long", self.wait([playing | {"duration_micros": 30_000_000}]))
        self.assertIn("says stopped", self.wait([{"state": "stopped"}]))
        self.assertIn("quit", self.wait([None], running=False))


if __name__ == "__main__":
    unittest.main()
