#!/usr/bin/env python3
"""Tests for footprint.py. ctest runs them as footprint_tests."""

import importlib.util
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("footprint", HERE / "footprint.py")
footprint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(footprint)

MB = 1024  # KiB


class MemoryLine(unittest.TestCase):
    def test_under_the_goal(self):
        self.assertEqual(footprint.memory_line(89 * MB, 0, True),
                         "memory: 89 MB really used (PSS + swap), goal under 115 MB: meets")

    def test_over_the_goal(self):
        self.assertTrue(footprint.memory_line(424 * MB, 0, True).endswith(": over"))

    def test_a_little_swap_counts_towards_the_goal(self):
        self.assertIn("116 MB", footprint.memory_line(112 * MB, 4 * MB, True))
        self.assertTrue(footprint.memory_line(112 * MB, 4 * MB, True).endswith(": over"))

    def test_swapped_out_memory_gets_no_verdict(self):
        # #524: this used to say 50 MB, "meets", for a daemon that uses 424 MB.
        line = footprint.memory_line(50 * MB, 160 * MB, True)
        self.assertIn("at least 210 MB, 160.0 MB of it swapped out", line)
        self.assertIn("don't compare", line)
        self.assertNotIn("meets", line)

    def test_unreadable_processes_get_no_verdict(self):
        line = footprint.memory_line(50 * MB, 0, False)
        self.assertIn("run with sudo", line)
        self.assertNotIn("meets", line)


if __name__ == "__main__":
    unittest.main()
