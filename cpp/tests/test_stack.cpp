#include <gtest/gtest.h>
#include <zeroipc/memory.h>
#include <zeroipc/stack.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include "test_config.h"

using namespace zeroipc;
using namespace zeroipc::test;

class StackTest : public SharedMemoryTestBase {
};

TEST_F(StackTest, CreateAndBasicOps) {
    Memory mem(shm_name_, 1024*1024);
    Stack<int> stack(mem, "int_stack", 100);
    
    EXPECT_TRUE(stack.empty());
    EXPECT_FALSE(stack.full());
    EXPECT_EQ(stack.size(), 0);
    EXPECT_EQ(stack.capacity(), 100);
    
    // Push some values
    EXPECT_TRUE(stack.push(10));
    EXPECT_TRUE(stack.push(20));
    EXPECT_TRUE(stack.push(30));
    
    EXPECT_FALSE(stack.empty());
    EXPECT_EQ(stack.size(), 3);
    
    // Check top
    auto top = stack.top();
    ASSERT_TRUE(top.has_value());
    EXPECT_EQ(*top, 30);
    
    // Pop values (LIFO order)
    auto val = stack.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 30);
    
    val = stack.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 20);
    
    val = stack.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 10);
    
    EXPECT_TRUE(stack.empty());
    EXPECT_FALSE(stack.pop().has_value());
    EXPECT_FALSE(stack.top().has_value());
}

TEST_F(StackTest, FullStack) {
    Memory mem(shm_name_, 1024*1024);
    Stack<int> stack(mem, "small_stack", 3);
    
    EXPECT_TRUE(stack.push(1));
    EXPECT_TRUE(stack.push(2));
    EXPECT_TRUE(stack.push(3));
    EXPECT_FALSE(stack.push(4)); // Should fail - stack full
    
    EXPECT_TRUE(stack.full());
    
    stack.pop();
    EXPECT_FALSE(stack.full());
    EXPECT_TRUE(stack.push(4));
}

TEST_F(StackTest, OpenExisting) {
    Memory mem(shm_name_, 1024*1024);
    
    {
        Stack<double> stack1(mem, "double_stack", 50);
        stack1.push(3.14);
        stack1.push(2.71);
        stack1.push(1.41);
    }
    
    Stack<double> stack2(mem, "double_stack");
    EXPECT_EQ(stack2.capacity(), 50);
    EXPECT_EQ(stack2.size(), 3);
    
    EXPECT_DOUBLE_EQ(*stack2.pop(), 1.41);
    EXPECT_DOUBLE_EQ(*stack2.pop(), 2.71);
    EXPECT_DOUBLE_EQ(*stack2.pop(), 3.14);
}

TEST_F(StackTest, OpenRejectsLayoutLargerThanEntry) {
    Memory mem(shm_name_, 1024*1024);
    size_t off = mem.allocate("raw", 64);
    auto* hdr = mem.ptr_at<Stack<int>::Header>(off);
    hdr->capacity = 1024;  // 1024 * (4 + 4) bytes cannot fit in 64
    hdr->elem_size = sizeof(int);
    EXPECT_THROW(Stack<int>(mem, "raw"), std::runtime_error);
}

TEST_F(StackTest, StructType) {
    struct Point {
        float x, y, z;
    };
    
    Memory mem(shm_name_, 1024*1024);
    Stack<Point> stack(mem, "point_stack", 10);
    
    Point p1{1.0f, 2.0f, 3.0f};
    Point p2{4.0f, 5.0f, 6.0f};
    
    EXPECT_TRUE(stack.push(p1));
    EXPECT_TRUE(stack.push(p2));
    
    auto p = stack.pop();
    ASSERT_TRUE(p.has_value());
    EXPECT_FLOAT_EQ(p->x, 4.0f);
    EXPECT_FLOAT_EQ(p->y, 5.0f);
    EXPECT_FLOAT_EQ(p->z, 6.0f);
}

TEST_F(StackTest, ConcurrentPushPop) {
    Memory mem(shm_name_, 10*1024*1024);
    Stack<int> stack(mem, "concurrent_stack", 10000);
    
    const int num_threads = 4;
    const int items_per_thread = 1000;
    std::vector<std::thread> threads;
    
    // Multiple threads pushing and popping
    for (int t = 0; t < num_threads; t++) {
        threads.emplace_back([&, t]() {
            // Push phase
            for (int i = 0; i < items_per_thread; i++) {
                int value = t * items_per_thread + i;
                while (!stack.push(value)) {
                    std::this_thread::yield();
                }
            }
            
            // Pop phase
            for (int i = 0; i < items_per_thread / 2; i++) {
                while (!stack.pop()) {
                    std::this_thread::yield();
                }
            }
        });
    }
    
    for (auto& t : threads) t.join();
    
    // Should have half the items left
    EXPECT_EQ(stack.size(), num_threads * items_per_thread / 2);
    
    // Pop remaining
    int count = 0;
    while (stack.pop()) {
        count++;
    }
    EXPECT_EQ(count, num_threads * items_per_thread / 2);
    EXPECT_TRUE(stack.empty());
}

// Conservation under contention: every pushed value is popped exactly once.
// Busy "hog" threads, one per hardware thread, oversubscribe the CPUs so
// workers are routinely descheduled mid-operation: the regime where the
// pre-v3 slot-state design gave up on a slow peer's slot and orphaned items
// above top. The deadline turns a lost item into a failure instead of a hang.
TEST_F(StackTest, MPMCConservesEveryItem) {
    Memory mem(shm_name_, 1024*1024);
    Stack<uint32_t> stack(mem, "mpmc_stack", 1000);

    constexpr uint32_t PRODUCERS = 8, CONSUMERS = 8, PER_PRODUCER = 10000;
    constexpr uint32_t TOTAL = PRODUCERS * PER_PRODUCER;
    std::vector<std::atomic<uint8_t>> seen(TOTAL);
    std::atomic<uint32_t> pushed{0}, popped{0};
    std::atomic<bool> duplicate{false};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    auto expired = [&] { return std::chrono::steady_clock::now() > deadline; };

    std::atomic<bool> done{false};
    std::vector<std::thread> hogs;
    for (unsigned h = 0; h < std::max(2u, std::thread::hardware_concurrency()); ++h) {
        hogs.emplace_back([&] {
            while (!done.load(std::memory_order_relaxed)) {}
        });
    }

    std::vector<std::thread> threads;
    for (uint32_t p = 0; p < PRODUCERS; ++p) {
        threads.emplace_back([&, p] {
            for (uint32_t i = 0; i < PER_PRODUCER && !expired(); ++i) {
                while (!stack.push(p * PER_PRODUCER + i)) {
                    if (expired()) return;
                    std::this_thread::yield();
                }
                pushed.fetch_add(1);
            }
        });
    }
    for (uint32_t c = 0; c < CONSUMERS; ++c) {
        threads.emplace_back([&] {
            while (popped.load() < TOTAL && !expired()) {
                if (auto v = stack.pop()) {
                    if (seen[*v].fetch_add(1) != 0) duplicate = true;
                    popped.fetch_add(1);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& t : threads) t.join();
    done = true;
    for (auto& h : hogs) h.join();

    EXPECT_FALSE(duplicate.load()) << "a value was popped twice";
    if (popped.load() < TOTAL && pushed.load() == TOTAL && stack.empty()) {
        FAIL() << "items lost: all " << TOTAL << " pushed, stack reads empty, only "
               << popped.load() << " popped";
    }
    ASSERT_EQ(popped.load(), TOTAL) << "deadline hit: pushed " << pushed.load()
                                    << ", popped " << popped.load();
    for (uint32_t v = 0; v < TOTAL; ++v) {
        ASSERT_EQ(seen[v].load(), 1) << "value " << v;
    }
    EXPECT_TRUE(stack.empty());
    EXPECT_EQ(stack.size(), 0u);
}
