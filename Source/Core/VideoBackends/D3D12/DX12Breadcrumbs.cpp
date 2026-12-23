// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/D3D12/DX12Breadcrumbs.h"

#include <algorithm>
#include <utility>

#include <d3dcompiler.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"

#include "VideoBackends/D3D12/Common.h"
#include "VideoBackends/D3D12/DX12Pipeline.h"
#include "VideoBackends/D3D12/DX12Shader.h"

namespace DX12
{
void Breadcrumbs::EnableSystemData(PFN_D3D12_GET_DEBUG_INTERFACE get_debug_interface)
{
  ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
  const HRESULT hr =
      get_debug_interface ? get_debug_interface(IID_PPV_ARGS(&settings)) : E_NOINTERFACE;
  NOTICE_LOG_FMT(VIDEO, "Removed device data: {:#x}", static_cast<u32>(hr));
  if (FAILED(hr))
    return;
  settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
  settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
}

void Breadcrumbs::Create(ID3D12Device* device)
{
  const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = 65536;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&m_buffer));
  void* memory = nullptr;
  if (SUCCEEDED(hr))
    hr = m_buffer->Map(0, nullptr, &memory);
  if (FAILED(hr))
    m_buffer.Reset();
  m_values = static_cast<volatile u32*>(memory);
  if (m_values)
  {
    m_values[0] = 0;
    m_values[1] = 0;
  }
  NOTICE_LOG_FMT(VIDEO, "GPU command tracing: {:#x}", static_cast<u32>(hr));
}

void Breadcrumbs::Write(ID3D12GraphicsCommandList* list, u32 slot,
                        D3D12_WRITEBUFFERIMMEDIATE_MODE mode)
{
  ComPtr<ID3D12GraphicsCommandList2> list2;
  if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list2))))
    return;
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter = {
      m_buffer->GetGPUVirtualAddress() + slot * sizeof(u32), m_number};
  list2->WriteBufferImmediate(1, &parameter, &mode);
}

void Breadcrumbs::Begin(ID3D12GraphicsCommandList* list, Entry entry)
{
  if (!IsActive())
    return;
  ++m_number;
  m_entries[m_number % m_entries.size()] = std::move(entry);
  Write(list, 0, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN);
}

void Breadcrumbs::End(ID3D12GraphicsCommandList* list)
{
  if (IsActive())
    Write(list, 1, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT);
}

void Breadcrumbs::SaveShader(const AbstractShader* shader, const char* name)
{
  if (!shader)
    return;
  const D3D12_SHADER_BYTECODE code = static_cast<const DXShader*>(shader)->GetD3DByteCode();
  File::IOFile file(File::GetUserPath(D_LOGS_IDX) + name, "wb");
  file.WriteBytes(code.pShaderBytecode, code.BytecodeLength);
  ComPtr<ID3DBlob> text;
  if (SUCCEEDED(D3DDisassemble(code.pShaderBytecode, code.BytecodeLength, 0, nullptr, &text)))
  {
    File::IOFile text_file(File::GetUserPath(D_LOGS_IDX) + name + ".txt", "wb");
    text_file.WriteBytes(text->GetBufferPointer(), text->GetBufferSize());
  }
}

void Breadcrumbs::Report(ID3D12Device* device)
{
  if (!IsActive() || m_reported)
    return;
  m_reported = true;

  const u32 started = m_values[0];
  const u32 finished = m_values[1];
  WARN_LOG_FMT(VIDEO, "TRACE recorded {}, started {}, finished {}", m_number, started, finished);
  const u32 first = finished > 12 ? finished - 12 : 1;
  const u32 last = std::min(m_number, std::max(started, finished) + 4);
  for (u32 n = first; n <= last && n < first + 80; ++n)
  {
    const Entry& e = m_entries[n % m_entries.size()];
    const char* const state = n <= finished ? "done" : n <= started ? "OPEN" : "next";
    if (!e.pipeline)
    {
      WARN_LOG_FMT(VIDEO, "TRACE {} {} list {} {} {}", n, state, e.list, e.what, e.text);
      continue;
    }
    const AbstractPipelineConfig& c = e.pipeline->m_config;
    WARN_LOG_FMT(VIDEO,
                 "TRACE {} {} list {} {} usage {} first {} count {} base {} vs {} gs {} ps {} "
                 "raster {:#x} depth {:#x} blend {:#x} view {},{} {}x{} z {}..{} scissor {},{} "
                 "{},{} target {}x{} format {}/{}",
                 n, state, e.list, e.what, static_cast<int>(c.usage), e.first, e.count, e.base,
                 fmt::ptr(c.vertex_shader), fmt::ptr(c.geometry_shader), fmt::ptr(c.pixel_shader),
                 c.rasterization_state.hex, c.depth_state.hex, c.blending_state.hex,
                 e.viewport.TopLeftX, e.viewport.TopLeftY, e.viewport.Width, e.viewport.Height,
                 e.viewport.MinDepth, e.viewport.MaxDepth, e.scissor.left, e.scissor.top,
                 e.scissor.right, e.scissor.bottom, e.target_width, e.target_height,
                 static_cast<int>(c.framebuffer_state.color_texture_format.Value()),
                 static_cast<int>(c.framebuffer_state.depth_texture_format.Value()));
  }
  if (finished < m_number)
  {
    const Entry& e = m_entries[(finished + 1) % m_entries.size()];
    if (e.pipeline)
    {
      SaveShader(e.pipeline->m_config.vertex_shader, "hang_vs.bin");
      SaveShader(e.pipeline->m_config.geometry_shader, "hang_gs.bin");
      SaveShader(e.pipeline->m_config.pixel_shader, "hang_ps.bin");
    }
  }

  ComPtr<ID3D12DeviceRemovedExtendedData> data;
  HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&data));
  if (FAILED(hr))
  {
    WARN_LOG_FMT(VIDEO, "TRACE no system data: {:#x}", static_cast<u32>(hr));
    return;
  }
  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs = {};
  hr = data->GetAutoBreadcrumbsOutput(&crumbs);
  WARN_LOG_FMT(VIDEO, "TRACE system command data: {:#x}", static_cast<u32>(hr));
  int nodes = 0;
  for (const D3D12_AUTO_BREADCRUMB_NODE* node = SUCCEEDED(hr) ? crumbs.pHeadAutoBreadcrumbNode :
                                                                nullptr;
       node && nodes < 12; node = node->pNext, ++nodes)
  {
    const u32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
    std::string ops;
    for (u32 i = done > 6 ? done - 6 : 0; i < std::min(done + 6, node->BreadcrumbCount); ++i)
      ops += fmt::format("{}{}", i == done ? " >" : " ", static_cast<int>(node->pCommandHistory[i]));
    WARN_LOG_FMT(VIDEO, "TRACE system list: {} of {}:{}", done, node->BreadcrumbCount, ops);
  }
  D3D12_DRED_PAGE_FAULT_OUTPUT fault = {};
  hr = data->GetPageFaultAllocationOutput(&fault);
  WARN_LOG_FMT(VIDEO, "TRACE page fault data: {:#x}, address {:#x}, existing {}, freed {}",
               static_cast<u32>(hr), fault.PageFaultVA,
               fault.pHeadExistingAllocationNode != nullptr,
               fault.pHeadRecentFreedAllocationNode != nullptr);
}
}  // namespace DX12
