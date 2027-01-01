#include "zeroipc.h"
#include "zeroipc_queue.h"
#include "peer.h"
#include "queue_algo.h"
#include <stdint.h>
#include <stdlib.h>

/* Process-local handle. Layout and algorithm: queue_algo.h. */
struct zeroipc_queue {
    zipc_queue_header_t* header;
    const zipc_peer_t* me;
};

static zeroipc_queue_t* bind_queue(zeroipc_memory_t* mem, size_t offset) {
    zeroipc_queue_t* queue = calloc(1, sizeof(zeroipc_queue_t));
    if (!queue) return NULL;
    queue->header = (zipc_queue_header_t*)((char*)zeroipc_memory_base(mem) + offset);
    queue->me = zipc_memory_peer(mem);
    return queue;
}

zeroipc_queue_t* zeroipc_queue_create(zeroipc_memory_t* mem, const char* name,
                                       size_t elem_size, size_t capacity) {
    if (!mem || !name || elem_size == 0 || elem_size > UINT32_MAX ||
        capacity == 0 || capacity > ZIPC_QUEUE_MAX_CAPACITY) {
        return NULL;
    }

    /* Turns map to slots by turn % capacity, which stays right when the turns
     * wrap at 2^32 only if capacity is a power of two. Round up;
     * zeroipc_queue_capacity reports the actual value. */
    uint32_t rounded = 1;
    while (rounded < capacity) rounded <<= 1;
    if (elem_size > (SIZE_MAX / 2) / rounded) return NULL;

    size_t offset;
    if (zeroipc_table_add(mem, name, zipc_queue_layout_size((uint32_t)elem_size, rounded),
                          &offset) != ZEROIPC_OK) {
        return NULL;
    }
    zeroipc_queue_t* queue = bind_queue(mem, offset);
    if (!queue) return NULL;
    zipc_queue_init(queue->header, (uint32_t)elem_size, rounded);
    return queue;
}

zeroipc_queue_t* zeroipc_queue_open(zeroipc_memory_t* mem, const char* name) {
    if (!mem || !name) return NULL;

    size_t offset, size;
    if (zeroipc_table_find(mem, name, &offset, &size) != ZEROIPC_OK) return NULL;

    /* Every later access trusts capacity and elem_size; they must describe
     * a layout that fits inside the space the table actually reserved. */
    zipc_queue_header_t* h = (zipc_queue_header_t*)((char*)zeroipc_memory_base(mem) + offset);
    if (size < sizeof(*h) || !zipc_queue_header_ok(h) ||
        zipc_queue_layout_size(h->elem_size, h->capacity) > size) {
        return NULL;
    }
    return bind_queue(mem, offset);
}

void zeroipc_queue_close(zeroipc_queue_t* queue) {
    free(queue);
}

int zeroipc_queue_push(zeroipc_queue_t* queue, const void* value) {
    if (!queue || !value) return ZEROIPC_ERROR_SIZE;
    return zipc_queue_push(queue->header, queue->me, value) ? ZEROIPC_OK : ZEROIPC_ERROR_SIZE;
}

int zeroipc_queue_pop(zeroipc_queue_t* queue, void* value) {
    if (!queue || !value) return ZEROIPC_ERROR_SIZE;
    return zipc_queue_pop(queue->header, queue->me, value) ? ZEROIPC_OK : ZEROIPC_ERROR_NOT_FOUND;
}

int zeroipc_queue_empty(zeroipc_queue_t* queue) {
    return queue ? zipc_queue_empty(queue->header) : 1;
}

int zeroipc_queue_full(zeroipc_queue_t* queue) {
    return queue ? zipc_queue_full(queue->header) : 1;
}

size_t zeroipc_queue_size(zeroipc_queue_t* queue) {
    return queue ? zipc_queue_size(queue->header) : 0;
}

size_t zeroipc_queue_capacity(zeroipc_queue_t* queue) {
    return queue ? queue->header->capacity : 0;
}
