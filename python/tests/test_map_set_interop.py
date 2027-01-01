"""
Cross-language Map/Set compatibility with C++.

Compiles interop/map_set_interop.cpp, then: C++ writes Map<int32,int32>,
Map<int64,int64> and Set<int32>, Python reads and verifies; Python writes the
same structures, C++ reads and verifies. The key sets collide and include
erased entries, so success covers entry layout, hash, probe order and slot
states. Skipped when no C++23 compiler is available.
"""

import os
import shutil
import subprocess
from pathlib import Path

import numpy as np
import pytest

from zeroipc import Memory
from zeroipc.map import Map
from zeroipc.set import Set

REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "interop" / "map_set_interop.cpp"


@pytest.fixture(scope="module")
def cpp_prog(tmp_path_factory):
    cxx = shutil.which(os.environ.get("CXX", "g++")) or shutil.which("clang++")
    if cxx is None:
        pytest.skip("no C++ compiler")
    out = tmp_path_factory.mktemp("interop") / "map_set_interop"
    r = subprocess.run([cxx, "-std=c++23", "-O1", f"-I{REPO / 'cpp' / 'include'}",
                        str(SOURCE), "-o", str(out), "-lrt", "-lpthread"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        pytest.skip(f"could not compile C++ interop program: {r.stderr[-500:]}")
    return out


# The same model as map_set_interop.cpp.

def model_m32():
    m = {i * 16 - 40: (i * 16 - 40) * 3 + 1 for i in range(10)}
    m[7] = 70
    m[24] = 999
    del m[-40], m[8]
    return m


def model_m64():
    m = {}
    for i in range(10):
        k = (i << 33) + i
        m[k] = k ^ 0x5555
    m[-1] = -2
    del m[(3 << 33) + 3]
    return m


def model_s32():
    return set(range(-3, 9)) - {0, 5}


def write_all(mem):
    m32 = Map(mem, "m32", capacity=16, key_dtype=np.int32, value_dtype=np.int32)
    for i in range(10):
        assert m32.insert(i * 16 - 40, (i * 16 - 40) * 3 + 1)
    assert m32.insert(7, 70)
    assert m32.insert(24, 999)
    assert m32.erase(-40) and m32.erase(8)

    m64 = Map(mem, "m64", capacity=32, key_dtype=np.int64, value_dtype=np.int64)
    for i in range(10):
        k = (i << 33) + i
        assert m64.insert(k, k ^ 0x5555)
    assert m64.insert(-1, -2)
    assert m64.erase((3 << 33) + 3)

    s32 = Set(mem, "s32", capacity=16, dtype=np.int32)
    for v in range(-3, 9):
        assert s32.insert(v)
    assert s32.erase(0) and s32.erase(5)


def check_all(mem):
    problems = []
    m32 = Map(mem, "m32", key_dtype=np.int32, value_dtype=np.int32)
    m64 = Map(mem, "m64", key_dtype=np.int64, value_dtype=np.int64)
    s32 = Set(mem, "s32", dtype=np.int32)

    for m, model, absent, name in ((m32, model_m32(), [-40, 8, 9, 1000], "m32"),
                                   (m64, model_m64(), [(3 << 33) + 3, 3, 1], "m64")):
        if m.size() != len(model):
            problems.append(f"{name} size {m.size()} != {len(model)}")
        for k, v in model.items():
            if m.get(k) != v:
                problems.append(f"{name} key {k}: {m.get(k)} != {v}")
        for k in absent:
            if k in m:
                problems.append(f"{name} absent key {k} present")

    model = model_s32()
    if s32.size() != len(model):
        problems.append(f"s32 size {s32.size()} != {len(model)}")
    for v in range(-10, 21):
        if (v in s32) != (v in model):
            problems.append(f"s32 value {v}")

    # Revive erased entries written by the other language.
    if not m32.insert(-40, 5) or m32.get(-40) != 5:
        problems.append("m32 revive")
    if not s32.insert(0) or 0 not in s32:
        problems.append("s32 revive")
    return problems


def test_cpp_writes_python_reads(cpp_prog):
    name = f"/test_msi_c2p_{os.getpid()}"
    try:
        r = subprocess.run([str(cpp_prog), "write", name], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        mem = Memory(name)
        try:
            assert check_all(mem) == []
        finally:
            mem.close()
    finally:
        Memory.unlink(name)


def test_python_writes_cpp_reads(cpp_prog):
    name = f"/test_msi_p2c_{os.getpid()}"
    try:
        mem = Memory(name, size=1024 * 1024)
        try:
            write_all(mem)
        finally:
            mem.close()
        r = subprocess.run([str(cpp_prog), "check", name], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
    finally:
        Memory.unlink(name)
