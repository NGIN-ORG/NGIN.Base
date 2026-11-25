/// @file WithScope.hpp
/// @brief Asynchronous scope closure that retains the body callable through child joining.
#pragma once
#include <NGIN/Async/CurrentEnvironment.hpp>
#include <NGIN/Async/ExecutorTransitions.hpp>
#include <NGIN/Async/TaskScope.hpp>
#include <functional>
#include <optional>

namespace NGIN::Async
{
    namespace detail
    {
        struct ScopeEnvironment final
        {
            AsyncEnvironment environment;
            bool             await_ready() const noexcept { return false; }
            template<typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle) const noexcept
            {
                handle.promise().m_environment = environment;
                return false;
            }
            void await_resume() const noexcept {}
        };

        template<typename E, typename Body>
        auto RunWithScope(std::optional<AsyncEnvironment> supplied, std::size_t capacity, Body body)
                -> Task<typename std::invoke_result_t<Body&, TaskScope<E>&>::ValueType, ScopeFailure<E>>
        {
            using BodyTask = std::invoke_result_t<Body&, TaskScope<E>&>;
            using T        = typename BodyTask::ValueType;
            using Out      = Completion<T, ScopeFailure<E>>;
            static_assert(std::is_same_v<typename BodyTask::ErrorType, E>);
            AsyncEnvironment environment;
            if (supplied)
            {
                environment = *supplied;
                environment.Validate();
                co_await SwitchTo(environment.executor);
            }
            else
                environment = co_await CurrentEnvironment();
            TaskScope<E> scope(environment, capacity);
            co_await detail::ScopeEnvironment {scope.GetEnvironment()};
            std::optional<Completion<T, E>> outcome;
            try
            {
                auto task = std::invoke(body, scope);
                outcome.emplace(co_await task.AsCompletion());
            } catch (...)
            {
                auto fault = MakeAsyncFault(AsyncFaultCode::UnhandledException);
#if NGIN_ASYNC_CAPTURE_EXCEPTIONS
                fault.capturedException = std::current_exception();
#endif
                outcome.emplace(Completion<T, E>::Faulted(std::move(fault)));
            }
            scope.Close();
            scope.RequestStop(StopReason::OwnerClosed);
            auto               report = co_await scope.Join();
            std::optional<Out> result;
            if (outcome->HasError())
                result.emplace(Out::DomainFailure(ScopeFailure<E> {std::move(*outcome).Error(), report, true}));
            else if (report.HasError())
                result.emplace(Out::DomainFailure(ScopeFailure<E> {report.RetainError(), report, false}));
            else if (outcome->IsStopped())
                result.emplace(Out::Stopped(outcome->StopReason()));
            else if (report.IsStopped())
                result.emplace(Out::Stopped(report.StopReason()));
            else if constexpr (std::is_void_v<T>)
                result.emplace(Out::Success());
            else
                result.emplace(Out::Success(std::move(*outcome).Value()));
            if constexpr (std::is_void_v<T>)
            {
                if (result->HasError())
                    co_await Failure(std::move(*result).Error());
                else if (result->IsStopped())
                    co_await Stopped(result->StopReason());
                co_return;
            }
            else
                co_return std::move(*result);
        }
    }// namespace detail

    /// Runs an owned body in the current task environment and joins all admitted children.
    template<typename E = NoError, typename Body>
    [[nodiscard]] auto WithScope(Body body)
    {
        return detail::RunWithScope<E>(std::nullopt, TaskScope<E>::DefaultCapacity, std::move(body));
    }

    template<typename E = NoError, typename Body>
    [[nodiscard]] auto WithScope(std::size_t capacity, Body body)
    {
        return detail::RunWithScope<E>(std::nullopt, capacity, std::move(body));
    }

    /// Overrides the inherited environment. Borrowed child resources must outlive joining.
    template<typename E = NoError, typename Body>
    [[nodiscard]] auto WithScope(AsyncEnvironment environment, std::size_t capacity, Body body)
    {
        return detail::RunWithScope<E>(std::move(environment), capacity, std::move(body));
    }
}// namespace NGIN::Async
