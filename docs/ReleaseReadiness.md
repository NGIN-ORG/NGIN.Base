# Release-readiness audit

**Hold as of 2026-12-20.** The six Linux regression cases pass. The runner
follow-up passed 46 of 47 matched latency and setup comparisons. Fallback
cold open and historical performance limits remain open. Track native results
by commit. The [August record](measurements/release-readiness-2026-08-05.md)
describes the previous seven-component package.

## Runner and platform follow-up

[Hosted run 50687035477](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50687035477)
tested `09f65f8a883760cc0c25883366a2638a6ede42af`. Linux ARM64 and the Windows
static and shared install suites passed. [Workspace run 50687058580](https://github.com/NGIN-ORG/NGIN/actions/runs/50687058580)
passed Hello.IO on Linux and Windows. AppleClang exposed three additional
include problems. Include the CommonCrypto error declarations and the CLI's
algorithm declarations directly. On libc++ without C++23 stack traces, disabled
capture now yields an empty range. GCC passed both exception tests with capture
on and off. Clang 20 with libc++ compiled and ran the disabled getter and
correctly rejected capture at configure time. The CLI passed all 66 local tests.
The native suite now reports any individual test that exceeds 90 seconds.

[Hosted run 50686069852](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50686069852)
tested Base `ce18418713fee212e5b6d0dd9da2934b1d71a2bb`. The workspace adopted
that source in `46ea56059a321870b33c0e280c820b96b3f07809`. Linux GCC and Clang,
the scalar/SSE2/AVX2 matrix, corpus replay and both static install jobs passed.
Linux GCC executed the AVX-512 kernel. The expanded matrix found additional
issues that require a fresh run.

- AppleClang reached the certificate store after the earlier fiber fixes.
  The checked Core Foundation handle now converts explicitly to the Security
  API's non-const opaque type before the read-only copy.
- MSVC rejected thread-local DLL data in WorkBudget and DispatchBudget.
  Export the operations and keep the accounting variables in Execution.
- Isolated Linux shared consumers could load direct dependencies but failed
  to locate indirect siblings. Each installed component now adds its own
  relative search path. The matrix checks the endpoint and reclaimer exports.
- Linux ARM64 rejected zero as a saved FPCR value. Zero is a valid default.
  Compare the exact control values before and after the switch. Also preserve
  d8 through d15 and interleave two fibers with different register values.
  Both ARM64 translation units cross-compiled locally. Native execution is
  required to verify the switch.

The runtime now claims the new driver's thread ID under the loop ownership
lock. This removes the promise allocation and caller wait for the first time
slice. A failed launch leaves the original state unchanged. A competing driver
is rejected synchronously. An immediate shutdown waits for the committed
driver. All 64 selected runner and loop tests passed, including repeated
immediate shutdown with queued work and a competing runner.

The [five-process comparison](measurements/runner-runtime.csv) used the same
historical controls, the `ce18418` runtime and the runner change. Three I/O
fixtures rotated across all four trees, async across three, and mixed across
the last two. The [raw evidence](measurements/runner-samples.txt) contains
85 timing processes, three separate allocation runs and 18 startup diagnostic
runs. All exited successfully. These binaries predate the separate platform
fixes. The candidate column identifies the runner experiment.

| Measure in µs | Matched original | Before runner change | After | After range |
| --- | ---: | ---: | ---: | ---: |
| Network startup | 329.925 | 261.639 | 307.322 | 195.079–418.056 |
| Native startup through first open | 360.680 | 708.309 | 504.207 | 284.060–1,139.950 |
| Eight-socket setup | 317.314 | 368.663 | 318.779 | 223.541–1,397.320 |
| Fallback startup through first open | 174.970 | 280.412 | 282.247 | 142.956–332.970 |

The separate nine-pair diagnostic reduced median runner construction from
63.985 to 33.637 µs for native files and 62.122 to 33.228 µs for fallback.
All matched warm limits passed. The fallback cold result exceeded its
262.455 µs limit. Only 19 of 37 historical comparisons passed. Median single
cancellation and idle shutdown took 197.155 and 113.707 µs. Network idle CPU
fell by at least 99%. The next measurement must isolate first-worker startup
and initial dispatch. Retain the wide ranges and the earlier missed gates.

## Original stabilization candidate and evidence

The first stabilization run used a working tree based on Base
`3f184f00d21764578b420a3f51caf4a1d103b87e` and workspace
`5919e647312f2137462b0ff533704b6e6c67aa9c`. The Base source digest is
`8181750fcdb024ae6eb0b14935124085bb0379e9dbf312fe4bf015e97694bf95`.
The two workspace build inputs hash to
`1bfdb4057fe13b34be5e58fe5a2406fcd0f471a1adc24f0aca3430eabbe9452d`.
Recreate the first digest in Base and the second in the workspace root on Linux.

```sh
git ls-files -co --exclude-standard -z -- include src cmake benchmarks tests examples .github CMakeLists.txt CMakePresets.json | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum
sha256sum Examples/Hello.IO/src/main.cpp Packages/NGIN.Core/CMakeLists.txt | sha256sum
```

Local runs used WSL2 Linux 6.18.58.1 x86-64 on a Core i7-13700KF,
GCC 15.2 and libstdc++ with C++23. Clang 20 used the same standard library.
Tests used Debug static by default, sanitizers used RelWithDebInfo and timings
used Release static. Native access was enabled for loopback and io_uring.
Linux used epoll, io_uring and explicit worker fallback. The timing runs
preceded the final allocator reset, provider and test-only edits. Recheck
release gates on a committed candidate. Local logs live under
`build/stabilization/evidence/` and are outside the shipped package.

## Regression and failure contracts

The [before and after evidence](measurements/stabilization-allocations.txt)
starts with the six failures reproduced on the reviewed source.

| Plan item | Observable outcome and implementation | Regression coverage |
| --- | --- | --- |
| 1.1 | A four-byte partial append previously reported eight-byte success. Write through the existing complete-transfer loop, fail on no progress and flush only after completion. A failed append can leave a prefix. | [Scripted writes and POSIX file limit](../tests/IO/WholeFile.cpp) |
| 1.2 | A 128 MiB sparse read under a 64 MiB limit previously terminated. Reserve, growth and conversion failures return `SystemError` with `ENOMEM` or `EOVERFLOW`. A diagnostic can lose context while preserving the original numeric error. | [Allocation injection, child limits and post-rename failure](../tests/IO/WholeFile.cpp) |
| 1.3 | A small receive buffer previously exposed payload bytes as a second header. Report `MessageTooLarge` and close both directions on lost framing. Preserve the initiating error or stop. | [Fragmented frames and interrupted transfers](../tests/Net/Framing.cpp) |
| 2.1 | Constructor allocation four previously leaked two allocations. Roll back each completed shard and the current partial table. | [Constructor failure sweep](../tests/Containers/ConcurrentHashMap.cpp) |
| 2.2 | A failed removal previously left size one and no key. Prepare replacement nodes and retirement records before publication. User hash, equality, copy and updater exceptions propagate. Multi-shard operations commit per shard. | [Mutation, collision and callback failures](../tests/Containers/ConcurrentHashMap.cpp) and the existing coverage and stress suites |
| 2.3 | Five drains previously missed a worker's pending callback. The shared domain owns pending work. Active guards pin epochs and any participant may drain outside the lock. | [Worker exit, nesting, reentrancy, 4,100 short-lived threads and 4,100 live guards](../tests/Memory/EpochReclaimerTests.cpp) |

For 2.4, use the following failure rules when extending the affected APIs.

- Allocators signal exhaustion with null. Owning containers and factories can
  throw on allocation or construction. Deallocation and retirement callbacks
  must not throw. `Contains` has the same callback behavior as lookup.
  [Interner tests](../tests/Utilities/StringInterner.cpp) cover page exhaustion
  (`INVALID_ID`), throwing metadata allocation and locks, two allocator domains,
  reset and reuse. Interner moves require exclusive access.
- Whole-file helpers retain typed results. A throwing `IVirtualMount::CanResolve`
  stops resolution. `bestEffortDurable` flushes the file. Request directory
  durability explicitly with `ReplaceOptions::flushParentDirectory`. A failed
  directory flush after rename leaves the destination changed. See [IO](IO.md).
- [Async](Async.md) distinguishes domain errors, scheduler faults and stopped
  completion. [Execution](Execution.md) and [runtime contracts](IORuntimeContracts.md)
  define admission, completion reservations and borrowed lifetimes. Cancellation
  alone never authorizes reuse of an in-flight buffer. Runtime drainage can
  precede delivery on an external executor. Drive and join its owners.
- Process timeouts and requested cancellation are child outcomes. Launch,
  stream and wait failures use `ProcessError`. Resolver workers retain native
  work after early caller completion. TLS distinguishes transport, cancellation
  and handshake timeout. JSON and XML expose typed parse and write diagnostics.

## Verification by phase

| Phase | Local result | Scope and remaining evidence |
| --- | --- | --- |
| 0–2 | GCC Debug passed 1,061 of 1,068 non-package cases with seven skips. The last case added mount failure and recovery coverage. | Windows IOCP, AVX-512 and five provider-dependent TLS cases skipped. The enabled TLS run covered those five. All 357 installed headers have owners and 345 public headers compiled independently. |
| 3 | Clang passed 124 of 125 focused cases. ASan/UBSan and TSan each passed 121 of 122 focused cases plus 101 async/runtime cases. | AVX-512 skipped on each host configuration. All nine interner cases and the new mount test passed separately on all four builds. Process limits and link-time fault injection run only in unsanitized Linux static tests. Full Clang and sanitizer suites remain for CI. |
| 3 | Scalar, SSE2 and AVX2 dispatch configurations passed. | AVX-512 and native NEON execution remain open. |
| 4 | All eight component consumers and the complete consumer ran in Linux static, shared and combined configurations. | Static Net initially lacked sandbox socket access and passed with loopback enabled. Serialization also ran in an isolated shared prefix. Windows DLL verification remains open. |
| 5 | T22 Linux functionality refreshed. T23 remains open. | See [measurements](#performance-decision) and the [R01–R23 trace](AsyncRuntime/Tasks.md#requirement-coverage). |
| 6 | README ownership example, CLI 66 cases / 695 assertions, Core 44 cases and workspace CTest 84 cases passed. | Workspace workflow, test binaries, MetaGen scanner and Hello.Native, Hello.Hosted, Hello.Reflection and all three Hello.IO modes passed. Hello.IO joined its tasks. |
| 7 | OpenSSL passed 32 cases including six TLS cases. BoringSSL and libsodium each passed 26. The missing-provider and incompatible-option configurations failed as intended. | Linux builds used separate provider trees. Disabled behavior ran in the default suite. Platform providers require native checks. |
| 7 | Seven existing Serialization harnesses each replayed 18 fixed JSON/XML inputs with `-runs=1`. All 126 invocations succeeded. | This was bounded corpus replay. The normal suite covered incremental parsing, limits and chunk boundaries. |

Additional workspace checks passed for UI async (6), Log (28), Reflection (5)
and ECS (106). The first installed ECS test could not discover Base. Pointing
`CMAKE_PREFIX_PATH` at the candidate combined install allowed the entire ECS
suite to pass. ECS was already modified locally and its source was left intact.
The Reflection example used a fresh multi-profile package lock.

### Hosted failures and native follow-up

[Run 48437217276](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/48437217276)
passed Linux GCC, Linux Clang, TSan and installed consumers on the previous
source. The [updated workflow](../.github/workflows/correctness.yml) defines
native, sanitizer, installed-consumer, scan-fallback, parser-corpus and
provider jobs. The runner follow-up above records the first hosted results.

- The sanitizer log implicated `ArrayStorage<unsigned char, 64>` at
  `BackendTraits.hpp:45` in the AVX-512 path of two runtime scan tests.
  The variant now keeps 64-byte vector operations local to its compiled
  translation unit and bounds the tail. Run both cases with actual AVX-512
  dispatch under ASan/UBSan. Save CPU flags, build flags and dispatch output.
- AppleClang ARM64 encountered ELF assembly directives, an unavailable ARM
  hint and SDK feature requirements for `ucontext`. Source selection now
  follows the fiber backend, the Darwin source declares its SDK features and
  ARM uses the supported yield hint. Verify Darwin switching, thread tests,
  kqueue, host-loop wakeups, timers and fallback files. Check Linux ARM64
  assembly and NEON independently.
- Windows step diagnostics were unavailable and the log request returned
  HTTP 404. The cause remains unknown. Preserve configure, build and CTest
  output on a fresh MSVC run. Verify IOCP file and socket associations,
  in-flight close, cancellation and shutdown, and shared DLL consumers.
  The workflow now saves failure artifacts.

## Components and migration

[Component ownership](Components.md) defines the eight public targets.
The installed public headers are the intended source interface. Treat
`detail/`, private backend attachments and measurements as implementation
details. The [epoch domain](Memory.md) remains experimental. Include
`NGIN/Memory/EpochReclaimer.hpp` directly and link Foundation. Join participants
and drain before unloading the owning library. All participants must use the
same Foundation instance.

Link IO directly when using files alongside Serialization. Core now does so.
Serialization alone requires Foundation and parses JSON and XML without IO,
IORuntime or Execution. The package checks calculate the expected closure
independently, reject missing required components and check linkage aliases.
Plaintext Net remains independent of IO, Crypto and NetTLS. Use
[SocketHandle::LocalEndpoint](Network.md) for bound addresses. Serialize
framing operations and retain buffers through completion. Use scoped spawn,
supervised transfer and `Race` as shown in the [README](../README.md).

Rebuild consumers together. Changes to component dependencies, exception
specifications, framing behavior and the experimental guard layout are
observable. This audit makes no binary compatibility guarantee. Maintain the
documented source contracts and record further breaking changes explicitly.

Linux Release artifact sizes in bytes come from the combined install. These
are file lengths including metadata. The shared consumer run exercised dynamic
loading. `nm -D --defined-only -C` confirmed the new Foundation guard and
Net local endpoint symbols.

| Component | Static | Shared |
| --- | ---: | ---: |
| Foundation | 46,190 | 115,144 |
| Execution | 357,066 | 231,008 |
| IORuntime | 180,712 | 133,976 |
| IO | 2,391,880 | 1,282,408 |
| Serialization | 767,284 | 507,656 |
| Crypto | 489,402 | 326,208 |
| Net | 573,000 | 374,536 |
| NetTLS | 431,402 | 303,424 |

## Performance decision

R21 and T23 remain open. The [comparison table](measurements/stabilization-runtime.csv)
contains **44 passing and three failing matched comparisons**. All matched warm
means and p50, p95 and p99 metrics met the 20% and 25% limits respectively.
Only 18 of 37 comparable measurements met the separately recorded historical
limits. Blank historical cells indicate no matching measurement. Keep the
original thresholds for both comparisons.

| Failed cold measure in µs | Matched original | Reviewed Base | Candidate median | Candidate range | Change from original |
| --- | ---: | ---: | ---: | ---: | ---: |
| Network startup | 232.655 | 350.765 | 372.025 | 281.982–621.069 | +59.9% |
| Native file startup through first open | 442.362 | 444.548 | 739.080 | 553.106–758.877 | +67.1% |
| Eight-socket setup | 213.684 | 391.648 | 464.338 | 260.858–837.812 | +117.3% |

A separate nine-pair diagnostic alternated the reviewed and candidate trees
with `IORuntimeFileBenchmarks --cold-breakdown`. Native total medians were
357.960 and 335.526 µs respectively. Candidate runtime construction, runner
startup and first open had individual medians of 10.086, 64.295 and 261.145 µs.
First open varied from 197.678 to 737.879 µs. Fallback totals moved from
165.693 to 184.469 µs. The diagnostic did not reproduce a consistent native
slowdown. It omits the original control and cannot supersede the five-run
comparison. Separate worker startup, backend registration and first delivery
on a quiet host before changing runtime behavior. Profile the eight-socket
admission path separately. Keep the caller's ownership and cancellation costs
in the end-to-end rerun.

- [Raw runs](measurements/stabilization-samples.txt) preserve process order,
  five timing rounds and the 18 separate diagnostic processes.
  [Candidate medians and ranges](measurements/stabilization-runtime-detail.csv)
  include mixed load, fairness, idle, cancellation and shutdown. The 95 timing
  processes used the [T23 fixtures and archive procedure](AsyncRuntime/Performance.md#reproduction-and-evidence)
  with original `203f704e`, checkpoint `b44612e`, reviewed `3f184f00` and the
  working tree. Rotate version order for the three sequential I/O fixtures
  (100 warmups and 2,000 measured operations). Async used a fixed checkpoint,
  reviewed, candidate order. Mixed and map ran on the last two trees only.
- Network idle CPU dropped 99.3–99.9% across the four network fixtures.
  Median single cancellation and idle stop were 158.473 and 73.434 µs.
  A [separate trace](measurements/stabilization-idle.txt) recorded indefinite
  epoll waits through both one-second network idle windows with no periodic
  wakeups. Trace with `strace -ff -ttt -T -e trace=epoll_wait,epoll_pwait,epoll_pwait2,poll,ppoll,clock_nanosleep -o idle.trace`
  followed by the path to `IORuntimeBenchmarks`.
- At depths 1, 8 and 64, ordinary submissions stayed at zero, reservations
  at two and deliveries at three. The five ready cases and cannot-stop
  registration allocated zero bytes. The 4,096-frame fairness run respected
  budgets of 16, 64 and 256 while a timer and unrelated work progressed.
  Prior T10 registration instrumentation remains separate. These counts
  alone do not measure synchronization or compiler frame size.
- [Allocation runs](measurements/stabilization-allocations.txt) include an
  initial failure in the fallback overload fixture. External delivery could
  complete while the loop was parked. The fixture now holds the fallback
  worker until cancellation. Both backends ran 16 rounds with 64 admitted
  and 256 rejected requests per round. Each returned to zero retained bytes
  with no growth on first rejection. Peak tracked bytes were 591,864 native
  and 587,680 fallback.
- [Map timings](measurements/stabilization-map.csv) show lower median elapsed
  time in 11 of 12 cases. Four-thread hazard reclamation rose 1.8%, with
  overlapping ranges. Per-operation times include thread setup. In the
  separate allocator fixture all policies used 103,744 allocations and
  3,184,640 requested bytes on both revisions. Automatic policies peaked at
  58,880 bytes and manual quiescence at 1,795,160. All drained to zero.
  Keep monitoring the four-thread case.

## Native verification and release decision

Use the same source digest on both platforms. Record the eventual Base and
workspace commit IDs and the compiler, SDK, CPU, enabled providers and selected
backends. From Base, use an x64 MSVC developer shell or native AppleClang on
ARM64 with CMake and Ninja available. Run each command separately.

```sh
cmake --preset tests
cmake --build --preset tests-debug
ctest --test-dir build/tests -C Debug --output-on-failure --no-tests=error -LE Base.Package
ctest --test-dir build/tests -C Debug --output-on-failure --no-tests=error -L Base.Package
cmake --preset benchmarks
cmake --build build/benchmarks --config Release --target IORuntimeBenchmarks IORuntimeFileBenchmarks IORuntimeNetworkBenchmarks IORuntimeMixedBenchmarks AsyncRuntimeBenchmarks
cmake --build build/benchmarks --config Release --target AsyncRuntimeAllocationBenchmarks IORuntimeAllocationBenchmarks IORuntimeFileAllocationBenchmarks ConcurrentMapBench ConcurrentMapAllocationBench
```

Use the binaries in `build/benchmarks/benchmarks/Release` with the platform
extension. Run supported timing cases serially five times, allocations separately
and report unsupported backends explicitly. For shared-only packages configure
a fresh tree with `cmake --preset tests -B build/shared-check -DNGIN_BASE_BUILD_STATIC=OFF -DNGIN_BASE_BUILD_SHARED=ON`
and repeat the package command with that tree. Capture exports with
`dumpbin /exports` on each Windows DLL or `nm -gU` on macOS libraries.
Retain CMake caches, configure/build logs, CTest logs including skips, linkage
and provider output, raw benchmark output and the three workspace Hello.IO
runs. Check the [workflow](../.github/workflows/correctness.yml) for Linux
sanitizer, ISA, provider and replay commands.

T01–T22 have local evidence. T24 documentation and consumer updates are in
place pending T23. T25 requires the user's native Windows results and T26
requires native macOS results. Keep T27 open until the same revision passes
T23, the native and hosted checks, and the final [platform review](PlatformSupport.md).
No release or publication decision follows from a successful Linux suite alone.
