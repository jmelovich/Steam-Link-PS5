/*
 * Steam-Link-PS5 - Per-stage timing of the picture path, for measuring what a
 * stream resolution costs on the console.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Each stage (decode, convert, blit, draw, flush) accumulates its samples from
 * whichever thread runs it; the session reporter takes a snapshot every couple
 * of seconds and logs one line. Header-only and lock-free, so the renderer can
 * record without linking anything new (the host unit tests build it alone).
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <time.h>

namespace slp::timing
{
enum Stage
{
    decode,  // sceVideodec2Decode (+ Flush), per access unit
    convert, // NV12 -> RGBA on the worker pool, per picture
    blit,    // scaling a picture into the tiled frame buffer, per picture shown
    draw,    // the whole draw callback, per vblank
    flush,   // the cache flush of the drawn frame buffer, per vblank
    stage_count,
};

inline constexpr const char *stage_names[stage_count] = {"decode", "convert", "blit", "draw",
                                                         "flush"};

struct Accumulator
{
    std::atomic<std::uint64_t> total_us{0};
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> max_us{0};
    std::atomic<std::uint64_t> over{0};
};

inline Accumulator stages[stage_count];
// A sample longer than this missed its frame. The display's refresh period by default; the
// application sets it from the measured vblank rate.
inline std::atomic<std::uint32_t> budget_us{16667};

inline std::uint64_t now_us() noexcept
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000u +
           static_cast<std::uint64_t>(ts.tv_nsec) / 1000u;
}

inline void record(Stage stage, std::uint64_t elapsed_us) noexcept
{
    Accumulator &a = stages[stage];
    a.total_us.fetch_add(elapsed_us, std::memory_order_relaxed);
    a.samples.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t seen = a.max_us.load(std::memory_order_relaxed);
    while (elapsed_us > seen &&
           !a.max_us.compare_exchange_weak(seen, elapsed_us, std::memory_order_relaxed))
    {
    }
    if (elapsed_us > budget_us.load(std::memory_order_relaxed))
        a.over.fetch_add(1, std::memory_order_relaxed);
}

// Times one scope into a stage.
class Scope final
{
  public:
    explicit Scope(Stage stage) noexcept : stage_{stage}, start_{now_us()}
    {
    }
    ~Scope()
    {
        record(stage_, now_us() - start_);
    }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

  private:
    Stage stage_;
    std::uint64_t start_;
};

struct Summary
{
    std::uint64_t samples, avg_us, max_us, over;
};

// Read and reset one stage (the reporter's interval).
inline Summary take(Stage stage) noexcept
{
    Accumulator &a = stages[stage];
    const std::uint64_t total = a.total_us.exchange(0, std::memory_order_relaxed);
    const std::uint64_t samples = a.samples.exchange(0, std::memory_order_relaxed);
    return {samples, samples ? total / samples : 0, a.max_us.exchange(0, std::memory_order_relaxed),
            a.over.exchange(0, std::memory_order_relaxed)};
}
} // namespace slp::timing
