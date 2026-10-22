#pragma once

#include "memory.h"
#include "detail/open_address_table.h"

namespace zeroipc {

/**
 * Lock-free hash set in shared memory: the Map engine with no value bytes
 * (detail::OpenAddressTable<T, NoValue>). Same slot-bound-to-key rules,
 * invariant and trade-off as Map: an erased element keeps its slot and is
 * revived there on re-insert; ever-new elements consume slots until
 * clear(), which requires quiescence.
 *
 * Layout: header {size, capacity, elem_size, reserved = 0}, entries
 * {atomic<u32> state; T value;}.
 */
template<typename T, typename Hooks = detail::NoSlotHooks>
class Set {
    using Table = detail::OpenAddressTable<T, detail::NoValue, Hooks>;

public:
    using Entry = typename Table::Entry;    // {atomic<u32> state; T key;}
    using Header = typename Table::Header;  // value_size is the reserved word (0)

    static constexpr uint32_t EMPTY = Table::EMPTY;
    static constexpr uint32_t OCCUPIED = Table::OCCUPIED;
    static constexpr uint32_t DELETED = Table::DELETED;
    static constexpr uint32_t INSERTING = Table::INSERTING;
    static constexpr int MAX_SPINS = Table::MAX_SPINS;

    // Create new set
    Set(Memory& memory, std::string_view name, size_t capacity)
        : table_(memory, name, capacity, "Set") {}

    // Open existing set
    Set(Memory& memory, std::string_view name)
        : table_(memory, name, "Set") {}

    // Insert element; false if already present, the table is full, or a
    // crashed peer's stuck slot blocks the probe chain.
    [[nodiscard]] bool insert(const T& value) {
        return table_.insert(value, detail::NoValue{}, /*assign=*/false) ==
               Table::InsertResult::Inserted;
    }

    [[nodiscard]] bool contains(const T& value) const { return table_.contains(value); }
    [[nodiscard]] bool erase(const T& value) { return table_.erase(value); }

    [[nodiscard]] size_t size() const { return table_.size(); }
    [[nodiscard]] size_t capacity() const { return table_.capacity(); }
    [[nodiscard]] bool empty() const { return size() == 0; }

    // Remove all elements and unbind every slot. Not safe with concurrent
    // operations in any process.
    void clear() { table_.clear(); }

private:
    // The NoValue payload must not add bytes: the entry is exactly
    // {atomic<u32> state; T value;}.
    struct LayoutRef { std::atomic<uint32_t> state; T value; };
    static_assert(sizeof(Entry) == sizeof(LayoutRef) && alignof(Entry) == alignof(LayoutRef),
                  "Set entry layout changed");

    Table table_;
};

} // namespace zeroipc
