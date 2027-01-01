// One end of a queue, for test_queue_interop.py. The same program exists in C,
// C++, Go and Python.
#include <zeroipc/queue.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

constexpr size_t PAGE = 4096;
constexpr size_t CAPACITY = PAGE / sizeof(int64_t);  // the messages fill one page

int main(int argc, char** argv) {
    const std::string_view command = argv[2];
    const int64_t n = argc > 3 ? std::atoll(argv[3]) : 0;
    if (command == "create") {
        zeroipc::Memory mem(argv[1], 8 * PAGE);
        const size_t at = mem.allocate("start", 8);
        mem.allocate("filler", 2 * PAGE - 16 - (at + 8));
        zeroipc::Queue<int64_t>(mem, "q", CAPACITY);
        return 0;
    }
    zeroipc::Memory mem(argv[1]);
    zeroipc::Queue<int64_t> q(mem, "q");
    if (command == "send") {
        for (int64_t value = 0; value < n; ++value)
            while (!q.push(value)) std::this_thread::yield();
    } else if (command == "receive") {
        for (int64_t i = 0; i < n; ++i) {
            auto value = q.pop();
            for (; !value; value = q.pop()) std::this_thread::yield();
            if (*value != i) return 2;
        }
    } else if (command == "fill") {
        int64_t value = 0;
        while (q.push(value)) ++value;
        std::printf("%lld %zu %d\n", static_cast<long long>(value), q.size(), q.full());
    } else {  // die in the middle of copying a message in or out
        mprotect(static_cast<char*>(mem.base()) + 2 * PAGE, PAGE, PROT_NONE);
        if (command == "die-sending") (void)q.push(0);
        if (command == "die-receiving") std::printf("%d\n", q.pop().has_value());
    }
    return 0;
}
