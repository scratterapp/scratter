# Collaboration guide

`@cocoa55` and `@kerelosgayed` work in parallel behind `src/pal/`. The daemon
and client consume platform-neutral interfaces and never contain platform
conditionals.

## Platform mapping

| Linux | Windows |
| --- | --- |
| `epoll` | IOCP |
| `AF_UNIX SOCK_SEQPACKET` | Overlapped Named Pipes |
| `shm_open` | `CreateFileMappingW` |
| PipeWire | WASAPI |
| sd-bus MPRIS v2 | WinRT SMTC |
| libsecret | DPAPI |

## Module roadmap

1. Agree on the interface and message/telemetry contract in a shared-contract PR.
2. Add Linux and Windows interface-preserving stubs; both developers review the
   contract before platform work begins.
3. Implement one platform module at a time: IPC, shared memory, credential vault,
   media controls, then audio sink.
4. Test each implementation in isolation with a platform-local harness and the
   smallest relevant CMake target.
5. Connect the module through `am_pal`, then run daemon/client smoke tests on both
   platforms.
6. Integrate cross-platform behavior only after both implementations pass their
   local tests; keep UI and daemon code free of platform branches.

CI builds both platforms for every pull request, except one that changes only
documentation. On `main`, merges that land while a run is going share the next run.

## How to work an issue

1. Pick an issue from the pinned roadmap whose "blocked by" items are all closed.
   Shared items (`src/common/`, `src/pal/interfaces/`) come before the platform items
   that build on them.
2. Branch from `main` with a plain name: `feature/crc32c`, `fix/ipc-frame`.
3. Write the test first when you can. Every `tests/test_*.cpp` is its own executable
   listed in `AM_TESTS` in `tests/CMakeLists.txt`; `ctest` fails if one is missing.
4. Build and test with `linux-debug` (or `windows-msvc-debug`), then run the sanitizer
   that matters for the change: `linux-tsan` for anything with threads, `linux-asan`
   for anything that parses bytes or does pointer math.
5. Open a PR. When it touches a shared contract or Windows code, CODEOWNERS asks
   both robbie and kero, and it can't merge without the other one's approval.
   Anywhere else, ask for a review yourself.

A nightly job (`.github/workflows/mutation.yml`) makes small changes to `src/common/`
and `src/daemon/` with [Mull](https://github.com/mull-project/mull) and lists each
change the tests still pass on, in the run's summary. It never fails a PR; a
surviving mutant is a line worth a test, or an issue saying why not.
`tools/mutation/mull.yml` sets what it mutates.

`tools/styx/PlayQueue.lean` says what the play queue should do. After changing the queue
or playback, run `tools/styx/run.py` (Linux on x86-64 only; elsewhere the pull request's
own check covers it). It gives made-up runs of commands to the spec and to
the daemon's code and prints the shortest one that ends differently. A bug it finds gets a
normal test too. If the queue should behave in a new way, change the spec in the same PR.
