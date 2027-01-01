#pragma once

#include "memory.h"
#include <atomic>
#include <optional>

namespace zeroipc {

/**
 * Lock-free bounded LIFO stack (format v3).
 *
 * Nodes live in a fixed array and are linked by index through a parallel
 * `next` array. Two Treiber lists share them: `head` (the items, top first)
 * and `free` (unused nodes). Each list word packs a 32-bit tag above a
 * 32-bit node index; every successful CAS increments the tag, so a node that
 * is popped and re-pushed between a load and a CAS cannot be mistaken for an
 * unchanged list (ABA).
 *
 *   push: take a node from `free`, write the payload, link it onto `head`
 *   pop:  unlink a node from `head`, copy the payload, return it to `free`
 *
 * Each step is a single CAS on a single word, so no operation ever waits for
 * another: a peer that is slow, preempted or crashed cannot block anyone. A
 * peer that dies between the two steps of push or pop leaks that one node
 * (and, mid-pop, its item); the stack stays consistent and usable.
 */
template<typename T>
class Stack {
public:
    static_assert(std::is_trivially_copyable_v<T>,
                  "T must be trivially copyable for shared memory");
    static_assert(alignof(T) <= MAX_ELEM_ALIGN,
                  "T alignment exceeds the 8-byte guarantee of shared memory layout");
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "Stack requires lock-free 64-bit atomics");

    struct Header {
        std::atomic<uint64_t> head;   // item list:      (tag << 32) | node
        std::atomic<uint64_t> free;   // free-node list: (tag << 32) | node
        uint32_t capacity;
        uint32_t elem_size;
        std::atomic<int32_t> count;   // items; see size()
        uint32_t reserved;
    };
    static_assert(sizeof(Header) == 32, "Stack header must be 32 bytes");

    static constexpr uint32_t NIL = 0xFFFFFFFFu;  // end-of-list node index

    // Create new stack
    Stack(Memory& memory, std::string_view name, size_t capacity) {
        // count is an int32, and NIL must never be a valid node index.
        if (capacity == 0 || capacity > static_cast<size_t>(INT32_MAX)) {
            throw std::invalid_argument("Stack capacity must be in [1, INT32_MAX]");
        }

        size_t offset = memory.allocate(name, layout_size(capacity));
        header_ = memory.ptr_at<Header>(offset);

        header_->capacity = static_cast<uint32_t>(capacity);
        header_->elem_size = sizeof(T);
        header_->reserved = 0;
        header_->count.store(0, std::memory_order_relaxed);
        bind_sections();

        // Every node starts on the free list, in index order.
        for (uint32_t i = 0; i < capacity; ++i) {
            next_[i].store(i + 1 < capacity ? i + 1 : NIL, std::memory_order_relaxed);
        }
        header_->head.store(pack(0, NIL), std::memory_order_relaxed);
        header_->free.store(pack(0, 0), std::memory_order_release);
    }

    // Open existing stack
    Stack(Memory& memory, std::string_view name) {
        size_t offset, size;
        if (!memory.find(name, offset, size)) {
            throw std::runtime_error("Stack not found: " + std::string(name));
        }

        header_ = memory.ptr_at<Header>(offset);

        if (header_->elem_size != sizeof(T)) {
            throw std::runtime_error("Type size mismatch");
        }

        // Every later access trusts capacity; it must describe a layout
        // that fits inside the space the table actually reserved.
        if (header_->capacity == 0 ||
            header_->capacity > static_cast<uint32_t>(INT32_MAX) ||
            layout_size(header_->capacity) > size) {
            throw std::runtime_error("Stack layout exceeds its table entry");
        }

        bind_sections();
    }

    // Push; false if the stack is full.
    bool push(const T& value) {
        uint32_t node = take(header_->free);
        if (node == NIL) {
            return false;
        }
        // Counted before linking (and uncounted after unlinking in pop), so
        // count never drops below the number of linked items.
        header_->count.fetch_add(1, std::memory_order_relaxed);
        data_[node] = value;
        give(header_->head, node);
        return true;
    }

    // Pop; nullopt if the stack is empty.
    std::optional<T> pop() {
        uint32_t node = take(header_->head);
        if (node == NIL) {
            return std::nullopt;
        }
        T value = data_[node];
        header_->count.fetch_sub(1, std::memory_order_relaxed);
        give(header_->free, node);
        return value;
    }

    // Peek at the top item without removing it.
    //
    // Seqlock-style: copy the head node's payload, then confirm that head
    // (tag included) did not change. An unchanged head means the node was
    // never unlinked, so nobody could have been rewriting its payload. If
    // head moved, the copy may be torn and is discarded.
    std::optional<T> top() const {
        for (;;) {
            uint64_t seen = header_->head.load(std::memory_order_acquire);
            uint32_t node = index_of(seen);
            if (node == NIL) {
                return std::nullopt;
            }
            T value = data_[node];
            std::atomic_thread_fence(std::memory_order_acquire);
            if (header_->head.load(std::memory_order_relaxed) == seen) {
                return value;
            }
        }
    }

    bool empty() const {
        return index_of(header_->head.load(std::memory_order_acquire)) == NIL;
    }

    bool full() const {
        return index_of(header_->free.load(std::memory_order_acquire)) == NIL;
    }

    // Number of items. Exact when quiescent; under concurrency it may count
    // an item whose push or pop is still in flight.
    size_t size() const {
        int32_t n = header_->count.load(std::memory_order_acquire);
        return n < 0 ? 0 : static_cast<size_t>(n);
    }

    size_t capacity() const { return header_->capacity; }

private:
    // Layout: [Header(32)][data: T*capacity][pad to 8][next: uint32*capacity].
    static constexpr size_t next_offset(size_t capacity) {
        return align_up(sizeof(T) * capacity, 8);
    }
    static constexpr size_t layout_size(size_t capacity) {
        return sizeof(Header) + next_offset(capacity)
             + sizeof(std::atomic<uint32_t>) * capacity;
    }

    static constexpr uint64_t pack(uint32_t tag, uint32_t node) {
        return (static_cast<uint64_t>(tag) << 32) | node;
    }
    static constexpr uint32_t index_of(uint64_t word) {
        return static_cast<uint32_t>(word);
    }
    static constexpr uint32_t tag_of(uint64_t word) {
        return static_cast<uint32_t>(word >> 32);
    }

    void bind_sections() {
        data_ = reinterpret_cast<T*>(
            reinterpret_cast<char*>(header_) + sizeof(Header));
        next_ = reinterpret_cast<std::atomic<uint32_t>*>(
            reinterpret_cast<char*>(data_) + next_offset(header_->capacity));
    }

    // Unlink the first node of a list; NIL if the list is empty. The acquire
    // on success pairs with the release in give(), making the node's payload
    // and link visible to the new owner.
    uint32_t take(std::atomic<uint64_t>& list) const {
        uint64_t old = list.load(std::memory_order_acquire);
        for (;;) {
            uint32_t node = index_of(old);
            if (node == NIL) {
                return NIL;
            }
            uint32_t after = next_[node].load(std::memory_order_relaxed);
            if (list.compare_exchange_weak(
                    old, pack(tag_of(old) + 1, after),
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return node;
            }
        }
    }

    // Link an owned node at the front of a list. The release publishes the
    // node's payload (and our reads of it) to whoever takes it next.
    void give(std::atomic<uint64_t>& list, uint32_t node) const {
        uint64_t old = list.load(std::memory_order_relaxed);
        for (;;) {
            next_[node].store(index_of(old), std::memory_order_relaxed);
            if (list.compare_exchange_weak(
                    old, pack(tag_of(old) + 1, node),
                    std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    Header* header_;
    T* data_;
    std::atomic<uint32_t>* next_;
};

} // namespace zeroipc
