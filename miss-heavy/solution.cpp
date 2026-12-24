#include "api.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <immintrin.h>
#include <new>

namespace {

struct Filter {
    uint64_t seed;
    const void* data;
    uint32_t span;
    uint32_t segment;
};

struct History {
    uint32_t first;
    uint32_t second;
    uint32_t taggedPivot;
};

constexpr uint32_t indexMask = (1u << 22) - 1;
constexpr uint64_t multiplierA = 0xff51afd7ed558ccdULL;
constexpr uint64_t multiplierB = 0xc4ceb9fe1a85ec53ULL;

inline uint64_t mix(uint64_t value) noexcept {
    value ^= value >> 33;
    value *= multiplierA;
    value ^= value >> 33;
    value *= multiplierB;
    return value ^ (value >> 33);
}

inline uint64_t nextSeed(uint64_t& counter) noexcept {
    uint64_t value = (counter += 0x9e3779b97f4a7c15ULL);
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

inline uint32_t reduce(uint64_t hash, uint32_t span) noexcept {
    return static_cast<uint32_t>((static_cast<__uint128_t>(hash) * span) >> 64);
}

inline uint64_t encode(uint32_t first, uint32_t second, uint64_t common) noexcept {
    return (uint64_t(first) << 42) | (uint64_t(second) << 16) | common;
}

struct Graph {
    uint64_t* nodes;
    uint32_t span;
    uint32_t segment;
    uint32_t mask;
    uint64_t overflow;

    __attribute__((always_inline)) inline void insert(uint64_t hash) noexcept {
        const uint32_t base = reduce(hash, span);
        const uint32_t middle = (base ^ ((uint32_t(hash) >> 18) & mask)) + segment;
        const uint32_t last = (base ^ (uint32_t(hash) & mask)) + 2 * segment;
        const uint64_t common = ((hash ^ (hash >> 32)) & 255) * 256 + 1;
        const uint64_t sumBase = nodes[base] + encode(middle, last, common);
        const uint64_t sumMiddle = nodes[middle] + encode(last, base, common);
        const uint64_t sumLast = nodes[last] + encode(base, middle, common);
        nodes[base] = sumBase;
        nodes[middle] = sumMiddle;
        nodes[last] = sumLast;
        overflow |= sumBase | sumMiddle | sumLast;
    }
};

void populate(Graph& graph, const uint64_t* keys, uint32_t count,
              uint64_t seed, unsigned char* work) noexcept {
    if (count < 32768) {
        for (uint32_t pos = 0; pos < count; ++pos)
            graph.insert(mix(keys[pos] + seed));
        return;
    }

    const uint32_t bits = 31u - uint32_t(__builtin_clz(count)) - 13u;
    const uint32_t blocks = 1u << bits;
    const uint32_t stride = (((count >> bits) * 5u) >> 2) | 8u;
    uint32_t used[256];
    std::memset(used, 0, size_t(blocks) * sizeof(uint32_t));
    uint64_t* bins = ::new (work) uint64_t[size_t(blocks) * stride];
    for (uint32_t pos = 0; pos < count; ++pos) {
        const uint64_t hash = mix(keys[pos] + seed);
        const uint32_t block = uint32_t(hash >> (64 - bits));
        const uint32_t offset = used[block];
        if (__builtin_expect(offset < stride, 1)) {
            bins[size_t(block) * stride + offset] = hash;
            used[block] = offset + 1;
        } else {
            graph.insert(hash);
        }
    }
    for (uint32_t block = 0; block < blocks; ++block) {
        const uint64_t* begin = bins + size_t(block) * stride;
        const uint32_t limit = used[block];
        for (uint32_t pos = 0; pos < limit; ++pos)
            graph.insert(begin[pos]);
    }
}

bool peel(uint64_t* __restrict__ nodes, uint32_t capacity,
          uint32_t* __restrict__ pending, History* __restrict__ history,
          uint32_t count) noexcept {
    pending[0] = capacity;
    int depth = 0;
    for (uint32_t pos = 0; pos < capacity; ++pos) {
        pending[depth + 1] = pos;
        depth += uint8_t(nodes[pos]) == 1;
    }

    uint32_t written = 0;
    uint32_t pivot = pending[depth--];
    while (pivot != capacity) {
        const uint64_t word = nodes[pivot];
        if (__builtin_expect(word == 0, 0)) {
            pivot = pending[depth--];
            continue;
        }
        const uint32_t first = uint32_t(word >> 42);
        const uint32_t second = uint32_t(word >> 16) & indexMask;
        const uint64_t common = uint16_t(word);
        const uint64_t sumFirst = nodes[first] - encode(second, pivot, common);
        const uint64_t sumSecond = nodes[second] - encode(pivot, first, common);
        nodes[first] = sumFirst;
        nodes[second] = sumSecond;
        history[written++] = {first, second, pivot | ((uint32_t(word) & 0xff00u) << 16)};

        const bool readyFirst = uint8_t(sumFirst) == 1;
        const bool readySecond = uint8_t(sumSecond) == 1;
        const uint32_t backup = pending[depth];
        pending[depth + 1] = first;
        const uint32_t next = readyFirst ? first : backup;
        pivot = readySecond ? second : next;
        depth += int(readyFirst) + int(readySecond) - 1;
    }
    return written == count;
}

void assign(uint8_t* __restrict__ table, const History* __restrict__ history,
            uint32_t count) noexcept {
    while (count != 0) {
        const History record = history[--count];
        table[record.taggedPivot & indexMask] = uint8_t(
            (record.taggedPivot >> 24) ^ table[record.first] ^ table[record.second]);
    }
}

void exact(Filter* filter, const uint64_t* keys, uint32_t count,
           void* context, Retain retain) noexcept {
    void* memory = retain(context, uint64_t(count) * sizeof(uint64_t), 8);
    uint64_t* values = ::new (memory) uint64_t[count];
    std::memcpy(values, keys, size_t(count) * sizeof(uint64_t));
    std::sort(values, values + count);
    filter->seed = 0;
    filter->data = values;
    filter->span = count;
    filter->segment = 0;
}

inline uint8_t contains(uint64_t key, uint64_t seed, uint32_t span,
                        uint32_t mask, const uint8_t* base,
                        const uint8_t* middle, const uint8_t* last) noexcept {
    const uint64_t hash = mix(key + seed);
    const uint32_t origin = reduce(hash, span);
    const uint32_t low = uint32_t(hash);
    const uint32_t second = origin ^ ((low >> 18) & mask);
    const uint32_t third = origin ^ (low & mask);
    const uint32_t tag = low ^ uint32_t(hash >> 32);
    return uint8_t(tag ^ base[origin] ^ middle[second] ^ last[third]) == 0;
}

#define TARGET_AVX2 __attribute__((target("avx2")))
#define TARGET_AVX512 __attribute__((target("avx512f,avx512dq")))

TARGET_AVX2 __attribute__((always_inline)) inline __m256i multiply256(
        __m256i value, uint64_t constant) noexcept {
    const __m256i direct = _mm256_set1_epi64x(static_cast<long long>(constant));
    const __m256i swapped = _mm256_set1_epi64x(
        static_cast<long long>((constant << 32) | (constant >> 32)));
    const __m256i cross = _mm256_mullo_epi32(value, swapped);
    const __m256i high = _mm256_add_epi32(cross, _mm256_srli_epi64(cross, 32));
    return _mm256_add_epi64(_mm256_mul_epu32(value, direct),
                            _mm256_slli_epi64(high, 32));
}

TARGET_AVX2 __attribute__((always_inline)) inline __m256i mix256(
        __m256i value, __m256i seed) noexcept {
    value = _mm256_add_epi64(value, seed);
    value = _mm256_xor_si256(value, _mm256_srli_epi64(value, 33));
    value = multiply256(value, multiplierA);
    value = _mm256_xor_si256(value, _mm256_srli_epi64(value, 33));
    value = multiply256(value, multiplierB);
    return _mm256_xor_si256(value, _mm256_srli_epi64(value, 33));
}

TARGET_AVX2 __attribute__((always_inline)) inline __m256i scaled256(
        __m256i hash, __m256i span) noexcept {
    const __m256i lower = _mm256_mul_epu32(hash, span);
    const __m256i upper = _mm256_mul_epu32(_mm256_srli_epi64(hash, 32), span);
    return _mm256_add_epi64(upper, _mm256_srli_epi64(lower, 32));
}

template<int pattern>
TARGET_AVX2 __attribute__((always_inline)) inline __m256i shuffle256(
        __m256i left, __m256i right) noexcept {
    return _mm256_castps_si256(_mm256_shuffle_ps(
        _mm256_castsi256_ps(left), _mm256_castsi256_ps(right), pattern));
}

TARGET_AVX2 void lookup256(const Filter& filter,
                           const uint64_t* __restrict__ queries,
                           uint32_t count, uint8_t* __restrict__ answers) noexcept {
    const uint8_t* table = static_cast<const uint8_t*>(filter.data);
    const int* base = reinterpret_cast<const int*>(table);
    const int* middle = reinterpret_cast<const int*>(table + filter.segment);
    const int* last = reinterpret_cast<const int*>(table + 2 * filter.segment);
    const __m256i seed = _mm256_set1_epi64x(static_cast<long long>(filter.seed));
    const __m256i span = _mm256_set1_epi64x(filter.span);
    const __m256i mask = _mm256_set1_epi32(int(filter.segment - 1));
    const __m256i zero = _mm256_setzero_si256();
    const __m256i choose = _mm256_set1_epi32(0x0c080400);
    for (uint32_t pos = 0; pos < count; pos += 8) {
        const __m256i left = mix256(_mm256_loadu_si256(
            reinterpret_cast<const __m256i_u*>(queries + pos)), seed);
        const __m256i right = mix256(_mm256_loadu_si256(
            reinterpret_cast<const __m256i_u*>(queries + pos + 4)), seed);
        const __m256i low = shuffle256<0x88>(left, right);
        const __m256i upper = shuffle256<0xdd>(left, right);
        const __m256i origin = shuffle256<0xdd>(scaled256(left, span),
                                               scaled256(right, span));
        const __m256i second = _mm256_xor_si256(origin,
            _mm256_and_si256(mask, _mm256_srli_epi32(low, 18)));
        const __m256i third = _mm256_xor_si256(origin, _mm256_and_si256(mask, low));
        const __m256i valueBase = _mm256_i32gather_epi32(base, origin, 1);
        const __m256i valueMiddle = _mm256_i32gather_epi32(middle, second, 1);
        const __m256i valueLast = _mm256_i32gather_epi32(last, third, 1);
        const __m256i tag = _mm256_xor_si256(low, upper);
        const __m256i result = _mm256_xor_si256(
            _mm256_xor_si256(valueBase, valueMiddle),
            _mm256_xor_si256(valueLast, tag));
        const __m256i binary = _mm256_sub_epi8(zero, _mm256_cmpeq_epi8(result, zero));
        const __m256i packed = _mm256_shuffle_epi8(binary, choose);
        const __m128i ordered = _mm_unpacklo_epi16(_mm256_castsi256_si128(packed),
                                                  _mm256_extracti128_si256(packed, 1));
        _mm_storel_epi64(reinterpret_cast<__m128i_u*>(answers + pos), ordered);
    }
}

TARGET_AVX512 __attribute__((always_inline)) inline __m512i mix512(
        __m512i value, __m512i seed) noexcept {
    value = _mm512_add_epi64(value, seed);
    value = _mm512_xor_si512(value, _mm512_srli_epi64(value, 33));
    value = _mm512_mullo_epi64(value,
        _mm512_set1_epi64(static_cast<long long>(multiplierA)));
    value = _mm512_xor_si512(value, _mm512_srli_epi64(value, 33));
    value = _mm512_mullo_epi64(value,
        _mm512_set1_epi64(static_cast<long long>(multiplierB)));
    return _mm512_xor_si512(value, _mm512_srli_epi64(value, 33));
}

TARGET_AVX512 __attribute__((always_inline)) inline __m512i scaled512(
        __m512i hash, __m512i span) noexcept {
    const __m512i lower = _mm512_mul_epu32(hash, span);
    const __m512i upper = _mm512_mul_epu32(_mm512_srli_epi64(hash, 32), span);
    return _mm512_add_epi64(upper, _mm512_srli_epi64(lower, 32));
}

TARGET_AVX512 void lookup512(const Filter& filter,
                             const uint64_t* __restrict__ queries,
                             uint32_t count, uint8_t* __restrict__ answers) noexcept {
    const uint8_t* base = static_cast<const uint8_t*>(filter.data);
    const uint8_t* middle = base + filter.segment;
    const uint8_t* last = middle + filter.segment;
    const __m512i seed = _mm512_set1_epi64(static_cast<long long>(filter.seed));
    const __m512i span = _mm512_set1_epi64(filter.span);
    const __m512i mask = _mm512_set1_epi32(int(filter.segment - 1));
    const __m512i even = _mm512_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14,
                                            16, 18, 20, 22, 24, 26, 28, 30);
    const __m512i odd = _mm512_add_epi32(even, _mm512_set1_epi32(1));
    const __m512i byteMask = _mm512_set1_epi32(255);
    for (uint32_t pos = 0; pos < count; pos += 16) {
        const __m512i left = mix512(_mm512_loadu_si512(queries + pos), seed);
        const __m512i right = mix512(_mm512_loadu_si512(queries + pos + 8), seed);
        const __m512i low = _mm512_permutex2var_epi32(left, even, right);
        const __m512i upper = _mm512_permutex2var_epi32(left, odd, right);
        const __m512i origin = _mm512_permutex2var_epi32(
            scaled512(left, span), odd, scaled512(right, span));
        const __m512i second = _mm512_xor_si512(origin,
            _mm512_and_si512(mask, _mm512_srli_epi32(low, 18)));
        const __m512i third = _mm512_xor_si512(origin, _mm512_and_si512(mask, low));
        const __m512i valueBase = _mm512_i32gather_epi32(origin, base, 1);
        const __m512i valueMiddle = _mm512_i32gather_epi32(second, middle, 1);
        const __m512i valueLast = _mm512_i32gather_epi32(third, last, 1);
        const __m512i combined = _mm512_ternarylogic_epi32(
            valueBase, valueMiddle, valueLast, 0x96);
        const __m512i result = _mm512_ternarylogic_epi32(combined, low, upper, 0x96);
        const __mmask16 matches = _mm512_testn_epi32_mask(result, byteMask);
        const __m512i binary = _mm512_maskz_set1_epi32(matches, 1);
        _mm_storeu_si128(reinterpret_cast<__m128i_u*>(answers + pos),
                         _mm512_cvtepi32_epi8(binary));
    }
}

#undef TARGET_AVX2
#undef TARGET_AVX512

}

extern "C" const void* build(const uint64_t* keys, uint32_t n,
                             void* context, Retain retain) noexcept {
    void* header = retain(context, sizeof(Filter), alignof(Filter));
    Filter* filter = ::new (header) Filter;
    if (n <= 4) {
        exact(filter, keys, n, context, retain);
        return filter;
    }

    const double logarithm = std::log(double(n));
    uint32_t segment = 1u << uint32_t(std::floor(logarithm / std::log(3.33) + 2.25));
    const double factor = std::max(1.125, 0.875 + 0.25 * std::log(1000000.0) / logarithm);
    const uint32_t target = uint32_t(std::round(double(n) * factor));
    while (segment > 256 && (target + segment - 1) / segment < 34)
        segment >>= 1;
    const uint32_t segments = std::max(3u, (target + segment - 1) / segment);
    const uint32_t capacity = segments * segment;
    const uint32_t span = capacity - 2 * segment;

    const size_t nodeBytes = size_t(capacity) * sizeof(uint64_t);
    const size_t workBytes = size_t(n) * sizeof(History);
    const size_t scratchBytes = nodeBytes + workBytes +
                                (size_t(capacity) + 1) * sizeof(uint32_t);
    alignas(64) unsigned char local[16384];
    unsigned char* scratch = scratchBytes <= sizeof(local)
        ? local : new (std::nothrow) unsigned char[scratchBytes];
    if (scratch == nullptr) {
        exact(filter, keys, n, context, retain);
        return filter;
    }

    uint64_t* nodes = ::new (scratch) uint64_t[capacity];
    unsigned char* work = scratch + nodeBytes;
    uint32_t* pending = ::new (work + workBytes) uint32_t[size_t(capacity) + 1];
    uint64_t counter = 0x726b2b9d438b9d4dULL;
    bool complete = false;
    for (uint32_t attempt = 0; attempt < 100; ++attempt) {
        const uint64_t seed = nextSeed(counter);
        std::memset(nodes, 0, nodeBytes);
        Graph graph{nodes, span, segment, segment - 1, 0};
        populate(graph, keys, n, seed, work);
        if (graph.overflow & 64u) continue;
        History* history = ::new (work) History[n];
        if (!peel(nodes, capacity, pending, history, n)) continue;

        void* backing = retain(context, uint64_t(capacity) + 4, 4);
        uint8_t* table = ::new (backing) uint8_t[size_t(capacity) + 4];
        std::memset(table, 0, size_t(capacity) + 4);
        assign(table, history, n);
        filter->seed = seed;
        filter->data = table;
        filter->span = span;
        filter->segment = segment;
        complete = true;
        break;
    }
    if (scratch != local) delete[] scratch;
    if (!complete) exact(filter, keys, n, context, retain);
    return filter;
}

extern "C" void lookup(const void* filter, const uint64_t* queries,
                       uint32_t q, uint8_t* answers) noexcept {
    if (q == 0) return;
    const Filter& state = *static_cast<const Filter*>(filter);
    const uint32_t segment = state.segment;
    if (segment == 0) {
        const uint64_t* values = static_cast<const uint64_t*>(state.data);
        const uint64_t* end = values + state.span;
        for (uint32_t pos = 0; pos < q; ++pos)
            answers[pos] = uint8_t(std::binary_search(values, end, queries[pos]));
        return;
    }

    uint32_t pos = 0;
    if (q >= 16 && __builtin_cpu_supports("avx512f") &&
                   __builtin_cpu_supports("avx512dq")) {
        pos = q & ~15u;
        lookup512(state, queries, pos, answers);
    } else if (q >= 8 && __builtin_cpu_supports("avx2")) {
        pos = q & ~7u;
        lookup256(state, queries, pos, answers);
    }

    const uint8_t* base = static_cast<const uint8_t*>(state.data);
    const uint8_t* middle = base + segment;
    const uint8_t* last = middle + segment;
    const uint64_t seed = state.seed;
    const uint32_t span = state.span;
    const uint32_t mask = segment - 1;
    for (; pos + 4 <= q; pos += 4) {
        const uint8_t first = contains(queries[pos], seed, span, mask, base, middle, last);
        const uint8_t second = contains(queries[pos + 1], seed, span, mask, base, middle, last);
        const uint8_t third = contains(queries[pos + 2], seed, span, mask, base, middle, last);
        const uint8_t fourth = contains(queries[pos + 3], seed, span, mask, base, middle, last);
        answers[pos] = first;
        answers[pos + 1] = second;
        answers[pos + 2] = third;
        answers[pos + 3] = fourth;
    }
    for (; pos < q; ++pos)
        answers[pos] = contains(queries[pos], seed, span, mask, base, middle, last);
}
