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

#include <thread>
#include <vector>

TEST_CASE("A worker's pending retirements survive exit and remain protected", "[Memory][EpochReclaimer]")
{
    using Domain = NGIN::Memory::EpochReclaimer;
    auto& domain = Domain::Instance();
    int   calls  = 0;
    {
        Domain::Guard reader;
        std::thread([&] {
            domain.Retire(&calls, [&](void*) {
                ++calls;
                domain.Retire(&calls, [&](void*) { ++calls; });
            });
        }).join();
        domain.ForceDrain();
        CHECK(calls == 0);
    }
    std::thread([&] { domain.ForceDrain(); }).join();
    CHECK(calls == 1);
    domain.ForceDrain();
    domain.ForceDrain();
    CHECK(calls == 2);
}

TEST_CASE("Guard capacity follows live guards rather than thread history", "[Memory][EpochReclaimer]")
{
    using Domain = NGIN::Memory::EpochReclaimer;
    for (int i = 0; i < 4100; ++i)
        std::thread([] { Domain::Guard reader; }).join();

    std::vector<Domain::Guard> readers(4100);
    int                        calls = 0;
    Domain::Instance().Retire(&calls, [&](void*) { ++calls; });
    Domain::Instance().ForceDrain();
    CHECK(calls == 0);
    readers.clear();
    Domain::Instance().ForceDrain();
    CHECK(calls == 1);
}
