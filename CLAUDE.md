# Working in Scratter

An unofficial native Apple Music client (Linux and Windows, C++23) in two processes:
`scratterd`, a headless daemon (hidden CEF for Widevine decryption, lock-free ring
buffer to PipeWire/ALSA/WASAPI, media controls, keyring), and `am-ui`, an ImGui window
that talks to it over binary IPC and a shared-memory telemetry page and can close
without stopping playback. `AGENTS.md` points here.

## Checks do most of the enforcing

Build, test and lint; a rule broken here fails one of these, so run them instead of
reading rules:

```sh
cmake --preset linux-debug && cmake --build --preset linux-debug && ctest --preset linux-debug
run-clang-tidy -p build/linux-debug -quiet "$PWD/(src|tests|tools|bench)/"
clang-format -i <files you changed>
```

`ctest` includes `check_rules` (`tools/check_rules/check_rules.py`): no OS checks or
platform headers outside `src/pal/`, no CEF headers in what `am-ui` links, includes
follow its `LAYERS` table, NOLINTs name their checks and say why, every
`tests/test_*.cpp` is registered, no secrets or CEF/Widevine files tracked, doc paths
exist, no app name in a string literal (use `am::common::kAppName`), nothing from its
`BANNED` list. Warnings are errors, exceptions and RTTI are off, and clang-tidy fails
on an ignored `std::expected`. Also build with Clang (`-DCMAKE_CXX_COMPILER=clang++`,
as CI does): it warns on sign conversions GCC doesn't.
Use `linux-asan` for code that parses bytes or does pointer math, `linux-tsan` for
threads, `linux-rtsan` for audio-thread code (mark it `AM_NONBLOCKING`, from
`src/common/nonblocking.hpp`). If a check blocks you and the fix isn't clear, stop
and say so; don't silence it.

After changing the window or playback controls, look at it: `tools/try_window/try_window.py`
opens the real window on a hidden screen, clicks and types what you ask, and saves
screenshots (Linux; `--help` lists the steps). It isn't signed in and makes no sound, so
say in the PR what still needs a person with an Apple ID or ears. To check only the
daemon, use `tools/smoke/smoke.py`.

Before shipping any functional change, run the verify skill
(`.claude/skills/verify/SKILL.md`) and put its tier and evidence in the PR.

When a mistake repeats, add a check that fails on it. Add a line here only if no check
can catch it.

## What no check catches

- **Ownership.** robbie (`@cocoa55`) owns `src/pal/linux/`, kero (`@kerelosgayed`)
  owns `src/pal/win32/`. `src/common/`, `src/pal/interfaces/`, the root
  `CMakeLists.txt` and `cmake/` are shared contracts: change them in their own PR,
  before either platform builds on them. If the platform you're working on
  isn't clear, ask. Windows work starts at `docs/windows/START_HERE.md` (presets
  `windows-msvc-*`, from a Developer PowerShell); Windows-only code can't build in a
  Linux container, so the Windows CI job builds it.
- **The audio callback** (and the ALSA sink's playback loop around it) must not
  allocate, lock or make syscalls of ours after stream setup. `linux-rtsan` catches
  this only in the functions marked `AM_NONBLOCKING` and only on the paths tests run.
- **Keep it a player.** No recording, saving or exporting decrypted audio, no DRM
  bypass, never ship the Widevine CDM.
- **Code:** RAII for every resource; errors as `std::expected` or an error code, marked
  `[[nodiscard]]`; `const`, `constexpr` and `static_assert` where they fit. Plain beats
  clever; no abstraction until a second user needs it. Match the code and tests around
  you. Catch2 runs without exceptions, so a failing `REQUIRE` ends the test case; use
  `CHECK` to keep going.
- **Tests first.** Every feature gets tests. Before changing thinly tested code, pin
  today's behavior with tests; if it looks wrong, keep the test matching it and open an
  issue instead of changing it in passing.
- **Scope.** One issue per branch, from `main`, the smallest change that closes it,
  unrelated finds as new issues. Check open PRs first; the other developer may be on
  it. If an approach fails twice, stop and write up the alternatives. PRs say which
  checks ran (CI checks the branch name and `Closes #N` or `Part of #N`).
- **No AI attribution** in review comments or replies either. CI checks commits and
  PR descriptions; nothing checks comments.
- **Open decisions** (new third-party dependencies, how CEF with AAC gets built for
  releases, how users will get a developer token): raise them with robbie and kero
  rather than picking one. Decided for Windows (#200): full songs play through the
  system's WebView2, never shipped by us, with its decoded audio tapped through Web Audio
  into our own output only (still "a player"; a future runtime could zero Web Audio
  for protected media). CEF stays on Windows behind `AM_WITH_CEF`, for debugging.
