#define _GNU_SOURCE
#include "zeroipc.h"
#include "table_layout.h"
#include "peer.h"
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define ZEROIPC_MAGIC 0x5A49504D  /* 'ZIPM' */
#define ZEROIPC_VERSION 3  /* v3: new Stack and Queue layouts (see SPECIFICATION.md) */
#define MAX_NAME_SIZE 32
#define DEFAULT_ENTRIES 64

/* Memory structure */
struct zeroipc_memory {
    void* base;
    size_t size;
    int fd;
    char* name;
    size_t max_entries;
    int last_error;
    zipc_peer_t peer;
};

/* Calculate table size */
static size_t calculate_table_size(size_t max_entries) {
    return sizeof(zipc_table_header_t) + (sizeof(zipc_table_entry_t) * max_entries);
}

/* Get table header */
static zipc_table_header_t* get_header(zeroipc_memory_t* mem) {
    return (zipc_table_header_t*)mem->base;
}

/* Get table entries - currently unused but kept for future use */
__attribute__((unused))
static zipc_table_entry_t* get_entries(zeroipc_memory_t* mem) {
    return (zipc_table_entry_t*)((char*)mem->base + sizeof(zipc_table_header_t));
}

/* Initialize table */
static void init_table(zeroipc_memory_t* mem) {
    zipc_table_header_t* header = get_header(mem);
    header->magic = ZEROIPC_MAGIC;
    header->version = ZEROIPC_VERSION;
    header->entry_count = 0;
    header->max_entries = mem->max_entries;
    header->memory_size = mem->size;
    header->next_offset = calculate_table_size(mem->max_entries);
}

/* Create or open shared memory */
zeroipc_memory_t* zeroipc_memory_create(const char* name, size_t size, size_t max_entries) {
    if (!name || size == 0 || max_entries == 0) {
        return NULL;
    }
    
    zeroipc_memory_t* mem = calloc(1, sizeof(zeroipc_memory_t));
    if (!mem) {
        return NULL;
    }
    
    mem->name = strdup(name);
    mem->size = size;
    mem->max_entries = max_entries;
    
    /* Never take over an existing segment: programs may be using it, perhaps
     * in another format. The caller sees errno == EEXIST. */
    mem->fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0666);
    if (mem->fd == -1) {
        mem->last_error = ZEROIPC_ERROR_OPEN;
        free(mem->name);
        free(mem);
        return NULL;
    }
    
    /* Set size */
    if (ftruncate(mem->fd, size) == -1) {
        mem->last_error = ZEROIPC_ERROR_SIZE;
        close(mem->fd);
        shm_unlink(name);
        free(mem->name);
        free(mem);
        return NULL;
    }
    
    /* Map memory */
    mem->base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, mem->fd, 0);
    if (mem->base == MAP_FAILED) {
        mem->last_error = ZEROIPC_ERROR_MMAP;
        close(mem->fd);
        shm_unlink(name);
        free(mem->name);
        free(mem);
        return NULL;
    }
    
    /* Initialize table */
    init_table(mem);
    zipc_peer_open(&mem->peer, mem->fd);
    
    return mem;
}

/* Open existing shared memory */
zeroipc_memory_t* zeroipc_memory_open(const char* name) {
    if (!name) return NULL;
    
    zeroipc_memory_t* mem = calloc(1, sizeof(zeroipc_memory_t));
    if (!mem) {
        return NULL;
    }
    mem->fd = -1;
    mem->base = MAP_FAILED;
    
    mem->name = strdup(name);
    if (!mem->name) {
        goto fail;
    }
    
    mem->fd = shm_open(name, O_RDWR, 0666);
    if (mem->fd == -1) {
        goto fail;
    }
    
    struct stat st;
    if (fstat(mem->fd, &st) == -1 || (size_t)st.st_size < sizeof(zipc_table_header_t)) {
        goto fail;
    }
    mem->size = st.st_size;
    
    mem->base = mmap(NULL, mem->size, PROT_READ | PROT_WRITE, MAP_SHARED, mem->fd, 0);
    if (mem->base == MAP_FAILED) {
        goto fail;
    }
    
    zipc_table_header_t* header = get_header(mem);
    if (header->magic != ZEROIPC_MAGIC || header->version != ZEROIPC_VERSION) {
        goto fail;
    }
    
    /* The creator fixed the table capacity (spec: 0 = implementation default). */
    mem->max_entries = header->max_entries ? header->max_entries : DEFAULT_ENTRIES;
    
    /* Reject headers that describe more than is mapped: every later table
     * scan and allocation trusts these fields. */
    if (header->entry_count > mem->max_entries ||
        header->memory_size > mem->size ||
        calculate_table_size(mem->max_entries) > header->memory_size ||
        header->next_offset > header->memory_size) {
        goto fail;
    }
    zipc_peer_open(&mem->peer, mem->fd);
    
    return mem;

fail:
    /* Callers only see NULL, so last_error cannot be reported; free everything. */
    if (mem->base != MAP_FAILED) munmap(mem->base, mem->size);
    if (mem->fd != -1) close(mem->fd);
    free(mem->name);
    free(mem);
    return NULL;
}

/* Close memory */
void zeroipc_memory_close(zeroipc_memory_t* mem) {
    if (!mem) return;
    
    zipc_peer_close(&mem->peer);
    if (mem->base && mem->base != MAP_FAILED) {
        munmap(mem->base, mem->size);
    }
    
    if (mem->fd != -1) {
        close(mem->fd);
    }
    
    free(mem->name);
    free(mem);
}

const zipc_peer_t* zipc_memory_peer(const zeroipc_memory_t* mem) {
    return &mem->peer;
}

/* Unlink shared memory */
void zeroipc_memory_unlink(const char* name) {
    if (name) {
        shm_unlink(name);
    }
}

/* Get base pointer */
void* zeroipc_memory_base(zeroipc_memory_t* mem) {
    return mem ? mem->base : NULL;
}

/* Get size */
size_t zeroipc_memory_size(zeroipc_memory_t* mem) {
    return mem ? mem->size : 0;
}

/* Get last error */
int zeroipc_memory_error(zeroipc_memory_t* mem) {
    return mem ? mem->last_error : ZEROIPC_ERROR_OPEN;
}