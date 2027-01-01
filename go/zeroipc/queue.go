package zeroipc

import (
	"encoding/binary"
	"errors"
	"fmt"
	"sync/atomic"
	"unsafe"
)

// QueueHeaderSize is the size of the queue header in bytes.
// Layout: head(4) + tail(4) + capacity(4) + elem_size(4) = 16 bytes
const QueueHeaderSize = 16

const (
	// queueNil in a slot means that it holds no node.
	queueNil uint32 = 0xFFFFFFFF
	// Turns are compared by their signed difference, which must stay in range.
	maxQueueCapacity = 1 << 30
	maxPeer          = 1<<30 - 1 // a peer's number has 30 bits
)

// A free node is the word 0. The turn of a node being filled is 0.
const nodeFree uint64 = 0

type nodeState uint32

const (
	nodeFilling nodeState = 1
	nodeQueued  nodeState = 2
	nodeTaken   nodeState = 3
)

func slotWord(turn, node uint32) uint64 { return uint64(turn)<<32 | uint64(node) }
func nodeWord(turn uint32, state nodeState, peer uint32) uint64 {
	return uint64(turn)<<32 | uint64(state)<<30 | uint64(peer)
}
func turnOf(word uint64) uint32     { return uint32(word >> 32) }
func nodeOf(slot uint64) uint32     { return uint32(slot) }
func stateOf(node uint64) nodeState { return nodeState(uint32(node) >> 30) }
func peerOf(node uint64) uint32     { return uint32(node) & maxPeer }
func isQueued(node uint64, turn uint32) bool {
	return stateOf(node) == nodeQueued && turnOf(node) == turn
}

// queueLayoutSize is the total size of a Queue:
// [Header(16)][data: elem*capacity][pad to 8][slot: u64*capacity][node: u64*capacity].
func queueLayoutSize(capacity, elemSize int) int {
	return QueueHeaderSize + align8(capacity*elemSize) + 2*8*capacity
}

// nextPowerOfTwo rounds n up to the next power of two. Turns map to slots by
// turn % capacity, which stays right when the turns wrap at 2^32 only if
// capacity is a power of two.
func nextPowerOfTwo(n int) int {
	p := 1
	for p < n {
		p <<= 1
	}
	return p
}

// Queue is a lock-free bounded FIFO queue in shared memory (format v3): any
// number of senders and receivers, any of which may be killed or paused at any
// point without stopping the others.
//
// A message lives in a node. Slots put the nodes in order: turn t, counted from
// 0 and modulo 2^32, uses slot t % capacity.
//
//	slot:  (t, NIL) empty -> (t+1, n) holds node n -> (t+capacity, NIL) ...
//	node:  0 free -> filling -> queued at turn t -> taken at turn t -> 0
//
//	Push: claim a free node, copy the message in, mark it queued at turn t,
//	      link it into slot t. The link is what makes it visible.
//	Pop:  turn the front node from queued to taken, copy the message out, free
//	      the node. The first step is what removes it from the queue.
//
// So both copies happen while nobody else waits, and whatever a process has
// left undone around them (moving head or tail, emptying a slot) the next one
// finishes. All a dead process can leave behind is the node it held, and that
// carries its number (see peer): when a sender finds no free node, it frees
// those whose owners are gone. A message being copied in or out dies with its
// process.
//
// The same steps as c/src/queue_algo.h, which model/ checks. Go's sync/atomic
// operations are sequentially consistent, which subsumes the acquire/release
// pairing the C and C++ versions spell out.
//
// Binary layout (matching C++):
//   - head: uint32 (atomic, offset 0) - turn of the next Pop, or one behind
//   - tail: uint32 (atomic, offset 4) - turn of the next Push, or one behind
//   - capacity: uint32 (offset 8) - always a power of two
//   - elem_size: uint32 (offset 12)
//   - data: capacity * elem_size bytes (offset 16)
//   - slot: capacity * 8 bytes (at 16 + align8(elem_size*capacity)) - (turn << 32) | node
//   - node: capacity * 8 bytes (right after) - (turn << 32) | (state << 30) | peer
type Queue[T Numeric] struct {
	memory   *Memory
	name     string
	offset   int
	capacity uint32
	elemSize uint32
}

// NewQueue creates a new queue in shared memory.
func NewQueue[T Numeric](memory *Memory, name string, capacity int) (*Queue[T], error) {
	if len(name) >= NameSize {
		return nil, errors.New("name too long (max 31 characters)")
	}
	if capacity <= 0 || capacity > maxQueueCapacity {
		return nil, errors.New("capacity must be in [1, 2^30]")
	}
	// Capacity reports the actual value.
	capacity = nextPowerOfTwo(capacity)

	var zero T
	elemSize := int(unsafe.Sizeof(zero))

	// Check if already exists
	if entry := memory.Find(name); entry != nil {
		return nil, fmt.Errorf("queue '%s' already exists", name)
	}

	offset, err := memory.Allocate(name, queueLayoutSize(capacity, elemSize))
	if err != nil {
		return nil, fmt.Errorf("failed to allocate: %w", err)
	}

	data := memory.Data()
	binary.LittleEndian.PutUint32(data[offset+8:], uint32(capacity))
	binary.LittleEndian.PutUint32(data[offset+12:], uint32(elemSize))

	q := &Queue[T]{
		memory:   memory,
		name:     name,
		offset:   offset,
		capacity: uint32(capacity),
		elemSize: uint32(elemSize),
	}
	for i := uint32(0); i < q.capacity; i++ {
		atomic.StoreUint64(q.slotPtr(i), slotWord(i, queueNil))
		atomic.StoreUint64(q.nodePtr(i), nodeFree)
	}
	atomic.StoreUint32(q.headPtr(), 0)
	atomic.StoreUint32(q.tailPtr(), 0)
	return q, nil
}

// OpenQueue opens an existing queue in shared memory.
func OpenQueue[T Numeric](memory *Memory, name string) (*Queue[T], error) {
	q, err := openAnyQueue[T](memory, name)
	if err != nil {
		return nil, err
	}
	var zero T
	if elemSize := uint32(unsafe.Sizeof(zero)); q.elemSize != elemSize {
		return nil, fmt.Errorf("element size mismatch: stored %d, expected %d", q.elemSize, elemSize)
	}
	return q, nil
}

// openAnyQueue opens a queue whatever the size of its elements.
func openAnyQueue[T Numeric](memory *Memory, name string) (*Queue[T], error) {
	entry := memory.Find(name)
	if entry == nil {
		return nil, fmt.Errorf("queue '%s' not found", name)
	}
	if int(entry.Size) < QueueHeaderSize {
		return nil, fmt.Errorf("queue '%s' entry is smaller than its header", name)
	}
	data := memory.Data()[entry.Offset:]
	capacity := binary.LittleEndian.Uint32(data[8:])
	elemSize := binary.LittleEndian.Uint32(data[12:])

	if capacity == 0 || capacity&(capacity-1) != 0 || capacity > maxQueueCapacity || elemSize == 0 {
		return nil, fmt.Errorf("queue capacity %d is zero, too large or not a power of two", capacity)
	}
	// Every later access trusts capacity; it must describe a layout that fits
	// inside the space the table actually reserved.
	if queueLayoutSize(int(capacity), int(elemSize)) > int(entry.Size) {
		return nil, fmt.Errorf("queue layout (capacity %d) exceeds its table entry (%d bytes)", capacity, entry.Size)
	}
	return &Queue[T]{
		memory:   memory,
		name:     name,
		offset:   int(entry.Offset),
		capacity: capacity,
		elemSize: elemSize,
	}, nil
}

func (q *Queue[T]) headPtr() *uint32 {
	return (*uint32)(unsafe.Pointer(&q.memory.Data()[q.offset]))
}

func (q *Queue[T]) tailPtr() *uint32 {
	return (*uint32)(unsafe.Pointer(&q.memory.Data()[q.offset+4]))
}

func (q *Queue[T]) dataPtr(node uint32) *T {
	at := q.offset + QueueHeaderSize + int(node)*int(q.elemSize)
	return (*T)(unsafe.Pointer(&q.memory.Data()[at]))
}

func (q *Queue[T]) slotPtr(turn uint32) *uint64 {
	at := q.offset + QueueHeaderSize + align8(int(q.capacity)*int(q.elemSize)) + int(turn&(q.capacity-1))*8
	return (*uint64)(unsafe.Pointer(&q.memory.Data()[at]))
}

func (q *Queue[T]) nodePtr(node uint32) *uint64 {
	at := q.offset + QueueHeaderSize + align8(int(q.capacity)*int(q.elemSize)) + int(q.capacity+node)*8
	return (*uint64)(unsafe.Pointer(&q.memory.Data()[at]))
}

// finish ends turn t: it empties its slot and moves head on.
func (q *Queue[T]) finish(t uint32, slot uint64) {
	atomic.CompareAndSwapUint64(q.slotPtr(t), slot, slotWord(t+q.capacity, queueNil))
	atomic.CompareAndSwapUint32(q.headPtr(), t, t+1)
}

// back finds the turn of the next Push, and whether there is room for it.
func (q *Queue[T]) back() (turn uint32, room bool) {
	for {
		t := atomic.LoadUint32(q.tailPtr())
		slot := atomic.LoadUint64(q.slotPtr(t))
		if slot == slotWord(t, queueNil) {
			return t, true
		}
		if int32(turnOf(slot)-t) > 0 { // turn t was pushed already
			atomic.CompareAndSwapUint32(q.tailPtr(), t, t+1)
			continue
		}
		// The slot still holds the message of one round ago.
		before := t - q.capacity
		if isQueued(atomic.LoadUint64(q.nodePtr(nodeOf(slot))), before) {
			return t, false
		}
		q.finish(before, slot)
	}
}

type queueFront struct {
	turn       uint32
	slot, node uint64
}

// front finds the next message to Pop, and whether there is one.
func (q *Queue[T]) front() (f queueFront, found bool) {
	for {
		f.turn = atomic.LoadUint32(q.headPtr())
		f.slot = atomic.LoadUint64(q.slotPtr(f.turn))
		ahead := int32(turnOf(f.slot) - f.turn)
		if ahead <= 0 {
			return f, false
		}
		if ahead > 1 || nodeOf(f.slot) == queueNil { // this turn is over
			atomic.CompareAndSwapUint32(q.headPtr(), f.turn, f.turn+1)
			continue
		}
		f.node = atomic.LoadUint64(q.nodePtr(nodeOf(f.slot)))
		if isQueued(f.node, f.turn) {
			return f, true
		}
		q.finish(f.turn, f.slot) // taken, but the slot not yet emptied
	}
}

// claim takes a free node and becomes its owner, in one step; queueNil if there
// is none. Messages mostly leave in the order they came, so the first node we
// look at is mostly free.
func (q *Queue[T]) claim(t uint32) uint32 {
	mine := nodeWord(0, nodeFilling, q.memory.peer.number)
	for i := uint32(0); i < q.capacity; i++ {
		n := (t + i) & (q.capacity - 1)
		if atomic.LoadUint64(q.nodePtr(n)) == nodeFree &&
			atomic.CompareAndSwapUint64(q.nodePtr(n), nodeFree, mine) {
			return n
		}
	}
	return queueNil
}

func (q *Queue[T]) isLinked(n uint32, node uint64) bool {
	t := turnOf(node)
	return stateOf(node) == nodeQueued && atomic.LoadUint64(q.slotPtr(t)) == slotWord(t+1, n)
}

// isAbandoned reports whether a process that has ended was the last to have
// this node.
func (q *Queue[T]) isAbandoned(node uint64) bool {
	me := &q.memory.peer
	return node != nodeFree && peerOf(node) != me.number && me.gone(peerOf(node))
}

// reclaim frees the nodes that dead processes held.
func (q *Queue[T]) reclaim() {
	for n := uint32(0); n < q.capacity; n++ {
		node := atomic.LoadUint64(q.nodePtr(n))
		// Look at the slot again once the owner is known to be dead: it may
		// have linked its message after we looked, and then the message counts.
		if !q.isLinked(n, node) && q.isAbandoned(node) && !q.isLinked(n, node) {
			atomic.CompareAndSwapUint64(q.nodePtr(n), node, nodeFree)
		}
	}
}

// Push adds an element to the queue. Returns false if the queue is full. It is
// also full while the last free nodes are in the hands of processes in the
// middle of a Push or a Pop.
func (q *Queue[T]) Push(value T) bool {
	n := queueNil // our node, once it holds the message
	var mine uint64
	reclaimed := false
	for {
		t, room := q.back()
		if !room {
			if n != queueNil {
				atomic.CompareAndSwapUint64(q.nodePtr(n), mine, nodeFree)
			}
			return false
		}
		if n == queueNil {
			n = q.claim(t)
			if n != queueNil {
				mine = nodeWord(0, nodeFilling, q.memory.peer.number)
				*q.dataPtr(n) = value
			} else if !reclaimed {
				q.reclaim()
				reclaimed = true
			} else {
				return false
			}
			continue // that took a while: look at tail again
		}
		queued := nodeWord(t, nodeQueued, q.memory.peer.number)
		if !atomic.CompareAndSwapUint64(q.nodePtr(n), mine, queued) {
			n = queueNil // our lock was lost and the node taken from us
			continue
		}
		mine = queued
		if atomic.CompareAndSwapUint64(q.slotPtr(t), slotWord(t, queueNil), slotWord(t+1, n)) {
			atomic.CompareAndSwapUint32(q.tailPtr(), t, t+1)
			return true
		}
	}
}

// Pop removes and returns an element from the queue.
// Returns the value and true if successful, or zero value and false if empty.
func (q *Queue[T]) Pop() (T, bool) {
	for {
		f, found := q.front()
		if !found {
			var zero T
			return zero, false
		}
		n := nodeOf(f.slot)
		mine := nodeWord(f.turn, nodeTaken, q.memory.peer.number)
		if !atomic.CompareAndSwapUint64(q.nodePtr(n), f.node, mine) {
			continue // someone was faster
		}
		q.finish(f.turn, f.slot)
		value := *q.dataPtr(n)
		if atomic.CompareAndSwapUint64(q.nodePtr(n), mine, nodeFree) {
			return value, true
		}
		// Our lock was lost and the node reused, so the copy is worthless.
	}
}

// TryPush is an alias for Push (both are non-blocking).
func (q *Queue[T]) TryPush(value T) bool {
	return q.Push(value)
}

// TryPop is an alias for Pop (both are non-blocking).
func (q *Queue[T]) TryPop() (T, bool) {
	return q.Pop()
}

// Empty reports whether there is nothing to Pop.
func (q *Queue[T]) Empty() bool {
	_, found := q.front()
	return !found
}

// Full reports whether as many messages are waiting as the queue can hold.
func (q *Queue[T]) Full() bool {
	_, room := q.back()
	return !room
}

// Size returns the number of messages waiting. Exact when nobody else is active.
func (q *Queue[T]) Size() int {
	t, _ := q.back()
	f, _ := q.front()
	if n := int32(t - f.turn); n > 0 {
		return int(n)
	}
	return 0
}

// Capacity returns the maximum number of elements the queue can hold.
func (q *Queue[T]) Capacity() int {
	return int(q.capacity)
}

// Name returns the queue name.
func (q *Queue[T]) Name() string {
	return q.name
}

// QueueStats describes a queue without knowing its element type.
type QueueStats struct {
	Capacity int
	ElemSize int
	Size     int
	Empty    bool
	Full     bool
}

// InspectQueue reports a queue's header fields and occupancy, for tools that do
// not know the element type. It applies the same layout validation as OpenQueue.
func InspectQueue(memory *Memory, name string) (QueueStats, error) {
	// The element type only matters for payload access, so a byte-typed view
	// over the stored elem_size answers every occupancy question.
	q, err := openAnyQueue[uint8](memory, name)
	if err != nil {
		return QueueStats{}, err
	}
	return QueueStats{
		Capacity: q.Capacity(),
		ElemSize: int(q.elemSize),
		Size:     q.Size(),
		Empty:    q.Empty(),
		Full:     q.Full(),
	}, nil
}
