#include <gtest/gtest.h>
#include <zeroipc/memory.h>
#include <zeroipc/queue.h>
#include <thread>
#include <vector>
#include <atomic>
#include <sys/wait.h>
#include <unistd.h>
#include "test_config.h"

using namespace zeroipc;
using namespace zeroipc::test;

class QueueTest : public SharedMemoryTestBase {
};

TEST_F(QueueTest, CreateAndBasicOps) {
    Memory mem(shm_name_, 1024*1024);
    Queue<int> queue(mem, "int_queue", 100);
    
    EXPECT_TRUE(queue.empty());
    EXPECT_FALSE(queue.full());
    EXPECT_EQ(queue.size(), 0);
    // Requested 100, rounded up to the next power of two (wrap-safety)
    EXPECT_EQ(queue.capacity(), 128);
    
    // Push some values
    EXPECT_TRUE(queue.push(10));
    EXPECT_TRUE(queue.push(20));
    EXPECT_TRUE(queue.push(30));
    
    EXPECT_FALSE(queue.empty());
    EXPECT_EQ(queue.size(), 3);
    
    // Pop values
    auto val = queue.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 10);
    
    val = queue.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 20);
    
    val = queue.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(*val, 30);
    
    EXPECT_TRUE(queue.empty());
    EXPECT_FALSE(queue.pop().has_value());
}

TEST_F(QueueTest, FullQueue) {
    Memory mem(shm_name_, 1024*1024);
    // Request 3, get 4 (power-of-two rounding for wrap-safety)
    Queue<int> queue(mem, "small_queue", 3);
    EXPECT_EQ(queue.capacity(), 4);

    EXPECT_TRUE(queue.push(1));
    EXPECT_TRUE(queue.push(2));
    EXPECT_TRUE(queue.push(3));
    EXPECT_TRUE(queue.push(4));   // All 4 slots usable
    EXPECT_FALSE(queue.push(5));  // Now full

    EXPECT_TRUE(queue.full());

    ASSERT_TRUE(queue.pop().has_value());
    EXPECT_FALSE(queue.full());
    EXPECT_TRUE(queue.push(5));
}

TEST_F(QueueTest, CapacityRoundsUpToPowerOfTwo) {
    Memory mem(shm_name_, 1024*1024);

    Queue<int> q1(mem, "q_p2_1", 1);
    EXPECT_EQ(q1.capacity(), 1);
    Queue<int> q2(mem, "q_p2_2", 2);
    EXPECT_EQ(q2.capacity(), 2);
    Queue<int> q5(mem, "q_p2_5", 5);
    EXPECT_EQ(q5.capacity(), 8);
    Queue<int> q1000(mem, "q_p2_1000", 1000);
    EXPECT_EQ(q1000.capacity(), 1024);
}

// A slot is empty and full at numbers that differ by one, which the old layout
// could not tell apart with capacity 1: it took a second message and then hung
// in pop.
TEST_F(QueueTest, CapacityOne) {
    Memory mem(shm_name_, 1024*1024);
    Queue<int> queue(mem, "one", 1);
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(queue.empty());
        EXPECT_TRUE(queue.push(i));
        EXPECT_TRUE(queue.full());
        EXPECT_EQ(queue.size(), 1);
        EXPECT_FALSE(queue.push(-1));
        EXPECT_EQ(queue.pop(), i);
        EXPECT_FALSE(queue.pop().has_value());
    }
}

namespace {

// The shared words of a queue of int, at the offsets the specification gives.
struct Words {
    static constexpr uint32_t NIL = 0xFFFFFFFFu;
    enum State : uint32_t { FILLING = 1, QUEUED = 2, TAKEN = 3 };

    Words(Memory& mem, const char* name) {
        size_t offset = 0, size = 0;
        EXPECT_TRUE(mem.find(name, offset, size));
        char* base = static_cast<char*>(mem.base()) + offset;
        head = reinterpret_cast<std::atomic<uint32_t>*>(base);
        tail = head + 1;
        capacity = head[2];
        data = reinterpret_cast<int*>(base + 16);
        slot = reinterpret_cast<std::atomic<uint64_t>*>(base + 16 + align_up(sizeof(int) * capacity, 8));
        node = slot + capacity;
    }
    static uint64_t slot_word(uint32_t turn, uint32_t n) { return uint64_t{turn} << 32 | n; }
    static uint64_t node_word(uint32_t turn, State state, uint32_t peer) {
        return uint64_t{turn} << 32 | uint32_t{state} << 30 | peer;
    }

    std::atomic<uint32_t>*head, *tail;
    std::atomic<uint64_t>*slot, *node;
    uint32_t capacity;
    int* data;
};

// How many messages an empty queue takes. Leaves it empty.
int room(Queue<int>& queue) {
    int n = 0;
    while (queue.push(n)) ++n;
    EXPECT_EQ(queue.size(), static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) EXPECT_EQ(queue.pop(), i);
    EXPECT_FALSE(queue.pop().has_value());
    return n;
}

enum class StoppedAfter { Claim, Mark, Link, Take, EmptySlot, MoveHead };

} // namespace

// A process that stops between any two steps of push or pop stops nobody else.
// If it is dead, the others free its node; if it lives, they leave it alone.
// (c/tests/test_queue_crash.c does this with real processes.)
TEST_F(QueueTest, StoppedPeerStopsNobody) {
    constexpr uint32_t NOBODY = 12345;  // a number that no process holds
    constexpr int MESSAGE = 77;
    using enum StoppedAfter;
    for (uint32_t capacity : {1u, 4u})
        for (auto stopped : {Claim, Mark, Link, Take, EmptySlot, MoveHead})
            for (bool alive : {false, true}) {
                SCOPED_TRACE(testing::Message() << "capacity " << capacity << ", stopped after step "
                             << static_cast<int>(stopped) << (alive ? ", alive" : ", dead"));
                Memory mem(shm_name_, 1024*1024);
                Memory other(shm_name_);
                ASSERT_NE(other.peer().number(), 0u);
                Queue<int> queue(mem, "q", capacity);
                Words w(mem, "q");

                // What the others see of a process that got this far.
                const uint32_t peer = alive ? other.peer().number() : NOBODY;
                uint64_t held = w.node_word(0, Words::TAKEN, peer);
                w.data[0] = MESSAGE;
                if (stopped == Claim) held = w.node_word(0, Words::FILLING, peer);
                if (stopped == Mark || stopped == Link) held = w.node_word(0, Words::QUEUED, peer);
                w.node[0] = held;
                if (stopped >= Link) w.slot[0] = w.slot_word(1, 0);
                if (stopped >= Take) w.tail->store(1);
                if (stopped >= EmptySlot) w.slot[0] = w.slot_word(capacity, Words::NIL);
                if (stopped >= MoveHead) w.head->store(1);

                const bool delivered = stopped == Link;
                EXPECT_EQ(queue.size(), delivered ? 1u : 0u);
                EXPECT_EQ(queue.pop(), delivered ? std::optional(MESSAGE) : std::nullopt);
                const bool holds_node = alive && !delivered;
                EXPECT_EQ(room(queue), static_cast<int>(capacity - holds_node));
                if (holds_node) {
                    EXPECT_EQ(w.node[0], held);
                }
            }
}

// What a process has sent outlives it. Only the node it still held may be
// freed when a sender runs out of nodes, not the one with its message.
TEST_F(QueueTest, DeliveredMessageOutlivesItsSender) {
    constexpr uint32_t NOBODY = 12345;  // a number that no process holds
    Memory mem(shm_name_, 1024*1024);
    Queue<int> queue(mem, "q", 2);
    Words w(mem, "q");
    w.data[0] = 77;
    w.node[0] = w.node_word(0, Words::QUEUED, NOBODY);
    w.slot[0] = w.slot_word(1, 0);
    w.tail->store(1);
    w.node[1] = w.node_word(0, Words::FILLING, NOBODY);

    EXPECT_TRUE(queue.push(78));
    EXPECT_EQ(queue.pop(), 77);
    EXPECT_EQ(queue.pop(), 78);
}

// A worker forked with the queue open must count as a process of its own, or
// what it held when it died stays lost for as long as its parent runs.
TEST_F(QueueTest, ForkedWorkerDies) {
    Memory mem(shm_name_, 1024*1024);
    Queue<int> queue(mem, "q", 1);
    Words w(mem, "q");
    const uint32_t parent = mem.peer().number();
    const pid_t worker = fork();
    ASSERT_GE(worker, 0);
    if (worker == 0) {  // stop where a push has claimed its node
        w.node[0] = w.node_word(0, Words::FILLING, mem.peer().number());
        _exit(0);
    }
    waitpid(worker, nullptr, 0);
    EXPECT_NE(w.node[0], 0u);
    EXPECT_EQ(mem.peer().number(), parent);
    EXPECT_EQ(room(queue), 1);
}

// Regression for turn wraparound. head/tail increase monotonically and wrap at
// 2^32; with a power-of-two capacity the slot mapping turn % capacity is
// continuous across the wrap. Seed head/tail at T0 (a few turns before a
// boundary of interest, with matching slots) and drive them across it, probing
// empty and full at every turn.
static void stream_across_counter(const std::string& shm_name, uint32_t T0) {
    Memory mem(shm_name, 1024*1024);
    constexpr uint32_t CAP = 8;
    Queue<uint32_t> queue(mem, "wrap_queue", CAP);
    ASSERT_EQ(queue.capacity(), CAP);

    Words w(mem, "wrap_queue");
    auto* tail = w.tail;
    w.head->store(T0);
    tail->store(T0);
    for (uint32_t k = 0; k < CAP; ++k) {
        const uint32_t turn = T0 + k;  // wraps through 0
        w.slot[turn % CAP].store(w.slot_word(turn, Words::NIL));
    }

    uint32_t next_in = 0, next_out = 0;

    // Step head across T0 + 4 one position at a time, probing "empty" at
    // each step (pop compares the turn of an empty slot with head).
    for (uint32_t i = 0; i < CAP; ++i) {
        EXPECT_FALSE(queue.pop().has_value()) << "empty probe " << i;
        ASSERT_TRUE(queue.push(next_in++));
        auto v = queue.pop();
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, next_out++);
    }

    // Keep the queue full while stepping tail one position at a time,
    // probing "full" at each step (push compares the turn of a full slot with tail).
    for (uint32_t i = 0; i < CAP; ++i) {
        ASSERT_TRUE(queue.push(next_in++));
    }
    for (uint32_t i = 0; i < CAP; ++i) {
        EXPECT_FALSE(queue.push(0xDEADu)) << "full probe " << i;
        auto v = queue.pop();
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, next_out++);
        ASSERT_TRUE(queue.push(next_in++));
    }
    while (auto v = queue.pop()) {
        EXPECT_EQ(*v, next_out++);
    }

    // Stream 3 full generations through the queue.
    for (int round = 0; round < 3; ++round) {
        for (uint32_t i = 0; i < CAP; ++i) {
            ASSERT_TRUE(queue.push(next_in)) << "push " << next_in;
            ++next_in;
        }
        EXPECT_TRUE(queue.full());
        for (uint32_t i = 0; i < CAP; ++i) {
            auto v = queue.pop();
            ASSERT_TRUE(v.has_value()) << "pop " << next_out;
            EXPECT_EQ(*v, next_out) << "FIFO order broken at wrap";
            ++next_out;
        }
        EXPECT_TRUE(queue.empty());
    }
    EXPECT_EQ(next_out, next_in);
    EXPECT_EQ(tail->load(), T0 + next_in);
}

// Unsigned counters wrap at 2^32; the slot mapping must stay continuous.
TEST_F(QueueTest, WraparoundAt2To32) {
    stream_across_counter(shm_name_, 0xFFFFFFFCu);
}

// At 2^31 the turns change sign when viewed as int32. Their difference must be taken in unsigned arithmetic and then reinterpreted;
// subtracting two int32 values overflows here (undefined behaviour).
TEST_F(QueueTest, WraparoundAt2To31) {
    stream_across_counter(shm_name_, 0x7FFFFFFCu);
}

TEST_F(QueueTest, CircularWrap) {
    Memory mem(shm_name_, 1024*1024);
    Queue<int> queue(mem, "wrap_queue", 5);
    
    // Fill queue
    for (int i = 0; i < 4; i++) {
        EXPECT_TRUE(queue.push(i));
    }
    
    // Pop some
    EXPECT_EQ(*queue.pop(), 0);
    EXPECT_EQ(*queue.pop(), 1);
    
    // Push more (wrapping around)
    EXPECT_TRUE(queue.push(4));
    EXPECT_TRUE(queue.push(5));
    
    // Verify order
    EXPECT_EQ(*queue.pop(), 2);
    EXPECT_EQ(*queue.pop(), 3);
    EXPECT_EQ(*queue.pop(), 4);
    EXPECT_EQ(*queue.pop(), 5);
    EXPECT_TRUE(queue.empty());
}

TEST_F(QueueTest, OpenExisting) {
    Memory mem(shm_name_, 1024*1024);

    {
        Queue<float> queue1(mem, "float_queue", 50);
        ASSERT_TRUE(queue1.push(3.14f));
        ASSERT_TRUE(queue1.push(2.71f));
    }
    
    Queue<float> queue2(mem, "float_queue");
    EXPECT_EQ(queue2.capacity(), 64);  // 50 rounded up at creation
    EXPECT_EQ(queue2.size(), 2);
    
    auto val = queue2.pop();
    ASSERT_TRUE(val.has_value());
    EXPECT_FLOAT_EQ(*val, 3.14f);
}

// Open paths read capacity from shared memory; a zeroed (not yet
// initialised) or corrupt header must be rejected, not trusted.
TEST_F(QueueTest, OpenRejectsZeroCapacity) {
    Memory mem(shm_name_, 1024*1024);
    size_t off = mem.allocate("raw", 64);
    auto* hdr = mem.ptr_at<Queue<int>::Header>(off);
    hdr->capacity = 0;  // 0 & (0 - 1) == 0: passes a naive power-of-two test
    hdr->elem_size = sizeof(int);
    EXPECT_THROW(Queue<int>(mem, "raw"), std::runtime_error);
}

TEST_F(QueueTest, OpenRejectsLayoutLargerThanEntry) {
    Memory mem(shm_name_, 1024*1024);
    size_t off = mem.allocate("raw", 64);
    auto* hdr = mem.ptr_at<Queue<int>::Header>(off);
    hdr->capacity = 1024;  // 1024 * (4 + 4) bytes cannot fit in 64
    hdr->elem_size = sizeof(int);
    EXPECT_THROW(Queue<int>(mem, "raw"), std::runtime_error);
}

TEST_F(QueueTest, ConcurrentProducerConsumer) {
    Memory mem(shm_name_, 10*1024*1024);
    Queue<int> queue(mem, "concurrent_queue", 1000);
    
    const int num_items = 10000;
    std::atomic<int> sum_produced{0};
    std::atomic<int> sum_consumed{0};
    
    // Producer thread
    std::thread producer([&]() {
        for (int i = 0; i < num_items; i++) {
            while (!queue.push(i)) {
                std::this_thread::yield();
            }
            sum_produced += i;
        }
    });
    
    // Consumer thread
    std::thread consumer([&]() {
        int count = 0;
        while (count < num_items) {
            auto val = queue.pop();
            if (val) {
                sum_consumed += *val;
                count++;
            } else {
                std::this_thread::yield();
            }
        }
    });
    
    producer.join();
    consumer.join();
    
    EXPECT_EQ(sum_produced.load(), sum_consumed.load());
    EXPECT_TRUE(queue.empty());
}

TEST_F(QueueTest, MultipleProducersConsumers) {
    Memory mem(shm_name_, 10*1024*1024);
    Queue<int> queue(mem, "mpmc_queue", 1000);
    
    const int num_producers = 4;
    const int num_consumers = 4;
    const int items_per_producer = 1000;
    
    std::atomic<int> total_produced{0};
    std::atomic<int> total_consumed{0};
    
    std::vector<std::thread> producers;
    std::vector<std::thread> consumers;
    
    // Start producers
    for (int p = 0; p < num_producers; p++) {
        producers.emplace_back([&, p]() {
            for (int i = 0; i < items_per_producer; i++) {
                int value = p * items_per_producer + i;
                while (!queue.push(value)) {
                    std::this_thread::yield();
                }
                total_produced++;
            }
        });
    }
    
    // Start consumers
    for (int c = 0; c < num_consumers; c++) {
        consumers.emplace_back([&]() {
            while (total_consumed < num_producers * items_per_producer) {
                auto val = queue.pop();
                if (val) {
                    total_consumed++;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    
    // Wait for completion
    for (auto& t : producers) t.join();
    for (auto& t : consumers) t.join();
    
    EXPECT_EQ(total_produced.load(), num_producers * items_per_producer);
    EXPECT_EQ(total_consumed.load(), num_producers * items_per_producer);
    EXPECT_TRUE(queue.empty());
}