/// @file ConcurrentHashMapTest.cpp
/// @brief Functional tests for the rebuilt ConcurrentHashMap scaffold.

#include <NGIN/Containers/ConcurrentHashMap.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace
{
    template<NGIN::Containers::ReclamationPolicy Policy>
    using IntMap = NGIN::Containers::ConcurrentHashMap<int, int, std::hash<int>, std::equal_to<int>, NGIN::Memory::SystemAllocator, Policy, 8>;

    template<NGIN::Containers::ReclamationPolicy Policy>
    void RunBasicLifecycle()
    {
        IntMap<Policy> map(16);

        CHECK(map.Empty());
        CHECK(map.Size() == 0U);
        CHECK(map.Capacity() >= 16U);

        CHECK(map.Insert(1, 10));
        CHECK(map.Insert(2, 20));
        CHECK_FALSE(map.Insert(1, 30));
        CHECK(map.Size() == 2U);
        CHECK(map.Get(1) == 30);
        CHECK(map.Get(2) == 20);

        int value = 0;
        CHECK(map.TryGet(1, value));
        CHECK(value == 30);
        CHECK_FALSE(map.TryGet(99, value));

        REQUIRE(map.GetOptional(2).has_value());
        CHECK(*map.GetOptional(2) == 20);
        CHECK_FALSE(map.GetOptional(77).has_value());

        CHECK(map.Contains(1));
        CHECK_FALSE(map.Contains(7));

        CHECK(map.Remove(1));
        CHECK_FALSE(map.Remove(1));
        CHECK_FALSE(map.Contains(1));
        CHECK(map.Size() == 1U);

        map.Clear();
        CHECK(map.Empty());
        CHECK(map.Size() == 0U);
    }
}// namespace

TEST_CASE("ConcurrentHashMap basic lifecycle works for all scaffold policies", "[Containers][ConcurrentHashMap]")
{
    SECTION("ManualQuiesce")
    {
        RunBasicLifecycle<NGIN::Containers::ReclamationPolicy::ManualQuiesce>();
    }

    SECTION("LocalEpoch")
    {
        RunBasicLifecycle<NGIN::Containers::ReclamationPolicy::LocalEpoch>();
    }

    SECTION("HazardPointers")
    {
        RunBasicLifecycle<NGIN::Containers::ReclamationPolicy::HazardPointers>();
    }
}

TEST_CASE("ConcurrentHashMap upsert merges existing values", "[Containers][ConcurrentHashMap]")
{
    IntMap<NGIN::Containers::ReclamationPolicy::LocalEpoch> map(8);

    CHECK(map.Upsert(7, 10, [](int& current, int fresh) {
        current += fresh;
    }));

    CHECK_FALSE(map.Upsert(7, 5, [](int& current, int fresh) {
        current += fresh;
    }));

    CHECK(map.Get(7) == 15);
}

TEST_CASE("ConcurrentHashMap reserve grows shard tables", "[Containers][ConcurrentHashMap]")
{
    IntMap<NGIN::Containers::ReclamationPolicy::LocalEpoch> map(8);
    const auto                                              initialCapacity = map.Capacity();

    map.Reserve(512);

    CHECK(map.Capacity() >= 512U);
    CHECK(map.Capacity() >= initialCapacity);
}

TEST_CASE("ConcurrentHashMap insert-or-assign updates existing values", "[Containers][ConcurrentHashMap]")
{
    IntMap<NGIN::Containers::ReclamationPolicy::LocalEpoch> map(8);

    CHECK(map.Insert(11, 100));
    CHECK_FALSE(map.InsertOrAssign(11, 250));
    CHECK(map.Get(11) == 250);

    CHECK(map.InsertOrAssign(12, 400));
    CHECK(map.Get(12) == 400);
}

TEST_CASE("ConcurrentHashMap foreach enumerates inserted values", "[Containers][ConcurrentHashMap]")
{
    IntMap<NGIN::Containers::ReclamationPolicy::LocalEpoch> map(32);
    REQUIRE(map.Insert(1, 100));
    REQUIRE(map.Insert(2, 200));
    REQUIRE(map.Insert(3, 300));

    std::vector<std::pair<int, int>> items;
    map.ForEach([&](const int& key, const int& value) {
        items.emplace_back(key, value);
    });

    REQUIRE(items.size() == 3U);
    std::sort(items.begin(), items.end());
    CHECK(items[0] == std::pair<int, int> {1, 100});
    CHECK(items[1] == std::pair<int, int> {2, 200});
    CHECK(items[2] == std::pair<int, int> {3, 300});
}

TEST_CASE("ConcurrentHashMap weakly consistent foreach matches foreach without writers", "[Containers][ConcurrentHashMap]")
{
    IntMap<NGIN::Containers::ReclamationPolicy::LocalEpoch> map(32);
    for (int i = 0; i < 16; ++i)
    {
        REQUIRE(map.Insert(i, i * 10));
    }

    std::vector<std::pair<int, int>> directItems;
    std::vector<std::pair<int, int>> weaklyConsistentItems;

    map.ForEach([&](const int& key, const int& value) {
        directItems.emplace_back(key, value);
    });
    map.WeaklyConsistentForEach([&](const int& key, const int& value) {
        weaklyConsistentItems.emplace_back(key, value);
    });

    std::sort(directItems.begin(), directItems.end());
    std::sort(weaklyConsistentItems.begin(), weaklyConsistentItems.end());
    CHECK(weaklyConsistentItems == directItems);
}

TEST_CASE("ConcurrentHashMap supports string keys and values", "[Containers][ConcurrentHashMap]")
{
    using StringMap = NGIN::Containers::ConcurrentHashMap<std::string, std::string>;

    StringMap map(16);
    CHECK(map.Insert("alpha", "one"));
    CHECK_FALSE(map.Insert("alpha", "two"));
    CHECK(map.Get("alpha") == "two");
    CHECK(map.InsertOrAssign("beta", "three"));
    CHECK(map.Get("beta") == "three");
}

#include "../Support/FailureInjection.hpp"

namespace
{
    using PolicyKind = NGIN::Containers::ReclamationPolicy;
    using Allocator  = NGIN::Tests::FailureAllocator<>;

    struct Collision
    {
        std::size_t operator()(int) const { return 0; }
    };

    template<std::size_t Shards>
    void CheckConstruction()
    {
        using Map = NGIN::Containers::ConcurrentHashMap<int, int, Collision, std::equal_to<int>, Allocator, PolicyKind::LocalEpoch, Shards>;
        for (std::size_t index = 0; index < Shards * 2; ++index)
        {
            Allocator allocator;
            auto&     state                          = *allocator.GetState();
            state.successfulAllocationsBeforeFailure = index;
            CHECK_THROWS_AS(Map(1, {}, {}, allocator), std::bad_alloc);
            CHECK(state.allocations == state.deallocations);
            state.successfulAllocationsBeforeFailure = SIZE_MAX;
            {
                Map map(1, {}, {}, allocator);
                CHECK(map.Insert(1, 10));
            }
            CHECK(state.allocations == state.deallocations);
        }
    }

    template<PolicyKind Policy, class Operation>
    void CheckMutation(Operation mutate)
    {
        using Map = NGIN::Containers::ConcurrentHashMap<int, int, Collision, std::equal_to<int>, Allocator, Policy, 1>;
        for (std::size_t index = 0; index < 32; ++index)
        {
            Allocator allocator;
            auto&     state     = *allocator.GetState();
            bool      succeeded = false;
            {
                Map map(1, {}, {}, allocator);
                for (int i = 0; i < 6; ++i)
                    REQUIRE(map.Insert(i, i + 10));
                map.Quiesce();
                state.successfulAllocationsBeforeFailure = state.allocationAttempts + index;
                try
                {
                    mutate(map);
                    succeeded = true;
                } catch (const std::bad_alloc&)
                {
                    state.successfulAllocationsBeforeFailure = SIZE_MAX;
                    CHECK_FALSE(map.Empty());
                    CHECK(map.Size() == 6);
                    int seen = 0;
                    map.ForEach([&](int k, int v) {
                        ++seen;
                        CHECK(v == k + 10);
                    });
                    CHECK(seen == 6);
                    for (int i = 0; i < 6; ++i)
                        CHECK(map.Get(i) == i + 10);
                    CHECK_FALSE(map.Contains(6));
                    CHECK(map.Remove(1));
                    CHECK(map.Insert(1, 11));
                }
                map.Quiesce();
                CHECK(map.PendingRetired() == 0);
            }
            REQUIRE(state.allocations == state.deallocations);
            if (succeeded)
            {
                CHECK(index > 0);
                return;
            }
        }
        FAIL("allocation sweep never reached a successful mutation");
    }

    template<PolicyKind Policy>
    void CheckPublication()
    {
        CheckMutation<Policy>([](auto& map) { map.Remove(2); });
        CheckMutation<Policy>([](auto& map) { map.Insert(6, 16); });
        CheckMutation<Policy>([](auto& map) { map.InsertOrAssign(1, 9); });
        CheckMutation<Policy>([](auto& map) { map.Upsert(2, 20, [](int& old, int value) { old += value; }); });
        CheckMutation<Policy>([](auto& map) { map.Reserve(128); });
        CheckMutation<Policy>([](auto& map) { map.Clear(); });
    }
}// namespace

TEST_CASE("ConcurrentHashMap rolls back every failed shard allocation")
{
    CheckConstruction<1>();
    CheckConstruction<4>();
    using Map = NGIN::Containers::ConcurrentHashMap<int, int, Collision, std::equal_to<int>, Allocator, PolicyKind::LocalEpoch, 1>;
    CHECK_THROWS_AS(Map(SIZE_MAX), std::length_error);
}

TEST_CASE("ConcurrentHashMap prepares retirement before publishing a mutation")
{
    CheckPublication<PolicyKind::ManualQuiesce>();
    CheckPublication<PolicyKind::LocalEpoch>();
    CheckPublication<PolicyKind::HazardPointers>();
}

TEST_CASE("ConcurrentHashMap propagates callback exceptions and releases guards")
{
    NGIN::Tests::FailureCountdown                                                  hashing, equality;
    auto                                                                           hash  = [&](int) { hashing.Hit(); return 0U; };
    auto                                                                           equal = [&](int a, int b) { equality.Hit(); return a == b; };
    NGIN::Containers::ConcurrentHashMap<int, int, decltype(hash), decltype(equal)> map(8, hash, equal);
    REQUIRE(map.Insert(1, 11));
    for (auto* controller: {&hashing, &equality})
    {
        controller->Arm(0);
        CHECK_THROWS_AS(map.Contains(1), std::runtime_error);
        CHECK_THROWS_AS(map.Get(1), std::runtime_error);
        CHECK_THROWS_AS(map.Remove(1), std::runtime_error);
        controller->Disable();
    }
    CHECK_THROWS_AS(map.Upsert(1, 10, [](int& v, int) { ++v; throw std::runtime_error("update"); }), std::runtime_error);
    CHECK(map.Get(1) == 11);
    CHECK(map.ActiveReaders() == 0);
    CHECK(map.Remove(1));
}

TEST_CASE("ConcurrentHashMap releases partially copied collision chains")
{
    using Tracked = NGIN::Tests::ThrowingValue;
    auto hash     = [](const Tracked&) { return 0U; };
    using Map     = NGIN::Containers::ConcurrentHashMap<Tracked, Tracked, decltype(hash)>;
    NGIN::Tests::LifetimeStatistics lifetime;
    NGIN::Tests::FailureCountdown   keys, values;
    {
        Map     map(64, hash);
        Tracked a(1, keys, lifetime), b(2, keys, lifetime);
        Tracked first(10, values, lifetime), second(20, values, lifetime);
        REQUIRE(map.Insert(a, first));
        REQUIRE(map.Insert(b, second));
        map.Quiesce();
        const auto live = lifetime.live;
        for (auto* controller: {&keys, &values})
        {
            for (std::size_t fail: {0U, 1U})
            {
                controller->Arm(fail);
                CHECK_THROWS_AS(map.InsertOrAssign(a, second), std::runtime_error);
                controller->Disable();
                CHECK(map.Size() == 2);
                CHECK(map.Get(a).Value() == 10);
                CHECK(map.Get(b).Value() == 20);
                CHECK(lifetime.live == live);
            }
        }
        CHECK(map.Remove(a));
    }
    CHECK(lifetime.live == 0);
}
