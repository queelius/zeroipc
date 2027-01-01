#ifndef ZEROIPC_PEER_H
#define ZEROIPC_PEER_H

/*
 * Which processes are still there.
 *
 * Every open Memory picks a random number N and locks byte N of the segment's
 * file for as long as it is open. The kernel drops the lock when the process
 * ends, however it ends, and keeps it while the process is merely stopped. So
 * if nobody holds byte N, whoever used the number N is gone. Process ids would
 * not do: they are reused, and differ between containers.
 *
 * The bytes are only names for locks. Nothing is read or written there.
 */

#include <stdint.h>

#define ZIPC_PEER_MAX 0x3FFFFFFFu   /* a number has 30 bits */

typedef struct zipc_peer {
    uint32_t number;         /* 0: no lock to be had, so nothing of ours is ever reclaimed */
    int fd;                  /* only for the lock; never mapped, see zipc_peer_open */
    uint64_t device, inode;  /* of the segment's file */
    struct zipc_peer* next;  /* the other open Memories of this process */
} zipc_peer_t;

/* Become a peer on the segment open as `fd`. A forked child becomes a peer of
 * its own, before fork() returns in it. */
void zipc_peer_open(zipc_peer_t* me, int fd);
void zipc_peer_close(zipc_peer_t* me);

/* The peer that an open Memory is (memory.c). */
struct zeroipc_memory;
const zipc_peer_t* zipc_memory_peer(const struct zeroipc_memory* mem);

/* Is everyone who used this number gone? "Cannot tell" counts as no. */
int zipc_peer_gone(const zipc_peer_t* me, uint32_t number);

#endif /* ZEROIPC_PEER_H */
