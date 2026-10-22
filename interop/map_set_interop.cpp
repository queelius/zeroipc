// Cross-language Map/Set check (driven by python/tests/test_map_set_interop.py).
//
//   map_set_interop write <shm>   create <shm>, fill Map<i32,i32>, Map<i64,i64>, Set<i32>
//   map_set_interop check <shm>   open <shm>, verify the same contents
//
// Python mirrors both halves, so each language reads what the other wrote.
// The key sets collide heavily and include erased entries, so a successful
// check exercises entry layout, hash, probe order and slot states.

#include <zeroipc/map.h>
#include <zeroipc/memory.h>
#include <zeroipc/set.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>

using namespace zeroipc;

namespace {

std::map<int32_t, int32_t> model_m32() {
    std::map<int32_t, int32_t> m;
    for (int32_t i = 0; i < 10; ++i) m[i * 16 - 40] = (i * 16 - 40) * 3 + 1;
    m[7] = 70;
    m[24] = 999;  // updated in place
    m.erase(-40);
    m.erase(8);
    return m;
}

std::map<int64_t, int64_t> model_m64() {
    std::map<int64_t, int64_t> m;
    for (int64_t i = 0; i < 10; ++i) {
        int64_t k = (i << 33) + i;
        m[k] = k ^ 0x5555;
    }
    m[-1] = -2;
    m.erase((int64_t{3} << 33) + 3);
    return m;
}

std::set<int32_t> model_s32() {
    std::set<int32_t> s;
    for (int32_t v = -3; v <= 8; ++v) s.insert(v);
    s.erase(0);
    s.erase(5);
    return s;
}

int problems = 0;

void fail(const std::string& what) {
    std::fprintf(stderr, "MISMATCH: %s\n", what.c_str());
    ++problems;
}

void write_all(Memory& mem) {
    Map<int32_t, int32_t> m32(mem, "m32", 16);
    for (int32_t i = 0; i < 10; ++i) (void)m32.insert(i * 16 - 40, (i * 16 - 40) * 3 + 1);
    (void)m32.insert(7, 70);
    (void)m32.insert(24, 999);
    (void)m32.erase(-40);
    (void)m32.erase(8);

    Map<int64_t, int64_t> m64(mem, "m64", 32);
    for (int64_t i = 0; i < 10; ++i) {
        int64_t k = (i << 33) + i;
        (void)m64.insert(k, k ^ 0x5555);
    }
    (void)m64.insert(-1, -2);
    (void)m64.erase((int64_t{3} << 33) + 3);

    Set<int32_t> s32(mem, "s32", 16);
    for (int32_t v = -3; v <= 8; ++v) (void)s32.insert(v);
    (void)s32.erase(0);
    (void)s32.erase(5);
}

template<typename M, typename Model, typename Probe>
void check_map(M& m, const Model& model, const char* name, const Probe& absent) {
    if (m.size() != model.size()) fail(std::string(name) + " size");
    for (auto [k, v] : model) {
        auto got = m.find(k);
        if (!got || *got != v) fail(std::string(name) + " key " + std::to_string(k));
    }
    for (auto k : absent) {
        if (m.contains(k)) fail(std::string(name) + " absent key " + std::to_string(k));
    }
}

void check_all(Memory& mem) {
    Map<int32_t, int32_t> m32(mem, "m32");
    check_map(m32, model_m32(), "m32", std::initializer_list<int32_t>{-40, 8, 9, 1000});

    Map<int64_t, int64_t> m64(mem, "m64");
    check_map(m64, model_m64(), "m64",
              std::initializer_list<int64_t>{(int64_t{3} << 33) + 3, 3, 1});

    Set<int32_t> s32(mem, "s32");
    auto model = model_s32();
    if (s32.size() != model.size()) fail("s32 size");
    for (int32_t v = -10; v <= 20; ++v) {
        if (s32.contains(v) != (model.count(v) == 1)) fail("s32 value " + std::to_string(v));
    }

    // Writes by this side into the other side's structures must also be
    // readable: re-inserting an erased key revives its own slot.
    if (!m32.insert(-40, 5) || m32.find(-40).value_or(0) != 5) fail("m32 revive");
    if (!s32.insert(0) || !s32.contains(0)) fail("s32 revive");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s write|check <shm>\n", argv[0]);
        return 2;
    }
    if (std::strcmp(argv[1], "write") == 0) {
        Memory mem(argv[2], 1024 * 1024);
        write_all(mem);
        return 0;
    }
    Memory mem(argv[2]);
    check_all(mem);
    return problems == 0 ? 0 : 1;
}
