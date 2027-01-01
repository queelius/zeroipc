"""One end of a queue, for test_queue_interop.py. The same program exists in C,
C++, Go and Python."""

import ctypes
import os
import sys

import numpy as np
from zeroipc import Memory, Queue

PAGE = 4096
CAPACITY = PAGE // 8  # the messages fill one page
PROT_NONE = 0


def main(shm, command, n=0):
    if command == "create":
        mem = Memory(shm, 8 * PAGE)
        at = mem.allocate("start", 8)
        mem.allocate("filler", 2 * PAGE - 16 - (at + 8))
        Queue(mem, "q", capacity=CAPACITY, dtype=np.int64)
        return 0
    mem = Memory(shm)
    q = Queue(mem, "q", dtype=np.int64)
    if command == "send":
        for value in range(int(n)):
            while not q.push(value):
                os.sched_yield()
    elif command == "receive":
        for i in range(int(n)):
            while (value := q.pop()) is None:
                os.sched_yield()
            if value != i:
                return 2
    elif command == "fill":
        value = 0
        while q.push(value):
            value += 1
        print(value, q.size(), int(q.full()))
    else:  # die in the middle of copying a message in or out
        base = ctypes.addressof(ctypes.c_char.from_buffer(mem.data))
        ctypes.CDLL(None).mprotect(ctypes.c_void_p(base + 2 * PAGE), ctypes.c_size_t(PAGE), PROT_NONE)
        if command == "die-sending":
            q.push(0)
        else:
            q.pop()
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
