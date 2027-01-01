"""
Open-addressing hash table engine shared by Map and Set.

Port of cpp/include/zeroipc/detail/open_address_table.h; see that header
and SPECIFICATION.md (Map / Set) for the full argument. In short:

Layout (C natural alignment, binary compatible with C++):
    Header { u32 size; u32 capacity; u32 key_size; u32 value_size; }
    Entry  { u32 state; K key; V value; }
    key_off = align(4, alignof K)
    val_off = align(key_off + sizeof K, alignof V)
    stride  = align(val_off + sizeof V, max(4, alignof K, alignof V))
A Set has no value bytes and stores 0 in header word 3 (`reserved`).

Slot lifecycle. A slot, once claimed, is bound to its key forever:
    EMPTY -> INSERTING -> OCCUPIED <-> DELETED
    OCCUPIED / DELETED -> INSERTING -> OCCUPIED   (update / revive)
Only the first claim writes the key; a slot returns to EMPTY only through
clear(), which requires quiescence. Each key therefore occupies at most one
slot: a fresh slot is claimed only at the first EMPTY slot of the key's
probe chain, after every earlier slot was seen settled with another key
(INSERTING slots are waited out first), and that "first EMPTY" index only
moves forward. Trade-off: every distinct key ever inserted keeps its slot
until clear().

Hash. Integral keys use the C++ multiplicative hash
    home = ((key sign/zero-extended to u64) * 2654435761 mod 2^64) mod capacity
so integral-keyed tables are shared with C++. Non-integral keys use a
Python-only byte hash (C++ uses std::hash, which is implementation
defined), so those tables are not cross-language.

Atomicity. All shared-memory atomics go through the _load_u32 / _store_u32
/ _cas_u32 / _add_u32 helpers below. In pure Python they are serialized by
an interpreter-wide lock, so they are atomic between threads of one
process but NOT across processes; routing them through real C11 atomics
(the FFI layer) makes the algorithm cross-process without other changes.
"""

import struct
import threading
import time
from typing import Optional, Tuple

import numpy as np

EMPTY = 0
OCCUPIED = 1
DELETED = 2
INSERTING = 3

# Bound on waiting for a slot stuck in INSERTING (a crashed peer can leave it
# that way forever). Matches the C++ Map/Set MAX_SPINS.
MAX_SPINS = 10000

HEADER_SIZE = 16
MAX_ALIGN = 8  # element alignment guaranteed by the shared-memory layout

_MASK64 = (1 << 64) - 1
_GOLDEN = 2654435761

# Insert outcomes (mirror detail::OpenAddressTable::InsertResult)
INSERTED, UPDATED, PRESENT, FULL, BUSY = range(5)

# Probe outcomes
_MATCH, _EMPTY, _FULL, _BUSY = range(4)


# --- shared-memory atomics (single routing point) ---------------------------

_atomic_lock = threading.Lock()


def _load_u32(buf, off: int) -> int:
    return struct.unpack_from('<I', buf, off)[0]


def _store_u32(buf, off: int, value: int) -> None:
    struct.pack_into('<I', buf, off, value)


def _cas_u32(buf, off: int, expected: int, desired: int) -> bool:
    with _atomic_lock:
        if struct.unpack_from('<I', buf, off)[0] != expected:
            return False
        struct.pack_into('<I', buf, off, desired)
        return True


def _add_u32(buf, off: int, delta: int) -> None:
    with _atomic_lock:
        cur = struct.unpack_from('<I', buf, off)[0]
        struct.pack_into('<I', buf, off, (cur + delta) & 0xFFFFFFFF)


# --- layout ------------------------------------------------------------------

def _align(n: int, a: int) -> int:
    return (n + a - 1) // a * a


def _alignment(dtype: np.dtype) -> int:
    a = dtype.alignment
    if a > MAX_ALIGN:
        raise TypeError(f"dtype {dtype} alignment {a} exceeds the 8-byte layout guarantee")
    return a


def entry_layout(key_dtype: np.dtype, value_dtype: Optional[np.dtype]) -> Tuple[int, int, int]:
    """(key_off, val_off, stride) of an entry, by C struct layout rules."""
    ka = _alignment(key_dtype)
    va = _alignment(value_dtype) if value_dtype is not None else 1
    vs = value_dtype.itemsize if value_dtype is not None else 0
    key_off = _align(4, ka)
    val_off = _align(key_off + key_dtype.itemsize, va)
    stride = _align(val_off + vs, max(4, ka, va))
    return key_off, val_off, stride


# --- table --------------------------------------------------------------------

class OpenAddressTable:
    """Lock-free linear-probing table in shared memory (Map/Set engine)."""

    def __init__(self, memory, name: str, capacity: Optional[int],
                 key_dtype, value_dtype, kind: str):
        if len(name) > 31:
            raise ValueError("Name too long (max 31 characters)")

        self.memory = memory
        self.name = name
        self.kind = kind
        self.key_dtype = np.dtype(key_dtype)
        self.value_dtype = np.dtype(value_dtype) if value_dtype is not None else None
        self.key_size = self.key_dtype.itemsize
        self.value_size = self.value_dtype.itemsize if self.value_dtype is not None else 0
        self.key_off, self.val_off, self.stride = entry_layout(self.key_dtype, self.value_dtype)

        entry = memory.table.find(name)
        if entry is None:
            if capacity is None:
                raise ValueError(f"capacity required to create new {kind.lower()}")
            if capacity <= 0:
                raise ValueError(f"{kind} capacity must be greater than 0")
            if capacity > 0xFFFFFFFF:
                raise ValueError(f"{kind} capacity too large")
            self.capacity = capacity
            self.offset = memory.allocate(name, self._layout_size(capacity))
            self._buf = memory.data
            struct.pack_into('<IIII', self._buf, self.offset,
                             0, capacity, self.key_size, self.value_size)
            for i in range(capacity):
                _store_u32(self._buf, self._entry(i), EMPTY)
        else:
            self.offset = entry.offset
            self._buf = memory.data
            _, capacity, key_size, value_size = struct.unpack_from('<IIII', self._buf, self.offset)
            if key_size != self.key_size or value_size != self.value_size:
                raise RuntimeError(
                    f"Type size mismatch: expected key={self.key_size}, value={self.value_size}, "
                    f"got key={key_size}, value={value_size}")
            # Every later access trusts capacity: zero would divide by zero,
            # and the slot array must fit the space the table reserved.
            if capacity == 0 or self._layout_size(capacity) > entry.size:
                raise ValueError(f"{kind} layout (capacity {capacity}) exceeds its "
                                 f"table entry ({entry.size} bytes)")
            self.capacity = capacity

    # -- layout helpers --

    def _layout_size(self, capacity: int) -> int:
        return HEADER_SIZE + self.stride * capacity

    def _entry(self, slot: int) -> int:
        return self.offset + HEADER_SIZE + slot * self.stride

    def _size_off(self) -> int:
        return self.offset

    # -- key / value encoding --

    def key_bytes(self, key) -> bytes:
        return np.array([key], dtype=self.key_dtype).tobytes()

    def hash_key(self, kb: bytes) -> int:
        """64-bit hash of encoded key bytes (C++ trivial_hash for integral keys)."""
        if self.key_dtype.kind in 'iub':
            v = int(np.frombuffer(kb, dtype=self.key_dtype)[0])
            return ((v & _MASK64) * _GOLDEN) & _MASK64
        # Python-only: FNV-1a over the key bytes.
        h = 0xCBF29CE484222325
        for b in kb:
            h = ((h ^ b) * 0x100000001B3) & _MASK64
        return h

    def _keys_equal(self, slot_kb: bytes, kb: bytes) -> bool:
        if self.key_dtype.kind == 'f':  # C++ compares floating keys with ==
            a = np.frombuffer(slot_kb, dtype=self.key_dtype)[0]
            b = np.frombuffer(kb, dtype=self.key_dtype)[0]
            return bool(a == b)
        return slot_kb == kb

    def _read_key(self, slot: int) -> bytes:
        o = self._entry(slot) + self.key_off
        return self._buf[o:o + self.key_size]

    def _write_key(self, slot: int, kb: bytes) -> None:
        o = self._entry(slot) + self.key_off
        self._buf[o:o + self.key_size] = kb

    def _write_value(self, slot: int, vb: bytes) -> None:
        if self.value_size:
            o = self._entry(slot) + self.val_off
            self._buf[o:o + self.value_size] = vb

    def read_value(self, slot: int):
        o = self._entry(slot) + self.val_off
        v = np.frombuffer(self._buf[o:o + self.value_size], dtype=self.value_dtype)[0]
        return v.item() if self.value_dtype.kind in 'iufb' else v

    # -- probing --

    def _probe(self, kb: bytes, home: int, start: int, skip_stuck: bool):
        """Walk the chain from offset `start`; stop at the key's own slot
        (MATCH), the first EMPTY slot, or the end (FULL). INSERTING slots
        are waited out (their key is unknown until published); a stuck one
        is skipped or reported BUSY. Returns (kind, pos, slot, state)."""
        cap = self.capacity
        for i in range(start, cap):
            slot = home + i
            if slot >= cap:
                slot -= cap
            off = self._entry(slot)

            state = _load_u32(self._buf, off)
            spins = 0
            while state == INSERTING and spins < MAX_SPINS:
                time.sleep(0)
                spins += 1
                state = _load_u32(self._buf, off)

            if state == INSERTING:
                if skip_stuck:
                    continue
                return _BUSY, i, slot, state
            if state == EMPTY:
                return _EMPTY, i, slot, state
            # OCCUPIED or DELETED: the key is published and immutable.
            if self._keys_equal(self._read_key(slot), kb):
                return _MATCH, i, slot, state
        return _FULL, cap, 0, 0

    def _home(self, kb: bytes) -> int:
        return self.hash_key(kb) % self.capacity

    # -- operations --

    def insert(self, key, vb: bytes, assign: bool) -> int:
        """Insert `key` with encoded value `vb`; when the key is present,
        overwrite its value if `assign`, otherwise report PRESENT."""
        kb = self.key_bytes(key)
        home = self._home(kb)
        pos = 0
        while True:
            kind, pos, slot, state = self._probe(kb, home, pos, skip_stuck=False)
            if kind == _FULL:
                return FULL
            if kind == _BUSY:
                return BUSY
            off = self._entry(slot)

            if kind == _MATCH:
                # The key's own slot: update (OCCUPIED) or revive (DELETED).
                if state == OCCUPIED and not assign:
                    return PRESENT
                if _cas_u32(self._buf, off, state, INSERTING):
                    self._write_value(slot, vb)
                    revived = state == DELETED
                    # Count before publishing, so an eraser that sees
                    # OCCUPIED never drives size below zero.
                    if revived:
                        _add_u32(self._buf, self._size_off(), 1)
                    _store_u32(self._buf, off, OCCUPIED)
                    return INSERTED if revived else UPDATED
                continue  # erased/updated under us: re-examine this slot

            # First EMPTY slot of the chain: the key is absent. Claim it.
            if _cas_u32(self._buf, off, EMPTY, INSERTING):
                self._write_key(slot, kb)
                self._write_value(slot, vb)
                _add_u32(self._buf, self._size_off(), 1)
                _store_u32(self._buf, off, OCCUPIED)
                return INSERTED
            # Another inserter claimed it, possibly for this very key. Every
            # earlier slot is permanently bound to another key, so
            # re-examining this slot is equivalent to a full rescan.

    def find_slot(self, key) -> Optional[int]:
        """Slot holding `key` as OCCUPIED, or None."""
        kb = self.key_bytes(key)
        kind, _, slot, state = self._probe(kb, self._home(kb), 0, skip_stuck=True)
        if kind == _MATCH and state == OCCUPIED:
            return slot
        return None

    def erase(self, key) -> bool:
        kb = self.key_bytes(key)
        home = self._home(kb)
        pos = 0
        while True:
            kind, pos, slot, state = self._probe(kb, home, pos, skip_stuck=True)
            if kind != _MATCH or state != OCCUPIED:
                return False
            if _cas_u32(self._buf, self._entry(slot), OCCUPIED, DELETED):
                _add_u32(self._buf, self._size_off(), -1)
                return True
            # Another eraser won or an updater holds the slot; it is still
            # this key's slot either way, so re-examine it.

    def size(self) -> int:
        return _load_u32(self._buf, self._size_off())

    def clear(self) -> None:
        """Unbind every slot. Requires quiescence: no operation may run
        concurrently in any process."""
        for i in range(self.capacity):
            _store_u32(self._buf, self._entry(i), EMPTY)
        _store_u32(self._buf, self._size_off(), 0)
