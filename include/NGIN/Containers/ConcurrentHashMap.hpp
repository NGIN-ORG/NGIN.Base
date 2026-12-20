/// @file ConcurrentHashMap.hpp
/// @brief Sharded concurrent hash map with policy-pluggable reclamation.
#pragma once

#include <NGIN/Defines.hpp>
#include <NGIN/Memory/AllocatorConcept.hpp>
#include <NGIN/Memory/SystemAllocator.hpp>
#include <NGIN/Sync/SpinLock.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace NGIN::Containers
{
    enum class ReclamationPolicy : std::uint8_t
    {
        ManualQuiesce,
        HazardPointers,
        LocalEpoch,
    };
}// namespace NGIN::Containers

#include <NGIN/Containers/detail/ConcurrentHashMapDetail.hpp>

namespace NGIN::Containers
{

    /// @brief Sharded concurrent hash map with policy-specific reader reclamation.
    /// @details Readers do not take the writer lock. Automatic policies synchronize
    /// registration with a per-shard spin lock. Hash/equality exceptions propagate.
    /// Failed single-key changes preserve mappings but may increase capacity.
    /// Clear and Reserve commit one shard at a time. The allocator must support
    /// simultaneous use by writers on different shards.
    template<class Key,
             class Value,
             class Hash                          = std::hash<Key>,
             class Equal                         = std::equal_to<Key>,
             Memory::AllocatorConcept Allocator  = Memory::SystemAllocator,
             ReclamationPolicy        Policy     = ReclamationPolicy::LocalEpoch,
             std::size_t              ShardCount = 64>
    class ConcurrentHashMap
    {
        static_assert(ShardCount > 0, "ShardCount must be greater than zero.");

    public:
        using key_type       = Key;
        using mapped_type    = Value;
        using hash_type      = Hash;
        using key_equal      = Equal;
        using allocator_type = Allocator;
        using size_type      = std::size_t;
        using value_type     = std::pair<const Key, Value>;

        static constexpr double            kLoadFactor         = 0.75;
        static constexpr ReclamationPolicy kReclamationPolicy  = Policy;
        static constexpr size_type         kShardCount         = ShardCount;
        static constexpr size_type         kMinBucketsPerShard = 8;

        ConcurrentHashMap()
            : ConcurrentHashMap(64)
        {
        }

        explicit ConcurrentHashMap(size_type        initialCapacity,
                                   const Hash&      hash      = Hash {},
                                   const Equal&     equal     = Equal {},
                                   const Allocator& allocator = Allocator {})
            : m_hash(hash), m_equal(equal), m_allocator(allocator)
        {
            const size_type perShardCapacity = detail::CeilDivide(std::max<size_type>(initialCapacity, ShardCount), ShardCount);
            const size_type bucketCount      = BucketCountForElements(perShardCapacity);

            try
            {
                for (auto& shard: m_shards)
                {
                    shard.table.store(AllocateEmptyTable(bucketCount), std::memory_order_relaxed);
                    shard.bucketCount.store(bucketCount, std::memory_order_relaxed);
                }
            } catch (...)
            {
                // A failed constructor never enters the map destructor.
                for (auto& shard: m_shards)
                    DestroyTable(shard.table.load(std::memory_order_relaxed));
                throw;
            }
        }

        ConcurrentHashMap(const ConcurrentHashMap&)                    = delete;
        auto operator=(const ConcurrentHashMap&) -> ConcurrentHashMap& = delete;
        ConcurrentHashMap(ConcurrentHashMap&&)                         = delete;
        auto operator=(ConcurrentHashMap&&) -> ConcurrentHashMap&      = delete;

        ~ConcurrentHashMap()
        {
            for (auto& shard: m_shards)
            {
                std::lock_guard<Sync::SpinLock> lock(shard.writeLock);
                shard.reclaimer.Drain();

                Table* table = shard.table.exchange(nullptr, std::memory_order_acq_rel);
                shard.bucketCount.store(0, std::memory_order_release);
                shard.size = 0;

                if (table)
                {
                    DestroyTable(table);
                }
            }
        }

        [[nodiscard]] auto Size() const noexcept -> size_type
        {
            return m_size.load(std::memory_order_acquire);
        }

        [[nodiscard]] auto Empty() const noexcept -> bool
        {
            return Size() == 0;
        }

        [[nodiscard]] auto Capacity() const noexcept -> size_type
        {
            size_type capacity = 0;
            for (const auto& shard: m_shards)
            {
                capacity += shard.bucketCount.load(std::memory_order_acquire);
            }
            return capacity;
        }

        [[nodiscard]] auto LoadFactor() const noexcept -> double
        {
            const size_type capacity = Capacity();
            if (capacity == 0)
            {
                return 0.0;
            }
            return static_cast<double>(Size()) / static_cast<double>(capacity);
        }

        bool Insert(const Key& key, const Value& value)
        {
            return InsertOrAssignInternal(key, value);
        }

        bool Insert(const Key& key, Value&& value)
        {
            return InsertOrAssignInternal(key, std::move(value));
        }

        bool Insert(Key&& key, const Value& value)
        {
            return InsertOrAssignInternal(std::move(key), value);
        }

        bool Insert(Key&& key, Value&& value)
        {
            return InsertOrAssignInternal(std::move(key), std::move(value));
        }

        bool InsertOrAssign(const Key& key, const Value& value)
        {
            return InsertOrAssignInternal(key, value);
        }

        bool InsertOrAssign(const Key& key, Value&& value)
        {
            return InsertOrAssignInternal(key, std::move(value));
        }

        bool InsertOrAssign(Key&& key, const Value& value)
        {
            return InsertOrAssignInternal(std::move(key), value);
        }

        bool InsertOrAssign(Key&& key, Value&& value)
        {
            return InsertOrAssignInternal(std::move(key), std::move(value));
        }

        template<class Updater>
        bool Upsert(const Key& key, Value&& value, Updater&& updater)
        {
            return UpsertInternal(key, std::move(value), std::forward<Updater>(updater));
        }

        template<class Updater>
        bool Upsert(Key&& key, Value&& value, Updater&& updater)
        {
            return UpsertInternal(std::move(key), std::move(value), std::forward<Updater>(updater));
        }

        bool Remove(const Key& key)
        {
            const std::size_t               hash  = ComputeHash(key);
            Shard&                          shard = ShardForHash(hash);
            std::lock_guard<Sync::SpinLock> lock(shard.writeLock);

            Table* table = shard.table.load(std::memory_order_acquire);
            if (!table)
            {
                return false;
            }

            const size_type bucketIndex = BucketIndex(hash, table->bucketCount);
            Node* const     oldHead     = table->buckets[bucketIndex].load(std::memory_order_acquire);
            if (!FindNodeInChain(oldHead, key, hash))
            {
                return false;
            }

            Node* newHead = CloneChainWithoutKey(oldHead, key, hash);
            Publish(shard, table->buckets[bucketIndex], oldHead, newHead);

            --shard.size;
            m_size.fetch_sub(1, std::memory_order_acq_rel);
            shard.reclaimer.Poll();
            return true;
        }

        [[nodiscard]] bool Contains(const Key& key) const
        {
            const std::size_t  hash  = ComputeHash(key);
            const Shard&       shard = ShardForHash(hash);
            auto               guard = shard.reclaimer.Enter();
            const Table* const table = shard.reclaimer.Protect(shard.table, guard);
            return FindNodeInTable(shard, table, key, hash, guard) != nullptr;
        }

        auto Get(const Key& key) const -> Value
        {
            if (auto value = GetOptional(key); value.has_value())
            {
                return std::move(*value);
            }
            throw std::out_of_range("ConcurrentHashMap::Get - key not found");
        }

        bool TryGet(const Key& key, Value& outValue) const
        {
            const std::size_t  hash  = ComputeHash(key);
            const Shard&       shard = ShardForHash(hash);
            auto               guard = shard.reclaimer.Enter();
            const Table* const table = shard.reclaimer.Protect(shard.table, guard);
            if (const Node* node = FindNodeInTable(shard, table, key, hash, guard))
            {
                outValue = node->value;
                return true;
            }
            return false;
        }

        [[nodiscard]] auto GetOptional(const Key& key) const -> std::optional<Value>
        {
            const std::size_t  hash  = ComputeHash(key);
            const Shard&       shard = ShardForHash(hash);
            auto               guard = shard.reclaimer.Enter();
            const Table* const table = shard.reclaimer.Protect(shard.table, guard);
            if (const Node* node = FindNodeInTable(shard, table, key, hash, guard))
            {
                return node->value;
            }
            return std::nullopt;
        }

        void Clear()
        {
            for (auto& shard: m_shards)
            {
                std::lock_guard<Sync::SpinLock> lock(shard.writeLock);

                Table* const current = shard.table.load(std::memory_order_acquire);
                if (!current)
                {
                    continue;
                }

                Table* replacement = AllocateEmptyTable(current->bucketCount);
                Publish(shard, shard.table, current, replacement);
                shard.bucketCount.store(replacement->bucketCount, std::memory_order_release);

                if (shard.size != 0)
                {
                    m_size.fetch_sub(shard.size, std::memory_order_acq_rel);
                    shard.size = 0;
                }

                shard.reclaimer.Poll();
            }
        }

        void Reserve(size_type desiredCapacity)
        {
            const size_type perShardCapacity = detail::CeilDivide(std::max<size_type>(desiredCapacity, ShardCount), ShardCount);
            for (auto& shard: m_shards)
            {
                std::lock_guard<Sync::SpinLock> lock(shard.writeLock);
                EnsureShardCapacity(shard, perShardCapacity);
                shard.reclaimer.Poll();
            }
        }

        template<class Callback>
        void ForEach(Callback&& callback) const
        {
            for (const auto& shard: m_shards)
            {
                auto               guard = shard.reclaimer.Enter();
                const Table* const table = shard.reclaimer.Protect(shard.table, guard);
                if (!table)
                {
                    continue;
                }

                for (size_type bucketIndex = 0; bucketIndex < table->bucketCount; ++bucketIndex)
                {
                    const Node* node = shard.reclaimer.Protect(table->buckets[bucketIndex], guard);
                    while (node)
                    {
                        callback(node->key, node->value);
                        node = node->next;
                    }
                }
            }
        }

        template<class Callback>
        /// @brief Visits entries through independently protected shard views.
        /// @details Concurrent writes may be reflected differently from one shard to the next;
        ///          this operation does not produce a point-in-time snapshot.
        void WeaklyConsistentForEach(Callback&& callback) const
        {
            ForEach(std::forward<Callback>(callback));
        }

        void Quiesce() noexcept
        {
            for (auto& shard: m_shards)
            {
                std::lock_guard<Sync::SpinLock> lock(shard.writeLock);
                shard.reclaimer.Quiesce();
            }
        }

        /// @brief Number of retired reclamation records awaiting a safe point.
        [[nodiscard]] auto PendingRetired() const noexcept -> size_type
        {
            size_type pending = 0;
            for (const auto& shard: m_shards)
                pending += shard.reclaimer.PendingRetired();
            return pending;
        }

        /// @brief Number of reclamation records destroyed by this map's domains.
        [[nodiscard]] auto ReclaimedRetired() const noexcept -> size_type
        {
            size_type reclaimed = 0;
            for (const auto& shard: m_shards)
                reclaimed += shard.reclaimer.ReclaimedRetired();
            return reclaimed;
        }

        /// @brief Number of active reader registrations across all shards.
        [[nodiscard]] auto ActiveReaders() const noexcept -> size_type
        {
            size_type readers = 0;
            for (const auto& shard: m_shards)
                readers += shard.reclaimer.ActiveReaders();
            return readers;
        }

    private:
        using Node      = detail::ConcurrentHashMapNode<Key, Value>;
        using Table     = detail::ConcurrentHashMapTable<Node>;
        using Reclaimer = detail::ConcurrentHashMapReclaimer<Policy>;

        struct alignas(64) Shard
        {
            mutable Sync::SpinLock writeLock {};
            std::atomic<Table*>    table {nullptr};
            std::atomic<size_type> bucketCount {0};
            Reclaimer              reclaimer {};
            size_type              size {0};
        };

        template<class K>
        [[nodiscard]] auto ComputeHash(const K& key) const -> std::size_t
        {
            return static_cast<std::size_t>(std::invoke(m_hash, key));
        }

        [[nodiscard]] auto FindNodeInChain(const Node* head, const Key& key, const std::size_t hash) const -> const Node*
        {
            const Node* current = head;
            while (current)
            {
                if (current->hash == hash && m_equal(current->key, key))
                {
                    return current;
                }
                current = current->next;
            }
            return nullptr;
        }

        template<class Guard>
        [[nodiscard]] auto FindNodeInTable(
                const Shard&      shard,
                const Table*      table,
                const Key&        key,
                const std::size_t hash,
                Guard&            guard) const -> const Node*
        {
            if (!table || table->bucketCount == 0)
            {
                return nullptr;
            }

            const size_type bucketIndex = BucketIndex(hash, table->bucketCount);
            const Node*     head        = shard.reclaimer.Protect(table->buckets[bucketIndex], guard);
            return FindNodeInChain(head, key, hash);
        }

        [[nodiscard]] auto ShardIndex(const std::size_t hash) const noexcept -> size_type
        {
            if constexpr (detail::IsPowerOfTwoShardCount(ShardCount))
            {
                return hash & (ShardCount - 1);
            }
            else
            {
                return hash % ShardCount;
            }
        }

        [[nodiscard]] auto ShardForHash(const std::size_t hash) noexcept -> Shard&
        {
            return m_shards[ShardIndex(hash)];
        }

        [[nodiscard]] auto ShardForHash(const std::size_t hash) const noexcept -> const Shard&
        {
            return m_shards[ShardIndex(hash)];
        }

        [[nodiscard]] static auto BucketIndex(const std::size_t hash, const size_type bucketCount) noexcept -> size_type
        {
            return hash & (bucketCount - 1);
        }

        [[nodiscard]] static auto BucketCountForElements(size_type desiredElements) -> size_type
        {
            constexpr auto maxBuckets = std::bit_floor((std::numeric_limits<size_type>::max)() / sizeof(typename Table::Bucket));
            if (desiredElements > maxBuckets / 4 * 3)
                throw std::length_error("ConcurrentHashMap capacity exceeds addressable storage");
            const auto required = desiredElements + detail::CeilDivide(desiredElements, 3);
            return std::bit_ceil(std::max(kMinBucketsPerShard, required));
        }

        [[nodiscard]] auto AllocateBytes(const size_type bytes, const size_type alignment) -> void*
        {
            void* memory = m_allocator.Allocate(bytes, alignment);
            if (!memory)
            {
                throw std::bad_alloc();
            }
            return memory;
        }

        template<class T, class... Args>
        [[nodiscard]] auto AllocateObject(Args&&... args) -> T*
        {
            void* memory = AllocateBytes(sizeof(T), alignof(T));
            try
            {
                return ::new (memory) T(std::forward<Args>(args)...);
            } catch (...)
            {
                m_allocator.Deallocate(memory, sizeof(T), alignof(T));
                throw;
            }
        }

        template<class T>
        void DestroyObject(T* object) noexcept
        {
            if (!object)
            {
                return;
            }
            object->~T();
            m_allocator.Deallocate(object, sizeof(T), alignof(T));
        }

        [[nodiscard]] auto AllocateBuckets(const size_type bucketCount) -> typename Table::Bucket*
        {
            using Bucket = typename Table::Bucket;

            auto* buckets = static_cast<Bucket*>(
                    AllocateBytes(sizeof(Bucket) * bucketCount, alignof(Bucket)));
            size_type initialized = 0;
            try
            {
                for (; initialized < bucketCount; ++initialized)
                {
                    ::new (static_cast<void*>(buckets + initialized)) Bucket(nullptr);
                }
            } catch (...)
            {
                for (size_type i = 0; i < initialized; ++i)
                {
                    buckets[i].~Bucket();
                }
                m_allocator.Deallocate(buckets, sizeof(Bucket) * bucketCount, alignof(Bucket));
                throw;
            }

            return buckets;
        }

        void DestroyBuckets(typename Table::Bucket* buckets, const size_type bucketCount) noexcept
        {
            if (!buckets)
            {
                return;
            }

            using Bucket = typename Table::Bucket;
            for (size_type i = 0; i < bucketCount; ++i)
            {
                buckets[i].~Bucket();
            }
            m_allocator.Deallocate(buckets, sizeof(Bucket) * bucketCount, alignof(Bucket));
        }

        [[nodiscard]] auto AllocateEmptyTable(const size_type bucketCount) -> Table*
        {
            auto* table        = AllocateObject<Table>();
            table->bucketCount = bucketCount;
            try
            {
                table->buckets = AllocateBuckets(bucketCount);
            } catch (...)
            {
                DestroyObject(table);
                throw;
            }
            return table;
        }

        template<class K, class V>
        [[nodiscard]] auto AllocateNode(const std::size_t hash, Node* next, K&& key, V&& value) -> Node*
        {
            return AllocateObject<Node>(hash, next, std::forward<K>(key), std::forward<V>(value));
        }

        void DestroyChain(Node* head) noexcept
        {
            while (head)
            {
                Node* next = head->next;
                DestroyObject(head);
                head = next;
            }
        }

        void DestroyTable(Table* table) noexcept
        {
            if (!table)
            {
                return;
            }

            for (size_type bucketIndex = 0; bucketIndex < table->bucketCount; ++bucketIndex)
            {
                DestroyChain(table->buckets[bucketIndex].load(std::memory_order_relaxed));
            }

            DestroyBuckets(table->buckets, table->bucketCount);
            DestroyObject(table);
        }

        using RetiredRecord = detail::ConcurrentHashMapRetiredRecord;

        template<class T>
        void DestroyRetired(T* object) noexcept
        {
            if constexpr (std::is_same_v<T, Table>)
                DestroyTable(object);
            else
                DestroyChain(object);
        }

        // All writers hold the shard lock. After the pointer changes, neither
        // retirement nor size accounting may allocate or call user code.
        template<class T>
        void Publish(Shard& shard, std::atomic<T*>& slot, T* previous, T* replacement)
        {
            RetiredRecord* record = nullptr;
            if (previous)
            {
                try
                {
                    record = AllocateObject<RetiredRecord>();
                } catch (...)
                {
                    DestroyRetired(replacement);
                    throw;
                }
                record->object  = previous;
                record->context = this;
                record->deleter = [](RetiredRecord* retired) noexcept {
                    auto* owner = static_cast<ConcurrentHashMap*>(retired->context);
                    owner->DestroyRetired(static_cast<T*>(retired->object));
                    owner->DestroyObject(retired);
                };
            }
            // Pair removal with the hazard reader's publish-and-recheck sequence.
            constexpr auto order = Policy == ReclamationPolicy::HazardPointers
                                           ? std::memory_order_seq_cst
                                           : std::memory_order_release;
            slot.store(replacement, order);
            if (record)
                shard.reclaimer.Retire(record);
        }

        [[nodiscard]] auto CloneChain(const Node* head) -> Node*
        {
            std::vector<const Node*> nodes;
            for (const Node* current = head; current; current = current->next)
            {
                nodes.push_back(current);
            }

            Node* newHead = nullptr;
            try
            {
                for (auto it = nodes.rbegin(); it != nodes.rend(); ++it)
                {
                    const Node* source = *it;
                    newHead            = AllocateNode(source->hash, newHead, source->key, source->value);
                }
            } catch (...)
            {
                DestroyChain(newHead);
                throw;
            }

            return newHead;
        }

        template<class NewValueFactory>
        [[nodiscard]] auto CloneChainReplacingValue(const Node*       head,
                                                    const Key&        key,
                                                    const std::size_t hash,
                                                    NewValueFactory&& factory) -> Node*
        {
            std::vector<const Node*> nodes;
            for (const Node* current = head; current; current = current->next)
            {
                nodes.push_back(current);
            }

            Node* newHead = nullptr;
            try
            {
                for (auto it = nodes.rbegin(); it != nodes.rend(); ++it)
                {
                    const Node* source = *it;
                    if (source->hash == hash && m_equal(source->key, key))
                    {
                        auto value = std::invoke(factory, source->value);
                        newHead    = AllocateNode(source->hash, newHead, source->key, std::move(value));
                    }
                    else
                    {
                        newHead = AllocateNode(source->hash, newHead, source->key, source->value);
                    }
                }
            } catch (...)
            {
                DestroyChain(newHead);
                throw;
            }

            return newHead;
        }

        [[nodiscard]] auto CloneChainWithoutKey(const Node* head, const Key& key, const std::size_t hash) -> Node*
        {
            std::vector<const Node*> nodes;
            for (const Node* current = head; current; current = current->next)
            {
                nodes.push_back(current);
            }

            Node* newHead = nullptr;
            try
            {
                for (auto it = nodes.rbegin(); it != nodes.rend(); ++it)
                {
                    const Node* source = *it;
                    if (source->hash == hash && m_equal(source->key, key))
                    {
                        continue;
                    }
                    newHead = AllocateNode(source->hash, newHead, source->key, source->value);
                }
            } catch (...)
            {
                DestroyChain(newHead);
                throw;
            }

            return newHead;
        }

        template<class K, class V>
        [[nodiscard]] auto CloneChainWithPrepended(const Node* head, const std::size_t hash, K&& key, V&& value) -> Node*
        {
            Node* cloned = CloneChain(head);
            try
            {
                return AllocateNode(hash, cloned, std::forward<K>(key), std::forward<V>(value));
            } catch (...)
            {
                DestroyChain(cloned);
                throw;
            }
        }

        [[nodiscard]] auto ResizeTable(const Table* current, const size_type desiredElements) -> Table*
        {
            const size_type newBucketCount = BucketCountForElements(desiredElements);
            if (current && current->bucketCount >= newBucketCount)
            {
                return nullptr;
            }

            Table* replacement = AllocateEmptyTable(newBucketCount);
            try
            {
                if (current)
                {
                    for (size_type bucketIndex = 0; bucketIndex < current->bucketCount; ++bucketIndex)
                    {
                        for (const Node* node = current->buckets[bucketIndex].load(std::memory_order_relaxed);
                             node;
                             node = node->next)
                        {
                            const size_type targetIndex =
                                    BucketIndex(node->hash, replacement->bucketCount);
                            Node* head = replacement->buckets[targetIndex].load(std::memory_order_relaxed);
                            Node* copy = AllocateNode(node->hash, head, node->key, node->value);
                            replacement->buckets[targetIndex].store(copy, std::memory_order_relaxed);
                        }
                    }
                }
            } catch (...)
            {
                DestroyTable(replacement);
                throw;
            }

            return replacement;
        }

        void EnsureShardCapacity(Shard& shard, const size_type desiredElements)
        {
            Table* current = shard.table.load(std::memory_order_acquire);
            Table* resized = ResizeTable(current, desiredElements);
            if (!resized)
            {
                return;
            }

            Publish(shard, shard.table, current, resized);
            shard.bucketCount.store(resized->bucketCount, std::memory_order_release);
        }

        template<class K, class V>
        bool InsertOrAssignInternal(K&& key, V&& value)
        {
            const std::size_t               hash  = ComputeHash(key);
            Shard&                          shard = ShardForHash(hash);
            std::lock_guard<Sync::SpinLock> lock(shard.writeLock);

            EnsureShardCapacity(shard, shard.size + 1);

            Table* const    table       = shard.table.load(std::memory_order_acquire);
            const size_type bucketIndex = BucketIndex(hash, table->bucketCount);
            Node* const     oldHead     = table->buckets[bucketIndex].load(std::memory_order_acquire);

            bool  inserted = FindNodeInChain(oldHead, key, hash) == nullptr;
            Node* newHead  = nullptr;
            if (inserted)
            {
                newHead = CloneChainWithPrepended(oldHead, hash, std::forward<K>(key), std::forward<V>(value));
            }
            else
            {
                auto replaceFactory = [&value](const Value&) -> Value {
                    return Value(std::forward<V>(value));
                };
                newHead = CloneChainReplacingValue(oldHead, key, hash, replaceFactory);
            }

            Publish(shard, table->buckets[bucketIndex], oldHead, newHead);

            if (inserted)
            {
                ++shard.size;
                m_size.fetch_add(1, std::memory_order_acq_rel);
            }

            shard.reclaimer.Poll();
            return inserted;
        }

        template<class K, class V, class Updater>
        bool UpsertInternal(K&& key, V&& value, Updater&& updater)
        {
            const std::size_t               hash  = ComputeHash(key);
            Shard&                          shard = ShardForHash(hash);
            std::lock_guard<Sync::SpinLock> lock(shard.writeLock);

            EnsureShardCapacity(shard, shard.size + 1);

            Table* const    table       = shard.table.load(std::memory_order_acquire);
            const size_type bucketIndex = BucketIndex(hash, table->bucketCount);
            Node* const     oldHead     = table->buckets[bucketIndex].load(std::memory_order_acquire);

            const bool inserted = FindNodeInChain(oldHead, key, hash) == nullptr;
            Node*      newHead  = nullptr;
            if (inserted)
            {
                newHead = CloneChainWithPrepended(oldHead, hash, std::forward<K>(key), std::forward<V>(value));
            }
            else
            {
                auto replaceFactory = [&value, &updater](const Value& current) -> Value {
                    Value next = current;
                    std::invoke(updater, next, std::forward<V>(value));
                    return next;
                };
                newHead = CloneChainReplacingValue(oldHead, key, hash, replaceFactory);
            }

            Publish(shard, table->buckets[bucketIndex], oldHead, newHead);
            if (inserted)
            {
                ++shard.size;
                m_size.fetch_add(1, std::memory_order_acq_rel);
            }
            shard.reclaimer.Poll();
            return inserted;
        }

        std::atomic<size_type> m_size {0};
        alignas(64) Shard m_shards[ShardCount] {};
        NGIN_NO_UNIQUE_ADDRESS Hash      m_hash {};
        NGIN_NO_UNIQUE_ADDRESS Equal     m_equal {};
        NGIN_NO_UNIQUE_ADDRESS Allocator m_allocator {};
    };
}// namespace NGIN::Containers
