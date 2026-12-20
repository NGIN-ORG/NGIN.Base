# Release-readiness audit

**Ready for the native Linux, Windows and macOS matrix as of 2026-12-20.**
All six regressions passed, as did the full CI matrix and both native Linux
performance series. [WSL2 file latency](#wsl2-limitation) remains outside
some limits. The [August record](measurements/release-readiness-2026-08-05.md)
describes the previous seven-component package.

## Native acceptance on 2026-12-20

The tested candidate is Base `6f9be8bc564cb2591365bee97a04159e554219db`
with workspace `31e27ef0609d48a5c44f5621cf3e5c90061ce822`. The
[Base workflow](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486)
passed all 20 correctness, package, parser, provider and sanitizer jobs.
[ASan/UBSan](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486/job/156427666821)
passed 1,071 cases with six skips and executed AVX-512. [TSan](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486/job/156427666875)
passed 1,070 cases with seven skips.
[Workspace integration](https://github.com/NGIN-ORG/NGIN/actions/runs/50694445680)
passed all three Hello.IO jobs and both measurement jobs. The
[workspace plan](https://github.com/NGIN-ORG/NGIN/blob/main/docs/plans/ngin-base-stabilization.md)
links each requirement to implementation and tests. The evidence below
supersedes the previous checkpoints. Publication and versioning are separate.

| Native host | Result | Platform evidence |
| --- | --- | --- |
| [Windows x64, MSVC 19.52](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486/job/156427667050) | 1,029 passed, five disabled TLS cases skipped | IOCP, AVX-512, file retirement and shared DLL consumers passed. [Five rounds](https://github.com/NGIN-ORG/NGIN/actions/runs/50694445680/artifacts/17393678068) gave median cancellation and shutdown of 22.2 and 105.8 µs. |
| [macOS ARM64, AppleClang 21](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486/job/156427666990) | 1,026 passed, eight skips for IOCP, native files, AVX-512 and disabled TLS | kqueue, fibers, NEON, fallback files and UDP recovery passed. [Five rounds](https://github.com/NGIN-ORG/NGIN/actions/runs/50694445680/artifacts/17393971652) gave 31.333 and 54.209 µs respectively. Fallback cold-open time varied from 150 to 18,277.6 µs. |
| [Linux x64, GCC 15.2](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50694058486/job/156427666831) | 1,073 passed, seven skips for IOCP, AVX-512 and disabled TLS | Both file backends passed. Separate provider jobs covered OpenSSL TLS, BoringSSL and libsodium. Clang and ARM64 GCC also passed. |

### R21 on native Linux

The [reproduction workflow](https://github.com/NGIN-ORG/NGIN/blob/31e27ef0609d48a5c44f5621cf3e5c90061ce822/.github/workflows/base-performance.yml)
rebuilt `203f704e`, `b44612e`, `0b00203` and the candidate on the same
host per run. It used the existing harness patches and Release GCC 15.2.
Each series rotated the controls across five rounds, 85 timing processes
and three independent allocation processes. The [calculation](https://github.com/NGIN-ORG/NGIN/blob/31e27ef0609d48a5c44f5621cf3e5c90061ce822/Tools/scripts/measure_base_runtime.py)
keeps the original 20% mean, 25% percentile and 50% cold limits.

| Independent four-vCPU run | Matched | Historical | Idle CPU reduction | Median cancellation / shutdown |
| --- | ---: | ---: | ---: | ---: |
| [EPYC 9V74, 85a11d0](https://github.com/NGIN-ORG/NGIN/actions/runs/50693269250/artifacts/17394130757) · [comparison](measurements/native-handoff.csv) | 47/47 | 37/37 | 98.17–99.73% | 178.243 / 48.011 µs |
| [EPYC 7763, 6f9be8b](https://github.com/NGIN-ORG/NGIN/actions/runs/50694445236/artifacts/17394246270) · [comparison](measurements/native-acceptance.csv) · [raw samples](measurements/native-acceptance-samples.txt) | 47/47 | 37/37 | 98.44–99.79% | 197.448 / 64.450 µs |

Only a UDP test and documentation changed between these two revisions.
Both runs passed every applicable limit independently. The final candidate
measured 9.049 µs for mean spawn/yield/join versus 16.868 original, 19.994
versus 27.701 for ready UDP and 40.570 versus 38.030 for suspended receive
at 1,024 sockets. Native cold open was 367.355 versus 307.904 µs and
fallback was 112.740 versus 118.391. Cancellation ranged from 156.141 to
223.537 µs and shutdown from 59.471 to 69.419 µs. Each idle interval had
one voluntary switch, or three with a pending receive. The generation wait
has no recurring network timer.

Ready results and cannot-stop registrations allocated zero bytes. At
depths 1/8/64 the counts were zero submissions, two reservations and three
deliveries. Fairness probes made progress within budgets 16, 64 and 256.
All overload cases returned to baseline, including both 5,120-operation
file fixtures. Median mixed-load timer p99 overshoot over 1,000 timers per
process, in µs, is below with the five-process range.

| File path | Runtime executor | Single external worker |
| --- | ---: | ---: |
| Native | 24.652 (22.237–25.164) | 61.491 (57.814–63.094) |
| Fallback | 27.246 (20.173–36.504) | 970.375 (837.008–1,012.170) |

### WSL2 limitation

The release verdict uses complete native Linux comparisons. It does not
establish the same latency on WSL2. The [initial local run](measurements/single-worker-runtime.csv)
passed 46/47 matched and 32/37 historical limits. A single bounded
[repeat](measurements/wsl-repeat.csv) with the same binaries and
[raw output](measurements/wsl-repeat-samples.txt) passed 45/47 and 33/37.
Native and fallback cold opens exceeded matched limits at 513.468 and
239.014 µs. Both also missed historical limits, as did Auto startup
and fallback write p95. The rebuilt original missed 18 historical limits
in the first series and nine in the repeat. Native cold open missed its
matched limit in both WSL2 series. Treat this as a reproducible local
limitation. The single-worker change also trades more CPU for latency
in the network-only diagnostic below.

## Single-worker acceptance and UDP test correction

Base `85a11d00ad2fbc6f6419e7bb9db4eb94b845ce72`, workspace
`b9ca52a7e40aab819ac3c2dae9d0a3714a3f26c7`, ran the same comparison
with `0b00203` as the previous control. On WSL2, 85 timing and three
allocation processes completed. The [comparison](measurements/single-worker-runtime.csv)
and [raw samples](measurements/single-worker-samples.txt) record 46/47
matched and 32/37 historical passes. The rebuilt original missed 18 of
the historical limits, including four of the candidate's five misses.

| Remaining WSL2 miss, µs | Rebuilt original | Candidate | Historical limit |
| --- | ---: | ---: | ---: |
| Auto file startup | 719.610 | 763.615 | 560.546 |
| Native cold open | 319.081 | 575.756 | 469.325 |
| Fallback read p95 | 115.078 | 95.853 | 87.840 |
| Fallback read p99 | 144.395 | 133.856 | 130.100 |
| Fallback write p95 | 123.241 | 95.647 | 91.171 |

The only matched miss was native cold open, with a 478.622 µs limit.
The [15 diagnostic runs](measurements/single-worker-cold.txt) of
`IORuntimeFileBenchmarks --cold-breakdown` ranged from 238.509 to
1,306.180 µs, median 334.678 µs. The first open accounts for most
of the range. Neither these diagnostics nor separately traced processes
replace the five acceptance runs.

Idle CPU fell 98.66–99.85%. Median cancellation took 241.480 µs and
shutdown 90.706 µs. Ready cases allocated zero bytes. Depths 1/8/64
retained zero submissions, two reservations and three deliveries.
Both backend allocation fixtures drained to zero after 5,120 operations.

[AppleClang job 156425071439](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50693237235/job/156425071439)
failed the UDP saturation test at the single nonblocking receive after a
successful send. The follow-up gives only that receive up to three seconds
to become readable, retrying WouldBlock alone. Different payloads ensure
a delayed rejected packet cannot satisfy the recovery assertion. The
immediate check for rejected traffic remains. Local GCC Debug passed
1,065 cases with seven platform/provider skips. This test and the
single-worker wake test each passed 100 consecutive runs. All 21 native
file and socket operation tests passed under ASan/UBSan and TSan separately.
The [workspace acceptance record](https://github.com/NGIN-ORG/NGIN/blob/main/docs/plans/ngin-base-stabilization.md)
tracks the final gitlink, native reruns and decision for the pinned revision.

## Single-worker handoff

The [execution policy](Execution.md) lets a sole worker watch the wake
generation for 16 µs after a burst. It never sets an idle timer. An
isolated task can cost up to one additional wait window of CPU. The
new regression alternates ordinary jobs and reserved completions, with
eight longer idle intervals. All 180 focused Debug, ASan/UBSan and TSan
cases passed in each configuration.

In a WSL2 diagnostic, run each Release binary five times, alternating order
against `0b00203`. Subtract process user plus system CPU before each run
from the value after it using Python `resource.getrusage(RUSAGE_CHILDREN)`.
The [samples](measurements/single-worker-cost.txt) give revision (`Release`
is the new code), fixture, round, CPU ms, then the fixture's mean latencies
in µs in output order. These figures are medians, separate from acceptance.

| Measure | Previous | Single-worker wait |
| --- | ---: | ---: |
| IORuntime process CPU, ms | 396.449 | 319.916 |
| Spawn/yield/join, µs | 32.830 | 18.484 |
| Ready UDP, µs | 41.421 | 27.687 |
| Native stat, µs | 69.275 | 38.828 |
| Fallback stat, µs | 67.894 | 40.889 |
| Network process CPU, ms | 502.719 | 537.297 |
| Suspended receive, 8 sockets, µs | 54.643 | 48.934 |
| Suspended receive, 1,024 sockets, µs | 52.766 | 52.251 |

The sequential fixture used 19.3% less process CPU. The network fixture
used 6.9% more CPU with little gain at 1,024 sockets. Multi-worker pools
retain blocking waits. The four-tree comparison remains the release gate.

## Native verification after the MSVC and supervisor fixes

Base `0b00203b41420d47f38a987a8bd229d5ca529322` and workspace
`a8a4d468e3110857517d691da1fd6dc8487b53cb` passed the
[three Hello.IO and two measurement jobs](https://github.com/NGIN-ORG/NGIN/actions/runs/50691242254).
The [correctness workflow](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50691201347)
ran the native tests, shared consumers and export checks. The x64 MSVC
run passed 1,027 cases including IOCP and all 13 previous failures.
AppleClang on ARM64 passed 1,021 including kqueue, fibers and NEON.
Both skipped five disabled TLS cases and AVX-512. macOS additionally
skipped IOCP and five tests requesting native files. The follow-up runs
the fallback sections independently of native file availability.

| Native host and five-round artifact | Median cancellation | Median shutdown | Retained file bytes after teardown |
| --- | ---: | ---: | --- |
| [Windows](https://github.com/NGIN-ORG/NGIN/actions/runs/50691242254/artifacts/17392224127) | 37.6 µs | 135.1 µs | 0 in native and fallback |
| [macOS](https://github.com/NGIN-ORG/NGIN/actions/runs/50691242254/artifacts/17393155888) | 25.875 µs | 87.75 µs | 0 in fallback, native unsupported |

The [hosted Linux comparison](measurements/retirement-hosted.csv) and
[raw artifact](https://github.com/NGIN-ORG/NGIN/actions/runs/50691242255/artifacts/17392163466)
show 41/47 matched and 37/37 historical passes. Spawn/yield/join mean and
p95, ready UDP mean, p95 and p99 and the 1,024-socket suspended receive
p50 missed. Idle CPU fell 98.64–99.73%. Median cancellation took 166.842 µs
and shutdown 55.644 µs. The [WSL2 comparison](measurements/retirement-runtime.csv)
and [raw samples](measurements/retirement-samples.txt) record 46/47 matched
and 19/37 historical passes. Mean spawn/yield/join took 33.8279 µs against
a 33.8036 µs matched limit. The rebuilt original missed 16 historical limits.
The local Debug run passed 1,064 cases with seven skips. All 162 focused
checks passed separately under ASan/UBSan and TSan.

## Committed comparison and native verification

Base `d7b590a69f35ecdb6dd6e2f190b223c25b632771` and workspace
`8ae3372c8138dc5bd72ebbb94e953f3db2ff47fa` passed [all three Hello.IO jobs](https://github.com/NGIN-ORG/NGIN/actions/runs/50688293402).
[Base run 50687904837](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50687904837)
passed all six installed configurations and Linux ARM64. AppleClang built
the headers and components. Its native run passed the endpoint and NEON
checks and failed four cases. The fix resolves the temporary root before
checking symlink destinations, obtains the actual template name on Clang
when an alias hides it, and retries TCP accept and receive only on WouldBlock
with a three-second deadline. Clang 20 with libc++ reproduced the original
string_view spelling and verified the corrected name. All 32 affected cases
passed on both GCC and Clang with libstdc++. Both TCP tests passed 100 times
each on GCC. The local Debug suite passed 1,062 cases with seven skips.
The filesystem case also passed with a symlink as the temporary root.
All five Reflection cases and the Hello.Reflection smoke test passed.

The [Windows measurements](https://github.com/NGIN-ORG/NGIN/actions/runs/50688293402/artifacts/17390564538)
record median cancellation and shutdown of 18.6 and 114.9 µs.
Both file modes returned to the starting allocation levels after 5,120
operations each. Linking the benchmark executable with the static MSVC
runtime restored standard PMR coverage without changing the coverage check.
The [macOS measurements](https://github.com/NGIN-ORG/NGIN/actions/runs/50688293402/artifacts/17391003097)
record 27.041 and 60.125 µs and zero retained bytes in the file fallback.
Each host completed five timing rounds and three separate allocation runs.

The [new comparison](measurements/committed-runtime.csv) and [raw results](measurements/committed-samples.txt)
use the same four controls and rotation as the runner follow-up below.
All 85 serial timing and three separate allocation processes succeeded.
The runner binaries required no rebuild for the Apple and exception changes.
Fallback cold open was 162.721 µs (157.459–209.909), versus 163.787 µs
original. The earlier series exceeded the limit. In five diagnostic processes
neither worker parked on a futex between setting its thread name and opening
the first file. These traces provide no evidence for adding a startup spin.
They ran separately from the acceptance timings.

Median cancellation and shutdown were 215.097 and 90.192 µs. Network idle
CPU dropped 99.08–99.88%. Ready and cannot-stop registration samples
allocated zero bytes. The three depths still used zero ordinary submissions,
two reservations and three deliveries. Fairness stayed within each budget.
Both file backends returned to the starting allocation count and bytes.
Of 37 historical limits, 21 passed. The original rebuilt on this host missed
17 of those limits, including 14 of the same 16. The two candidate-only
misses were ready UDP mean and fallback stat p95. This makes host effects
important to separate from implementation changes. Keep all failures.
The [Linux comparison workflow](https://github.com/NGIN-ORG/NGIN/actions/workflows/base-performance.yml)
reconstructs the four source trees from Git and preserves process logs and
hashes alongside the gate calculations.

### Native Linux control

[Run 50688619928](https://github.com/NGIN-ORG/NGIN/actions/runs/50688619928)
tested the same Base revision with the four-tree workflow in workspace
`46100cf` on a four-CPU AMD EPYC 7763 runner with Ubuntu GCC 15.2.
The [comparison](measurements/hosted-runtime.csv) and [raw artifact](https://github.com/NGIN-ORG/NGIN/actions/runs/50688619928/artifacts/17391553307)
record 88 successful processes. The acceptance job failed. All 37 historical
limits passed but five matched limits failed. These results must be evaluated
together on each host. Combining the best figures across hosts would hide
regressions.

| Workload and metric (µs) | Original | Candidate | Limit |
| --- | ---: | ---: | ---: |
| Spawn/yield/join p95 | 17.312 | 24.716 | 21.640 |
| Spawn/yield/join p99 | 27.672 | 35.035 | 34.590 |
| Ready UDP mean | 26.769 | 32.435 | 32.122 |
| Suspended receive, 1,024 sockets, mean | 37.757 | 46.719 | 45.309 |
| Suspended receive, 1,024 sockets, p50 | 35.797 | 46.267 | 44.746 |

Idle CPU dropped 98.56–99.74%. Median cancellation took 166.982 µs and
shutdown took 55.051 µs. The eight-socket suspended receive case passed.

### Root allocation and supervisor follow-up

The [root-only experiment](measurements/root-runtime.csv) used `d7b590a`
as the preceding control. The [88 process logs](measurements/root-samples.txt)
record the same WSL2 configuration. SyncWait and RunTask still use TaskScope
ownership, cancellation, completion reservations and final frame retirement.
Only their private single-operation root skips the separate diagnostics report.
Its consumer takes the operation result directly. External scopes and the
RunTask user scope retain their reports.

The one-worker depth-one child used 11 allocations and 2,928 bytes, down
from 13 and 3,048. All 84 focused cases passed in Debug, ASan/UBSan and
TSan, including resource failure at each allocation before admission. The
matched gates passed 47/47 and historical gates passed 21/37. Mean ready
UDP rose from 38.989 to 40.604 µs and mean suspended receive at 1,024
sockets fell from 55.907 to 53.115 µs. Keep the allocation saving without
claiming a general latency improvement.

The subsequent supervisor change targets the 1,024-socket mean and p50
misses. In the eight-active-socket fixture, rearmed children accumulate at
the back of the owner list behind 1,016 idle siblings. Check the first
slot for FIFO retirement, then search from the back. This preserves report
order and limits the normal rearm search to the recent active slots. The
root-only numbers above precede this change.

### MSVC Debug findings

[Job 156408119256](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50687904837/job/156408119256)
ran the native IOCP, local endpoint and file cancellation tests successfully.
The timeout made eight failed allocation-injection cases visible. Three XML
builder tests crashed and two async checks failed. MSVC checked vectors and
strings can request an iterator proxy in a non-throwing constructor.
Their metadata now uses standard allocation independently of the fallible
payload allocator. Iterator checks remain enabled. Application elements and
parser buffers still use the caller's resource and limits. XML Finish releases
the whole scratch container before transferring the document budget. WhenAll
sequences admissions explicitly so a later rejection preserves input order.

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

This table preserves the first stabilization run. The [committed comparison](#committed-comparison-and-native-verification)
and [runner follow-up](#runner-and-platform-follow-up) record subsequent
native, sanitizer, package and performance results.

| Phase | Local result | Scope and remaining evidence |
| --- | --- | --- |
| 0–2 | GCC Debug passed 1,061 of 1,068 non-package cases with seven skips. The last case added mount failure and recovery coverage. | Windows IOCP, AVX-512 and five provider-dependent TLS cases skipped. The enabled TLS run covered those five. All 357 installed headers have owners and 345 public headers compiled independently. |
| 3 | Clang passed 124 of 125 focused cases. ASan/UBSan and TSan each passed 121 of 122 focused cases plus 101 async/runtime cases. | AVX-512 skipped on each host configuration. All nine interner cases and the new mount test passed separately on all four builds. Process limits and link-time fault injection run only in unsanitized Linux static tests. Full Clang and sanitizer suites remain for CI. |
| 3 | Scalar, SSE2 and AVX2 dispatch configurations passed. | Hosted AVX-512 and native NEON execution passed in the follow-up runs. |
| 4 | All eight component consumers and the complete consumer ran in Linux static, shared and combined configurations. | Static Net initially lacked sandbox socket access and passed with loopback enabled. Serialization also ran in an isolated shared prefix. The follow-up passed Windows DLL consumer and symbol checks. |
| 5 | T22 Linux functionality refreshed. T23 was open at this checkpoint. | See [measurements](#performance-decision) and the [R01–R23 trace](AsyncRuntime/Tasks.md#requirement-coverage). |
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
  translation unit and bounds the tail. [ASan/UBSan job 156402344443](https://github.com/NGIN-ORG/NGIN.Base/actions/runs/50686069852/job/156402344443)
  executed the compiled AVX-512 kernel and both runtime scan cases. All three passed.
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

R21 and T23 were open at the first checkpoint. The [comparison table](measurements/stabilization-runtime.csv)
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
# Choose one configure command. Use the static CRT for MSVC allocation counters.
cmake --preset benchmarks -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded  # Windows
cmake --preset benchmarks  # macOS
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

The [native acceptance record](#native-acceptance-on-2026-12-20) closes T22–T27
for the tested implementation. R22 uses native CI for Windows and macOS.
The [platform review](PlatformSupport.md) and [WSL2 limitation](#wsl2-limitation)
qualify the result. No package was published.
