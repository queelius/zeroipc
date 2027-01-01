package zeroipc

// A process that stops between any two steps of Push or Pop stops nobody else.
// These tests write into shared memory what the others see of such a process,
// then use the queue. (c/tests/test_queue_crash.c and interop/ kill real ones.)

import (
	"fmt"
	"os"
	"testing"
)

// room counts how many messages an empty queue takes, and leaves it empty.
func room(t *testing.T, q *Queue[int32]) int {
	t.Helper()
	n := 0
	for q.Push(int32(n)) {
		n++
	}
	if q.Size() != n {
		t.Errorf("Size = %d, want %d", q.Size(), n)
	}
	for i := 0; i < n; i++ {
		if v, ok := q.Pop(); !ok || v != int32(i) {
			t.Fatalf("Pop = %d, %v; want %d", v, ok, i)
		}
	}
	if v, ok := q.Pop(); ok {
		t.Errorf("Pop = %d from an empty queue", v)
	}
	return n
}

func newCrashQueue(t *testing.T, capacity int) (*Queue[int32], string) {
	t.Helper()
	name := fmt.Sprintf("/test_queue_crash_go_%d", os.Getpid())
	mem, err := NewMemory(name, 64*1024, 8)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		mem.Close()
		mem.Unlink()
	})
	q, err := NewQueue[int32](mem, "q", capacity)
	if err != nil {
		t.Fatal(err)
	}
	return q, name
}

func TestQueueStoppedPeerStopsNobody(t *testing.T) {
	const nobody = 12345 // a number that no process holds
	const message = 77
	steps := []struct {
		name              string
		state             nodeState
		linked, slotEmpty bool
		tail, head        uint32
	}{
		{"claimed", nodeFilling, false, false, 0, 0},
		{"marked", nodeQueued, false, false, 0, 0},
		{"linked", nodeQueued, true, false, 0, 0},
		{"taken", nodeTaken, true, false, 1, 0},
		{"slot emptied", nodeTaken, false, true, 1, 0},
		{"head moved", nodeTaken, false, true, 1, 1},
	}
	for _, capacity := range []uint32{1, 4} {
		for _, step := range steps {
			for _, alive := range []bool{false, true} {
				t.Run(fmt.Sprintf("capacity %d, %s, alive %v", capacity, step.name, alive), func(t *testing.T) {
					q, name := newCrashQueue(t, int(capacity))
					number := uint32(nobody)
					if alive {
						other, err := OpenMemory(name, 0)
						if err != nil {
							t.Fatal(err)
						}
						defer other.Close()
						number = other.peer.number
						if number == 0 {
							t.Fatal("no lock to be had")
						}
					}
					held := nodeWord(0, step.state, number)
					*q.dataPtr(0) = message
					*q.nodePtr(0) = held
					if step.linked {
						*q.slotPtr(0) = slotWord(1, 0)
					}
					if step.slotEmpty {
						*q.slotPtr(0) = slotWord(capacity, queueNil)
					}
					*q.tailPtr(), *q.headPtr() = step.tail, step.head

					delivered := step.name == "linked"
					if v, ok := q.Pop(); ok != delivered || ok && v != message {
						t.Errorf("Pop = %d, %v; want delivered = %v", v, ok, delivered)
					}
					want := int(capacity)
					if alive && !delivered {
						want-- // it still has its node
					}
					if got := room(t, q); got != want {
						t.Errorf("room for %d messages, want %d", got, want)
					}
					if alive && !delivered && *q.nodePtr(0) != held {
						t.Errorf("node of a living process changed to %#x", *q.nodePtr(0))
					}
				})
			}
		}
	}
}

// What a process has sent outlives it. Only the node it still held may be freed
// when a sender runs out of nodes, not the one with its message.
func TestQueueDeliveredMessageOutlivesItsSender(t *testing.T) {
	const nobody = 12345 // a number that no process holds
	q, _ := newCrashQueue(t, 2)
	*q.dataPtr(0) = 77
	*q.nodePtr(0) = nodeWord(0, nodeQueued, nobody)
	*q.slotPtr(0) = slotWord(1, 0)
	*q.tailPtr() = 1
	*q.nodePtr(1) = nodeWord(0, nodeFilling, nobody)

	if !q.Push(78) {
		t.Fatal("no room")
	}
	for _, want := range []int32{77, 78} {
		if v, ok := q.Pop(); !ok || v != want {
			t.Errorf("Pop = %d, %v; want %d", v, ok, want)
		}
	}
}

// A slot is empty and full at numbers that differ by one, which the old layout
// could not tell apart with capacity 1: it took a second message and then hung
// in Pop. And the command-line tool, which did its own arithmetic, called a
// full queue not full.
func TestQueueCapacityOne(t *testing.T) {
	q, _ := newCrashQueue(t, 1)
	for i := int32(0); i < 5; i++ {
		if !q.Push(i) {
			t.Fatalf("Push %d failed", i)
		}
		if q.Push(-1) {
			t.Fatal("a second message was accepted")
		}
		st, err := InspectQueue(q.memory, "q")
		if want := (QueueStats{Capacity: 1, ElemSize: 4, Size: 1, Full: true}); err != nil || st != want {
			t.Errorf("InspectQueue = %+v, %v; want %+v", st, err, want)
		}
		if v, ok := q.Pop(); !ok || v != i {
			t.Fatalf("Pop = %d, %v; want %d", v, ok, i)
		}
		if _, ok := q.Pop(); ok {
			t.Fatal("Pop from an empty queue")
		}
	}
}
