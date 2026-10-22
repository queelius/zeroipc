#pragma once

#include "memory.h"
#include "detail/open_address_table.h"
#include <optional>

namespace zeroipc {

/**
 * Lock-free hash map in shared memory (open addressing, linear probing).
 *
 * A slot, once claimed, is bound to its key forever: erase marks it
 * DELETED but keeps the key, and re-inserting that key revives the same
 * slot. This is what makes the CAS-based operations ABA-free and keeps
 * each key in at most one slot; see detail/open_address_table.h for the
 * state machine and the invariant argument.
 *
 * Trade-off: every distinct key ever inserted keeps its slot until
 * clear(). Erase + re-insert churn of the same keys costs nothing, but
 * churning through ever-new keys eventually fills the table (insert
 * returns false) even when size() is small. clear() requires quiescence.
 *
 * Limitation: find() can tear a value against a concurrent update of the
 * same key (it copies the value with a plain read). It can never return
 * another key's value.
 *
 * Cross-language: only integral keys hash identically in every language
 * (multiplicative hash, see SPECIFICATION.md). Other key types hash via
 * std::hash, which is implementation-defined.
 *
 * Hooks is a test-only policy (cpp/tests/slot_hooks.h); the default is a
 * no-op that compiles away.
 */
template<typename K, typename V, typename Hooks = detail::NoSlotHooks>
class Map {
    using Table = detail::OpenAddressTable<K, V, Hooks>;

public:
    static_assert(sizeof(V) <= 8,
                  "Value type must be <= 8 bytes for lock-free atomic updates");

    using Entry = typename Table::Entry;    // {atomic<u32> state; K key; V value;}
    using Header = typename Table::Header;  // {size, capacity, key_size, value_size}

    static constexpr uint32_t EMPTY = Table::EMPTY;
    static constexpr uint32_t OCCUPIED = Table::OCCUPIED;
    static constexpr uint32_t DELETED = Table::DELETED;
    static constexpr uint32_t INSERTING = Table::INSERTING;
    static constexpr int MAX_SPINS = Table::MAX_SPINS;

    // Create new map
    Map(Memory& memory, std::string_view name, size_t capacity)
        : table_(memory, name, capacity, "Map") {}

    // Open existing map
    Map(Memory& memory, std::string_view name)
        : table_(memory, name, "Map") {}

    // Insert or update. Fails when the key has no slot and its probe chain
    // has no EMPTY slot left, or when a crashed peer's stuck slot sits in
    // the chain (claiming past it could duplicate the key).
    [[nodiscard]] bool insert(const K& key, const V& value) {
        auto r = table_.insert(key, value, /*assign=*/true);
        return r == Table::InsertResult::Inserted || r == Table::InsertResult::Updated;
    }

    [[nodiscard]] std::optional<V> find(const K& key) const { return table_.find(key); }
    [[nodiscard]] bool contains(const K& key) const { return table_.contains(key); }

    // Remove key (its slot stays bound to it, marked DELETED)
    [[nodiscard]] bool erase(const K& key) { return table_.erase(key); }

    [[nodiscard]] size_t size() const { return table_.size(); }
    [[nodiscard]] size_t capacity() const { return table_.capacity(); }
    [[nodiscard]] bool empty() const { return size() == 0; }

    // Remove all entries and unbind every slot. Not safe with concurrent
    // operations in any process.
    void clear() { table_.clear(); }

private:
    // The entry is exactly the plain C struct; the shared table must not
    // change its layout.
    struct LayoutRef { std::atomic<uint32_t> state; K key; V value; };
    static_assert(sizeof(Entry) == sizeof(LayoutRef) && alignof(Entry) == alignof(LayoutRef),
                  "Map entry layout changed");

    Table table_;
};

} // namespace zeroipc
