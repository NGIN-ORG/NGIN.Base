/// @file ConcurrentMapAllocationBench.cpp
/// @brief Count both allocator-owned nodes and out-of-band retirement metadata.
#include "AllocationInstrumentation.hpp"

#include <NGIN/Containers/ConcurrentHashMap.hpp>

#include <cstdio>
#include <new>

namespace
{
    namespace Allocation = NGIN::Benchmarks::Allocations;
    using NGIN::Containers::ReclamationPolicy;

    // Route all storage through the same instrumentation on both revisions.
    struct InstrumentedAllocator
    {
        void* Allocate(std::size_t size, std::size_t alignment) noexcept
        {
            return ::operator new(size, std::align_val_t(alignment), std::nothrow);
        }
        void Deallocate(void* pointer, std::size_t, std::size_t alignment) noexcept
        {
            ::operator delete(pointer, std::align_val_t(alignment));
        }
    };

    template<ReclamationPolicy Policy>
    bool Measure(const char* policy)
    {
        const auto floor = Allocation::Snapshot();
        Allocation::ResetPeak();
        std::size_t pending = 0;
        {
            NGIN::Containers::ConcurrentHashMap<int, int, std::hash<int>, std::equal_to<int>, InstrumentedAllocator, Policy> map(2048);
            for (int i = 0; i < 1024; ++i)
                map.Insert(i, i);
            map.Quiesce();
            for (int i = 0; i < 4096; ++i)
            {
                const int key = i % 1024;
                map.InsertOrAssign(key, i);
                if (map.Get(key) != i)
                    return false;
            }
            pending = map.PendingRetired();
            map.Quiesce();
            if (map.PendingRetired())
                return false;
        }
        const auto end = Allocation::Snapshot();
        std::printf("%s allocations=%zu bytes=%zu peak=%zu pending_before_drain=%zu retained=%zu\n",
                    policy, end.totalCount - floor.totalCount, end.totalBytes - floor.totalBytes,
                    end.peakBytes - floor.currentBytes, pending, end.currentBytes - floor.currentBytes);
        return end.currentBytes == floor.currentBytes && end.currentCount == floor.currentCount;
    }
}// namespace

int main()
{
    return Measure<ReclamationPolicy::LocalEpoch>("LocalEpoch") &&
                           Measure<ReclamationPolicy::HazardPointers>("HazardPointers") &&
                           Measure<ReclamationPolicy::ManualQuiesce>("ManualQuiesce")
                   ? 0
                   : 1;
}
