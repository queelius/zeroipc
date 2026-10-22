# ZeroIPC Shared Memory Format Specification v3.0

## Overview

ZeroIPC defines a binary format for data structures in shared memory that can be accessed from multiple processes and programming languages. This specification ensures binary compatibility between all implementations.

## Design Principles

1. **Minimal Metadata**: Store only what's necessary (name, offset, size)
2. **Language Agnostic**: No type information - users specify types
3. **Runtime Configurable**: Table size determined at creation time
4. **No Deletion**: Structures are never removed (simplifies design)
5. **Zero-Copy**: Data is accessed directly in shared memory

## Memory Layout

```
+----------------+
| Table Header   |
+----------------+
| Table Entries  |
+----------------+
| Structure 1    |
+----------------+
| Structure 2    |
+----------------+
| ...            |
+----------------+
```

## Table Format

### Table Header (32 bytes)

```c
struct TableHeader {
    uint32_t magic;         // 0x00: Magic number 0x5A49504D ('ZIPM')
    uint32_t version;       // 0x04: Format version (currently 3)
    uint32_t entry_count;   // 0x08: Number of active entries
    uint32_t max_entries;   // 0x0C: Maximum table entries (0 = implementation default)
    uint64_t memory_size;   // 0x10: Total size of shared memory segment
    uint64_t next_offset;   // 0x18: Next allocation offset
};
```

### Table Entry (48 bytes each)
```c
struct TableEntry {
    char     name[32];      // 0x00: Null-terminated name
    uint64_t offset;        // 0x20: Offset from start of shared memory
    uint64_t size;          // 0x28: Total allocated size in bytes
};
```

### Runtime Configuration

The number of table entries is determined when the shared memory is created. The table size is:
```
table_size = 32 + max_entries * 48
```

## Data Structure Formats

### Array Structure
```c
struct ArrayHeader {
    uint64_t capacity;      // 0x00: Number of elements
};
// Followed by: capacity * element_size bytes of data
```

### Queue Structure (Vyukov Bounded MPMC)
```c
struct QueueHeader {
    atomic_uint32_t head;       // 0x00: Head index (monotonically increasing)
    atomic_uint32_t tail;       // 0x04: Tail index (monotonically increasing)
    uint32_t capacity;          // 0x08: Number of slots (MUST be a power of two)
    uint32_t elem_size;         // 0x0C: Element size in bytes
};
// Followed by: capacity * elem_size bytes of data
// Followed by: padding to the next 8-byte boundary (format v2)
// Followed by: capacity * 4 bytes of per-slot sequence numbers (atomic_uint32_t)
// Sequence array offset (from header): 16 + align8(capacity * elem_size)
// Total size: 16 + align8(capacity * elem_size) + capacity * 4
```

**Capacity constraint (v2 amendment, 2026-07-10):** `capacity` MUST be a
power of two. The head/tail counters increase monotonically and wrap at
2^32; the slot mapping `counter % capacity` is only continuous across that
wraparound when capacity divides 2^32. Creators round any requested
capacity up to the next power of two and store the rounded value; readers
MUST reject a queue whose stored capacity is not a power of two (it was
written by a pre-amendment implementation and is unsafe near wraparound).
The Stack has no such constraint: its `top` field is a bounded index, not
a modular counter.

### Stack Structure (Treiber, Lock-free)
```c
struct StackHeader {
    atomic_uint64_t head;       // 0x00: Item list:      (tag << 32) | node index
    atomic_uint64_t free;       // 0x08: Free-node list: (tag << 32) | node index
    uint32_t capacity;          // 0x10: Number of nodes, in [1, 2^31 - 1]
    uint32_t elem_size;         // 0x14: Element size in bytes
    atomic_int32_t count;       // 0x18: Number of items (see below)
    uint32_t reserved;          // 0x1C: Zero
};
// Followed by: capacity * elem_size bytes of data (node i's payload at 32 + i * elem_size)
// Followed by: padding to the next 8-byte boundary
// Followed by: capacity * 4 bytes of links (atomic_uint32_t next[capacity])
// Link array offset (from header): 32 + align8(capacity * elem_size)
// Total size: 32 + align8(capacity * elem_size) + capacity * 4
```

Nodes are linked by index through `next`. `head` and `free` are Treiber
lists over the same nodes: `head` holds the items, top first; `free` holds
the unused nodes. The low 32 bits of a list word are the first node's index,
with `NIL = 0xFFFFFFFF` for an empty list; the high 32 bits are a tag that
every successful CAS on that word increments, so a node removed and
re-inserted between one peer's load and its CAS cannot pass for an
unchanged list (ABA). The tag wraps modulo 2^32.

**Initial state.** `next[i] = i + 1` for `i < capacity - 1`,
`next[capacity - 1] = NIL`, `head = NIL` (tag 0), `free = 0` (tag 0),
`count = 0`. The creator writes `free` last, with release ordering.

**Operations.** All implementations perform exactly these steps:

- *take(list)*: load the list word `w` (acquire); if its index is `NIL` the
  list is empty; otherwise read `next[index(w)]` and CAS the word from `w` to
  `(tag(w) + 1) << 32 | next[index(w)]` (acq_rel). Retry on failure.
- *give(list, n)*: load the list word `w`; store `next[n] = index(w)`; CAS
  the word from `w` to `(tag(w) + 1) << 32 | n` (release). Retry on failure.
- *push(v)*: `n = take(free)` (`NIL` means full); increment `count`; write
  `v` into node `n`'s payload; `give(head, n)`.
- *pop()*: `n = take(head)` (`NIL` means empty); copy node `n`'s payload;
  decrement `count`; `give(free, n)`.
- *top()*: load `head` (acquire); copy that node's payload; acquire fence;
  re-load `head`; if it is unchanged (tag included) the copy is valid,
  otherwise retry.

`count` is incremented before an item is linked and decremented after it is
unlinked, so it never undercounts; under concurrency it may include items
whose push or pop is in flight. Emptiness and fullness are read from the
list words, not from `count`.

**Crash behaviour.** No operation waits for another. A peer that dies
between its take and its give holds one node that is on neither list: the
stack loses that node's capacity (and, mid-pop, its item) and remains
consistent for every other peer.

### Map Structure (Lock-free open addressing)
```c
struct MapHeader {
    atomic_uint32_t size;       // 0x00: Number of OCCUPIED entries
    uint32_t capacity;          // 0x04: Number of slots (> 0)
    uint32_t key_size;          // 0x08: sizeof(K)
    uint32_t value_size;        // 0x0C: sizeof(V)
};
struct MapEntry {               // plain C struct, natural alignment
    atomic_uint32_t state;      // EMPTY(0) OCCUPIED(1) DELETED(2) INSERTING(3)
    K key;
    V value;
};
// Followed by: capacity * sizeof(MapEntry) bytes of entries
// Total size: 16 + capacity * stride
```

Entry offsets follow C struct rules (alignments of K and V at most 8):
`key_off = align(4, alignof K)`, `val_off = align(key_off + sizeof K, alignof V)`,
`stride = align(val_off + sizeof V, max(4, alignof K, alignof V))`. For example
`<int32,int32>` is 12 bytes (key at 4, value at 8) and `<int64,int64>` is 24
bytes (key at 8, value at 16).

**Hash and probing.** For integral keys,
`hash = (uint64)(key sign- or zero-extended to 64 bits) * 2654435761 mod 2^64`;
the home slot is `hash mod capacity` and the probe sequence is
`home, home+1, ... mod capacity` (linear probing, at most `capacity` slots).
Only integral keys are cross-language: implementations may hash other key
types differently (C++ uses `std::hash` over the key bytes, which is
implementation-defined).

**Slot lifecycle: a slot, once claimed, is bound to its key forever.**
```
EMPTY -> INSERTING -> OCCUPIED <-> DELETED
OCCUPIED -> INSERTING -> OCCUPIED       (value update)
DELETED  -> INSERTING -> OCCUPIED       (re-insert of the same key)
```
Only the first claim (`EMPTY -> INSERTING`) writes the key; a DELETED slot
keeps its key bytes. A slot returns to EMPTY only through `clear()`, which
requires quiescence (no concurrent operation in any process).

- `insert(k, v)`: probe from home. EMPTY: `k` is absent; CAS that slot
  `EMPTY -> INSERTING`, write key and value, increment size, store OCCUPIED
  (release); on CAS failure re-examine the same slot. INSERTING: wait
  (bounded, yielding) until it settles, since its key may be `k`; if the
  bound is exhausted, fail. OCCUPIED/DELETED with key `k`: CAS that state
  `-> INSERTING`, write the value (increment size if it was DELETED), store
  OCCUPIED; on CAS failure re-examine. Other key: next slot. Insert fails when
  the chain has no EMPTY slot and `k` has no slot.
- `erase(k)`: find `k`'s slot (waiting out INSERTING); CAS `OCCUPIED -> DELETED`.
- `find(k)`: DELETED with key `k`, or reaching EMPTY, means absent.

Invariant: each key occupies at most one slot. A fresh slot is claimed only
at the first EMPTY slot of the key's chain after every earlier slot was seen
settled with another key; earlier slots never become EMPTY again nor change
key, so the first-EMPTY index of a chain only moves forward. Since a slot's
key never changes, CAS operations matched by key are ABA-free.

**Trade-off.** Erase + re-insert of the same keys reuses their slots, but
every distinct key ever inserted keeps a slot until `clear()`: a workload
churning through ever-new keys eventually fills the table even when `size`
is small. A `find` copying the value can tear against a concurrent update of
the same key; it never returns another key's value.

**Open validation.** Readers reject a mismatched `key_size`/`value_size`,
`capacity == 0`, and a capacity whose layout exceeds the table entry's size.

### Set Structure (Lock-free open addressing)
```c
struct SetHeader {
    atomic_uint32_t size;       // 0x00: Number of OCCUPIED entries
    uint32_t capacity;          // 0x04: Number of slots (> 0)
    uint32_t elem_size;         // 0x08: sizeof(T)
    uint32_t reserved;          // 0x0C: 0
};
struct SetEntry {
    atomic_uint32_t state;      // same states as Map
    T value;
};
// Total size: 16 + capacity * stride
```
A Set is a Map with no value bytes (`val_off` = end of key, `sizeof V = 0`,
`stride = align(key_off + sizeof T, max(4, alignof T))`); the header's
`value_size` word is `reserved = 0`, which also distinguishes a Set from a Map.
Hash, probing, slot lifecycle, invariant and trade-off are identical; an
insert of a present element returns false.

### Semaphore Structure (Lock-free)
```c
struct SemaphoreHeader {
    atomic_int32_t count;       // 0x00: Current semaphore count
    atomic_int32_t waiting;     // 0x04: Number of waiting processes
    int32_t max_count;          // 0x08: Maximum count (0 = unbounded)
    int32_t _padding;           // 0x0C: Padding for alignment
};
// Total size: 16 bytes
```

**Semantics**:
- `count`: Non-negative integer representing available permits/resources
- `waiting`: Number of processes currently blocked on acquire()
- `max_count`: Maximum value for count (0 means unbounded)
- Operations:
  - `acquire()`: Atomically decrements count if > 0, otherwise blocks
  - `release()`: Atomically increments count, waking waiting processes
  - `try_acquire()`: Non-blocking acquire, returns immediately

**Usage**:
- Binary semaphore: `max_count = 1` (mutex behavior)
- Counting semaphore: `max_count = N` (resource pool of size N)
- Unbounded semaphore: `max_count = 0` (signal/event pattern)

### Barrier Structure (Lock-free)
```c
struct BarrierHeader {
    atomic_int32_t arrived;         // 0x00: Number of processes that have arrived
    atomic_int32_t generation;      // 0x04: Generation counter (for reusability)
    int32_t num_participants;       // 0x08: Total number of participants
    int32_t _padding;               // 0x0C: Padding for alignment
};
// Total size: 16 bytes
```

**Semantics**:
- `arrived`: Number of processes currently waiting at the barrier
- `generation`: Incremented each time all participants pass through (prevents early arrivals for next cycle from releasing current cycle)
- `num_participants`: Fixed number of processes that must arrive before barrier releases
- Operations:
  - `wait()`: Block until all participants have called wait(), then all are released simultaneously
  - `wait(timeout)`: Wait with timeout, returns true if barrier released, false if timeout

**Usage**:
- Synchronize N processes at a checkpoint
- All participants must reach barrier before any can proceed
- Barrier automatically resets after all participants pass through
- Example: Parallel algorithm phases - all workers must complete phase 1 before any start phase 2

**Algorithm**:
1. Process calls `wait()`
2. Atomically increment `arrived` counter
3. If `arrived < num_participants`: spin-wait checking if generation changed
4. If `arrived == num_participants`: increment generation, reset arrived to 0, all waiters proceed
5. Barrier is now ready for next cycle with new generation number

### Latch Structure (Lock-free)
```c
struct LatchHeader {
    atomic_int32_t count;       // 0x00: Current count (counts down to zero)
    int32_t initial_count;      // 0x04: Initial count value (immutable)
    int32_t _padding[2];        // 0x08: Padding for alignment
};
// Total size: 16 bytes
```

**Semantics**:
- `count`: Current countdown value, atomically decremented from initial_count to 0
- `initial_count`: The starting value, stored for reference (never changes)
- Operations:
  - `count_down(n=1)`: Atomically decrements count by n (saturates at 0)
  - `wait()`: Blocks until count reaches 0
  - `try_wait()`: Non-blocking check if count is 0
  - `wait(timeout)`: Wait with timeout, returns true if count reached 0

**Usage**:
- **One-time use**: Once count reaches 0, it stays at 0 (unlike Barrier which resets)
- **Countdown coordination**: Wait for N operations to complete before proceeding
- **Start gate**: Initialize with count=1, workers wait(), coordinator calls count_down() to release all
- **Completion detection**: Initialize with count=N, each worker calls count_down() when done, coordinator waits()
- Example: Launch N worker threads, each counts down when initialized, main thread waits for all to be ready

**Algorithm**:
1. Initialize with `count = initial_count`
2. Workers call `count_down()` to atomically decrement count (CAS loop, saturate at 0)
3. Waiters call `wait()` and spin-wait until count == 0
4. Once count reaches 0, all current and future waiters immediately proceed
5. Latch cannot be reset (one-time use)

**Difference from Barrier**:
- Latch: Counts down to 0 and stays there (one-time), any number of waiters
- Barrier: Cycles through generations (reusable), exactly N participants required

### Mutex Structure (Composite)

Mutex wraps a binary Semaphore with `max_count = 1`:

```c
// Stored at: name (as a Semaphore with max_count=1)
// Total size: 16 bytes (same as Semaphore)
```

**Semantics**:
- Binary semaphore with initial_count=1, max_count=1
- `lock()`: Acquires semaphore (decrements count from 1 to 0)
- `unlock()`: Releases semaphore (increments count from 0 to 1)
- `try_lock()`: Non-blocking lock attempt

**Usage**:
- Mutual exclusion for critical sections
- RAII-compatible with std::lock_guard

### Once Structure (Lock-free)
```c
struct OnceFlag {
    atomic_uint32_t state;      // 0x00: 0=pending, 1=executing, 2=done
};
// Total size: 4 bytes
```

**Semantics**:
- `state`: Atomic flag tracking initialization progress (3-state protocol)
  - `0` (PENDING): Callable has not been invoked yet
  - `1` (EXECUTING): One process is currently running the callable
  - `2` (DONE): Callable has completed successfully
- Operations:
  - `call(func)`: Execute func exactly once across all processes
  - `already_called()` / `is_called`: Check if state == 2
  - `reset_unsafe()`: Reset for testing (NOT thread-safe!)

**Usage**:
- One-time initialization across processes
- Lazy singleton initialization
- Similar to std::call_once

**Algorithm**:
1. Fast path: If state == 2 (DONE), return immediately
2. CAS(state, 0 → 1): If successful, execute func, then store state = 2
3. If CAS fails and state == 1: spin-wait until state == 2

### Event Structure (Lock-free)
```c
struct EventState {
    atomic_uint32_t signaled;   // 0x00: 0 = not signaled, 1 = signaled
    uint32_t mode;              // 0x04: 0 = AutoReset, 1 = ManualReset
    atomic_uint32_t waiting;    // 0x08: Number of waiting processes
};
// Stored at: name (12 bytes)
// Additional: Semaphore at name_sem (for blocking)
```

**Semantics**:
- `signaled`: Whether the event is currently signaled
- `mode`: EventMode enum (AutoReset = 0, ManualReset = 1)
- `waiting`: Number of processes blocked on wait()
- Operations:
  - `signal()`: Set signaled flag, wake waiters
  - `wait()`: Block until signaled
  - `reset()`: Clear signaled flag
  - `pulse()`: Signal + immediate reset

**Modes**:
- **AutoReset**: signal() wakes one waiter, auto-clears signaled flag
- **ManualReset**: signal() wakes all waiters, stays signaled until reset()

### RWLock Structure (Lock-free)
```c
struct RWLockState {
    atomic_int32_t readers;        // 0x00: Number of active readers
    atomic_int32_t writer_active;  // 0x04: 1 if writer active, 0 otherwise
};
// Stored at: name (8 bytes)
// Additional: Mutex at name_rmtx (reader coordination)
// Additional: Mutex at name_wmtx (writer exclusion)
```

**Semantics**:
- `readers`: Count of processes holding read lock
- `writer_active`: Flag indicating exclusive writer access
- Operations:
  - `reader_lock()`: Acquire shared read access
  - `reader_unlock()`: Release read access
  - `writer_lock()`: Acquire exclusive write access
  - `writer_unlock()`: Release write access

**Usage**:
- Read-heavy workloads where reads vastly outnumber writes
- Multiple concurrent readers OR one exclusive writer
- Writers have priority to prevent starvation

### Monitor Structure (Composite)

Monitor combines mutex + condition variable semantics:

```c
// Stored at: name (1 byte marker)
// Additional: Mutex at name_mtx (for lock/unlock)
// Additional: Semaphore at name_cond (for wait/notify)
// Additional: atomic_uint32_t at name_count (waiting count, 4 bytes)
```

**Semantics**:
- Mutex for lock/unlock
- Semaphore for condition wait/notify
- Waiting counter for notify_all
- Operations:
  - `lock()` / `unlock()`: Mutex operations
  - `wait(predicate)`: Atomically unlock mutex, wait for signal, re-lock
  - `notify_one()`: Wake one waiting process
  - `notify_all()`: Wake all waiting processes

**Usage**:
- Producer-consumer patterns
- Predicate-based waiting (spurious wakeup handling)
- Bounded buffer synchronization

### Signal Structure (Lock-free)
```c
template<typename T>
struct SignalState {
    atomic_uint64_t version;    // 0x00: Version number (increments on change)
    T value;                    // 0x08: The stored value
};
// Total size: 8 + sizeof(T) bytes
```

**Semantics**:
- `version`: Monotonically increasing version number
- `value`: The reactive value being stored
- Operations:
  - `get()`: Read current value
  - `set(value)`: Write new value, increment version
  - `update(func)`: Atomically apply func to current value
  - `version()`: Get current version number
  - `has_changed(last_version)`: Check if version changed
  - `wait_for_change(last_version)`: Block until version changes

**Usage**:
- Fine-grained reactivity (SolidJS/Preact style)
- Change detection across processes
- Publish-subscribe patterns with version tracking

**Type Constraints**:
- T must be trivially copyable
- Common types: int, double, fixed-size structs

## Alignment Requirements

- Each structure base is allocated on an 8-byte boundary; `next_offset` in the
  Table Header includes any padding needed for this.
- **Every section within a structure starts on an 8-byte boundary.** Headers are
  sized to a multiple of 8 (Stack/Set carry a trailing `reserved` uint32), and an
  atomic side-array that follows a data block is placed at
  `align8(header_size + elem_size * capacity)`, where
  `align8(n) = (n + 7) & ~7`. This guarantees that data elements and the
  `atomic_uint32_t` side-arrays (queue sequence numbers, stack links) are
  naturally aligned regardless of element size. This is required for correct
  atomic operations and to avoid undefined behavior on strict-alignment targets.
- **Element alignment is guaranteed up to 8 bytes only.** Element types whose
  alignment exceeds 8 (e.g. `alignas(16)`/`alignas(64)` SIMD or cache-line types)
  are not supported, because the allocator 8-aligns structure bases and the
  minimal metadata stores no per-type alignment. C++ enforces this with a
  `static_assert(alignof(T) <= 8)`.
- All implementations (C++, C, Go, Python) compute identical offsets with the
  same rule, so the layout stays binary-compatible across languages.

## Usage Contract

1. **Type Safety**: Users are responsible for using consistent types when accessing structures
2. **Element Size**: Users must know the element size when opening existing structures
3. **Structure Type**: Users must know whether a name refers to an array, queue, stack, etc.
4. **Naming**: Names are limited to 31 characters (plus null terminator)

## Example Memory Layout

```text
Offset   Size    Content
0x0000   32      Table Header (magic=0x5A49504D, version=3, entries=2, max=64, mem_size=0x10000, next=0x1000)
0x0020   48      Entry 0: name="sensor_data", offset=0x1000, size=0x2008
0x0050   48      Entry 1: name="event_queue", offset=0x3008, size=0x0410
...
0x1000   8       Array Header: capacity=1000
0x1008   4000    Array Data: 1000 * 4 bytes (float32)
0x3008   16      Queue Header: head=0, tail=0, capacity=128, elem_size=4
0x3018   512     Queue Data: 128 * 4 bytes (int32)
0x3218   512     Queue Sequences: 128 * 4 bytes (per-slot sequence numbers)
```

## Version History

- v3.0: the Stack becomes a Treiber stack (two tagged lists over a node
  array, see the Stack section). The v2 Stack reserved a slot by moving
  `top`, then waited on a per-slot state machine; a peer descheduled or
  dead between those steps could stall others or orphan items above `top`.
  The header grows from 16 to 32 bytes and the per-slot state array becomes
  a link array. Table format `version` is bumped from 2 to 3; v2 segments
  are rejected.
  Map and Set (sections added) keep their byte layout but change slot
  semantics: a slot, once claimed, is bound to its key forever, so a DELETED
  slot keeps its key and is never reused by another key (v2 writers did
  reuse it, which could duplicate keys or let an erase/update hit another
  key's entry). Probing is defined as `(hash mod capacity) + i`, equal to
  the v2 `(hash + i) mod capacity` except where `hash + i` overflowed 2^64.
  The Python Map/Set, previously not layout- or hash-compatible with C++,
  now follow this section.

- v2.0 amendment (2026-07-10): queue capacity MUST be a power of two, for
  correctness of the `counter % capacity` slot mapping across the 2^32
  head/tail counter wraparound. Creators round requested capacities up and
  store the rounded value; readers reject non-power-of-two queue capacities.
  Layout is unchanged, so the `version` field stays 2.
- v2.0: 8-byte section alignment. Every section within a structure (header, data
  array, atomic side-array) now starts on an 8-byte boundary. The Stack header
  gains a trailing `reserved` uint32 (12 to 16 bytes) so its data array is
  8-aligned, and queue sequence / stack state arrays are placed at
  `align8(header_size + elem_size * capacity)`. Element alignment is supported up
  to 8 bytes. Table format `version` is bumped from 1 to 2; v1 structures are not
  layout-compatible with v2 readers.
- v1.2: Updated Table Header to 32 bytes (added max_entries, memory_size; widened next_offset to uint64), Table Entry to 48 bytes (widened offset/size to uint64), Once to 3-state protocol (pending/executing/done)
- v1.1: Extended synchronization primitives (Mutex, Once, Event, RWLock, Monitor, Signal)
- v1.0: Initial release with minimal metadata design, runtime configurable table