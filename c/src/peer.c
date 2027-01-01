#define _GNU_SOURCE
#include "peer.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

static struct flock lock_on(uint32_t number) {
    return (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = number, .l_len = 1};
}

/* Lock a new number on a new open file description of the same file. It must
 * not be the one that is mapped: a mapping keeps its description open, so a
 * forked child would go on holding its dead parent's lock. */
static void join(zipc_peer_t* me, int fd) {
    char path[32];
    struct stat st;
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    me->number = 0;
    me->fd = open(path, O_RDWR | O_CLOEXEC);
    if (me->fd < 0 || fstat(me->fd, &st) != 0) return;
    me->device = st.st_dev;
    me->inode = st.st_ino;
    for (int tries = 0; tries < 8 && me->number == 0; ++tries) {
        uint32_t number;
        if (getrandom(&number, sizeof number, 0) != sizeof number) return;
        number &= ZIPC_PEER_MAX;
        struct flock lock = lock_on(number);
        if (number != 0 && fcntl(me->fd, F_OFD_SETLK, &lock) == 0) me->number = number;
    }
}

/* A forked child shares its parent's locks, so it takes its own instead. */
static zipc_peer_t* peers;
static pthread_mutex_t peers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t watching_forks = PTHREAD_ONCE_INIT;

static void before_fork(void) { pthread_mutex_lock(&peers_lock); }
static void after_fork(void) { pthread_mutex_unlock(&peers_lock); }
static void after_fork_in_child(void) {
    for (zipc_peer_t* p = peers; p; p = p->next) {
        int parents = p->fd;
        join(p, parents);
        if (parents >= 0) close(parents);
    }
    after_fork();
}
static void watch_forks(void) { pthread_atfork(before_fork, after_fork, after_fork_in_child); }

void zipc_peer_open(zipc_peer_t* me, int fd) {
    pthread_once(&watching_forks, watch_forks);
    pthread_mutex_lock(&peers_lock);
    join(me, fd);
    me->next = peers;
    peers = me;
    pthread_mutex_unlock(&peers_lock);
}

void zipc_peer_close(zipc_peer_t* me) {
    pthread_mutex_lock(&peers_lock);
    zipc_peer_t** link = &peers;
    while (*link != me) link = &(*link)->next;
    *link = me->next;
    pthread_mutex_unlock(&peers_lock);
    if (me->fd >= 0) close(me->fd);
}

int zipc_peer_gone(const zipc_peer_t* me, uint32_t number) {
    struct stat st;
    struct flock lock = lock_on(number);
    /* If a program closed our descriptor behind our back, its number may now
     * belong to another file, where every lock looks free. */
    return me->number != 0 && number != 0
        && fstat(me->fd, &st) == 0 && st.st_dev == me->device && st.st_ino == me->inode
        && fcntl(me->fd, F_OFD_GETLK, &lock) == 0 && lock.l_type == F_UNLCK;
}
