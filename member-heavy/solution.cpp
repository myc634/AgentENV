#include "api.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <new>

namespace {
using U8 = std::uint8_t;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
using U128 = __uint128_t;

constexpr U64 D = U64(1) << 56;
constexpr U64 FM = 0xff000000ULL;
constexpr U32 IM = 0x00ffffffU;
constexpr U64 GOLD = 0x9e3779b97f4a7c15ULL;
constexpr U64 M1 = 0xff51afd7ed558ccdULL;
constexpr U64 M2 = 0xc4ceb9fe1a85ec53ULL;

struct Filter {
    U64 seed;
    U8* data;
    U32 length;
    U32 span;
};
static_assert(sizeof(Filter) == 24, "Unexpected filter layout");

inline U64 mix(U64 x) noexcept {
    x ^= x >> 33;
    x *= M1;
    x ^= x >> 33;
    x *= M2;
    return x ^ (x >> 33);
}

inline U64 next_seed(U64& counter) noexcept {
    U64 x = (counter += GOLD);
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline U32 reduce(U64 x, U32 span) noexcept {
    return U32((U128(x) * span) >> 64);
}

// A vertex holds the XOR of its incident cyclic neighbor pairs, the
// XOR of their fingerprints, and an independent eight-bit degree.
inline U64 add_edge(U64* g, U64 h, U32 len, U32 span) noexcept {
    const U32 mask = len - 1;
    const U32 a = reduce(h, span);
    const U32 b = (a ^ (U32(h >> 18) & mask)) + len;
    const U32 c = (a ^ (U32(h) & mask)) + 2 * len;
    const U64 f = U64(U8(h ^ (h >> 32))) << 24;
    const U64 x = (g[a] ^ (U64(c) << 32 | f | b)) + D;
    const U64 y = (g[b] ^ (U64(a) << 32 | f | c)) + D;
    const U64 z = (g[c] ^ (U64(b) << 32 | f | a)) + D;
    g[a] = x;
    g[b] = y;
    g[c] = z;
    return x | y | z;
}

// The pending stack grows upward and the solved vertices grow downward.
// Every vertex can enter the pending stack at most once.
bool peel(U64* __restrict__ g, U32 m, U32 n,
          U32* __restrict__ stack, U64* __restrict__ pairs,
          U8* __restrict__ out) noexcept {
    U32 top = 0;
    stack[0] = 0;
    for (U32 i = 0; i < m; ++i) {
        stack[top + 1] = i;
        top += U32((g[i] >> 56) == 1);
    }

    U32* order = stack + m + 1;
    U64* records = pairs + n;
    U32 current = stack[top];
    while (top != 0) {
        const U64 w = g[current];
        U32 next = stack[--top];
        if (w != 0) {
            const U32 a = U32(w) & IM;
            const U32 b = U32(w >> 32) & IM;
            const U64 f = w & FM;
            const U64 x = (g[a] ^ (U64(current) << 32 | f | b)) - D;
            const U64 y = (g[b] ^ (U64(a) << 32 | f | current)) - D;
            g[a] = x;
            g[b] = y;

            const bool push_a = (x >> 56) == 1;
            const bool push_b = (y >> 56) == 1;
            stack[top + 1] = a;
            next = push_a ? a : next;
            next = push_b ? b : next;
            top += U32(push_a) + U32(push_b);

            *--order = current | U32(f);
            *--records = w;
        }
        current = next;
    }
    if (records != pairs) return false;

    // The nonpivot vertices retain their initial zero fingerprints.
    for (U32 i = 0; i < n; ++i) {
        const U64 w = pairs[i];
        const U32 p = order[i];
        const U32 a = U32(w) & IM;
        const U32 b = U32(w >> 32) & IM;
        out[p & IM] = U8((p >> 24) ^ out[a] ^ out[b]);
    }
    return true;
}

bool construct(Filter& t, const U64* keys, U32 n, U32 m,
               U64* work, U32* stack, U32 bits, U32 pitch) noexcept {
    U64* const g = work;
    U64* const hashes = work + m;
    const U32 len = t.length;
    const U32 span = t.span;
    const U32 blocks = 1U << bits;
    U32 used[256];
    U64 counter = 0x726b2b9d438b9d4dULL;

    for (U32 attempt = 0; attempt < 100; ++attempt) {
        const U64 seed = next_seed(counter);
        std::memset(g, 0, std::size_t(m) * sizeof(U64));
        U64 flags = 0;
        if (bits == 0) {
            for (U32 j = 0; j < n; ++j) {
                flags |= add_edge(g, mix(keys[j] + seed), len, span);
            }
        } else {
            // Group hashes by their high bits to keep graph updates local.
            // A full bucket spills directly to the graph without dropping keys.
            std::memset(used, 0, std::size_t(blocks) * sizeof(U32));
            for (U32 j = 0; j < n; ++j) {
                const U64 h = mix(keys[j] + seed);
                const U32 k = U32(h >> (64 - bits));
                const U32 pos = used[k];
                if (__builtin_expect(pos < pitch, 1)) {
                    hashes[std::size_t(k) * pitch + pos] = h;
                    used[k] = pos + 1;
                } else {
                    flags |= add_edge(g, h, len, span);
                }
            }
            for (U32 k = 0; k < blocks; ++k) {
                const U64* const p = hashes + std::size_t(k) * pitch;
                const U32 count = used[k];
                for (U32 j = 0; j < count; ++j) {
                    flags |= add_edge(g, p[j], len, span);
                }
            }
        }
        // Match the six-bit degree limit of the original constructor.
        if ((flags & (U64(3) << 62)) != 0) continue;
        if (peel(g, m, n, stack, hashes, t.data)) {
            t.seed = seed;
            return true;
        }
    }
    return false;
}

// A bounded-space fallback for a nonpeelable sequence of graphs.
void bloom_build(Filter& t, const U64* keys, U32 n, U32 m) noexcept {
    t.length = 0;
    t.span = m;
    t.seed = 0x243f6a8885a308d3ULL;
    std::memset(t.data, 0, m);
    for (U32 j = 0; j < n; ++j) {
        U64 x = keys[j] + t.seed;
        for (U32 k = 0; k < 6; ++k) {
            const U64 h = mix(x);
            t.data[reduce(h, m)] |= U8(1U << (h & 7));
            x += GOLD;
        }
    }
}

inline U8 bloom_probe(const Filter& t, U64 key) noexcept {
    U64 x = key + t.seed;
    U32 found = 1;
    for (U32 k = 0; k < 6; ++k) {
        const U64 h = mix(x);
        found &= U32(t.data[reduce(h, t.span)] >> (h & 7));
        x += GOLD;
    }
    return U8(found);
}

inline U8 probe(U64 key, U64 seed, U32 span, U32 mask,
                const U8* a, const U8* b, const U8* c) noexcept {
    const U64 h = mix(key + seed);
    const U32 i = reduce(h, span);
    const U32 j = i ^ (U32(h >> 18) & mask);
    const U32 k = i ^ (U32(h) & mask);
    const U32 f = U32(h ^ (h >> 32));
    return U8(U8(f ^ a[i] ^ b[j] ^ c[k]) == 0);
}

void scalar_lookup(const Filter& t, const U64* __restrict__ keys, U32 q,
                   U8* __restrict__ answers) noexcept {
    const U64 seed = t.seed;
    const U32 span = t.span;
    const U32 len = t.length;
    const U32 mask = len - 1;
    const U8* const a = t.data;
    const U8* const b = a + len;
    const U8* const c = b + len;
    #pragma GCC unroll 4
    for (U32 i = 0; i < q; ++i) {
        answers[i] = probe(keys[i], seed, span, mask, a, b, c);
    }
}

constexpr U32 TILE = 1024;

#define SIMD2 __attribute__((target("avx2,bmi2,popcnt")))
#define SIMD5 __attribute__((target("avx2,avx512f,avx512dq,avx512bw,avx512vl,bmi2,popcnt")))

// Immutable lane permutations for compacting four consecutive requests.
struct Permutations {
    alignas(32) int lane[16][8];
    constexpr Permutations() : lane{} {
        for (unsigned m = 0; m < 16; ++m) {
            unsigned p = 0;
            for (unsigned j = 0; j < 4; ++j) {
                if (m & (1U << j)) {
                    lane[m][p++] = int(2 * j);
                    lane[m][p++] = int(2 * j + 1);
                }
            }
        }
    }
};
constexpr Permutations permutations{};

// Deposit one answer at each run head and propagate it through the run.
SIMD2 inline U64 expand_bits(const U64* bits, U32 pos, U64 heads) noexcept {
    const U32 i = pos >> 6;
    const U128 window = U128(bits[i]) | (U128(bits[i + 1]) << 64);
    const U64 selected = _pdep_u64(U64(window >> (pos & 63)), heads);
    return ((heads - (selected << 1)) & ~heads) | selected;
}

SIMD2 inline void store32(U8* out, U32 bits) noexcept {
    const __m256i lane = _mm256_set_epi64x(
        0x0303030303030303LL, 0x0202020202020202LL,
        0x0101010101010101LL, 0x0000000000000000LL);
    const __m256i bit = _mm256_set1_epi64x(-9205322385119247871LL);
    const __m256i values = _mm256_shuffle_epi8(_mm256_set1_epi32(int(bits)), lane);
    const __m256i matches = _mm256_cmpeq_epi8(_mm256_and_si256(values, bit), bit);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out),
                        _mm256_sub_epi8(_mm256_setzero_si256(), matches));
}

SIMD2 void runs2(const Filter& t, const U64* keys, U8* answers) noexcept {
    alignas(64) U64 compact[TILE + 8];
    alignas(64) U8 result[TILE + 64];
    U64 heads[TILE / 64];
    U64 bits[TILE / 64 + 1];
    U32 count = 0;
    for (U32 base = 0; base < TILE; base += 64) {
        U64 h = 0;
        for (U32 j = 0; j < 64; j += 4) {
            const U64* p = keys + base + j;
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            const __m256i prev = j == 0
                ? _mm256_permute4x64_epi64(v, _MM_SHUFFLE(2, 1, 0, 0))
                : _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p - 1));
            const __m256i eq = _mm256_cmpeq_epi64(v, prev);
            const U32 m = (U32(_mm256_movemask_pd(_mm256_castsi256_pd(eq))) ^ 15U)
                        | U32(j == 0);
            h |= U64(m) << j;
            const __m256i perm = _mm256_load_si256(
                reinterpret_cast<const __m256i*>(permutations.lane[m]));
            const __m256i packed = _mm256_permutevar8x32_epi32(v, perm);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(compact + count), packed);
            count += U32(__builtin_popcount(m));
        }
        heads[base >> 6] = h;
    }
    scalar_lookup(t, compact, count, result);
    std::memset(result + count, 0, 64);
    for (U32 j = 0; j < count; j += 64) {
        const __m256i x = _mm256_load_si256(reinterpret_cast<const __m256i*>(result + j));
        const __m256i y = _mm256_load_si256(reinterpret_cast<const __m256i*>(result + j + 32));
        const U32 lo = U32(_mm256_movemask_epi8(_mm256_slli_epi16(x, 7)));
        const U32 hi = U32(_mm256_movemask_epi8(_mm256_slli_epi16(y, 7)));
        bits[j >> 6] = U64(lo) | (U64(hi) << 32);
    }
    bits[(count + 63) >> 6] = 0;
    U32 pos = 0;
    for (U32 j = 0; j < TILE; j += 64) {
        const U64 h = heads[j >> 6];
        const U64 z = expand_bits(bits, pos, h);
        store32(answers + j, U32(z));
        store32(answers + j + 32, U32(z >> 32));
        pos += U32(__builtin_popcountll(h));
    }
}

SIMD2 void lookup2(const Filter& t, const U64* keys, U32 q, U8* answers) noexcept {
    while (q >= TILE) {
        U32 repeats = 0;
        for (U32 j = 0; j < TILE; j += 128) {
            const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(keys + j));
            const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(keys + j + 1));
            const __m256i e = _mm256_cmpeq_epi64(a, b);
            repeats += U32(__builtin_popcount(U32(_mm256_movemask_pd(_mm256_castsi256_pd(e)))));
        }
        if (repeats >= 14) runs2(t, keys, answers);
        else scalar_lookup(t, keys, TILE, answers);
        keys += TILE;
        answers += TILE;
        q -= TILE;
    }
    scalar_lookup(t, keys, q, answers);
}

struct Wide {
    __m512i seed;
    __m512i span;
    __m512i mask;
    __m512i even;
    __m512i odd;
    const U8* a;
    const U8* b;
    const U8* c;
};

SIMD5 inline __m512i hash8(__m512i x, __m512i seed) noexcept {
    x = _mm512_add_epi64(x, seed);
    x = _mm512_xor_si512(x, _mm512_srli_epi64(x, 33));
    x = _mm512_mullo_epi64(x, _mm512_set1_epi64(static_cast<long long>(M1)));
    x = _mm512_xor_si512(x, _mm512_srli_epi64(x, 33));
    x = _mm512_mullo_epi64(x, _mm512_set1_epi64(static_cast<long long>(M2)));
    return _mm512_xor_si512(x, _mm512_srli_epi64(x, 33));
}

// The high dword of this intermediate is exactly floor(h * span / 2^64).
SIMD5 inline __m512i product8(__m512i h, __m512i span) noexcept {
    const __m512i lo = _mm512_mul_epu32(h, span);
    const __m512i hi = _mm512_mul_epu32(_mm512_srli_epi64(h, 32), span);
    return _mm512_add_epi64(hi, _mm512_srli_epi64(lo, 32));
}

SIMD5 inline U32 probe16(const Wide& w, const U64* keys) noexcept {
    const __m512i x = hash8(_mm512_loadu_si512(keys), w.seed);
    const __m512i y = hash8(_mm512_loadu_si512(keys + 8), w.seed);
    const __m512i px = product8(x, w.span);
    const __m512i py = product8(y, w.span);
    const __m512i i = _mm512_permutex2var_epi32(px, w.odd, py);
    const __m512i lo = _mm512_permutex2var_epi32(x, w.even, y);
    const __m512i hi = _mm512_permutex2var_epi32(x, w.odd, y);
    const __m512i j = _mm512_ternarylogic_epi32(_mm512_srli_epi32(lo, 18), w.mask, i, 0x6a);
    const __m512i k = _mm512_ternarylogic_epi32(lo, w.mask, i, 0x6a);
    // Byte-scaled unaligned gathers use only the low byte of each lane.
    // The retained array provides three additional readable bytes.
    const __m512i a = _mm512_i32gather_epi32(i, w.a, 1);
    const __m512i b = _mm512_i32gather_epi32(j, w.b, 1);
    const __m512i c = _mm512_i32gather_epi32(k, w.c, 1);
    const __m512i f = _mm512_ternarylogic_epi32(lo, hi, a, 0x96);
    const __m512i r = _mm512_ternarylogic_epi32(f, b, c, 0x96);
    return U32(_mm512_testn_epi32_mask(r, _mm512_set1_epi32(255)));
}

SIMD5 void runs5(const Wide& w, const U64* keys, U8* answers) noexcept {
    alignas(64) U64 compact[TILE + 64];
    U64 heads[TILE / 64];
    U64 bits[TILE / 64 + 1];
    U32 count = 0;
    for (U32 base = 0; base < TILE; base += 64) {
        U64 h = 0;
        __m512i prev = _mm512_setzero_si512();
        for (U32 j = 0; j < 64; j += 8) {
            const __m512i v = _mm512_loadu_si512(keys + base + j);
            const __m512i before = _mm512_alignr_epi64(v, prev, 7);
            const U32 m = U32(_mm512_cmpneq_epi64_mask(v, before)) | U32(j == 0);
            h |= U64(m) << j;
            const __m512i packed = _mm512_maskz_compress_epi64(__mmask8(m), v);
            _mm512_storeu_si512(compact + count, packed);
            count += U32(__builtin_popcount(m));
            prev = v;
        }
        heads[base >> 6] = h;
    }
    std::memset(compact + count, 0, 64 * sizeof(U64));
    for (U32 j = 0; j < count; j += 64) {
        const U64 a = probe16(w, compact + j);
        const U64 b = probe16(w, compact + j + 16);
        const U64 c = probe16(w, compact + j + 32);
        const U64 d = probe16(w, compact + j + 48);
        bits[j >> 6] = a | (b << 16) | (c << 32) | (d << 48);
    }
    bits[(count + 63) >> 6] = 0;
    U32 pos = 0;
    for (U32 j = 0; j < TILE; j += 64) {
        const U64 h = heads[j >> 6];
        const U64 z = expand_bits(bits, pos, h);
        _mm512_storeu_si512(answers + j, _mm512_maskz_set1_epi8(__mmask64(z), 1));
        pos += U32(__builtin_popcountll(h));
    }
}

SIMD5 void lookup5(const Filter& t, const U64* keys, U32 q, U8* answers) noexcept {
    const Wide w = {
        _mm512_set1_epi64(static_cast<long long>(t.seed)),
        _mm512_set1_epi64(t.span),
        _mm512_set1_epi32(int(t.length - 1)),
        _mm512_set_epi32(30,28,26,24,22,20,18,16,14,12,10,8,6,4,2,0),
        _mm512_set_epi32(31,29,27,25,23,21,19,17,15,13,11,9,7,5,3,1),
        t.data, t.data + t.length, t.data + 2 * t.length
    };
    while (q >= TILE) {
        U32 repeats = 0;
        for (U32 i = 0; i < TILE; i += 256) {
            const __m512i a = _mm512_loadu_si512(keys + i);
            const __m512i b = _mm512_loadu_si512(keys + i + 1);
            repeats += U32(__builtin_popcount(U32(_mm512_cmpeq_epi64_mask(a, b))));
        }
        if (repeats >= 11) {
            runs5(w, keys, answers);
        } else {
            for (U32 j = 0; j < TILE; j += 16) {
                const __mmask16 m = __mmask16(probe16(w, keys + j));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(answers + j),
                                 _mm_maskz_set1_epi8(m, 1));
            }
        }
        keys += TILE;
        answers += TILE;
        q -= TILE;
    }
    while (q >= 16) {
        const __mmask16 m = __mmask16(probe16(w, keys));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(answers), _mm_maskz_set1_epi8(m, 1));
        keys += 16;
        answers += 16;
        q -= 16;
    }
    scalar_lookup(t, keys, q, answers);
}

#undef SIMD2
#undef SIMD5
} // namespace

extern "C" const void* build(const std::uint64_t* keys, std::uint32_t n,
                             Retain retain, void* context) noexcept {
    if (n < 2 || n > 4194304U) return nullptr;
    const double ln = std::log(double(n));
    const int exponent = int(std::floor(ln / std::log(3.33) + 2.25));
    if (exponent < 0 || exponent > 14) return nullptr;
    U32 len = U32(1) << exponent;
    const double factor = std::max(1.125, 0.875 + 0.25 * std::log(1000000.0) / ln);
    const U64 capacity = U64(std::round(double(n) * factor));
    while (len > 256 && (capacity + len - 1) / len < 34) len >>= 1;
    const U64 segments = std::max<U64>(3, (capacity + len - 1) / len);
    const U64 total = segments * len;
    if (total > IM || total + 3 + sizeof(Filter) > 4096 + U64(16) * n) return nullptr;
    const U32 m = U32(total);
    const U32 span = m - 2 * len;

    U32 bits = 0;
    while (bits < 8 && total > (U64(65536) << bits)) ++bits;
    const U32 blocks = 1U << bits;
    const U32 average = (n + blocks - 1) >> bits;
    const U32 pitch = bits == 0 ? n : average + average / 8 + 64;
    const std::size_t words = std::size_t(m) + std::size_t(blocks) * pitch;

    // All workspace sizes are bounded by the checked domain and the
    // 24-bit vertex limit. Large allocations are operation-local.
    U64 small_work[3072];
    U32 small_stack[2049];
    std::unique_ptr<U64[]> large_work;
    std::unique_ptr<U32[]> large_stack;
    U64* work = small_work;
    U32* stack = small_stack;
    if (words > 3072 || m > 2048) {
        large_work.reset(new (std::nothrow) U64[words]);
        large_stack.reset(new (std::nothrow) U32[std::size_t(m) + 1]);
        if (!large_work || !large_stack) return nullptr;
        work = large_work.get();
        stack = large_stack.get();
    }

    void* root = retain(context, sizeof(Filter), alignof(Filter));
    if (!root) return nullptr;
    void* storage = retain(context, total + 3, 1);
    if (!storage) return nullptr;
    U8* const data = ::new (storage) U8[std::size_t(m) + 3];
    std::memset(data, 0, std::size_t(m) + 3);
    Filter* const t = ::new (root) Filter{0, data, len, span};
    if (!construct(*t, keys, n, m, work, stack, bits, pitch)) {
        bloom_build(*t, keys, n, m);
    }
    return t;
}

extern "C" void lookup(const void* filter, const std::uint64_t* queries,
                       std::uint32_t q, std::uint8_t* answers) noexcept {
    if (q == 0) return;
    const Filter& t = *static_cast<const Filter*>(filter);
    if (t.length == 0) {
        for (U32 i = 0; i < q; ++i) answers[i] = bloom_probe(t, queries[i]);
        return;
    }
    if (q >= 64 && __builtin_cpu_supports("avx2") &&
        __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("popcnt")) {
        if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq") &&
            __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl")) {
            lookup5(t, queries, q, answers);
            return;
        }
        if (q >= TILE) {
            lookup2(t, queries, q, answers);
            return;
        }
    }
    scalar_lookup(t, queries, q, answers);
}
