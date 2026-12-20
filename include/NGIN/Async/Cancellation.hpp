/// @file Cancellation.hpp
/// @brief Cancellation tokens, registrations, sources, and linked cancellation ownership.
#pragma once

#include <NGIN/Memory/detail/ContiguousAllocator.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <coroutine>
#include <expected>
#include <initializer_list>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <NGIN/Async/StopReason.hpp>
#include <NGIN/Async/TaskCanceled.hpp>
#include <NGIN/Execution/ExecutorRef.hpp>
#include <NGIN/Sync/LockGuard.hpp>
#include <NGIN/Sync/SpinLock.hpp>
#include <NGIN/Time/TimePoint.hpp>
#include <NGIN/Units.hpp>
#include <NGIN/Utilities/Callable.hpp>

namespace NGIN::Async
{
    namespace detail
    {
        struct CancellationState;
        struct CancellationNode;

        [[nodiscard]] NGIN_EXECUTION_API std::expected<NGIN::Time::TimePoint, NGIN::Execution::ScheduleError>
                                         DeadlineAfter(double nanoseconds) noexcept;
    }// namespace detail

    /// @brief Callback invoked once when a cancellation registration fires.
    /// @return Whether the associated coroutine handle should also be resumed.
    using CancellationCallback = bool (*)(void*) noexcept;

    /// @brief Reason a cancellation callback could not be registered.
    enum class CancellationRegistrationError : std::uint8_t
    {
        /// @brief Neither a callback nor a resumable coroutine was supplied.
        InvalidTarget,
        /// @brief Stable registration-node allocation failed.
        ResourceExhausted,
        /// @brief The executor cannot reserve continuation delivery (unsupported, stopped, or rejected).
        CompletionUnavailable,
    };

    /// @brief Success or a recoverable cancellation-registration failure.
    using CancellationRegistrationResult = std::expected<void, CancellationRegistrationError>;

    /// @brief Move-only ownership handle for one callback registered with a cancellation token.
    class CancellationRegistration final
    {
    public:
        /// @brief Constructs an empty registration.
        CancellationRegistration() noexcept = default;

        /// @brief Transfers ownership of an active registration.
        CancellationRegistration(CancellationRegistration&& other) noexcept
        {
            MoveFrom(std::move(other));
        }

        /// @brief Replaces this registration with another registration.
        CancellationRegistration& operator=(CancellationRegistration&& other) noexcept
        {
            if (this != &other)
            {
                Reset();
                MoveFrom(std::move(other));
            }
            return *this;
        }

        /// @brief Registrations are non-copyable because one object owns callback removal.
        CancellationRegistration(const CancellationRegistration&) = delete;
        /// @brief Registrations are non-copy-assignable because one object owns callback removal.
        CancellationRegistration& operator=(const CancellationRegistration&) = delete;

        /// @brief Unregisters the callback when this object is destroyed.
        ~CancellationRegistration()
        {
            Reset();
        }

        /// @brief Unregisters the callback and returns this object to an empty state.
        /// @details Joins an invocation on another thread, including its completion handoff.
        /// A continuation already handed to its executor must still be joined by its owner.
        void Reset() noexcept;

        /// @brief Returns whether this object owns a callback registration.
        [[nodiscard]] bool IsValid() const noexcept
        {
            return static_cast<bool>(m_node);
        }

    private:
        friend struct detail::CancellationState;
        friend class CancellationToken;

        void MoveFrom(CancellationRegistration&& other) noexcept;

        std::shared_ptr<detail::CancellationState> m_state {};
        std::shared_ptr<detail::CancellationNode>  m_node {};
    };

    /// @brief Copyable observation handle for shared cancellation state.
    class CancellationToken
    {
    public:
        /// @brief Constructs a token with no cancellation state.
        CancellationToken() = default;
        /// @brief Constructs a token that observes shared cancellation state.
        explicit CancellationToken(std::shared_ptr<detail::CancellationState> state) noexcept
            : m_state(std::move(state))
        {
        }

        /// @brief Compares cancellation-state identity, including two cannot-stop tokens.
        friend bool operator==(const CancellationToken& left, const CancellationToken& right) noexcept
        {
            return left.m_state.get() == right.m_state.get();
        }

        /// @brief Returns whether this token is associated with cancellation state.
        [[nodiscard]] bool HasState() const noexcept
        {
            return static_cast<bool>(m_state);
        }

        /// @brief Returns whether cancellation has been requested.
        [[nodiscard]] bool IsCancellationRequested() const noexcept;
        /// Returns the first published reason, or Requested if no request exists.
        [[nodiscard]] StopReason GetStopReason() const noexcept;

        /// @brief Returns whether cancellation has been requested.
        [[nodiscard]] explicit operator bool() const noexcept
        {
            return IsCancellationRequested();
        }

        /// @brief Registers a callback and optional coroutine continuation for cancellation.
        /// @details A supplied coroutine requires a valid executor with completion reservations.
        /// Delivery is reserved before registration and never resumes inline. The caller owns
        /// the coroutine lifetime through delivery and keeps its executor operational until then.
        [[nodiscard]] CancellationRegistrationResult Register(
                CancellationRegistration&    outRegistration,
                NGIN::Execution::ExecutorRef exec,
                std::coroutine_handle<>      handle,
                CancellationCallback         callback    = nullptr,
                void*                        callbackCtx = nullptr) const noexcept;

    private:
        std::shared_ptr<detail::CancellationState> m_state {};
        friend class CancellationSource;
    };

    namespace detail
    {
        enum class CancellationNodeStatus : std::uint8_t
        {
            Registered,
            Invoking,
            Unregistered,
            Completed,
        };

        /// @brief Stable state-owned callback node shared by cancellation and registration handles.
        struct CancellationNode final
        {
            NGIN::Execution::CompletionReservation delivery {};
            CancellationCallback                   callback {nullptr};
            void*                                  callbackContext {nullptr};

            std::mutex              mutex {};
            std::condition_variable completedCondition {};
            CancellationNodeStatus  status {CancellationNodeStatus::Registered};
            std::thread::id         invokingThread {};

            void Invoke() noexcept
            {
                NGIN::Execution::CompletionReservation continuation;
                {
                    std::lock_guard<std::mutex> guard(mutex);
                    if (status != CancellationNodeStatus::Registered)
                        return;
                    status         = CancellationNodeStatus::Invoking;
                    invokingThread = std::this_thread::get_id();
                    continuation   = std::move(delivery);
                }

                bool shouldResume = true;
                if (callback)
                    shouldResume = callback(callbackContext);

                // Complete the handoff before Reset on another thread returns.
                // The callback may reset its own registration; this local ticket
                // remains valid until its decision to resume has been consumed.
                if (shouldResume)
                    continuation.Dispatch();
                else
                    continuation.Reset();

                {
                    std::lock_guard<std::mutex> guard(mutex);
                    status         = CancellationNodeStatus::Completed;
                    invokingThread = {};
                }
                completedCondition.notify_all();
            }

            /// @brief Prevents future invocation and waits for a callback already running on another thread.
            /// @details Self-unregistration returns immediately; the cancellation pass retains node lifetime.
            void Unregister() noexcept
            {
                std::unique_lock<std::mutex> guard(mutex);
                if (status == CancellationNodeStatus::Registered)
                {
                    status      = CancellationNodeStatus::Unregistered;
                    auto unused = std::move(delivery);
                    guard.unlock();
                    unused.Reset();
                    return;
                }
                if (status == CancellationNodeStatus::Invoking && invokingThread != std::this_thread::get_id())
                {
                    completedCondition.wait(guard, [this] {
                        return status != CancellationNodeStatus::Invoking;
                    });
                }
            }
        };

        struct CancellationState final
        {
            explicit CancellationState(std::pmr::memory_resource* memoryResource)
                : resource(memoryResource ? memoryResource : std::pmr::get_default_resource()), registrations(resource)
            {
                registrations.reserve(8);
            }

            std::atomic<unsigned>                               stop {0};
            NGIN::Sync::SpinLock                                lock {};
            std::pmr::memory_resource*                          resource;
            NGIN::Memory::detail::ResourceVector<std::shared_ptr<CancellationNode>> registrations;

            [[nodiscard]] bool TryRegister(const std::shared_ptr<CancellationNode>& node)
            {
                NGIN::Sync::LockGuard guard(lock);
                if (stop.load(std::memory_order_acquire))
                    return false;
                registrations.push_back(node);
                return true;
            }

            void Unregister(const std::shared_ptr<CancellationNode>& node) noexcept
            {
                if (!node)
                    return;
                NGIN::Sync::LockGuard guard(lock);
                for (std::size_t index = 0; index < registrations.size(); ++index)
                {
                    if (registrations[index] == node)
                    {
                        registrations[index] = std::move(registrations.back());
                        registrations.pop_back();
                        return;
                    }
                }
            }

            void Cancel(StopReason reason = StopReason::Requested) noexcept
            {
                unsigned expected = 0;
                if (!stop.compare_exchange_strong(expected, 1U + static_cast<unsigned>(reason), std::memory_order_acq_rel))
                {
                    return;
                }

                NGIN::Memory::detail::ResourceVector<std::shared_ptr<CancellationNode>> local(resource);
                {
                    NGIN::Sync::LockGuard guard(lock);
                    local.swap(registrations);
                }

                for (const std::shared_ptr<CancellationNode>& node: local)
                {
                    if (node)
                        node->Invoke();
                }
            }
        };
    }// namespace detail

    /// @brief Owns mutable cancellation state and creates observation tokens.
    class CancellationSource
    {
    public:
        /// @brief Constructs a new, independently cancelable source.
        /// @param memoryResource Resource used by source state, registration nodes, and the registration table. It must
        /// outlive the source and every token or registration created from it.
        explicit CancellationSource(std::pmr::memory_resource* memoryResource = std::pmr::get_default_resource())
            : m_state(std::allocate_shared<detail::CancellationState>(
                      std::pmr::polymorphic_allocator<detail::CancellationState>(memoryResource ? memoryResource : std::pmr::get_default_resource()), memoryResource))
        {
        }

        /// @brief Requests cancellation and fires registered callbacks once.
        void Cancel(StopReason reason = StopReason::Requested) noexcept
        {
            m_state->Cancel(reason);
        }

        /// @brief Returns a token that observes this source.
        [[nodiscard]] CancellationToken GetToken() const noexcept
        {
            return CancellationToken(m_state);
        }

        /// @brief Returns whether cancellation has been requested.
        [[nodiscard]] bool IsCancellationRequested() const noexcept
        {
            return m_state->stop.load(std::memory_order_acquire);
        }

        /// @brief Schedules cancellation at an absolute monotonic time.
        /// @return Submission status; an already-canceled source is a successful no-op.
        [[nodiscard]] NGIN::Execution::ScheduleResult CancelAt(
                NGIN::Execution::ExecutorRef exec,
                NGIN::Time::TimePoint        at) noexcept
        {
            if (IsCancellationRequested())
                return {};
            if (!exec.IsValid())
                return std::unexpected(NGIN::Execution::ScheduleError::InvalidExecutor);

            std::shared_ptr<detail::CancellationState> state = m_state;
            return exec.ExecuteAt(NGIN::Utilities::Callable<void()>([state]() noexcept { state->Cancel(); }), at);
        }

        /// @brief Schedules cancellation after a duration.
        /// @details Non-finite input is rejected. Finite nonpositive delays cancel immediately.
        /// Positive delays that exceed the monotonic clock range use its last tick.
        template<typename TUnit>
            requires NGIN::Units::QuantityOf<NGIN::Units::TIME, TUnit>
        [[nodiscard]] NGIN::Execution::ScheduleResult CancelAfter(
                NGIN::Execution::ExecutorRef exec,
                const TUnit&                 delay) noexcept
        {
            if (IsCancellationRequested())
                return {};
            if (!exec.IsValid())
                return std::unexpected(NGIN::Execution::ScheduleError::InvalidExecutor);

            if (!std::isfinite(delay.GetValue()))
                return std::unexpected(NGIN::Execution::ScheduleError::Rejected);

            // Scale in floating point even when the supplied unit has integral storage.
            using Rep = std::common_type_t<double, typename TUnit::ValueType>;
            const auto seconds = TUnit::ConversionPolicy::ToBase(static_cast<Rep>(delay.GetValue()));
            const auto nanoseconds = NGIN::Units::Nanoseconds::ConversionPolicy::FromBase(seconds);
            if (nanoseconds <= 0)
            {
                Cancel();
                return {};
            }

            // A finite input may overflow while scaling to nanoseconds.
            constexpr auto lastTick = static_cast<Rep>((std::numeric_limits<NGIN::UInt64>::max)());
            const auto deadline = detail::DeadlineAfter(static_cast<double>((std::min)(nanoseconds, lastTick)));
            if (!deadline)
                return std::unexpected(deadline.error());
            return CancelAt(exec, *deadline);
        }

    private:
        std::shared_ptr<detail::CancellationState> m_state;
    };

    inline StopReason CancellationToken::GetStopReason() const noexcept
    {
        const auto value = m_state ? m_state->stop.load(std::memory_order_acquire) : 0U;
        return value ? static_cast<StopReason>(value - 1U) : StopReason::Requested;
    }

    inline bool CancellationToken::IsCancellationRequested() const noexcept
    {
        return m_state && m_state->stop.load(std::memory_order_acquire);
    }

    inline CancellationRegistrationResult CancellationToken::Register(
            CancellationRegistration&    outRegistration,
            NGIN::Execution::ExecutorRef exec,
            std::coroutine_handle<>      handle,
            CancellationCallback         callback,
            void*                        callbackCtx) const noexcept
    {
        outRegistration.Reset();
        if (!m_state)
            return {};

        const bool wantsResume = static_cast<bool>(handle);
        if (wantsResume && !exec.IsValid())
            return std::unexpected(CancellationRegistrationError::InvalidTarget);
        if (!wantsResume && callback == nullptr)
            return std::unexpected(CancellationRegistrationError::InvalidTarget);

        std::shared_ptr<detail::CancellationNode>  node;
        std::shared_ptr<detail::CancellationState> state = m_state;
        try
        {
            node = std::allocate_shared<detail::CancellationNode>(
                    std::pmr::polymorphic_allocator<detail::CancellationNode> {state->resource});
            node->callback        = callback;
            node->callbackContext = callbackCtx;
            if (wantsResume)
            {
                auto delivery = exec.ReserveCompletion(NGIN::Execution::WorkItem(handle));
                if (!delivery)
                    return std::unexpected(delivery.error() == NGIN::Execution::ScheduleError::ResourceExhausted
                                                   ? CancellationRegistrationError::ResourceExhausted
                                                   : CancellationRegistrationError::CompletionUnavailable);
                node->delivery = std::move(*delivery);
            }

            // Publish ownership before making the callback visible. Cancellation
            // may run it immediately, reset the registration, and destroy its owner.
            // Do not access outRegistration again after successful publication.
            outRegistration.m_state = state;
            outRegistration.m_node  = node;
            if (state->TryRegister(node))
                return {};
        } catch (const std::bad_alloc&)
        {
            outRegistration.Reset();
            return std::unexpected(CancellationRegistrationError::ResourceExhausted);
        }

        // Cancellation won registration under the state lock. Invoke the stable node immediately.
        node->Invoke();
        return {};
    }

    namespace detail
    {
        struct CancellationLink final
        {
            CancellationSource*      source;
            CancellationToken        parent;
            CancellationRegistration registration;
            static bool              Notify(void* context) noexcept
            {
                auto& link = *static_cast<CancellationLink*>(context);
                link.source->Cancel(link.parent.GetStopReason());
                return false;
            }
        };

        struct LinkedCancellationState final
        {
            explicit LinkedCancellationState(std::pmr::memory_resource* resource)
                : source(resource), registrations(resource) {}
            CancellationSource                 source;
            NGIN::Memory::detail::ResourceVector<CancellationLink> registrations;

            void Link(std::initializer_list<CancellationToken> tokens)
            {
                // Link callback addresses remain stable through registration and teardown.
                if (std::any_of(tokens.begin(), tokens.end(), [](const CancellationToken& token) { return token.HasState(); }))
                    registrations.reserve(tokens.size());
                for (auto current = tokens.begin(); current != tokens.end(); ++current)
                {
                    const CancellationToken& token = *current;
                    if (!token.HasState() || std::find(tokens.begin(), current, token) != current)
                        continue;
                    if (token.IsCancellationRequested())
                    {
                        source.Cancel(token.GetStopReason());
                        return;
                    }
                    registrations.push_back(CancellationLink {&source, token, {}});
                    const CancellationRegistrationResult result =
                            token.Register(registrations.back().registration, {}, {}, &CancellationLink::Notify, &registrations.back());
                    if (!result && result.error() == CancellationRegistrationError::ResourceExhausted)
                        throw std::bad_alloc {};
                }
            }
        };
    }// namespace detail

    /// @brief A cancellation source that is cancelled when any of the linked tokens are cancelled.
    ///
    /// This type owns the registrations required to link tokens together.
    class LinkedCancellationSource final
    {
    public:
        /// @brief Constructs an empty linked source.
        LinkedCancellationSource() = default;

        /// @brief Links cancellation to any token in the supplied list.
        explicit LinkedCancellationSource(std::initializer_list<CancellationToken> tokens,
                                          std::pmr::memory_resource*               resource = std::pmr::get_default_resource())
            : m_state(std::allocate_shared<detail::LinkedCancellationState>(
                      std::pmr::polymorphic_allocator<detail::LinkedCancellationState>(resource ? resource : std::pmr::get_default_resource()),
                      resource ? resource : std::pmr::get_default_resource()))
        {
            m_state->Link(tokens);
        }

        /// @brief Links cancellation to any token in the supplied parameter pack.
        template<typename... TTokens>
            requires(sizeof...(TTokens) > 0)
        explicit LinkedCancellationSource(const TTokens&... tokens)
            : LinkedCancellationSource({tokens...})
        {
        }

        /// @brief Returns a token that observes the linked source.
        [[nodiscard]] CancellationToken GetToken() const noexcept
        {
            if (!m_state)
            {
                return {};
            }
            return m_state->source.GetToken();
        }

        /// @brief Explicitly requests cancellation of the linked source.
        void Cancel(StopReason reason = StopReason::Requested) noexcept
        {
            if (m_state)
            {
                m_state->source.Cancel(reason);
            }
        }

        /// @brief Returns whether this source or any linked token requested cancellation.
        [[nodiscard]] bool IsCancellationRequested() const noexcept
        {
            return m_state && m_state->source.IsCancellationRequested();
        }

    private:
        std::shared_ptr<detail::LinkedCancellationState> m_state {};
    };

    /// @brief Convenience helper to create a linked cancellation source.
    [[nodiscard]] inline LinkedCancellationSource CreateLinkedCancellationSource(std::initializer_list<CancellationToken> tokens)
    {
        return LinkedCancellationSource(tokens);
    }

    inline void CancellationRegistration::MoveFrom(CancellationRegistration&& other) noexcept
    {
        m_state = std::move(other.m_state);
        m_node  = std::move(other.m_node);
    }

    inline void CancellationRegistration::Reset() noexcept
    {
        if (!m_node)
            return;

        std::shared_ptr<detail::CancellationState> state = std::move(m_state);
        std::shared_ptr<detail::CancellationNode>  node  = std::move(m_node);
        if (state)
            state->Unregister(node);
        node->Unregister();
    }
}// namespace NGIN::Async
