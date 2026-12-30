// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "VideoBackends/D3D12/Common.h"

namespace DX12
{
// Finds the command after which the GPU no longer reads index lists correctly: known lists are
// drawn between the draws of the game, and the vertex shader writes down the indices it gets.
class IndexCanary
{
public:
  bool Create();
  bool IsActive() const { return m_pipeline != nullptr && !m_finished; }

  // What the command list contains, for the report
  void Note(std::string text);
  // Draws the known list. The caller has to set all of its state again.
  void Draw(ID3D12GraphicsCommandList* list);
  // Before the command list is closed
  void RecordResults(ID3D12GraphicsCommandList* list);
  // After the GPU has finished it
  void CheckResults(u64 command_list);

private:
  static constexpr u32 MAX_SLOTS = 250;
  static constexpr u32 SLOT_SIZE = 4096;
  static constexpr u32 NUM_INDICES = 600;
  static constexpr u32 NUM_FEW_INDICES = 60;

  // Ways to draw a list. One check after the other takes the next one.
  enum Way : u32
  {
    WAY_ALIGNED,     // 16 bit indices, start at a multiple of 256 bytes
    WAY_MISALIGNED,  // 16 bit indices that start elsewhere
    WAY_FEW,         // only 60 of them
    WAY_32_BIT,      // 32 bit indices
    WAY_GPU_MEMORY,  // 16 bit indices in GPU memory
    WAY_NO_INDICES,  // drawn without a list, shows whether the check itself is right
    NUM_WAYS
  };
  struct Result
  {
    u32 checks = 0;
    u32 wrong = 0;
    u32 missing = 0;
    u32 foreign = 0;
    u32 reports = 0;
  };

  ComPtr<ID3D12RootSignature> m_root_signature;
  ComPtr<ID3D12PipelineState> m_pipeline;
  ComPtr<ID3D12Resource> m_indices;
  ComPtr<ID3D12Resource> m_seen;
  ComPtr<ID3D12Resource> m_zeros;
  ComPtr<ID3D12Resource> m_readback;
  const u32* m_readback_pointer = nullptr;
  ComPtr<ID3D12Resource> m_gpu_indices;
  bool m_gpu_indices_ready = false;
  std::vector<u32> m_expected;
  std::vector<u32> m_expected_few;
  std::vector<u32> m_expected_sequence;
  std::vector<u32> m_slot_ways;
  Result m_results[NUM_WAYS];
  u32 m_next_way = 0;
  std::vector<std::string> m_notes;
  std::vector<size_t> m_slot_notes;
  u64 m_lists = 0;
  bool m_finished = false;
};
}  // namespace DX12
