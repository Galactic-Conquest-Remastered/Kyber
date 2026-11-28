// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Guarded reads and writes of game memory that may be unmapped, freed, or not accessible.

#pragma once

#include <cstddef>

namespace Kyber
{
// Copies size bytes from ptr into out; false (and no crash) when any byte is not readable.
bool SafeReadMemory(const void* ptr, void* out, size_t size);

// Copies size bytes from src to dst; false (and no crash) when any byte is not writable. Keep size to one aligned
// field: a fault part-way through a larger copy leaves the bytes before it written.
bool SafeWriteMemory(void* dst, const void* src, size_t size);
} // namespace Kyber
