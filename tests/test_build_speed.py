#!/usr/bin/env python3
"""Tests for cmake/BuildSpeed.cmake. ctest runs them as build_speed_tests."""

import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
MODULE = REPO / "cmake" / "BuildSpeed.cmake"
CMAKE = os.environ.get("AM_CMAKE") or shutil.which("cmake") or "cmake"
NINJA = shutil.which("ninja")
MAKE = shutil.which("make")


def make_executable(path: Path) -> str:
    """Makes a program that's only ever found, never run. Returns its path as CMake writes it."""
    if os.name == "nt":  # find_program() looks for .com and .exe there, not .cmd
        path = path.with_suffix(".exe")
    path.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path.as_posix()


def parse_markers(output: str) -> dict[str, str]:
    values = {}
    for line in output.splitlines():
        if line.startswith("-- RESULT:"):
            key, _, val = line[len("-- RESULT:") :].partition("=")
            values[key] = val
    return values


class BuildSpeedTest(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def configure_none(
        self,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str | None] | None = None,
        preamble: str = "",
        epilogue: str = "",
    ) -> tuple[dict[str, str], str]:
        src = self.root / "src"
        build = self.root / "build"
        if src.exists():
            shutil.rmtree(src)
        if build.exists():
            shutil.rmtree(build)
        src.mkdir()
        cmake_lists = f"""cmake_minimum_required(VERSION 3.25)
project(test_build_speed LANGUAGES NONE)
{preamble}
include("{MODULE.as_posix()}")
message(STATUS "RESULT:C_LAUNCHER=${{CMAKE_C_COMPILER_LAUNCHER}}")
message(STATUS "RESULT:CXX_LAUNCHER=${{CMAKE_CXX_COMPILER_LAUNCHER}}")
message(STATUS "RESULT:MSVC_DBG=${{CMAKE_MSVC_DEBUG_INFORMATION_FORMAT}}")
message(STATUS "RESULT:CMP0141=${{CMAKE_POLICY_DEFAULT_CMP0141}}")
message(STATUS "RESULT:NO_PCH=${{CMAKE_DISABLE_PRECOMPILE_HEADERS}}")
message(STATUS "RESULT:SDL3=${{FETCHCONTENT_SOURCE_DIR_SDL3}}")
message(STATUS "RESULT:CATCH2=${{FETCHCONTENT_SOURCE_DIR_CATCH2}}")
message(STATUS "RESULT:IMGUI=${{FETCHCONTENT_SOURCE_DIR_IMGUI}}")
{epilogue}"""
        (src / "CMakeLists.txt").write_text(cmake_lists, encoding="utf-8")

        env = os.environ.copy()
        for key in ("CMAKE_C_COMPILER_LAUNCHER", "CMAKE_CXX_COMPILER_LAUNCHER", "AM_DEPS_CACHE_DIR"):
            env.pop(key, None)
        if extra_env:
            for key, value in extra_env.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value

        cmd = [CMAKE, "-S", str(src), "-B", str(build)]
        if NINJA:
            cmd.extend(["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={NINJA}"])
        elif MAKE:
            cmd.append(f"-DCMAKE_MAKE_PROGRAM={MAKE}")
        if extra_args:
            cmd.extend(extra_args)
        result = subprocess.run(
            cmd, env=env, capture_output=True, text=True, encoding="utf-8", check=False
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return parse_markers(result.stdout), result.stdout

    def test_prefers_ccache_over_sccache(self) -> None:
        tools = self.root / "bin"
        tools.mkdir()
        ccache = make_executable(tools / "ccache")
        make_executable(tools / "sccache")
        values, _ = self.configure_none(
            extra_args=["-DAM_USE_FAST_LINKER=OFF", "-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF"],
            extra_env={"PATH": str(tools)},
        )
        self.assertEqual(values["C_LAUNCHER"], ccache)
        self.assertEqual(values["CXX_LAUNCHER"], ccache)

    def test_falls_back_to_sccache(self) -> None:
        tools = self.root / "bin"
        tools.mkdir()
        sccache = make_executable(tools / "sccache")
        values, _ = self.configure_none(
            extra_args=["-DAM_USE_FAST_LINKER=OFF", "-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF"],
            extra_env={"PATH": str(tools)},
        )
        self.assertEqual(values["C_LAUNCHER"], sccache)
        self.assertEqual(values["CXX_LAUNCHER"], sccache)

    def test_compiler_cache_opt_out_and_caller_override(self) -> None:
        tools = self.root / "bin"
        tools.mkdir()
        make_executable(tools / "ccache")

        disabled, _ = self.configure_none(
            extra_args=[
                "-DAM_USE_COMPILER_CACHE=OFF",
                "-DAM_USE_FAST_LINKER=OFF",
                "-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF",
            ],
            extra_env={"PATH": str(tools)},
        )
        self.assertEqual(disabled["C_LAUNCHER"], "")
        self.assertEqual(disabled["CXX_LAUNCHER"], "")

        explicit, _ = self.configure_none(
            extra_args=[
                "-DCMAKE_CXX_COMPILER_LAUNCHER=custom-cxx",
                "-DAM_USE_FAST_LINKER=OFF",
                "-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF",
            ],
            extra_env={"PATH": str(tools), "CMAKE_C_COMPILER_LAUNCHER": "env-c"},
        )
        self.assertEqual(explicit["C_LAUNCHER"], "env-c")
        self.assertEqual(explicit["CXX_LAUNCHER"], "custom-cxx")

    def test_msvc_flags_go_with_any_ccache_and_keep_release_free_of_debug_info(self) -> None:
        tools = self.root / "bin"
        tools.mkdir()
        ccache = make_executable(tools / "ccache")
        args = ["-DAM_USE_FAST_LINKER=OFF", "-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF"]
        found = {"PATH": str(tools)}
        # An empty folder: on Windows CMake doesn't configure without a PATH.
        empty = self.root / "empty"
        empty.mkdir()
        none = {"PATH": str(empty)}
        # CI names its launcher in the environment.
        named = {**none, "CMAKE_C_COMPILER_LAUNCHER": "ccache", "CMAKE_CXX_COMPILER_LAUNCHER": "ccache"}
        for env, launcher in ((found, ccache), (named, "ccache")):
            with self.subTest(launcher=launcher):
                values, _ = self.configure_none(args, env, preamble="set(MSVC TRUE)")
                self.assertEqual(values["CXX_LAUNCHER"], launcher)
                self.assertEqual(values["MSVC_DBG"], "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
                self.assertEqual(values["CMP0141"], "NEW")
                self.assertEqual(values["NO_PCH"], "ON")

        # An empty format is a choice too: no debug info at all.
        values, _ = self.configure_none(
            [*args, "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT="], found, preamble="set(MSVC TRUE)"
        )
        self.assertEqual(values["MSVC_DBG"], "")

        # Without a cache, or with another launcher, MSVC's own defaults stay.
        for env in (none, {**none, "CMAKE_CXX_COMPILER_LAUNCHER": "other"}):
            with self.subTest(env=env):
                values, _ = self.configure_none(args, env, preamble="set(MSVC TRUE)")
                self.assertEqual(values["MSVC_DBG"], "")
                self.assertEqual(values["NO_PCH"], "")

    def make_deps(self) -> Path:
        cache = self.root / "deps"
        for name in ("sdl3", "catch2"):
            (cache / f"{name}-src").mkdir(parents=True)
            (cache / f"{name}-src" / "CMakeLists.txt").write_text(f"# {name}\n", encoding="utf-8")
        (cache / "imgui-src").mkdir()  # empty: must be skipped
        shutil.copy(REPO / "cmake" / "Dependencies.cmake", cache)
        return cache

    def test_deps_cache_reuses_non_empty_dirs_and_respects_override(self) -> None:
        cache = self.make_deps()
        custom_sdl = self.root / "custom-sdl3"
        custom_sdl.mkdir()
        values, _ = self.configure_none(
            extra_args=[
                "-DAM_USE_COMPILER_CACHE=OFF",
                "-DAM_USE_FAST_LINKER=OFF",
                f"-DFETCHCONTENT_SOURCE_DIR_SDL3={custom_sdl.as_posix()}",
            ],
            extra_env={"AM_DEPS_CACHE_DIR": cache.as_posix()},
        )
        self.assertEqual(values["SDL3"], custom_sdl.as_posix())
        self.assertEqual(values["CATCH2"], (cache / "catch2-src").as_posix())
        self.assertEqual(values["IMGUI"], "")

    def test_deps_cache_of_other_versions_is_ignored(self) -> None:
        cache = self.make_deps()
        args = ["-DAM_USE_COMPILER_CACHE=OFF", "-DAM_USE_FAST_LINKER=OFF", f"-DAM_DEPS_CACHE_DIR={cache.as_posix()}"]
        pins = cache / "Dependencies.cmake"
        pins.write_text(pins.read_text(encoding="utf-8").replace("URL_HASH SHA256=4", "URL_HASH SHA256=5", 1),
                        encoding="utf-8")
        values, output = self.configure_none(args)
        self.assertEqual(values["CATCH2"], "")
        self.assertIn("Not reusing", output)

        pins.unlink()
        values, output = self.configure_none(args)
        self.assertEqual(values["CATCH2"], "")
        self.assertIn("Not reusing", output)

    def test_fetchcontent_takes_the_sources_from_the_cache(self) -> None:
        cache = self.make_deps()
        # Nothing may be downloaded here, so this fails if the sources aren't used.
        values, _ = self.configure_none(
            [f"-DAM_DEPS_CACHE_DIR={cache.as_posix()}", "-DAM_USE_COMPILER_CACHE=OFF",
             "-DAM_USE_FAST_LINKER=OFF", "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"],
            epilogue=f"""include("{(REPO / 'cmake' / 'Dependencies.cmake').as_posix()}")
FetchContent_MakeAvailable(Catch2)
message(STATUS "RESULT:USED=${{catch2_SOURCE_DIR}}")
""",
        )
        self.assertEqual(values["USED"], (cache / "catch2-src").as_posix())

    def test_linux_fast_linker_detects_lld_and_respects_overrides(self) -> None:
        if sys.platform != "linux" or not shutil.which("ld.lld"):
            self.skipTest("Linux with ld.lld required")
        src = self.root / "cxx_src"
        src.mkdir()
        (src / "main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        (src / "CMakeLists.txt").write_text(
            f"""cmake_minimum_required(VERSION 3.25)
project(test_lld LANGUAGES CXX)
include("{MODULE.as_posix()}")
add_executable(app main.cpp)
get_directory_property(_am_link_opts LINK_OPTIONS)
message(STATUS "RESULT:LINK_OPTS=${{_am_link_opts}}")
""",
            encoding="utf-8",
        )

        # A linker chosen there would win over lld.
        env = {**os.environ, "LDFLAGS": ""}

        def run_case(name: str, args: list[str]) -> dict[str, str]:
            build = self.root / f"cxx_build_{name}"
            cmd = [CMAKE, "-S", str(src), "-B", str(build), "-DAM_USE_COMPILER_CACHE=OFF"] + args
            res = subprocess.run(cmd, env=env, capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            return parse_markers(res.stdout)

        on = run_case("on", [])
        self.assertIn("-fuse-ld=lld", on["LINK_OPTS"])

        off = run_case("off", ["-DAM_USE_FAST_LINKER=OFF"])
        self.assertNotIn("-fuse-ld=lld", off["LINK_OPTS"])

        custom = run_case("custom", ["-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=bfd"])
        self.assertNotIn("-fuse-ld=lld", custom["LINK_OPTS"])

    def test_fast_linker_leaves_c_programs_to_the_c_compiler(self) -> None:
        if sys.platform != "linux" or not shutil.which("ld.lld") or not MAKE:
            self.skipTest("Linux with ld.lld and make required")
        src = self.root / "mixed_src"
        src.mkdir()
        (src / "main.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
        (src / "main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        # C comes on after BuildSpeed, as it does here when SDL3 is added.
        (src / "CMakeLists.txt").write_text(
            f"""cmake_minimum_required(VERSION 3.25)
project(test_mixed LANGUAGES CXX)
include("{MODULE.as_posix()}")
enable_language(C)
add_executable(c_app main.c)
add_executable(cxx_app main.cpp)
""",
            encoding="utf-8",
        )
        build = self.root / "mixed_build"
        subprocess.run(
            [CMAKE, "-S", str(src), "-B", str(build), "-G", "Unix Makefiles", "-DAM_USE_COMPILER_CACHE=OFF"],
            env={**os.environ, "LDFLAGS": ""}, capture_output=True, check=True,
        )
        self.assertNotIn("-fuse-ld", (build / "CMakeFiles/c_app.dir/link.txt").read_text(encoding="utf-8"))
        self.assertIn("-fuse-ld=lld", (build / "CMakeFiles/cxx_app.dir/link.txt").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
