# Containers

NGIN containers are allocator-aware Foundation types:

- `Vector<T, Allocator>` is contiguous owning storage
- `FlatHashMap<Key, Value, ...>` is the general non-concurrent hash table
- `ConcurrentHashMap<Key, Value, ...>` uses per-shard writer locks
  and explicit reader reclamation policies

Reserve capacity when the workload is known and treat iterator/reference
invalidation as part of each container's mutation contract.

`ConcurrentHashMap` offers `ManualQuiesce`, `LocalEpoch`, and `HazardPointers`.
Local epochs and hazard pointers register readers under a per-shard spin lock.
Readers traverse immutable chains without taking the writer lock. Manual mode
counts readers and defers reclamation until an externally synchronized
`Quiesce()`. Long reads can delay reclamation. Inspect `ActiveReaders()`,
`PendingRetired()` and `ReclaimedRetired()` after joining workers.

`ForEach` is weakly consistent across buckets and shards. References borrowed
by callbacks expire when the callback returns. Avoid reentering a writer from
its own update callback. Hash, comparison, value construction and allocation
failures propagate. A failed single-key change preserves the mapping, though
capacity may already have grown. Reserve and clear commit per shard. The
allocator also owns retirement records and must support concurrent use across
shards. Prevent new calls before destroying a map.

Allocator choice is explicit. See [Memory](Memory.md) for pool, debug, tracking,
fallback, and thread-safe allocator behavior.
