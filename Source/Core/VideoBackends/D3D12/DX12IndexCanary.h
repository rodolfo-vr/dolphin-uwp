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

  ComPtr<ID3D12RootSignature> m_root_signature;
  ComPtr<ID3D12PipelineState> m_pipeline;
  ComPtr<ID3D12Resource> m_indices;
  ComPtr<ID3D12Resource> m_seen;
  ComPtr<ID3D12Resource> m_zeros;
  ComPtr<ID3D12Resource> m_readback;
  const u32* m_readback_pointer = nullptr;
  D3D12_INDEX_BUFFER_VIEW m_index_view = {};
  std::vector<u32> m_expected;
  std::vector<std::string> m_notes;
  std::vector<size_t> m_slot_notes;
  std::vector<std::string> m_previous_notes;
  u32 m_reports = 0;
  u64 m_lists = 0;
  bool m_finished = false;
};
}  // namespace DX12
