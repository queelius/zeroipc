"""
Lock-free hash set in shared memory.

Binary compatible with the C++ zeroipc::Set<T> for integral elements:
header {size, capacity, elem_size, reserved = 0} and entries
{u32 state; T value;} with no value bytes. Shares the Map engine
(_open_address.py) and its slot-bound-to-key rules: an erased element
keeps its slot and is revived there on re-insert; ever-new elements
consume slots until clear().
"""

from typing import Optional, TypeVar, Union

import numpy as np

from .memory import Memory
from . import _open_address as _oa

T = TypeVar('T')


class Set:
    """
    Lock-free hash set in shared memory, providing a set interface for
    storing unique elements.
    """

    EMPTY = _oa.EMPTY
    OCCUPIED = _oa.OCCUPIED
    DELETED = _oa.DELETED
    INSERTING = _oa.INSERTING

    def __init__(self, memory: Memory, name: str,
                 capacity: Optional[int] = None,
                 dtype: Optional[Union[np.dtype, str, type]] = None):
        """
        Create or open a hash set.

        Args:
            memory: Shared memory instance
            name: Set name
            capacity: Number of slots (required for creation)
            dtype: Element data type

        Raises:
            ValueError: If required parameters are missing or the stored
                layout is invalid
            TypeError: If data type is not specified
            RuntimeError: If the stored element size does not match
        """
        if dtype is None:
            raise TypeError("dtype is required")

        self.memory = memory
        self.name = name
        self._table = _oa.OpenAddressTable(memory, name, capacity, dtype, None, "Set")
        self.dtype = self._table.key_dtype
        self.offset = self._table.offset

    @property
    def capacity(self) -> int:
        return self._table.capacity

    def insert(self, element: T) -> bool:
        """
        Insert an element.

        Returns:
            True if inserted; False if already present, the set is full, or
            a crashed peer's stuck slot blocks the probe chain.
        """
        return self._table.insert(element, b'', assign=False) == _oa.INSERTED

    add = insert

    def contains(self, element: T) -> bool:
        """Check if element exists in set."""
        return self._table.find_slot(element) is not None

    def erase(self, element: T) -> bool:
        """Remove an element. True if it was present."""
        return self._table.erase(element)

    remove = erase

    def discard(self, element: T) -> None:
        """Remove an element if present (no error if not found)."""
        self.erase(element)

    def size(self) -> int:
        """Get current number of elements."""
        return self._table.size()

    def empty(self) -> bool:
        """Check if set is empty."""
        return self.size() == 0

    def clear(self) -> None:
        """
        Remove all elements and unbind every slot.

        Warning: not safe with concurrent operations in any process.
        """
        self._table.clear()

    def __len__(self) -> int:
        """Get number of elements (len() support)."""
        return self.size()

    def __contains__(self, element: T) -> bool:
        """Check if element is in set (in operator support)."""
        return self.contains(element)

    def __bool__(self) -> bool:
        """Check if set is non-empty (bool() support)."""
        return not self.empty()

    def __str__(self) -> str:
        """String representation."""
        return f"Set(name='{self.name}', size={self.size()}, dtype={self.dtype})"

    def __repr__(self) -> str:
        """String representation."""
        return self.__str__()


# Type alias for better ergonomics
HashSet = Set
