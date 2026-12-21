// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/UWP/ThreadPlacement.h"

#include <algorithm>
#include <functional>
#include <map>
#include <vector>

#include <Windows.h>

#include "Common/Logging/Log.h"

namespace Common::UWP
{
void PlaceCurrentThread(ThreadRole role, int mode)
{
  if (mode == 0)
    return;

  const char* const name = role == ThreadRole::CPU ? "CPU" : "Video";
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

  ULONG length = 0;
  GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
  std::vector<BYTE> buffer(length);
  if (length == 0 ||
      !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
                                  length, &length, GetCurrentProcess(), 0))
  {
    WARN_LOG_FMT(COMMON, "Thread placement: no CPU set information ({})", GetLastError());
    return;
  }

  // Cores by L2 cache, the ones reserved for this app first.
  std::map<u32, std::vector<ULONG>> clusters;
  for (int pass = 0; pass < 2; ++pass)
  {
    for (ULONG offset = 0; offset < length;)
    {
      const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(&buffer[offset]);
      offset += info->Size;
      if (info->Type != CpuSetInformation)
        continue;
      const auto& set = info->CpuSet;
      const bool reserved = set.Allocated && set.AllocatedToTargetProcess;
      if (pass == 0)
      {
        NOTICE_LOG_FMT(COMMON, "CPU set {}: core {}, cache {}, flags {:#x}, reserved {}", set.Id,
                       set.CoreIndex, set.LastLevelCacheIndex, set.AllFlags, reserved);
      }
      if (reserved == (pass == 0) && !(set.Allocated && !set.AllocatedToTargetProcess))
        clusters[set.LastLevelCacheIndex].push_back(set.Id);
    }
  }
  if (mode == 3 || clusters.empty())
    return;

  // Largest cluster first.
  std::vector<std::vector<ULONG>> sorted;
  for (auto& [cache, ids] : clusters)
    sorted.push_back(ids);
  std::ranges::stable_sort(sorted, std::greater{}, &std::vector<ULONG>::size);

  ULONG id = sorted[0][0];
  if (role == ThreadRole::Video)
  {
    if (mode == 2 && sorted.size() > 1)
      id = sorted[1][0];
    else if (sorted[0].size() > 1)
      id = sorted[0][1];
  }
  const BOOL result = SetThreadSelectedCpuSets(GetCurrentThread(), &id, 1);
  NOTICE_LOG_FMT(COMMON, "{} thread placed on CPU set {} (mode {}): {}", name, id, mode,
                 result ? "ok" : "failed");
}
}  // namespace Common::UWP
