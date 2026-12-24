#ifndef STATIC_MEMBERSHIP_API_H
#define STATIC_MEMBERSHIP_API_H

#include <stdint.h>

// An opaque caller context accompanies each callback invocation.
// The fresh 64-byte-aligned arena has 8*n + 4096 bytes.
// Positive requests with power-of-two alignment in [1,64] use
// aligned bump allocation. Failure returns nullptr without advancing.
// Successful allocations are uninitialized and remain live together.
using Retain = void* (*)(void* context, uint64_t bytes,
                         uint32_t alignment) noexcept;

// 2 <= n <= 2097152. Keys are distinct and read-only.
// Return the first retained allocation. Null indicates failure.
// All surviving state must be retained. Release temporary storage.
extern "C" const void* build(const uint64_t* keys, uint32_t n,
                             void* context, Retain retain) noexcept;

// 0 <= q <= 4194304. The filter and queries are read-only.
// Write one binary byte per occurrence. Every member requires 1.
// For q == 0, queries and answers may be null.
// Caller array ranges and retained storage are disjoint.
extern "C" void lookup(const void* filter, const uint64_t* queries,
                       uint32_t q, uint8_t* answers) noexcept;

#endif
