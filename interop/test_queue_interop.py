#!/usr/bin/env python3
"""One queue, every pair of languages: a sender in C, C++, Go or Python and a
receiver in each.

The two exchange messages through several rounds of the queue. Then one of
each dies in the middle of copying a message, and the sender's language has to
get both places back: it must see which processes are gone, and agree on what
they left behind, whatever language they were written in.

Last, each must refuse a segment of another format: taking a v2 queue for a
v3 one would corrupt it.

Run from anywhere: python3 interop/test_queue_interop.py
"""

import os
import signal
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PEERS = os.path.join(ROOT, "interop", "queue_peer")
SHM = f"/queue_interop_{os.getpid()}"
CAPACITY = 512
MESSAGES = 5 * CAPACITY


def build(tmp):
    """Command line that starts the peer of each language."""
    def out(name):
        return os.path.join(tmp, name)
    c = os.path.join(ROOT, "c")
    sources = [os.path.join(c, "src", f) for f in
               ("memory.c", "table.c", "queue.c", "peer.c")]
    subprocess.run(["gcc", "-std=gnu11", "-O2", "-I", os.path.join(c, "include"),
                    os.path.join(PEERS, "peer.c"), *sources,
                    "-o", out("c"), "-lrt", "-lpthread"], check=True)
    subprocess.run(["g++", "-std=c++23", "-O2", "-I", os.path.join(ROOT, "cpp", "include"),
                    os.path.join(PEERS, "peer.cpp"), "-o", out("cpp"), "-lrt", "-lpthread"], check=True)
    subprocess.run(["go", "build", "-o", out("go"), os.path.join(PEERS, "peer.go")],
                   cwd=os.path.join(ROOT, "go"), check=True)
    subprocess.run(["make", "-s", "-C", c, "shared"], check=True)
    return {"C": [out("c")], "C++": [out("cpp")], "Go": [out("go")],
            "Python": [sys.executable, os.path.join(PEERS, "peer.py")]}


def main():
    env = dict(os.environ, PYTHONPATH=os.path.join(ROOT, "python"),
               ZEROIPC_FFI_LIB=os.path.join(ROOT, "c", "libzeroipc_ffi.so"))
    with tempfile.TemporaryDirectory() as tmp:
        peers = build(tmp)

        def start(language, *command):
            return subprocess.Popen([*peers[language], SHM, *map(str, command)], env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

        def finish(process):
            out, err = process.communicate(timeout=60)
            assert process.returncode == 0, (process.args, process.returncode, err)
            return out

        def die(language, command):
            process = start(language, command)
            _, err = process.communicate(timeout=60)
            # Go turns the signal into an exit with code 2; 1 is an ordinary error.
            assert process.returncode in (-signal.SIGSEGV, 2), (language, command, process.returncode, err)

        for sender in peers:
            for receiver in peers:
                try:
                    finish(start(sender, "create"))
                    receiving = start(receiver, "receive", MESSAGES)
                    finish(start(sender, "send", MESSAGES))
                    finish(receiving)

                    die(sender, "die-sending")
                    finish(start(sender, "send", 1))
                    die(receiver, "die-receiving")
                    filled = finish(start(sender, "fill")).split()
                    assert filled == [str(CAPACITY), str(CAPACITY), "1"], filled
                    finish(start(receiver, "receive", CAPACITY))
                finally:
                    if os.path.exists("/dev/shm" + SHM):
                        os.unlink("/dev/shm" + SHM)
                print(f"{sender} -> {receiver}: passed")

        for language in peers:
            try:
                finish(start(language, "create"))
                with open("/dev/shm" + SHM, "r+b") as segment:
                    segment.seek(4)  # the table's version
                    assert segment.read(4) == struct.pack("<I", 3)
                    segment.seek(4)
                    segment.write(struct.pack("<I", 2))
                refused = start(language, "fill")
                out, _ = refused.communicate(timeout=60)
                assert refused.returncode != 0 and out == "", (language, "opened a v2 segment", out)
            finally:
                if os.path.exists("/dev/shm" + SHM):
                    os.unlink("/dev/shm" + SHM)
            print(f"{language}: refuses v2")


if __name__ == "__main__":
    main()
