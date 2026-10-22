"""Lock-free bounded LIFO stack in shared memory (format v3).

Nodes live in a fixed array and are linked by index through a parallel
``next`` array. Two Treiber lists share them: ``head`` (the items, top first)
and ``free`` (unused nodes). Each list word packs a 32-bit tag above a 32-bit
node index; every successful CAS increments the tag, which rules out ABA.

push and pop are each two single-word CASes (take a node from one list, give
it to the other), so no operation ever waits for another. They run in C11
atomics in libzeroipc_ffi.so (c/src/stack_algo.h, the same code the C library
uses); there is no pure-Python fallback, because Python cannot perform an
atomic compare-and-swap on shared memory, and a stack shared with other
processes without one would corrupt silently.

Layout (matching C++/C/Go):
    [head:u64][free:u64][capacity:u32][elem_size:u32][count:i32][reserved:u32]  32 bytes
    [data: elem_size * capacity][pad to 8][next: u32 * capacity]
"""

import struct
from typing import Generic, Optional, Type, TypeVar

import numpy as np

from . import _cffi
from .memory import Memory

T = TypeVar('T')

NIL = 0xFFFFFFFF          # end-of-list node index
MAX_CAPACITY = 0x7FFFFFFF  # count is an i32, and NIL is never a node index

_LINK_FORMAT = '<I'
_LINK_SIZE = struct.calcsize(_LINK_FORMAT)


def _align8(n: int) -> int:
    """Round n up to the next multiple of 8 (8-byte section alignment)."""
    return (n + 7) & ~7


def _pack(tag: int, node: int) -> int:
    return (tag << 32) | node


def _require_ffi() -> None:
    if not _cffi.AVAILABLE:
        raise RuntimeError(
            "zeroipc.Stack needs libzeroipc_ffi.so for cross-process atomic "
            "operations, and it was not loaded (searched ZEROIPC_FFI_LIB, the "
            "package directory, the in-tree c/ build, and the system library "
            "path). Build it with `make -C c shared` or point ZEROIPC_FFI_LIB "
            "at it.")


class Stack(Generic[T]):
    """Lock-free bounded LIFO stack, safe across processes and languages."""

    # head, free, capacity, elem_size, count, reserved
    HEADER_FORMAT = '<QQIIiI'
    HEADER_SIZE = struct.calcsize(HEADER_FORMAT)  # 32

    def __init__(self, memory: Memory, name: str,
                 capacity: Optional[int] = None,
                 dtype: Optional[Type] = None):
        """Create or open a stack.

        Args:
            memory: Memory instance
            name: Stack identifier
            capacity: Number of elements (required for creation; when opening,
                only checked against the stored capacity)
            dtype: Element type (required)
        """
        _require_ffi()
        if dtype is None:
            raise TypeError("dtype is required for Stack")

        self.memory = memory
        self.name = name
        self.dtype = np.dtype(dtype)
        self.elem_size = self.dtype.itemsize

        entry = memory.table.find(name)
        if entry is None:
            if capacity is None:
                raise ValueError("capacity required to create new stack")
            if not 1 <= capacity <= MAX_CAPACITY:
                raise ValueError(f"Stack capacity must be in [1, {MAX_CAPACITY}]")
            self.capacity = capacity
            self.offset = memory.allocate(name, self._layout_size(capacity))
            self._initialize()
        else:
            self.offset = entry.offset
            if entry.size < self.HEADER_SIZE:
                raise ValueError(f"Stack entry ({entry.size} bytes) is smaller "
                                 f"than its header")
            # The stored capacity is authoritative: it fixes where the link
            # array lives. A caller-supplied value is only a consistency check.
            _, _, self.capacity, stored_elem_size, _, _ = self._read_header()
            if capacity and capacity != self.capacity:
                raise ValueError(f"Capacity mismatch: stack has {self.capacity}, "
                                 f"requested {capacity}")
            if stored_elem_size != self.elem_size:
                raise ValueError(f"Element size mismatch: expected {self.elem_size}, "
                                 f"found {stored_elem_size}")
            self._check_layout(entry.size)

    def _read_header(self):
        return struct.unpack_from(self.HEADER_FORMAT, self.memory.data, self.offset)

    def _layout_size(self, capacity: int) -> int:
        """[Header(32)][data: elem*capacity][pad to 8][u32 next: capacity]"""
        return self.HEADER_SIZE + _align8(self.elem_size * capacity) + _LINK_SIZE * capacity

    def _check_layout(self, entry_size: int) -> None:
        """Every later access trusts the stored capacity; it must describe a
        layout that fits inside the space the table actually reserved."""
        if not 1 <= self.capacity <= MAX_CAPACITY or \
                self._layout_size(self.capacity) > entry_size:
            raise ValueError(f"Stack layout (capacity {self.capacity}) exceeds its "
                             f"table entry ({entry_size} bytes)")

    def _initialize(self) -> None:
        """Every node starts on the free list, in index order. The stack is
        not yet reachable by peers, so plain stores suffice."""
        links = self.offset + self.HEADER_SIZE + _align8(self.elem_size * self.capacity)
        for i in range(self.capacity):
            struct.pack_into(_LINK_FORMAT, self.memory.data, links + i * _LINK_SIZE,
                             i + 1 if i + 1 < self.capacity else NIL)
        struct.pack_into(self.HEADER_FORMAT, self.memory.data, self.offset,
                         _pack(0, NIL), _pack(0, 0),
                         self.capacity, self.elem_size, 0, 0)

    def _decode(self, raw: bytes) -> T:
        return np.frombuffer(raw, dtype=self.dtype)[0].copy()

    def push(self, value: T) -> bool:
        """Push value onto the stack. Returns True on success, False if full."""
        value_bytes = self.dtype.type(value).tobytes()
        return _cffi.stack_push(self.memory, self.offset,
                                value_bytes, self.elem_size) == _cffi.OK

    def pop(self) -> Optional[T]:
        """Pop the top value. Returns None if the stack is empty."""
        rc, raw = _cffi.stack_pop(self.memory, self.offset, self.elem_size)
        return self._decode(raw) if rc == _cffi.OK else None

    def top(self) -> Optional[T]:
        """Peek at the top value without removing it. None if empty."""
        rc, raw = _cffi.stack_top(self.memory, self.offset, self.elem_size)
        return self._decode(raw) if rc == _cffi.OK else None

    def empty(self) -> bool:
        """Check if the stack is empty."""
        return _cffi.stack_empty(self.memory, self.offset)

    def full(self) -> bool:
        """Check if every node holds an item."""
        return _cffi.stack_full(self.memory, self.offset)

    def size(self) -> int:
        """Number of items. Exact when quiescent; under concurrency it may
        count an item whose push or pop is still in flight."""
        return _cffi.stack_size(self.memory, self.offset)

    def __len__(self) -> int:
        return self.size()

    def __bool__(self) -> bool:
        return not self.empty()
