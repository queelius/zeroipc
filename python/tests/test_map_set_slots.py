"""
Map/Set slot-binding semantics, layout/hash parity with C++, and the
reviewer-found interleavings (mirrors cpp/tests/test_map.cpp, test_set.cpp).

A slot, once claimed, is bound to its key forever. The interleavings are
forced deterministically by parking one thread inside an operation: the
table's CAS helper is wrapped so that a chosen thread blocks right before a
chosen CAS (or value read) until the test releases it.
"""

import os
import struct
import threading

import numpy as np
import pytest

from zeroipc import Memory
from zeroipc import _open_address as oa
from zeroipc.map import Map
from zeroipc.set import Set


@pytest.fixture
def mem():
    name = f"/test_mss_{os.getpid()}_{id(object())}"
    m = Memory(name, size=4 * 1024 * 1024)
    yield m
    m.close()
    Memory.unlink(name)


def slots_with(table, key, include_deleted=True):
    """Number of slots bound to `key` (OCCUPIED, optionally DELETED)."""
    kb = table.key_bytes(key)
    n = 0
    for i in range(table.capacity):
        s = struct.unpack_from('<I', table._buf, table._entry(i))[0]
        if (s == oa.OCCUPIED or (include_deleted and s == oa.DELETED)) \
                and table._read_key(i) == kb:
            n += 1
    return n


def poke_state(table, slot, state):
    struct.pack_into('<I', table._buf, table._entry(slot), state)


# ---------------------------------------------------------------------------
# Deterministic thread parking
# ---------------------------------------------------------------------------

class Gate:
    """Park the armed thread at a hook point until released.

    Points: 'claim' (CAS EMPTY->INSERTING), 'rebind' (CAS OCCUPIED/DELETED
    ->INSERTING), 'erase' (CAS OCCUPIED->DELETED), 'read' (value copy)."""

    def __init__(self, monkeypatch, point):
        self.point = point
        self.thread = None
        self.arrived = threading.Event()
        self.released = threading.Event()
        real_cas = oa._cas_u32
        real_read = oa.OpenAddressTable.read_value
        gate = self

        def fire():
            if threading.current_thread() is gate.thread and not gate.arrived.is_set():
                gate.arrived.set()
                assert gate.released.wait(10)

        def cas(buf, off, expected, desired):
            kind = {(oa.EMPTY, oa.INSERTING): 'claim',
                    (oa.OCCUPIED, oa.INSERTING): 'rebind',
                    (oa.DELETED, oa.INSERTING): 'rebind',
                    (oa.OCCUPIED, oa.DELETED): 'erase'}.get((expected, desired))
            if kind == gate.point:
                fire()
            return real_cas(buf, off, expected, desired)

        def read_value(table, slot):
            if gate.point == 'read':
                fire()
            return real_read(table, slot)

        monkeypatch.setattr(oa, "_cas_u32", cas)
        monkeypatch.setattr(oa.OpenAddressTable, "read_value", read_value)

    def run(self, fn):
        result = {}
        self.thread = threading.Thread(target=lambda: result.setdefault('v', fn()))
        self.thread.start()
        assert self.arrived.wait(10), f"thread never reached '{self.point}'"
        return result

    def finish(self, result):
        self.released.set()
        self.thread.join(10)
        return result['v']


# Capacity 4: keys 4, 8, 12 all hash to slot 0 under the C++ hash.

def test_interleaving_concurrent_same_key_insert_no_duplicate(mem, monkeypatch):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(8, 80) and m.insert(12, 120) and m.erase(12)

    gate = Gate(monkeypatch, 'claim')
    r = gate.run(lambda: m.insert(4, 2))
    assert m.erase(8)
    assert m.insert(4, 1)
    assert gate.finish(r) is True

    assert m.size() == 1, "key 4 stored twice"
    assert slots_with(m._table, 4) == 1
    assert m.get(4) == 2
    assert m.erase(4)
    assert 4 not in m


def test_interleaving_erase_does_not_delete_another_key(mem, monkeypatch):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(4, 40)

    gate = Gate(monkeypatch, 'erase')
    r = gate.run(lambda: m.erase(4))
    assert m.erase(4)
    assert m.insert(8, 80)
    assert gate.finish(r) is False

    assert m.get(8) == 80, "erase(4) deleted key 8"
    assert m.size() == 1


def test_interleaving_update_does_not_overwrite_another_key(mem, monkeypatch):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(4, 40)

    gate = Gate(monkeypatch, 'rebind')
    r = gate.run(lambda: m.insert(4, 41))
    assert m.erase(4)
    assert m.insert(8, 80)
    assert gate.finish(r) is True

    assert m.get(8) == 80, "insert(4, 41) overwrote key 8"
    assert m.get(4) == 41
    assert m.size() == 2


def test_interleaving_find_never_returns_another_keys_value(mem, monkeypatch):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(4, 40)

    gate = Gate(monkeypatch, 'read')
    r = gate.run(lambda: m.get(4))
    assert m.erase(4)
    assert m.insert(8, 80)
    assert gate.finish(r) in (None, 40)


def test_set_interleaving_concurrent_insert_no_duplicate(mem, monkeypatch):
    s = Set(mem, "s", capacity=4, dtype=np.int32)
    assert s.insert(8) and s.insert(12) and s.erase(12)

    gate = Gate(monkeypatch, 'claim')
    r = gate.run(lambda: s.insert(4))
    assert s.erase(8)
    assert s.insert(4)
    assert gate.finish(r) is False

    assert s.size() == 1
    assert s.erase(4)
    assert 4 not in s


def test_set_interleaving_erase_does_not_delete_another_value(mem, monkeypatch):
    s = Set(mem, "s", capacity=4, dtype=np.int32)
    assert s.insert(4)

    gate = Gate(monkeypatch, 'erase')
    r = gate.run(lambda: s.erase(4))
    assert s.erase(4)
    assert s.insert(8)
    assert gate.finish(r) is False
    assert 8 in s
    assert s.size() == 1


# ---------------------------------------------------------------------------
# Slot binding
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("make", [
    lambda mem: Map(mem, "t", capacity=8, key_dtype=np.int32, value_dtype=np.int32),
    lambda mem: Set(mem, "t", capacity=8, dtype=np.int32),
], ids=["map", "set"])
def test_same_key_churn_does_not_fill_table(mem, make):
    t = make(mem)
    ins = (lambda k: t.insert(k, k)) if isinstance(t, Map) else t.insert
    for k in range(4):
        assert ins(k)
    for _ in range(10 * 8):
        for k in range(4):
            assert t.erase(k)
            assert ins(k)
    for k in range(100, 104):
        assert ins(k)
    assert t.size() == 8


def test_new_key_churn_consumes_slots_until_clear(mem):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    for k in range(4):
        assert m.insert(k, k) and m.erase(k)
    assert m.size() == 0
    assert not m.insert(4, 4), "every slot is bound to an erased key"
    assert m.insert(2, 22) and m.get(2) == 22
    m.clear()
    assert 2 not in m
    for k in range(10, 14):
        assert m.insert(k, k)


def test_erased_slot_keeps_its_key(mem):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(4, 40) and m.erase(4)
    assert m.insert(8, 80)
    assert slots_with(m._table, 4) == 1
    assert slots_with(m._table, 8) == 1
    assert 4 not in m and m.get(8) == 80


def test_stuck_inserting_slot_fails_insert_but_not_lookups(mem):
    m = Map(mem, "m", capacity=4, key_dtype=np.int32, value_dtype=np.int32)
    assert m.insert(4, 40) and m.insert(8, 80)   # slots 0, 1
    poke_state(m._table, 0, oa.INSERTING)        # ghost updater of key 4

    assert not m.insert(12, 120), "insert crossed a stuck slot"
    assert m.get(8) == 80
    assert m.erase(8) and 8 not in m

    poke_state(m._table, 0, oa.OCCUPIED)
    assert m.insert(12, 120)
    assert m.get(4) == 40


# ---------------------------------------------------------------------------
# Layout and hash parity with C++ (values printed by a C++ build of
# Map<K,V>::Entry / detail::trivial_hash)
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("k,v,expected", [
    (np.int32, np.int32, (4, 8, 12)),
    (np.int64, np.int64, (8, 16, 24)),
    (np.int32, np.float64, (4, 8, 16)),
    (np.int8, np.int64, (4, 8, 16)),
    (np.int64, np.int8, (8, 16, 24)),
    (np.int16, np.int16, (4, 6, 8)),
    (np.int8, np.int8, (4, 5, 8)),
    (np.uint8, np.float32, (4, 8, 12)),
])
def test_map_entry_layout_matches_cpp(k, v, expected):
    assert oa.entry_layout(np.dtype(k), np.dtype(v)) == expected


@pytest.mark.parametrize("t,expected", [
    (np.int32, (4, 8)), (np.int64, (8, 16)), (np.int8, (4, 8)),
    (np.int16, (4, 8)), (np.float64, (8, 16)),
])
def test_set_entry_layout_matches_cpp(t, expected):
    key_off, _, stride = oa.entry_layout(np.dtype(t), None)
    assert (key_off, stride) == expected


def test_set_header_reserved_word_is_zero(mem):
    s = Set(mem, "s", capacity=8, dtype=np.int64)
    words = struct.unpack_from('<IIII', mem.data, s.offset)
    assert words == (0, 8, 8, 0)
    entry = mem.table.find("s")
    assert entry.size == 16 + 8 * 16


@pytest.mark.parametrize("dtype,key,expected", [
    (np.int32, 1, 2654435761),
    (np.int32, -1, 18446744071055115855),
    (np.int32, 12345, 32769009469545),
    (np.int32, -99999, 18446478632787887377),
    (np.int32, -2147483648, 12746386682295615488),
    (np.int64, -1, 18446744071055115855),
    (np.int64, 2147483647, 5700357388759500367),
    (np.uint32, 4294967295, 11400714780173436495),
    (np.uint64, 2**64 - 1, 18446744071055115855),
])
def test_integral_hash_matches_cpp(mem, dtype, key, expected):
    m = Map(mem, "h", capacity=8, key_dtype=dtype, value_dtype=np.int32)
    t = m._table
    assert t.hash_key(t.key_bytes(key)) == expected


def test_open_rejects_corrupt_capacity(mem):
    m = Map(mem, "m", capacity=8, key_dtype=np.int32, value_dtype=np.int32)
    struct.pack_into('<I', mem.data, m.offset + 4, 0)
    with pytest.raises(ValueError):
        Map(mem, "m", key_dtype=np.int32, value_dtype=np.int32)
    struct.pack_into('<I', mem.data, m.offset + 4, 9)
    with pytest.raises(ValueError):
        Map(mem, "m", key_dtype=np.int32, value_dtype=np.int32)
    struct.pack_into('<I', mem.data, m.offset + 4, 8)
    Map(mem, "m", key_dtype=np.int32, value_dtype=np.int32)


def test_set_and_map_headers_are_distinguished(mem):
    Map(mem, "m", capacity=8, key_dtype=np.int32, value_dtype=np.int32)
    with pytest.raises(RuntimeError):
        Set(mem, "m", dtype=np.int32)


# ---------------------------------------------------------------------------
# Threads (one interpreter: the atomic helpers serialize CAS between threads)
# ---------------------------------------------------------------------------

def test_threads_same_keys_exactly_once_per_round(mem):
    n_threads, rounds = 4, 30
    keys = [i * 32 if i % 2 else i for i in range(12)]
    m = Map(mem, "m", capacity=16, key_dtype=np.int32, value_dtype=np.int32)
    erased = [[0] * len(keys) for _ in range(rounds)]
    lock = threading.Lock()
    failures = []
    barrier = threading.Barrier(n_threads)

    def worker(seed):
        rng = np.random.default_rng(seed)
        for r in range(rounds):
            for i in rng.permutation(len(keys)):
                if not m.insert(keys[i], keys[i] * 7):
                    failures.append(("insert", keys[i]))
            barrier.wait()
            for i in rng.permutation(len(keys)):
                if m.erase(keys[i]):
                    with lock:
                        erased[r][i] += 1
            barrier.wait()

    ts = [threading.Thread(target=worker, args=(s,)) for s in range(n_threads)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()

    assert failures == []
    assert all(c == 1 for row in erased for c in row), \
        "a key was duplicated (2 erases) or lost (0 erases)"
    assert m.size() == 0
    for k in keys:
        assert slots_with(m._table, k) <= 1
