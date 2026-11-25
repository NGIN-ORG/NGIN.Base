# Caller affinity and file completion measurements

On November 25, 2026, three Linux Release runs per version compared the November 24
file follow-up binary with the caller-affinity and backend-commit implementation.
The file-transfer fixture used one external continuation worker and measured 2,000
cached 64 KiB transfers per case after warmup. The runtime fixture measured file
metadata with Auto and forced fallback. Runs alternated the order of the two
versions on the same shared host.

Times below are medians of three per-process statistics, in microseconds.

| Workload | Previous mean | New mean | Previous p99 | New p99 |
| --- | ---: | ---: | ---: | ---: |
| Native read | 63.69 | 63.00 | 138.77 | 137.60 |
| Native write | 75.90 | 76.99 | 168.36 | 175.32 |
| Fallback read | 82.46 | 63.02 | 158.94 | 131.99 |
| Fallback write | 82.32 | 64.69 | 162.68 | 153.77 |
| File stat, Auto | 94.84 | 73.37 | 189.41 | 155.52 |
| File stat, fallback | 100.00 | 82.86 | 198.23 | 177.01 |

Workers now publish directly to the application's reserved executor slot. The
runtime still tracks operation capacity and worker retirement through capture
destruction. The [file contract](../IORuntimeContracts.md#cancellation-and-lifetime)
specifies when cancellation can win. The previous five-process acceptance series
and its historical thresholds are recorded in [the file follow-up](Phase2Files.md).
This shorter comparison leaves the full performance gate open.

The async fixture reported a 360-byte value-task promise, up from 328 bytes on
this build. The additional storage holds the caller's return reservation across
executor switches. This measures the promise only. The compiler also stores
locals and suspension state in a coroutine frame. At sequential depths 1, 8,
and 64, both implementations recorded zero ordinary submissions, two completion
reservations and three deliveries. All three poll-budget fairness checks passed.

To repeat the comparison, build `IORuntimeFileBenchmarks`, `IORuntimeBenchmarks`,
and `AsyncRuntimeBenchmarks` in Release in each tree, using the
[file follow-up build settings](Phase2Files.md#reproduction). Run the same fixture
serially in both trees for each round and compare its reported mean and p99.
