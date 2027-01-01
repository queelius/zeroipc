"""Section layout regression tests.

The queue's sequence array must start at header(16) + align8(elem_size *
capacity), the stack's link array at header(32) + align8(elem_size *
capacity). These tests recompute those offsets from the spec formula and
verify, via raw reads of the shared-memory buffer at the computed address,
that the implementation actually placed the side arrays there.

Stack.push/pop run in c/src/stack_algo.h through the FFI, so the stack test
also pins the C copy of the layout to the same formula.
"""

import os
import struct

import numpy as np
import pytest

from zeroipc import Memory, Queue, Stack

HEADER_SIZE = 16
STACK_HEADER_SIZE = 32
NIL = 0xFFFFFFFF


def spec_align8(n: int) -> int:
    """The spec formula, written independently of the implementation's
    _align8 so a drift in either shows up."""
    return (n + 7) & ~7


@pytest.fixture
def mem():
    name = f"/test_layout_{os.getpid()}"
    m = Memory(name, 1024 * 1024)
    yield m
    m.close()
    m.unlink()


@pytest.mark.parametrize(
    "dtype",
    [np.int8, np.uint32, np.float64],
    ids=["elem1", "elem4", "elem8"],
)
def test_queue_side_array_at_8_byte_boundary(mem, dtype):
    capacity = 5
    elem_size = np.dtype(dtype).itemsize
    name = f"q_{elem_size}"
    queue = Queue(mem, name, capacity=capacity, dtype=dtype)

    # The queue rounds the requested capacity up to a power of two
    # (wrap-safety); the layout is computed from the actual capacity.
    actual_cap = queue.capacity
    assert actual_cap >= capacity
    assert actual_cap & (actual_cap - 1) == 0

    entry = mem.table.find(name)
    assert entry is not None

    slots_off = HEADER_SIZE + spec_align8(elem_size * actual_cap)
    nodes_off = slots_off + actual_cap * 8
    assert entry.size == nodes_off + actual_cap * 8

    # Fresh: slot i waits for turn i and holds no node; every node is free.
    def words(off):
        return struct.unpack_from(f"<{actual_cap}Q", mem.data, entry.offset + off)

    assert words(slots_off) == tuple(i << 32 | NIL for i in range(actual_cap))
    assert words(nodes_off) == (0,) * actual_cap


@pytest.mark.parametrize(
    "dtype",
    [np.int8, np.uint32, np.float64],
    ids=["elem1", "elem4", "elem8"],
)
def test_stack_side_array_at_8_byte_boundary(mem, dtype):
    capacity = 5
    elem_size = np.dtype(dtype).itemsize
    name = f"s_{elem_size}"
    stack = Stack(mem, name, capacity=capacity, dtype=dtype)

    entry = mem.table.find(name)
    assert entry is not None

    side_off = STACK_HEADER_SIZE + spec_align8(elem_size * capacity)
    assert entry.size == side_off + capacity * 4

    def link_at(i):
        return struct.unpack_from("<I", mem.data, entry.offset + side_off + i * 4)[0]

    def index_at(off):  # low half of a list word
        return struct.unpack_from("<I", mem.data, entry.offset + off)[0]

    # Fresh: every node on the free list in index order, head empty.
    assert [link_at(i) for i in range(capacity)] == [1, 2, 3, 4, NIL]
    assert (index_at(0), index_at(8)) == (NIL, 0)

    # Push two: nodes 0 then 1 leave the free list; head is 1 -> 0.
    assert stack.push(1)
    assert stack.push(2)
    assert (index_at(0), index_at(8)) == (1, 2)
    assert (link_at(1), link_at(0)) == (0, NIL)
    payload = np.frombuffer(mem.data, dtype=dtype, count=2,
                            offset=entry.offset + STACK_HEADER_SIZE)
    assert list(payload) == [1, 2]
    del payload  # release the buffer export before the mmap closes

    # Pop returns node 1 to the front of the free list: free is 1 -> 2.
    assert stack.pop() == 2
    assert index_at(8) == 1
    assert link_at(1) == 2
