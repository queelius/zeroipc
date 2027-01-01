"""Open paths must trust the creator's shared-memory metadata, and reject it
when it cannot describe a valid layout (uninitialised or corrupt headers)."""

import os
import struct

import numpy as np
import pytest

from zeroipc import Memory, Queue, Stack

NAME = f"/test_open_validation_{os.getpid()}"


@pytest.fixture(autouse=True)
def _cleanup():
    yield
    try:
        Memory.unlink(NAME)
    except FileNotFoundError:
        pass


def test_open_adopts_creator_max_entries():
    # An opener defaulting to 64 entries must not add entries past the end
    # of a 4-entry table, on top of the first structure's data.
    creator = Memory(NAME, size=64 * 1024, max_entries=4)
    victim = creator.allocate("victim", 64)
    creator.data[victim:victim + 64] = b"\xaa" * 64

    opener = Memory(NAME)
    assert opener.max_entries == 4
    assert opener.table.max_entries == 4

    for i in range(1, 4):
        opener.allocate(f"e{i}", 8)
    with pytest.raises(Exception):
        opener.allocate("overflow", 8)

    assert bytes(creator.data[victim:victim + 64]) == b"\xaa" * 64


def test_open_rejects_header_larger_than_mapping():
    creator = Memory(NAME, size=64 * 1024)
    struct.pack_into("<Q", creator.data, 16, 1 << 40)  # memory_size field
    with pytest.raises(ValueError):
        Memory(NAME)


def test_queue_open_rejects_zero_capacity():
    mem = Memory(NAME, size=64 * 1024)
    off = mem.allocate("raw", 64)
    # head, tail, capacity=0, elem_size=4: passes a naive power-of-two test
    struct.pack_into("<IIII", mem.data, off, 0, 0, 0, 4)
    with pytest.raises(ValueError):
        Queue(mem, "raw", dtype=np.int32)


def test_queue_open_rejects_layout_larger_than_entry():
    mem = Memory(NAME, size=64 * 1024)
    off = mem.allocate("raw", 64)
    struct.pack_into("<IIII", mem.data, off, 0, 0, 1024, 4)
    with pytest.raises(ValueError):
        Queue(mem, "raw", dtype=np.int32)


def test_stack_open_rejects_layout_larger_than_entry():
    mem = Memory(NAME, size=64 * 1024)
    off = mem.allocate("raw", 64)
    # v3 header: head, free, capacity=1024, elem_size=4, count, reserved
    struct.pack_into("<QQIIiI", mem.data, off, 0, 0, 1024, 4, 0, 0)
    with pytest.raises(ValueError):
        Stack(mem, "raw", dtype=np.int32)
    struct.pack_into("<I", mem.data, off + 16, 0)  # capacity 0
    with pytest.raises(ValueError):
        Stack(mem, "raw", dtype=np.int32)


def test_stack_open_uses_stored_capacity():
    # The stored capacity fixes where the link array lives; a different
    # caller value must not silently relocate it.
    mem = Memory(NAME, size=64 * 1024)
    s1 = Stack(mem, "s", capacity=10, dtype=np.int32)
    assert s1.push(7)

    s2 = Stack(mem, "s", dtype=np.int32)
    assert s2.capacity == 10
    assert s2.pop() == 7

    with pytest.raises(ValueError):
        Stack(mem, "s", capacity=20, dtype=np.int32)
