/**
 * ZeroIPC Raw FFI — stateless functions for Python ctypes integration.
 *
 * Each function takes (base, offset) and reinterprets the memory at
 * (base + offset) as a queue/stack header. All atomic operations use
 * C11 stdatomic.h, giving Python true cross-process MPMC safety.
 *
 * Struct layouts match SPECIFICATION.md and the C++/Go/Python binary format.
 */

#include "zeroipc_ffi.h"
#include "peer.h"
#include "queue_algo.h"
#include "stack_algo.h"
#include <stdlib.h>

/* Return codes */
#define FFI_OK       0
#define FFI_EMPTY   -1
#define FFI_FULL    -1
#define FFI_MISMATCH -2
#define FFI_INVALID  -3

/* ============================================================================
 * Peers (peer.h): one per open Memory
 * ============================================================================ */

void* zeroipc_raw_peer_open(int fd) {
    zipc_peer_t* me = calloc(1, sizeof(*me));
    if (me) zipc_peer_open(me, fd);
    return me;
}

void zeroipc_raw_peer_close(void* peer) {
    if (!peer) return;
    zipc_peer_close(peer);
    free(peer);
}

/* ============================================================================
 * Queue (format v3): the shared algorithm in queue_algo.h
 * ============================================================================ */

static inline zipc_queue_header_t* q_header(void* base, size_t offset) {
    return (zipc_queue_header_t*)((char*)base + offset);
}

static inline int q_validate(zipc_queue_header_t* h, uint32_t elem_size) {
    if (!zipc_queue_header_ok(h)) return FFI_INVALID;
    if (h->elem_size != elem_size) return FFI_MISMATCH;
    return FFI_OK;
}

int zeroipc_raw_queue_push(void* base, size_t offset, const void* peer,
                           const void* value, uint32_t elem_size) {
    zipc_queue_header_t* h = q_header(base, offset);
    int rc = peer ? q_validate(h, elem_size) : FFI_INVALID;
    if (rc != FFI_OK) return rc;
    return zipc_queue_push(h, peer, value) ? FFI_OK : FFI_FULL;
}

int zeroipc_raw_queue_pop(void* base, size_t offset, const void* peer,
                          void* value_out, uint32_t elem_size) {
    zipc_queue_header_t* h = q_header(base, offset);
    int rc = peer ? q_validate(h, elem_size) : FFI_INVALID;
    if (rc != FFI_OK) return rc;
    return zipc_queue_pop(h, peer, value_out) ? FFI_OK : FFI_EMPTY;
}

uint32_t zeroipc_raw_queue_size(void* base, size_t offset) {
    return zipc_queue_size(q_header(base, offset));
}

int zeroipc_raw_queue_empty(void* base, size_t offset) {
    return zipc_queue_empty(q_header(base, offset));
}

int zeroipc_raw_queue_full(void* base, size_t offset) {
    return zipc_queue_full(q_header(base, offset));
}

/* ============================================================================
 * Stack (Treiber, format v3): the shared algorithm in stack_algo.h
 * ============================================================================ */

static inline zipc_stack_header_t* s_header(void* base, size_t offset) {
    return (zipc_stack_header_t*)((char*)base + offset);
}

static inline int s_validate(zipc_stack_header_t* h, uint32_t elem_size) {
    if (!zipc_stack_header_ok(h)) return FFI_INVALID;
    if (h->elem_size != elem_size) return FFI_MISMATCH;
    return FFI_OK;
}

int zeroipc_raw_stack_push(void* base, size_t offset,
                           const void* value, uint32_t elem_size) {
    zipc_stack_header_t* h = s_header(base, offset);
    int rc = s_validate(h, elem_size);
    if (rc != FFI_OK) return rc;
    return zipc_stack_push(h, value) ? FFI_OK : FFI_FULL;
}

int zeroipc_raw_stack_pop(void* base, size_t offset,
                          void* value_out, uint32_t elem_size) {
    zipc_stack_header_t* h = s_header(base, offset);
    int rc = s_validate(h, elem_size);
    if (rc != FFI_OK) return rc;
    return zipc_stack_pop(h, value_out) ? FFI_OK : FFI_EMPTY;
}

int zeroipc_raw_stack_top(void* base, size_t offset,
                          void* value_out, uint32_t elem_size) {
    zipc_stack_header_t* h = s_header(base, offset);
    int rc = s_validate(h, elem_size);
    if (rc != FFI_OK) return rc;
    return zipc_stack_top(h, value_out) ? FFI_OK : FFI_EMPTY;
}

uint32_t zeroipc_raw_stack_size(void* base, size_t offset) {
    return zipc_stack_size(s_header(base, offset));
}

int zeroipc_raw_stack_empty(void* base, size_t offset) {
    return zipc_stack_empty(s_header(base, offset));
}

int zeroipc_raw_stack_full(void* base, size_t offset) {
    return zipc_stack_full(s_header(base, offset));
}
