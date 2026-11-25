#include "FileSystemDriver.hpp"

#include "NativeFileSystemBackend.hpp"
#include <NGIN/Execution/Thread.hpp>
#include <NGIN/Execution/detail/CompletionQueue.hpp>
#include <NGIN/Sync/AtomicCondition.hpp>
#include <cassert>
#include <memory_resource>
#include <vector>

namespace NGIN::IO::detail
{
    // File jobs have one source of ready work. The runtime owns timers and
    // application continuations, so file workers need only drain accepted jobs.
    class FileSystemDriver::Workers
    {
    public:
        Workers(UInt32 threadCount, UInt32 capacity)
            : m_jobs(capacity, +[](void* state) noexcept { static_cast<Workers*>(state)->m_wake.NotifyAll(); }, this, std::pmr::get_default_resource(), threadCount == 1)
        {
            m_threads.reserve(threadCount);
            try
            {
                for (UInt32 index = 0; index < threadCount; ++index)
                    m_threads.emplace_back([this] { Run(); }, NGIN::Execution::Thread::Options(NGIN::Execution::ThreadName("NGIN.File")));
            } catch (...)
            {
                Close();
                throw;
            }
        }

        ~Workers() { Close(); }

        auto Reserve(NGIN::Execution::WorkItem item) noexcept
        {
            return m_jobs.Reserve(std::move(item));
        }

    private:
        void Close() noexcept
        {
            m_stopping.store(true, std::memory_order_release);
            m_jobs.Close();
        }

        void Run() noexcept
        {
            for (;;)
            {
                const auto generation = m_wake.Load();
                if (m_jobs.RunOne())
                    continue;
                if (m_stopping.load(std::memory_order_acquire) && m_jobs.Outstanding() == 0)
                    return;
                m_wake.Wait(generation);
            }
        }

        NGIN::Sync::AtomicCondition                m_wake;
        NGIN::Execution::detail::CompletionQueue   m_jobs;
        std::atomic<bool>                          m_stopping {false};
        std::vector<NGIN::Execution::WorkerThread> m_threads;
    };

    NativeFileBackend* GetNativeFileBackend(FileSystemDriver& driver) noexcept
    {
        return driver.HasNativeBackend() ? driver.m_nativeBackend.get() : nullptr;
    }

    const NativeFileBackend* GetNativeFileBackend(const FileSystemDriver& driver) noexcept
    {
        return driver.HasNativeBackend() ? driver.m_nativeBackend.get() : nullptr;
    }
}// namespace NGIN::IO::detail

namespace NGIN::IO::detail
{
    std::shared_ptr<FileSystemDriver> AcquireFileSystemDriver(Runtime& runtime)
    {
        return std::static_pointer_cast<FileSystemDriver>(RuntimeAccess::Acquire(
                runtime, RuntimeServiceKind::Files, +[](Runtime& owner) -> std::shared_ptr<RuntimeService> {
                    return std::make_shared<FileSystemDriver>(owner);
                }));
    }

    FileSystemDriver::FileSystemDriver(Runtime& runtime)
        : m_runtime(runtime), m_options(runtime.GetOptions().files)
    {
        if (m_options.backendPreference != BackendPreference::Fallback)
        {
            m_nativeBackend = detail::CreateNativeFileBackend(*this);
            if (m_nativeBackend != nullptr)
            {
                m_backend = m_nativeBackend->GetActiveBackend();
                return;
            }
            if (m_options.backendPreference == BackendPreference::Native)
            {
                m_backend = ActiveBackend::None;
                return;
            }
        }

        m_backend = ActiveBackend::WorkerFallback;
    }

    FileSystemDriver::~FileSystemDriver() = default;

    void FileSystemDriver::Stop() noexcept
    {
        std::lock_guard lock(m_workerMutex);
        m_stopped.store(true, std::memory_order_release);
    }

    bool FileSystemDriver::HasWorkers() const noexcept
    {
        std::lock_guard lock(m_workerMutex);
        return m_workers != nullptr;
    }

    NGIN::Execution::ScheduleResult FileSystemDriver::AcquireHandleOperation() noexcept
    {
        if (IsStopping())
            return std::unexpected(NGIN::Execution::ScheduleError::Stopped);
        UInt32 count = m_handleOperations.load(std::memory_order_relaxed);
        do
        {
            if (count >= m_options.queueDepthHint)
                return std::unexpected(NGIN::Execution::ScheduleError::ResourceExhausted);
        } while (!m_handleOperations.compare_exchange_weak(count, count + 1, std::memory_order_relaxed));
        // Stop may race acquisition. Backend admission independently rejects it;
        // the gate lease only accounts for storage owned by application tasks.
        return {};
    }

    void FileSystemDriver::ReleaseHandleOperation() noexcept
    {
        const UInt32 previous = m_handleOperations.fetch_sub(1, std::memory_order_relaxed);
        assert(previous != 0);
        (void) previous;
    }

    NGIN::Execution::ScheduleResult FileSystemDriver::Execute(NGIN::Execution::WorkItem item) noexcept
    {
        using namespace NGIN::Execution;
        std::lock_guard lock(m_workerMutex);
        if (!HasBackend())
            return std::unexpected(ScheduleError::Stopped);
        if (item.IsEmpty())
            return std::unexpected(ScheduleError::Rejected);
        // Keep runtime shutdown from overtaking destruction of the worker job's
        // captured handles, even if its result was already transferred earlier.
        auto retired = m_runtime.GetExecutor().ReserveCompletion(WorkItem([] {}));
        if (!retired)
            return std::unexpected(retired.error());
        try
        {
            if (!m_workers)
                m_workers = std::make_unique<Workers>(m_options.workerThreads, m_options.queueDepthHint);
            auto job = m_workers->Reserve(WorkItem(
                    [work = std::move(item), terminal = std::move(*retired)]() mutable noexcept {
                        work.Invoke();
                        work = {};
                        terminal.Reset();
                    }));
            if (!job)
                return std::unexpected(job.error());
            job->Dispatch();
            return {};
        } catch (const std::bad_alloc&)
        {
            return std::unexpected(ScheduleError::ResourceExhausted);
        } catch (...)
        {
            return std::unexpected(ScheduleError::Rejected);
        }
    }
}// namespace NGIN::IO::detail
