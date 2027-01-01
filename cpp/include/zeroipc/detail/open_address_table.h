#pragma once

#include "../memory.h"
#include "hash.h"
#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>

namespace zeroipc::detail {

/// Payload type for a table that stores keys only (Set). Empty, and declared
/// [[no_unique_address]] in the entry, so it occupies no bytes.
struct NoValue {};

/// Points inside a table operation where a test can park a thread to force
/// a specific interleaving (see cpp/tests/slot_hooks.h).
enum class SlotHook {
    BeforeClaim,   // insert: about to CAS a fresh slot EMPTY -> INSERTING
    BeforeRebind,  // insert: about to CAS the key's own slot -> INSERTING
    BeforeErase,   // erase:  about to CAS the key's slot OCCUPIED -> DELETED
    BeforeRead,    // find:   matched the key, about to copy the value
};

/// Production hook policy: every call compiles away.
struct NoSlotHooks {
    static void at(SlotHook, size_t) noexcept {}
};

/**
 * Lock-free open-addressing hash table with linear probing: the shared
 * engine behind Map<K, V> (V = value type) and Set<T> (V = NoValue).
 *
 * Binary layout:
 *   Header { atomic<u32> size; u32 capacity; u32 key_size; u32 value_size; }
 *   Entry  { atomic<u32> state; K key; V value; }   (natural C alignment)
 * value_size is sizeof(V) for a Map and 0 for a Set, where the word is the
 * spec's `reserved` field. The Set entry has no value bytes at all.
 *
 * Slot lifecycle. A slot, once claimed, is bound to its key forever:
 *
 *   EMPTY -> INSERTING -> OCCUPIED <-> DELETED
 *   OCCUPIED -> INSERTING -> OCCUPIED     (value update)
 *   DELETED  -> INSERTING -> OCCUPIED     (re-insert of the same key)
 *
 * Only the first claim (EMPTY -> INSERTING) writes the key; afterwards the
 * key bytes never change, including while DELETED. A slot returns to EMPTY
 * only through clear(), which requires quiescence (no concurrent operation
 * in any process).
 *
 * Invariant: each key occupies at most one slot. A fresh slot is claimed
 * only at the first EMPTY slot of the key's probe chain, after every
 * earlier slot was observed settled (OCCUPIED/DELETED) with a different
 * key; INSERTING slots are waited out first because their key may be the
 * one being inserted. Earlier slots can never become EMPTY again nor change
 * key, so the "first EMPTY" index of a chain only moves forward, and two
 * inserters of the same key race for the same EMPTY slot: the CAS loser
 * re-examines that slot, finds its key, and updates it. Because a slot's
 * key cannot change, a CAS that matched a slot by key can never act on a
 * different key's entry (no ABA in erase, update or find).
 *
 * Trade-off: erase + re-insert of the same key reuses its slot, but every
 * distinct key ever inserted keeps a slot until clear(). A workload that
 * churns through ever-new keys eventually fills the table (insert returns
 * false) even when size() is small.
 *
 * Crashed peers: a slot left INSERTING by a dead process is waited out for
 * at most MAX_SPINS yields. Insert then fails (the ghost may have been
 * writing the same key, so claiming further along could duplicate it);
 * find/erase skip the slot, which is exact unless the ghost's key is the
 * one looked up.
 *
 * Limitation: find copies the value with a plain read, so it can tear
 * against a concurrent update of the same key for values wider than the
 * hardware's single-copy atomicity. It never returns another key's value.
 */
template<typename K, typename V, typename Hooks = NoSlotHooks>
class OpenAddressTable {
public:
    static_assert(std::is_trivially_copyable_v<K>,
                  "Key type must be trivially copyable for shared memory");
    static_assert(std::is_trivially_copyable_v<V>,
                  "Value type must be trivially copyable for shared memory");
    static_assert(alignof(K) <= MAX_ELEM_ALIGN && alignof(V) <= MAX_ELEM_ALIGN,
                  "Key/Value alignment exceeds the 8-byte guarantee of shared memory layout");

    struct Entry {
        std::atomic<uint32_t> state;
        K key;
        [[no_unique_address]] V value;
    };

    struct Header {
        std::atomic<uint32_t> size;   // Current number of OCCUPIED entries
        uint32_t capacity;            // Total number of slots
        uint32_t key_size;
        uint32_t value_size;          // sizeof(V); 0 (reserved) for a key-only table
    };
    static_assert(sizeof(Header) == 16, "Header must keep the entry array 8-aligned");

    static constexpr uint32_t EMPTY = 0;
    static constexpr uint32_t OCCUPIED = 1;
    static constexpr uint32_t DELETED = 2;
    static constexpr uint32_t INSERTING = 3;

    // Bound on waiting for a slot stuck in INSERTING (a crashed peer can
    // leave it that way forever). Python's Map/Set use the same bound.
    static constexpr int MAX_SPINS = 10000;

    static constexpr uint32_t kValueSize = std::is_empty_v<V> ? 0 : sizeof(V);

    enum class InsertResult { Inserted, Updated, Present, Full, Busy };

    // Create a new table
    OpenAddressTable(Memory& memory, std::string_view name, size_t capacity,
                     const char* kind) {
        if (capacity == 0) {
            throw std::invalid_argument(std::string(kind) + " capacity must be greater than 0");
        }
        if (capacity > UINT32_MAX ||
            capacity > (SIZE_MAX - sizeof(Header)) / sizeof(Entry)) {
            throw std::overflow_error(std::string(kind) + " capacity too large");
        }

        size_t offset = memory.allocate(name, sizeof(Header) + sizeof(Entry) * capacity);
        header_ = memory.ptr_at<Header>(offset);
        header_->size.store(0, std::memory_order_relaxed);
        header_->capacity = static_cast<uint32_t>(capacity);
        header_->key_size = sizeof(K);
        header_->value_size = kValueSize;

        entries_ = reinterpret_cast<Entry*>(reinterpret_cast<char*>(header_) + sizeof(Header));
        for (size_t i = 0; i < capacity; ++i) {
            entries_[i].state.store(EMPTY, std::memory_order_relaxed);
        }
    }

    // Open an existing table
    OpenAddressTable(Memory& memory, std::string_view name, const char* kind) {
        size_t offset, size;
        if (!memory.find(name, offset, size)) {
            throw std::runtime_error(std::string(kind) + " not found: " + std::string(name));
        }
        header_ = memory.ptr_at<Header>(offset);
        if (header_->key_size != sizeof(K) || header_->value_size != kValueSize) {
            throw std::runtime_error("Type size mismatch");
        }
        // Every later access trusts capacity: zero would divide by zero in
        // home_slot, and the slot array must fit the reserved space.
        if (header_->capacity == 0 ||
            sizeof(Header) + sizeof(Entry) * size_t{header_->capacity} > size) {
            throw std::runtime_error(std::string(kind) + " layout exceeds its table entry");
        }
        entries_ = reinterpret_cast<Entry*>(reinterpret_cast<char*>(header_) + sizeof(Header));
    }

    // Insert `key` with `value`. If the key is present: overwrite its value
    // when `assign`, otherwise leave it and report Present.
    [[nodiscard]] InsertResult insert(const K& key, const V& value, bool assign) {
        const size_t home = home_slot(key);
        size_t i = 0;
        for (;;) {
            Probe p = probe(key, home, i, /*skip_stuck=*/false);
            i = p.pos;
            if (p.kind == Probe::Full) return InsertResult::Full;
            if (p.kind == Probe::Busy) return InsertResult::Busy;

            Entry& e = entries_[p.slot];
            uint32_t expected = p.state;

            if (p.kind == Probe::Match) {
                // The key's own slot: update (OCCUPIED) or revive (DELETED).
                if (expected == OCCUPIED && !assign) return InsertResult::Present;
                Hooks::at(SlotHook::BeforeRebind, p.slot);
                if (e.state.compare_exchange_strong(expected, INSERTING,
                                                    std::memory_order_acquire,
                                                    std::memory_order_relaxed)) {
                    e.value = value;
                    bool revived = p.state == DELETED;
                    // Count before publishing, so an eraser that sees
                    // OCCUPIED never drives size below zero.
                    if (revived) header_->size.fetch_add(1, std::memory_order_relaxed);
                    e.state.store(OCCUPIED, std::memory_order_release);
                    return revived ? InsertResult::Inserted : InsertResult::Updated;
                }
                continue;  // erased/updated under us: re-examine this slot
            }

            // First EMPTY slot of the chain: the key is absent. Claim it.
            Hooks::at(SlotHook::BeforeClaim, p.slot);
            if (e.state.compare_exchange_strong(expected, INSERTING,
                                                std::memory_order_acquire,
                                                std::memory_order_relaxed)) {
                e.key = key;
                e.value = value;
                header_->size.fetch_add(1, std::memory_order_relaxed);
                e.state.store(OCCUPIED, std::memory_order_release);
                return InsertResult::Inserted;
            }
            // Another inserter claimed it, possibly for this very key.
            // Every earlier slot is permanently bound to another key, so
            // re-examining this slot is equivalent to a full rescan.
        }
    }

    [[nodiscard]] std::optional<V> find(const K& key) const {
        Probe p = probe(key, home_slot(key), 0, /*skip_stuck=*/true);
        if (p.kind != Probe::Match || p.state != OCCUPIED) return std::nullopt;
        Hooks::at(SlotHook::BeforeRead, p.slot);
        return entries_[p.slot].value;
    }

    [[nodiscard]] bool contains(const K& key) const {
        Probe p = probe(key, home_slot(key), 0, /*skip_stuck=*/true);
        return p.kind == Probe::Match && p.state == OCCUPIED;
    }

    [[nodiscard]] bool erase(const K& key) {
        const size_t home = home_slot(key);
        size_t i = 0;
        for (;;) {
            Probe p = probe(key, home, i, /*skip_stuck=*/true);
            i = p.pos;
            if (p.kind != Probe::Match || p.state != OCCUPIED) return false;

            Hooks::at(SlotHook::BeforeErase, p.slot);
            uint32_t expected = OCCUPIED;
            if (entries_[p.slot].state.compare_exchange_strong(expected, DELETED,
                                                               std::memory_order_acq_rel,
                                                               std::memory_order_relaxed)) {
                header_->size.fetch_sub(1, std::memory_order_relaxed);
                return true;
            }
            // Another eraser won (now DELETED: report absent) or an updater
            // holds the slot (wait it out, then erase). The slot is still
            // this key's either way, so re-examine it.
        }
    }

    [[nodiscard]] size_t size() const { return header_->size.load(std::memory_order_relaxed); }
    [[nodiscard]] size_t capacity() const { return header_->capacity; }

    // Unbind every slot. Requires quiescence: no operation may run
    // concurrently in any process, since a slot's key changes afterwards.
    void clear() {
        for (size_t i = 0; i < header_->capacity; ++i) {
            entries_[i].state.store(EMPTY, std::memory_order_relaxed);
        }
        header_->size.store(0, std::memory_order_relaxed);
    }

private:
    Header* header_ = nullptr;
    Entry* entries_ = nullptr;

    struct Probe {
        enum Kind { Match, Empty, Full, Busy } kind;
        size_t pos;     // offset along the probe chain
        size_t slot;    // entry index
        uint32_t state; // settled state observed at the slot
    };

    size_t home_slot(const K& key) const {
        return trivial_hash(key) % header_->capacity;
    }

    // Walk the chain of `key` from offset `from`, stopping at the key's own
    // slot (Match), the first EMPTY slot (Empty), or the end of the table
    // (Full). INSERTING slots are waited out, since their key is unknown
    // until published; on a stuck slot either skip it or report Busy.
    Probe probe(const K& key, size_t home, size_t from, bool skip_stuck) const {
        const size_t cap = header_->capacity;
        for (size_t i = from; i < cap; ++i) {
            size_t slot = home + i < cap ? home + i : home + i - cap;
            const Entry& e = entries_[slot];

            uint32_t state = e.state.load(std::memory_order_acquire);
            for (int spins = 0; state == INSERTING && spins < MAX_SPINS; ++spins) {
                std::this_thread::yield();
                state = e.state.load(std::memory_order_acquire);
            }

            if (state == INSERTING) {
                if (skip_stuck) continue;
                return {Probe::Busy, i, slot, state};
            }
            if (state == EMPTY) return {Probe::Empty, i, slot, state};
            // OCCUPIED or DELETED: the key is published and immutable.
            if (trivial_equal(e.key, key)) return {Probe::Match, i, slot, state};
        }
        return {Probe::Full, cap, 0, 0};
    }
};

} // namespace zeroipc::detail
