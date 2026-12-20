# Historical release evidence from 2026-08-05

This seven-component snapshot predates the current split. For current results,
see the [release audit](../ReleaseReadiness.md).

## Verification evidence

- Configure-time ownership and dependency-direction validation: 282 installed
  headers, 280 standalone public contracts, zero forbidden public-header edges.
- Windows independent public-header matrix and seven focused umbrella tests pass.
- Windows incremental JSON/XML suite: 1,872 assertions in five test cases.
- Windows allocator suite: 56 assertions in eight test cases.
- Linux incremental and allocator suites pass with the same assertion counts.
- Filesystem behavior suites pass on Windows (local: 183 assertions/11 cases;
  VFS: 105/6) and Linux (local: 282/14; VFS: 105/6).
- Windows static-only and shared-only builds produce all seven component
  libraries. Build-tree and installed external-consumer matrices link and run
  the aggregate plus all seven preferred component targets for both linkage
  forms.
- Linux combined static/shared builds produce all fourteen component libraries;
  the installed eight-consumer matrix configures, links, and runs against an
  empty-prefix installation.
- OpenSSL 3 crypto configuration satisfies all required provider capabilities;
  62 focused provider/include tests pass.
- The OpenSSL 3 TLS provider passes 190 assertions across trusted fragmented
  transport, SNI, hostname verification, ALPN, mutual authentication,
  cancellation, timeout, clean shutdown, and truncated-EOF scenarios. The
  provider-disabled Windows contract passes independently.
- The Windows CLI target rebuilds after migration to the shared Process API;
  the direct, shell-free process facade test passes with two assertions.
- The Windows Release components and all 261 standalone public-header contract
  translation units rebuild after the final warning cleanup.
- GitHub workflow files pass YAML lint and define Windows/MSVC, Linux/GCC,
  Linux/Clang, macOS/AppleClang, ASan/UBSan, TSAN, SSE2, AVX2, native ARM64,
  provider, fuzz, shared-install, and external-consumer jobs.
- Allocator and concurrent-reclamation Release baselines are recorded in
  [Baseline](../Baseline.md).
