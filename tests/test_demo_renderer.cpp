/*
 * ps5-native-app-boilerplate - Host tests for reusable application behavior.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Validates bounded asset loading, the tiled blit and the colour convert without
 * requiring PS5 hardware.
 */

#include "demo_renderer.hpp"
#include "app_log.hpp"
#include "pixel_convert.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <span>
#include <vector>

namespace
{
class AssetTextTest : public testing::Test
{
  protected:
    static constexpr const char *missing_path = "build/tests/missing-banner.txt";
    static constexpr const char *asset_path = "build/tests/banner.txt";

    void SetUp() override
    {
        (void)std::remove(missing_path);
        std::ofstream asset{asset_path, std::ios::binary};
        ASSERT_TRUE(asset.is_open());
        asset << "FROM APP0\r\n";
        ASSERT_TRUE(asset.good());
    }

    void TearDown() override
    {
        (void)std::remove(asset_path);
        (void)std::remove(missing_path);
    }
};

TEST_F(AssetTextTest, MissingAssetUsesFallback)
{
    std::array<char, 32> text{};
    ps5::demo::read_asset_text(missing_path, std::span{text}, "FALLBACK");
    EXPECT_STREQ(text.data(), "FALLBACK");
}

TEST_F(AssetTextTest, AssetTextTrimsLineEndings)
{
    std::array<char, 32> text{};
    ps5::demo::read_asset_text(asset_path, std::span{text}, "FALLBACK");
    EXPECT_STREQ(text.data(), "FROM APP0");
}

TEST_F(AssetTextTest, AssetTextRemainsNullTerminatedWhenTruncated)
{
    std::array<char, 5> bounded{};
    ps5::demo::read_asset_text(asset_path, std::span{bounded}, "FALLBACK");
    EXPECT_STREQ(bounded.data(), "FROM");
}

// ---- the tiled blit -----------------------------------------------------------------
// The 64KB_R_X swizzle, written out independently of the renderer's split tables.
std::size_t reference_offset(unsigned x, unsigned y, unsigned width)
{
    const std::uint32_t offset = ((y << 4) & 0x70U) ^ ((y << 5) & 0xf00U) ^ ((y << 9) & 0x1000U) ^
                                 ((y << 8) & 0x4000U) ^ ((x << 2) & 0xcU) ^ ((x << 5) & 0x380U) ^
                                 ((x << 4) & 0x400U) ^ ((x << 6) & 0x800U) ^ ((x << 9) & 0xa000U);
    return (static_cast<std::size_t>((y >> 7) * ((width + 127U) >> 7) + (x >> 7)) << 16) + offset;
}

struct TiledFrame
{
    static constexpr std::uint32_t sentinel = 0x12345678U;

    TiledFrame(unsigned frame_width, unsigned frame_height)
        : width{frame_width}, height{frame_height},
          bytes{static_cast<std::size_t>((frame_width + 127U) >> 7) * ((frame_height + 127U) >> 7)
                << 16},
          pixels{static_cast<std::uint32_t *>(std::aligned_alloc(64, bytes))}
    {
        std::fill_n(pixels, bytes / sizeof(std::uint32_t), sentinel);
    }
    ~TiledFrame()
    {
        std::free(pixels);
    }
    TiledFrame(const TiledFrame &) = delete;
    TiledFrame &operator=(const TiledFrame &) = delete;

    ps5::demo::Canvas canvas() const
    {
        return ps5::demo::detail::make_canvas(pixels, {width, height});
    }
    std::uint32_t at(unsigned x, unsigned y) const
    {
        return pixels[reference_offset(x, y, width) / sizeof(std::uint32_t)];
    }

    unsigned width, height;
    std::size_t bytes;
    std::uint32_t *pixels;
};

std::vector<std::uint32_t> test_picture(unsigned width, unsigned height)
{
    std::vector<std::uint32_t> picture(static_cast<std::size_t>(width) * height);
    for (std::size_t index = 0; index < picture.size(); ++index)
        picture[index] = static_cast<std::uint32_t>(index * 2654435761U) | 1U;
    return picture;
}

// Nearest-neighbour into [x, x + w) x [y, y + h), clipped to the frame; sentinel elsewhere.
void expect_scaled(const TiledFrame &frame, const std::vector<std::uint32_t> &picture,
                   unsigned source_width, unsigned source_height, unsigned x, unsigned y,
                   unsigned w, unsigned h)
{
    unsigned wrong = 0;
    for (unsigned row = 0; row < frame.height; ++row)
    {
        for (unsigned column = 0; column < frame.width; ++column)
        {
            std::uint32_t want = TiledFrame::sentinel;
            if (column >= x && column < x + w && row >= y && row < y + h)
            {
                const unsigned source_x = (column - x) * source_width / w;
                const unsigned source_y = (row - y) * source_height / h;
                want = picture[static_cast<std::size_t>(source_y) * source_width + source_x];
            }
            if (frame.at(column, row) != want && wrong++ < 5)
                ADD_FAILURE() << "pixel " << column << "," << row;
        }
    }
    EXPECT_EQ(wrong, 0U);
}

TEST(TiledBlit, ScalesUpAcrossThreadsWithARaggedLastQuadRow)
{
    TiledFrame frame{1920, 1080};
    const auto picture = test_picture(1366, 768);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit_scaled(picture.data(), 1366, 768, 0, 0, 1920, 1079);
    expect_scaled(frame, picture, 1366, 768, 0, 0, 1920, 1079);
}

TEST(TiledBlit, ScalesDownIntoAnUnalignedRectangle)
{
    TiledFrame frame{2560, 1440};
    const auto picture = test_picture(3840, 2160);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit_scaled(picture.data(), 3840, 2160, 3, 5, 2549, 1433);
    expect_scaled(frame, picture, 3840, 2160, 3, 5, 2549, 1433);
}

TEST(TiledBlit, CopiesAWholeFrameOneToOne)
{
    TiledFrame frame{1920, 1080};
    const auto picture = test_picture(1920, 1080);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit_scaled(picture.data(), 1920, 1080, 0, 0, 1920, 1080);
    expect_scaled(frame, picture, 1920, 1080, 0, 0, 1920, 1080);
}

TEST(TiledBlit, CopiesASmallBlockAtAnOddPlace)
{
    TiledFrame frame{1920, 1080};
    const auto picture = test_picture(37, 23);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit(picture.data(), 37, 23, 6, 9);
    expect_scaled(frame, picture, 37, 23, 6, 9, 37, 23);
}

TEST(TiledBlit, ClipsAtTheFrameEdge)
{
    TiledFrame frame{1920, 1080};
    const auto picture = test_picture(100, 50);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit_scaled(picture.data(), 100, 50, 1900, 1060, 200, 100);
    // What lands is the top-left of the 200x100 scaling, cut at the frame's edge.
    unsigned wrong = 0;
    for (unsigned row = 0; row < frame.height; ++row)
    {
        for (unsigned column = 0; column < frame.width; ++column)
        {
            std::uint32_t want = TiledFrame::sentinel;
            if (column >= 1900 && row >= 1060)
                want =
                    picture[static_cast<std::size_t>((row - 1060) / 2) * 100 + (column - 1900) / 2];
            if (frame.at(column, row) != want)
                ++wrong;
        }
    }
    EXPECT_EQ(wrong, 0U);
}

TEST(TiledBlit, RepeatedBlitsWithChangingGeometryStayCorrect)
{
    TiledFrame frame{1920, 1080};
    const auto small = test_picture(1280, 720);
    const auto large = test_picture(1920, 1080);
    ps5::demo::Canvas canvas = frame.canvas();
    canvas.blit_scaled(small.data(), 1280, 720, 0, 0, 1920, 1080);
    canvas.blit_scaled(large.data(), 1920, 1080, 0, 0, 1920, 1080);
    expect_scaled(frame, large, 1920, 1080, 0, 0, 1920, 1080);
    canvas.blit_scaled(small.data(), 1280, 720, 0, 0, 1920, 1080);
    expect_scaled(frame, small, 1280, 720, 0, 0, 1920, 1080);
}

// ---- the NV12 convert ---------------------------------------------------------------
TEST(Nv12Convert, KnownColours)
{
    const std::uint8_t black_y[8] = {16, 16, 16, 16, 16, 16, 16, 16};
    const std::uint8_t white_y[8] = {235, 235, 235, 235, 235, 235, 235, 235};
    const std::uint8_t grey_uv[8] = {128, 128, 128, 128, 128, 128, 128, 128};
    alignas(32) std::uint32_t out[8];
    slp::pixels::nv12_row(black_y, grey_uv, 8, out);
    for (const std::uint32_t pixel : out)
        EXPECT_EQ(pixel, 0xff000000U);
    slp::pixels::nv12_row(white_y, grey_uv, 8, out);
    for (const std::uint32_t pixel : out)
        EXPECT_EQ(pixel, 0xffffffffU);
}

TEST(Nv12Convert, RowMatchesTheScalarRowAtAnyWidthAndAlignment)
{
    std::vector<std::uint8_t> luma(3840 + 64), chroma(3840 + 64);
    std::uint32_t seed = 1;
    for (auto &value : luma)
        value = static_cast<std::uint8_t>((seed = seed * 1103515245U + 12345U) >> 16);
    for (auto &value : chroma)
        value = static_cast<std::uint8_t>((seed = seed * 1103515245U + 12345U) >> 16);
    std::vector<std::uint32_t> want(3840 + 16), got(3840 + 16);
    for (std::uint32_t width : {1U, 2U, 7U, 8U, 9U, 15U, 16U, 17U, 31U, 33U, 1366U, 3840U})
    {
        for (std::uint32_t shift : {0U, 1U, 8U})
        {
            slp::pixels::nv12_row_scalar(luma.data(), chroma.data(), 0, width, want.data());
            slp::pixels::nv12_row(luma.data(), chroma.data(), width, got.data() + shift);
            for (std::uint32_t column = 0; column < width; ++column)
                ASSERT_EQ(got[column + shift], want[column])
                    << "width " << width << " column " << column;
        }
    }
}
} // namespace

// The renderer logs through the application's log, which the host tests do not link.
void slp::log(const char *, ...)
{
}
