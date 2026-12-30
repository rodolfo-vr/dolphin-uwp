// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <utility>

#include "Common/CommonTypes.h"
#include "VideoBackends/D3D12/Common.h"

namespace DX12
{
class StreamBuffer
{
public:
  StreamBuffer();
  ~StreamBuffer();

  bool AllocateBuffer(u32 size);

  ID3D12Resource* GetBuffer() const { return m_buffer; }
  D3D12_GPU_VIRTUAL_ADDRESS GetGPUPointer() const { return m_gpu_pointer; }
  u8* GetHostPointer() const { return m_host_pointer; }
  u8* GetCurrentHostPointer() const { return m_host_pointer + m_current_offset; }
  D3D12_GPU_VIRTUAL_ADDRESS GetCurrentGPUPointer() const
  {
    return m_gpu_pointer + m_current_offset;
  }
  u32 GetSize() const { return m_size; }
  u32 GetCurrentOffset() const { return m_current_offset; }
  bool ReserveMemory(u32 num_bytes, u32 alignment);
  void CommitMemory(u32 final_num_bytes);

  // Bits of Video_Hacks.XboxUploadHeap
  static constexpr int XBOX_WRITE_BACK = 1;
  static constexpr int XBOX_PREFAULT = 2;
  static constexpr int XBOX_FLUSH_LINES = 4;
  static constexpr int XBOX_WAIT_FOR_GPU = 8;
  static constexpr int XBOX_MOVE_ADDRESSES = 16;
  static constexpr int XBOX_SEPARATE_LISTS = 32;
  static constexpr int XBOX_CACHE_BARRIER = 64;
  static constexpr int XBOX_REPLACE_AFTER_STALL = 128;
  static constexpr int XBOX_WARM_UP = 2048;
  static constexpr int XBOX_RESIDENT = 4096;
  // For comparisons: make every texture table and every copy of the pixel constants anew
  static constexpr int XBOX_NO_TABLE_CACHE = 8192;
  static constexpr int XBOX_NO_CONSTANTS_CACHE = 16384;
  static constexpr int XBOX_NO_DESCRIPTOR_FILL = 32768;

  // Replaces the buffer by a new one. The old one is released when the GPU is done with it.
  bool Recreate();

  // Ends the access of the CPU to the buffer and starts it again. True when the address is the same.
  bool Remap();

private:
  int m_xbox_flags = 0;
  u64 m_last_reserve_fence = 0;
  void UpdateCurrentFencePosition();
  // Lets the GPU read the whole buffer once and waits for it.
  void WarmUp();
  void UpdateGPUPosition();

  // Waits for as many fences as needed to allocate num_bytes bytes from the buffer.
  bool WaitForClearSpace(u32 num_bytes);

  u32 m_size = 0;
  u32 m_current_offset = 0;
  u32 m_current_gpu_position = 0;
  u32 m_last_allocation_size = 0;

  ID3D12Resource* m_buffer = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS m_gpu_pointer = {};
  u8* m_host_pointer = nullptr;

  // List of fences and the corresponding positions in the buffer
  std::deque<std::pair<u64, u32>> m_tracked_fences;
};

}  // namespace DX12
