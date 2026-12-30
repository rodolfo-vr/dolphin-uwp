// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/D3D12/DX12IndexCanary.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <utility>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"

#include "VideoBackends/D3D12/DX12Context.h"
#include "VideoBackends/D3DCommon/D3DCommon.h"

namespace DX12
{
static constexpr char SHADER[] = R"(
RWByteAddressBuffer seen : register(u0);
cbuffer Constants : register(b0) { uint slot; };
float4 main(uint id : SV_VertexID) : SV_Position
{
  uint number;
  seen.InterlockedAdd(slot, 1, number);
  if (number < 1000)
    seen.Store(slot + 4 + number * 4, id);
  return float4(2.0, 2.0, 2.0, 1.0);
}
)";

static ComPtr<ID3D12Resource> CreateBuffer(D3D12_HEAP_TYPE type, u64 size,
                                           D3D12_RESOURCE_STATES state, bool uav = false)
{
  const D3D12_HEAP_PROPERTIES heap = {type};
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = size;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  ComPtr<ID3D12Resource> buffer;
  g_dx_context->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                     nullptr, IID_PPV_ARGS(&buffer));
  return buffer;
}

bool IndexCanary::Create()
{
  ID3D12Device* const device = g_dx_context->GetDevice();
  std::array<D3D12_ROOT_PARAMETER, 2> params = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.Num32BitValues = 1;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC root_desc = {};
  root_desc.NumParameters = static_cast<UINT>(params.size());
  root_desc.pParameters = params.data();
  if (!g_dx_context->SerializeRootSignature(root_desc, &m_root_signature))
    return false;

  // The compiler of the games' shaders translates GLSL and knows no buffers written by vertices.
  ComPtr<ID3DBlob> shader;
  ComPtr<ID3DBlob> errors;
  const HRESULT compiled =
      D3DCommon::d3d_compile(SHADER, sizeof(SHADER) - 1, nullptr, nullptr, nullptr, "main",
                             "vs_5_0", 0, 0, &shader, &errors);
  if (FAILED(compiled))
  {
    WARN_LOG_FMT(VIDEO, "CANARY shader: {}",
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
    return false;
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = m_root_signature.Get();
  desc.VS = {shader->GetBufferPointer(), shader->GetBufferSize()};
  desc.SampleMask = 0xffffffff;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.SampleDesc.Count = 1;
  const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipeline));
  NOTICE_LOG_FMT(VIDEO, "CANARY pipeline: {}", DX12HRWrap(hr));
  if (FAILED(hr))
    return false;

  constexpr u32 size = MAX_SLOTS * SLOT_SIZE;
  m_indices = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, 8192, D3D12_RESOURCE_STATE_GENERIC_READ);
  m_gpu_indices = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, 8192, D3D12_RESOURCE_STATE_COPY_DEST);
  m_zeros = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
  m_readback = CreateBuffer(D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
  m_seen = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
  if (!m_indices || !m_gpu_indices || !m_zeros || !m_readback || !m_seen)
  {
    m_pipeline.Reset();
    return false;
  }

  // Offsets: 0 aligned, 2050 misaligned, 4096 as 32 bit
  void* pointer = nullptr;
  m_zeros->Map(0, nullptr, &pointer);
  std::memset(pointer, 0, size);
  m_indices->Map(0, nullptr, &pointer);
  u8* const bytes = static_cast<u8*>(pointer);
  for (u32 i = 0; i < NUM_INDICES; ++i)
  {
    // Every index once and none next to each other, so nothing is shared between triangles
    const u32 index = (i * 7 + 3) % 4001;
    const u16 short_index = static_cast<u16>(index);
    std::memcpy(bytes + i * 2, &short_index, 2);
    std::memcpy(bytes + 2050 + i * 2, &short_index, 2);
    std::memcpy(bytes + 4096 + i * 4, &index, 4);
    m_expected.push_back(index);
    if (i < NUM_FEW_INDICES)
      m_expected_few.push_back(index);
    m_expected_sequence.push_back(i);
  }
  std::sort(m_expected.begin(), m_expected.end());
  std::sort(m_expected_few.begin(), m_expected_few.end());
  m_readback->Map(0, nullptr, &pointer);
  m_readback_pointer = static_cast<const u32*>(pointer);
  return true;
}

void IndexCanary::Note(std::string text)
{
  if (IsActive())
    m_notes.push_back(std::move(text));
}

static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  list->ResourceBarrier(1, &barrier);
}

void IndexCanary::Draw(ID3D12GraphicsCommandList* list)
{
  if (!IsActive() || m_slot_notes.size() >= MAX_SLOTS)
    return;
  if (!m_gpu_indices_ready)
  {
    m_gpu_indices_ready = true;
    list->CopyBufferRegion(m_gpu_indices.Get(), 0, m_indices.Get(), 0, 8192);
    Transition(list, m_gpu_indices.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_INDEX_BUFFER);
  }
  const u32 way = m_next_way;
  m_next_way = (m_next_way + 1) % NUM_WAYS;
  list->SetGraphicsRootSignature(m_root_signature.Get());
  list->SetPipelineState(m_pipeline.Get());
  list->SetGraphicsRoot32BitConstant(0, static_cast<u32>(m_slot_notes.size()) * SLOT_SIZE, 0);
  list->SetGraphicsRootUnorderedAccessView(1, m_seen->GetGPUVirtualAddress());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D12_INDEX_BUFFER_VIEW view = {m_indices->GetGPUVirtualAddress(), 8192, DXGI_FORMAT_R16_UINT};
  u32 first = 0;
  u32 count = NUM_INDICES;
  switch (way)
  {
  case WAY_MISALIGNED:
    first = 1025;
    break;
  case WAY_FEW:
    count = NUM_FEW_INDICES;
    break;
  case WAY_32_BIT:
    view.Format = DXGI_FORMAT_R32_UINT;
    first = 1024;
    break;
  case WAY_GPU_MEMORY:
    view.BufferLocation = m_gpu_indices->GetGPUVirtualAddress();
    break;
  default:
    break;
  }
  list->IASetIndexBuffer(&view);
  if (way == WAY_NO_INDICES)
    list->DrawInstanced(NUM_INDICES, 1, 0, 0);
  else
    list->DrawIndexedInstanced(count, 1, first, 0, 0);
  m_slot_notes.push_back(m_notes.size());
  m_slot_ways.push_back(way);
}

void IndexCanary::RecordResults(ID3D12GraphicsCommandList* list)
{
  if (!IsActive() || m_slot_notes.empty())
    return;
  const u64 size = m_slot_notes.size() * SLOT_SIZE;
  Transition(list, m_seen.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(m_readback.Get(), 0, m_seen.Get(), 0, size);
  Transition(list, m_seen.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  list->CopyBufferRegion(m_seen.Get(), 0, m_zeros.Get(), 0, size);
  Transition(list, m_seen.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void IndexCanary::CheckResults(u64 command_list)
{
  if (!IsActive())
    return;
  ++m_lists;
  const HRESULT removed = g_dx_context->GetDevice()->GetDeviceRemovedReason();
  if (FAILED(removed))
  {
    WARN_LOG_FMT(VIDEO, "CANARY: device lost in command list {} ({} checked), its contents:",
                 command_list, m_lists);
    for (const std::string& note : m_notes)
      WARN_LOG_FMT(VIDEO, "CANARY   {}", note);
    m_finished = true;
    return;
  }

  static constexpr std::array<const char*, NUM_WAYS> names = {
      "aligned", "misaligned", "few", "32 bit", "gpu memory", "no indices"};
  for (size_t slot = 0; slot < m_slot_notes.size(); ++slot)
  {
    const u32 way = m_slot_ways[slot];
    Result& result = m_results[way];
    const std::vector<u32>& expected = way == WAY_NO_INDICES ? m_expected_sequence :
                                       way == WAY_FEW        ? m_expected_few :
                                                               m_expected;
    const u32* const data = m_readback_pointer + slot * SLOT_SIZE / sizeof(u32);
    const u32 count = data[0];
    std::vector<u32> seen(data + 1, data + 1 + std::min(count, 1000u));
    std::vector<u32> sorted = seen;
    std::sort(sorted.begin(), sorted.end());
    ++result.checks;
    if (sorted == expected)
      continue;

    std::vector<u32> missing;
    std::vector<u32> foreign;
    std::set_difference(expected.begin(), expected.end(), sorted.begin(), sorted.end(),
                        std::back_inserter(missing));
    std::set_difference(sorted.begin(), sorted.end(), expected.begin(), expected.end(),
                        std::back_inserter(foreign));
    ++result.wrong;
    result.missing += static_cast<u32>(missing.size());
    result.foreign += static_cast<u32>(foreign.size());
    if (++result.reports > 6)
      continue;
    const auto text = [](const std::vector<u32>& values) {
      std::string line;
      for (size_t i = 0; i < std::min<size_t>(values.size(), 40); ++i)
        line += fmt::format(" {}", values[i]);
      return line;
    };
    WARN_LOG_FMT(VIDEO,
                 "CANARY {} in command list {}, check {} of {}: {} vertices, missing {}:{}, "
                 "foreign {}:{}, order{}",
                 names[way], command_list, slot, m_slot_notes.size(), count, missing.size(),
                 text(missing), foreign.size(), text(foreign), text(seen));
  }

  if (m_lists % 128 == 0)
  {
    std::string line;
    for (u32 way = 0; way < NUM_WAYS; ++way)
    {
      const Result& result = m_results[way];
      line += fmt::format(" | {}: {} of {} wrong, missing {}, foreign {}", names[way], result.wrong,
                          result.checks, result.missing, result.foreign);
    }
    NOTICE_LOG_FMT(VIDEO, "CANARY {} command lists{}", m_lists, line);
  }
  m_notes.clear();
  m_slot_notes.clear();
  m_slot_ways.clear();
}
}  // namespace DX12
