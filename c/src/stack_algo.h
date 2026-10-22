#ifndef ZEROIPC_STACK_ALGO_H
#define ZEROIPC_STACK_ALGO_H

/*
 * Lock-free bounded LIFO stack over shared memory, format v3.
 *
 * Header-only on purpose: the static library (stack.c) and the
 * self-contained FFI shared object (ffi.c) compile this one copy of the
 * algorithm instead of keeping two in step. Matches C++ Stack<T>, Go and
 * Python byte for byte.
 *
 * Layout:
 *   [head:u64][free:u64][capacity:u32][elem_size:u32][count:i32][reserved:u32]  32 bytes
 *   [data: elem_size * capacity]
 *   [pad to 8-byte boundary]
 *   [next: u32 * capacity]
 *
 * Nodes are linked by index through `next`. Two Treiber lists share them:
 * `head` (items, top first) and `free` (unused nodes). Each list word packs
 * a 32-bit tag above a 32-bit node index (NIL = 0xFFFFFFFF ends a list);
 * every successful CAS increments the tag, so a node popped and re-pushed
 * between a load and a CAS cannot pass for an unchanged list (ABA).
 *
 *   push: take a node from `free`, write the payload, give it to `head`
 *   pop:  take a node from `head`, copy the payload, give it to `free`
 *
 * No operation ever waits for another. A peer that dies between take and
 * give leaks that one node (and, mid-pop, its item); everything else stays
 * consistent and usable.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    _Atomic uint64_t head;     /* item list:      (tag << 32) | node */
    _Atomic uint64_t free;     /* free-node list: (tag << 32) | node */
    uint32_t capacity;
    uint32_t elem_size;
    _Atomic int32_t count;     /* items; see zipc_stack_size */
    uint32_t reserved;
} zipc_stack_header_t;

_Static_assert(sizeof(zipc_stack_header_t) == 32, "Stack header must be 32 bytes");

#define ZIPC_STACK_NIL 0xFFFFFFFFu
/* count is an i32, and NIL must never be a valid node index. */
#define ZIPC_STACK_MAX_CAPACITY 0x7FFFFFFFu

static inline size_t zipc_stack_next_offset(uint32_t elem_size, uint32_t capacity) {
    return ((size_t)elem_size * capacity + 7u) & ~(size_t)7u;
}

static inline size_t zipc_stack_layout_size(uint32_t elem_size, uint32_t capacity) {
    return sizeof(zipc_stack_header_t) + zipc_stack_next_offset(elem_size, capacity)
         + sizeof(uint32_t) * (size_t)capacity;
}

/* Capacity and elem_size describe a well-formed stack (sizes not checked). */
static inline int zipc_stack_header_ok(const zipc_stack_header_t* h) {
    return h->capacity != 0 && h->capacity <= ZIPC_STACK_MAX_CAPACITY
        && h->elem_size != 0;
}

static inline char* zipc_stack_data(zipc_stack_header_t* h) {
    return (char*)h + sizeof(zipc_stack_header_t);
}

static inline _Atomic uint32_t* zipc_stack_next(zipc_stack_header_t* h) {
    return (_Atomic uint32_t*)(zipc_stack_data(h)
                               + zipc_stack_next_offset(h->elem_size, h->capacity));
}

static inline uint64_t zipc_stack_pack(uint32_t tag, uint32_t node) {
    return ((uint64_t)tag << 32) | node;
}

/* Initialize a freshly allocated stack: every node on the free list. */
static inline void zipc_stack_init(zipc_stack_header_t* h,
                                   uint32_t elem_size, uint32_t capacity) {
    h->capacity = capacity;
    h->elem_size = elem_size;
    h->reserved = 0;
    atomic_store_explicit(&h->count, 0, memory_order_relaxed);
    _Atomic uint32_t* next = zipc_stack_next(h);
    for (uint32_t i = 0; i < capacity; ++i) {
        atomic_store_explicit(&next[i], i + 1 < capacity ? i + 1 : ZIPC_STACK_NIL,
                              memory_order_relaxed);
    }
    atomic_store_explicit(&h->head, zipc_stack_pack(0, ZIPC_STACK_NIL),
                          memory_order_relaxed);
    atomic_store_explicit(&h->free, zipc_stack_pack(0, 0), memory_order_release);
}

/* Unlink the first node of a list; NIL if empty. The acquire on success
 * pairs with the release in zipc_stack_give, making the node's payload and
 * link visible to the new owner. */
static inline uint32_t zipc_stack_take(zipc_stack_header_t* h, _Atomic uint64_t* list) {
    _Atomic uint32_t* next = zipc_stack_next(h);
    uint64_t old = atomic_load_explicit(list, memory_order_acquire);
    for (;;) {
        uint32_t node = (uint32_t)old;
        if (node == ZIPC_STACK_NIL) return ZIPC_STACK_NIL;
        uint32_t after = atomic_load_explicit(&next[node], memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                list, &old, zipc_stack_pack((uint32_t)(old >> 32) + 1, after),
                memory_order_acq_rel, memory_order_acquire)) {
            return node;
        }
    }
}

/* Link an owned node at the front of a list. The release publishes the
 * node's payload (and our reads of it) to whoever takes it next. */
static inline void zipc_stack_give(zipc_stack_header_t* h, _Atomic uint64_t* list,
                                   uint32_t node) {
    _Atomic uint32_t* next = zipc_stack_next(h);
    uint64_t old = atomic_load_explicit(list, memory_order_relaxed);
    for (;;) {
        atomic_store_explicit(&next[node], (uint32_t)old, memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                list, &old, zipc_stack_pack((uint32_t)(old >> 32) + 1, node),
                memory_order_release, memory_order_relaxed)) {
            return;
        }
    }
}

/* 1 on success, 0 if full. */
static inline int zipc_stack_push(zipc_stack_header_t* h, const void* value) {
    uint32_t node = zipc_stack_take(h, &h->free);
    if (node == ZIPC_STACK_NIL) return 0;
    /* Counted before linking (and uncounted after unlinking in pop), so
     * count never drops below the number of linked items. */
    atomic_fetch_add_explicit(&h->count, 1, memory_order_relaxed);
    memcpy(zipc_stack_data(h) + (size_t)node * h->elem_size, value, h->elem_size);
    zipc_stack_give(h, &h->head, node);
    return 1;
}

/* 1 on success, 0 if empty. */
static inline int zipc_stack_pop(zipc_stack_header_t* h, void* out) {
    uint32_t node = zipc_stack_take(h, &h->head);
    if (node == ZIPC_STACK_NIL) return 0;
    memcpy(out, zipc_stack_data(h) + (size_t)node * h->elem_size, h->elem_size);
    atomic_fetch_sub_explicit(&h->count, 1, memory_order_relaxed);
    zipc_stack_give(h, &h->free, node);
    return 1;
}

/* Peek; 1 on success, 0 if empty. Seqlock-style: copy the head node's
 * payload, then confirm head (tag included) did not change. An unchanged
 * head means the node was never unlinked, so nobody could have been
 * rewriting its payload; if head moved, the copy may be torn and is
 * discarded. */
static inline int zipc_stack_top(zipc_stack_header_t* h, void* out) {
    for (;;) {
        uint64_t seen = atomic_load_explicit(&h->head, memory_order_acquire);
        uint32_t node = (uint32_t)seen;
        if (node == ZIPC_STACK_NIL) return 0;
        memcpy(out, zipc_stack_data(h) + (size_t)node * h->elem_size, h->elem_size);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&h->head, memory_order_relaxed) == seen) return 1;
    }
}

static inline int zipc_stack_empty(zipc_stack_header_t* h) {
    return (uint32_t)atomic_load_explicit(&h->head, memory_order_acquire) == ZIPC_STACK_NIL;
}

static inline int zipc_stack_full(zipc_stack_header_t* h) {
    return (uint32_t)atomic_load_explicit(&h->free, memory_order_acquire) == ZIPC_STACK_NIL;
}

/* Exact when quiescent; under concurrency it may count an item whose push
 * or pop is still in flight. */
static inline uint32_t zipc_stack_size(zipc_stack_header_t* h) {
    int32_t n = atomic_load_explicit(&h->count, memory_order_acquire);
    return n < 0 ? 0 : (uint32_t)n;
}

#endif /* ZEROIPC_STACK_ALGO_H */
