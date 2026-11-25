# File I/O follow-up, 2026-11-24

This checkpoint considers the fallback transfer, file stat, and cold-open costs
left by the [wake and handoff checkpoint](OptimizationPlan.md#checkpoint-report--2026-10-04).
The original [latency and cold-setup limits](../IORuntimeMeasurements.md#baseline-and-thresholds-before-execution-changes)
still apply.

## Warm transfers and stat

Linux syscall tracing identifies the path for cached 64 KiB fallback transfers
and stat in both backend modes. The file worker performs `pread64`, `pwrite64`,
or `newfstatat` and publishes to the runtime through its eventfd. The runtime
observes the stop state and publishes the reserved completion to the selected
executor. Before the change, the runner made an empty nonblocking poll just
before and just after each typical completion batch. The dedicated driver now
uses the events from its blocking wait and polls for fresh readiness before the
next busy batch. `PollOnce()` still fetches readiness for the host when reporting
its backlog.

| Traced workload | Operations | Empty nonblocking polls before / after | Eventfd writes before / after |
| --- | ---: | ---: | ---: |
| Fallback read | 1,900 | 3,798 / 0 | 1,899 / 1,899 |
| Fallback write | 1,900 | 3,798 / 0 | 1,899 / 1,899 |
| Stat, Auto | 1,901 | 3,798 / 0 | 1,902 / 1,901 |
| Stat, Fallback | 1,901 | 3,800 / 0 | 1,900 / 1,900 |

Trace windows exclude the first and last 100 calls and start and end at the
recorded worker syscalls. Wake counts at the boundaries can differ from operation
counts. The traced processes contribute only event counts. Release timings come
from separate processes.

## Cold startup

`IORuntimeFileBenchmarks --cold-breakdown` times runtime construction, runner
startup, and the first asynchronous open separately. The first open includes
file service initialization, worker startup, task dispatch, and the OS open.
Native selection includes io_uring setup and eventfd registration. Both native
and fallback opens create the lazy file-worker pool. Previously it started the
general pool's timer thread alongside the configured worker. The dedicated file
pool reuses the same bounded completion queue and joins its workers at retirement.
Cold traces show two user-space threads instead of three after runtime construction
starts, comprising the runner and one file worker. Both variants create one
io_uring instance for the native case.

With the nine-process diagnostic, the native first open decreased from
301.236 to 266.054 µs and fallback from 137.847 to 114.991 µs. The corresponding
runtime construction medians were 7.363 → 7.246 µs and 3.275 → 2.854 µs.
Runner startup was 58.321 → 48.937 µs and 49.610 → 47.670 µs. The runner
implementation is identical across these builds. The diagnostic closes each
handle after opening, so its fallback cold measurement starts without the
preceding native transfer series used by the default workload.

## Matched Release results

Medians of five processes in microseconds. Sequential workloads report mean
latency. Cold-open rows report elapsed time for setup and first open.

| Workload | Original | Pre-redesign | Immediate baseline | Candidate | Change vs. immediate baseline |
| --- | ---: | ---: | ---: | ---: | ---: |
| Native read | 56.491 | 75.234 | 65.097 | 59.575 | −8.5% |
| Native write | 82.887 | 72.175 | 76.212 | 71.780 | −5.8% |
| Fallback read | 56.898 | 80.634 | 81.063 | 79.003 | −2.5% |
| Fallback write | 55.900 | 80.882 | 81.705 | 79.272 | −3.0% |
| Stat, Auto | 55.403 | 74.612 | 80.077 | 76.498 | −4.5% |
| Stat, Fallback | 54.121 | 73.522 | 75.992 | 76.354 | +0.5% |
| Native cold-open | 281.577 | 485.502 | 432.754 | 383.051 | −11.5% |
| Fallback cold-open | 171.090 | 231.990 | 242.074 | 226.888 | −6.3% |

Native read and write pass all four latency gates on both references. Native
cold-open passes both the matched and historical +50% limits. Fallback
cold-open passes the matched 256.635 µs limit and exceeds the historical
211.043 µs limit by 15.845 µs. Fallback read and write fail all latency gates.
Both stat means and p50s fail on both references. Against the matched control,
both stat p95s and Auto stat p99 also fail. The matched mean shortfall is
10.0–12.2 µs across the four remaining steady-state workloads.

The general I/O fixture also measures a first stat after the runner is
initialized. Its Auto and fallback elapsed medians increased from 852.704 and
214.740 µs to 1,029.040 and 279.061 µs respectively. Both pass the matched
limits. Auto exceeds the historical cold stat limit. The three-process
diagnostic repeat reversed both changes, from 815.092 to 628.529 µs for
Auto and from 221.520 to 159.217 µs for fallback. The primary five-process
results are the gate evidence.

The two suspended-receive populations and ready UDP pass their matched
latency gates. The eight-socket cold setup and yield/join p99 miss the matched
limits, with overlapping immediate-baseline and candidate ranges. Initialized
network CPU remains at least 98.8% below original and the two one-second idle
scenarios record exactly one and three voluntary context switches per run.
Median single-receive cancellation and idle shutdown are 303.013 and 100.313 µs,
both below 1 ms. The primary cancellation and yield/join p99 increases also
reversed in the diagnostic repeat. Their immediate-baseline to candidate
medians were 200.685 → 153.221 µs and 70.495 → 62.524 µs, respectively.

Across four loaded mixed configurations, median UDP and file throughput move
by at most 2.3% in either direction and all timer, I/O progress, and join
checks pass. File overload tests retain zero bytes at rejection and return
tracked memory to the initial floor at teardown on both backends. Peak live
bytes decrease from 588,328 to 587,928 for native and from 583,728 to 583,216
for fallback. Raw output includes all 80 timing, 18 cold diagnostic and six
allocation processes, plus source and binary hashes. [Linux measurement record](../measurements/async-runtime-file-followup-linux.txt)

## Remaining delivery cost

The original worker published its result directly to the application
executor. The current runtime delivers a completed worker result only after
checking stop state at its own delivery boundary. Tests hold that boundary
open, request cancellation, and require a stopped result and cleanup of an
unclaimed descriptor. The remaining wake is the handoff to that boundary.

The worker separately reserves a retirement ticket while its callable captures
are alive. The primary trace shows about one eventfd write per operation.
A separate three-process comparison released that ticket with
`terminal.Reset()` after clearing the callable, replacing
`terminal.Dispatch()` in a scratch build. It produced these mean latencies
in microseconds, with both variants using the same Release objects apart
from `FileSystemDriver.cpp.o`.

| Workload | Candidate | Release retirement ticket |
| --- | ---: | ---: |
| Fallback read | 81.782 | 82.858 |
| Fallback write | 82.586 | 81.845 |
| Stat, Auto | 78.354 | 78.256 |
| Stat, Fallback | 78.854 | 79.259 |

The changes were small and mixed, with all sampled ranges overlapping.
The runtime retains its existing retirement dispatch. The raw measurement
record includes the scratch compiler/linker commands and all 15 diagnostic
processes. [Retirement timing and raw output](../measurements/async-runtime-file-followup-linux.txt)

Native `statx` is a separate possibility for Auto on Linux. Linux 6.18 forces
`IORING_OP_STATX` through io-wq, so it would replace the user worker with a
kernel worker. Adoption needs matching metadata masks, dangling-link and
symlink-target behavior, unsupported-opcode fallback, and cancellation and
saturation validation. It would leave forced fallback in place. [WSL2 Linux 6.18 statx implementation](https://raw.githubusercontent.com/microsoft/WSL2-Linux-Kernel/linux-msft-wsl-6.18.y/io_uring/statx.c)

## Verification

Debug and ASan/UBSan cover the selected Async, Execution, IO, Net, and Sync
labels, including the portable runtime loop. Both configurations finished
with 505 passes and six platform/provider skips. The full sanitizer rerun
passed after building the initially omitted `NGINBaseScopeLifetimeFixture`.
Hello.IO validated, built, ran, and passed its smoke test with all three
execution modes on Linux io_uring. Windows and macOS native verification
remains open.

## Reproduction

Run from the Base directory. Measurements use GCC 15.2.0, static Release
(`-O3 -DNDEBUG`), x86-64 WSL2 Linux 6.18.58.1 on an i7-13700KF, default
allocation, and no CPU pinning. The controls are `203f704e97a704259ef2db1ee8c93bf92763a7e1`
and `77928461d91a72b8a8c893f3c0ab27b6b6af3364`, with the preserved
[original](../measurements/async-runtime-t23-original-harness.patch) and
[checkpoint](../measurements/async-runtime-t23-checkpoint-harness.patch)
benchmark changes. The immediate comparison starts from Base
`276f2548402d7eba445cfb686cc40798eb9440e9` with the same file benchmark
diagnostic mode applied. The default workload retains 100 warmups, 2,000
measured operations, 64 KiB transfers, and one external continuation worker.

Extract the three committed baselines into separate directories with
`git archive REVISION | tar -x -C BASELINE_DIRECTORY`. In the original and
checkpoint trees, apply their respective benchmark changes with
`patch -p1 -d BASELINE_DIRECTORY < HARNESS_PATCH`. Copy
`benchmarks/IORuntimeFileBenchmarks.cpp` into the immediate baseline tree.

Configure each tree with the benchmark preset and build the three I/O targets
for each control. Build the additional phase targets in both current source trees.

```sh
cmake --preset benchmarks -DCMAKE_CXX_COMPILER=/opt/gcc-15.2/bin/c++ \
  -DNGIN_BENCH_USE_SIMDJSON=OFF -DNGIN_BENCH_USE_RAPIDJSON=OFF \
  -DNGIN_BENCH_USE_PUGIXML=OFF -DNGIN_BENCH_USE_TINYXML2=OFF -DNGIN_BENCH_USE_GLM=OFF
cmake --build build/benchmarks --config Release --target \
  IORuntimeBenchmarks IORuntimeFileBenchmarks IORuntimeNetworkBenchmarks
cmake --build build/benchmarks --config Release --target \
  AsyncRuntimeBenchmarks IORuntimeMixedBenchmarks AsyncRuntimeAllocationBenchmarks \
  IORuntimeAllocationBenchmarks IORuntimeFileAllocationBenchmarks
```

Run the executables from the common Base directory. Point `original_bins`,
`checkpoint_bins`, `before_bins`, and `after_bins` at each tree's
`build/benchmarks/benchmarks/Release` directory, then run five serial rounds.

```bash
bins=("$original_bins" "$checkpoint_bins" "$before_bins" "$after_bins")
for round in {0..4}; do
  for target in IORuntimeBenchmarks IORuntimeFileBenchmarks IORuntimeNetworkBenchmarks \
      AsyncRuntimeBenchmarks IORuntimeMixedBenchmarks; do
    for offset in {0..3}; do
      index=$(((round + offset) % 4))
      if [[ $target != IORuntime* || $target == IORuntimeMixedBenchmarks ]]; then
        (( index >= 2 )) || continue
      fi
      "${bins[index]}/$target"
    done
  done
done
```

Run `IORuntimeFileBenchmarks --cold-breakdown` nine times per current tree,
alternating which version goes first. Run each allocation executable once
per current tree in a separate series. Leave other benchmarks, builds, and
tests idle throughout these runs.

To reproduce the retirement diagnostic, rebuild the two affected benchmarks
with the one-line `terminal.Reset()` substitution in a separate candidate
tree. Run three rotated serial processes per version for
`IORuntimeFileBenchmarks` and `IORuntimeBenchmarks`. Include the immediate
baseline in the latter rotation for the first-stat, cancellation, and
yield/join repeat.

For syscall inspection, use these commands with each current binary directory
as `bench_bins`. The measured processes run without `strace`.

```sh
strace -f -ttt -T \
  -e trace=epoll_create1,epoll_ctl,eventfd2,io_uring_setup,io_uring_register,io_uring_enter,clone,clone3,openat,pread64,pwrite64,futex,epoll_wait,read,write,newfstatat,statx \
  -o file.strace "$bench_bins/IORuntimeFileBenchmarks"
strace -f -ttt -T \
  -e trace=clone,clone3,newfstatat,statx,futex,epoll_wait,read,write \
  -o stat.strace "$bench_bins/IORuntimeBenchmarks"
# Repeat the file trace with --cold-breakdown to isolate startup.
```
