package zeroipc

import (
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"sync/atomic"
	"unsafe"
)

// StackHeaderSize is the size of the stack header in bytes.
// Layout: head(8) + free(8) + capacity(4) + elem_size(4) + count(4) + reserved(4)
const StackHeaderSize = 32

// stackNil ends a list: it is never a valid node index.
const stackNil uint32 = 0xFFFFFFFF

// stackLayoutSize is the total size of a Stack:
// [Header(32)][data: elem*capacity][pad to 8][uint32 next*capacity].
func stackLayoutSize(capacity, elemSize int) int {
	return StackHeaderSize + align8(capacity*elemSize) + capacity*4
}

func stackPack(tag, node uint32) uint64 { return uint64(tag)<<32 | uint64(node) }

// Stack is a lock-free bounded LIFO stack in shared memory (format v3).
//
// Nodes live in a fixed array and are linked by index through a parallel
// next array. Two Treiber lists share them: head (the items, top first) and
// free (unused nodes). Each list word packs a 32-bit tag above a 32-bit node
// index; every successful CAS increments the tag, so a node that is popped
// and re-pushed between a load and a CAS cannot be mistaken for an unchanged
// list (ABA).
//
//	Push: take a node from free, write the payload, link it onto head
//	Pop:  unlink a node from head, copy the payload, return it to free
//
// No operation ever waits for another. A peer that dies between the two
// steps of Push or Pop leaks that one node (and, mid-Pop, its item); the
// stack stays consistent and usable.
//
// Binary layout (matching C++):
//   - head: uint64 (atomic, offset 0) - (tag << 32) | node
//   - free: uint64 (atomic, offset 8) - (tag << 32) | node
//   - capacity: uint32 (offset 16)
//   - elem_size: uint32 (offset 20)
//   - count: int32 (atomic, offset 24)
//   - reserved: uint32 (offset 28)
//   - data: capacity * elem_size bytes (offset 32)
//   - next: capacity * 4 bytes (at 32 + align8(elem_size*capacity))
type Stack[T Numeric] struct {
	memory   *Memory
	name     string
	offset   int
	capacity uint32
	elemSize uint32
}

// NewStack creates a new stack in shared memory.
func NewStack[T Numeric](memory *Memory, name string, capacity int) (*Stack[T], error) {
	if len(name) >= NameSize {
		return nil, errors.New("name too long (max 31 characters)")
	}
	// count is an int32, and stackNil must never be a valid node index.
	if capacity <= 0 || capacity > math.MaxInt32 {
		return nil, errors.New("capacity must be in [1, MaxInt32]")
	}

	var zero T
	elemSize := int(unsafe.Sizeof(zero))

	if entry := memory.Find(name); entry != nil {
		return nil, fmt.Errorf("stack '%s' already exists", name)
	}

	offset, err := memory.Allocate(name, stackLayoutSize(capacity, elemSize))
	if err != nil {
		return nil, fmt.Errorf("failed to allocate: %w", err)
	}

	data := memory.Data()
	binary.LittleEndian.PutUint32(data[offset+16:], uint32(capacity))
	binary.LittleEndian.PutUint32(data[offset+20:], uint32(elemSize))
	binary.LittleEndian.PutUint32(data[offset+24:], 0) // count
	binary.LittleEndian.PutUint32(data[offset+28:], 0) // reserved

	s := &Stack[T]{
		memory:   memory,
		name:     name,
		offset:   offset,
		capacity: uint32(capacity),
		elemSize: uint32(elemSize),
	}

	// Every node starts on the free list, in index order.
	for i := uint32(0); i < s.capacity; i++ {
		link := stackNil
		if i+1 < s.capacity {
			link = i + 1
		}
		atomic.StoreUint32(s.nextPtr(i), link)
	}
	atomic.StoreUint64(s.headPtr(), stackPack(0, stackNil))
	atomic.StoreUint64(s.freePtr(), stackPack(0, 0))

	return s, nil
}

// OpenStack opens an existing stack in shared memory.
func OpenStack[T Numeric](memory *Memory, name string) (*Stack[T], error) {
	entry := memory.Find(name)
	if entry == nil {
		return nil, fmt.Errorf("stack '%s' not found", name)
	}

	var zero T
	elemSize := int(unsafe.Sizeof(zero))

	offset := int(entry.Offset)
	if int(entry.Size) < StackHeaderSize {
		return nil, fmt.Errorf("stack '%s' entry is smaller than its header", name)
	}
	data := memory.Data()
	capacity := binary.LittleEndian.Uint32(data[offset+16:])
	storedElemSize := binary.LittleEndian.Uint32(data[offset+20:])

	if int(storedElemSize) != elemSize {
		return nil, fmt.Errorf("element size mismatch: stored %d, expected %d", storedElemSize, elemSize)
	}

	// Every later access trusts capacity; it must describe a layout that fits
	// inside the space the table actually reserved.
	if capacity == 0 || capacity > math.MaxInt32 ||
		stackLayoutSize(int(capacity), elemSize) > int(entry.Size) {
		return nil, fmt.Errorf("stack layout (capacity %d) exceeds its table entry (%d bytes)", capacity, entry.Size)
	}

	return &Stack[T]{
		memory:   memory,
		name:     name,
		offset:   offset,
		capacity: capacity,
		elemSize: uint32(elemSize),
	}, nil
}

func (s *Stack[T]) headPtr() *uint64 {
	return (*uint64)(unsafe.Pointer(&s.memory.Data()[s.offset]))
}

func (s *Stack[T]) freePtr() *uint64 {
	return (*uint64)(unsafe.Pointer(&s.memory.Data()[s.offset+8]))
}

func (s *Stack[T]) countPtr() *int32 {
	return (*int32)(unsafe.Pointer(&s.memory.Data()[s.offset+24]))
}

func (s *Stack[T]) nextPtr(node uint32) *uint32 {
	at := s.offset + StackHeaderSize + align8(int(s.capacity)*int(s.elemSize)) + int(node)*4
	return (*uint32)(unsafe.Pointer(&s.memory.Data()[at]))
}

func (s *Stack[T]) dataPtr(node uint32) *T {
	at := s.offset + StackHeaderSize + int(node)*int(s.elemSize)
	return (*T)(unsafe.Pointer(&s.memory.Data()[at]))
}

// take unlinks the first node of a list; stackNil if the list is empty.
// Go's sync/atomic operations are sequentially consistent, which subsumes the
// acquire/release pairing the C and C++ versions spell out.
func (s *Stack[T]) take(list *uint64) uint32 {
	for {
		old := atomic.LoadUint64(list)
		node := uint32(old)
		if node == stackNil {
			return stackNil
		}
		after := atomic.LoadUint32(s.nextPtr(node))
		if atomic.CompareAndSwapUint64(list, old, stackPack(uint32(old>>32)+1, after)) {
			return node
		}
	}
}

// give links an owned node at the front of a list.
func (s *Stack[T]) give(list *uint64, node uint32) {
	for {
		old := atomic.LoadUint64(list)
		atomic.StoreUint32(s.nextPtr(node), uint32(old))
		if atomic.CompareAndSwapUint64(list, old, stackPack(uint32(old>>32)+1, node)) {
			return
		}
	}
}

// Push adds an element to the top of the stack. Returns false if full.
func (s *Stack[T]) Push(value T) bool {
	node := s.take(s.freePtr())
	if node == stackNil {
		return false
	}
	// Counted before linking (and uncounted after unlinking in Pop), so
	// count never drops below the number of linked items.
	atomic.AddInt32(s.countPtr(), 1)
	*s.dataPtr(node) = value
	s.give(s.headPtr(), node)
	return true
}

// Pop removes and returns the top element, or the zero value and false if
// the stack is empty.
func (s *Stack[T]) Pop() (T, bool) {
	node := s.take(s.headPtr())
	if node == stackNil {
		var zero T
		return zero, false
	}
	value := *s.dataPtr(node)
	atomic.AddInt32(s.countPtr(), -1)
	s.give(s.freePtr(), node)
	return value, true
}

// Top returns the top element without removing it, or the zero value and
// false if the stack is empty.
//
// Seqlock-style: copy the head node's payload, then confirm that head (tag
// included) did not change. An unchanged head means the node was never
// unlinked, so nobody could have been rewriting its payload. If head moved,
// the copy may be torn and is discarded.
func (s *Stack[T]) Top() (T, bool) {
	for {
		seen := atomic.LoadUint64(s.headPtr())
		node := uint32(seen)
		if node == stackNil {
			var zero T
			return zero, false
		}
		value := *s.dataPtr(node)
		if atomic.LoadUint64(s.headPtr()) == seen {
			return value, true
		}
	}
}

// Empty reports whether the stack has no items.
func (s *Stack[T]) Empty() bool {
	return uint32(atomic.LoadUint64(s.headPtr())) == stackNil
}

// Full reports whether every node holds an item.
func (s *Stack[T]) Full() bool {
	return uint32(atomic.LoadUint64(s.freePtr())) == stackNil
}

// Size returns the number of items. Exact when quiescent; under concurrency
// it may count an item whose Push or Pop is still in flight.
func (s *Stack[T]) Size() int {
	n := atomic.LoadInt32(s.countPtr())
	if n < 0 {
		return 0
	}
	return int(n)
}

// Capacity returns the maximum number of elements the stack can hold.
func (s *Stack[T]) Capacity() int {
	return int(s.capacity)
}

// StackStats describes a stack without knowing its element type.
type StackStats struct {
	Capacity int
	ElemSize int
	Size     int
	Empty    bool
	Full     bool
}

// InspectStack reports a stack's header fields and occupancy, for tools that
// do not know the element type. It applies the same layout validation as
// OpenStack.
func InspectStack(memory *Memory, name string) (StackStats, error) {
	entry := memory.Find(name)
	if entry == nil || int(entry.Size) < StackHeaderSize {
		return StackStats{}, fmt.Errorf("stack '%s' not found", name)
	}
	data := memory.Data()[entry.Offset:]
	// The element type only matters for payload access, so a byte-typed view
	// over the stored elem_size answers every occupancy question.
	s := &Stack[uint8]{
		memory:   memory,
		name:     name,
		offset:   int(entry.Offset),
		capacity: binary.LittleEndian.Uint32(data[16:]),
		elemSize: binary.LittleEndian.Uint32(data[20:]),
	}
	if s.capacity == 0 || s.capacity > math.MaxInt32 || s.elemSize == 0 ||
		stackLayoutSize(int(s.capacity), int(s.elemSize)) > int(entry.Size) {
		return StackStats{}, fmt.Errorf("stack '%s' has an invalid layout", name)
	}
	return StackStats{
		Capacity: s.Capacity(),
		ElemSize: int(s.elemSize),
		Size:     s.Size(),
		Empty:    s.Empty(),
		Full:     s.Full(),
	}, nil
}

// Name returns the stack name.
func (s *Stack[T]) Name() string {
	return s.name
}
