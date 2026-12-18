#pragma once
#include <cstdint>
#include <stdexcept>
#include <vector>

// For one uniform uint32 word, the GPU chooses column (word * count) >> 32.
// Compare that same word with the absolute split to select the column or its alternate.
struct LightAlias
{
    uint32_t split, alternate;
};
static_assert(sizeof(LightAlias) == 8);

struct LightAliasScratch
{
    std::vector<uint32_t> underfull, overfull;
};

template <class Entry>
void BuildLightAliases(std::vector<Entry> &entries, std::vector<uint64_t> &mass, LightAliasScratch &scratch)
{
    constexpr uint64_t words = uint64_t{1} << 32;
    const uint64_t count = entries.size();
    if (mass.size() != count || count >= words)
        throw std::invalid_argument("Invalid light alias table size");
    if (count == 0)
        return;

    // Integer columns can differ in width by one word when count is not a power of two.
    const auto start = [count](uint64_t i) { return ((i << 32) + count - 1) / count; };
    auto &underfull = scratch.underfull;
    auto &overfull = scratch.overfull;
    underfull.clear();
    overfull.clear();
    const auto classify = [&](uint32_t i)
    {
        const uint64_t width = start(uint64_t(i) + 1) - start(i);
        if (mass[i] < width)
            underfull.push_back(i);
        if (mass[i] > width)
            overfull.push_back(i);
    };
    for (uint32_t i = 0; i < count; ++i)
    {
        entries[i].alias = {0, i}; // Full columns always return themselves.
        classify(i);
    }
    while (!underfull.empty() && !overfull.empty())
    {
        const uint32_t a = underfull.back(), b = overfull.back();
        underfull.pop_back();
        overfull.pop_back();
        const uint64_t split = start(a) + mass[a];
        entries[a].alias = {uint32_t(split), b};
        mass[b] -= start(uint64_t(a) + 1) - split;
        classify(b);
    }
    if (!underfull.empty() || !overfull.empty())
        throw std::logic_error("Light proposal does not cover the 32-bit random domain");
}
