/*
 * Steam-Link-PS5 - The NV12 -> RGBA colour convert, one row at a time.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * BT.601 limited range (what Steam captures), into the little-endian RGBA the VideoOut
 * buffer takes: red in the low byte. Header-only so the host unit tests check the AVX2
 * row against the scalar one it must match bit for bit.
 */

#pragma once

#include <cstdint>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__PROSPERO__)
// The console's CPU is Zen 2 and the build targets it (-march=znver2); a console build
// without AVX2 would quietly run the scalar convert at a third of the speed.
#error "PS5 build without AVX2: check the -march flag in tooling/prospero-clang18"
#endif

namespace slp::pixels
{
inline std::uint32_t clip_byte(int value) noexcept
{
    return static_cast<std::uint32_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

// Pixels [first, width) of one row. uv_row is the row's interleaved chroma (U, V per two
// pixels).
inline void nv12_row_scalar(const std::uint8_t *y_row, const std::uint8_t *uv_row,
                            std::uint32_t first, std::uint32_t width, std::uint32_t *out) noexcept
{
    for (std::uint32_t col = first; col < width; ++col)
    {
        const int c = static_cast<int>(y_row[col]) - 16;
        const int d = static_cast<int>(uv_row[(col & ~1u)]) - 128;
        const int e = static_cast<int>(uv_row[(col & ~1u) + 1]) - 128;
        const std::uint32_t r = clip_byte((298 * c + 409 * e + 128) >> 8);
        const std::uint32_t g = clip_byte((298 * c - 100 * d - 208 * e + 128) >> 8);
        const std::uint32_t b = clip_byte((298 * c + 516 * d + 128) >> 8);
        out[col] = 0xff000000u | (b << 16) | (g << 8) | r;
    }
}

// One whole row. With AVX2, eight pixels per step in 32-bit lanes (the same integer maths
// as the scalar row, so the same result), and streaming stores when the row is 32-byte
// aligned: the frame is read back by another core long after it has left this one's cache,
// so pulling its lines in first only to overwrite them is wasted bandwidth. Streaming
// stores are weakly ordered: whoever hands the frame on must sfence first.
inline void nv12_row(const std::uint8_t *y_row, const std::uint8_t *uv_row, std::uint32_t width,
                     std::uint32_t *out) noexcept
{
    std::uint32_t col = 0;
#if defined(__AVX2__)
    const bool aligned = (reinterpret_cast<std::uintptr_t>(out) & 31u) == 0;
    const __m256i luma_offset = _mm256_set1_epi32(16);
    const __m256i chroma_offset = _mm256_set1_epi32(128);
    const __m256i rounding = _mm256_set1_epi32(128);
    const __m256i k298 = _mm256_set1_epi32(298);
    const __m256i k409 = _mm256_set1_epi32(409);
    const __m256i k100 = _mm256_set1_epi32(100);
    const __m256i k208 = _mm256_set1_epi32(208);
    const __m256i k516 = _mm256_set1_epi32(516);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i max = _mm256_set1_epi32(255);
    const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xff000000u));
    for (; col + 8 <= width; col += 8)
    {
        const __m256i y =
            _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(y_row + col)));
        // U0 V0 U1 V1 | U2 V2 U3 V3: the chroma of these eight pixels, one pair per two.
        const __m256i uv =
            _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(uv_row + col)));
        const __m256i d =
            _mm256_sub_epi32(_mm256_shuffle_epi32(uv, _MM_SHUFFLE(2, 2, 0, 0)), chroma_offset);
        const __m256i e =
            _mm256_sub_epi32(_mm256_shuffle_epi32(uv, _MM_SHUFFLE(3, 3, 1, 1)), chroma_offset);
        const __m256i c =
            _mm256_add_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(y, luma_offset), k298), rounding);
        __m256i r = _mm256_srai_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(e, k409)), 8);
        __m256i g =
            _mm256_srai_epi32(_mm256_sub_epi32(_mm256_sub_epi32(c, _mm256_mullo_epi32(d, k100)),
                                               _mm256_mullo_epi32(e, k208)),
                              8);
        __m256i b = _mm256_srai_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(d, k516)), 8);
        r = _mm256_min_epi32(_mm256_max_epi32(r, zero), max);
        g = _mm256_min_epi32(_mm256_max_epi32(g, zero), max);
        b = _mm256_min_epi32(_mm256_max_epi32(b, zero), max);
        const __m256i pixels = _mm256_or_si256(_mm256_or_si256(alpha, _mm256_slli_epi32(b, 16)),
                                               _mm256_or_si256(_mm256_slli_epi32(g, 8), r));
        auto *at = reinterpret_cast<__m256i *>(out + col);
        if (aligned)
            _mm256_stream_si256(at, pixels);
        else
            _mm256_storeu_si256(at, pixels);
    }
#endif
    nv12_row_scalar(y_row, uv_row, col, width, out);
}
} // namespace slp::pixels
