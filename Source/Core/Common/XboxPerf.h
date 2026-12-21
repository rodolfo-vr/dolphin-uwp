// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "Common/CommonTypes.h"

// Counters for the once-per-second performance log (Core.XboxPerfLog). They only ever grow; the
// log prints the difference to the previous line.
namespace Common::XboxPerf
{
struct Counters
{
  std::atomic<u64> draw_calls{};
  std::atomic<u64> efb_peeks{};
  std::atomic<u64> command_lists{};
  std::atomic<u64> readback_waits{};
  std::atomic<u64> readback_wait_us{};
  std::atomic<u64> fence_waits{};
  std::atomic<u64> fence_wait_us{};
  std::atomic<u64> pipelines{};
  std::atomic<u64> pipeline_us{};
  std::atomic<u64> input_updates{};
  std::atomic<u64> input_us{};
  // Gauges, in MiB
  std::atomic<u64> gpu_memory_used{};
  std::atomic<u64> gpu_memory_budget{};
};
inline Counters g_counters;

inline void Add(std::atomic<u64>& counter, u64 value = 1)
{
  counter.fetch_add(value, std::memory_order_relaxed);
}

class ScopedTimer
{
public:
  ScopedTimer(std::atomic<u64>& count, std::atomic<u64>& microseconds)
      : m_microseconds(microseconds), m_start(std::chrono::steady_clock::now())
  {
    Add(count);
  }
  ~ScopedTimer()
  {
    Add(m_microseconds, std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - m_start)
                            .count());
  }
  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
  std::atomic<u64>& m_microseconds;
  std::chrono::steady_clock::time_point m_start;
};
}  // namespace Common::XboxPerf
