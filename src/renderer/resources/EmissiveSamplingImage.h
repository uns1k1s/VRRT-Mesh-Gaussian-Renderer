#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

// A small linear-RGB importance guide. It never replaces the actual emitter
// texture in shading, and an estimated zero must not remove sampling support.
struct EmissiveSamplingImage
{
    uint32_t width = 0, height = 0;
    uint32_t sourceWidth = 0, sourceHeight = 0;
    // Summed occupancy of 4x4 source texel blocks; mip zero, linear/wrap sampling.
    std::vector<uint32_t> occupancy;
    bool DarkBounds(std::array<float, 2> a, std::array<float, 2> b, std::array<float, 2> c) const
    {
        if (occupancy.empty())
            return false;
        const uint32_t sizes[] = {sourceWidth, sourceHeight};
        uint32_t ranges[2][2][2]{}, counts[2]{};
        for (unsigned axis = 0; axis < 2; ++axis)
        {
            const double n = sizes[axis];
            for (float v : {a[axis], b[axis], c[axis]})
                if (!std::isfinite(v) || std::abs(v) * n > 1048576)
                    return false;
            const int lo = int(std::floor((std::min)({a[axis], b[axis], c[axis]}) * n - .5)) - 1;
            const int hi = int(std::floor((std::max)({a[axis], b[axis], c[axis]}) * n - .5)) + 2;
            const int size = int(sizes[axis]);
            auto add = [&](int first, int last)
            {
                auto &range = ranges[axis][counts[axis]++];
                range[0] = uint32_t(first) / 4;
                range[1] = uint32_t(last) / 4 + 1;
            };
            if (hi - lo + 1 >= size)
                add(0, size - 1);
            else
            {
                int x = (lo % size + size) % size, y = (hi % size + size) % size;
                if (x <= y)
                    add(x, y);
                else
                {
                    add(x, size - 1);
                    add(0, y);
                }
            }
        }
        const size_t stride = (sourceWidth + 3) / 4 + 1;
        for (unsigned j = 0; j < counts[1]; ++j)
            for (unsigned i = 0; i < counts[0]; ++i)
            {
                auto x = ranges[0][i], y = ranges[1][j];
                if (occupancy[y[1] * stride + x[1]] - occupancy[y[0] * stride + x[1]] !=
                    occupancy[y[1] * stride + x[0]] - occupancy[y[0] * stride + x[0]])
                    return false;
            }
        return true;
    }
    std::vector<std::array<float, 3>> rgb;
    static EmissiveSamplingImage Build(std::span<const uint8_t> rgba, uint32_t w, uint32_t h)
    {
        if (!w || !h || rgba.size() != uint64_t(w) * h * 4)
            throw std::invalid_argument("Emissive importance image extent");
        EmissiveSamplingImage out;
        out.width = (std::min)(w, 32u);
        out.height = (std::min)(h, 32u);
        const auto size = size_t(out.width) * out.height;
        out.sourceWidth = w;
        out.sourceHeight = h;
        const size_t stride = (w + 3) / 4 + 1, rows = (h + 3) / 4 + 1;
        out.occupancy.assign(stride * rows, 0);
        std::vector<std::array<double, 3>> sums(size);
        std::vector<uint32_t> counts(size);
        std::array<float, 256> decode{};
        for (uint32_t i = 0; i < 256; ++i)
        {
            float x = i / 255.f;
            decode[i] = x <= .04045f ? x / 12.92f : std::pow((x + .055f) / 1.055f, 2.4f);
        }
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                const size_t cell = size_t(uint64_t(y) * out.height / h) * out.width + uint64_t(x) * out.width / w;
                for (uint32_t c = 0; c < 3; ++c)
                    sums[cell][c] += decode[rgba[(size_t(y) * w + x) * 4 + c]];
                ++counts[cell];
                const size_t offset = (size_t(y) * w + x) * 4;
                if (rgba[offset] | rgba[offset + 1] | rgba[offset + 2])
                    out.occupancy[(y / 4 + 1) * stride + x / 4 + 1] = 1;
            }
        for (size_t y = 1; y < rows; ++y)
        {
            uint32_t sum = 0;
            for (size_t x = 1; x < stride; ++x)
            {
                sum += out.occupancy[y * stride + x];
                out.occupancy[y * stride + x] = sum + out.occupancy[(y - 1) * stride + x];
            }
        }
        out.rgb.resize(size);
        for (size_t i = 0; i < size; ++i)
            for (uint32_t c = 0; c < 3; ++c)
                out.rgb[i][c] = float(sums[i][c] / counts[i]);
        return out;
    }
    std::array<float, 3> Sample(float u, float v) const
    {
        if (!width || !height || !std::isfinite(u) || !std::isfinite(v))
            return {1, 1, 1};
        const float x = (u - std::floor(u)) * width - .5f, y = (v - std::floor(v)) * height - .5f;
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const float fx = x - ix, fy = y - iy;
        std::array<float, 3> value{};
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i)
            {
                const auto &color =
                    rgb[size_t((iy + j + int(height)) % int(height)) * width + (ix + i + int(width)) % int(width)];
                const float weight = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                for (uint32_t c = 0; c < 3; ++c)
                    value[c] += color[c] * weight;
            }
        return value;
    }
    uint32_t TriangleCellCdf(const std::array<float, 2> &a, const std::array<float, 2> &b,
                             const std::array<float, 2> &c, const std::array<float, 3> &emission) const
    {
        std::array<double, 4> mass{};
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x)
            {
                float s = std::sqrt((x + .5f) / 8), v = (y + .5f) / 8, b1 = s * (1 - v), b2 = s * v;
                auto rgb = Sample(a[0] * (1 - s) + b[0] * b1 + c[0] * b2, a[1] * (1 - s) + b[1] * b1 + c[1] * b2);
                mass[(x / 4) + 2 * (y / 4)] +=
                    .2126 * emission[0] * rgb[0] + .7152 * emission[1] * rgb[1] + .0722 * emission[2] * rgb[2];
            }
        double sum = mass[0] + mass[1] + mass[2] + mass[3];
        if (!(sum > 0) ||
            *std::max_element(mass.begin(), mass.end()) - *std::min_element(mass.begin(), mass.end()) < sum * .015)
            return 0;
        uint32_t packed = 0;
        double cumulative = 0;
        for (unsigned i = 0; i < 3; ++i)
        {
            cumulative += .2 / 4 + .8 * mass[i] / sum;
            packed |= uint32_t(std::lround(255 * cumulative)) << (8 * i);
        }
        return packed;
    }
    std::array<float, 3> TriangleAverage(const std::array<float, 2> &a, const std::array<float, 2> &b,
                                         const std::array<float, 2> &c) const
    {
        std::array<float, 3> average{};
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 4; ++x)
            {
                const float s = std::sqrt((x + .5f) / 4), v = (y + .5f) / 4, b1 = s * (1 - v), b2 = s * v;
                const auto color = Sample(a[0] * (1 - b1 - b2) + b[0] * b1 + c[0] * b2,
                                          a[1] * (1 - b1 - b2) + b[1] * b1 + c[1] * b2);
                for (uint32_t k = 0; k < 3; ++k)
                    average[k] += color[k] / 16;
            }
        return average;
    }
};
