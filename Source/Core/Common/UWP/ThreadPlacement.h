// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

namespace Common::UWP
{
enum class ThreadRole
{
  CPU,
  Video,
};

// The Xbox One has two clusters of four cores, each with its own L2 cache. Pins the calling thread
// to one core. mode 0: leave it to the system, 1: CPU and video thread in the same cluster,
// 2: in different clusters, 3: no pinning, only a higher priority.
void PlaceCurrentThread(ThreadRole role, int mode);
}  // namespace Common::UWP
