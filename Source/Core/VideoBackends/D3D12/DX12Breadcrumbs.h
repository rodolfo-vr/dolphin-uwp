// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include <d3d12.h>
#include <wrl/client.h>

#include "Common/CommonTypes.h"

class AbstractPipeline;
class AbstractShader;

namespace DX12
{
// Finds the command that hangs the GPU. The GPU writes a number before and after every command, the
// CPU remembers what the numbers stand for. Switched on by XboxUploadHeap bit 256.
class Breadcrumbs
{
public:
  static constexpr int XBOX_BREADCRUMBS = 256;

  // Before the device is created: asks the system to collect data about a removed device.
  static void EnableSystemData(PFN_D3D12_GET_DEBUG_INTERFACE get_debug_interface);

  void Create(ID3D12Device* device);
  bool IsActive() const { return m_buffer != nullptr; }
  u32 GetNumber() const { return m_number; }
  static void SaveShader(const AbstractShader* shader, const char* name);

  struct Entry
  {
    const char* what = "";
    u64 list = 0;
    const AbstractPipeline* pipeline = nullptr;
    u32 first = 0;
    u32 count = 0;
    u32 base = 0;
    D3D12_VIEWPORT viewport = {};
    D3D12_RECT scissor = {};
    u32 target_width = 0;
    u32 target_height = 0;
    std::string text;
  };
  void Begin(ID3D12GraphicsCommandList* list, Entry entry);
  void End(ID3D12GraphicsCommandList* list);

  // Writes the commands around the hang to the log, once.
  void Report(ID3D12Device* device);

private:
  void Write(ID3D12GraphicsCommandList* list, u32 slot, D3D12_WRITEBUFFERIMMEDIATE_MODE mode);

  Microsoft::WRL::ComPtr<ID3D12Resource> m_buffer;
  volatile u32* m_values = nullptr;
  std::array<Entry, 8192> m_entries;
  u32 m_number = 0;
  bool m_reported = false;
};
}  // namespace DX12
