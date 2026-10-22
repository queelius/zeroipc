package zeroipc

// Crash-safety: Push and Pop each move one node between the two lists, one
// CAS to take it and one to give it back. A peer that dies in between holds
// a node that is on neither list. These tests simulate such a ghost by
// unlinking a node directly in shared memory, exactly as take does, then
// assert every other operation completes and the only loss is the ghost's
// node (and, mid-Pop, its item).

import (
	"fmt"
	"os"
	"sync/atomic"
	"testing"
)

// ghostTake unlinks the first node of a list and keeps it: the state a peer
// leaves behind if it dies right after take's CAS.
func ghostTake[T Numeric](s *Stack[T], list *uint64) uint32 {
	old := atomic.LoadUint64(list)
	node := uint32(old)
	if node == stackNil {
		return stackNil
	}
	atomic.StoreUint64(list, stackPack(uint32(old>>32)+1, atomic.LoadUint32(s.nextPtr(node))))
	return node
}

func newCrashStack(t *testing.T, capacity int) *Stack[int32] {
	t.Helper()
	name := fmt.Sprintf("/test_crash_%d", os.Getpid())
	mem, err := NewMemory(name, 1024*1024, 64)
	if err != nil {
		t.Fatalf("NewMemory failed: %v", err)
	}
	t.Cleanup(func() {
		mem.Close()
		mem.Unlink()
	})
	s, err := NewStack[int32](mem, "s", capacity)
	if err != nil {
		t.Fatalf("NewStack failed: %v", err)
	}
	return s
}

func TestStackPusherDiedHoldingAFreeNode(t *testing.T) {
	s := newCrashStack(t, 4)
	if !s.Push(1) {
		t.Fatal("setup push failed")
	}
	if ghostTake(s, s.freePtr()) == stackNil {
		t.Fatal("no free node to strand")
	}

	if !s.Push(2) || !s.Push(3) {
		t.Fatal("push failed beside a ghost")
	}
	if s.Push(4) {
		t.Error("ghost's node was reused")
	}
	if !s.Full() {
		t.Error("stack with every live node used should be full")
	}
	if v, ok := s.Top(); !ok || v != 3 {
		t.Errorf("Top = %v, %v; want 3, true", v, ok)
	}
	for _, want := range []int32{3, 2, 1} {
		if v, ok := s.Pop(); !ok || v != want {
			t.Errorf("Pop = %v, %v; want %v, true", v, ok, want)
		}
	}
	if _, ok := s.Pop(); ok {
		t.Error("Pop succeeded on an empty stack")
	}
}

func TestStackPopperDiedHoldingAnItem(t *testing.T) {
	s := newCrashStack(t, 4)
	for _, v := range []int32{1, 2, 3} {
		if !s.Push(v) {
			t.Fatal("setup push failed")
		}
	}
	if ghostTake(s, s.headPtr()) == stackNil {
		t.Fatal("no item to strand")
	}

	// The ghost's item (3) is gone with it; everything else is intact.
	if v, ok := s.Top(); !ok || v != 2 {
		t.Errorf("Top = %v, %v; want 2, true", v, ok)
	}
	if v, ok := s.Pop(); !ok || v != 2 {
		t.Errorf("Pop = %v, %v; want 2, true", v, ok)
	}
	if !s.Push(5) || !s.Push(6) {
		t.Fatal("push failed beside a ghost")
	}
	if s.Push(7) {
		t.Error("ghost's node was reused")
	}
	for _, want := range []int32{6, 5, 1} {
		if v, ok := s.Pop(); !ok || v != want {
			t.Errorf("Pop = %v, %v; want %v, true", v, ok, want)
		}
	}
	if !s.Empty() {
		t.Error("stack should be empty")
	}
}

func TestStackGhostsNeverBlockOtherPeers(t *testing.T) {
	// Strand every node but one; the survivor must still cycle freely.
	s := newCrashStack(t, 8)
	for i := 0; i < 7; i++ {
		if ghostTake(s, s.freePtr()) == stackNil {
			t.Fatal("ran out of free nodes")
		}
	}
	for round := int32(0); round < 1000; round++ {
		if !s.Push(round) {
			t.Fatalf("round %d: push failed", round)
		}
		if s.Push(-1) {
			t.Fatalf("round %d: second push succeeded", round)
		}
		if v, ok := s.Pop(); !ok || v != round {
			t.Fatalf("round %d: Pop = %v, %v", round, v, ok)
		}
		if _, ok := s.Pop(); ok {
			t.Fatalf("round %d: Pop succeeded on empty", round)
		}
	}
}
