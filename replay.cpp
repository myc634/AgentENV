// One fresh process per sample. Only construction and lookup are timed.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#ifdef UPSTREAM
#include <binaryfusefilter.h>
#else
#include "api.h"
#endif

using u64 = std::uint64_t;
using u32 = std::uint32_t;
using byte = std::uint8_t;
using Clock = std::chrono::steady_clock;

// A bijection keeps the generated positive and negative key sets disjoint.
static u64 permute(u64 x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

#ifdef MEMBER
using Align = u64;
constexpr u32 scale = 16;
#else
using Align = u32;
constexpr u32 scale = 8;
#endif

#ifndef UPSTREAM
struct Arena {
    byte *data;
    u64 capacity;
    u64 used = 0;
};
static void *keep(void *ctx, u64 bytes, Align a) noexcept {
    auto &arena = *static_cast<Arena *>(ctx);
    if (!bytes || !a || a > 64 || (a & (a - 1))) return nullptr;
    u64 start = (arena.used + a - 1) & ~(u64(a) - 1);
    if (start > arena.capacity || bytes > arena.capacity - start) return nullptr;
    arena.used = start + bytes;
    return arena.data + start;
}
#endif

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] < '0' || argv[1][0] > '3' || argv[1][1]) return 2;
    const unsigned w = argv[1][0] - '0';
    // Fresh public data. Each profile is identical for both slots of every pair.
    const u64 seed = permute(20261224 + w);
#ifdef MEMBER
    const u32 n = (8 + 8 * w) << 17;
    const u32 q = 1u << 23;
#else
    const u32 n = (4 + 4 * w) << 17;
    const u32 q = 1u << 22;
#endif
    std::vector<u64> keys(n), queries(q);
    std::vector<byte> answer(q, 0xff), hit(q);
    for (u32 i = 0; i < n; ++i) {
        keys[i] = permute(seed + i);
#ifndef MEMBER
        if (w >= 2) keys[i] = (u64(i) << 32) | (u32(keys[i]) & ~1u);
#endif
    }
    for (u32 i = 0; i < q; ++i) {
#ifdef MEMBER
        const u32 stride = (w & 1) ? 16 : 8;
        hit[i] = i % stride != 0;
        // Short runs of identical requests, with 131,072 distinct misses.
        const u32 group = i % 6 < 3 ? i - i % 6 : i;
        queries[i] = hit[i] ? keys[permute(group + seed) % n]
                            : permute(seed + n + (i / stride) % 131072);
#else
        hit[i] = w != 3 && i % (20u << w) == 0;
        // Random, repeated, structured and adjacent misses.
        u32 offset = w == 0 ? i : i % 131072;
        if (hit[i]) queries[i] = keys[permute(i + seed) % n];
        else if (w == 3) queries[i] = keys[i % n] + 1;
        else if (w == 2) queries[i] = (u64(i) << 32) | 1u;
        else queries[i] = permute(seed + n + offset);
#endif
    }
#ifdef UPSTREAM
    binary_fuse8_t f{};
    const auto begin = Clock::now();
    if (!binary_fuse8_allocate(n, &f) || !binary_fuse8_populate(keys.data(), n, &f)) return 3;
    const auto built = Clock::now();
    for (u32 i = 0; i < q; ++i) answer[i] = binary_fuse8_contain(queries[i], &f);
    const auto queried = Clock::now();
    const u64 bytes = binary_fuse8_size_in_bytes(&f);
    for (u64 k : keys) if (!binary_fuse8_contain(k, &f)) return 4;
    binary_fuse8_free(&f);
#else
    const u64 cap = u64(scale) * n + 4096;
    Arena arena{static_cast<byte *>(std::aligned_alloc(64, cap)), cap};
    if (!arena.data) return 3;
    const auto begin = Clock::now();
#ifdef MEMBER
    const void *filter = build(keys.data(), n, keep, &arena);
#else
    const void *filter = build(keys.data(), n, &arena, keep);
#endif
    const auto built = Clock::now();
    if (filter != arena.data || !arena.used) return 3;
    lookup(filter, queries.data(), q, answer.data());
    const auto queried = Clock::now();
    const u64 bytes = arena.used;
    std::vector<byte> audit(n, 0xff);
    lookup(filter, keys.data(), n, audit.data());
    for (byte v : audit) if (v != 1) return 4;
    std::free(arena.data);
#endif
    u64 misses = 0, fp = 0, digest = 0;
    for (u32 i = 0; i < q; ++i) {
        if (answer[i] > 1 || (hit[i] && !answer[i])) return 5;
        if (!hit[i]) { ++misses; fp += answer[i]; }
        digest = digest * 257 + answer[i];
    }
    using ns = std::chrono::nanoseconds;
    std::printf("%lld %lld %llu %llu %llu %llu\n",
        (long long)std::chrono::duration_cast<ns>(built - begin).count(),
        (long long)std::chrono::duration_cast<ns>(queried - built).count(),
        (unsigned long long)bytes, (unsigned long long)fp,
        (unsigned long long)misses, (unsigned long long)digest);
}
