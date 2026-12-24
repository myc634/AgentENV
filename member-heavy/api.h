#ifndef STATIC_MEMBERSHIP_API_H
#define STATIC_MEMBERSHIP_API_H

#include <cstdint>

// One fresh caller-owned arena per build. Capacity is 4096 + 16*n bytes.
// The base is 64-byte aligned. The logical cursor starts at zero.
// Positive sizes and power-of-two alignments in [1,64] are accepted if
// round_up(cursor, alignment) + bytes fits. Failure leaves cursor unchanged.
// Successful requests are uninitialized and live until bulk reclamation.
using Retain = void* (*)(void* context, std::uint64_t bytes,
                         std::uint64_t alignment) noexcept;

// 2 <= n <= 4194304. Keys are distinct, in arbitrary order.
// Return the first retained allocation address, or nullptr on failure.
// All persistent state belongs to the arena. Release temporaries on return.
extern "C" const void* build(const std::uint64_t* keys, std::uint32_t n,
                             Retain retain, void* context) noexcept;

// 0 <= q <= 16777216. A live filter is immutable.
// Write exactly q bytes in order, each 0 or 1. Members always give 1.
// The same key has a fixed answer for this filter. For q == 0 the array
// pointers may be null. All nonempty arrays are naturally aligned and
// disjoint from one another and from the arena. Inputs are read-only.
extern "C" void lookup(const void* filter, const std::uint64_t* queries,
                       std::uint32_t q, std::uint8_t* answers) noexcept;

#endif
