"""Lock-free bounded FIFO queue in shared memory (format v3).

Any number of senders and receivers, any of which may be killed or paused at
any point without stopping the others. How it works is described in
c/src/queue_algo.h, the code that runs here: push and pop are C11 atomics in
libzeroipc_ffi.so. There is no pure-Python fallback, because Python cannot
perform an atomic compare-and-swap on shared memory, and a queue shared with
other processes without one would corrupt silently.

Layout (matching C++/C/Go):
    [head:u32][tail:u32][capacity:u32][elem_size:u32]  16 bytes
    [data: elem_size * capacity][pad to 8]
    [slot: u64 * capacity]   (turn:32 | node:32), node = NIL when empty
    [node: u64 * capacity]   (turn:32 | state:2 | peer:30), 0 when free
"""

import struct
from typing import Generic, Optional, Type, TypeVar

import numpy as np

from . import _cffi
from .memory import Memory

T = TypeVar('T')

NIL = 0xFFFFFFFF           # in a slot that holds no node
MAX_CAPACITY = 0x40000000  # turns are compared by their signed 32-bit difference


def _align8(n: int) -> int:
    """Round n up to the next multiple of 8 (8-byte section alignment)."""
    return (n + 7) & ~7


class Queue(Generic[T]):
    """Lock-free bounded FIFO queue, safe across processes and languages."""

    HEADER_FORMAT = '<IIII'  # head, tail, capacity, elem_size
    HEADER_SIZE = struct.calcsize(HEADER_FORMAT)  # 16

    def __init__(self, memory: Memory, name: str,
                 capacity: Optional[int] = None,
                 dtype: Optional[Type] = None):
        """Create or open a queue.

        Args:
            memory: Memory instance
            name: Queue identifier
            capacity: Number of elements (required for creation)
            dtype: Element type (required)
        """
        _cffi.require("Queue")
        if dtype is None:
            raise TypeError("dtype is required for Queue")

        self.memory = memory
        self.name = name
        self.dtype = np.dtype(dtype)
        self.elem_size = self.dtype.itemsize

        entry = memory.table.find(name)
        if entry is None:
            if capacity is None:
                raise ValueError("capacity required to create new queue")
            if not 1 <= capacity <= MAX_CAPACITY:
                raise ValueError(f"Queue capacity must be in [1, {MAX_CAPACITY}]")
            # Turns map to slots by turn % capacity, which stays right when
            # the turns wrap at 2^32 only if capacity is a power of two.
            # Round up; .capacity reports the actual value.
            self.capacity = 1 << (capacity - 1).bit_length()
            self.offset = memory.allocate(name, self._layout_size(self.capacity))
            self._initialize()
        else:
            self.offset = entry.offset
            if entry.size < self.HEADER_SIZE:
                raise ValueError(f"Queue entry ({entry.size} bytes) is smaller "
                                 f"than its header")
            # The stored capacity is authoritative: it may have been rounded
            # up at creation.
            _, _, self.capacity, stored_elem_size = struct.unpack_from(
                self.HEADER_FORMAT, memory.data, self.offset)
            if stored_elem_size != self.elem_size:
                raise ValueError(f"Element size mismatch: expected {self.elem_size}, "
                                 f"found {stored_elem_size}")
            self._check_layout(entry.size)

    def _layout_size(self, capacity: int) -> int:
        """[Header(16)][data: elem*capacity][pad to 8][u64 slot, node: capacity]"""
        return self.HEADER_SIZE + _align8(self.elem_size * capacity) + 2 * 8 * capacity

    def _check_layout(self, entry_size: int) -> None:
        """Every later access trusts the stored capacity; it must describe a
        layout that fits inside the space the table actually reserved."""
        if not 1 <= self.capacity <= MAX_CAPACITY or self.capacity & (self.capacity - 1):
            raise ValueError(f"Queue capacity {self.capacity} is zero, too large "
                             f"or not a power of two")
        if self._layout_size(self.capacity) > entry_size:
            raise ValueError(f"Queue layout (capacity {self.capacity}) exceeds its "
                             f"table entry ({entry_size} bytes)")

    def _initialize(self) -> None:
        """Slot i waits for turn i and holds no node; every node is free. The
        queue is not yet reachable by peers, so plain stores suffice."""
        struct.pack_into(self.HEADER_FORMAT, self.memory.data, self.offset,
                         0, 0, self.capacity, self.elem_size)
        at = self.offset + self.HEADER_SIZE + _align8(self.elem_size * self.capacity)
        slots = (np.arange(self.capacity, dtype='<u8') << np.uint64(32)) | np.uint64(NIL)
        self.memory.data[at:at + 8 * self.capacity] = slots.tobytes()
        at += 8 * self.capacity
        self.memory.data[at:at + 8 * self.capacity] = bytes(8 * self.capacity)

    def push(self, value: T) -> bool:
        """Push value onto the queue. Returns True on success, False if full.

        It is also full while the last free places are in the hands of
        processes in the middle of a push or a pop."""
        value_bytes = self.dtype.type(value).tobytes()
        return _cffi.queue_push(self.memory, self.offset,
                                value_bytes, self.elem_size) == _cffi.OK

    def pop(self) -> Optional[T]:
        """Pop the oldest value. Returns None if the queue is empty."""
        rc, raw = _cffi.queue_pop(self.memory, self.offset, self.elem_size)
        if rc != _cffi.OK:
            return None
        return np.frombuffer(raw, dtype=self.dtype)[0].copy()

    def empty(self) -> bool:
        """Check if there is nothing to pop."""
        return _cffi.queue_empty(self.memory, self.offset)

    def full(self) -> bool:
        """Check if as many messages are waiting as the queue can hold."""
        return _cffi.queue_full(self.memory, self.offset)

    def size(self) -> int:
        """Messages waiting. Exact when nobody else is active."""
        return _cffi.queue_size(self.memory, self.offset)

    def __len__(self) -> int:
        return self.size()

    def __bool__(self) -> bool:
        return not self.empty()
