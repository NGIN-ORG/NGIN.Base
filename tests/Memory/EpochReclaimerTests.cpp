/// @file EpochReclaimerTests.cpp
/// @brief Tests for EpochReclaimer guard nesting and retirement.

#include <NGIN/Memory/EpochReclaimer.hpp>

#include <catch2/catch_test_macros.hpp>

namespace
{
    struct Tracked
    {
        static inline int destroyed = 0;
        int               value {0};
    };

    void DeleteTracked(void* pointer)
    {
        ++Tracked::destroyed;
        delete static_cast<Tracked*>(pointer);
    }
}// namespace

TEST_CASE("EpochReclaimer reclaims retired nodes once guards exit", "[Memory][EpochReclaimer]")
{
    auto& reclaimer    = NGIN::Memory::EpochReclaimer::Instance();
    Tracked::destroyed = 0;

    {
        NGIN::Memory::EpochReclaimer::Guard guard;
        reclaimer.Retire(new Tracked {7}, DeleteTracked);
        // The retire epoch is not older than the active guard, so nothing may be reclaimed yet.
        reclaimer.ForceDrain();
        CHECK(Tracked::destroyed == 0);
    }

    reclaimer.ForceDrain();
    CHECK(Tracked::destroyed == 1);
}

TEST_CASE("Nested EpochReclaimer guards keep the thread active until the outermost exits", "[Memory][EpochReclaimer]")
{
    auto& reclaimer    = NGIN::Memory::EpochReclaimer::Instance();
    Tracked::destroyed = 0;

    {
        NGIN::Memory::EpochReclaimer::Guard outer;
        {
            NGIN::Memory::EpochReclaimer::Guard inner;
            reclaimer.Retire(new Tracked {1}, DeleteTracked);
        }
        // `inner` has exited, but `outer` still protects this thread: the node must survive.
        reclaimer.ForceDrain();
        CHECK(Tracked::destroyed == 0);
    }

    // Only the outermost guard's exit may mark the thread quiescent.
    reclaimer.ForceDrain();
    CHECK(Tracked::destroyed == 1);
}
