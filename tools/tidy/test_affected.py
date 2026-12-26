#!/usr/bin/env python3
"""Tests for affected.py. ctest runs them as tidy_affected_tests."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from affected import affected, parse_deps  # noqa: E402

FILES = {
    "src/a.cpp": "a", "tests/b.cpp": "b", "src/shared.hpp": "s", "src/only b.hpp": "o",
    "build/linux-debug/_deps/lib/lib.cpp": "l", "build/linux-debug/_deps/lib/lib.hpp": "h",
    ".clang-tidy": "checks", "tests/.clang-tidy": "more", ".github/workflows/ci.yml": "ci",
}
INCLUDES = {
    "src/a.cpp": ["src/shared.hpp", "build/linux-debug/_deps/lib/lib.hpp"],
    "tests/b.cpp": ["src/only b.hpp"],
    "build/linux-debug/_deps/lib/lib.cpp": ["src/shared.hpp"],
}


class Affected(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.head, self.base = Path(folder.name) / "head", Path(folder.name) / "base"
        for root in (self.head, self.base):
            for name, text in FILES.items():
                self.write(root, name, text)
            self.compile(root)

    def write(self, root, name, text):
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_text(text, encoding="utf-8")

    def compile(self, root, flags="", files=tuple(INCLUDES)):
        self.write(root, "build/linux-debug/compile_commands.json", json.dumps(
            [{"file": f"{root}/{file}", "command": f"clang++ -I{root}/src {flags} -c {root}/{file}"} for file in files]))

    def affected(self):
        rules = "".join(f"x.o: \\\n  {self.head}/{file} /usr/include/stdio.h"
                        + "".join(f" \\\n  {self.head}/{name.replace(' ', chr(92) + ' ')}" for name in names) + "\n"
                        for file, names in INCLUDES.items())
        return affected(parse_deps(rules), self.head, self.base)

    def test_nothing_changed(self):
        self.assertEqual(self.affected(), [])

    def test_a_source_file_brings_only_itself(self):
        self.write(self.head, "src/a.cpp", "new")
        self.assertEqual(self.affected(), ["src/a.cpp"])

    def test_a_header_brings_what_includes_it(self):
        self.write(self.head, "src/only b.hpp", "new")
        self.assertEqual(self.affected(), ["tests/b.cpp"])

    def test_a_header_that_is_gone_brings_everything(self):
        self.write(self.base, "src/gone.hpp", "old")
        self.assertEqual(self.affected(), ["src/a.cpp", "tests/b.cpp"])

    def test_a_dependency_that_changed_brings_what_includes_it(self):
        self.write(self.head, "build/linux-debug/_deps/lib/lib.hpp", "new version")
        self.assertEqual(self.affected(), ["src/a.cpp"])

    def test_a_new_file_and_a_new_flag_count(self):
        self.compile(self.base, files=["src/a.cpp"])
        self.assertEqual(self.affected(), ["tests/b.cpp"])
        self.compile(self.head, flags="-DNEW")
        self.assertEqual(self.affected(), ["src/a.cpp", "tests/b.cpp"])

    def test_the_checks_bring_everything(self):
        for name in (".clang-tidy", "tests/.clang-tidy", ".github/workflows/ci.yml"):
            self.write(self.head, name, "new")
            self.assertEqual(self.affected(), ["src/a.cpp", "tests/b.cpp"], name)
            self.write(self.head, name, FILES[name])
        self.write(self.base, "src/.clang-tidy", "gone now")
        self.assertEqual(self.affected(), ["src/a.cpp", "tests/b.cpp"])


if __name__ == "__main__":
    unittest.main()
