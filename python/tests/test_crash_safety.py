"""Crash-safety tests: ghost nodes.

push and pop each move one node between the two lists, one CAS to take it
and one to give it back. A peer that dies in between holds a node that is on
neither list. These tests simulate such a ghost by unlinking a node directly
in shared memory, exactly as take() does in c/src/stack_algo.h, then assert
every other operation completes and the only loss is the ghost's node (and,
mid-pop, its item).
"""

import os
import struct

import numpy as np
import pytest

from zeroipc import Memory, Stack

HEADER_SIZE = 32
HEAD, FREE = 0, 8  # list-word offsets in the header
NIL = 0xFFFFFFFF


def _align8(n: int) -> int:
    return (n + 7) & ~7


@pytest.fixture
def mem():
    name = f"/test_crash_{os.getpid()}"
    m = Memory(name, 1024 * 1024)
    yield m
    m.close()
    m.unlink()


def ghost_take(mem, stack, list_off):
    """Unlink the first node of a list and keep it: the state a peer leaves
    behind if it dies right after take()'s CAS."""
    base = stack.offset
    links = base + HEADER_SIZE + _align8(stack.elem_size * stack.capacity)
    (word,) = struct.unpack_from("<Q", mem.data, base + list_off)
    node = word & 0xFFFFFFFF
    if node == NIL:
        return NIL
    (after,) = struct.unpack_from("<I", mem.data, links + node * 4)
    struct.pack_into("<Q", mem.data, base + list_off, (((word >> 32) + 1) << 32) | after)
    return node


def test_pusher_died_holding_a_free_node(mem):
    s = Stack(mem, "s", capacity=4, dtype=np.int32)
    assert s.push(1)
    assert ghost_take(mem, s, FREE) != NIL

    assert s.push(2)
    assert s.push(3)
    assert not s.push(4), "ghost's node must not be reusable"
    assert s.full()

    assert s.top() == 3
    assert [s.pop(), s.pop(), s.pop()] == [3, 2, 1]
    assert s.pop() is None


def test_popper_died_holding_an_item(mem):
    s = Stack(mem, "s", capacity=4, dtype=np.int32)
    for v in (1, 2, 3):
        assert s.push(v)
    assert ghost_take(mem, s, HEAD) != NIL

    # The ghost's item (3) is gone with it; everything else is intact.
    assert s.top() == 2
    assert s.pop() == 2
    assert s.push(5)
    assert s.push(6)
    assert not s.push(7), "ghost's node must not be reusable"
    assert [s.pop(), s.pop(), s.pop()] == [6, 5, 1]
    assert s.empty()


def test_ghosts_never_block_other_peers(mem):
    # Strand every node but one; the survivor must still cycle freely.
    s = Stack(mem, "s", capacity=8, dtype=np.int32)
    for _ in range(7):
        assert ghost_take(mem, s, FREE) != NIL
    for r in range(200):
        assert s.push(r)
        assert not s.push(-1)
        assert s.pop() == r
        assert s.pop() is None
