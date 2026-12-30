# Collaboration guide

`@cocoa55` and `@kerelosgayed` work in parallel behind `src/pal/`, whose
interfaces are all the daemon and client see of a platform.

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
   local tests.

CI builds both platforms for every pull request, except one that changes only
documentation. On `main`, merges that land while a run is going share the next run.

## How to work an issue

1. Pick an issue from the pinned roadmap whose "blocked by" items are all closed.
   Shared items (`src/common/`, `src/pal/interfaces/`) come before the platform items
   that build on them.
2. Branch from `main`: `feature/crc32c`, `fix/ipc-frame`.
3. Write the test first when you can.
4. Build and test as `CLAUDE.md` says (on Windows with `windows-msvc-debug`).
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

Another nightly job (`.github/workflows/soak.yml`) plays the test tone for an hour into
a silent PipeWire output while `amctl` keeps sending commands, and fails if memory grows
or the sound stops. `tools/soak/soak_silent.sh` is the same run on your machine.

`tools/ci_report/ci_report.py` prints how long pull requests wait for CI, the slowest
job and step, and how many jobs were flaky, for this week and the one before. Run it
before and after a change meant to make CI faster. `.github/workflows/weekly-report.yml` puts the
last week's numbers in its run summary every Monday, for merged pull requests and `main` only.
