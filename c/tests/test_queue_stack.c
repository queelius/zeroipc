#define _XOPEN_SOURCE 700
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <unistd.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include "zeroipc.h"

void test_queue_basic() {
    printf("Testing queue basic operations...\n");
    
    /* Create memory */
    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs", 1024*1024, 64);
    assert(mem != NULL);
    
    /* Create queue */
    zeroipc_queue_t* queue = zeroipc_queue_create(mem, "int_queue", sizeof(int), 100);
    assert(queue != NULL);
    assert(zeroipc_queue_empty(queue));
    assert(!zeroipc_queue_full(queue));
    assert(zeroipc_queue_capacity(queue) == 128);  /* 100 rounded up to power of two */
    
    /* Push values */
    int values[] = {10, 20, 30, 40, 50};
    for (int i = 0; i < 5; i++) {
        assert(zeroipc_queue_push(queue, &values[i]) == ZEROIPC_OK);
    }
    
    assert(!zeroipc_queue_empty(queue));
    assert(zeroipc_queue_size(queue) == 5);
    
    /* Pop values (FIFO) */
    int val;
    for (int i = 0; i < 5; i++) {
        assert(zeroipc_queue_pop(queue, &val) == ZEROIPC_OK);
        assert(val == values[i]);
    }
    
    assert(zeroipc_queue_empty(queue));
    
    /* Clean up */
    zeroipc_queue_close(queue);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs");
    
    printf("  ✓ Queue basic operations passed\n");
}

void test_stack_basic() {
    printf("Testing stack basic operations...\n");
    
    /* Create memory */
    zeroipc_memory_t* mem = zeroipc_memory_create("/test_stack", 1024*1024, 64);
    assert(mem != NULL);
    
    /* Create stack */
    zeroipc_stack_t* stack = zeroipc_stack_create(mem, "int_stack", sizeof(int), 100);
    assert(stack != NULL);
    assert(zeroipc_stack_empty(stack));
    assert(!zeroipc_stack_full(stack));
    assert(zeroipc_stack_capacity(stack) == 100);
    
    /* Push values */
    int values[] = {10, 20, 30, 40, 50};
    for (int i = 0; i < 5; i++) {
        assert(zeroipc_stack_push(stack, &values[i]) == ZEROIPC_OK);
    }
    
    assert(!zeroipc_stack_empty(stack));
    assert(zeroipc_stack_size(stack) == 5);
    
    /* Check top */
    int top;
    assert(zeroipc_stack_top(stack, &top) == ZEROIPC_OK);
    assert(top == 50);
    
    /* Pop values (LIFO) */
    int val;
    for (int i = 4; i >= 0; i--) {
        assert(zeroipc_stack_pop(stack, &val) == ZEROIPC_OK);
        assert(val == values[i]);
    }
    
    assert(zeroipc_stack_empty(stack));
    
    /* Clean up */
    zeroipc_stack_close(stack);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_stack");
    
    printf("  ✓ Stack basic operations passed\n");
}

/* Thread data for concurrent test */
typedef struct {
    zeroipc_queue_t* queue;
    int start;
    int count;
} thread_data_t;

void* producer_thread(void* arg) {
    thread_data_t* data = (thread_data_t*)arg;
    
    for (int i = data->start; i < data->start + data->count; i++) {
        while (zeroipc_queue_push(data->queue, &i) != ZEROIPC_OK) {
            sched_yield();
        }
    }
    
    return NULL;
}

void* consumer_thread(void* arg) {
    thread_data_t* data = (thread_data_t*)arg;
    int sum = 0;
    int val;
    
    for (int i = 0; i < data->count; i++) {
        while (zeroipc_queue_pop(data->queue, &val) != ZEROIPC_OK) {
            sched_yield();
        }
        sum += val;
    }
    
    return (void*)(intptr_t)sum;
}

void test_queue_concurrent() {
    printf("Testing queue concurrent operations...\n");
    
    /* Create memory */
    zeroipc_memory_t* mem = zeroipc_memory_create("/test_concurrent", 10*1024*1024, 64);
    assert(mem != NULL);
    
    /* Create queue */
    zeroipc_queue_t* queue = zeroipc_queue_create(mem, "concurrent_queue", sizeof(int), 1000);
    assert(queue != NULL);
    
    /* Create threads */
    pthread_t producer, consumer;
    thread_data_t prod_data = {queue, 0, 10000};
    thread_data_t cons_data = {queue, 0, 10000};
    
    pthread_create(&producer, NULL, producer_thread, &prod_data);
    pthread_create(&consumer, NULL, consumer_thread, &cons_data);
    
    /* Wait for threads */
    pthread_join(producer, NULL);
    void* result;
    pthread_join(consumer, &result);
    
    /* Verify sum */
    int expected_sum = 0;
    for (int i = 0; i < 10000; i++) {
        expected_sum += i;
    }
    assert((intptr_t)result == expected_sum);
    
    assert(zeroipc_queue_empty(queue));
    
    /* Clean up */
    zeroipc_queue_close(queue);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_concurrent");
    
    printf("  ✓ Queue concurrent operations passed\n");
}

typedef struct {
    zeroipc_queue_t* queue;
    int id;
    int count;
} producer_data_t;

typedef struct {
    zeroipc_queue_t* queue;
    int expected_total;
    _Atomic int* consumed;
    _Atomic uint64_t* checksum;
} consumer_data_t;

void* mpmc_producer(void* arg) {
    producer_data_t* data = (producer_data_t*)arg;
    for (int i = 0; i < data->count; ++i) {
        uint32_t value = ((uint32_t)data->id << 24) | (uint32_t)i;
        while (zeroipc_queue_push(data->queue, &value) != ZEROIPC_OK) {
            sched_yield();
        }
    }
    return NULL;
}

void* mpmc_consumer(void* arg) {
    consumer_data_t* data = (consumer_data_t*)arg;
    uint32_t value;
    while (atomic_load_explicit(data->consumed, memory_order_acquire) < data->expected_total) {
        if (zeroipc_queue_pop(data->queue, &value) == ZEROIPC_OK) {
            atomic_fetch_add_explicit(data->consumed, 1, memory_order_acq_rel);
            atomic_fetch_add_explicit(data->checksum, (uint64_t)value, memory_order_acq_rel);
        } else {
            sched_yield();
        }
    }
    return NULL;
}

void test_queue_mpmc() {
    printf("Testing queue multi-producer/multi-consumer operations...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_mpmc", 10*1024*1024, 64);
    assert(mem != NULL);

    zeroipc_queue_t* queue = zeroipc_queue_create(mem, "mpmc_queue", sizeof(uint32_t), 4096);
    assert(queue != NULL);

    const int producers = 4;
    const int consumers = 4;
    const int per_producer = 2000;
    const int expected_total = producers * per_producer;

    _Atomic int consumed = 0;
    _Atomic uint64_t checksum = 0;

    pthread_t prod_threads[producers];
    pthread_t cons_threads[consumers];
    producer_data_t prod_data[producers];
    consumer_data_t cons_data[consumers];

    for (int i = 0; i < producers; ++i) {
        prod_data[i].queue = queue;
        prod_data[i].id = i;
        prod_data[i].count = per_producer;
        pthread_create(&prod_threads[i], NULL, mpmc_producer, &prod_data[i]);
    }

    for (int i = 0; i < consumers; ++i) {
        cons_data[i].queue = queue;
        cons_data[i].expected_total = expected_total;
        cons_data[i].consumed = &consumed;
        cons_data[i].checksum = &checksum;
        pthread_create(&cons_threads[i], NULL, mpmc_consumer, &cons_data[i]);
    }

    for (int i = 0; i < producers; ++i) {
        pthread_join(prod_threads[i], NULL);
    }

    /* Wait for consumers with timeout to avoid hanging on regressions */
    int wait_ms = 0;
    while (atomic_load_explicit(&consumed, memory_order_acquire) < expected_total && wait_ms < 5000) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000L * 50}; /* 50ms */
        nanosleep(&ts, NULL);
        wait_ms += 50;
    }
    assert(atomic_load_explicit(&consumed, memory_order_acquire) == expected_total);

    for (int i = 0; i < consumers; ++i) {
        pthread_join(cons_threads[i], NULL);
    }

    assert(atomic_load_explicit(&consumed, memory_order_acquire) == expected_total);

    /* Compute expected checksum */
    uint64_t expected_checksum = 0;
    for (int id = 0; id < producers; ++id) {
        uint64_t base = (uint64_t)id << 24;
        for (int i = 0; i < per_producer; ++i) {
            expected_checksum += base + (uint64_t)i;
        }
    }
    assert(atomic_load_explicit(&checksum, memory_order_acquire) == expected_checksum);

    zeroipc_queue_close(queue);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_mpmc");

    printf("  ✓ Queue MPMC operations passed\n");
}

typedef struct {
    zeroipc_stack_t* stack;
    int id;
    int count;
    _Atomic int* produced;
} stack_producer_data_t;

typedef struct {
    zeroipc_stack_t* stack;
    int expected_total;
    _Atomic int* consumed;
    _Atomic uint64_t* checksum;
} stack_consumer_data_t;

void* stack_producer(void* arg) {
    stack_producer_data_t* data = (stack_producer_data_t*)arg;
    for (int i = 0; i < data->count; ++i) {
        uint32_t value = ((uint32_t)data->id << 24) | (uint32_t)i;
        while (zeroipc_stack_push(data->stack, &value) != ZEROIPC_OK) {
            sched_yield();
        }
        atomic_fetch_add_explicit(data->produced, 1, memory_order_acq_rel);
    }
    return NULL;
}

void* stack_consumer(void* arg) {
    stack_consumer_data_t* data = (stack_consumer_data_t*)arg;
    uint32_t value;
    while (atomic_load_explicit(data->consumed, memory_order_acquire) < data->expected_total) {
        if (zeroipc_stack_pop(data->stack, &value) == ZEROIPC_OK) {
            atomic_fetch_add_explicit(data->consumed, 1, memory_order_acq_rel);
            atomic_fetch_add_explicit(data->checksum, (uint64_t)value, memory_order_acq_rel);
        } else {
            sched_yield();
        }
    }
    return NULL;
}

void test_stack_mpmc() {
    printf("Testing stack multi-producer/multi-consumer operations...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_stack_mpmc", 10*1024*1024, 64);
    assert(mem != NULL);

    zeroipc_stack_t* stack = zeroipc_stack_create(mem, "mpmc_stack", sizeof(uint32_t), 4096);
    assert(stack != NULL);

    const int producers = 4;
    const int consumers = 4;
    const int per_producer = 2000;
    const int expected_total = producers * per_producer;

    _Atomic int consumed = 0;
    _Atomic int produced = 0;
    _Atomic uint64_t checksum = 0;

    pthread_t prod_threads[producers];
    pthread_t cons_threads[consumers];
    stack_producer_data_t prod_data[producers];
    stack_consumer_data_t cons_data[consumers];

    for (int i = 0; i < producers; ++i) {
        prod_data[i].stack = stack;
        prod_data[i].id = i;
        prod_data[i].count = per_producer;
        prod_data[i].produced = &produced;
        pthread_create(&prod_threads[i], NULL, stack_producer, &prod_data[i]);
    }

    for (int i = 0; i < consumers; ++i) {
        cons_data[i].stack = stack;
        cons_data[i].expected_total = expected_total;
        cons_data[i].consumed = &consumed;
        cons_data[i].checksum = &checksum;
        pthread_create(&cons_threads[i], NULL, stack_consumer, &cons_data[i]);
    }

    /* Wait with timeout to avoid hangs on regressions */
    int wait_ms = 0;
    while (wait_ms < 5000 &&
           (atomic_load_explicit(&produced, memory_order_acquire) < expected_total ||
            atomic_load_explicit(&consumed, memory_order_acquire) < expected_total)) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000L * 50}; /* 50ms */
        nanosleep(&ts, NULL);
        wait_ms += 50;
    }

    int produced_count = atomic_load_explicit(&produced, memory_order_acquire);
    int consumed_count = atomic_load_explicit(&consumed, memory_order_acquire);
    if (produced_count != expected_total || consumed_count != expected_total) {
        size_t top = zeroipc_stack_size(stack);
        fprintf(stderr, "  ✗ Stack MPMC stalled (produced=%d consumed=%d top=%llu)\n",
                produced_count, consumed_count, (unsigned long long)top);
        fflush(stderr);
        assert(0 && "Stack MPMC stalled");
    }

    for (int i = 0; i < producers; ++i) {
        pthread_join(prod_threads[i], NULL);
    }
    for (int i = 0; i < consumers; ++i) {
        pthread_join(cons_threads[i], NULL);
    }

    uint64_t expected_checksum = 0;
    for (int id = 0; id < producers; ++id) {
        uint64_t base = (uint64_t)id << 24;
        for (int i = 0; i < per_producer; ++i) {
            expected_checksum += base + (uint64_t)i;
        }
    }
    assert(atomic_load_explicit(&checksum, memory_order_acquire) == expected_checksum);

    zeroipc_stack_close(stack);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_stack_mpmc");

    printf("  ✓ Stack MPMC operations passed\n");
}

/* Section layout regression: the queue's slots must start at
 * header(16) + align8(elem_size * capacity), the stack's link array at
 * header(32) + align8(elem_size * capacity).
 * Recompute that offset from the spec formula and verify, via raw memory
 * reads at the computed address, that the implementation placed the side
 * arrays there. */
#define TEST_ALIGN8(n) (((n) + 7u) & ~(size_t)7u)

static void check_queue_layout(zeroipc_memory_t* mem, const char* name,
                               size_t elem_size, size_t cap) {
    zeroipc_queue_t* q = zeroipc_queue_create(mem, name, elem_size, cap);
    assert(q != NULL);

    /* The queue rounds the requested capacity up to a power of two
     * (wrap-safety); the layout is computed from the actual capacity. */
    size_t actual_cap = zeroipc_queue_capacity(q);
    assert(actual_cap >= cap);
    assert((actual_cap & (actual_cap - 1)) == 0);

    size_t offset = 0, size = 0;
    assert(zeroipc_table_find(mem, name, &offset, &size) == ZEROIPC_OK);

    size_t slots_off = 16 + TEST_ALIGN8(elem_size * actual_cap);
    size_t nodes_off = slots_off + actual_cap * 8;
    assert(size == nodes_off + actual_cap * 8);

    /* Fresh: slot i waits for turn i and holds no node; every node is free. */
    char* base = (char*)zeroipc_memory_base(mem) + offset;
    uint64_t word;
    for (size_t i = 0; i < actual_cap; ++i) {
        memcpy(&word, base + slots_off + i * 8, 8);
        assert(word == ((uint64_t)i << 32 | 0xFFFFFFFFu));
        memcpy(&word, base + nodes_off + i * 8, 8);
        assert(word == 0);
    }

    /* Push two: nodes 0 and 1, queued at turns 0 and 1 by the same peer. */
    char buf[8] = {1};
    assert(zeroipc_queue_push(q, buf) == ZEROIPC_OK);
    buf[0] = 2;
    assert(zeroipc_queue_push(q, buf) == ZEROIPC_OK);
    uint32_t peer = 0;
    for (size_t i = 0; i < 2; ++i) {
        memcpy(&word, base + slots_off + i * 8, 8);
        assert(word == ((uint64_t)(i + 1) << 32 | i));
        memcpy(&word, base + nodes_off + i * 8, 8);
        assert(word >> 32 == i && (uint32_t)word >> 30 == 2);
        if (i == 0) peer = (uint32_t)word & 0x3FFFFFFFu;
        assert(peer != 0 && ((uint32_t)word & 0x3FFFFFFFu) == peer);
        assert(base[16 + i * elem_size] == (char)(i + 1));
    }

    /* Pop: the slot waits for its next turn, and the node is free again. */
    assert(zeroipc_queue_pop(q, buf) == ZEROIPC_OK && buf[0] == 1);
    memcpy(&word, base + slots_off, 8);
    assert(word == ((uint64_t)actual_cap << 32 | 0xFFFFFFFFu));
    memcpy(&word, base + nodes_off, 8);
    assert(word == 0);

    zeroipc_queue_close(q);
}

static void check_stack_layout(zeroipc_memory_t* mem, const char* name,
                               size_t elem_size, size_t cap) {
    zeroipc_stack_t* s = zeroipc_stack_create(mem, name, elem_size, cap);
    assert(s != NULL);

    size_t offset = 0, size = 0;
    assert(zeroipc_table_find(mem, name, &offset, &size) == ZEROIPC_OK);

    /* v3: 32-byte header, data, then the u32 next links on an 8 boundary. */
    size_t side_off = 32 + TEST_ALIGN8(elem_size * cap);
    assert(size == side_off + cap * 4);

    char* base = (char*)zeroipc_memory_base(mem) + offset;
    uint32_t link;
    uint64_t word;

    /* Fresh: every node on the free list in index order, head empty. */
    for (size_t i = 0; i < cap; ++i) {
        memcpy(&link, base + side_off + i * 4, 4);
        assert(link == (i + 1 < cap ? (uint32_t)(i + 1) : 0xFFFFFFFFu));
    }

    /* Push two: nodes 0 then 1 come off the free list; head is 1 -> 0. */
    char buf[8] = {1};
    assert(zeroipc_stack_push(s, buf) == ZEROIPC_OK);
    buf[0] = 2;
    assert(zeroipc_stack_push(s, buf) == ZEROIPC_OK);
    memcpy(&word, base + 0, 8);
    assert((uint32_t)word == 1);                  /* head index */
    memcpy(&word, base + 8, 8);
    assert((uint32_t)word == 2);                  /* free index */
    memcpy(&link, base + side_off + 1 * 4, 4);
    assert(link == 0);
    memcpy(&link, base + side_off + 0 * 4, 4);
    assert(link == 0xFFFFFFFFu);
    assert(base[32 + 0 * elem_size] == 1);        /* node payloads */
    assert(base[32 + 1 * elem_size] == 2);

    /* Pop returns node 1 to the front of the free list: free is 1 -> 2. */
    assert(zeroipc_stack_pop(s, buf) == ZEROIPC_OK && buf[0] == 2);
    memcpy(&word, base + 8, 8);
    assert((uint32_t)word == 1);
    memcpy(&link, base + side_off + 1 * 4, 4);
    assert(link == 2);

    zeroipc_stack_close(s);
}

void test_section_alignment() {
    printf("Testing section alignment layout...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs_layout", 1024*1024, 64);
    assert(mem != NULL);

    check_queue_layout(mem, "q_c1", 1, 5);  /* 5 -> pad to 8 */
    check_queue_layout(mem, "q_c4", 4, 5);  /* 20 -> pad to 24 */
    check_queue_layout(mem, "q_c8", 8, 5);  /* 40, no pad */
    check_stack_layout(mem, "s_c1", 1, 5);
    check_stack_layout(mem, "s_c4", 4, 5);
    check_stack_layout(mem, "s_c8", 8, 5);

    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs_layout");

    printf("  ✓ Section alignment layout passed\n");
}

/* Regression for turn wraparound. head/tail increase monotonically and wrap
 * at 2^32; with a power-of-two capacity the slot mapping turn % capacity is
 * continuous across the wrap. At 2^31 the turns change sign as int32, so their
 * difference must be computed in unsigned arithmetic and then reinterpreted
 * (an int32 subtraction there is signed overflow). Seed the counters at T0
 * (with matching slots) and step them across the boundary, probing empty and
 * full at every position, then stream whole generations. */
static void queue_stream_across(const char* shm, uint32_t T0) {
    zeroipc_memory_t* mem = zeroipc_memory_create(shm, 1024*1024, 64);
    assert(mem != NULL);

    enum { CAP = 8 };
    zeroipc_queue_t* q = zeroipc_queue_create(mem, "wq", sizeof(uint32_t), CAP);
    assert(q != NULL);
    assert(zeroipc_queue_capacity(q) == CAP);

    size_t offset = 0, size = 0;
    assert(zeroipc_table_find(mem, "wq", &offset, &size) == ZEROIPC_OK);
    char* base = (char*)zeroipc_memory_base(mem) + offset;
    _Atomic uint32_t* head = (_Atomic uint32_t*)base;
    _Atomic uint32_t* tail = (_Atomic uint32_t*)(base + 4);
    _Atomic uint64_t* slot =
        (_Atomic uint64_t*)(base + 16 + TEST_ALIGN8(sizeof(uint32_t) * CAP));

    atomic_store(head, T0);
    atomic_store(tail, T0);
    for (uint32_t k = 0; k < CAP; ++k) {
        uint32_t turn = T0 + k;
        atomic_store(&slot[turn % CAP], (uint64_t)turn << 32 | 0xFFFFFFFFu);
    }

    uint32_t next_in = 0, next_out = 0, v = 0, junk = 0xDEADu;

    /* Step head one position at a time, probing "empty" at each step. */
    for (uint32_t i = 0; i < CAP; ++i) {
        assert(zeroipc_queue_pop(q, &v) != ZEROIPC_OK);
        assert(zeroipc_queue_push(q, &next_in) == ZEROIPC_OK);
        ++next_in;
        assert(zeroipc_queue_pop(q, &v) == ZEROIPC_OK && v == next_out++);
    }

    /* Keep the queue full while stepping tail, probing "full" each step. */
    for (uint32_t i = 0; i < CAP; ++i) {
        assert(zeroipc_queue_push(q, &next_in) == ZEROIPC_OK);
        ++next_in;
    }
    for (uint32_t i = 0; i < CAP; ++i) {
        assert(zeroipc_queue_push(q, &junk) != ZEROIPC_OK);
        assert(zeroipc_queue_pop(q, &v) == ZEROIPC_OK && v == next_out++);
        assert(zeroipc_queue_push(q, &next_in) == ZEROIPC_OK);
        ++next_in;
    }
    while (zeroipc_queue_pop(q, &v) == ZEROIPC_OK) {
        assert(v == next_out++);
    }

    /* Stream 3 full generations through the queue. */
    for (int round = 0; round < 3; ++round) {
        for (uint32_t i = 0; i < CAP; ++i) {
            assert(zeroipc_queue_push(q, &next_in) == ZEROIPC_OK);
            ++next_in;
        }
        assert(zeroipc_queue_full(q));
        for (uint32_t i = 0; i < CAP; ++i) {
            assert(zeroipc_queue_pop(q, &v) == ZEROIPC_OK);
            assert(v == next_out);  /* FIFO order across the boundary */
            ++next_out;
        }
        assert(zeroipc_queue_empty(q));
    }
    assert(next_out == next_in);
    assert(atomic_load(tail) == T0 + next_in);

    zeroipc_queue_close(q);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink(shm);
}

void test_queue_wraparound() {
    printf("Testing queue counter wraparound (2^32 and 2^31)...\n");
    queue_stream_across("/test_qs_wrap32", 0xFFFFFFFCu);
    queue_stream_across("/test_qs_wrap31", 0x7FFFFFFCu);
    printf("  ✓ Queue wraparound passed\n");
}

/* Crash-safety: push and pop each move one node between the two lists with
 * one CAS to take it and one to give it back. A peer that dies in between
 * holds a node that is on neither list. Simulate that ghost by unlinking a
 * node directly in shared memory, exactly as take() does, then check that
 * every other operation completes and the only loss is the ghost's node
 * (and, mid-pop, its item). */
static uint32_t ghost_take(char* stack_base, size_t list_off, size_t links_off) {
    _Atomic uint64_t* list = (_Atomic uint64_t*)(stack_base + list_off);
    _Atomic uint32_t* next = (_Atomic uint32_t*)(stack_base + links_off);
    uint64_t old = atomic_load(list);
    uint32_t node = (uint32_t)old;
    if (node == 0xFFFFFFFFu) return node;
    uint64_t tag = (old >> 32) + 1;
    atomic_store(list, (tag << 32) | atomic_load(&next[node]));
    return node;
}

void test_crashed_peer() {
    printf("Testing crash-safety (ghost nodes)...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs_crash", 1024*1024, 64);
    assert(mem != NULL);

    zeroipc_stack_t* s = zeroipc_stack_create(mem, "s", sizeof(int), 4);
    assert(s != NULL);
    size_t offset = 0, size = 0;
    assert(zeroipc_table_find(mem, "s", &offset, &size) == ZEROIPC_OK);
    char* sb = (char*)zeroipc_memory_base(mem) + offset;
    size_t links = 32 + TEST_ALIGN8(sizeof(int) * 4);
    const size_t HEAD = 0, FREE = 8;

    int v;
    for (v = 1; v <= 3; ++v) assert(zeroipc_stack_push(s, &v) == ZEROIPC_OK);

    /* Ghost popper: unlinked the top item (3), died before returning it. */
    assert(ghost_take(sb, HEAD, links) != 0xFFFFFFFFu);
    assert(zeroipc_stack_top(s, &v) == ZEROIPC_OK && v == 2);
    assert(zeroipc_stack_pop(s, &v) == ZEROIPC_OK && v == 2);

    /* Ghost pusher: took a free node, died before linking it. */
    assert(ghost_take(sb, FREE, links) != 0xFFFFFFFFu);

    /* Two of four nodes are stranded; the other two still cycle freely. */
    v = 5;
    assert(zeroipc_stack_push(s, &v) == ZEROIPC_OK);
    assert(zeroipc_stack_full(s));
    assert(zeroipc_stack_push(s, &v) == ZEROIPC_ERROR_SIZE);
    for (int round = 0; round < 1000; ++round) {
        assert(zeroipc_stack_pop(s, &v) == ZEROIPC_OK && v == 5);
        assert(zeroipc_stack_pop(s, &v) == ZEROIPC_OK && v == 1);
        assert(zeroipc_stack_pop(s, &v) == ZEROIPC_ERROR_NOT_FOUND);
        v = 1;
        assert(zeroipc_stack_push(s, &v) == ZEROIPC_OK);
        v = 5;
        assert(zeroipc_stack_push(s, &v) == ZEROIPC_OK);
    }

    zeroipc_stack_close(s);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs_crash");

    printf("  ✓ Crash-safety passed\n");
}

/* A queue of one. Its slot is empty and full at numbers that differ by one,
 * which the old layout could not tell apart: it took a second message and then
 * hung in pop. */
void test_queue_capacity_one() {
    printf("Testing a queue of capacity one...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs_one", 64*1024, 64);
    assert(mem != NULL);
    zeroipc_queue_t* q = zeroipc_queue_create(mem, "q", sizeof(int), 1);
    assert(q != NULL);
    for (int i = 0; i < 5; ++i) {
        int extra = -1, out = -1;
        assert(zeroipc_queue_empty(q));
        assert(zeroipc_queue_push(q, &i) == ZEROIPC_OK);
        assert(zeroipc_queue_full(q) && zeroipc_queue_size(q) == 1);
        assert(zeroipc_queue_push(q, &extra) == ZEROIPC_ERROR_SIZE);
        assert(zeroipc_queue_pop(q, &out) == ZEROIPC_OK && out == i);
        assert(zeroipc_queue_pop(q, &out) == ZEROIPC_ERROR_NOT_FOUND);
    }
    zeroipc_queue_close(q);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs_one");

    printf("  ✓ Capacity one passed\n");
}

/* A program built for another format must be kept out, and must not have its
 * segment taken over by a create in this one. */
void test_other_formats() {
    printf("Testing segments of other formats...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs_format", 64*1024, 64);
    assert(mem != NULL);
    uint32_t* version = (uint32_t*)zeroipc_memory_base(mem) + 1;
    const uint32_t current = *version;
    const uint32_t others[] = {1, 2, current + 1};
    for (size_t i = 0; i < 3; ++i) {
        *version = others[i];
        assert(zeroipc_memory_open("/test_qs_format") == NULL);
        errno = 0;
        assert(zeroipc_memory_create("/test_qs_format", 64*1024, 64) == NULL);
        assert(errno == EEXIST);
        assert(*version == others[i]);
    }
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs_format");

    printf("  ✓ Other formats refused\n");
}

/* Open paths must reject shared-memory metadata that cannot describe a
 * valid layout (uninitialised or corrupt headers): every later access trusts
 * it, so accepting it means reads and writes outside the mapping. */
void test_open_validation() {
    printf("Testing open-path validation...\n");

    zeroipc_memory_t* mem = zeroipc_memory_create("/test_qs_openval", 64*1024, 64);
    assert(mem != NULL);
    char* base = (char*)zeroipc_memory_base(mem);

    /* A 64-byte entry whose 16-byte header claims capacity 1024. */
    size_t off = 0;
    assert(zeroipc_table_add(mem, "rawq", 64, &off) == ZEROIPC_OK);
    uint32_t* qh = (uint32_t*)(base + off);
    qh[2] = 1024;  /* capacity */
    qh[3] = 4;     /* elem_size */
    assert(zeroipc_queue_open(mem, "rawq") == NULL);

    assert(zeroipc_table_add(mem, "raws", 64, &off) == ZEROIPC_OK);
    uint32_t* sh = (uint32_t*)(base + off);  /* 32-byte v3 header */
    sh[4] = 1024;  /* capacity */
    sh[5] = 4;     /* elem_size */
    assert(zeroipc_stack_open(mem, "raws") == NULL);
    sh[4] = 0x80000000u;  /* beyond INT32_MAX: count could not hold it */
    assert(zeroipc_stack_open(mem, "raws") == NULL);
    sh[4] = 0;
    assert(zeroipc_stack_open(mem, "raws") == NULL);
    sh[4] = 4;     /* 32 + 16 + 16 = 64 bytes: fits exactly */
    zeroipc_stack_t* fits = zeroipc_stack_open(mem, "raws");
    assert(fits != NULL);
    zeroipc_stack_close(fits);

    /* Table header claiming more memory than is mapped. */
    *(uint64_t*)(base + 16) = (uint64_t)1 << 40;  /* memory_size */
    assert(zeroipc_memory_open("/test_qs_openval") == NULL);

    zeroipc_memory_close(mem);
    zeroipc_memory_unlink("/test_qs_openval");

    printf("  ✓ Open-path validation passed\n");
}

int main() {
    printf("=== ZeroIPC C Queue/Stack Tests ===\n\n");

    test_queue_basic();
    test_stack_basic();
    test_section_alignment();
    test_queue_wraparound();
    test_queue_capacity_one();
    test_other_formats();
    test_open_validation();
    test_crashed_peer();
    test_queue_concurrent();
    test_queue_mpmc();
    test_stack_mpmc();

    printf("\n✓ All Queue/Stack tests passed!\n");
    return 0;
}
