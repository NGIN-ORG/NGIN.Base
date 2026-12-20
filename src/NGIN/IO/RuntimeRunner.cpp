#include <NGIN/IO/RuntimeRunner.hpp>

#include "RuntimeBackend.hpp"
#include "RuntimeLoop.hpp"

#include <exception>
#include <stdexcept>
#include <thread>

namespace NGIN::IO
{
    struct RuntimeRunner::Impl
    {
        explicit Impl(Runtime& borrowed)
            : runtime(borrowed), thread(detail::RuntimeAccess::Loop(runtime).StartRunner(failure)) {}

        Runtime&           runtime;
        std::exception_ptr failure;
        std::thread        thread;
    };

    RuntimeRunner::RuntimeRunner(Runtime& runtime) : m_impl(std::make_unique<Impl>(runtime)) {}
    RuntimeRunner::~RuntimeRunner()
    {
        try
        {
            Shutdown();
        } catch (...)
        {
            std::terminate();
        }
    }
    void RuntimeRunner::Shutdown()
    {
        if (!m_impl->thread.joinable())
            return;
        if (m_impl->thread.get_id() == std::this_thread::get_id())
            throw std::logic_error("RuntimeRunner::Shutdown cannot join its callback thread; use Runtime::RequestStop");
        m_impl->runtime.RequestStop();
        m_impl->thread.join();
        if (m_impl->failure)
            std::rethrow_exception(m_impl->failure);
    }
}// namespace NGIN::IO
