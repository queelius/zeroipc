#include <gtest/gtest.h>
#include <zeroipc/memory.h>
#include <zeroipc/stack.h>
#include <atomic>

using namespace zeroipc;

// The Stack never waits on another peer: push and pop each take a node off
// one list with a single CAS and link it onto the other with a second. A
// peer that crashes (or stalls forever) between those two steps holds one
// node that is on neither list. These tests simulate such a ghost by
// unlinking a node directly in shared memory, then assert that every other
// operation still completes, nothing else is lost, and the only cost is the
// ghost's node (and, mid-pop, its item).

class CrashSafetyTest : public ::testing::Test {
protected:
    void SetUp() override { Memory::unlink("/test_crash_safety"); }
    void TearDown() override { Memory::unlink("/test_crash_safety"); }

    using Header = Stack<int>::Header;
    static constexpr uint32_t NIL = Stack<int>::NIL;

    static Header* header(Memory& mem, const char* name) {
        size_t offset = 0, size = 0;
        if (!mem.find(name, offset, size)) return nullptr;
        return mem.ptr_at<Header>(offset);
    }

    // Unlink the first node of a list exactly as Stack does, and keep it:
    // the state a peer leaves behind if it dies right after that CAS.
    static uint32_t ghost_take(Header* h, std::atomic<uint64_t>& list) {
        auto* next = reinterpret_cast<std::atomic<uint32_t>*>(
            reinterpret_cast<char*>(h) + sizeof(Header)
            + align_up(sizeof(int) * h->capacity, 8));
        uint64_t old = list.load();
        uint32_t node = static_cast<uint32_t>(old);
        if (node == NIL) return NIL;
        uint64_t tag = (old >> 32) + 1;
        list.store((tag << 32) | next[node].load());
        return node;
    }
};

TEST_F(CrashSafetyTest, PusherDiedHoldingAFreeNode) {
    Memory mem("/test_crash_safety", 1024 * 1024);
    Stack<int> s(mem, "s", 4);
    ASSERT_TRUE(s.push(1));

    // Ghost pusher: took a free node, died before linking it.
    Header* h = header(mem, "s");
    ASSERT_NE(ghost_take(h, h->free), NIL);

    // Everyone else proceeds; the stack just has one node fewer.
    EXPECT_TRUE(s.push(2));
    EXPECT_TRUE(s.push(3));
    EXPECT_FALSE(s.push(4)) << "ghost's node must not be reusable";
    EXPECT_TRUE(s.full());

    EXPECT_EQ(s.top(), 3);
    EXPECT_EQ(s.pop(), 3);
    EXPECT_EQ(s.pop(), 2);
    EXPECT_EQ(s.pop(), 1);
    EXPECT_FALSE(s.pop().has_value());
}

TEST_F(CrashSafetyTest, PopperDiedHoldingAnItem) {
    Memory mem("/test_crash_safety", 1024 * 1024);
    Stack<int> s(mem, "s", 4);
    ASSERT_TRUE(s.push(1));
    ASSERT_TRUE(s.push(2));
    ASSERT_TRUE(s.push(3));

    // Ghost popper: unlinked the top item, died before returning the node.
    Header* h = header(mem, "s");
    ASSERT_NE(ghost_take(h, h->head), NIL);

    // The ghost's item (3) is gone with it; everything else is intact.
    EXPECT_EQ(s.top(), 2);
    EXPECT_EQ(s.pop(), 2);
    EXPECT_TRUE(s.push(5));
    EXPECT_TRUE(s.push(6));
    EXPECT_FALSE(s.push(7)) << "ghost's node must not be reusable";
    EXPECT_EQ(s.pop(), 6);
    EXPECT_EQ(s.pop(), 5);
    EXPECT_EQ(s.pop(), 1);
    EXPECT_TRUE(s.empty());
}

TEST_F(CrashSafetyTest, GhostsNeverBlockOtherPeers) {
    // Strand every node but one; the survivor must still cycle freely.
    Memory mem("/test_crash_safety", 1024 * 1024);
    Stack<int> s(mem, "s", 8);
    Header* h = header(mem, "s");
    for (int i = 0; i < 7; ++i) {
        ASSERT_NE(ghost_take(h, h->free), NIL);
    }
    for (int round = 0; round < 1000; ++round) {
        ASSERT_TRUE(s.push(round));
        ASSERT_FALSE(s.push(-1));
        ASSERT_EQ(s.pop(), round);
        ASSERT_FALSE(s.pop().has_value());
    }
}
