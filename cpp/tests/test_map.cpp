#include <gtest/gtest.h>
#include <zeroipc/memory.h>
#include <zeroipc/map.h>
#include "slot_hooks.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <map>
#include <random>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace zeroipc;
using zeroipc::detail::SlotHook;
using zeroipc::test::Gate;
using zeroipc::test::GateHooks;
using zeroipc::test::t_gate;

class MapTest : public ::testing::Test {
protected:
    void SetUp() override {
        shm_name_ = "/test_map_" + std::to_string(getpid()) + "_" +
                    std::to_string(test_counter_++);
    }

    void TearDown() override { Memory::unlink(shm_name_); }

    // Raw view of a map's slot array, for invariant checks and for
    // simulating crashed peers by poking slot states.
    template<typename M>
    static typename M::Entry* entries(Memory& mem, const char* name) {
        size_t offset = 0, size = 0;
        if (!mem.find(name, offset, size)) return nullptr;
        return reinterpret_cast<typename M::Entry*>(
            static_cast<char*>(mem.base()) + offset + sizeof(typename M::Header));
    }

    // Number of slots holding `key` in the given states.
    template<typename M, typename K>
    static int slots_with(Memory& mem, const char* name, size_t cap, K key,
                          bool include_deleted) {
        auto* e = entries<M>(mem, name);
        int n = 0;
        for (size_t i = 0; i < cap; ++i) {
            uint32_t s = e[i].state.load();
            bool counted = s == M::OCCUPIED || (include_deleted && s == M::DELETED);
            if (counted && e[i].key == key) ++n;
        }
        return n;
    }

    std::string shm_name_;
    static int test_counter_;
};

int MapTest::test_counter_ = 0;

using HookedMap = Map<int, int, GateHooks>;

// ---------------------------------------------------------------------------
// Basic behaviour (moved from test_new_structures.cpp)
// ---------------------------------------------------------------------------

TEST_F(MapTest, BasicOperations) {
    Memory mem(shm_name_, 1024 * 1024);
    Map<int, double> map(mem, "test_map", 100);

    EXPECT_TRUE(map.insert(42, 3.14));
    EXPECT_TRUE(map.insert(10, 2.71));

    auto val = map.find(42);
    ASSERT_TRUE(val.has_value());
    EXPECT_DOUBLE_EQ(*val, 3.14);

    EXPECT_TRUE(map.contains(42));
    EXPECT_FALSE(map.contains(999));

    // Update
    EXPECT_TRUE(map.insert(42, 6.28));
    val = map.find(42);
    ASSERT_TRUE(val.has_value());
    EXPECT_DOUBLE_EQ(*val, 6.28);

    EXPECT_EQ(map.size(), 2);

    EXPECT_TRUE(map.erase(10));
    EXPECT_FALSE(map.contains(10));
    EXPECT_EQ(map.size(), 1);
}

TEST_F(MapTest, OpenExisting) {
    Memory mem(shm_name_, 1024 * 1024);
    {
        Map<int, int> map1(mem, "shared_map", 50);
        ASSERT_TRUE(map1.insert(1, 100));
        ASSERT_TRUE(map1.insert(2, 200));
    }

    Map<int, int> map2(mem, "shared_map");
    EXPECT_EQ(map2.size(), 2);

    auto val = map2.find(1);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 100);
}

TEST_F(MapTest, OpenRejectsTypeSizeMismatch) {
    Memory mem(shm_name_, 1024 * 1024);
    Map<int32_t, int32_t> map(mem, "m", 8);
    EXPECT_THROW((Map<int64_t, int32_t>(mem, "m")), std::runtime_error);
    EXPECT_THROW((Map<int32_t, int64_t>(mem, "m")), std::runtime_error);
}

TEST_F(MapTest, OpenRejectsCorruptCapacity) {
    using M = Map<int32_t, int32_t>;
    Memory mem(shm_name_, 1024 * 1024);
    M map(mem, "m", 8);
    size_t offset = 0, size = 0;
    ASSERT_TRUE(mem.find("m", offset, size));
    auto* hdr = reinterpret_cast<M::Header*>(static_cast<char*>(mem.base()) + offset);

    hdr->capacity = 0;
    EXPECT_THROW((M(mem, "m")), std::runtime_error);
    hdr->capacity = 9;  // one slot more than was reserved
    EXPECT_THROW((M(mem, "m")), std::runtime_error);
    hdr->capacity = 8;
    EXPECT_NO_THROW((M(mem, "m")));
}

// Regression: insert must scan the whole probe chain before claiming a
// slot. With capacity 8, keys 1 and 9 share a home slot, so (insert 1,
// insert 9, erase 1, re-insert 9) must update 9 in place.
TEST_F(MapTest, NoDuplicateAfterErasedPredecessor) {
    Memory mem(shm_name_, 1024 * 1024);
    Map<int, int> map(mem, "dup_map", 8);

    ASSERT_TRUE(map.insert(1, 100));   // home slot
    ASSERT_TRUE(map.insert(9, 200));   // collides, displaced past key 1
    ASSERT_TRUE(map.erase(1));         // leaves a DELETED slot in 9's chain

    ASSERT_TRUE(map.insert(9, 300));   // must UPDATE, not claim the hole
    EXPECT_EQ(map.size(), 1u);

    auto v = map.find(9);
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, 300);

    ASSERT_TRUE(map.erase(9));
    EXPECT_FALSE(map.find(9).has_value()) << "stale duplicate entry survived erase";
    EXPECT_FALSE(map.erase(9));
    EXPECT_EQ(map.size(), 0u);
}

// ---------------------------------------------------------------------------
// Slot-bound-to-key semantics
// ---------------------------------------------------------------------------

// Erase + re-insert of the same key revives the key's own slot, so churn
// of a fixed key set never consumes the table.
TEST_F(MapTest, SameKeyChurnDoesNotFillTable) {
    constexpr size_t cap = 8;
    Memory mem(shm_name_, 1024 * 1024);
    Map<int, int> map(mem, "churn", cap);

    for (int k = 0; k < 4; ++k) ASSERT_TRUE(map.insert(k, k));

    for (size_t round = 0; round < 10 * cap; ++round) {
        for (int k = 0; k < 4; ++k) {
            ASSERT_TRUE(map.erase(k)) << "round " << round << " key " << k;
            ASSERT_TRUE(map.insert(k, static_cast<int>(round)))
                << "round " << round << " key " << k;
        }
    }
    EXPECT_EQ(map.size(), 4u);

    // The other half of the table is still EMPTY and claimable.
    for (int k = 100; k < 104; ++k) EXPECT_TRUE(map.insert(k, k)) << k;
    EXPECT_EQ(map.size(), 8u);
    for (int k = 0; k < 4; ++k) {
        ASSERT_TRUE(map.find(k).has_value());
        EXPECT_EQ(*map.find(k), static_cast<int>(10 * cap - 1));
    }
}

// The documented trade-off: churn of ever-new keys consumes slots (each
// key keeps its slot after erase) until clear().
TEST_F(MapTest, NewKeyChurnConsumesSlotsUntilClear) {
    Memory mem(shm_name_, 1024 * 1024);
    Map<int, int> map(mem, "fresh", 4);

    for (int k = 0; k < 4; ++k) {
        ASSERT_TRUE(map.insert(k, k));
        ASSERT_TRUE(map.erase(k));
    }
    EXPECT_EQ(map.size(), 0u);
    EXPECT_FALSE(map.insert(4, 4)) << "every slot is bound to an erased key";

    // An erased key can still come back into its own slot.
    EXPECT_TRUE(map.insert(2, 22));
    EXPECT_EQ(*map.find(2), 22);

    map.clear();  // quiescent: unbinds every slot
    EXPECT_EQ(map.size(), 0u);
    EXPECT_FALSE(map.contains(2));
    for (int k = 10; k < 14; ++k) EXPECT_TRUE(map.insert(k, k));
}

TEST_F(MapTest, ErasedSlotKeepsItsKey) {
    Memory mem(shm_name_, 1024 * 1024);
    Map<int, int> map(mem, "bound", 4);

    ASSERT_TRUE(map.insert(4, 40));
    ASSERT_TRUE(map.erase(4));
    EXPECT_EQ((slots_with<Map<int, int>>(mem, "bound", 4, 4, true)), 1);

    // A colliding key must not reuse 4's slot.
    ASSERT_TRUE(map.insert(8, 80));
    EXPECT_EQ((slots_with<Map<int, int>>(mem, "bound", 4, 4, true)), 1);
    EXPECT_EQ((slots_with<Map<int, int>>(mem, "bound", 4, 8, true)), 1);
    EXPECT_FALSE(map.contains(4));
    EXPECT_EQ(*map.find(8), 80);
}

// ---------------------------------------------------------------------------
// Deterministic interleavings (reviewer-confirmed bugs in the two-phase
// insert). Capacity 4: keys 4, 8, 12 all hash to slot 0.
// ---------------------------------------------------------------------------

// Bug 1: T2 targets a slot, T3's erase opens an earlier one, T1 inserts
// the same key there, then T2's claim still succeeds: key stored twice.
TEST_F(MapTest, InterleavingConcurrentSameKeyInsertNoDuplicate) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedMap map(mem, "m", 4);

    ASSERT_TRUE(map.insert(8, 80));     // slot 0
    ASSERT_TRUE(map.insert(12, 120));   // slot 1
    ASSERT_TRUE(map.erase(12));         // [8, DELETED, EMPTY, EMPTY]

    Gate gate(SlotHook::BeforeClaim);
    bool t2_ok = false;
    std::thread t2([&] {
        t_gate = &gate;
        t2_ok = map.insert(4, 2);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its claim";

    EXPECT_TRUE(map.erase(8));          // T3
    EXPECT_TRUE(map.insert(4, 1));      // T1

    gate.release();
    t2.join();

    EXPECT_TRUE(t2_ok);
    EXPECT_EQ(map.size(), 1u) << "key 4 stored twice";
    EXPECT_EQ((slots_with<HookedMap>(mem, "m", 4, 4, false)), 1);
    ASSERT_TRUE(map.find(4).has_value());
    EXPECT_EQ(*map.find(4), 2) << "T2 linearizes after T1: its value wins";

    EXPECT_TRUE(map.erase(4));
    EXPECT_FALSE(map.contains(4)) << "a duplicate of key 4 survived erase";
    EXPECT_EQ(map.size(), 0u);
}

// Bug 2: an eraser matches key 4, a peer erases 4 and a colliding insert
// of 8 lands in the same slot, then the eraser's CAS deletes 8.
TEST_F(MapTest, InterleavingEraseDoesNotDeleteAnotherKey) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedMap map(mem, "m", 4);

    ASSERT_TRUE(map.insert(4, 40));

    Gate gate(SlotHook::BeforeErase);
    bool t2_erased = true;
    std::thread t2([&] {
        t_gate = &gate;
        t2_erased = map.erase(4);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its erase CAS";

    EXPECT_TRUE(map.erase(4));          // peer erases 4
    EXPECT_TRUE(map.insert(8, 80));     // 8 collides with 4

    gate.release();
    t2.join();

    EXPECT_FALSE(t2_erased) << "4 was erased once, but two erases succeeded";
    ASSERT_TRUE(map.contains(8)) << "erase(4) deleted key 8";
    EXPECT_EQ(*map.find(8), 80);
    EXPECT_EQ(map.size(), 1u);
}

// Bug 3: an updater matches key 4, a peer erases 4 and inserts 8 into the
// same slot, then the update overwrites 8's value.
TEST_F(MapTest, InterleavingUpdateDoesNotOverwriteAnotherKey) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedMap map(mem, "m", 4);

    ASSERT_TRUE(map.insert(4, 40));

    Gate gate(SlotHook::BeforeRebind);
    bool t2_ok = false;
    std::thread t2([&] {
        t_gate = &gate;
        t2_ok = map.insert(4, 41);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its update CAS";

    EXPECT_TRUE(map.erase(4));
    EXPECT_TRUE(map.insert(8, 80));

    gate.release();
    t2.join();

    EXPECT_TRUE(t2_ok);
    ASSERT_TRUE(map.find(8).has_value());
    EXPECT_EQ(*map.find(8), 80) << "insert(4, 41) overwrote key 8's value";
    ASSERT_TRUE(map.find(4).has_value()) << "insert(4, 41) was lost";
    EXPECT_EQ(*map.find(4), 41);
    EXPECT_EQ(map.size(), 2u);
}

// Bug 3b: find matches key 4, the slot is recycled for 8, and find
// returns 8's value as if it were 4's.
TEST_F(MapTest, InterleavingFindNeverReturnsAnotherKeysValue) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedMap map(mem, "m", 4);

    ASSERT_TRUE(map.insert(4, 40));

    Gate gate(SlotHook::BeforeRead);
    std::optional<int> got;
    std::thread t2([&] {
        t_gate = &gate;
        got = map.find(4);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its value read";

    EXPECT_TRUE(map.erase(4));
    EXPECT_TRUE(map.insert(8, 80));

    gate.release();
    t2.join();

    if (got.has_value()) {
        EXPECT_EQ(*got, 40) << "find(4) returned key 8's value";
    }
}

// ---------------------------------------------------------------------------
// Crashed peers
// ---------------------------------------------------------------------------

// A peer that died mid-insert leaves its slot INSERTING forever. An insert
// whose chain crosses that slot cannot rule out that the ghost was writing
// the same key, so it fails (bounded) instead of risking a duplicate;
// lookups skip the slot and still find keys that live past it.
TEST_F(MapTest, StuckInsertingSlotFailsInsertButNotLookups) {
    using M = Map<int, int>;
    Memory mem(shm_name_, 1024 * 1024);
    M map(mem, "m", 4);

    ASSERT_TRUE(map.insert(4, 40));     // slot 0
    ASSERT_TRUE(map.insert(8, 80));     // slot 1
    auto* e = entries<M>(mem, "m");
    e[0].state.store(M::INSERTING);     // ghost updater of key 4

    EXPECT_FALSE(map.insert(12, 120)) << "insert crossed a stuck slot";
    ASSERT_TRUE(map.find(8).has_value());
    EXPECT_EQ(*map.find(8), 80);
    EXPECT_TRUE(map.erase(8));
    EXPECT_FALSE(map.contains(8));

    e[0].state.store(M::OCCUPIED);      // repaired
    EXPECT_TRUE(map.insert(12, 120));
    EXPECT_EQ(*map.find(4), 40);
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

TEST_F(MapTest, ConcurrentInsert) {
    Memory mem(shm_name_, 10 * 1024 * 1024);
    Map<int, int> map(mem, "concurrent_map", 1000);

    const int num_threads = 4;
    const int items_per_thread = 100;

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&map, t, items_per_thread]() {
            for (int i = 0; i < items_per_thread; ++i) {
                int key = t * items_per_thread + i;
                EXPECT_TRUE(map.insert(key, key * 2));
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(map.size(), num_threads * items_per_thread);
    for (int i = 0; i < num_threads * items_per_thread; ++i) {
        auto val = map.find(i);
        ASSERT_TRUE(val.has_value());
        EXPECT_EQ(*val, i * 2);
    }
}

// Concurrent insert + find must never read uninitialized key/value
// (EMPTY -> INSERTING -> OCCUPIED publication).
TEST_F(MapTest, ConcurrentInsertFindRace) {
    Memory mem(shm_name_, 10 * 1024 * 1024);
    Map<int, int> map(mem, "race_map", 2000);

    const int num_writers = 4;
    const int num_readers = 4;
    const int items_per_writer = 200;
    std::atomic<bool> done{false};
    std::atomic<int> bad_reads{0};

    std::vector<std::thread> writers;
    for (int w = 0; w < num_writers; ++w) {
        writers.emplace_back([&map, w, items_per_writer]() {
            for (int i = 0; i < items_per_writer; ++i) {
                int key = w * items_per_writer + i;
                EXPECT_TRUE(map.insert(key, key * 100));
            }
        });
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < num_readers; ++r) {
        readers.emplace_back([&map, &done, &bad_reads, num_writers, items_per_writer]() {
            int total = num_writers * items_per_writer;
            while (!done.load(std::memory_order_relaxed)) {
                for (int k = 0; k < total; ++k) {
                    auto val = map.find(k);
                    if (val.has_value() && *val != k * 100) {
                        bad_reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    for (auto& w : writers) w.join();
    done.store(true, std::memory_order_relaxed);
    for (auto& r : readers) r.join();

    EXPECT_EQ(bad_reads.load(), 0) << "Reader saw uninitialized or corrupt value!";
    EXPECT_EQ(map.size(), num_writers * items_per_writer);
}

// Concurrent erase of the same key must decrement size exactly once.
TEST_F(MapTest, ConcurrentEraseNoDoubleDecrement) {
    Memory mem(shm_name_, 10 * 1024 * 1024);
    Map<int, int> map(mem, "erase_map", 2000);

    const int num_items = 500;
    const int num_erasers = 8;

    for (int i = 0; i < num_items; ++i) ASSERT_TRUE(map.insert(i, i * 10));
    ASSERT_EQ(map.size(), num_items);

    std::vector<std::thread> erasers;
    std::vector<int> success_counts(num_erasers, 0);
    for (int e = 0; e < num_erasers; ++e) {
        erasers.emplace_back([&map, num_items, &success_counts, e]() {
            for (int i = 0; i < num_items; ++i) {
                if (map.erase(i)) success_counts[e]++;
            }
        });
    }
    for (auto& e : erasers) e.join();

    int total_erased = 0;
    for (int c : success_counts) total_erased += c;
    EXPECT_EQ(total_erased, num_items)
        << "Each key must be erased exactly once across all threads";
    EXPECT_EQ(map.size(), 0);
}

// Stress: every round, all threads insert the same small key set (heavy
// collisions, same-key races) and then all threads erase it. A duplicate
// shows up as two successful erases of one key in a round, a lost insert
// as zero. Afterwards each key must own at most one slot.
TEST_F(MapTest, StressSameKeysNoDuplicatesNoLostKeys) {
    constexpr int num_threads = 8;
    constexpr int num_keys = 24;
    constexpr int rounds = 60;
    constexpr size_t cap = 32;
    using M = Map<int, int>;

    Memory mem(shm_name_, 1024 * 1024);
    M map(mem, "stress", cap);

    // Multiples of 32 share home slots modulo small powers of two; mix them
    // with consecutive keys so chains are long and interleaved.
    std::vector<int> keys;
    for (int i = 0; i < num_keys; ++i) keys.push_back(i % 2 ? i * 32 : i);

    std::vector<std::array<std::atomic<int>, num_keys>> erased(rounds);
    for (auto& r : erased) for (auto& c : r) c.store(0);
    std::atomic<int> failed_inserts{0};
    std::atomic<int> bad_values{0};
    std::barrier sync(num_threads);

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(1234 + t);
            std::vector<int> order(num_keys);
            for (int i = 0; i < num_keys; ++i) order[i] = i;
            for (int r = 0; r < rounds; ++r) {
                std::shuffle(order.begin(), order.end(), rng);
                for (int i : order) {
                    if (!map.insert(keys[i], keys[i] * 7)) failed_inserts++;
                }
                for (int i : order) {
                    auto v = map.find(keys[i]);
                    if (v && *v != keys[i] * 7) bad_values++;
                }
                sync.arrive_and_wait();
                std::shuffle(order.begin(), order.end(), rng);
                for (int i : order) {
                    if (map.erase(keys[i])) erased[r][i]++;
                }
                sync.arrive_and_wait();
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(failed_inserts.load(), 0);
    EXPECT_EQ(bad_values.load(), 0);
    int dupes = 0, lost = 0;
    for (int r = 0; r < rounds; ++r) {
        for (int i = 0; i < num_keys; ++i) {
            int n = erased[r][i].load();
            if (n > 1) ++dupes;
            if (n == 0) ++lost;
        }
    }
    EXPECT_EQ(dupes, 0) << "a key was stored in more than one slot";
    EXPECT_EQ(lost, 0) << "an inserted key could not be erased";
    EXPECT_EQ(map.size(), 0u);
    for (int k : keys) {
        EXPECT_LE((slots_with<M>(mem, "stress", cap, k, true)), 1) << "key " << k;
    }
}

// Stress: threads own disjoint key ranges and run a random mix of
// insert/update/erase/find on them while sharing probe chains. Each thread
// tracks its keys' expected state; nothing may be lost or duplicated.
TEST_F(MapTest, StressOwnedKeysMatchModel) {
    constexpr int num_threads = 8;
    constexpr int keys_per_thread = 12;
    constexpr int ops = 20000;
    constexpr size_t cap = 128;
    using M = Map<int, int>;

    Memory mem(shm_name_, 1024 * 1024);
    M map(mem, "owned", cap);
    std::atomic<int> mismatches{0};
    std::vector<std::map<int, int>> models(num_threads);

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(99 + t);
            auto& model = models[t];
            for (int n = 0; n < ops; ++n) {
                int key = (rng() % keys_per_thread) * num_threads + t;
                switch (rng() % 3) {
                case 0: {
                    int v = static_cast<int>(rng() % 100000);
                    if (!map.insert(key, v)) mismatches++;
                    model[key] = v;
                    break;
                }
                case 1: {
                    bool expect = model.erase(key) == 1;
                    if (map.erase(key) != expect) mismatches++;
                    break;
                }
                default: {
                    auto got = map.find(key);
                    auto it = model.find(key);
                    if (got.has_value() != (it != model.end()) ||
                        (got && *got != it->second)) {
                        mismatches++;
                    }
                }
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(mismatches.load(), 0);
    size_t expected_size = 0;
    for (int t = 0; t < num_threads; ++t) {
        expected_size += models[t].size();
        for (int i = 0; i < keys_per_thread; ++i) {
            int key = i * num_threads + t;
            EXPECT_LE((slots_with<M>(mem, "owned", cap, key, true)), 1);
            auto it = models[t].find(key);
            auto got = map.find(key);
            ASSERT_EQ(got.has_value(), it != models[t].end()) << key;
            if (got) EXPECT_EQ(*got, it->second);
        }
    }
    EXPECT_EQ(map.size(), expected_size);
}
