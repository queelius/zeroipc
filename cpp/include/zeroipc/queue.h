#pragma once

#include "memory.h"
#include <atomic>
#include <bit>
#include <optional>

namespace zeroipc {

/**
 * Lock-free bounded FIFO queue (format v3): any number of senders and
 * receivers, any of which may be killed or paused at any point without
 * stopping the others.
 *
 * A message lives in a node. Slots put the nodes in order: turn t, counted
 * from 0 and modulo 2^32, uses slot t % capacity.
 *
 *   slot:  (t, NIL) empty -> (t+1, n) holds node n -> (t+capacity, NIL) ...
 *   node:  0 free -> filling -> queued at turn t -> taken at turn t -> 0
 *
 *   push: claim a free node, copy the message in, mark it queued at turn t,
 *         link it into slot t. The link is what makes it visible.
 *   pop:  turn the front node from queued to taken, copy the message out, free
 *         the node. The first step is what removes it from the queue.
 *
 * So both copies happen while nobody else waits, and whatever a process has
 * left undone around them (moving head or tail, emptying a slot) the next one
 * finishes. All a dead process can leave behind is the node it held, and that
 * carries its number (detail/peer.h): when a sender finds no free node, it
 * frees those whose owners are gone. A message being copied in or out dies
 * with its process.
 *
 * The same steps as c/src/queue_algo.h, which model/ checks.
 */
template<typename T>
class Queue {
public:
    static_assert(std::is_trivially_copyable_v<T>,
                  "T must be trivially copyable for shared memory");
    static_assert(alignof(T) <= MAX_ELEM_ALIGN,
                  "T alignment exceeds the 8-byte guarantee of shared memory layout");
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "Queue requires lock-free 64-bit atomics");

    struct Header {
        std::atomic<uint32_t> head;   // turn of the next pop, or one behind
        std::atomic<uint32_t> tail;   // turn of the next push, or one behind
        uint32_t capacity;            // a power of two
        uint32_t elem_size;
    };
    static_assert(sizeof(Header) == 16, "Queue header must be 16 bytes");

    static constexpr uint32_t NIL = 0xFFFFFFFFu;  // no node
    // Turns are compared by their signed difference, which must stay in range.
    static constexpr uint32_t MAX_CAPACITY = 0x40000000u;

    // Create new queue
    Queue(Memory& memory, std::string_view name, size_t capacity) : me_(&memory.peer()) {
        if (capacity == 0) {
            throw std::invalid_argument("Queue capacity must be greater than 0");
        }
        if (capacity > MAX_CAPACITY) {
            throw std::overflow_error("Queue capacity too large");
        }
        // Turns map to slots by turn % capacity, which stays right when the
        // turns wrap at 2^32 only if capacity is a power of two. Round up;
        // capacity() reports the actual value.
        capacity = std::bit_ceil(capacity);

        header_ = memory.ptr_at<Header>(memory.allocate(name, layout_size(capacity)));
        header_->capacity = static_cast<uint32_t>(capacity);
        header_->elem_size = sizeof(T);
        bind_sections();

        for (uint32_t i = 0; i < capacity; ++i) {
            slots_[i].store(slot_word(i, NIL), std::memory_order_relaxed);
            nodes_[i].store(FREE, std::memory_order_relaxed);
        }
        header_->head.store(0, std::memory_order_relaxed);
        header_->tail.store(0, std::memory_order_release);
    }

    // Open existing queue
    Queue(Memory& memory, std::string_view name) : me_(&memory.peer()) {
        size_t offset, size;
        if (!memory.find(name, offset, size)) {
            throw std::runtime_error("Queue not found: " + std::string(name));
        }

        header_ = memory.ptr_at<Header>(offset);

        if (header_->elem_size != sizeof(T)) {
            throw std::runtime_error("Type size mismatch");
        }
        if (!std::has_single_bit(header_->capacity) || header_->capacity > MAX_CAPACITY) {
            throw std::runtime_error("Queue capacity is zero, too large or not a power of two");
        }
        // Every later access trusts capacity; it must describe a layout
        // that fits inside the space the table actually reserved.
        if (layout_size(header_->capacity) > size) {
            throw std::runtime_error("Queue layout exceeds its table entry");
        }

        bind_sections();
    }

    // Push; false if the queue is full. It is also full while the last free
    // nodes are in the hands of processes in the middle of a push or a pop.
    [[nodiscard]] bool push(const T& value) {
        uint32_t n = NIL;    // our node, once it holds the message
        uint64_t mine = 0;   // and its word
        bool reclaimed = false;
        uint32_t t;
        while (back(t)) {
            if (n == NIL) {
                n = claim(t);
                if (n != NIL) {
                    mine = node_word(0, FILLING, me_->number());
                    data_[n] = value;
                } else if (!reclaimed) {
                    reclaim();
                    reclaimed = true;
                } else {
                    return false;
                }
                continue;    // that took a while: look at tail again
            }
            const uint64_t queued = node_word(t, QUEUED, me_->number());
            if (!cas(nodes_[n], mine, queued)) {
                n = NIL;     // our lock was lost and the node taken from us
                continue;
            }
            mine = queued;
            if (cas(slot(t), slot_word(t, NIL), slot_word(t + 1, n))) {
                advance(header_->tail, t);
                return true;
            }
        }
        if (n != NIL) cas(nodes_[n], mine, FREE);
        return false;
    }

    // Pop; nullopt if the queue is empty.
    [[nodiscard]] std::optional<T> pop() {
        Front f;
        while (front(f)) {
            const uint32_t n = index_of(f.slot);
            const uint64_t mine = node_word(f.turn, TAKEN, me_->number());
            if (!cas(nodes_[n], f.node, mine)) continue;  // someone was faster
            finish(f.turn, f.slot);
            T value = data_[n];
            if (cas(nodes_[n], mine, FREE)) return value;
            // Our lock was lost and the node reused, so the copy is worthless.
        }
        return std::nullopt;
    }

    bool empty() const {
        Front f;
        return !front(f);
    }

    bool full() const {
        uint32_t t;
        return !back(t);
    }

    // Messages waiting. Exact when nobody else is active.
    size_t size() const {
        uint32_t t;
        Front f;
        back(t);
        front(f);
        return static_cast<int32_t>(t - f.turn) < 0 ? 0 : t - f.turn;
    }

    size_t capacity() const { return header_->capacity; }

private:
    // A free node is the word 0. The turn of a node being filled is 0.
    static constexpr uint64_t FREE = 0;
    enum State : uint32_t { FILLING = 1, QUEUED = 2, TAKEN = 3 };

    static constexpr uint64_t slot_word(uint32_t turn, uint32_t node) {
        return (static_cast<uint64_t>(turn) << 32) | node;
    }
    static constexpr uint64_t node_word(uint32_t turn, State state, uint32_t peer) {
        return (static_cast<uint64_t>(turn) << 32) | (static_cast<uint32_t>(state) << 30) | peer;
    }
    static constexpr uint32_t turn_of(uint64_t word) { return static_cast<uint32_t>(word >> 32); }
    static constexpr uint32_t index_of(uint64_t slot) { return static_cast<uint32_t>(slot); }
    static constexpr uint32_t state_of(uint64_t node) { return static_cast<uint32_t>(node) >> 30; }
    static constexpr uint32_t peer_of(uint64_t node) { return static_cast<uint32_t>(node) & detail::Peer::MAX; }
    static constexpr bool is_queued(uint64_t node, uint32_t turn) {
        return state_of(node) == QUEUED && turn_of(node) == turn;
    }

    // ---- single steps ----

    static uint64_t load(const std::atomic<uint64_t>& word) {
        return word.load(std::memory_order_acquire);
    }
    // Release, so that the copy into or out of a node comes before the word
    // that gives the node away; acquire, so that it comes after the word that
    // got it.
    static bool cas(std::atomic<uint64_t>& word, uint64_t from, uint64_t to) {
        return word.compare_exchange_strong(from, to, std::memory_order_acq_rel,
                                            std::memory_order_acquire);
    }
    // Head and tail move by one, whoever gets there first.
    static void advance(std::atomic<uint32_t>& counter, uint32_t from) {
        counter.compare_exchange_strong(from, from + 1, std::memory_order_acq_rel,
                                        std::memory_order_relaxed);
    }

    // ---- the two ends ----

    // Turn t is over: empty its slot and move head on.
    void finish(uint32_t t, uint64_t seen) const {
        cas(slot(t), seen, slot_word(t + header_->capacity, NIL));
        advance(header_->head, t);
    }

    // Find the turn of the next push. False if the queue is full.
    bool back(uint32_t& turn) const {
        for (;;) {
            const uint32_t t = turn = header_->tail.load(std::memory_order_acquire);
            const uint64_t seen = load(slot(t));
            if (seen == slot_word(t, NIL)) return true;
            if (static_cast<int32_t>(turn_of(seen) - t) > 0) {
                advance(header_->tail, t);        // turn t was pushed already
                continue;
            }
            // The slot still holds the message of one round ago.
            const uint32_t before = t - header_->capacity;
            if (is_queued(load(nodes_[index_of(seen)]), before)) return false;
            finish(before, seen);
        }
    }

    struct Front {
        uint32_t turn;
        uint64_t slot;
        uint64_t node;
    };

    // Find the next message to pop. False if the queue is empty.
    bool front(Front& f) const {
        for (;;) {
            f.turn = header_->head.load(std::memory_order_acquire);
            f.slot = load(slot(f.turn));
            const auto ahead = static_cast<int32_t>(turn_of(f.slot) - f.turn);
            if (ahead <= 0) return false;
            if (ahead > 1 || index_of(f.slot) == NIL) {
                advance(header_->head, f.turn);   // this turn is over
                continue;
            }
            f.node = load(nodes_[index_of(f.slot)]);
            if (is_queued(f.node, f.turn)) return true;
            finish(f.turn, f.slot);               // taken, but the slot not yet emptied
        }
    }

    // ---- nodes ----

    // Take a free node and become its owner, in one step. Messages mostly
    // leave in the order they came, so the first node we look at is mostly free.
    uint32_t claim(uint32_t t) {
        const uint64_t mine = node_word(0, FILLING, me_->number());
        for (uint32_t i = 0; i < header_->capacity; ++i) {
            const uint32_t n = (t + i) & (header_->capacity - 1);
            if (load(nodes_[n]) == FREE && cas(nodes_[n], FREE, mine)) return n;
        }
        return NIL;
    }

    bool is_linked(uint32_t n, uint64_t node) const {
        const uint32_t t = turn_of(node);
        return state_of(node) == QUEUED && load(slot(t)) == slot_word(t + 1, n);
    }

    // Is a process that has ended the last to have had this node?
    bool is_abandoned(uint64_t node) const {
        return node != FREE && peer_of(node) != me_->number() && me_->gone(peer_of(node));
    }

    // Free the nodes that dead processes held.
    void reclaim() {
        for (uint32_t n = 0; n < header_->capacity; ++n) {
            const uint64_t node = load(nodes_[n]);
            // Look at the slot again once the owner is known to be dead: it may
            // have linked its message after we looked, and then the message counts.
            if (!is_linked(n, node) && is_abandoned(node) && !is_linked(n, node)) {
                cas(nodes_[n], node, FREE);
            }
        }
    }

    // Layout: [Header(16)][data: T*capacity][pad to 8][slot: u64*capacity][node: u64*capacity]
    static constexpr size_t slots_offset(size_t capacity) {
        return align_up(sizeof(T) * capacity, 8);
    }
    static constexpr size_t layout_size(size_t capacity) {
        return sizeof(Header) + slots_offset(capacity)
             + 2 * sizeof(std::atomic<uint64_t>) * capacity;
    }

    void bind_sections() {
        data_ = reinterpret_cast<T*>(reinterpret_cast<char*>(header_) + sizeof(Header));
        slots_ = reinterpret_cast<std::atomic<uint64_t>*>(
            reinterpret_cast<char*>(data_) + slots_offset(header_->capacity));
        nodes_ = slots_ + header_->capacity;
    }

    std::atomic<uint64_t>& slot(uint32_t turn) const {
        return slots_[turn & (header_->capacity - 1)];
    }

    Header* header_;
    T* data_;
    std::atomic<uint64_t>* slots_;
    std::atomic<uint64_t>* nodes_;
    const detail::Peer* me_;
};

} // namespace zeroipc
