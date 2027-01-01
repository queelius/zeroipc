# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

**ZeroIPC** is a high-performance cross-language shared memory IPC library that enables zero-copy data sharing between processes. The project implements a binary format specification allowing different languages to share data structures through POSIX shared memory without serialization overhead.

## Architecture

### Parallel Language Implementations
- `cpp/` - Modern C++23 header-only template library (primary development focus)
- `go/` - Go 1.21+ implementation with generics and CLI tool
- `python/` - Pure Python implementation using mmap and numpy, with optional C FFI backend
- `c/` - Pure C99 implementation: static library `libzeroipc.a` plus shared library `libzeroipc_ffi.so` (FFI for Python)
- `interop/` - Cross-language integration tests (C++/Python/Go)
- `docs/` - MkDocs site sources (Single Machine Thesis, Design Philosophy)
- `.papermill/` - Paper project (state, prior art survey, outline)
- `SPECIFICATION.md` - Binary format all implementations must follow

### Core Design Principles
- **Minimal metadata**: Table stores only name, offset, and size (no type information)
- **Duck typing**: Users specify types at runtime (Python), compile time (C++), or via generics (Go)
- **Lock-free operations**: All concurrent structures use atomic CAS operations
- **No automatic memory management**: Users control layout, no defragmentation
- **Binary compatibility**: All languages read/write identical format

### Memory Layout
```
[Table Header][Table Entries][Structure 1][Structure 2]...[Structure N]
```

## Build Commands

### C++ (Primary development focus)
```bash
# Configure with CMake (requires C++23, GoogleTest auto-downloaded)
cmake -B build .

# Build everything
cmake --build build

# Run tests. Test registration is in cpp/CMakeLists.txt, not the top-level CMake
cd build/cpp && ctest --output-on-failure       # Default: fast + medium (~2 min)
cmake --build build --target test_fast          # Fast tests only (~30 sec)
cmake --build build --target test_default       # Same as default (fast + medium)
cmake --build build --target test_ci            # CI mode: all except stress (~10 min)
cmake --build build --target test_all           # Full suite including stress (~30 min)

# Run specific test categories using CTest labels (must be from build/cpp/)
cd build/cpp && ctest -L fast --output-on-failure       # FAST: <100ms, core functionality
cd build/cpp && ctest -L medium --output-on-failure     # MEDIUM: <5s, multi-threaded
cd build/cpp && ctest -L slow --output-on-failure       # SLOW: >5s, full sync tests
cd build/cpp && ctest -L stress --output-on-failure     # STRESS: >30s, exhaustive
cd build/cpp && ctest -L lockfree --output-on-failure   # All lock-free structure tests
cd build/cpp && ctest -L sync --output-on-failure       # All synchronization primitive tests

# Run specific test by name
cd build/cpp && ctest -R "queue_test" --output-on-failure
```

### C
```bash
cd c
make            # Build both libzeroipc.a (static) and libzeroipc_ffi.so (FFI shared)
make shared     # Build only libzeroipc_ffi.so
make test       # Run tests
make clean      # Clean artifacts
```

The shared library `libzeroipc_ffi.so` is a thin, stateless C11 atomics layer for Python's `_cffi.py` module. It compiles from `c/src/ffi.c` and `c/src/peer.c` plus the header-only `c/src/queue_algo.h` and `c/src/stack_algo.h` (the one copy of each algorithm, also used by `c/src/queue.c` and `c/src/stack.c`), with no dependencies beyond the C library. Self-contained by design so Python can use real cross-process atomics without the C library having any other linkage.

### Python
```bash
cd python
make install-dev  # Set up dev environment with all dependencies
make test         # Run tests
make test-cov     # Run with coverage report
make lint         # Run linting (ruff, mypy)
make format       # Format code (black, isort)
```

**C FFI backend.** Python's Queue and Stack run the C11 code in `libzeroipc_ffi.so` through ctypes. Without the library they raise `RuntimeError`: Python has no atomic operations on shared memory, and a structure shared with other processes would corrupt silently. Channel uses Queue, so it needs it too.

Library search order in `_cffi.py`:
1. `ZEROIPC_FFI_LIB` env var (set to `none` to disable, set to a path to use that library)
2. `python/zeroipc/libzeroipc_ffi.so` (bundled install)
3. `c/libzeroipc_ffi.so` (in-tree development)
4. System `find_library("zeroipc_ffi")`

Verify FFI is loaded: `python -c "from zeroipc import _cffi; print(_cffi.AVAILABLE)"`. The MPMC integration tests in `python/tests/test_cffi.py` use `multiprocessing` to spawn real producer/consumer processes and assert no lost or duplicated items.

### Go
```bash
cd go
go test ./zeroipc/...      # Run tests
go build -o zeroipc ./cmd/zeroipc  # Build CLI tool
go run ./cmd/interop       # Run Go cross-language interop
```

### Cross-Language Testing
```bash
cd interop
./test_interop.sh          # C++ writes, Python reads
./test_reverse_interop.sh  # Python writes, C++ reads
./test_go_cpp_interop.sh   # Go/C++ specific interop
python3 test_queue_interop.py  # Queue: all 16 pairs of C, C++, Go and Python, with killed processes
./test_data_types.sh       # Type matrix interop
```

(`test_three_way_interop.sh` was removed in v2.3.0 because it depended on the deleted C core API.)

### Documentation Site
```bash
mkdocs build               # Generate static site to ./site/
mkdocs serve               # Live preview at http://localhost:8000
mkdocs gh-deploy           # Push to GitHub Pages
```

The site is intentionally minimal: 3 pages (landing, Single Machine Thesis, Design Philosophy). Material theme with light/dark toggle. Source files live in `docs/`.

## Lock-Free Algorithms

Two primary algorithms are used across all four language implementations:

### Crash-tolerant bounded queue (Queue, format v3)

Messages live in nodes, and slots put the nodes in order. The steps are written down in SPECIFICATION.md and, as code, in `c/src/queue_algo.h` (shared by the C library and the FFI), `cpp/include/zeroipc/queue.h` and `go/zeroipc/queue.go`. Key invariants:

- push = claim a free node, copy the message in, mark it queued at turn `t`, link it into `slot[t % capacity]` with one CAS. pop = turn the front node from queued to taken with one CAS, copy out, free the node. Both copies happen while nobody else waits
- Whatever a process leaves undone (moving `head` or `tail`, emptying a slot), the next one finishes. All a dead process can leave behind is the node it held, which carries its peer number. A sender that finds no free node frees those whose peers are gone
- *Reclaim must look at the slot a second time after it knows the peer is dead.* Without that a delivered message can be lost
- A peer number is a random number whose byte the process has locked in the segment's file (`c/src/peer.c`, `cpp/include/zeroipc/detail/peer.h`, `go/zeroipc/peer_linux.go`). The lock is on a file description of its own, never the mapped one, and a forked child takes its own
- Turns wrap at 2^32 and are compared by signed difference. Capacity MUST be a power of two, or `turn % capacity` jumps at the wrap. Creators round up (`Queue(mem, name, 100)` gives `capacity() == 128`); open paths reject anything else
- Tests: `c/tests/test_queue_crash.c` stops a real process at every step; the other languages write the same states into shared memory; `interop/test_queue_interop.py` kills processes in every pair of languages

**Before changing a step, change the model and run it.** `model/Queue.tla` (TLA+, `model/run.sh`) checks the algorithm with killed and paused processes, `model/genmc/` checks the memory orders of `queue_algo.h` itself. The first draft of this algorithm lost a message, and only the model showed it.

### Treiber stack (Stack, format v3)

Two Treiber lists over one node array: `head` (items, top first) and `free` (unused nodes), each a 64-bit word packing `(tag << 32) | node_index`, with nodes linked by index through a `next[capacity]` u32 array (`NIL = 0xFFFFFFFF`). Reference: `cpp/include/zeroipc/stack.h`; the C library and the FFI share `c/src/stack_algo.h`. Key invariants:

- push = take a node from `free`, write the payload, give it to `head`; pop = take from `head`, copy, give to `free`. Each step is one CAS on one word, and every successful CAS increments that word's tag (ABA protection)
- No operation ever waits for another, so there are no spin bounds or timeouts: a peer that dies between take and give strands exactly one node (and, mid-pop, its item), and everyone else carries on. Deterministic ghost-node tests unlink a node directly in shared memory: `cpp/tests/test_crash_safety.cpp`, `test_crashed_peer` in `c/tests/test_queue_stack.c`, `go/zeroipc/crash_test.go`, `python/tests/test_crash_safety.py`
- `top()` is a seqlock-style read: copy the head node's payload, then confirm `head` (tag included) is unchanged
- `count` is incremented before linking and decremented after unlinking, so `size()` never undercounts; empty/full come from the list words
- `StackTest.MPMCConservesEveryItem` oversubscribes the CPUs with busy threads so workers get descheduled mid-operation; the v2 slot-state stack lost items there in 4 of 5 runs

- A node stranded by a dead peer stays lost until the segment is recreated. The queue's reclaiming does not carry over: a node on neither list has no record of who took it, and nothing that could tell a dead peer's node from one in use

When changing either algorithm, the change must be applied consistently in C (which Python uses too), C++ and Go.

### Slot-bound open addressing (Map, Set)

C++ (`cpp/include/zeroipc/detail/open_address_table.h`, shared by `map.h` and `set.h`) and Python (`python/zeroipc/_open_address.py`, shared by `map.py` and `set.py`) only; C and Go have no Map/Set. A slot, once claimed, is bound to its key forever:

- States `EMPTY -> INSERTING -> OCCUPIED <-> DELETED`; updates and re-inserts go `OCCUPIED/DELETED -> INSERTING -> OCCUPIED`. Only the first claim writes the key; DELETED keeps it. Only `clear()` (quiescent) returns slots to EMPTY
- Insert claims only the first EMPTY slot of the chain, after waiting out every INSERTING slot before it (bounded; on exhaustion insert fails rather than risk a duplicate). Invariant: each key occupies at most one slot, so key-matched CASes are ABA-free
- Trade-off: ever-new keys consume slots until `clear()`; erase + re-insert of the same key does not
- Layout is the natural C struct `{u32 state; K key; V value;}`; Set has no value bytes and header word 3 `reserved = 0`. Integral keys use `hash = key * 2654435761 mod 2^64`, home `hash % capacity`; only integral keys are cross-language
- Deterministic interleaving tests park a thread at a hook point: C++ via the `Hooks` template policy (`cpp/tests/slot_hooks.h`, no-op by default), Python by wrapping `_open_address._cas_u32`. Python's shared-memory atomics all go through the `_load_u32/_store_u32/_cas_u32/_add_u32` helpers in `_open_address.py` (thread-safe, not cross-process yet)

### Table / Memory Configuration

The C++ `Memory` class takes `max_entries` as a runtime parameter (default 64). Construct larger tables explicitly when tests need many structures:

```cpp
zeroipc::Memory mem("/test", size, /*max_entries=*/256);
```

The Table layout is fixed: 32-byte header (`magic`, `version`, `entry_count`, `max_entries`, `memory_size`, `next_offset`) followed by 48-byte entries (`name[32]`, `offset:u64`, `size:u64`).

## Data Structures

### Currently Implemented

**Traditional Data Structures:**
- `memory`: POSIX shared memory wrapper with reference counting
- `table`: Metadata registry for dynamic structure discovery
- `array<T>`: Fixed-size contiguous array with atomic operations
- `queue<T>`: Lock-free MPMC circular buffer using CAS
- `stack<T>`: Lock-free bounded Treiber stack (tagged free/item lists)
- `ring<T>`: High-performance ring buffer for streaming
- `map<K,V>`: Lock-free hash map with linear probing
- `set<T>`: Lock-free hash set for unique elements
- `pool<T>`: Object pool with free list management

**Synchronization Primitives:**
- `semaphore`: Cross-process counting/binary semaphore with wait/signal
- `barrier`: Multi-process synchronization barrier with generation counter
- `latch`: One-shot countdown synchronization primitive
- `mutex`: Binary semaphore wrapper for mutual exclusion
- `once`: One-time initialization primitive (call_once semantics)
- `event`: AutoReset/ManualReset event for thread signaling
- `monitor`: Condition variable + mutex for predicate-based waiting
- `rwlock`: Read-Write lock (multiple concurrent readers OR exclusive writer)
- `signal<T>`: Reactive signal with version tracking for change detection

**Codata & Computational Structures:**
- `future<T>`: Asynchronous computation results across processes
- `lazy<T>`: Deferred computations with automatic memoization
- `stream<T>`: Reactive data flows with FRP operators (map, filter, fold)
- `channel<T>`: CSP-style synchronous/buffered message passing

### Structure Creation Pattern

All languages can create and discover structures:

```cpp
// C++ creates
zeroipc::memory mem("/data", 10*1024*1024);
zeroipc::array<float> temps(mem, "temperatures", 1000);

// Python discovers and reads
mem = Memory("/data")
temps = Array(mem, "temperatures", dtype=np.float32)

// Go discovers and reads
mem, _ := zeroipc.OpenMemory("/data", 10*1024*1024)
temps, _ := zeroipc.OpenArray[float32](mem, "temperatures")
```

## Testing Approach

### Test Suite Optimization (v2.0)

**Performance:** 200x faster - reduced from 20+ minutes to <2 minutes for default suite

**Key Features:**
- Test categorization using `test_config.h` for parameterized timing constants
- CTest labels for selective test execution (FAST/MEDIUM/SLOW/STRESS)
- Custom CMake targets for convenient workflows
- Environment variables for test mode control (`ZEROIPC_TEST_MODE`)

### Test Categories

- **FAST** (<100ms): unit tests, no threading — run on every commit
- **MEDIUM** (<5s): multi-threaded, lock-free correctness — included in default suite
- **SLOW** (>5s): full sync validation — CI only
- **STRESS** (>30s): exhaustive, 32+ threads — manual only

### Test Frameworks
- GoogleTest for C++ (`cpp/tests/test_*.cpp`), 29 test files
- pytest for Python (`python/tests/test_*.py`), including `test_cffi.py` for the C FFI backend with multi-process MPMC tests
- `go test` for Go (`go/zeroipc/`)
- C unit tests (`c/tests/test_*.c`) via `make test`

### Test Isolation
Tests use unique shared memory names (often with PID) to avoid conflicts:
```cpp
std::string shm_name = "/test_" + std::to_string(getpid());
```

### test_config.h

Include `cpp/tests/test_config.h` and use `zeroipc::test::TestTiming::` constants for delays (`THREAD_START_DELAY`, `THREAD_SYNC_DELAY`), timeouts (`SHORT_TIMEOUT`, `MEDIUM_TIMEOUT`), and iterations (`FAST_ITERATIONS`, `STRESS_ITERATIONS`). Environment variables: `ZEROIPC_TEST_MODE=FAST|STRESS`, `CI=1` (3x timeout multiplier).

## Common Development Tasks

### Adding a New Data Structure
1. Define binary format in SPECIFICATION.md
2. Implement C++ version in `cpp/include/zeroipc/`
3. Add comprehensive tests in `cpp/tests/test_<structure>.cpp`
4. Implement Python version in `python/zeroipc/`
5. Add Python tests in `python/tests/`
6. Implement Go version in `go/zeroipc/`
7. Add Go tests in `go/zeroipc/`
8. Create cross-language interop tests in `interop/`

### Debugging Lock-Free Issues
1. Run `test_lockfree_comprehensive` with thread sanitizer
2. Check `test_aba_problem` for ABA vulnerabilities
3. Verify memory ordering in CAS loops
4. Use `test_stress` to reproduce race conditions

### Performance Profiling
```bash
cd build/cpp/benchmarks
./benchmark_queue
./benchmark_stack
./benchmark_array
```

These are hand-rolled `iostream` benchmarks, not Google Benchmark. They have no flag interface and run once per invocation. Wrap in a shell loop if you need repetitions.

## Key Gotchas

1. **Table Entry Limits**: Default 64 entries fills quickly in tests. Pass a larger `max_entries` to `Memory(name, size, max_entries=...)` (see Lock-Free Algorithms / Table Configuration above).

2. **String Names**: Limited to 31 characters (32 with null terminator). Longer names throw `std::invalid_argument`.

3. **Type Consistency**: No runtime type checking - users must ensure type agreement across languages.

4. **Memory Fences**: Lock-free operations require careful fence placement for visibility.

5. **Shared Memory Cleanup**: Failed tests may leave `/dev/shm/test_*` files. Clean with:
   ```bash
   rm -f /dev/shm/test_* /dev/shm/zeroipc_*
   ```

## Recent Changes

### Unreleased (format v3)
- **Queue survives killed and paused processes** (issue #2) in all four languages: new layout, peers, `model/`. Capacity 1 works. Python's Queue now needs `libzeroipc_ffi.so`. What the other structures do after a kill is listed in SPECIFICATION.md, "When a Process Is Killed".
- **C: `zeroipc_memory_create` refuses a name that exists** (NULL, `errno == EEXIST`). It used to overwrite a segment that another program might be using. C++, Go and Python still replace it: they unlink the old segment, and programs that have it open keep the old one.
- **Stack rewritten as a Treiber stack** in all four languages and the FFI (32-byte header, link array instead of slot states); table version 3, v2 segments rejected. The v2 stack could orphan items when a peer was descheduled between reserving `top` and claiming its slot.
- **Open paths validate layouts** in all languages: the table's stored `max_entries`/`memory_size` are authoritative and checked against the mapping; Queue/Stack capacities are checked against their table entry. Queue's signed slot diff fixed (UB at the 2^31 counter boundary).
- **Once** retries after a throwing initializer (the flag returns to pending); **Signal** holds its mutex via RAII; **Future** publishes the error message before the ERROR state.

### v2.4.0 (July 2026)
- **Format v2**: 8-byte section alignment (Stack/Set headers 12 to 16 bytes with reserved field; queue seq / stack state arrays at `align8(header + elem_size * capacity)`); table version 2, v1 segments rejected. Queue capacity MUST be a power of two (rounded up at create, rejected on open) so the Vyukov slot mapping survives the 2^32 counter wraparound.
- **Crash-safety**: all Stack slot-state spin loops bounded (MAX_SPINS=10000, yielding); bail-out undoes the top reservation and returns failure. Stack::top() TOCTOU race fixed via claim-restore peek. push/pop/top are best-effort under crashed peers.
- **Audit fixes**: RWLock reader/writer mutual-exclusion race (writer now sets writer_active under reader_mutex_); Map/Set two-phase insert (no duplicate keys via DELETED-slot reuse or concurrent same-key insert); Python Ring copy-then-publish order and byte-capacity header (C++ canonical); Python Pool node layout matches C++ struct Node; Python Monitor notify_one conditional release.
- **Go**: builds on every GOOS (Linux backend + windows/unsupported stubs, issue #1 help-wanted); module path fixed to github.com/queelius/zeroipc. GitHub Actions CI: ubuntu/windows/macos build matrix + Linux vet/test -race.
- **Known limitations** (documented in v2.4.0 release notes): Once/Lazy hang if the initializing peer crashes; RWLock has no timeout variants in C++; unbuffered Channel rendezvous is 1 sender + 1 receiver only; Map/Set find can tear multi-word values against a concurrent update (never another key's value); Map/Set slots stay bound to erased keys, so churn of ever-new keys fills the table until a quiescent `clear()`; Map/Set inserts fail (rather than risk a duplicate) while a crashed peer's INSERTING slot sits in the probe chain; only integral Map/Set keys are cross-language; pure-Python Map/Set/Pool/Ring atomics are not cross-process (FFI covers Queue/Stack only).

### v2.3.0 (April 2026)
- **C FFI backend for Python**: `c/src/ffi.c` plus `python/zeroipc/_cffi.py`. Python Queue and Stack delegate atomic operations to C11 via ctypes when `libzeroipc_ffi.so` is loaded. True cross-process MPMC. Pure-Python fallback (SPSC) when the .so is absent.
- **Cross-language concurrency fixes**: Vyukov queue and 4-state stack consistent across all four languages. Map insert uses `CAS(OCCUPIED -> INSERTING)` for exclusive update access. Future/Channel waiter-count CAS leak fixed.
- **C core API removed**: `c/src/core.c` (750 lines) deleted; standalone `queue.c`/`stack.c` are the single source. Avoids the parallel-implementation drift bug class.
- **Spec corrections**: Queue/Stack headers documented as `uint32_t` (matching all impls). Table header field renamed `reserved` to `max_entries`, all four languages now write the actual value.
- **Repo cleanup**: 18,000+ lines removed (bloated docs site, stale venue submissions, packaging files, tracked binaries). MkDocs site rebuilt minimally with thesis + design philosophy.

### Previous Releases
- **v2.2**: Full Go implementation with generics, CLI tool, cross-language interop. Critical lock-free fixes (queue head/tail, stack ABA).
- **v2.1**: Added Mutex, Once, Event, Monitor, RWLock, Signal<T> sync primitives (C++ and Python).
- **v2.0**: 200x test speedup, test categorization (FAST/MEDIUM/SLOW/STRESS), CLI feature parity for all 16 structures.
- **v1.0**: Minimal metadata design, lock-free foundations, initial sync primitives, codata structures.