# NGIN.Base

`NGIN.Base` is the foundational C++23 library used across NGIN. It provides
low-level building blocks that can also be adopted independently.

> [!WARNING]
> NGIN.Base is experimental. Prefer the documented central APIs and avoid
> depending on headers under implementation-detail namespaces.

## Main areas

| Area | Start here |
| --- | --- |
| Foundation and utilities | [Foundation](docs/Foundation.md) |
| Async tasks and cancellation | [Async](docs/Async.md) |
| Threads, fibers, and schedulers | [Execution](docs/Execution.md) |
| Synchronization | [Sync](docs/Sync.md) |
| SIMD | [SIMD](docs/SIMD.md) |
| Paths and files | [I/O](docs/IO.md) |
| Sockets and async networking | [Network](docs/Network.md) |
| TLS streams | [Network TLS](docs/Network.md#tls-streams) |
| Allocators | [Memory](docs/Memory.md) |
| Containers | [Containers](docs/Containers.md) |
| JSON and XML | [Serialization](include/NGIN/Serialization/README.md) |
| Cryptography and secure tokens | [Crypto](docs/Crypto.md) |
| Text | [Text](docs/Text.md) |
| Math and units | [Math and units](docs/MathAndUnits.md) |

The design favors explicit runtimes, typed results, deterministic ownership,
and allocator control. There is no hidden global scheduler or required
application framework.

## Small async example

[This example](examples/AsyncOwnership/main.cpp) runs the blocking bridge on
the caller while worker threads drive the executor. Await a child to consume
its result and join its scope to retire it. Transfer background work to a
supervisor and check its join report before destroying the owner.

```cpp
#include <NGIN/Async/TaskSupervisor.hpp>
#include <NGIN/Execution/ThreadPoolScheduler.hpp>

using namespace NGIN::Async;

Task<int> Compute(TaskContext& context)
{
    TaskScope<> scope(context.GetEnvironment(), 1);
    auto child = scope.Spawn([](TaskContext& ctx) -> Task<int> {
        co_await ctx.YieldNow();
        co_return 7;
    });
    if (!child)
    {
        (void) co_await scope.Join();
        co_return -1;
    }
    auto result = co_await child.value();
    (void) co_await scope.Join();
    co_return result;
}

Task<bool> Finish(TaskSupervisor<>& supervisor)
{
    auto report = co_await supervisor.Join();
    co_return report.Succeeded();
}

int main()
{
    NGIN::Execution::ThreadPoolScheduler workers {2};
    TaskContext context(workers);
    auto value = SyncWait(context, Compute(context));
    if (!value || *value != 7)
        return 1;

    TaskSupervisor<> supervisor(context.GetEnvironment(), 1);
    auto admitted = supervisor.Transfer([](TaskContext&) -> Task<void> { co_return; });
    auto joined = SyncWait(context, Finish(supervisor));
    return admitted && joined && *joined ? 0 : 1;
}
```

See the [async guide](docs/Async.md) for admission, cancellation and faults.

## CMake targets

- `NGIN::Base::<Component>::Static`
- `NGIN::Base::<Component>::Shared`
- `NGIN::Base::<Component>`, which selects the available preferred form
- `NGIN::Base::Static`
- `NGIN::Base::Shared`
- `NGIN::Base`, the aggregate convenience target

`<Component>` is one of `Foundation`, `Execution`, `IORuntime`, `IO`, `Serialization`,
`Crypto`, `Net`, or `NetTLS`. Prefer the narrowest component that owns the APIs a target
uses; the aggregate remains available for applications that need several areas.

Source builds may select a component and its transitive dependencies with, for
example, `-DNGIN_BASE_BUILD_COMPONENTS=Net`. The default value, `all`, builds
all eight components. Tests, examples, benchmarks, and fuzzers intentionally
enable the full graph.

## Build and test

```bash
cmake -S . -B build \
  -DNGIN_BASE_BUILD_TESTS=ON \
  -DNGIN_BASE_BUILD_EXAMPLES=ON \
  -DNGIN_BASE_BUILD_BENCHMARKS=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

See the [documentation index](docs/README.md) and the
[contribution guide](AGENTS.md).
