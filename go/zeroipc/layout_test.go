package zeroipc

// Section layout regression: the queue's slots must start at
// header(16) + align8(elem_size * capacity), the stack's link array at
// header(32) + align8(elem_size * capacity).
// These tests recompute that offset from the spec formula and verify, via
// raw reads of the mapped memory at the computed address, that the
// implementation actually placed the side arrays there.

import (
	"encoding/binary"
	"fmt"
	"os"
	"testing"
	"unsafe"
)

// specAlign8 is the spec formula, written independently of the
// implementation's align8 so a drift in either shows up.
func specAlign8(n int) int { return (n + 7) &^ 7 }

func checkQueueLayout[T Numeric](t *testing.T, mem *Memory, name string, capacity int) {
	t.Helper()

	q, err := NewQueue[T](mem, name, capacity)
	if err != nil {
		t.Fatalf("NewQueue(%s) failed: %v", name, err)
	}

	// The queue rounds the requested capacity up to a power of two
	// (wrap-safety); the layout is computed from the actual capacity.
	actualCap := q.Capacity()
	if actualCap < capacity || actualCap&(actualCap-1) != 0 {
		t.Errorf("capacity %d not rounded to a power of two >= %d", actualCap, capacity)
	}

	entry := mem.Find(name)
	if entry == nil {
		t.Fatalf("table entry %q not found", name)
	}

	var zero T
	elemSize := int(unsafe.Sizeof(zero))
	slotsOff := 16 + specAlign8(elemSize*actualCap)
	nodesOff := slotsOff + 8*actualCap

	if got, want := int(entry.Size), nodesOff+8*actualCap; got != want {
		t.Errorf("elem_size %d: table entry size = %d, want %d", elemSize, got, want)
	}

	// Fresh: slot i waits for turn i and holds no node; every node is free.
	data := mem.Data()[entry.Offset:]
	for i := 0; i < actualCap; i++ {
		slot := binary.LittleEndian.Uint64(data[slotsOff+i*8:])
		node := binary.LittleEndian.Uint64(data[nodesOff+i*8:])
		if slot != uint64(i)<<32|0xFFFFFFFF || node != 0 {
			t.Errorf("elem_size %d: slot %d = %#x, node = %#x at spec offsets",
				elemSize, i, slot, node)
		}
	}
}

func checkStackLayout[T Numeric](t *testing.T, mem *Memory, name string, capacity int) {
	t.Helper()

	s, err := NewStack[T](mem, name, capacity)
	if err != nil {
		t.Fatalf("NewStack(%s) failed: %v", name, err)
	}

	entry := mem.Find(name)
	if entry == nil {
		t.Fatalf("table entry %q not found", name)
	}

	var zero T
	elemSize := int(unsafe.Sizeof(zero))
	sideOff := 32 + specAlign8(elemSize*capacity)

	if got, want := int(entry.Size), sideOff+capacity*4; got != want {
		t.Errorf("elem_size %d: table entry size = %d, want %d", elemSize, got, want)
	}

	data := mem.Data()
	base := int(entry.Offset)
	linkAt := func(i int) uint32 {
		return binary.LittleEndian.Uint32(data[base+sideOff+i*4:])
	}
	indexAt := func(off int) uint32 { // low half of a list word
		return binary.LittleEndian.Uint32(data[base+off:])
	}

	// Fresh: every node on the free list in index order, head empty.
	for i := 0; i < capacity; i++ {
		want := uint32(i + 1)
		if i+1 == capacity {
			want = 0xFFFFFFFF
		}
		if linkAt(i) != want {
			t.Errorf("elem_size %d: fresh next[%d] = %d at spec offset, want %d",
				elemSize, i, linkAt(i), want)
		}
	}
	if indexAt(0) != 0xFFFFFFFF || indexAt(8) != 0 {
		t.Errorf("elem_size %d: fresh head/free = %d/%d, want NIL/0",
			elemSize, indexAt(0), indexAt(8))
	}

	// Push two: nodes 0 then 1 leave the free list; head is 1 -> 0.
	if !s.Push(1) || !s.Push(2) {
		t.Fatalf("push failed")
	}
	if indexAt(0) != 1 || indexAt(8) != 2 || linkAt(1) != 0 || linkAt(0) != 0xFFFFFFFF {
		t.Errorf("elem_size %d: after two pushes head=%d free=%d next[1]=%d next[0]=%d",
			elemSize, indexAt(0), indexAt(8), linkAt(1), linkAt(0))
	}
	payload := func(node int) T { return *(*T)(unsafe.Pointer(&data[base+32+node*elemSize])) }
	if payload(0) != 1 || payload(1) != 2 {
		t.Errorf("elem_size %d: payloads not at 32 + node*elem_size", elemSize)
	}

	// Pop returns node 1 to the front of the free list: free is 1 -> 2.
	if v, ok := s.Pop(); !ok || v != 2 {
		t.Fatalf("pop = %v, %v", v, ok)
	}
	if indexAt(8) != 1 || linkAt(1) != 2 {
		t.Errorf("elem_size %d: after pop free=%d next[1]=%d, want 1, 2",
			elemSize, indexAt(8), linkAt(1))
	}
}

func TestSectionAlignmentLayout(t *testing.T) {
	name := fmt.Sprintf("/test_layout_%d", os.Getpid())
	mem, err := NewMemory(name, 1024*1024, 64)
	if err != nil {
		t.Fatalf("NewMemory failed: %v", err)
	}
	defer func() {
		mem.Close()
		mem.Unlink()
	}()

	checkQueueLayout[int8](t, mem, "q_i8", 5)     // 5 -> pad to 8
	checkQueueLayout[uint32](t, mem, "q_u32", 5)  // 20 -> pad to 24
	checkQueueLayout[float64](t, mem, "q_f64", 5) // 40, no pad
	checkStackLayout[int8](t, mem, "s_i8", 5)
	checkStackLayout[uint32](t, mem, "s_u32", 5)
	checkStackLayout[float64](t, mem, "s_f64", 5)
}
