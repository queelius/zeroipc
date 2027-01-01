/*
 * Queue: a process is killed or paused at any point, and the others go on.
 *
 * The queue calls ZIPC_STEP before every step that other processes can see.
 * Here that stops the calling process at a chosen step, so the tests can go
 * through all of them. Victims are forked from the test and use its open queue,
 * which also covers programs that open first and fork later.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>

static int steps_left = -1;      /* stop before this step; -1: never */
static int stop_signal = SIGKILL;
static void step(void) {
    if (steps_left > 0 && --steps_left == 0) raise(stop_signal);
}
#define ZIPC_STEP() step()
#include "../src/queue.c"

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { WORDS = 64, MAX_ID = 1 << 24 };
typedef struct { uint64_t word[WORDS]; } message_t;   /* every word is the message's id */

static bool push(zeroipc_queue_t* q, uint64_t id) {
    message_t m;
    for (int i = 0; i < WORDS; ++i) m.word[i] = id;
    return zeroipc_queue_push(q, &m) == ZEROIPC_OK;
}
/* 0 if empty. */
static uint64_t pop(zeroipc_queue_t* q) {
    message_t m;
    if (zeroipc_queue_pop(q, &m) != ZEROIPC_OK) return 0;
    for (int i = 1; i < WORDS; ++i) assert(m.word[i] == m.word[0]);
    return m.word[0];
}
/* How many messages an empty queue takes. Leaves it empty. */
static uint32_t room(zeroipc_queue_t* q) {
    uint32_t n = 0;
    while (n <= zeroipc_queue_capacity(q) && push(q, n + 1)) ++n;
    assert(zeroipc_queue_size(q) == n);
    for (uint32_t i = 1; i <= n; ++i) assert(pop(q) == i);
    assert(pop(q) == 0);
    return n;
}

static char shm[64];
static zeroipc_queue_t* open_queue(zeroipc_memory_t** mem, uint32_t capacity) {
    zeroipc_memory_unlink(shm);
    *mem = zeroipc_memory_create(shm, 8192 + capacity * (sizeof(message_t) + 16), 4);
    assert(*mem);
    zeroipc_queue_t* q = zeroipc_queue_create(*mem, "q", sizeof(message_t), capacity);
    assert(q);
    return q;
}
static void close_queue(zeroipc_memory_t* mem, zeroipc_queue_t* q) {
    zeroipc_queue_close(q);
    zeroipc_memory_close(mem);
    zeroipc_memory_unlink(shm);
}

/* ---- one process stopped at one step ---- */

typedef enum { PUSH, POP } operation_t;
enum { VICTIMS_MESSAGE = 1000 };

/* What a victim that got to the end reports. */
static _Atomic uint64_t* result;

static pid_t start_victim(zeroipc_queue_t* q, operation_t operation, int step, int signal_number) {
    atomic_store(result, 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        steps_left = step;
        stop_signal = signal_number;
        atomic_store(result, operation == PUSH ? push(q, VICTIMS_MESSAGE) : pop(q));
        _exit(0);
    }
    return pid;
}

/* Returns false once the operation has fewer steps than `step`. */
static bool others_go_on(uint32_t capacity, uint32_t waiting, bool after_a_crash,
                         operation_t operation, int step, int signal_number) {
    zeroipc_memory_t* mem;
    zeroipc_queue_t* q = open_queue(&mem, capacity);
    int status;
    if (after_a_crash) {
        /* A receiver died just after taking a message, so that a victim who
         * pushes has a node to reclaim. */
        assert(push(q, 1));
        waitpid(start_victim(q, POP, 5, SIGKILL), &status, 0);
        assert(WIFSIGNALED(status));
    }
    for (uint32_t id = 1; id <= waiting; ++id) assert(push(q, id));

    pid_t victim = start_victim(q, operation, step, signal_number);
    waitpid(victim, &status, WUNTRACED);
    bool stopped = !WIFEXITED(status);
    bool paused = WIFSTOPPED(status);

    /* All that was waiting comes out in order, except what the victim took. */
    uint32_t seen[2] = {0, 0};   /* of the first waiting message, and of the victim's */
    uint64_t expected = 1;
    for (uint64_t id; (id = pop(q)) != 0;) {
        if (id == VICTIMS_MESSAGE) { assert(operation == PUSH); ++seen[1]; expected = 0; continue; }
        if (operation == POP && id == 2 && expected == 1) expected = 2;
        assert(id == expected);
        if (id == 1) ++seen[0];
        ++expected;
    }
    assert(expected == 0 || expected == waiting + 1 || (operation == POP && waiting == 1));

    /* A dead process costs nothing, a paused one at most the node it holds. */
    uint32_t usable = room(q);
    assert(usable == capacity || (paused && usable == capacity - 1));

    if (paused) {
        kill(victim, SIGCONT);
        waitpid(victim, &status, 0);
        assert(WIFEXITED(status));
        uint64_t id = atomic_load(result);
        if (operation == PUSH) {
            uint64_t late = pop(q);
            assert(late == 0 || late == VICTIMS_MESSAGE);
            seen[1] += late != 0;
            assert(seen[1] == id);          /* delivered once if it says so, else never */
        } else if (waiting > 0) {
            assert(id <= 1);
            assert(seen[0] + id == 1);      /* one of us got the first message */
        }
        assert(room(q) == capacity);
    }
    close_queue(mem, q);
    return stopped;
}

static void test_stopped_at_every_step(void) {
    printf("Testing a process stopped at every step...\n");
    int cases = 0;
    for (uint32_t capacity = 1; capacity <= 4; capacity *= 2)
        for (uint32_t waiting = 0; waiting <= capacity; ++waiting)
            for (int after_a_crash = 0; after_a_crash <= 1; ++after_a_crash)
                for (int operation = PUSH; operation <= POP; ++operation)
                    for (int pause = 0; pause <= 1; ++pause)
                        for (int step = 1; others_go_on(capacity, waiting, after_a_crash, operation,
                                                        step, pause ? SIGSTOP : SIGKILL); ++step)
                            ++cases;
    printf("  %d stops passed\n", cases);
}

/* A sender looks for abandoned nodes while the owner of one is still at work,
 * and the owner then gets to the end and exits. What it did must count. Each
 * is held up once, at every step. */
static bool owner_finishes_meanwhile(operation_t operation, int owner_step, int step, bool* more_steps) {
    zeroipc_memory_t* mem;
    zeroipc_queue_t* q = open_queue(&mem, 1);
    if (operation == POP) assert(push(q, 1));
    int status;
    pid_t owner = start_victim(q, operation, owner_step, SIGSTOP);
    waitpid(owner, &status, WUNTRACED);
    bool owner_stopped = WIFSTOPPED(status);

    pid_t sender = fork();
    assert(sender >= 0);
    if (sender == 0) {
        steps_left = step;
        stop_signal = SIGSTOP;
        _exit(push(q, 2));
    }
    waitpid(sender, &status, WUNTRACED);
    *more_steps = WIFSTOPPED(status);
    if (owner_stopped) {
        int ignored;
        kill(owner, SIGCONT);
        waitpid(owner, &ignored, 0);
    }
    if (*more_steps) {
        kill(sender, SIGCONT);
        waitpid(sender, &status, 0);
    }
    assert(WIFEXITED(status));
    bool sent = WEXITSTATUS(status);
    uint64_t id = pop(q);
    if (operation == PUSH) assert(atomic_load(result) + sent == 1);   /* there is room for one */
    assert(id == (sent ? 2 : operation == PUSH ? VICTIMS_MESSAGE : 0));
    assert(room(q) == 1);
    close_queue(mem, q);
    return owner_stopped;
}

static void test_owner_finishes_meanwhile(void) {
    printf("Testing an owner that finishes while a sender reclaims...\n");
    int cases = 0;
    for (int operation = PUSH; operation <= POP; ++operation) {
        bool more_owner_steps = true;
        for (int owner_step = 1; more_owner_steps; ++owner_step) {
            bool more_steps = true;
            for (int step = 1; more_steps; ++step, ++cases) {
                more_owner_steps = owner_finishes_meanwhile(operation, owner_step, step, &more_steps);
            }
        }
    }
    printf("  %d pairs passed\n", cases);
}

/* A process that forks and then dies must count as dead although its child
 * lives on, mapping the same memory. */
static void test_child_outlives_parent(void) {
    printf("Testing a child that outlives its parent...\n");
    zeroipc_memory_t* mem;
    zeroipc_queue_t* q = open_queue(&mem, 1);
    assert(push(q, 1));
    atomic_store(result, 0);
    pid_t parent = fork();
    if (parent == 0) {
        if (fork() == 0) {
            atomic_store(result, getpid());
            alarm(30);
            for (;;) pause();
        }
        while (atomic_load(result) == 0) sched_yield();
        steps_left = 5;          /* just after taking the message */
        pop(q);
        _exit(1);
    }
    int status;
    waitpid(parent, &status, 0);
    assert(WIFSIGNALED(status));
    assert(room(q) == 1);
    kill((pid_t)atomic_load(result), SIGKILL);
    close_queue(mem, q);
    printf("  passed\n");
}

/* ---- many processes, killed at random ---- */

enum { SENDERS = 3, RECEIVERS = 3, WORKERS = SENDERS + RECEIVERS, KILLS = 400 };
typedef struct {
    _Atomic uint32_t next_id;
    _Atomic uint8_t sent[MAX_ID];   /* push said so */
    _Atomic uint8_t got[MAX_ID];
} ledger_t;

static void send_forever(zeroipc_queue_t* q, ledger_t* ledger) {
    for (;;) {
        uint32_t id = 1 + atomic_fetch_add(&ledger->next_id, 1);
        if (id >= MAX_ID) for (;;) pause();
        while (!push(q, id)) sched_yield();
        atomic_store(&ledger->sent[id], 1);
    }
}
static void receive_forever(zeroipc_queue_t* q, ledger_t* ledger) {
    for (;;) {
        uint64_t id = pop(q);
        if (id == 0) { sched_yield(); continue; }
        atomic_fetch_add(&ledger->got[id], 1);
    }
}

static void test_random_kills(void) {
    printf("Testing random kills...\n");
    ledger_t* ledger = mmap(NULL, sizeof *ledger, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(ledger != MAP_FAILED);
    zeroipc_memory_t* mem;
    zeroipc_queue_t* q = open_queue(&mem, 8);
    pid_t worker[WORKERS] = {0};
    int receivers_killed = 0;
    srand(1);
    for (int kills = 0; kills <= KILLS; ++kills) {
        for (int w = 0; w < WORKERS; ++w) {
            if (worker[w] != 0) continue;
            worker[w] = fork();
            assert(worker[w] >= 0);
            if (worker[w] == 0) {
                if (w < SENDERS) send_forever(q, ledger);
                else receive_forever(q, ledger);
            }
        }
        nanosleep(&(struct timespec){.tv_nsec = rand() % 2000000}, NULL);
        int w = rand() % WORKERS;
        /* At the end everyone goes, whatever they were doing. */
        for (int i = 0; i < WORKERS; ++i) {
            if (i != w && kills < KILLS) continue;
            kill(worker[i], SIGKILL);
            int status;
            waitpid(worker[i], &status, 0);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            worker[i] = 0;
            receivers_killed += i >= SENDERS;
        }
    }
    for (uint64_t id; (id = pop(q)) != 0;) atomic_fetch_add(&ledger->got[id], 1);

    uint32_t sent = 0, missing = 0;
    uint32_t last = atomic_load(&ledger->next_id);
    for (uint32_t id = 1; id <= last && id < MAX_ID; ++id) {
        assert(ledger->got[id] <= 1);
        sent += ledger->sent[id];
        missing += ledger->sent[id] && !ledger->got[id];
    }
    assert(missing <= (uint32_t)receivers_killed);   /* each took at most one with it */
    assert(sent > KILLS);
    assert(room(q) == 8);
    close_queue(mem, q);
    munmap(ledger, sizeof *ledger);
    printf("  passed: %u messages, %d receivers killed, %u messages lost with them\n",
           sent, receivers_killed, missing);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ZeroIPC C Queue Crash Tests ===\n");
    snprintf(shm, sizeof shm, "/test_queue_crash_%d", (int)getpid());
    result = mmap(NULL, sizeof *result, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    alarm(120);   /* a queue that is stuck would hang the test */
    test_stopped_at_every_step();
    test_owner_finishes_meanwhile();
    test_child_outlives_parent();
    test_random_kills();
    printf("All queue crash tests passed\n");
    return 0;
}
