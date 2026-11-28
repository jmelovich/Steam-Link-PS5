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
#include <immintrin.h>
#include <memory>
#include <new>
#include <pthread.h>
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
// pixel's place inside its block is the XOR of the x and y patterns below, and the blocks
// run in rows of ceil(width / 128). Only that row length depends on the frame size.
//
// The low six bits are (y & 3) * 16 + (x & 3) * 4 and nothing else feeds them, so each
// 64-byte line holds a 4x4-pixel quad, row by row; the scaler leans on that.
[[nodiscard]] constexpr std::uint32_t tile_x_bits(unsigned x) noexcept
{
    return ((x << 2) & 0xcU) ^ ((x << 5) & 0x380U) ^ ((x << 4) & 0x400U) ^ ((x << 6) & 0x800U) ^
           ((x << 9) & 0xa000U);
}

[[nodiscard]] constexpr std::uint32_t tile_y_bits(unsigned y) noexcept
{
    return ((y << 4) & 0x70U) ^ ((y << 5) & 0xf00U) ^ ((y << 9) & 0x1000U) ^ ((y << 8) & 0x4000U);
}

[[nodiscard]] constexpr std::size_t tiled_byte_offset(unsigned x, unsigned y,
                                                      unsigned blocks_per_row) noexcept
{
    const std::uint32_t block_index = (y >> 7) * blocks_per_row + (x >> 7);

    return (static_cast<std::size_t>(block_index) << 16) + (tile_x_bits(x) ^ tile_y_bits(y));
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

// ---- the scaled blit -------------------------------------------------------------------
// The frame buffers are write-combined memory: stores skip the cache and are gathered per
// 64-byte line, which goes out in one burst when it is complete, or piecemeal when its
// combining buffer is wanted for another line. A line is a 4x4-pixel quad (see
// tile_x_bits), so drawing the picture a row at a time gives every line a quarter of its
// bytes per visit, and each visit leaves as a partial write. The blit instead writes quad
// by quad, each line whole and at once, with every address from per-column tables, and
// splits the quad rows across a small pool of persistent threads.
//
// Not done: converting a picture that already matches the output size straight into the
// tiled frame buffer, which would drop this pass altogether. The decoder's jitter buffer
// holds RGBA pictures and the presenter shows one per refresh, deduplicated per frame
// buffer; converting into the frame buffer would need one registered display buffer per
// jitter-buffer slot (33 MB each at 2160p) and a FIFO of buffer indices instead of
// pictures. With this blit down to a few milliseconds that redesign is not worth it yet.

struct BlitJob
{
    std::uint8_t *frame;
    const std::uint32_t *source;
    unsigned source_width;
    unsigned x0, x1, y0, y1; // the destination rectangle, [x0, x1) x [y0, y1)
    unsigned blocks_per_row;
    const std::uint32_t *source_column; // per destination column from x0: its source column
    const std::uint32_t *source_row;    // per destination row from y0: its source row
    const std::uint32_t *quad_x_bits;   // per quad column from x0 / 4: block column + x bits
    bool unscaled_x;                    // source_column[i] == i: copy, do not pick
    unsigned first_quad_row, quad_rows;
    unsigned bands;
};

void blit_quad_rows(const BlitJob &job, unsigned first, unsigned end) noexcept
{
    const unsigned first_quad_column = job.x0 >> 2;
    const unsigned end_quad_column = (job.x1 + 3) >> 2;
    for (unsigned quad_row = first; quad_row < end; ++quad_row)
    {
        const unsigned top = quad_row << 2;
        const std::uint32_t *lines[4];
        bool whole_rows = true;
        for (unsigned row = 0; row < 4; ++row)
        {
            const unsigned y = top + row;
            if (y >= job.y0 && y < job.y1)
            {
                lines[row] = job.source + static_cast<std::size_t>(job.source_row[y - job.y0]) *
                                              job.source_width;
            }
            else
            {
                lines[row] = nullptr;
                whole_rows = false;
            }
        }
        std::uint8_t *const row_base =
            job.frame + (static_cast<std::size_t>((top >> 7) * job.blocks_per_row) << 16);
        const std::uint32_t y_bits = tile_y_bits(top);
        for (unsigned quad_column = first_quad_column; quad_column < end_quad_column; ++quad_column)
        {
            const unsigned left = quad_column << 2;
            auto *line = reinterpret_cast<std::uint32_t *>(
                row_base + (job.quad_x_bits[quad_column - first_quad_column] ^ y_bits));
            if (whole_rows && left >= job.x0 && left + 4 <= job.x1)
            {
                // The whole line, in four 16-byte stores back to back.
                const unsigned column = left - job.x0;
                if (job.unscaled_x)
                {
                    for (unsigned row = 0; row < 4; ++row)
                        _mm_store_si128(reinterpret_cast<__m128i *>(line + row * 4),
                                        _mm_loadu_si128(reinterpret_cast<const __m128i *>(
                                            lines[row] + column)));
                }
                else
                {
                    const std::uint32_t s0 = job.source_column[column];
                    const std::uint32_t s1 = job.source_column[column + 1];
                    const std::uint32_t s2 = job.source_column[column + 2];
                    const std::uint32_t s3 = job.source_column[column + 3];
                    for (unsigned row = 0; row < 4; ++row)
                    {
                        const std::uint32_t *source = lines[row];
                        _mm_store_si128(reinterpret_cast<__m128i *>(line + row * 4),
                                        _mm_set_epi32(static_cast<int>(source[s3]),
                                                      static_cast<int>(source[s2]),
                                                      static_cast<int>(source[s1]),
                                                      static_cast<int>(source[s0])));
                    }
                }
                continue;
            }
            // A quad on the rectangle's edge: only the pixels inside it.
            for (unsigned row = 0; row < 4; ++row)
            {
                if (lines[row] == nullptr)
                    continue;
                for (unsigned x = left; x < left + 4; ++x)
                {
                    if (x >= job.x0 && x < job.x1)
                        line[row * 4 + (x & 3U)] = lines[row][job.source_column[x - job.x0]];
                }
            }
        }
    }
}

// One band of the job's quad rows. The stores are drained before the band is reported done:
// a write-combined store is not ordered with the unlock that hands the frame on.
void blit_band(const BlitJob &job, unsigned band) noexcept
{
    const unsigned per_band = (job.quad_rows + job.bands - 1) / job.bands;
    const unsigned first = per_band * band;
    if (first < job.quad_rows)
    {
        const unsigned end = first + per_band < job.quad_rows ? first + per_band : job.quad_rows;
        blit_quad_rows(job, job.first_quad_row + first, job.first_quad_row + end);
    }
    __asm__ volatile("sfence" ::: "memory");
}

// The presenting thread takes band 0 and these threads the rest. Persistent: a job is a
// generation bump, the same pattern as the decoder's convert pool (video.cpp). Four, as the
// convert's workers may be busy with the next picture meanwhile and a title's threads share
// 13 cores.
constexpr unsigned blit_helpers = 4;
// Below this many pixels the hand-off costs more than it saves.
constexpr unsigned parallel_blit_pixels = 256 * 1024;

struct BlitPool
{
    pthread_t threads[blit_helpers]{};
    unsigned started = 0;
    bool tried = false;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
    pthread_cond_t done = PTHREAD_COND_INITIALIZER;
    std::uint64_t generation = 0;
    unsigned pending = 0;
    BlitJob job{};
};
BlitPool blit_pool;

void *blit_worker(void *argument)
{
    const auto band = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(argument));
    std::uint64_t seen = 0;
    for (;;)
    {
        pthread_mutex_lock(&blit_pool.mutex);
        while (blit_pool.generation == seen)
            pthread_cond_wait(&blit_pool.wake, &blit_pool.mutex);
        seen = blit_pool.generation;
        const BlitJob job = blit_pool.job;
        pthread_mutex_unlock(&blit_pool.mutex);
        blit_band(job, band);
        pthread_mutex_lock(&blit_pool.mutex);
        if (--blit_pool.pending == 0)
            pthread_cond_signal(&blit_pool.done);
        pthread_mutex_unlock(&blit_pool.mutex);
    }
}

void blit_pool_start() noexcept
{
    if (blit_pool.tried)
        return;
    blit_pool.tried = true;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 64 * 1024);
    // A helper that fails to start leaves its band to the others.
    while (blit_pool.started < blit_helpers &&
           pthread_create(&blit_pool.threads[blit_pool.started], &attributes, blit_worker,
                          reinterpret_cast<void *>(std::uintptr_t{blit_pool.started + 1})) == 0)
        ++blit_pool.started;
    pthread_attr_destroy(&attributes);
    slp::log("video out: blit pool of %u threads", blit_pool.started + 1);
}

void blit_run(BlitJob job) noexcept
{
    if (job.quad_rows == 0)
        return;
    const bool parallel = (job.x1 - job.x0) * (job.y1 - job.y0) >= parallel_blit_pixels;
    if (parallel)
        blit_pool_start();
    job.bands = parallel ? blit_pool.started + 1 : 1;
    if (job.bands == 1)
    {
        blit_band(job, 0);
        return;
    }
    pthread_mutex_lock(&blit_pool.mutex);
    blit_pool.job = job;
    blit_pool.pending = blit_pool.started;
    ++blit_pool.generation;
    pthread_cond_broadcast(&blit_pool.wake);
    pthread_mutex_unlock(&blit_pool.mutex);
    blit_band(job, 0);
    pthread_mutex_lock(&blit_pool.mutex);
    while (blit_pool.pending > 0)
        pthread_cond_wait(&blit_pool.done, &blit_pool.mutex);
    pthread_mutex_unlock(&blit_pool.mutex);
}
} // namespace

Canvas detail::make_canvas(std::uint32_t *pixels, Size size) noexcept
{
    return Canvas{pixels, size.width, size.height, tiled_bytes(size)};
}

void Canvas::mark(unsigned x, unsigned y, unsigned width, unsigned height) noexcept
{
    // The blocks from the rectangle's first to its last, in memory order: every block it
    // touches lies between the two.
    const std::size_t begin = static_cast<std::size_t>((y >> 7) * blocks_per_row_ + (x >> 7)) << 16;
    const std::size_t end = static_cast<std::size_t>(((y + height - 1) >> 7) * blocks_per_row_ +
                                                     ((x + width - 1) >> 7) + 1)
                            << 16;
    if (dirty_end_ <= dirty_begin_)
    {
        dirty_begin_ = begin;
        dirty_end_ = end;
        return;
    }
    dirty_begin_ = begin < dirty_begin_ ? begin : dirty_begin_;
    dirty_end_ = end > dirty_end_ ? end : dirty_end_;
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

    const unsigned right = width > width_ - x ? width_ : x + width;
    const unsigned bottom = height > height_ - y ? height_ : y + height;
    if (right == x || bottom == y)
        return;
    mark(x, y, right - x, bottom - y);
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
    dirty_begin_ = 0;
    dirty_end_ = bytes_;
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
    {
        // The circle's bounding box, clipped to the frame.
        const unsigned left = center_x > radius ? center_x - radius : 0;
        const unsigned top = center_y > radius ? center_y - radius : 0;
        const unsigned right = center_x + radius + 1 < width_ ? center_x + radius + 1 : width_;
        const unsigned bottom = center_y + radius + 1 < height_ ? center_y + radius + 1 : height_;
        if (left >= right || top >= bottom)
            return;
        mark(left, top, right - left, bottom - top);
    }
    const int signed_radius = static_cast<int>(radius);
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
    // The frame buffer is tiled (see tiled_byte_offset), so this is the scaler at 1:1, which
    // copies whole quads when the sizes match.
    blit_scaled(source, source_width, source_height, x, y, source_width, source_height);
}

void Canvas::blit_scaled(const std::uint32_t *source, unsigned source_width, unsigned source_height,
                         unsigned dst_x, unsigned dst_y, unsigned dst_width, unsigned dst_height) noexcept
{
    if (source == nullptr || source_width == 0 || source_height == 0 || dst_width == 0 ||
        dst_height == 0)
        return;
    if (dst_x >= width_ || dst_y >= height_)
        return;
    const unsigned out_w = dst_width > width_ - dst_x ? width_ - dst_x : dst_width;
    const unsigned out_h = dst_height > height_ - dst_y ? height_ - dst_y : dst_height;
    mark(dst_x, dst_y, out_w, out_h);
    // The source column of each destination column, the source row of each destination row
    // and each quad column's share of the tiled address, rebuilt only when the geometry
    // changes. Only the presenting thread draws; the blit's helpers only read these.
    static std::uint32_t source_column[max_output_width];
    static std::uint32_t source_row[max_output_height];
    static std::uint32_t quad_x_bits[max_output_width / 4 + 2];
    static unsigned built[7] = {};
    const unsigned geometry[7] = {source_width, source_height, dst_x, dst_width,
                                  dst_height,   out_w,         out_h};
    if (std::memcmp(built, geometry, sizeof geometry) != 0)
    {
        for (unsigned column = 0; column < out_w; ++column)
            source_column[column] = column * source_width / dst_width;
        for (unsigned row = 0; row < out_h; ++row)
            source_row[row] = row * source_height / dst_height;
        for (unsigned left = dst_x & ~3U, index = 0; left < dst_x + out_w; left += 4, ++index)
            quad_x_bits[index] = ((left >> 7) << 16) | tile_x_bits(left);
        std::memcpy(built, geometry, sizeof geometry);
    }
    const unsigned first_quad_row = dst_y >> 2;
    blit_run({reinterpret_cast<std::uint8_t *>(pixels_), source, source_width, dst_x, dst_x + out_w,
              dst_y, dst_y + out_h, blocks_per_row_, source_column, source_row, quad_x_bits,
              source_width == dst_width, first_quad_row,
              ((dst_y + out_h + 3) >> 2) - first_quad_row, 1});
}

void Canvas::blend(const std::uint32_t *source, unsigned source_width, unsigned source_height,
                   int x, int y) noexcept
{
    if (source == nullptr)
        return;
    const int left = x < 0 ? 0 : x, top = y < 0 ? 0 : y;
    const int right = x + static_cast<int>(source_width) > static_cast<int>(width_)
                          ? static_cast<int>(width_)
                          : x + static_cast<int>(source_width);
    const int bottom = y + static_cast<int>(source_height) > static_cast<int>(height_)
                           ? static_cast<int>(height_)
                           : y + static_cast<int>(source_height);
    if (left >= right || top >= bottom)
        return;
    mark(static_cast<unsigned>(left), static_cast<unsigned>(top), static_cast<unsigned>(right - left),
         static_cast<unsigned>(bottom - top));
    auto *bytes = reinterpret_cast<std::uint8_t *>(pixels_);
    for (int row = top; row < bottom; ++row)
        for (int column = left; column < right; ++column)
        {
            const std::uint32_t pixel =
                source[static_cast<unsigned>(row - y) * source_width + static_cast<unsigned>(column - x)];
            const std::uint32_t alpha = pixel >> 24;
            if (alpha == 0)
                continue;
            auto *dst = reinterpret_cast<std::uint32_t *>(
                bytes + tiled_byte_offset(static_cast<unsigned>(column), static_cast<unsigned>(row),
                                          blocks_per_row_));
            if (alpha == 255)
            {
                *dst = pixel;
                continue;
            }
            const std::uint32_t below = *dst;
            std::uint32_t out = 0xff000000u;
            for (unsigned shift = 0; shift < 24; shift += 8)
            {
                const std::uint32_t a = (pixel >> shift) & 0xffu, b = (below >> shift) & 0xffu;
                out |= ((a * alpha + b * (255 - alpha)) / 255) << shift;
            }
            *dst = out;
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
            // Flush only the blocks the scene drew into: nothing when it left the frame alone
            // (the stream with no new picture), the picture's block rows when letterboxed.
            if (canvas.dirty_end_ > canvas.dirty_begin_)
            {
                const slp::timing::Scope timing{slp::timing::flush};
                flush_range(set.memory + back * set.buffer_bytes + canvas.dirty_begin_,
                            canvas.dirty_end_ - canvas.dirty_begin_);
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
