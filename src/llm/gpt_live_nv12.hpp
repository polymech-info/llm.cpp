#pragma once

// Nearest-neighbor BGR/RGB to NV12. One scratch is reused across frames.
// A false result leaves the previous frame in pixels.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace media::llm::gpt_live {

struct Nv12Scratch {
    std::vector<std::uint8_t> pixels;
    std::vector<std::size_t> xoff;

    bool convert(const std::uint8_t* src, std::size_t len, int stride,
                 int sw, int sh, bool rgb, int w, int h) {
        if (!src || sw < 2 || sh < 2 || stride < 0 ||
            w < 2 || h < 2 || (w & 1) || (h & 1) || w > 1280 || h > 720)
            return false;
        const auto row = std::uint64_t(sw) * 3;
        const auto pitch = stride ? std::uint64_t(stride) : row;
        if (pitch < row || len < row || (sh - 1u) > (len - row) / pitch)
            return false;
        pixels.resize(std::size_t(w) * h * 3 / 2);
        xoff.resize(w);
        for (int x = 0; x < w; ++x)
            xoff[x] = std::size_t(std::uint64_t(x) * (sw - 1) / (w - 1)) * 3;
        const int ri = rgb ? 0 : 2, bi = 2 - ri;
        auto* uv = pixels.data() + std::size_t(w) * h;
        for (int y = 0; y < h; ++y) {
            const auto sy = std::uint64_t(y) * (sh - 1) / (h - 1);
            const auto* line = src + sy * pitch;
            auto* dst = pixels.data() + std::size_t(y) * w;
            for (int x = 0; x < w; ++x) {
                const auto* p = line + xoff[x];
                const int r = p[ri], g = p[1], b = p[bi];
                dst[x] = std::uint8_t((77 * r + 150 * g + 29 * b) >> 8);
                if (((x | y) & 1) == 0) {
                    *uv++ = std::uint8_t(((-43 * r - 85 * g + 128 * b) >> 8) + 128);
                    *uv++ = std::uint8_t(((128 * r - 107 * g - 21 * b) >> 8) + 128);
                }
            }
        }
        return true;
    }
};

} // namespace media::llm::gpt_live
