/*
 * ps5-native-app-boilerplate - CPU VideoOut demonstration implementation.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Provides the bounded drawing surface and PS5 presentation loop used by the
 * editable starter application.
 */

#include "demo_renderer.hpp"
#include "app_log.hpp"
#include "stage_timing.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <utility>

extern "C"
{
    std::size_t sceKernelGetDirectMemorySize();
    int sceKernelAllocateDirectMemory(std::int64_t search_start, std::int64_t search_end,
                                      std::size_t length, std::size_t alignment, int memory_type,
                                      std::int64_t *physical_address);
    int sceKernelMapDirectMemory(void **address, std::size_t length, int protection, int flags,
                                 std::int64_t physical_address, std::size_t alignment);
    int sceKernelMunmap(void *address, std::size_t length);
    int sceKernelReleaseDirectMemory(std::int64_t physical_address, std::size_t length);
    int sceKernelSendNotificationRequest(std::uint32_t device, void *request, std::size_t size,
                                         int blocking);
    int sceKernelUsleep(std::uint32_t microseconds);
    int sceSystemServiceHideSplashScreen();
    int open(const char *path, int flags, ...);
    long read(int descriptor, void *buffer, std::size_t size);
    long write(int descriptor, const void *buffer, std::size_t size);
    int close(int descriptor);
    int sceVideoOutOpen(std::int32_t user_id, std::int32_t bus_type, std::int32_t index,
                        const void *param);
    int sceVideoOutSetFlipRate(std::int32_t handle, std::int32_t rate);
    int sceVideoOutSubmitFlip(std::int32_t handle, std::int32_t buffer_index,
                              std::uint32_t flip_mode, std::int64_t flip_argument);
    int sceVideoOutWaitVblank(std::int32_t handle);
    // 120 Hz output. Public homebrew ABI, corroborated by three independent clean-room
    // sources (AnyPS5, ps5-opengl, EVO-PLAYER-PS5; the latter two run it on real consoles).
    // `mode` is a uint64 enum: 0x1 = default 59.94 Hz, 0xF = 119.88 Hz. Call after
    // sceVideoOutOpen and before SetFlipRate / RegisterBuffers2. IsOutputSupported > 0 means
    // the panel and the system "Enable 120 Hz Output" setting allow it; ConfigureOutput
    // returns 0 on success (0x80290016 = unsupported, 0x8029001E = unknown mode).
    int sceVideoOutIsOutputSupported(std::int32_t handle, std::uint64_t mode, const void *options,
                                     const void *reserved0, std::uint64_t reserved1);
    int sceVideoOutConfigureOutput(std::int32_t handle, std::uint64_t mode, const void *options,
                                   const void *reserved0, std::uint64_t reserved1);
    // 48-byte layout, identical to Orbis; refreshRate is an ID (3 = 59.94 Hz, 13 = 119.88 Hz)
    // and reports the rate the output actually accepted once a frame has been presented.
    struct SceVideoOutResolutionStatus
    {
        std::uint32_t fullWidth, fullHeight, paneWidth, paneHeight;
        std::uint64_t refreshRate;
        float screenSizeInInch;
        std::uint16_t flags, reserved0;
        std::uint32_t reserved1[3];
    };
    int sceVideoOutGetResolutionStatus(std::int32_t handle, SceVideoOutResolutionStatus *status);
    bool ps5ObserveOwnedAllocation(const void *address) noexcept;
}

namespace ps5::demo
{
namespace
{
// The menus draw at 1920x1080; a stream may ask for more (request_output_size), up to what
// the scaler's per-column table holds. 4096 also covers a DCI-4K or ultrawide output mode.
constexpr unsigned menu_width = 1920;
constexpr unsigned menu_height = 1080;
constexpr unsigned max_output_width = 4096;
constexpr unsigned max_output_height = 2304;
constexpr std::size_t memory_alignment = 0x200000;
constexpr int memory_type_wc_garlic = 3;
constexpr int map_protection = 0x33;
constexpr std::uint64_t pixel_format_rgba8_srgb = UINT64_C(0x8000000022000000);

struct VideoBuffer
{
    void *data;
    void *metadata;
    void *reserved0;
    void *reserved1;
};

struct VideoAttribute
{
    std::uint8_t reserved[80];
};

extern "C" void sceVideoOutSetBufferAttribute2(VideoAttribute *attribute,
                                               std::uint64_t pixel_format,
                                               std::uint32_t tiling_mode, std::uint32_t width,
                                               std::uint32_t height, std::uint64_t option,
                                               std::uint32_t dcc_control,
                                               std::uint64_t dcc_clear_color);
extern "C" int sceVideoOutRegisterBuffers2(std::int32_t handle, std::int32_t set_index,
                                           std::int32_t buffer_index_start, VideoBuffer *buffers,
                                           std::int32_t buffer_count, VideoAttribute *attribute,
                                           std::int32_t category, void *option);

struct NotificationRequest
{
    std::uint8_t reserved[45];
    char message[3075];
};

struct Glyph
{
    char character;
    std::array<std::uint8_t, 7> rows;
};

constexpr std::array<Glyph, 44> glyphs{{
    {' ', {0, 0, 0, 0, 0, 0, 0}},        {'.', {0, 0, 0, 0, 0, 12, 12}},
    {':', {0, 12, 12, 0, 12, 12, 0}},    {'-', {0, 0, 0, 31, 0, 0, 0}},
    {'%', {24, 25, 2, 4, 8, 19, 3}},     {'/', {1, 1, 2, 4, 8, 16, 16}},
    {'(', {2, 4, 8, 8, 8, 4, 2}},        {')', {8, 4, 2, 2, 2, 4, 8}},
    {'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}},
    {'2', {14, 17, 1, 2, 4, 8, 31}},     {'3', {30, 1, 1, 14, 1, 1, 30}},
    {'4', {2, 6, 10, 18, 31, 2, 2}},     {'5', {31, 16, 16, 30, 1, 1, 30}},
    {'6', {14, 16, 16, 30, 17, 17, 14}}, {'7', {31, 1, 2, 4, 8, 8, 8}},
    {'8', {14, 17, 17, 14, 17, 17, 14}}, {'9', {14, 17, 17, 15, 1, 1, 14}},
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}},
    {'C', {14, 17, 16, 16, 16, 17, 14}}, {'D', {30, 17, 17, 17, 17, 17, 30}},
    {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
    {'G', {14, 17, 16, 23, 17, 17, 14}}, {'H', {17, 17, 17, 31, 17, 17, 17}},
    {'I', {31, 4, 4, 4, 4, 4, 31}},      {'J', {7, 2, 2, 2, 18, 18, 12}},
    {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 25, 21, 19, 17, 17, 17}},
    {'O', {14, 17, 17, 17, 17, 17, 14}}, {'P', {30, 17, 17, 30, 16, 16, 16}},
    {'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'S', {15, 16, 16, 14, 1, 1, 30}},   {'T', {31, 4, 4, 4, 4, 4, 4}},
    {'U', {17, 17, 17, 17, 17, 17, 14}}, {'V', {17, 17, 17, 17, 17, 10, 4}},
    {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
    {'Y', {17, 17, 10, 4, 4, 4, 4}},     {'Z', {31, 1, 2, 4, 8, 16, 31}},
}};

class File final
{
  public:
    explicit File(int descriptor = -1) noexcept : descriptor_{descriptor}
    {
    }

    ~File()
    {
        reset();
    }

    File(const File &) = delete;
    File &operator=(const File &) = delete;

    File(File &&other) noexcept : descriptor_{std::exchange(other.descriptor_, -1)}
    {
    }

    File &operator=(File &&other) noexcept
    {
        if (this != &other)
        {
            reset();
            descriptor_ = std::exchange(other.descriptor_, -1);
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return descriptor_ >= 0;
    }

    [[nodiscard]] int get() const noexcept
    {
        return descriptor_;
    }

  private:
    void reset() noexcept
    {
        if (descriptor_ >= 0)
        {
            (void)close(descriptor_);
            descriptor_ = -1;
        }
    }

    int descriptor_;
};

class LifetimeProbe final
{
  public:
    explicit LifetimeProbe(bool &destroyed) noexcept : destroyed_{&destroyed}
    {
    }

    ~LifetimeProbe()
    {
        *destroyed_ = true;
    }

    LifetimeProbe(const LifetimeProbe &) = delete;
    LifetimeProbe &operator=(const LifetimeProbe &) = delete;

  private:
    bool *destroyed_;
};

NotificationRequest notification{};
std::atomic<unsigned> display_width{menu_width};
std::atomic<unsigned> display_height{menu_height};
std::atomic<unsigned> requested_width{menu_width};
std::atomic<unsigned> requested_height{menu_height};

void copy_message(std::span<char> destination, std::string_view source) noexcept
{
    if (destination.empty())
        return;

    const std::size_t count =
        source.size() < destination.size() - 1 ? source.size() : destination.size() - 1;
    for (std::size_t index = 0; index < count; ++index)
        destination[index] = source[index];
    destination[count] = '\0';
}

void notify(std::string_view message) noexcept
{
    copy_message(std::span{notification.message}, message);
    (void)sceKernelSendNotificationRequest(0, &notification, sizeof(notification), 0);
}

[[nodiscard]] bool verify_unique_ownership() noexcept
{
    bool destroyed = false;
    {
        std::unique_ptr<LifetimeProbe> probe{new (std::nothrow_t{}) LifetimeProbe{destroyed}};
        if (!ps5ObserveOwnedAllocation(probe.get()))
            return false;
    }
    return destroyed;
}

[[noreturn]] void halt(std::string_view message) noexcept
{
    notify(message);
    for (;;)
        (void)sceKernelUsleep(1000000);
}

[[nodiscard]] constexpr std::span<const std::uint8_t, 7> glyph_rows(char character) noexcept
{
    for (const auto &glyph : glyphs)
    {
        if (glyph.character == character)
            return glyph.rows;
    }
    return glyphs.front().rows;
}

// The frame buffer is tiled in 128x128-pixel blocks of 64 KiB (the 64KB_R_X swizzle): the
// pixel's place inside its block is the XOR pattern below, and the blocks run in rows of
// ceil(width / 128). Only that row length depends on the frame size.
[[nodiscard]] constexpr std::size_t tiled_byte_offset(unsigned x, unsigned y,
                                                      unsigned blocks_per_row) noexcept
{
    const std::uint32_t offset = ((y << 4) & 0x70U) ^ ((y << 5) & 0xf00U) ^ ((y << 9) & 0x1000U) ^
                                 ((y << 8) & 0x4000U) ^ ((x << 2) & 0xcU) ^ ((x << 5) & 0x380U) ^
                                 ((x << 4) & 0x400U) ^ ((x << 6) & 0x800U) ^ ((x << 9) & 0xa000U);
    const std::uint32_t block_index = (y >> 7) * blocks_per_row + (x >> 7);

    return (static_cast<std::size_t>(block_index) << 16) + offset;
}

// Bytes of one tiled frame, edge blocks included.
[[nodiscard]] constexpr std::size_t tiled_bytes(Size size) noexcept
{
    return static_cast<std::size_t>((size.width + 127U) >> 7) * ((size.height + 127U) >> 7) << 16;
}

// One frame buffer's share of direct memory: 0xA00000 at 1080p, 0x1000000 at 1440p,
// 0x2000000 at 2160p, the sizes ps5-opengl registers for the same modes.
[[nodiscard]] constexpr std::size_t buffer_bytes(Size size) noexcept
{
    return (tiled_bytes(size) + memory_alignment - 1) & ~(memory_alignment - 1);
}

void flush_range(void *address, std::size_t length) noexcept
{
    auto *at = static_cast<std::uint8_t *>(address);
    const auto *end = at + length;

    for (; at < end; at += 64)
        __asm__ volatile("clflush (%0)" : : "r"(at) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}
} // namespace

Canvas detail::make_canvas(std::uint32_t *pixels, Size size) noexcept
{
    return Canvas{pixels, size.width, size.height, tiled_bytes(size)};
}

void Canvas::put(unsigned x, unsigned y, std::uint32_t value) noexcept
{
    auto *bytes = reinterpret_cast<std::uint8_t *>(pixels_);
    *reinterpret_cast<std::uint32_t *>(bytes + tiled_byte_offset(x, y, blocks_per_row_)) = value;
}

void Canvas::fill(unsigned x, unsigned y, unsigned width, unsigned height, Color color) noexcept
{
    if (x >= width_ || y >= height_)
        return;

    drawn_ = true;
    const unsigned right = width > width_ - x ? width_ : x + width;
    const unsigned bottom = height > height_ - y ? height_ : y + height;
    for (unsigned row = y; row < bottom; ++row)
    {
        for (unsigned column = x; column < right; ++column)
            put(column, row, static_cast<std::uint32_t>(color));
    }
}

void Canvas::clear(Color color) noexcept
{
    // Every pixel gets the same value, so the tiling does not matter: fill the whole buffer
    // front to back (the padding in the edge blocks too), which the write-combined frame
    // buffer takes far faster than the swizzled per-pixel stores.
    drawn_ = true;
    const auto value = static_cast<std::uint32_t>(color);
    const std::size_t count = bytes_ / sizeof(std::uint32_t);
    for (std::size_t index = 0; index < count; ++index)
        pixels_[index] = value;
}

void Canvas::rectangle(unsigned x, unsigned y, unsigned width, unsigned height,
                       Color color) noexcept
{
    fill(x, y, width, height, color);
}

void Canvas::circle(unsigned center_x, unsigned center_y, unsigned radius, Color color) noexcept
{
    const int signed_radius = static_cast<int>(radius);
    drawn_ = true;
    for (int y = -signed_radius; y <= signed_radius; ++y)
    {
        for (int x = -signed_radius; x <= signed_radius; ++x)
        {
            if (x * x + y * y <= signed_radius * signed_radius)
            {
                const int pixel_x = static_cast<int>(center_x) + x;
                const int pixel_y = static_cast<int>(center_y) + y;
                if (pixel_x >= 0 && pixel_y >= 0)
                {
                    const auto bounded_x = static_cast<unsigned>(pixel_x);
                    const auto bounded_y = static_cast<unsigned>(pixel_y);
                    if (bounded_x < width_ && bounded_y < height_)
                        put(bounded_x, bounded_y, static_cast<std::uint32_t>(color));
                }
            }
        }
    }
}

void Canvas::triangle(unsigned center_x, unsigned top, unsigned half_width, unsigned height,
                      Color color) noexcept
{
    if (height == 0 || center_x >= width_)
        return;

    for (unsigned row = 0; row < height; ++row)
    {
        const unsigned half = row * half_width / height;
        const unsigned left = half > center_x ? 0 : center_x - half;
        const unsigned right = half >= width_ - center_x ? width_ : center_x + half + 1;
        fill(left, top + row, right - left, 1, color);
    }
}

void Canvas::text(unsigned x, unsigned y, std::string_view value, unsigned scale,
                  Color color) noexcept
{
    for (const char character : value)
    {
        const auto rows = glyph_rows(character);
        for (unsigned row = 0; row < rows.size(); ++row)
        {
            for (unsigned column = 0; column < 5; ++column)
            {
                if ((rows[row] & (1U << (4 - column))) != 0)
                    fill(x + column * scale, y + row * scale, scale, scale, color);
            }
        }
        x += 6 * scale;
        if (x >= width_)
            return;
    }
}

void Canvas::blit(const std::uint32_t *source, unsigned source_width, unsigned source_height,
                  unsigned x, unsigned y) noexcept
{
    if (source == nullptr || x >= width_ || y >= height_)
        return;
    drawn_ = true;
    const unsigned columns = source_width > width_ - x ? width_ - x : source_width;
    const unsigned rows = source_height > height_ - y ? height_ - y : source_height;
    // The frame buffer is tiled (see tiled_byte_offset): every pixel goes through the
    // same addressing the shape and text drawing uses. A linear row copy scrambles.
    for (unsigned row = 0; row < rows; ++row)
    {
        const std::uint32_t *line = source + static_cast<std::size_t>(row) * source_width;
        for (unsigned column = 0; column < columns; ++column)
            put(x + column, y + row, line[column]);
    }
}

void Canvas::blit_scaled(const std::uint32_t *source, unsigned source_width, unsigned source_height,
                         unsigned dst_x, unsigned dst_y, unsigned dst_width, unsigned dst_height) noexcept
{
    if (source == nullptr || source_width == 0 || source_height == 0 || dst_width == 0 || dst_height == 0)
        return;
    if (dst_x >= width_ || dst_y >= height_)
        return;
    drawn_ = true;
    const unsigned out_w = dst_width > width_ - dst_x ? width_ - dst_x : dst_width;
    const unsigned out_h = dst_height > height_ - dst_y ? height_ - dst_y : dst_height;
    // Precompute the source column for each destination column once; reuse per row.
    static unsigned sx[max_output_width];
    for (unsigned column = 0; column < out_w; ++column)
        sx[column] = column * source_width / dst_width;
    auto *bytes = reinterpret_cast<std::uint8_t *>(pixels_);
    const unsigned blocks_per_row = blocks_per_row_;
    for (unsigned row = 0; row < out_h; ++row)
    {
        const unsigned srow = row * source_height / dst_height;
        const std::uint32_t *line = source + static_cast<std::size_t>(srow) * source_width;
        const unsigned py = dst_y + row;
        for (unsigned column = 0; column < out_w; ++column)
            *reinterpret_cast<std::uint32_t *>(
                bytes + tiled_byte_offset(dst_x + column, py, blocks_per_row)) = line[sx[column]];
    }
}

void read_asset_text(const char *path, std::span<char> destination,
                     std::string_view fallback) noexcept
{
    copy_message(destination, fallback);
    File descriptor{open(path, 0)};
    if (!descriptor.valid() || destination.empty())
        return;

    const long count = read(descriptor.get(), destination.data(), destination.size() - 1);
    if (count <= 0)
        return;

    std::size_t length = static_cast<std::size_t>(count);
    while (length > 0 && (destination[length - 1] == '\r' || destination[length - 1] == '\n'))
        --length;
    destination[length] = '\0';
}

Size display_size() noexcept
{
    return {display_width.load(std::memory_order_relaxed),
            display_height.load(std::memory_order_relaxed)};
}

void request_output_size(Size size) noexcept
{
    requested_width.store(size.width, std::memory_order_relaxed);
    requested_height.store(size.height, std::memory_order_relaxed);
}

[[noreturn]] void run(DrawScene draw, std::string_view ready_message) noexcept
{
    detail::present(draw, ready_message, false);
}

[[noreturn]] void run_frames(DrawScene draw, std::string_view ready_message) noexcept
{
    detail::present(draw, ready_message, true);
}

namespace
{
// A pair of frame buffers of one size, registered with VideoOut as one buffer set: set n
// holds buffer indices 2n and 2n+1. Set 0 is the 1920x1080 the menus draw at; a larger
// output size gets its own set the first time it is requested. Sets are never unregistered
// (nothing in flight to wait out), and switching between them is just a flip to a buffer of
// another set, so the stream can come and go without touching what is on screen.
struct OutputSet
{
    Size size;
    std::size_t buffer_bytes;
    std::uint8_t *memory;
};

constexpr int max_output_sets = 4;
std::array<OutputSet, max_output_sets> output_sets{};
int output_set_count = 0;
// Set when flips to a larger set keep being refused: 1920x1080 from then on.
bool larger_sets_refused = false;

[[nodiscard]] Canvas set_canvas(const OutputSet &set, std::size_t buffer) noexcept
{
    return detail::make_canvas(
        reinterpret_cast<std::uint32_t *>(set.memory + buffer * set.buffer_bytes), set.size);
}

// What the next frame should be drawn at: the request, but never below the menus' 1920x1080
// and never past what the scaler's tables hold.
[[nodiscard]] Size wanted_output_size() noexcept
{
    unsigned width = requested_width.load(std::memory_order_relaxed);
    unsigned height = requested_height.load(std::memory_order_relaxed);
    if (width <= menu_width && height <= menu_height)
        return {menu_width, menu_height};
    width = width < menu_width ? menu_width : (width > max_output_width ? max_output_width : width);
    height = height < menu_height ? menu_height
                                  : (height > max_output_height ? max_output_height : height);
    return {width, height};
}

// Map and register one more buffer set; returns its index, or -1 (logged) if VideoOut or
// direct memory refuses it.
int add_output_set(std::int32_t video, Size size) noexcept
{
    if (output_set_count == max_output_sets)
        return -1;
    const std::size_t bytes = buffer_bytes(size);
    const std::size_t total = bytes * 2;
    const auto pool_size = static_cast<std::int64_t>(sceKernelGetDirectMemorySize());
    std::int64_t physical_address = 0;
    int result = sceKernelAllocateDirectMemory(0, pool_size, total, memory_alignment,
                                               memory_type_wc_garlic, &physical_address);
    if (result < 0)
    {
        slp::log("video out: %ux%u: direct-memory allocation of %zu bytes failed 0x%x", size.width,
                 size.height, total, static_cast<unsigned>(result));
        return -1;
    }
    void *mapped = nullptr;
    result = sceKernelMapDirectMemory(&mapped, total, map_protection, 0, physical_address,
                                      memory_alignment);
    if (result < 0)
    {
        slp::log("video out: %ux%u: direct-memory mapping failed 0x%x", size.width, size.height,
                 static_cast<unsigned>(result));
        (void)sceKernelReleaseDirectMemory(physical_address, total);
        return -1;
    }

    const int index = output_set_count;
    OutputSet &set = output_sets[static_cast<std::size_t>(index)];
    set = {size, bytes, static_cast<std::uint8_t *>(mapped)};
    for (std::size_t buffer = 0; buffer < 2; ++buffer)
        set_canvas(set, buffer).clear(Color::background);
    flush_range(mapped, total);

    std::array<VideoBuffer, 2> buffers{{
        {set.memory, nullptr, nullptr, nullptr},
        {set.memory + bytes, nullptr, nullptr, nullptr},
    }};
    VideoAttribute attribute{};
    // Tiling mode 0 is the one that scans out this CPU-written buffer correctly
    // (mode 1 gives a black screen on the console).
    sceVideoOutSetBufferAttribute2(&attribute, pixel_format_rgba8_srgb, 0, size.width, size.height,
                                   0, 0, 0);
    result = sceVideoOutRegisterBuffers2(video, index, index * 2, buffers.data(),
                                         static_cast<std::int32_t>(buffers.size()), &attribute, 0,
                                         nullptr);
    if (result < 0)
    {
        slp::log("video out: %ux%u: buffer registration (set %d) failed 0x%x", size.width,
                 size.height, index, static_cast<unsigned>(result));
        (void)sceKernelMunmap(mapped, total);
        (void)sceKernelReleaseDirectMemory(physical_address, total);
        set = {};
        return -1;
    }
    ++output_set_count;
    slp::log("video out: registered %ux%u frame buffers as set %d (%zu bytes each)", size.width,
             size.height, index, bytes);
    return index;
}

// The set to draw the next frame into, registering it if this size is new. Falls back to the
// current set when a size cannot be had, and does not retry that size.
int choose_output_set(std::int32_t video, int current) noexcept
{
    static Size refused{0, 0};
    if (larger_sets_refused)
        return 0;
    const Size want = wanted_output_size();
    const Size have = output_sets[static_cast<std::size_t>(current)].size;
    if (want.width == have.width && want.height == have.height)
        return current;
    for (int index = 0; index < output_set_count; ++index)
    {
        const Size size = output_sets[static_cast<std::size_t>(index)].size;
        if (size.width == want.width && size.height == want.height)
        {
            slp::log("video out: drawing at %ux%u (set %d)", size.width, size.height, index);
            return index;
        }
    }
    if (want.width == refused.width && want.height == refused.height)
        return current;
    const int added = add_output_set(video, want);
    if (added < 0)
    {
        refused = want;
        return current;
    }
    slp::log("video out: drawing at %ux%u (set %d)", want.width, want.height, added);
    return added;
}
} // namespace

[[noreturn]] void detail::present(DrawScene draw, std::string_view ready_message,
                                  bool every_frame) noexcept
{
    if (!verify_unique_ownership())
        halt("Hello World: unique ownership failed");
    if (draw == nullptr)
        halt("Hello World: scene callback missing");

    (void)sceSystemServiceHideSplashScreen();
    const int video = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (video < 0)
        halt("Hello World: sceVideoOutOpen failed");

    // Ask for 120 Hz output when the panel and the system setting allow it. A PS5 title runs
    // at 60 Hz until it requests a high-refresh mode, which is why the stream could never show
    // 120 fps; once this takes, sceVideoOutWaitVblank fires ~120x/s, the app measures that and
    // advertises 119.88 Hz to the host, and the host's Remote Play setting decides the rest.
    // Must come before SetFlipRate / RegisterBuffers2 (no flips pending). The title also has
    // to declare the capability in param.json (attribute3 bit 0x80040) or this is refused.
    // Unsupported panel or setting -> stay at 60 Hz, silently.
    {
        constexpr std::uint64_t k_output_mode_120hz = 0xF;
        const int supported = sceVideoOutIsOutputSupported(video, k_output_mode_120hz, nullptr, nullptr, 0);
        // Sources disagree on whether IsOutputSupported returns >0 or >=0 for "yes", so let
        // ConfigureOutput's own return code be the authority: attempt it unless the query hard
        // errored (negative). A refusal (e.g. 0x80290016 unsupported) just leaves us at 60.
        int configured = -1;
        if (supported >= 0)
            configured = sceVideoOutConfigureOutput(video, k_output_mode_120hz, nullptr, nullptr, 0);
        slp::log("video out: 120 Hz isSupported rc=0x%x, configure rc=0x%x -> %s",
                 static_cast<unsigned>(supported), static_cast<unsigned>(configured),
                 configured == 0 ? "120 Hz output requested" : "staying at 60 Hz (panel/system setting)");
    }

    slp::log("video out: direct memory %zu MiB", sceKernelGetDirectMemorySize() >> 20);
    (void)sceVideoOutSetFlipRate(video, 0);
    if (add_output_set(video, {menu_width, menu_height}) != 0)
        halt("Hello World: buffer registration failed");

    const OutputSet &menu = output_sets[0];
    {
        Canvas first = set_canvas(menu, 0);
        Canvas second = set_canvas(menu, 1);
        draw(first);
        draw(second);
        flush_range(menu.memory, menu.buffer_bytes * 2);
    }
    if (sceVideoOutSubmitFlip(video, 0, 1, 1) < 0)
        halt("Hello World: initial flip failed");

    (void)sceVideoOutWaitVblank(video);
    {
        // The accepted output rate is only reported once a frame has been presented. The
        // full size is the output mode (what the TV is sent), whatever the buffers' size.
        SceVideoOutResolutionStatus status{};
        const int rc = sceVideoOutGetResolutionStatus(video, &status);
        slp::log("video out: resolution status rc=0x%x full %ux%u pane %ux%u refresh id %llu "
                 "(3 = 59.94 Hz, 13 = 119.88 Hz)",
                 static_cast<unsigned>(rc), status.fullWidth, status.fullHeight, status.paneWidth,
                 status.paneHeight, static_cast<unsigned long long>(status.refreshRate));
        if (rc == 0 && status.fullWidth >= 640 && status.fullHeight >= 480 &&
            status.fullWidth <= 8192 && status.fullHeight <= 8192)
        {
            display_width.store(status.fullWidth, std::memory_order_relaxed);
            display_height.store(status.fullHeight, std::memory_order_relaxed);
        }
    }
    notify(ready_message);

    // Each frame is drawn whole into the buffer that isn't on screen, then shown. A buffer of
    // another set is never on screen, so switching sets needs no more care than that.
    if (every_frame)
    {
        int current = 0;
        int refused_flips = 0;
        for (std::int64_t frame = 2;; ++frame)
        {
            current = choose_output_set(video, current);
            const OutputSet &set = output_sets[static_cast<std::size_t>(current)];
            const std::size_t back = static_cast<std::size_t>(frame & 1) ^ 1U;
            Canvas canvas = set_canvas(set, back);
            {
                const slp::timing::Scope timing{slp::timing::draw};
                draw(canvas);
            }
            // A frame the scene left alone (the stream with no new picture) needs no flush.
            if (canvas.drawn_)
            {
                const slp::timing::Scope timing{slp::timing::flush};
                flush_range(set.memory + back * set.buffer_bytes, canvas.bytes_);
            }
            const int flipped = sceVideoOutSubmitFlip(
                video, current * 2 + static_cast<std::int32_t>(back), 1, frame);
            if (flipped < 0)
                (void)sceKernelUsleep(4000); // the previous flip is still queued
            // A flip to another set's buffer should be as good as any other; if VideoOut keeps
            // refusing them anyway, stop using the larger sets rather than freeze the picture.
            refused_flips = flipped < 0 && current != 0 ? refused_flips + 1 : 0;
            if (refused_flips == 60)
            {
                slp::log("video out: flips to the %ux%u set keep failing (0x%x), using %ux%u",
                         set.size.width, set.size.height, static_cast<unsigned>(flipped),
                         menu_width, menu_height);
                larger_sets_refused = true;
                current = 0;
                refused_flips = 0;
            }
            (void)sceVideoOutWaitVblank(video);
        }
    }

    // Returning from main or calling exit crashes this launch context.
    for (;;)
        (void)sceKernelUsleep(1000000);
}
} // namespace ps5::demo
