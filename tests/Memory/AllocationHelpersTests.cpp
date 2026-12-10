/// @file AllocationHelpersTests.cpp
/// @brief Tests for AllocationHelpers object/array utilities.

#include <NGIN/Memory/AllocationHelpers.hpp>
#include <NGIN/Memory/LinearAllocator.hpp>
#include <NGIN/Memory/SystemAllocator.hpp>
#include <NGIN/Memory/TrackingAllocator.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace
{
    struct alignas(64) OverAligned
    {
        std::byte payload[3] {};
        int       value {0};
    };

    static_assert(alignof(OverAligned) >= 64);
    static_assert(std::is_trivially_destructible_v<OverAligned>);
}

TEST_CASE("AllocationHelpers allocate/deallocate over-aligned arrays correctly", "[Memory][AllocationHelpers]")
{
    using Tracked = NGIN::Memory::TrackingAllocator<NGIN::Memory::SystemAllocator>;
    Tracked tracked {NGIN::Memory::SystemAllocator {}};

    OverAligned* ptr = NGIN::Memory::AllocateArray<OverAligned>(tracked, 8);
    REQUIRE(ptr != nullptr);
    CHECK((reinterpret_cast<std::uintptr_t>(ptr) % alignof(OverAligned)) == 0);

    NGIN::Memory::DeallocateArray(tracked, ptr);
    CHECK(tracked.GetStats().currentBytes == 0);
}

TEST_CASE("AllocationHelpers detects size overflow and throws", "[Memory][AllocationHelpers]")
{
    NGIN::Memory::SystemAllocator alloc {};

    const std::size_t tooLargeCount = (std::numeric_limits<std::size_t>::max() / sizeof(OverAligned)) + 1;
    REQUIRE_THROWS_AS(NGIN::Memory::AllocateArray<OverAligned>(alloc, tooLargeCount), std::bad_alloc);
}

TEST_CASE("AllocationHelpers throws on allocator exhaustion", "[Memory][AllocationHelpers]")
{
    NGIN::Memory::LinearAllocator arena {128};
    REQUIRE_THROWS_AS(NGIN::Memory::AllocateArray<OverAligned>(arena, 16), std::bad_alloc);
}

TEST_CASE("AllocationHelpers aligns the array header for small element types", "[Memory][AllocationHelpers]")
{
    // Regression: the header used to be aligned only to alignof(T), which is
    // insufficient when alignof(T) < alignof(ArrayHeader) (e.g. T = char).
    struct AlignmentRecordingAllocator : NGIN::Memory::SystemAllocator
    {
        mutable std::size_t lastAlignment {0};
        void*               Allocate(std::size_t size, std::size_t alignment) noexcept
        {
            lastAlignment = alignment;
            return NGIN::Memory::SystemAllocator::Allocate(size, alignment);
        }
        void Deallocate(void* ptr, std::size_t size, std::size_t alignment) noexcept
        {
            NGIN::Memory::SystemAllocator::Deallocate(ptr, size, alignment);
        }
    };

    AlignmentRecordingAllocator alloc;
    char*                       ptr = NGIN::Memory::AllocateArray<char>(alloc, 64);
    REQUIRE(ptr != nullptr);
    CHECK(alloc.lastAlignment >= alignof(NGIN::Memory::detail::ArrayHeader));
    auto* header = reinterpret_cast<NGIN::Memory::detail::ArrayHeader*>(ptr) - 1;
    CHECK((reinterpret_cast<std::uintptr_t>(header) % alignof(NGIN::Memory::detail::ArrayHeader)) == 0);
    NGIN::Memory::DeallocateArray(alloc, ptr);
}

