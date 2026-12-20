/// @file EpochReclaimer.hpp
/// @brief Experimental process-wide epoch domain for deferred deletion.
#pragma once

#include <NGIN/Defines.hpp>

#include <cstdint>
#include <functional>
#include <list>
#include <mutex>

namespace NGIN::Memory
{
    /// @brief Experimental. All participants must use the same Foundation instance.
    /// Guard registration and retirement are synchronized. No per-thread slots
    /// survive guard destruction. Join workers and drain before unloading the library.
    class EpochReclaimer
    {
    public:
        static NGIN_FOUNDATION_API EpochReclaimer& Instance();

        /// @brief Enter before acquiring a protected pointer. Each nested guard
        /// independently pins its epoch without allocating a thread record.
        class Guard
        {
        public:
            NGIN_FOUNDATION_API Guard();
            NGIN_FOUNDATION_API ~Guard();
            Guard(const Guard&)            = delete;
            Guard& operator=(const Guard&) = delete;

        private:
            friend class EpochReclaimer;
            Guard*        m_previous {};
            Guard*        m_next {};
            std::uint64_t m_epoch {};
        };

        /// @brief Retire an unlinked object. On allocation failure ownership
        /// stays with the caller. Deleters must not throw and may run on any thread.
        NGIN_FOUNDATION_API void Retire(void* pointer, std::function<void(void*)> deleter);

        /// @brief Execute the eligible prefix once, outside the domain lock.
        /// Protected or reentrantly retired objects may need another drain.
        NGIN_FOUNDATION_API void ForceDrain();

    private:
        EpochReclaimer() = default;
        struct RetiredNode
        {
            void*                      pointer;
            std::function<void(void*)> deleter;
            std::uint64_t              epoch;
        };

        void Drain(std::list<RetiredNode>& batch);

        std::mutex             m_mutex;
        Guard*                 m_first {};
        Guard*                 m_last {};
        std::uint64_t          m_epoch {};
        std::list<RetiredNode> m_pending;
    };
}// namespace NGIN::Memory
