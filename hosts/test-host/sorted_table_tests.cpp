#include <vise/sorted_table.hpp>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

using namespace vise::core;

int failures = 0;

void check(bool ok, const char* what)
{
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

// Records of `stride` bytes: the key, then `tag` in every other byte.
using Records = std::map<uint32_t, uint32_t>;

std::vector<uint8_t> pack(const Records& records, std::size_t stride)
{
    std::vector<uint8_t> out(records.size() * stride);
    std::size_t at = 0u;
    for (const auto& [key, tag] : records) {
        std::memset(out.data() + at, static_cast<int>(tag), stride);
        std::memcpy(out.data() + at, &key, sizeof(key));
        at += stride;
    }
    return out;
}

void check_merge(const Records& old_records, const Records& added, std::size_t stride, const char* what)
{
    Records expected = old_records;
    for (const auto& [key, tag] : added)
        expected[key] = tag;
    const auto a = pack(old_records, stride);
    const auto b = pack(added, stride);
    const auto want = pack(expected, stride);
    const auto na = static_cast<uint32_t>(old_records.size());
    const auto nb = static_cast<uint32_t>(added.size());
    const uint32_t count = sorted_table::merged_count(a.data(), na, b.data(), nb, stride);
    check(count == expected.size(), what);
    if (count != expected.size())
        return;
    // guard bytes after the room merged_count() asked for
    std::vector<uint8_t> out(static_cast<std::size_t>(count) * stride + 16u, uint8_t{0xEE});
    check(sorted_table::merge(a.data(), na, b.data(), nb, stride, out.data()) == count, what);
    check(want.empty() || std::memcmp(out.data(), want.data(), want.size()) == 0, what);
    for (std::size_t i = want.size(); i < out.size(); ++i)
        check(out[i] == 0xEE, what);
}

} // namespace

int main()
{
    for (const std::size_t stride : {std::size_t{0x30u}, std::size_t{0x0Cu}}) {
        check_merge({}, {}, stride, "both empty");
        check_merge({}, {{5u, 1u}, {9u, 2u}}, stride, "into an empty table");
        check_merge({{5u, 1u}, {9u, 2u}}, {}, stride, "nothing added");
        check_merge({{5u, 1u}, {9u, 2u}}, {{1u, 3u}, {7u, 4u}, {0xFFFFFFFFu, 5u}}, stride, "start, middle, end");
        check_merge({{5u, 1u}, {9u, 2u}, {12u, 3u}}, {{5u, 4u}, {12u, 5u}}, stride, "replace first and last");
        check_merge({{5u, 1u}, {9u, 2u}}, {{4u, 3u}, {5u, 4u}, {6u, 5u}, {9u, 6u}}, stride, "insert and replace");

        Records big;
        Records batch;
        uint32_t x = 0x12345678u;
        for (int i = 0; i < 22400; ++i) {
            x = x * 1664525u + 1013904223u;
            big[x] = static_cast<uint32_t>(i) & 0xFFu;
            if (i % 200 == 0)
                batch[x] = 0xA5u; // replaced
            if (i % 200 == 1)
                batch[x ^ 0x00FF00FFu] = 0x5Au; // new
        }
        check_merge(big, batch, stride, "batch into a full-size table");
    }
    if (failures == 0)
        std::puts("sorted table tests passed");
    return failures == 0 ? 0 : 1;
}
