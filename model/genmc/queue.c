/*
 * The queue as it is compiled (c/src/queue_algo.h), for GenMC, which tries
 * every execution the C11 memory model allows. See run.sh.
 *
 * SCENARIO picks the threads. Thread 1 is stopped for good before its STOP-th
 * shared step (never, if STOP is 0), and only then do the others learn that it
 * is gone. GenMC itself reports data races on the messages.
 */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

/* One word per message, so a copy is one plain access and races show. */
#define memcpy(to, from, size) (*(uint64_t*)(to) = *(const uint64_t*)(from))

static __thread int self;
static __thread int steps;
static atomic_int ended;
static void step(void) {
    if (STOP != 0 && self == 1 && ++steps == STOP) {
        atomic_store_explicit(&ended, 1, memory_order_release);
        pthread_exit(NULL);
    }
}
#define ZIPC_STEP() step()

/* Faults, to see that they are found. */
#ifdef WEAK_CAS
#define memory_order_acq_rel memory_order_relaxed
#endif
#ifdef WEAK_LOAD
#define memory_order_acquire memory_order_relaxed
#endif
#ifdef EARLY_NEWS
#define NEWS memory_order_relaxed
#else
#define NEWS memory_order_acquire
#endif
#include "../../c/src/queue_algo.h"

/* The kernel's answer. Its lock on the list of locks orders a process's last
 * writes before the news of its end. */
int zipc_peer_gone(const zipc_peer_t* me, uint32_t number) {
    (void)me;
    return number == 1 && atomic_load_explicit(&ended, NEWS);
}

static union {
    zipc_queue_header_t header;
    uint64_t words[2 + 3 * CAPACITY];
} memory;
static zipc_queue_header_t* const q = &memory.header;

/* Message m is the number m. got[m] is written by whoever pops it: popping
 * it twice would be a race, and an assertion. */
enum { MESSAGES = 6 };
static atomic_int sent[MESSAGES], got[MESSAGES];

static void push(uint64_t m) {
    zipc_peer_t me = {.number = self};
    if (zipc_queue_push(q, &me, &m)) atomic_store_explicit(&sent[m], 1, memory_order_relaxed);
}
static int pop(void) {
    zipc_peer_t me = {.number = self};
    uint64_t m = 0;
    if (!zipc_queue_pop(q, &me, &m)) return 0;
    assert(m > 0 && m < MESSAGES);
    assert(atomic_fetch_add_explicit(&got[m], 1, memory_order_relaxed) == 0);
    return (int)m;
}

#if SCENARIO == 1      /* two senders, one receiver */
static void thread1(void) { push(1); }
static void thread2(void) { push(2); }
static void thread3(void) { pop(); }
#elif SCENARIO == 2    /* two receivers, one sender, a message already there */
#define FIRST 3
static void thread1(void) { pop(); }
static void thread2(void) { pop(); }
static void thread3(void) { push(1); }
#elif SCENARIO == 3    /* a sender and a receiver alone, twice each, in order */
static void thread1(void) { push(1); push(2); }
static void thread2(void) { int a = pop(), b = pop(); assert(!a || !b || a < b); }
static void thread3(void) {}
#elif SCENARIO == 4    /* the same, and the receiver is the one that stops */
static void thread1(void) { pop(); pop(); }
static void thread2(void) { push(1); push(2); }
static void thread3(void) {}
#elif SCENARIO == 5    /* a receiver, and two senders who may both reclaim its node */
#define FIRST 3
static void thread1(void) { pop(); }
static void thread2(void) { push(1); }
static void thread3(void) { push(2); }
#elif SCENARIO == 6    /* a sender, and two others who may both reclaim its node */
static void thread1(void) { push(1); }
static void thread2(void) { push(2); }
static void thread3(void) { push(3); }
#elif SCENARIO == 7    /* a sender that stops after delivering, and another reclaiming */
static void thread1(void) { push(1); push(2); }
static void thread2(void) { push(3); }
static void thread3(void) {}
#endif
/* Only a receiver that is stopped can take a message with it. */
#define MAY_LOSE (STOP != 0 && (SCENARIO == 2 || SCENARIO == 4 || SCENARIO == 5))

static void* run(void* arg) {
    self = (int)(intptr_t)arg;
    if (self == 1) thread1();
    if (self == 2) thread2();
    if (self == 3) thread3();
    return NULL;
}

int main(void) {
    self = 4;
    zipc_queue_init(q, sizeof(uint64_t), CAPACITY);
#ifdef FIRST
    push(FIRST);
#endif
    pthread_t threads[3];
    for (intptr_t i = 0; i < 3; ++i) pthread_create(&threads[i], NULL, run, (void*)(i + 1));
    for (int i = 0; i < 3; ++i) pthread_join(threads[i], NULL);
#ifdef REACH
    assert(!atomic_load(&ended));   /* run.sh asks: is there a STOP-th step at all? */
#endif

    /* Whatever happened, all of the queue can be used again: fill it, then
     * empty it. Nothing that was sent is missing, except that a receiver that
     * was stopped may have taken one message with it. */
    uint32_t left = zipc_queue_size(q);
    for (uint32_t i = left; i < CAPACITY; ++i) {
        uint64_t extra = MESSAGES;
        zipc_peer_t me = {.number = self};
        int ok = zipc_queue_push(q, &me, &extra);
        assert(ok);
    }
    assert(zipc_queue_full(q));
    for (uint32_t i = 0; i < left; ++i) {
        int m = pop();
        assert(m);
    }
    int missing = 0;
    for (int m = 1; m < MESSAGES; ++m) missing += atomic_load(&sent[m]) && !atomic_load(&got[m]);
    assert(missing <= MAY_LOSE);
    return 0;
}
