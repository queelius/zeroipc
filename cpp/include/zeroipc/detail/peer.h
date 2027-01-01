#pragma once

#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#endif

namespace zeroipc::detail {

/**
 * Which processes are still there.
 *
 * Every open Memory picks a random number N and locks byte N of the segment's
 * file for as long as it is open. The kernel drops the lock when the process
 * ends, however it ends, and keeps it while the process is merely stopped. So
 * if nobody holds byte N, whoever used the number N is gone. Process ids would
 * not do: they are reused, and differ between containers.
 *
 * The bytes are only names for locks. Nothing is read or written there.
 *
 * Needs Linux. Elsewhere number() is 0 and gone() is never true: everything
 * works, but what a dead process held stays lost.
 */
class Peer {
public:
    static constexpr uint32_t MAX = 0x3FFFFFFFu;  // a number has 30 bits

    /// Become a peer on the segment open as `fd`. A forked child becomes a
    /// peer of its own, before fork() returns in it.
    explicit Peer(int fd) {
        [[maybe_unused]] static const int watching_forks =
            pthread_atfork(before_fork, after_fork, after_fork_in_child);
        std::lock_guard lock(peers_lock_);
        join(fd);
        next_ = peers_;
        peers_ = this;
    }

    ~Peer() {
        {
            std::lock_guard lock(peers_lock_);
            Peer** link = &peers_;
            while (*link != this) link = &(*link)->next_;
            *link = next_;
        }
        if (fd_ >= 0) ::close(fd_);
    }

    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    /// 0: no lock to be had, so nothing of ours is ever reclaimed.
    uint32_t number() const { return number_; }

    /// Is everyone who used this number gone? "Cannot tell" counts as no.
    bool gone(uint32_t number) const {
#ifdef __linux__
        struct stat st;
        struct flock lock = lock_on(number);
        // If a program closed our descriptor behind our back, its number may
        // now belong to another file, where every lock looks free.
        return number_ != 0 && number != 0
            && fstat(fd_, &st) == 0 && st.st_dev == device_ && st.st_ino == inode_
            && fcntl(fd_, F_OFD_GETLK, &lock) == 0 && lock.l_type == F_UNLCK;
#else
        (void)number;
        return false;
#endif
    }

private:
#ifdef __linux__
    static struct flock lock_on(uint32_t number) {
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        lock.l_start = number;
        lock.l_len = 1;
        return lock;
    }

    // Lock a new number on a new open file description of the same file. It
    // must not be the one that is mapped: a mapping keeps its description
    // open, so a forked child would go on holding its dead parent's lock.
    void join(int fd) {
        char path[32];
        struct stat st;
        std::snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
        number_ = 0;
        fd_ = ::open(path, O_RDWR | O_CLOEXEC);
        if (fd_ < 0 || fstat(fd_, &st) != 0) return;
        device_ = st.st_dev;
        inode_ = st.st_ino;
        for (int tries = 0; tries < 8 && number_ == 0; ++tries) {
            uint32_t number;
            if (getrandom(&number, sizeof number, 0) != sizeof number) return;
            number &= MAX;
            struct flock lock = lock_on(number);
            if (number != 0 && fcntl(fd_, F_OFD_SETLK, &lock) == 0) number_ = number;
        }
    }
#else
    void join(int) {}
#endif

    // A forked child shares its parent's locks, so it takes its own instead.
    static void before_fork() { peers_lock_.lock(); }
    static void after_fork() { peers_lock_.unlock(); }
    static void after_fork_in_child() {
        for (Peer* p = peers_; p; p = p->next_) {
            int parents = p->fd_;
            p->join(parents);
            if (parents >= 0) ::close(parents);
        }
        after_fork();
    }

    uint32_t number_ = 0;
    int fd_ = -1;  // only for the lock; never mapped, see join
    dev_t device_ = 0;
    ino_t inode_ = 0;
    Peer* next_ = nullptr;

    static inline Peer* peers_ = nullptr;  // the open Memories of this process
    static inline std::mutex peers_lock_;
};

} // namespace zeroipc::detail
