#pragma once

#include "FileSystemDriver.hpp"
#include <NGIN/Async/Cancellation.hpp>
#include <NGIN/Async/TaskContext.hpp>
#include <NGIN/Execution/ExecutorRef.hpp>

#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace NGIN::IO::detail
{
    template<typename TResult>
    struct DriverCompletion
    {
        enum class Status : UInt8
        {
            Result,
            Canceled,
            Fault,
        };

        [[nodiscard]] bool IsResult() const noexcept { return status == Status::Result; }
        [[nodiscard]] bool IsStopped() const noexcept { return status == Status::Canceled; }
        [[nodiscard]] bool IsFault() const noexcept { return status == Status::Fault; }

        NGIN::Async::StopReason                stopReason {NGIN::Async::StopReason::Requested};
        Status                                 status {Status::Fault};
        std::optional<TResult>                 result {};
        std::optional<NGIN::Async::AsyncFault> fault {};
    };

    template<typename TResult, typename TOperation>
    class DriverDispatchAwaiter
    {
        static_assert(std::is_nothrow_move_constructible_v<TResult>,
                      "driver dispatch results must be movable into shared completion state without throwing");

    public:
        DriverDispatchAwaiter(NGIN::IO::detail::FileSystemDriver& driver, NGIN::Async::TaskContext& ctx, TOperation operation)
            : m_driver(driver), m_resumeExecutor(ctx.GetExecutor()), m_cancellation(ctx.GetCancellationToken()), m_operation(std::move(operation)), m_state(std::make_shared<State>())
        {
            m_state->cancellation = m_cancellation;
        }

        bool await_ready() const noexcept
        {
            return false;
        }

        bool await_suspend(std::coroutine_handle<> awaiting) noexcept
        {
            // Keep setup state alive even if an executor dispatches completion
            // before await_suspend returns and destroys the awaiter.
            std::shared_ptr<State> state = m_state;

            if (!m_driver.HasBackend())
            {
                CompleteWithFault(NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::InvalidTaskUsage));
                return false;
            }

            if (m_cancellation.IsCancellationRequested())
            {
                CompleteCanceled();
                return false;
            }

            auto reservation = m_resumeExecutor.ReserveCompletion(NGIN::Execution::WorkItem(awaiting));
            if (!reservation)
            {
                state->CompleteFault(NGIN::Async::MakeAsyncFault(
                        NGIN::Async::AsyncFaultCode::SchedulerDispatchFailed,
                        static_cast<int>(reservation.error())));
                return false;
            }
            state->delivery = std::move(*reservation);
            auto operationLease = RuntimeAccess::ReserveOperation(m_driver.GetRuntime(), NGIN::Execution::WorkItem([] {}));
            if (!operationLease)
            {
                state->delivery.Reset();
                state->CompleteFault(NGIN::Async::MakeAsyncFault(
                        NGIN::Async::AsyncFaultCode::SchedulerDispatchFailed,
                        static_cast<int>(operationLease.error())));
                return false;
            }
            state->operationLease = std::move(*operationLease);
            state->driver         = &m_driver;

            TOperation                            operation      = std::move(m_operation);
            const NGIN::Execution::ScheduleResult scheduleResult = m_driver.GetExecutor().Execute(
                    [state, operation = std::move(operation)]() mutable noexcept {
                        if (state->cancellation.IsCancellationRequested() || state->driver->IsStopping())
                        {
                            state->CompleteCanceled();
                            return;
                        }
                        try
                        {
                            state->CompleteResult(operation());
                        } catch (...)
                        {
                            state->CompleteFault(NGIN::Async::MakeAsyncFault(
                                    NGIN::Async::AsyncFaultCode::UnknownRuntimeFailure));
                        }
                    });
            if (!scheduleResult)
            {
                NGIN::Async::AsyncFault fault =
                        NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::SchedulerDispatchFailed);
                fault.native = static_cast<int>(scheduleResult.error());
                state->CompleteFault(std::move(fault));
            }
            return true;
        }

        DriverCompletion<TResult> await_resume() noexcept
        {
            return std::move(m_state->completion);
        }

    private:
        struct State
        {
            NGIN::Async::CancellationToken cancellation;
            NGIN::Async::StopReason        CancellationReason() const noexcept
            {
                return cancellation.IsCancellationRequested() ? cancellation.GetStopReason() : NGIN::Async::StopReason::RuntimeShutdown;
            }

            NGIN::Execution::CompletionReservation delivery {};
            NGIN::Execution::CompletionReservation operationLease {};
            FileSystemDriver*                      driver {};
            DriverCompletion<TResult>              completion {};

            void Resume() noexcept
            {
                // Hold runtime admission through publication to the selected executor.
                auto lease = std::move(operationLease);
                delivery.Dispatch();
            }

            void CompleteCanceled() noexcept
            {
                completion.status     = DriverCompletion<TResult>::Status::Canceled;
                completion.stopReason = CancellationReason();
                Resume();
            }

            void CompleteFault(NGIN::Async::AsyncFault fault) noexcept
            {
                completion.status = DriverCompletion<TResult>::Status::Fault;
                completion.fault.emplace(std::move(fault));
                Resume();
            }

            void CompleteResult(TResult result) noexcept
            {
                completion.result.emplace(std::move(result));
                if (cancellation.IsCancellationRequested() || driver->IsStopping())
                {
                    completion.result.reset();
                    CompleteCanceled();
                    return;
                }

                completion.status = DriverCompletion<TResult>::Status::Result;
                Resume();
            }
        };

        void CompleteCanceled() noexcept
        {
            m_state->CompleteCanceled();
        }

        void CompleteWithFault(NGIN::Async::AsyncFault fault) noexcept
        {
            m_state->CompleteFault(std::move(fault));
        }

        NGIN::IO::detail::FileSystemDriver& m_driver;
        NGIN::Execution::ExecutorRef        m_resumeExecutor {};
        NGIN::Async::CancellationToken      m_cancellation {};
        TOperation                          m_operation;
        std::shared_ptr<State>              m_state {};
    };

    template<typename TOperation>
    auto DispatchToDriver(NGIN::IO::detail::FileSystemDriver& driver, NGIN::Async::TaskContext& ctx, TOperation operation)
    {
        using ResultType = std::invoke_result_t<TOperation&>;
        return DriverDispatchAwaiter<ResultType, TOperation>(driver, ctx, std::move(operation));
    }
}// namespace NGIN::IO::detail
