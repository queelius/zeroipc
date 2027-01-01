/* One end of a queue, for test_queue_interop.py. The same program exists in C,
 * C++, Go and Python. */
#include "zeroipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mman.h>

enum { PAGE = 4096, CAPACITY = PAGE / sizeof(int64_t) };   /* the messages fill one page */

int main(int argc, char** argv) {
    const char* command = argv[2];
    int64_t n = argc > 3 ? atoll(argv[3]) : 0, value;
    if (strcmp(command, "create") == 0) {
        zeroipc_memory_t* mem = zeroipc_memory_create(argv[1], 8 * PAGE, 64);
        size_t at;
        zeroipc_table_add(mem, "start", 8, &at);
        zeroipc_table_add(mem, "filler", 2 * PAGE - 16 - (at + 8), &at);
        return zeroipc_queue_create(mem, "q", sizeof value, CAPACITY) ? 0 : 1;
    }
    zeroipc_memory_t* mem = zeroipc_memory_open(argv[1]);
    zeroipc_queue_t* q = mem ? zeroipc_queue_open(mem, "q") : NULL;
    if (!q) return 1;
    if (strcmp(command, "send") == 0) {
        for (value = 0; value < n; ++value)
            while (zeroipc_queue_push(q, &value) != ZEROIPC_OK) sched_yield();
    } else if (strcmp(command, "receive") == 0) {
        for (int64_t i = 0; i < n; ++i) {
            while (zeroipc_queue_pop(q, &value) != ZEROIPC_OK) sched_yield();
            if (value != i) return 2;
        }
    } else if (strcmp(command, "fill") == 0) {
        for (value = 0; zeroipc_queue_push(q, &value) == ZEROIPC_OK;) ++value;
        printf("%lld %zu %d\n", (long long)value, zeroipc_queue_size(q), zeroipc_queue_full(q));
    } else {   /* die in the middle of copying a message in or out */
        mprotect((char*)zeroipc_memory_base(mem) + 2 * PAGE, PAGE, PROT_NONE);
        if (strcmp(command, "die-sending") == 0) zeroipc_queue_push(q, &value);
        if (strcmp(command, "die-receiving") == 0) zeroipc_queue_pop(q, &value);
    }
    return 0;
}
