/*
 * ps5-native-app-boilerplate - Small CPU-rendered demonstration API.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Keeps PS5 VideoOut setup and the bitmap font out of the starter main file.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace ps5::demo
{
enum class Color : std::uint32_t
{
    background = UINT32_C(0xff190d0a),
    panel = UINT32_C(0xff301f17),
    white = UINT32_C(0xffffffff),
    cyan = UINT32_C(0xffffff00),
    magenta = UINT32_C(0xffff00ff),
    yellow = UINT32_C(0xff00ffff),
};

struct Size
{
    unsigned width;
    unsigned height;
};

class Canvas;
using DrawScene = void (*)(Canvas &) noexcept;
// Draws the scene once and keeps it on screen.
[[noreturn]] void run(DrawScene draw, std::string_view ready_message) noexcept;
// Calls draw for every frame, for a scene that changes. The callback redraws the whole
// frame; drawing on the CPU, a full 1920x1080 frame takes longer than one display refresh.
[[noreturn]] void run_frames(DrawScene draw, std::string_view ready_message) noexcept;

// The console's output resolution (the TV's mode, e.g. 3840x2160), read from VideoOut once
// the first frame is on screen. 1920x1080 until then, or if VideoOut does not say.
Size display_size() noexcept;

// The frame-buffer size to draw at from the next frame on. The default, 1920x1080, is what
// the menus use; anything smaller is drawn at 1920x1080 too. A larger size gets its own
// pair of buffers, registered with VideoOut the first time it is asked for and kept, so a
// stream at 1440p or 2160p is drawn 1:1 instead of being squeezed into 1080p and upscaled
// again by the console. If that registration fails the output stays at 1920x1080.
void request_output_size(Size size) noexcept;

namespace detail
{
[[noreturn]] void present(DrawScene draw, std::string_view ready_message,
                          bool every_frame) noexcept;
Canvas make_canvas(std::uint32_t *pixels, Size size) noexcept;
} // namespace detail

class Canvas final
{
  public:
    void clear(Color color) noexcept;
    void rectangle(unsigned x, unsigned y, unsigned width, unsigned height, Color color) noexcept;
    void circle(unsigned center_x, unsigned center_y, unsigned radius, Color color) noexcept;
    void triangle(unsigned center_x, unsigned top, unsigned half_width, unsigned height,
                  Color color) noexcept;
    void text(unsigned x, unsigned y, std::string_view value, unsigned scale, Color color) noexcept;
    // Copy a block of RGBA pixels into the frame at (x, y). For decoded video.
    void blit(const std::uint32_t *source, unsigned source_width, unsigned source_height,
              unsigned x, unsigned y) noexcept;
    // Nearest-neighbour scale a block of RGBA pixels into the destination rectangle.
    // Used to fill the screen from a stream of any resolution.
    void blit_scaled(const std::uint32_t *source, unsigned source_width, unsigned source_height,
                     unsigned dst_x, unsigned dst_y, unsigned dst_width, unsigned dst_height) noexcept;
    // Alpha-blend a block of RGBA pixels over the frame with its top-left at (x, y); parts
    // outside the frame are clipped. For the host's mouse cursor.
    void blend(const std::uint32_t *source, unsigned source_width, unsigned source_height,
               int x, int y) noexcept;
    // Which frame buffer this canvas draws into; stable across frames.
    const void *identity() const noexcept
    {
        return pixels_;
    }
    unsigned width() const noexcept
    {
        return width_;
    }
    unsigned height() const noexcept
    {
        return height_;
    }

  private:
    Canvas(std::uint32_t *pixels, unsigned width, unsigned height, std::size_t bytes) noexcept
        : pixels_{pixels}, width_{width}, height_{height}, blocks_per_row_{(width + 127U) >> 7},
          bytes_{bytes}
    {
    }

    void fill(unsigned x, unsigned y, unsigned width, unsigned height, Color color) noexcept;
    void put(unsigned x, unsigned y, std::uint32_t value) noexcept;
    // Note a rectangle (inside the frame, not empty) as drawn, for the frame's flush.
    void mark(unsigned x, unsigned y, unsigned width, unsigned height) noexcept;

    std::uint32_t *pixels_;
    unsigned width_;
    unsigned height_;
    unsigned blocks_per_row_; // 128x128-pixel tiles per row of the tiled frame buffer
    std::size_t bytes_;       // the whole tiled buffer, edge tiles included
    // The bytes written so far, which the frame's flush covers; empty when nothing was.
    std::size_t dirty_begin_ = 0;
    std::size_t dirty_end_ = 0;

    friend void detail::present(DrawScene draw, std::string_view ready_message,
                                bool every_frame) noexcept;
    friend Canvas detail::make_canvas(std::uint32_t *pixels, Size size) noexcept;
};

void read_asset_text(const char *path, std::span<char> destination,
                     std::string_view fallback) noexcept;
} // namespace ps5::demo
