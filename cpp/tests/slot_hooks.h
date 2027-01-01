#pragma once

// Test-only hook policy for Map/Set: lets a test park one thread at a named
// point inside an operation (e.g. between "found the slot" and "CAS the
// slot"), run competing operations on other threads, then release it. This
// turns the reviewer-found interleavings into deterministic tests. The
// production default (detail::NoSlotHooks) compiles to nothing.

#include <zeroipc/detail/open_address_table.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>

namespace zeroipc::test {

struct Gate {
    explicit Gate(detail::SlotHook p) : point(p) {}

    detail::SlotHook point;
    std::atomic<bool> arrived{false};
    std::atomic<bool> released{false};
    std::atomic<size_t> slot{SIZE_MAX};

    // Wait (bounded) until the parked thread reaches the hook point.
    bool wait_arrived(std::chrono::milliseconds limit = std::chrono::seconds(5)) {
        auto deadline = std::chrono::steady_clock::now() + limit;
        while (!arrived.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::yield();
        }
        return true;
    }

    void release() { released.store(true, std::memory_order_release); }
};

// The gate armed for the current thread, if any. Fires once.
inline thread_local Gate* t_gate = nullptr;

struct GateHooks {
    static void at(detail::SlotHook p, size_t slot) {
        Gate* g = t_gate;
        if (!g || g->point != p) return;
        t_gate = nullptr;
        g->slot.store(slot, std::memory_order_relaxed);
        g->arrived.store(true, std::memory_order_release);
        while (!g->released.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
};

} // namespace zeroipc::test
