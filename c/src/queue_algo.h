#ifndef ZEROIPC_QUEUE_ALGO_H
#define ZEROIPC_QUEUE_ALGO_H

/*
 * Lock-free bounded FIFO queue over shared memory, format v3: any number of
 * senders and receivers, any of which may be killed or paused at any point
 * without stopping the others.
 *
 * Header-only on purpose, like stack_algo.h: queue.c and ffi.c compile this
 * one copy. Matches C++ Queue<T>, Go and Python byte for byte. model/ checks
 * the algorithm (Queue.tla) and the memory orders of this file (genmc/).
 *
 * Layout:
 *   [head:u32][tail:u32][capacity:u32][elem_size:u32]   16 bytes
 *   [data: elem_size * capacity]
 *   [pad to 8-byte boundary]
 *   [slot: u64 * capacity]   (turn:32 | node:32)
 *   [node: u64 * capacity]   (turn:32 | state:2 | peer:30)
 *
 * A message lives in a node. Slots put the nodes in order: turn t, counted
 * from 0 and modulo 2^32, uses slot t % capacity.
 *
 *   slot:  (t, NIL) empty -> (t+1, n) holds node n -> (t+capacity, NIL) ...
 *   node:  0 free -> filling -> queued at turn t -> taken at turn t -> 0
 *
 *   push: claim a free node, copy the message in, mark it queued at turn t,
 *         link it into slot t. The link is what makes it visible.
 *   pop:  turn the front node from queued to taken, copy the message out, free
 *         the node. The first step is what removes it from the queue.
 *
 * So both copies happen while nobody else waits, and whatever a process has
 * left undone around them (moving head or tail, emptying a slot) the next one
 * finishes. All a dead process can leave behind is the node it held, and that
 * carries its number (peer.h): when a sender finds no free node, it frees those
 * whose owners are gone. A message being copied in or out dies with its
 * process.
 */

#include "peer.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Called before every step that other processes can see. The tests stop a
 * process at each of them in turn. */
#ifndef ZIPC_STEP
#define ZIPC_STEP() ((void)0)
#endif

typedef struct {
    _Atomic uint32_t head;     /* turn of the next pop, or a little behind */
    _Atomic uint32_t tail;     /* turn of the next push, or a little behind */
    uint32_t capacity;         /* a power of two */
    uint32_t elem_size;
} zipc_queue_header_t;

_Static_assert(sizeof(zipc_queue_header_t) == 16, "Queue header must be 16 bytes");

#define ZIPC_QUEUE_NIL 0xFFFFFFFFu
/* Turns are compared by their signed difference, which must stay in range. */
#define ZIPC_QUEUE_MAX_CAPACITY 0x40000000u

/* A free node is the word 0. The turn of a node being filled is 0. */
#define ZIPC_NODE_FREE 0u
typedef enum { ZIPC_NODE_FILLING = 1, ZIPC_NODE_QUEUED = 2, ZIPC_NODE_TAKEN = 3 } zipc_node_state_t;

static inline uint64_t zipc_queue_slot_word(uint32_t turn, uint32_t node) {
    return ((uint64_t)turn << 32) | node;
}
static inline uint64_t zipc_queue_node_word(uint32_t turn, zipc_node_state_t state, uint32_t peer) {
    return ((uint64_t)turn << 32) | ((uint32_t)state << 30) | peer;
}
static inline uint32_t zipc_queue_turn(uint64_t word) { return (uint32_t)(word >> 32); }
static inline uint32_t zipc_queue_index(uint64_t slot) { return (uint32_t)slot; }
static inline uint32_t zipc_queue_state(uint64_t node) { return (uint32_t)node >> 30; }
static inline uint32_t zipc_queue_peer(uint64_t node) { return (uint32_t)node & ZIPC_PEER_MAX; }
static inline int zipc_queue_is_queued(uint64_t node, uint32_t turn) {
    return zipc_queue_state(node) == ZIPC_NODE_QUEUED && zipc_queue_turn(node) == turn;
}

static inline size_t zipc_queue_slots_offset(uint32_t elem_size, uint32_t capacity) {
    return sizeof(zipc_queue_header_t) + (((size_t)elem_size * capacity + 7u) & ~(size_t)7u);
}
static inline size_t zipc_queue_layout_size(uint32_t elem_size, uint32_t capacity) {
    return zipc_queue_slots_offset(elem_size, capacity) + 2 * sizeof(uint64_t) * (size_t)capacity;
}

static inline char* zipc_queue_data(zipc_queue_header_t* h, uint32_t node) {
    return (char*)h + sizeof(zipc_queue_header_t) + (size_t)node * h->elem_size;
}
static inline _Atomic uint64_t* zipc_queue_slot(zipc_queue_header_t* h, uint32_t turn) {
    return (_Atomic uint64_t*)((char*)h + zipc_queue_slots_offset(h->elem_size, h->capacity))
           + (turn & (h->capacity - 1));
}
static inline _Atomic uint64_t* zipc_queue_node(zipc_queue_header_t* h, uint32_t node) {
    return zipc_queue_slot(h, 0) + h->capacity + node;
}

/* Capacity and elem_size describe a well-formed queue (sizes not checked). */
static inline int zipc_queue_header_ok(const zipc_queue_header_t* h) {
    return h->capacity != 0 && (h->capacity & (h->capacity - 1)) == 0
        && h->capacity <= ZIPC_QUEUE_MAX_CAPACITY && h->elem_size != 0;
}

static inline void zipc_queue_init(zipc_queue_header_t* h, uint32_t elem_size, uint32_t capacity) {
    h->capacity = capacity;
    h->elem_size = elem_size;
    for (uint32_t i = 0; i < capacity; ++i) {
        atomic_store_explicit(zipc_queue_slot(h, i), zipc_queue_slot_word(i, ZIPC_QUEUE_NIL),
                              memory_order_relaxed);
        atomic_store_explicit(zipc_queue_node(h, i), ZIPC_NODE_FREE, memory_order_relaxed);
    }
    atomic_store_explicit(&h->head, 0, memory_order_relaxed);
    atomic_store_explicit(&h->tail, 0, memory_order_release);
}

/* ---- single steps ---- */

static inline uint64_t zipc_queue_load(_Atomic uint64_t* word) {
    ZIPC_STEP();
    return atomic_load_explicit(word, memory_order_acquire);
}
static inline uint32_t zipc_queue_load_turn(_Atomic uint32_t* counter) {
    ZIPC_STEP();
    return atomic_load_explicit(counter, memory_order_acquire);
}
/* Release, so that the copy into or out of a node comes before the word that
 * gives the node away; acquire, so that it comes after the word that got it. */
static inline int zipc_queue_cas(_Atomic uint64_t* word, uint64_t from, uint64_t to) {
    ZIPC_STEP();
    return atomic_compare_exchange_strong_explicit(word, &from, to, memory_order_acq_rel,
                                                   memory_order_acquire);
}
/* Head and tail move by one, whoever gets there first. */
static inline void zipc_queue_advance(_Atomic uint32_t* counter, uint32_t from) {
    ZIPC_STEP();
    atomic_compare_exchange_strong_explicit(counter, &from, from + 1, memory_order_acq_rel,
                                            memory_order_relaxed);
}

/* ---- the two ends ---- */

/* Turn t is over: empty its slot and move head on. */
static inline void zipc_queue_finish(zipc_queue_header_t* h, uint32_t t, uint64_t slot) {
    zipc_queue_cas(zipc_queue_slot(h, t), slot, zipc_queue_slot_word(t + h->capacity, ZIPC_QUEUE_NIL));
    zipc_queue_advance(&h->head, t);
}

/* Find the turn of the next push. 0 if the queue is full. */
static inline int zipc_queue_back(zipc_queue_header_t* h, uint32_t* turn) {
    for (;;) {
        uint32_t t = *turn = zipc_queue_load_turn(&h->tail);
        uint64_t slot = zipc_queue_load(zipc_queue_slot(h, t));
        if (slot == zipc_queue_slot_word(t, ZIPC_QUEUE_NIL)) return 1;
        if ((int32_t)(zipc_queue_turn(slot) - t) > 0) {
            zipc_queue_advance(&h->tail, t);      /* turn t was pushed already */
            continue;
        }
        /* The slot still holds the message of one round ago. */
        uint32_t before = t - h->capacity;
        if (zipc_queue_is_queued(zipc_queue_load(zipc_queue_node(h, zipc_queue_index(slot))), before)) return 0;
        zipc_queue_finish(h, before, slot);
    }
}

typedef struct {
    uint32_t turn;
    uint64_t slot;
    uint64_t node;
} zipc_queue_front_t;

/* Find the next message to pop. 0 if the queue is empty. */
static inline int zipc_queue_front(zipc_queue_header_t* h, zipc_queue_front_t* f) {
    for (;;) {
        f->turn = zipc_queue_load_turn(&h->head);
        f->slot = zipc_queue_load(zipc_queue_slot(h, f->turn));
        int32_t ahead = (int32_t)(zipc_queue_turn(f->slot) - f->turn);
        if (ahead <= 0) return 0;
        if (ahead > 1 || zipc_queue_index(f->slot) == ZIPC_QUEUE_NIL) {
            zipc_queue_advance(&h->head, f->turn);   /* this turn is over */
            continue;
        }
        f->node = zipc_queue_load(zipc_queue_node(h, zipc_queue_index(f->slot)));
        if (zipc_queue_is_queued(f->node, f->turn)) return 1;
        zipc_queue_finish(h, f->turn, f->slot);      /* taken, but the slot not yet emptied */
    }
}

/* ---- nodes ---- */

/* Take a free node and become its owner, in one step. Messages mostly leave in
 * the order they came, so the first node we look at is mostly free. */
static inline uint32_t zipc_queue_claim(zipc_queue_header_t* h, const zipc_peer_t* me, uint32_t t) {
    uint64_t mine = zipc_queue_node_word(0, ZIPC_NODE_FILLING, me->number);
    for (uint32_t i = 0; i < h->capacity; ++i) {
        uint32_t n = (t + i) & (h->capacity - 1);
        if (zipc_queue_load(zipc_queue_node(h, n)) == ZIPC_NODE_FREE &&
            zipc_queue_cas(zipc_queue_node(h, n), ZIPC_NODE_FREE, mine)) return n;
    }
    return ZIPC_QUEUE_NIL;
}

static inline int zipc_queue_is_linked(zipc_queue_header_t* h, uint32_t n, uint64_t node) {
    uint32_t t = zipc_queue_turn(node);
    return zipc_queue_state(node) == ZIPC_NODE_QUEUED &&
           zipc_queue_load(zipc_queue_slot(h, t)) == zipc_queue_slot_word(t + 1, n);
}

/* Is a process that has ended the last to have had this node? */
static inline int zipc_queue_is_abandoned(const zipc_peer_t* me, uint64_t node) {
    if (node == ZIPC_NODE_FREE || zipc_queue_peer(node) == me->number) return 0;
    ZIPC_STEP();
    return zipc_peer_gone(me, zipc_queue_peer(node));
}

/* Free the nodes that dead processes held. */
static inline void zipc_queue_reclaim(zipc_queue_header_t* h, const zipc_peer_t* me) {
    for (uint32_t n = 0; n < h->capacity; ++n) {
        uint64_t node = zipc_queue_load(zipc_queue_node(h, n));
        /* Look at the slot again once the owner is known to be dead: it may
         * have linked its message after we looked, and then the message counts. */
        if (!zipc_queue_is_linked(h, n, node) && zipc_queue_is_abandoned(me, node) &&
            !zipc_queue_is_linked(h, n, node)) {
            zipc_queue_cas(zipc_queue_node(h, n), node, ZIPC_NODE_FREE);
        }
    }
}

/* ---- operations ---- */

/* 1 on success, 0 if full. It is also full while the last free nodes are in
 * the hands of processes in the middle of a push or a pop. */
static inline int zipc_queue_push(zipc_queue_header_t* h, const zipc_peer_t* me, const void* value) {
    uint32_t n = ZIPC_QUEUE_NIL;   /* our node, once it holds the message */
    uint64_t mine = 0;             /* and its word */
    int reclaimed = 0;
    uint32_t t;
    while (zipc_queue_back(h, &t)) {
        if (n == ZIPC_QUEUE_NIL) {
            n = zipc_queue_claim(h, me, t);
            if (n != ZIPC_QUEUE_NIL) {
                mine = zipc_queue_node_word(0, ZIPC_NODE_FILLING, me->number);
                memcpy(zipc_queue_data(h, n), value, h->elem_size);
            } else if (!reclaimed) {
                zipc_queue_reclaim(h, me);
                reclaimed = 1;
            } else {
                return 0;
            }
            continue;              /* that took a while: look at tail again */
        }
        uint64_t queued = zipc_queue_node_word(t, ZIPC_NODE_QUEUED, me->number);
        if (!zipc_queue_cas(zipc_queue_node(h, n), mine, queued)) {
            n = ZIPC_QUEUE_NIL;    /* our lock was lost and the node taken from us */
            continue;
        }
        mine = queued;
        if (zipc_queue_cas(zipc_queue_slot(h, t), zipc_queue_slot_word(t, ZIPC_QUEUE_NIL),
                           zipc_queue_slot_word(t + 1, n))) {
            zipc_queue_advance(&h->tail, t);
            return 1;
        }
    }
    if (n != ZIPC_QUEUE_NIL) zipc_queue_cas(zipc_queue_node(h, n), mine, ZIPC_NODE_FREE);
    return 0;
}

/* 1 on success, 0 if empty. */
static inline int zipc_queue_pop(zipc_queue_header_t* h, const zipc_peer_t* me, void* out) {
    zipc_queue_front_t f;
    while (zipc_queue_front(h, &f)) {
        uint32_t n = zipc_queue_index(f.slot);
        uint64_t mine = zipc_queue_node_word(f.turn, ZIPC_NODE_TAKEN, me->number);
        if (!zipc_queue_cas(zipc_queue_node(h, n), f.node, mine)) continue;  /* someone was faster */
        zipc_queue_finish(h, f.turn, f.slot);
        memcpy(out, zipc_queue_data(h, n), h->elem_size);
        if (zipc_queue_cas(zipc_queue_node(h, n), mine, ZIPC_NODE_FREE)) return 1;
        /* Our lock was lost and the node reused, so the copy is worthless. */
    }
    return 0;
}

static inline int zipc_queue_empty(zipc_queue_header_t* h) {
    zipc_queue_front_t f;
    return !zipc_queue_front(h, &f);
}

static inline int zipc_queue_full(zipc_queue_header_t* h) {
    uint32_t t;
    return !zipc_queue_back(h, &t);
}

/* Messages waiting. Exact when nobody else is active. */
static inline uint32_t zipc_queue_size(zipc_queue_header_t* h) {
    uint32_t back;
    zipc_queue_front_t f;
    zipc_queue_back(h, &back);
    zipc_queue_front(h, &f);
    return (int32_t)(back - f.turn) < 0 ? 0 : back - f.turn;
}

#endif /* ZEROIPC_QUEUE_ALGO_H */
