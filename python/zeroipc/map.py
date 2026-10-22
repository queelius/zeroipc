"""
Lock-free hash map in shared memory.

Binary compatible with the C++ zeroipc::Map<K, V> for integral keys: same
header, same naturally aligned entry layout, same multiplicative hash and
probe order. The algorithm (a slot, once claimed, is bound to its key
forever) lives in _open_address.py, shared with Set.

Limitations:
- Every distinct key ever inserted keeps a slot until clear(); churning
  through ever-new keys eventually fills the map even when size() is small.
  Erase + re-insert of the same keys does not consume slots.
- find() can tear a value against a concurrent update of the same key; it
  never returns another key's value.
- Only integral keys hash identically in C++ and Python.
- Pure-Python atomics are not cross-process (see _open_address.py).
"""

from typing import Optional, TypeVar, Generic, Union

import numpy as np

from .memory import Memory
from . import _open_address as _oa

K = TypeVar('K')
V = TypeVar('V')


class Map(Generic[K, V]):
    """
    Lock-free hash map in shared memory using linear probing.

    Keys and values must have consistent binary representations across
    processes (the caller specifies the dtypes; nothing is stored but sizes).
    """

    # Entry states
    EMPTY = _oa.EMPTY
    OCCUPIED = _oa.OCCUPIED
    DELETED = _oa.DELETED
    INSERTING = _oa.INSERTING

    def __init__(self, memory: Memory, name: str,
                 capacity: Optional[int] = None,
                 key_dtype: Optional[Union[np.dtype, str, type]] = None,
                 value_dtype: Optional[Union[np.dtype, str, type]] = None):
        """
        Create or open a hash map.

        Args:
            memory: Shared memory instance
            name: Map name
            capacity: Number of slots (required for creation)
            key_dtype: Key data type
            value_dtype: Value data type

        Raises:
            ValueError: If required parameters are missing or the stored
                layout is invalid
            TypeError: If data types are not specified
            RuntimeError: If the stored key/value sizes do not match
        """
        if len(name) > 31:
            raise ValueError("Name too long (max 31 characters)")
        if key_dtype is None or value_dtype is None:
            raise TypeError("key_dtype and value_dtype are required")

        self.memory = memory
        self.name = name
        self._table = _oa.OpenAddressTable(memory, name, capacity,
                                           key_dtype, value_dtype, "Map")
        self.key_dtype = self._table.key_dtype
        self.value_dtype = self._table.value_dtype
        self.key_size = self._table.key_size
        self.value_size = self._table.value_size
        self.entry_size = self._table.stride
        self.offset = self._table.offset

    @property
    def capacity(self) -> int:
        return self._table.capacity

    def _value_bytes(self, value: V) -> bytes:
        return np.array([value], dtype=self.value_dtype).tobytes()

    def insert(self, key: K, value: V) -> bool:
        """
        Insert or update a key-value pair.

        Returns:
            True on success; False if the key has no slot and none is left
            in its probe chain, or a crashed peer's stuck slot blocks it.
        """
        r = self._table.insert(key, self._value_bytes(value), assign=True)
        return r in (_oa.INSERTED, _oa.UPDATED)

    put = insert

    def find(self, key: K) -> Optional[V]:
        """Value for key, or None if absent."""
        slot = self._table.find_slot(key)
        return None if slot is None else self._table.read_value(slot)

    get = find

    def erase(self, key: K) -> bool:
        """Remove key (its slot stays bound to it). True if it was present."""
        return self._table.erase(key)

    remove = erase

    def contains(self, key: K) -> bool:
        """Check if key exists in map."""
        return self._table.find_slot(key) is not None

    __contains__ = contains

    def size(self) -> int:
        """Get current number of elements."""
        return self._table.size()

    def empty(self) -> bool:
        """Check if map is empty."""
        return self.size() == 0

    def clear(self) -> None:
        """
        Remove all entries and unbind every slot.

        Warning: not safe with concurrent operations in any process.
        """
        self._table.clear()

    def __getitem__(self, key: K) -> V:
        """Get value by key (dict-like interface)."""
        value = self.find(key)
        if value is None:
            raise KeyError(key)
        return value

    def __setitem__(self, key: K, value: V) -> None:
        """Set value by key (dict-like interface)."""
        if not self.insert(key, value):
            raise RuntimeError("Map is full")

    def __delitem__(self, key: K) -> None:
        """Delete key (dict-like interface)."""
        if not self.erase(key):
            raise KeyError(key)
