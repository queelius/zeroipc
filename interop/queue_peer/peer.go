// One end of a queue, for test_queue_interop.py. The same program exists in C,
// C++, Go and Python.
package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"

	"github.com/queelius/zeroipc/zeroipc"
	"golang.org/x/sys/unix"
)

const page = 4096
const capacity = page / 8 // the messages fill one page

func check(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func main() {
	shm, command := os.Args[1], os.Args[2]
	n := 0
	if len(os.Args) > 3 {
		n, _ = strconv.Atoi(os.Args[3])
	}
	if command == "create" {
		mem, err := zeroipc.NewMemory(shm, 8*page, 64)
		check(err)
		at, err := mem.Allocate("start", 8)
		check(err)
		_, err = mem.Allocate("filler", 2*page-16-(at+8))
		check(err)
		_, err = zeroipc.NewQueue[int64](mem, "q", capacity)
		check(err)
		return
	}
	mem, err := zeroipc.OpenMemory(shm, 0)
	check(err)
	q, err := zeroipc.OpenQueue[int64](mem, "q")
	check(err)
	switch command {
	case "send":
		for value := 0; value < n; value++ {
			for !q.Push(int64(value)) {
				runtime.Gosched()
			}
		}
	case "receive":
		for i := 0; i < n; i++ {
			value, ok := q.Pop()
			for ; !ok; value, ok = q.Pop() {
				runtime.Gosched()
			}
			if value != int64(i) {
				os.Exit(2)
			}
		}
	case "fill":
		value := 0
		for q.Push(int64(value)) {
			value++
		}
		full := 0
		if q.Full() {
			full = 1
		}
		fmt.Println(value, q.Size(), full)
	default: // die in the middle of copying a message in or out
		check(unix.Mprotect(mem.Data()[2*page:3*page], unix.PROT_NONE))
		if command == "die-sending" {
			q.Push(0)
		} else {
			q.Pop()
		}
	}
}
