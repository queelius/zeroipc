#!/usr/bin/env python3
"""Stack relay between C++ and Python on one segment.

Each side pushes and pops in turn, so nodes freed by one language are
reused by the other: the free list, the tags and the link array all have to
agree byte for byte, not just the header. Python's Stack runs the C
algorithm (c/src/stack_algo.h) through libzeroipc_ffi.so, so this checks
C++ against C as well.

Run from anywhere: python3 interop/test_stack_interop.py
"""

import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "python"))

import numpy as np  # noqa: E402
from zeroipc import Memory, Stack  # noqa: E402

SHM = f"/stack_relay_{os.getpid()}"

CPP = r"""
#include <zeroipc/memory.h>
#include <zeroipc/stack.h>
#include <cstdio>
#include <cstdlib>
#include <string_view>

// argv[2] is the step; prints popped values, exits nonzero on surprise.
int main(int argc, char** argv) {
    std::string_view step = argv[2];
    if (step == "create") {
        zeroipc::Memory mem(argv[1], 1024 * 1024);
        zeroipc::Stack<int> s(mem, "relay", 4);
        for (int v : {1, 2, 3}) if (!s.push(v)) return 2;
        return 0;
    }
    zeroipc::Memory mem(argv[1]);
    zeroipc::Stack<int> s(mem, "relay");
    // Python left [1, 2, 30, 40] (top last): the stack is full.
    if (!s.full() || s.size() != 4) return 3;
    for (int want : {40, 30, 2}) {
        auto v = s.pop();
        if (!v || *v != want) { std::printf("expected %d\n", want); return 4; }
    }
    if (!s.push(200)) return 5;
    return 0;
}
"""


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = os.path.join(tmp, "relay.cpp"), os.path.join(tmp, "relay")
        with open(src, "w") as f:
            f.write(CPP)
        subprocess.run(["g++", "-std=c++23", "-I", os.path.join(ROOT, "cpp", "include"),
                        src, "-o", exe, "-lrt", "-lpthread"], check=True)

        def cpp(step: str) -> None:
            r = subprocess.run([exe, SHM, step])
            if r.returncode != 0:
                raise SystemExit(f"C++ step {step!r} failed with {r.returncode}")

        try:
            cpp("create")                       # C++: [1, 2, 3]

            mem = Memory(SHM)
            s = Stack(mem, "relay", dtype=np.int32)
            assert s.capacity == 4 and s.size() == 3
            assert s.top() == 3
            assert s.pop() == 3                 # node freed by Python...
            assert s.push(30) and s.push(40)    # ...and C++'s spare node used
            assert s.full()

            cpp("relay")                        # C++ pops 40, 30, 2; pushes 200

            assert s.size() == 2
            assert [s.pop(), s.pop()] == [200, 1]
            assert s.pop() is None and s.empty() and s.size() == 0
            for v in range(4):                  # every node is back and usable
                assert s.push(v)
            assert not s.push(99)
            mem.close()
        finally:
            Memory.unlink(SHM)

    print("Stack relay C++ <-> Python: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
