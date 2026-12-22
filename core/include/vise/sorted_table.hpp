#pragma once

// Sorted game tables: arrays of fixed-size records with a u32 key at +0,
// ascending, each key once. Pure helpers (no game calls) for native_items.cpp.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace vise::core::sorted_table {

inline uint32_t key_at(const uint8_t* records, uint32_t index, std::size_t stride) noexcept
{
    uint32_t key = 0u;
    std::memcpy(&key, records + static_cast<std::size_t>(index) * stride, sizeof(key));
    return key;
}

// First index whose key is not below `key`.
inline uint32_t lower(const uint8_t* records, uint32_t count, std::size_t stride, uint32_t key) noexcept
{
    uint32_t lo = 0u;
    uint32_t hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (key_at(records, mid, stride) < key)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

// Records in the merge of `old_records` with the sorted `added` records.
inline uint32_t merged_count(const uint8_t* old_records, uint32_t old_count, const uint8_t* added,
                             uint32_t added_count, std::size_t stride) noexcept
{
    uint32_t count = old_count;
    for (uint32_t i = 0u; i < added_count; ++i) {
        const uint32_t key = key_at(added, i, stride);
        const uint32_t pos = lower(old_records, old_count, stride, key);
        if (pos == old_count || key_at(old_records, pos, stride) != key)
            ++count;
    }
    return count;
}

// Writes the merge to `out` (room for merged_count() records). A record in
// `added` replaces the old one with its key. Returns the records written.
inline uint32_t merge(const uint8_t* old_records, uint32_t old_count, const uint8_t* added,
                      uint32_t added_count, std::size_t stride, uint8_t* out) noexcept
{
    uint32_t from = 0u;
    uint32_t written = 0u;
    const auto copy = [&](const uint8_t* records, uint32_t first, uint32_t count) {
        if (count != 0u)
            std::memcpy(out + static_cast<std::size_t>(written) * stride,
                        records + static_cast<std::size_t>(first) * stride,
                        static_cast<std::size_t>(count) * stride);
        written += count;
    };
    for (uint32_t i = 0u; i < added_count; ++i) {
        const uint32_t key = key_at(added, i, stride);
        const uint32_t pos = lower(old_records, old_count, stride, key);
        copy(old_records, from, pos - from);
        copy(added, i, 1u);
        from = pos < old_count && key_at(old_records, pos, stride) == key ? pos + 1u : pos;
    }
    copy(old_records, from, old_count - from);
    return written;
}

} // namespace vise::core::sorted_table
