#include "zeroipc.h"
#include "zeroipc_stack.h"
#include "stack_algo.h"
#include <stdlib.h>
#include <string.h>

/* Stack: process-local handle around the format v3 Treiber stack in
 * stack_algo.h (layout and algorithm documented there). */
struct zeroipc_stack {
    zeroipc_memory_t* memory;
    zipc_stack_header_t* header;
    char name[32];
};

static zeroipc_stack_t* stack_handle(zeroipc_memory_t* mem, const char* name,
                                     size_t offset) {
    zeroipc_stack_t* stack = calloc(1, sizeof(zeroipc_stack_t));
    if (!stack) return NULL;
    stack->memory = mem;
    strncpy(stack->name, name, sizeof(stack->name) - 1);
    stack->header = (zipc_stack_header_t*)((char*)zeroipc_memory_base(mem) + offset);
    return stack;
}

zeroipc_stack_t* zeroipc_stack_create(zeroipc_memory_t* mem, const char* name,
                                       size_t elem_size, size_t capacity) {
    if (!mem || !name || elem_size == 0 || elem_size > UINT32_MAX ||
        capacity == 0 || capacity > ZIPC_STACK_MAX_CAPACITY) {
        return NULL;
    }

    size_t offset;
    size_t total = zipc_stack_layout_size((uint32_t)elem_size, (uint32_t)capacity);
    if (zeroipc_table_add(mem, name, total, &offset) != ZEROIPC_OK) {
        return NULL;
    }

    zeroipc_stack_t* stack = stack_handle(mem, name, offset);
    if (!stack) return NULL;
    zipc_stack_init(stack->header, (uint32_t)elem_size, (uint32_t)capacity);
    return stack;
}

zeroipc_stack_t* zeroipc_stack_open(zeroipc_memory_t* mem, const char* name) {
    if (!mem || !name) return NULL;

    size_t offset, size;
    if (zeroipc_table_find(mem, name, &offset, &size) != ZEROIPC_OK) return NULL;

    /* Every later access trusts capacity and elem_size; they must describe
     * a layout that fits inside the space the table actually reserved. */
    zipc_stack_header_t* h =
        (zipc_stack_header_t*)((char*)zeroipc_memory_base(mem) + offset);
    if (size < sizeof(zipc_stack_header_t) || !zipc_stack_header_ok(h) ||
        zipc_stack_layout_size(h->elem_size, h->capacity) > size) {
        return NULL;
    }

    return stack_handle(mem, name, offset);
}

void zeroipc_stack_close(zeroipc_stack_t* stack) {
    free(stack);
}

int zeroipc_stack_push(zeroipc_stack_t* stack, const void* value) {
    if (!stack || !value) return ZEROIPC_ERROR_SIZE;
    return zipc_stack_push(stack->header, value) ? ZEROIPC_OK : ZEROIPC_ERROR_SIZE;
}

int zeroipc_stack_pop(zeroipc_stack_t* stack, void* value) {
    if (!stack || !value) return ZEROIPC_ERROR_SIZE;
    return zipc_stack_pop(stack->header, value) ? ZEROIPC_OK : ZEROIPC_ERROR_NOT_FOUND;
}

int zeroipc_stack_top(zeroipc_stack_t* stack, void* value) {
    if (!stack || !value) return ZEROIPC_ERROR_SIZE;
    return zipc_stack_top(stack->header, value) ? ZEROIPC_OK : ZEROIPC_ERROR_NOT_FOUND;
}

int zeroipc_stack_empty(zeroipc_stack_t* stack) {
    return stack ? zipc_stack_empty(stack->header) : 1;
}

int zeroipc_stack_full(zeroipc_stack_t* stack) {
    return stack ? zipc_stack_full(stack->header) : 1;
}

size_t zeroipc_stack_size(zeroipc_stack_t* stack) {
    return stack ? zipc_stack_size(stack->header) : 0;
}

size_t zeroipc_stack_capacity(zeroipc_stack_t* stack) {
    return stack ? stack->header->capacity : 0;
}
