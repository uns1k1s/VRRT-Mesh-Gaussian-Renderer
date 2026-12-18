#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace RtgiEnvironment
{
struct CdfEntry
{
    uint64_t cdfEnd; // Exclusive upper bound in [0,2^32]; no 32-bit endpoint ambiguity.
    uint32_t texelIndex;
    float pmf;       // Actual quantized interval mass, not a pre-quantization score.
    float cellOmega; // Solid angle of this equirect cell.
};
static_assert(sizeof(CdfEntry) == 24);

struct SamplingData
{
    uint32_t width = 0, height = 0;
    std::vector<CdfEntry> entries; // One entry per nonzero quantized interval, in cell order.
    bool valid = false;
    bool black = false;
};

// Input is the current mip0 environment after the existing Sun-Split operation.
// score=max(0,luminance(rgb))*cellOmega; invalid input throws instead of silently clamping.
SamplingData BuildSamplingData(const float *rgba, uint32_t width, uint32_t height);

void DirectionToUv(const double direction[3], double &u, double &v);
void UvToDirection(double u, double v, double direction[3]);
double CellOmega(uint32_t x, uint32_t y, uint32_t width, uint32_t height);
double SolidAnglePdf(const SamplingData &data, const double direction[3]);

namespace
{
constexpr double kPi = 3.14159265358979323846264338327950288;
constexpr double kTwoPi = 6.28318530717958647692528676655900577;
constexpr double kCdfTotalAsDouble = 4294967296.0;
constexpr uint64_t kCdfTotal = uint64_t(1) << 32;

inline void RequireFiniteDirection(const double direction[3])
{
    if (direction == nullptr)
        throw std::invalid_argument("direction is null");
    if (!std::isfinite(direction[0]) || !std::isfinite(direction[1]) || !std::isfinite(direction[2]))
        throw std::invalid_argument("direction must be finite");
}

inline uint32_t UvToTexelCoordinate(double uv, uint32_t size)
{
    if (size == 0)
        throw std::invalid_argument("texel dimension is zero");
    const double scaled = uv * double(size);
    if (!std::isfinite(scaled))
        throw std::invalid_argument("UV coordinate is not finite");
    if (scaled <= 0.0)
        return 0;
    if (scaled >= double(size))
        return size - 1;
    return uint32_t(std::floor(scaled));
}

inline double CellOmegaForCell(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0)
        throw std::invalid_argument("cell omega requires positive width and height");
    if (x >= width || y >= height)
        throw std::out_of_range("cell coordinate is outside the environment");
    const double thetaCenter = (double(y) + 0.5) / double(height) * kPi;
    // Integrate sin(theta) over the row, using a product to avoid polar cancellation.
    const double omega =
        2.0 * std::sin(thetaCenter) * std::sin(kPi / (2.0 * double(height))) * (kTwoPi / double(width));
    if (!(omega > 0.0) || !std::isfinite(omega))
        throw std::runtime_error("cell omega is not finite and positive");
    return omega;
}
} // namespace

inline void DirectionToUv(const double direction[3], double &u, double &v)
{
    RequireFiniteDirection(direction);
    u = std::atan2(direction[2], direction[0]) / kTwoPi + 0.5;
    v = std::acos((std::max)(-1.0, (std::min)(1.0, direction[1]))) / kPi;
}

inline void UvToDirection(double u, double v, double direction[3])
{
    if (direction == nullptr)
        throw std::invalid_argument("direction is null");
    if (!std::isfinite(u) || !std::isfinite(v))
        throw std::invalid_argument("UV must be finite");
    const double theta = v * kPi;
    const double phi = (u - 0.5) * kTwoPi;
    if (!std::isfinite(theta) || !std::isfinite(phi))
        throw std::invalid_argument("UV maps to a non-finite angle");
    const double sinTheta = std::sin(theta);
    direction[0] = sinTheta * std::cos(phi);
    direction[1] = std::cos(theta);
    direction[2] = sinTheta * std::sin(phi);
}

inline double CellOmega(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    return CellOmegaForCell(x, y, width, height);
}

struct Sun
{
    std::array<double, 3> direction{}, energy{};
    double solidAngle = 0;
    size_t texels = 0;
    uint32_t firstRow = UINT32_MAX, lastRow = 0;
};

inline Sun ExtractSun(float *rgba, uint32_t width, uint32_t height)
{
    Sun sun;
    if (!rgba || !width || !height)
        return sun;
    auto luminance = [&](size_t i)
    {
        const float *rgb = rgba + 4 * i;
        return .2126 * rgb[0] + .7152 * rgb[1] + .0722 * rgb[2];
    };
    size_t peak = 0;
    for (size_t i = 1; i < size_t(width) * height; ++i)
        if (luminance(i) > luminance(peak))
            peak = i;
    const double threshold = (std::max)(100.0, .01 * luminance(peak));
    if (luminance(peak) <= threshold)
        return sun;
    // Find only the connected solar disc. Nearby clouds and other bright sources stay in the map.
    const auto neighbors = [&](size_t i, auto fn)
    {
        const uint32_t x = uint32_t(i % width), y = uint32_t(i / width);
        const size_t row = i - x;
        if (width > 1)
        {
            fn(row + (x ? x - 1 : width - 1));
            if (width > 2)
                fn(row + (x + 1 == width ? 0 : x + 1));
        }
        if (y > 0)
            fn(i - width);
        if (y + 1 < height)
            fn(i + width);
    };
    enum : uint8_t
    {
        Background,
        Disc,
        Frontier
    };
    std::vector<uint8_t> mask(size_t(width) * height, Background);
    std::vector<size_t> region;
    auto visit = [&](size_t i)
    {
        if (mask[i] != Background || luminance(i) <= threshold)
            return;
        mask[i] = Disc;
        region.push_back(i);
    };
    visit(peak);
    for (size_t i = 0; i < region.size(); ++i)
        neighbors(region[i], visit);
    if (region.size() == mask.size())
        return sun; // Uniformly bright sky has no separable disc.

    // Reconstruct the sky underneath the disc from its exterior rim inward. Process a whole
    // ring before exposing it to its neighbors, so the result does not depend on flood order.
    std::vector<size_t> ring, next;
    for (size_t i : region)
    {
        bool boundary = false;
        neighbors(i, [&](size_t j) { boundary |= mask[j] == Background; });
        if (boundary)
        {
            mask[i] = Frontier;
            ring.push_back(i);
        }
    }
    while (!ring.empty())
    {
        for (size_t i : ring)
        {
            std::array<double, 3> sky{};
            int count = 0;
            neighbors(i,
                      [&](size_t j)
                      {
                          if (mask[j] != Background)
                              return;
                          ++count;
                          for (size_t c = 0; c < 3; ++c)
                              sky[c] += rgba[4 * j + c];
                      });
            const auto x = uint32_t(i % width), y = uint32_t(i / width);
            const double omega = CellOmega(x, y, width, height);
            double dir[3], excess[3];
            UvToDirection((x + .5) / width, (y + .5) / height, dir);
            for (size_t c = 0; c < 3; ++c)
            {
                float &value = rgba[4 * i + c];
                const float underneath = (std::min)(value, float(sky[c] / count));
                excess[c] = double(value) - underneath;
                sun.energy[c] += excess[c] * omega;
                value = underneath;
            }
            const double weight = (.2126 * excess[0] + .7152 * excess[1] + .0722 * excess[2]) * omega;
            for (size_t c = 0; c < 3; ++c)
                sun.direction[c] += dir[c] * weight;
            sun.solidAngle += omega;
            sun.firstRow = (std::min)(sun.firstRow, y);
            sun.lastRow = (std::max)(sun.lastRow, y);
        }
        for (size_t i : ring)
            mask[i] = Background;
        next.clear();
        for (size_t i : ring)
            neighbors(i,
                      [&](size_t j)
                      {
                          if (mask[j] == Disc)
                          {
                              mask[j] = Frontier;
                              next.push_back(j);
                          }
                      });
        ring.swap(next);
    }
    sun.texels = region.size();
    const double length = std::hypot(sun.direction[0], sun.direction[1], sun.direction[2]);
    if (length > 0)
        for (double &value : sun.direction)
            value /= length;
    else
        UvToDirection((peak % width + .5) / width, (peak / width + .5) / height, sun.direction.data());
    return sun;
}

inline void RotateEnvironment(std::vector<float> &rgba, uint32_t width, uint32_t height, double yaw)
{
    const double shift = std::fmod(yaw, kTwoPi) * width / kTwoPi;
    if (shift == 0)
        return;
    const int offset = int(std::floor(shift));
    const double fraction = shift - offset;
    auto source = rgba;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t right = (int(x) - offset + int(width)) % int(width);
            const uint32_t left = right == 0 ? width - 1 : right - 1;
            for (size_t c = 0; c < 3; ++c)
                rgba[4 * (size_t(y) * width + x) + c] =
                    float(std::lerp(double(source[4 * (size_t(y) * width + right) + c]),
                                    double(source[4 * (size_t(y) * width + left) + c]), fraction));
        }
}

inline SamplingData BuildSamplingData(const float *rgba, uint32_t width, uint32_t height)
{
    if (rgba == nullptr)
        throw std::invalid_argument("BuildSamplingData: rgba is null");
    if (width == 0 || height == 0)
        throw std::invalid_argument("BuildSamplingData: width and height must be positive");
    const uint64_t texelCount64 = uint64_t(width) * uint64_t(height);
    if (texelCount64 > uint64_t((std::numeric_limits<uint32_t>::max)()) + 1ull)
        throw std::overflow_error("BuildSamplingData: texel count exceeds 32-bit index range");
    const size_t texelCount = size_t(texelCount64);

    std::vector<double> rowOmega(size_t{height});
    for (uint32_t y = 0; y < height; ++y)
        rowOmega[y] = CellOmegaForCell(0, y, width, height);

    std::vector<double> scores(texelCount);
    double maximumScore = 0.0;
    bool black = true;
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const size_t texel = size_t(y) * size_t(width) + size_t(x);
            const float *pixel = rgba + texel * 4;
            if (!std::isfinite(pixel[0]) || !std::isfinite(pixel[1]) || !std::isfinite(pixel[2]))
                throw std::invalid_argument("BuildSamplingData: RGB is not finite");
            black = black && pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0;
            const double luminance =
                0.2126 * double(pixel[0]) + 0.7152 * double(pixel[1]) + 0.0722 * double(pixel[2]);
            if (!std::isfinite(luminance))
                throw std::runtime_error("BuildSamplingData: luminance is not finite");
            const double score = (std::max)(0.0, luminance) * rowOmega[y];
            if (!std::isfinite(score))
                throw std::runtime_error("BuildSamplingData: score is not finite");
            scores[texel] = score;
            maximumScore = (std::max)(maximumScore, score);
        }
    }

    double normalizedSum = 0.0;
    if (maximumScore > 0.0)
    {
        for (double score : scores)
            normalizedSum += score / maximumScore;
        if (!(normalizedSum > 0.0) || !std::isfinite(normalizedSum))
            throw std::runtime_error("BuildSamplingData: normalized score sum is invalid");
    }

    SamplingData data;
    data.black = black;
    data.width = width;
    data.height = height;
    data.entries.reserve(texelCount);
    const double uniformProbability = 1.0 / double(texelCount);
    double cdf = 0.0;
    uint64_t previousEnd = 0;
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const size_t texel = size_t(y) * size_t(width) + size_t(x);
            const double probability =
                maximumScore > 0.0 ? (scores[texel] / maximumScore) / normalizedSum : uniformProbability;
            cdf += probability;
            if (!(cdf >= 0.0) || !std::isfinite(cdf))
                throw std::runtime_error("BuildSamplingData: CDF is invalid");
            const double scaled = cdf * kCdfTotalAsDouble;
            if (!std::isfinite(scaled))
                throw std::runtime_error("BuildSamplingData: scaled CDF is not finite");
            uint64_t end = 0;
            if (scaled >= kCdfTotalAsDouble)
                end = kCdfTotal;
            else if (scaled > 0.0)
                end = uint64_t(std::llround(scaled));
            if (end > previousEnd)
            {
                const uint64_t interval = end - previousEnd;
                data.entries.push_back(CdfEntry{end, uint32_t(texel),
                                                static_cast<float>(double(interval) / kCdfTotalAsDouble),
                                                static_cast<float>(rowOmega[y])});
                previousEnd = end;
            }
        }
    }

    if (data.entries.empty())
        throw std::runtime_error("BuildSamplingData: empty CDF");
    if (data.entries.back().cdfEnd < kCdfTotal)
    {
        const uint64_t previous = data.entries.size() > 1 ? data.entries[data.entries.size() - 2].cdfEnd : 0;
        data.entries.back().cdfEnd = kCdfTotal;
        data.entries.back().pmf = static_cast<float>(double(kCdfTotal - previous) / kCdfTotalAsDouble);
    }
    if (data.entries.back().cdfEnd != kCdfTotal)
        throw std::runtime_error("BuildSamplingData: CDF does not cover the full interval");
    data.valid = true;
    return data;
}

inline double SolidAnglePdf(const SamplingData &data, const double direction[3])
{
    if (!data.valid || data.width == 0 || data.height == 0 || data.entries.empty())
        throw std::invalid_argument("SolidAnglePdf: invalid sampling data");
    RequireFiniteDirection(direction);
    const double length = std::hypot(std::hypot(direction[0], direction[1]), direction[2]);
    if (!(length > 0.0) || !std::isfinite(length))
        throw std::invalid_argument("SolidAnglePdf: direction length is invalid");
    const double normalized[3] = {direction[0] / length, direction[1] / length, direction[2] / length};
    double u = 0.0, v = 0.0;
    DirectionToUv(normalized, u, v);
    const uint32_t x = UvToTexelCoordinate(u, data.width);
    const uint32_t y = UvToTexelCoordinate(v, data.height);
    const uint32_t texelIndex = uint32_t(size_t(y) * size_t(data.width) + size_t(x));
    const double cellOmega = CellOmegaForCell(x, y, data.width, data.height);
    for (const CdfEntry &entry : data.entries)
    {
        if (entry.texelIndex != texelIndex)
            continue;
        if (!std::isfinite(entry.pmf) || entry.pmf < 0.0f)
            throw std::invalid_argument("SolidAnglePdf: entry pmf is invalid");
        return double(entry.pmf) / cellOmega;
    }
    return 0.0;
}
}
