# Platform support and known limitations

NGIN.Base targets Windows, Linux, and macOS with C++23 compilers. The supported
[workflow](../.github/workflows/correctness.yml) defines MSVC, GCC, Clang
and AppleClang jobs. Runtime scan kernels are compiled separately. Execution
coverage depends on the CPU and OS state of the runner. Check the dispatch
and native-kernel test output before claiming AVX-512 or NEON coverage.
Linux x64 and ARM64 default to the assembly fiber backend. Darwin uses
ucontext and Windows uses Windows fibers.

## Files and processes

- Race-free no-replace rename and durable replacement are capability-reported.
  A filesystem/backend that cannot provide a requested guarantee returns a
  typed error rather than silently weakening it.
- Windows symbolic-link creation may require developer mode or elevated
  privileges. Tests skip creation-dependent cases only when the operating
  system denies that privilege; reading existing links and junctions remains
  supported.
- Cross-mount VFS move is copy-then-delete. It is not globally atomic, but the
  source is deleted only after the complete copy succeeds.
- POSIX process isolation uses process groups; Windows uses job objects. Some
  inherited or externally reassigned descendants cannot be controlled by the
  original parent after operating-system ownership changes.
- Direct process execution never invokes a shell. Shell syntax requires an
  explicit shell executable and argument list.

## Network and resolution

- Synchronous `getaddrinfo` cannot be portably interrupted once entered.
  Timeout and cancellation with early return are provided by `ResolveAsync`
  through an explicitly owned `ResolverDriver`; the driver owns its worker
  until the native call exits.
- Resolver ordering is the platform's order. Equivalent duplicate records are
  removed without claiming a portable sort order.
- Numeric IPv6 scope identifiers are supported. Interface-name scopes require
  an OS lookup and are intentionally not accepted by pure endpoint parsing.
- Windows async sockets use IOCP. Linux uses epoll, macOS uses kqueue, and other
  POSIX targets use the poll fallback. Socket and native file completions share
  the runtime loop; current cross-platform verification is tracked in
  [IORuntimeImplementation.md](IORuntimeImplementation.md).
- TLS is not part of the default build. The provider-neutral API is available
  on every platform and returns `ProviderUnavailable` when no implementation
  was compiled. The OpenSSL 3 provider is enabled explicitly with
  `NGIN_BASE_TLS_WITH_OPENSSL`; requiring `openssl` makes absence a configure
  error. Provider-enabled loopback coverage currently runs on Linux, while the
  provider-disabled contract is also verified on Windows.

## Crypto providers

- Platform providers differ by OS and capability. Algorithms must be queried or
  required at configure/context creation time.
- OpenSSL, BoringSSL, and libsodium are optional package providers. Missing
  required providers or algorithms fail configuration; optional absence is
  reported by capability diagnostics.
- The OpenSSL-compatible crypto implementation shares an EC compatibility path
  with BoringSSL. OpenSSL 3 deprecation annotations for that path are suppressed
  until provider-specific implementations are separated; behavior is covered by
  provider conformance vectors.

## Linkage and packaging

- Foundation, Execution, IORuntime, IO, Serialization, Crypto, Net, and NetTLS are independently
  compiled in static and shared forms. Aggregate targets are interface-only and
  do not duplicate component objects.
- Build-tree and installed package exports provide canonical aggregate and
  per-component targets. External-consumer matrices link and run all eight
  preferred targets.
- Component-specific import/export macros define the Windows DLL ABI; automatic
  symbol export is not used.
- The install matrix requests static and shared linkage on Windows and Linux,
  plus combined linkage on Linux and shared linkage on macOS. [Release evidence](ReleaseReadiness.md)
  distinguishes verified runs from configured jobs. Linux shared components
  locate sibling libraries relative to `$ORIGIN`. Darwin uses `@loader_path`.
  Keep the component libraries together when relocating an installed package.
