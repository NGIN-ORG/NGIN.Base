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
