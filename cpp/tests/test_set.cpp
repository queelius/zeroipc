#include <gtest/gtest.h>
#include <zeroipc/memory.h>
#include <zeroipc/set.h>
#include "slot_hooks.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <random>
#include <set>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace zeroipc;
using zeroipc::detail::SlotHook;
using zeroipc::test::Gate;
using zeroipc::test::GateHooks;
using zeroipc::test::t_gate;

class SetTest : public ::testing::Test {
protected:
    void SetUp() override {
        shm_name_ = "/test_set_" + std::to_string(getpid()) + "_" +
                    std::to_string(test_counter_++);
    }

    void TearDown() override { Memory::unlink(shm_name_); }

    template<typename S>
    static typename S::Entry* entries(Memory& mem, const char* name) {
        size_t offset = 0, size = 0;
        if (!mem.find(name, offset, size)) return nullptr;
        return reinterpret_cast<typename S::Entry*>(
            static_cast<char*>(mem.base()) + offset + sizeof(typename S::Header));
    }

    // Number of slots holding `value` (OCCUPIED, or also DELETED).
    template<typename S, typename T>
    static int slots_with(Memory& mem, const char* name, size_t cap, T value,
                          bool include_deleted) {
        auto* e = entries<S>(mem, name);
        int n = 0;
        for (size_t i = 0; i < cap; ++i) {
            uint32_t s = e[i].state.load();
            bool counted = s == S::OCCUPIED || (include_deleted && s == S::DELETED);
            if (counted && e[i].key == value) ++n;
        }
        return n;
    }

    std::string shm_name_;
    static int test_counter_;
};

int SetTest::test_counter_ = 0;

using HookedSet = Set<int, GateHooks>;

// The Set binary layout is fixed by the spec: entry = {u32 state, T},
// header = {size, capacity, elem_size, reserved = 0}.
TEST_F(SetTest, BinaryLayout) {
    static_assert(sizeof(Set<int32_t>::Entry) == 8);
    static_assert(sizeof(Set<int64_t>::Entry) == 16);
    static_assert(sizeof(Set<uint8_t>::Entry) == 8);
    static_assert(sizeof(Set<int32_t>::Header) == 16);

    Memory mem(shm_name_, 1024 * 1024);
    Set<int64_t> set(mem, "layout", 8);
    size_t offset = 0, size = 0;
    ASSERT_TRUE(mem.find("layout", offset, size));
    EXPECT_EQ(size, 16u + 8u * 16u);
    auto* words = reinterpret_cast<uint32_t*>(static_cast<char*>(mem.base()) + offset);
    EXPECT_EQ(words[1], 8u);   // capacity
    EXPECT_EQ(words[2], 8u);   // elem_size
    EXPECT_EQ(words[3], 0u);   // reserved
}

TEST_F(SetTest, BasicOperations) {
    Memory mem(shm_name_, 1024 * 1024);
    Set<int> set(mem, "test_set", 100);

    EXPECT_TRUE(set.insert(42));
    EXPECT_TRUE(set.insert(10));
    EXPECT_FALSE(set.insert(42));  // Duplicate

    EXPECT_TRUE(set.contains(42));
    EXPECT_FALSE(set.contains(999));

    EXPECT_EQ(set.size(), 2);

    EXPECT_TRUE(set.erase(10));
    EXPECT_FALSE(set.contains(10));
    EXPECT_EQ(set.size(), 1);
}

TEST_F(SetTest, OpenExisting) {
    Memory mem(shm_name_, 1024 * 1024);
    {
        Set<int> s1(mem, "s", 16);
        ASSERT_TRUE(s1.insert(7));
    }
    Set<int> s2(mem, "s");
    EXPECT_TRUE(s2.contains(7));
    EXPECT_EQ(s2.size(), 1u);
    EXPECT_THROW((Set<int64_t>(mem, "s")), std::runtime_error);
}

TEST_F(SetTest, NoDuplicateAfterErasedPredecessor) {
    Memory mem(shm_name_, 1024 * 1024);
    Set<int> set(mem, "dup_set", 8);

    ASSERT_TRUE(set.insert(1));
    ASSERT_TRUE(set.insert(9));        // collides, displaced past 1
    ASSERT_TRUE(set.erase(1));         // DELETED slot in 9's chain

    EXPECT_FALSE(set.insert(9)) << "re-insert of an existing value must fail";
    EXPECT_EQ(set.size(), 1u);

    ASSERT_TRUE(set.erase(9));
    EXPECT_FALSE(set.contains(9)) << "stale duplicate entry survived erase";
    EXPECT_EQ(set.size(), 0u);
}

TEST_F(SetTest, SameValueChurnDoesNotFillTable) {
    constexpr size_t cap = 8;
    Memory mem(shm_name_, 1024 * 1024);
    Set<int> set(mem, "churn", cap);

    for (int v = 0; v < 4; ++v) ASSERT_TRUE(set.insert(v));
    for (size_t round = 0; round < 10 * cap; ++round) {
        for (int v = 0; v < 4; ++v) {
            ASSERT_TRUE(set.erase(v));
            ASSERT_TRUE(set.insert(v)) << "round " << round << " value " << v;
        }
    }
    for (int v = 100; v < 104; ++v) EXPECT_TRUE(set.insert(v)) << v;
    EXPECT_EQ(set.size(), 8u);
}

TEST_F(SetTest, NewValueChurnConsumesSlotsUntilClear) {
    Memory mem(shm_name_, 1024 * 1024);
    Set<int> set(mem, "fresh", 4);

    for (int v = 0; v < 4; ++v) {
        ASSERT_TRUE(set.insert(v));
        ASSERT_TRUE(set.erase(v));
    }
    EXPECT_FALSE(set.insert(4));
    EXPECT_TRUE(set.insert(1));        // erased value revives in its slot

    set.clear();
    EXPECT_FALSE(set.contains(1));
    for (int v = 10; v < 14; ++v) EXPECT_TRUE(set.insert(v));
}

// Bug 1 for Set: a stalled insert's claim must not duplicate a value that
// a peer inserted after an erase opened an earlier slot.
TEST_F(SetTest, InterleavingConcurrentSameValueInsertNoDuplicate) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedSet set(mem, "s", 4);

    ASSERT_TRUE(set.insert(8));
    ASSERT_TRUE(set.insert(12));
    ASSERT_TRUE(set.erase(12));        // [8, DELETED, EMPTY, EMPTY]

    Gate gate(SlotHook::BeforeClaim);
    bool t2_inserted = true;
    std::thread t2([&] {
        t_gate = &gate;
        t2_inserted = set.insert(4);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its claim";

    EXPECT_TRUE(set.erase(8));
    EXPECT_TRUE(set.insert(4));

    gate.release();
    t2.join();

    EXPECT_FALSE(t2_inserted) << "4 was already present when T2's insert took effect";
    EXPECT_EQ(set.size(), 1u) << "value 4 stored twice";
    EXPECT_TRUE(set.erase(4));
    EXPECT_FALSE(set.contains(4)) << "a duplicate of 4 survived erase";
}

TEST_F(SetTest, InterleavingEraseDoesNotDeleteAnotherValue) {
    Memory mem(shm_name_, 1024 * 1024);
    HookedSet set(mem, "s", 4);

    ASSERT_TRUE(set.insert(4));

    Gate gate(SlotHook::BeforeErase);
    bool t2_erased = true;
    std::thread t2([&] {
        t_gate = &gate;
        t2_erased = set.erase(4);
    });
    ASSERT_TRUE(gate.wait_arrived()) << "T2 never reached its erase CAS";

    EXPECT_TRUE(set.erase(4));
    EXPECT_TRUE(set.insert(8));

    gate.release();
    t2.join();

    EXPECT_FALSE(t2_erased);
    EXPECT_TRUE(set.contains(8)) << "erase(4) deleted 8";
    EXPECT_EQ(set.size(), 1u);
}

TEST_F(SetTest, StuckInsertingSlotFailsInsertButNotLookups) {
    using S = Set<int>;
    Memory mem(shm_name_, 1024 * 1024);
    S set(mem, "s", 4);

    ASSERT_TRUE(set.insert(4));
    ASSERT_TRUE(set.insert(8));
    auto* e = entries<S>(mem, "s");
    e[0].state.store(S::INSERTING);

    EXPECT_FALSE(set.insert(12));
    EXPECT_TRUE(set.contains(8));
    EXPECT_TRUE(set.erase(8));

    e[0].state.store(S::OCCUPIED);
    EXPECT_TRUE(set.insert(12));
    EXPECT_TRUE(set.contains(4));
}

TEST_F(SetTest, ConcurrentInsertContainsRace) {
    Memory mem(shm_name_, 10 * 1024 * 1024);
    Set<int> set(mem, "race_set", 2000);

    const int num_writers = 4;
    const int num_readers = 4;
    const int items_per_writer = 200;
    std::atomic<bool> done{false};

    std::vector<std::thread> writers;
    for (int w = 0; w < num_writers; ++w) {
        writers.emplace_back([&set, w, items_per_writer]() {
            for (int i = 0; i < items_per_writer; ++i) {
                EXPECT_TRUE(set.insert(w * items_per_writer + i));
            }
        });
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < num_readers; ++r) {
        readers.emplace_back([&set, &done, num_writers, items_per_writer]() {
            int total = num_writers * items_per_writer;
            while (!done.load(std::memory_order_relaxed)) {
                for (int k = 0; k < total; ++k) (void)set.contains(k);
            }
        });
    }

    for (auto& w : writers) w.join();
    done.store(true, std::memory_order_relaxed);
    for (auto& r : readers) r.join();

    EXPECT_EQ(set.size(), num_writers * items_per_writer);
}

TEST_F(SetTest, ConcurrentEraseNoDoubleDecrement) {
    Memory mem(shm_name_, 10 * 1024 * 1024);
    Set<int> set(mem, "erase_set", 2000);

    const int num_items = 500;
    const int num_erasers = 8;

    for (int i = 0; i < num_items; ++i) ASSERT_TRUE(set.insert(i));
    ASSERT_EQ(set.size(), num_items);

    std::vector<std::thread> erasers;
    std::vector<int> success_counts(num_erasers, 0);
    for (int e = 0; e < num_erasers; ++e) {
        erasers.emplace_back([&set, num_items, &success_counts, e]() {
            for (int i = 0; i < num_items; ++i) {
                if (set.erase(i)) success_counts[e]++;
            }
        });
    }
    for (auto& e : erasers) e.join();

    int total_erased = 0;
    for (int c : success_counts) total_erased += c;
    EXPECT_EQ(total_erased, num_items);
    EXPECT_EQ(set.size(), 0);
}

// Stress: all threads race to insert the same values each round; exactly
// one insert per value may succeed, and exactly one erase per value.
TEST_F(SetTest, StressSameValuesExactlyOnce) {
    constexpr int num_threads = 8;
    constexpr int num_values = 24;
    constexpr int rounds = 60;
    constexpr size_t cap = 32;
    using S = Set<int>;

    Memory mem(shm_name_, 1024 * 1024);
    S set(mem, "stress", cap);

    std::vector<int> values;
    for (int i = 0; i < num_values; ++i) values.push_back(i % 2 ? i * 32 : i);

    std::vector<std::array<std::atomic<int>, num_values>> inserted(rounds), erased(rounds);
    for (auto& r : inserted) for (auto& c : r) c.store(0);
    for (auto& r : erased) for (auto& c : r) c.store(0);
    std::barrier sync(num_threads);

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(4321 + t);
            std::vector<int> order(num_values);
            for (int i = 0; i < num_values; ++i) order[i] = i;
            for (int r = 0; r < rounds; ++r) {
                std::shuffle(order.begin(), order.end(), rng);
                for (int i : order) {
                    if (set.insert(values[i])) inserted[r][i]++;
                }
                sync.arrive_and_wait();
                std::shuffle(order.begin(), order.end(), rng);
                for (int i : order) {
                    if (set.erase(values[i])) erased[r][i]++;
                }
                sync.arrive_and_wait();
            }
        });
    }
    for (auto& t : threads) t.join();

    int bad = 0;
    for (int r = 0; r < rounds; ++r) {
        for (int i = 0; i < num_values; ++i) {
            if (inserted[r][i].load() != 1 || erased[r][i].load() != 1) ++bad;
        }
    }
    EXPECT_EQ(bad, 0) << "a value was inserted/erased other than exactly once per round";
    EXPECT_EQ(set.size(), 0u);
    for (int v : values) {
        EXPECT_LE((slots_with<S>(mem, "stress", cap, v, true)), 1) << "value " << v;
    }
}
