// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/D3D12/D3D12VertexManager.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>

#include <psapi.h>
#endif
#ifdef _M_X86_64
#include <emmintrin.h>
#endif

#include <fmt/format.h>

#include "Common/Align.h"
#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

#include "Core/Config/GraphicsSettings.h"
#include "Core/System.h"

#include "VideoBackends/D3D12/D3D12Gfx.h"
#include "VideoBackends/D3D12/D3D12StreamBuffer.h"
#include "VideoBackends/D3D12/DX12Context.h"

#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/IndexGenerator.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoConfig.h"

namespace DX12
{
VertexManager::VertexManager()
    : m_reuse_pixel_constants((Config::Get(Config::GFX_HACK_XBOX_UPLOAD_HEAP) &
                               StreamBuffer::XBOX_NO_CONSTANTS_CACHE) == 0)
{
}

VertexManager::~VertexManager() = default;

bool VertexManager::Initialize()
{
  if (!VertexManagerBase::Initialize())
    return false;

  // At least two draws of the largest size have to fit.
  m_index_buffer_size =
      std::clamp(Config::Get(Config::GFX_HACK_XBOX_INDEX_RING), 2, 256) * 1024 * 1024;
  if (!m_vertex_stream_buffer.AllocateBuffer(VERTEX_STREAM_BUFFER_SIZE) ||
      !m_index_stream_buffer.AllocateBuffer(m_index_buffer_size) ||
      !m_uniform_stream_buffer.AllocateBuffer(UNIFORM_STREAM_BUFFER_SIZE) ||
      !m_texel_stream_buffer.AllocateBuffer(TEXEL_STREAM_BUFFER_SIZE))
  {
    PanicAlertFmt("Failed to allocate streaming buffers");
    return false;
  }

  m_draw_mode = Config::Get(Config::GFX_HACK_XBOX_DRAW_MODE);
  const u32 alignment = static_cast<u32>(Config::Get(Config::GFX_HACK_XBOX_INDEX_ALIGN));
  if (std::has_single_bit(alignment) && alignment >= sizeof(u16) && alignment <= 4096)
    m_index_alignment = alignment;
  if (alignment == 1)
  {
    m_misalign_indices = true;
    m_index_alignment = sizeof(u32);
  }
  if ((m_draw_mode & INDEX_32_BIT) != 0)
    m_index_alignment = std::max<u32>(m_index_alignment, sizeof(u32));
  if ((m_draw_mode & (INDEX_CHECK | INDEX_COPY)) != 0 && !CreateIndexCopyResources())
  {
    WARN_LOG_FMT(VIDEO, "No resources for the index check and copy");
    m_draw_mode &= ~(INDEX_CHECK | INDEX_COPY);
  }

  static constexpr std::array<std::pair<TexelBufferFormat, DXGI_FORMAT>, NUM_TEXEL_BUFFER_FORMATS>
      format_mapping = {{
          {TEXEL_BUFFER_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT},
          {TEXEL_BUFFER_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT},
          {TEXEL_BUFFER_FORMAT_RGBA8_UINT, DXGI_FORMAT_R8G8B8A8_UINT},
          {TEXEL_BUFFER_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT},
      }};
  for (const auto& it : format_mapping)
  {
    DescriptorHandle& dh = m_texel_buffer_views[it.first];
    if (!g_dx_context->GetDescriptorHeapManager().Allocate(&dh))
    {
      PanicAlertFmt("Failed to allocate descriptor for texel buffer");
      return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {it.second, D3D12_SRV_DIMENSION_BUFFER,
                                                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    srv_desc.Buffer.NumElements =
        m_texel_stream_buffer.GetSize() / GetTexelBufferElementSize(it.first);
    g_dx_context->GetDevice()->CreateShaderResourceView(m_texel_stream_buffer.GetBuffer(),
                                                        &srv_desc, dh.cpu_handle);
  }

  if (!g_dx_context->GetDescriptorHeapManager().Allocate(&m_vertex_srv))
  {
    PanicAlertFmt("Failed to allocate descriptor for vertex srv");
    return false;
  }

  D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_BUFFER,
                                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  srv_desc.Buffer.NumElements = m_vertex_stream_buffer.GetSize() / sizeof(u32);
  g_dx_context->GetDevice()->CreateShaderResourceView(m_vertex_stream_buffer.GetBuffer(), &srv_desc,
                                                      m_vertex_srv.cpu_handle);

  UploadAllConstants();
  return true;
}

bool VertexManager::CreateIndexCopyResources()
{
  ID3D12Device* const device = g_dx_context->GetDevice();
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = m_index_buffer_size;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

  if ((m_draw_mode & INDEX_CHECK) != 0)
  {
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
    const D3D12_RANGE range = {0, m_index_buffer_size};
    void* pointer = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&m_index_readback))) ||
        FAILED(m_index_readback->Map(0, &range, &pointer)))
    {
      return false;
    }
    m_index_readback_pointer = static_cast<const u8*>(pointer);
    m_index_shadow.resize(m_index_buffer_size);
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&m_check_allocator))) ||
        FAILED(device->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         m_check_allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&m_check_list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_check_fence))))
    {
      return false;
    }
    m_check_list->Close();
    LogMemoryState("at the start");
  }

  if ((m_draw_mode & INDEX_COPY) != 0)
  {
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&m_index_gpu_buffer))))
    {
      return false;
    }
    for (CopyList& copy : m_copy_lists)
    {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&copy.allocator))) ||
          FAILED(device->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, copy.allocator.Get(),
                                           nullptr, IID_PPV_ARGS(&copy.list))))
      {
        return false;
      }
      copy.list->Close();
    }
  }
  return true;
}

void VertexManager::AddIndexRange(u32 offset, u32 size)
{
  if (size == 0)
    return;
  if ((m_draw_mode & INDEX_CHECK) != 0)
  {
    std::memcpy(m_index_shadow.data() + offset, m_index_stream_buffer.GetHostPointer() + offset,
                size);
  }
  // Copies start and end at multiples of four bytes, neighbouring parts are merged.
  if (!m_index_ranges.empty() &&
      m_index_ranges.back().first + m_index_ranges.back().second == offset)
  {
    m_index_ranges.back().second += size;
  }
  else
  {
    m_index_ranges.emplace_back(offset, size);
  }
}

void VertexManager::LogMemoryState(const char* when)
{
#ifdef _WIN32
  const auto describe = [](const StreamBuffer& buffer, u32 offset) {
    MEMORY_BASIC_INFORMATION info = {};
    VirtualQuery(buffer.GetHostPointer() + offset, &info, sizeof(info));
    return fmt::format("base {} region {:#x} state {:#x} protect {:#x} type {:#x}", info.BaseAddress,
                       info.RegionSize, info.State, info.Protect, info.Type);
  };
  PROCESS_MEMORY_COUNTERS counters = {};
  K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
  NOTICE_LOG_FMT(VIDEO,
                 "MEMORY {}: page faults {}, working set {} MiB (peak {}), committed {} MiB\n  "
                 "index {}\n  vertex {}\n  uniform {}",
                 when, counters.PageFaultCount, counters.WorkingSetSize >> 20,
                 counters.PeakWorkingSetSize >> 20, counters.PagefileUsage >> 20,
                 describe(m_index_stream_buffer, m_index_stream_buffer.GetCurrentOffset() & ~3u),
                 describe(m_vertex_stream_buffer, 0), describe(m_uniform_stream_buffer, 0));
#endif
}

u32 VertexManager::CountWrongIndices(u32 offset, u32 size)
{
  m_check_allocator->Reset();
  m_check_list->Reset(m_check_allocator.Get(), nullptr);
  m_check_list->CopyBufferRegion(m_index_readback.Get(), offset, m_index_stream_buffer.GetBuffer(),
                                 offset, size);
  m_check_list->Close();
  ID3D12CommandList* const lists[] = {m_check_list.Get()};
  g_dx_context->GetCommandQueue()->ExecuteCommandLists(1, lists);
  g_dx_context->GetCommandQueue()->Signal(m_check_fence.Get(), ++m_check_fence_value);
  // Without an event the call returns when the fence is reached.
  m_check_fence->SetEventOnCompletion(m_check_fence_value, nullptr);
  u32 wrong = 0;
  for (u32 i = 0; i < size; ++i)
    wrong += m_index_readback_pointer[offset + i] != m_index_shadow[offset + i];
  return wrong;
}

void VertexManager::ExamineIndexBuffer(u32 offset, u32 size)
{
  LogMemoryState("at the difference");
  u8* const host = m_index_stream_buffer.GetHostPointer() + offset;
  const u32 again = CountWrongIndices(offset, size);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const u32 later = CountWrongIndices(offset, size);
#ifdef _M_X86_64
  for (u32 i = 0; i < size; i += 64)
    _mm_clflush(host + i);
  _mm_mfence();
#endif
  const u32 flushed = CountWrongIndices(offset, size);
  std::memcpy(host, m_index_shadow.data() + offset, size);
#ifdef _M_X86_64
  _mm_mfence();
#endif
  const u32 rewritten = CountWrongIndices(offset, size);
  const bool same = m_index_stream_buffer.Remap();
  const u32 remapped = CountWrongIndices(offset, size);
  std::memcpy(m_index_stream_buffer.GetHostPointer() + offset, m_index_shadow.data() + offset,
              size);
  const u32 remapped_rewritten = CountWrongIndices(offset, size);
  NOTICE_LOG_FMT(VIDEO,
                 "EXAMINE part {:#x} size {:#x}: wrong bytes again {}, 20 ms later {}, cache lines "
                 "flushed {}, written again {}, mapped anew {} (same address {}), and written {}",
                 offset, size, again, later, flushed, rewritten, remapped, same,
                 remapped_rewritten);
}

void VertexManager::RecordIndexCheck()
{
  if ((m_draw_mode & INDEX_CHECK) == 0)
    return;
  // After the first difference the whole buffer, for a comparison outside of the console
  if (m_index_mismatches != 0)
  {
    g_dx_context->GetCommandList()->CopyBufferRegion(m_index_readback.Get(), 0,
                                                     m_index_stream_buffer.GetBuffer(), 0,
                                                     m_index_buffer_size);
    return;
  }
  for (const auto& [offset, size] : m_index_ranges)
  {
    g_dx_context->GetCommandList()->CopyBufferRegion(m_index_readback.Get(), offset,
                                                     m_index_stream_buffer.GetBuffer(), offset,
                                                     size);
  }
}

void VertexManager::CopyIndicesToGPU()
{
  if ((m_draw_mode & INDEX_COPY) == 0 || m_index_ranges.empty())
    return;
  CopyList& copy = m_copy_lists[m_next_copy_list];
  m_next_copy_list = (m_next_copy_list + 1) % m_copy_lists.size();
  if (copy.fence != 0)
    g_dx_context->WaitForFence(copy.fence);
  copy.fence = g_dx_context->GetCurrentFenceValue();
  copy.allocator->Reset();
  copy.list->Reset(copy.allocator.Get(), nullptr);
  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = m_index_gpu_buffer.Get();
  barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  // Buffers fall back to the common state after every command list.
  const bool barriers = (m_draw_mode & INDEX_BARRIERS) != 0;
  if (barriers)
  {
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    copy.list->ResourceBarrier(1, &barrier);
  }
  for (const auto& [offset, size] : m_index_ranges)
  {
    copy.list->CopyBufferRegion(m_index_gpu_buffer.Get(), offset,
                                m_index_stream_buffer.GetBuffer(), offset, size);
  }
  if (barriers)
  {
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER;
    copy.list->ResourceBarrier(1, &barrier);
  }
  copy.list->Close();
  ID3D12CommandList* const lists[] = {copy.list.Get()};
  g_dx_context->GetCommandQueue()->ExecuteCommandLists(1, lists);
  if ((m_draw_mode & INDEX_CHECK) == 0)
    m_index_ranges.clear();
}

void VertexManager::FinishIndexCheck()
{
  if ((m_draw_mode & INDEX_CHECK) == 0)
    return;
  // After a hang the copy was never made, and the old bytes there mean nothing.
  if (FAILED(g_dx_context->GetDevice()->GetDeviceRemovedReason()))
  {
    WARN_LOG_FMT(VIDEO, "INDEXCHECK: device lost after {} command lists, {} parts differed",
                 m_index_checks, m_index_mismatches);
    m_draw_mode &= ~INDEX_CHECK;
    return;
  }
  ++m_index_checks;
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters = {};
  K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
  if (counters.PageFaultCount - m_page_faults > 300)
  {
    NOTICE_LOG_FMT(VIDEO, "INDEXCHECK {}: {} page faults, working set {} MiB", m_index_checks,
                   counters.PageFaultCount - m_page_faults, counters.WorkingSetSize >> 20);
  }
  m_page_faults = counters.PageFaultCount;
#endif
  if (m_index_mismatches != 0 && !m_index_dumped)
  {
    m_index_dumped = true;
    const std::string directory = File::GetUserPath(D_LOGS_IDX);
    File::IOFile(directory + "index-gpu.bin", "wb")
        .WriteBytes(m_index_readback_pointer, m_index_buffer_size);
    File::IOFile(directory + "index-cpu.bin", "wb")
        .WriteBytes(m_index_shadow.data(), m_index_buffer_size);
    NOTICE_LOG_FMT(VIDEO, "INDEXCHECK {}: whole buffer written, offset {:#x}", m_index_checks,
                   m_index_stream_buffer.GetCurrentOffset());
  }
  for (const auto& [offset, size] : m_index_ranges)
  {
    const u8* const seen = m_index_readback_pointer + offset;
    const u8* const written = m_index_shadow.data() + offset;
    const u8* const host = m_index_stream_buffer.GetHostPointer() + offset;
    if (std::memcmp(seen, written, size) == 0 && std::memcmp(host, written, size) == 0)
      continue;
    u32 first = size;
    u32 wrong = 0;
    u32 wrong_host = 0;
    for (u32 i = 0; i + 1 < size; i += sizeof(u16))
    {
      if (std::memcmp(seen + i, written + i, sizeof(u16)) != 0)
      {
        first = std::min(first, i);
        ++wrong;
      }
      if (std::memcmp(host + i, written + i, sizeof(u16)) != 0)
        ++wrong_host;
    }
    if (++m_index_mismatches > 40)
      continue;
    const auto text = [first, size](const u8* data) {
      std::string result;
      for (u32 i = first; i + 1 < size && i < first + 24 * sizeof(u16); i += sizeof(u16))
      {
        u16 value;
        std::memcpy(&value, data + i, sizeof(value));
        result += fmt::format(" {}", value);
      }
      return result;
    };
    WARN_LOG_FMT(VIDEO,
                 "INDEXCHECK {}: part {:#x} size {:#x}, GPU copy differs in {} from {:#x}, host in "
                 "{}\n  written{}\n  GPU    {}\n  host   {}",
                 m_index_checks, offset, size, wrong, offset + first, wrong_host, text(written),
                 text(seen), text(host));
    if (m_index_mismatches == 1)
      ExamineIndexBuffer(offset, size);
  }
  if (m_index_checks % 512 == 0)
  {
    NOTICE_LOG_FMT(VIDEO, "INDEXCHECK {} command lists, {} parts differ", m_index_checks,
                   m_index_mismatches);
  }
  m_index_ranges.clear();
}

const u8* VertexManager::GetHostPointer(D3D12_GPU_VIRTUAL_ADDRESS address) const
{
  for (const StreamBuffer* buffer :
       {&m_vertex_stream_buffer, &m_index_stream_buffer, &m_uniform_stream_buffer})
  {
    if (address >= buffer->GetGPUPointer() && address < buffer->GetGPUPointer() + buffer->GetSize())
      return buffer->GetHostPointer() + (address - buffer->GetGPUPointer());
  }
  return nullptr;
}

void VertexManager::CheckStall()
{
  m_ring_history[m_frame_number % m_ring_history.size()] = {
      m_uniform_stream_buffer.GetCurrentOffset(), m_vertex_stream_buffer.GetCurrentOffset(),
      m_index_stream_buffer.GetCurrentOffset(), m_texel_stream_buffer.GetCurrentOffset(),
      g_dx_context->GetTextureUploadBuffer().GetCurrentOffset()};
  ++m_frame_number;

  const u32 stalls = g_dx_context->GetStallCount();
  if (stalls == m_seen_stalls)
    return;
  m_seen_stalls = stalls;

  for (u32 i = 0; i < m_ring_history.size(); ++i)
  {
    const auto& ring = m_ring_history[(m_frame_number + i) % m_ring_history.size()];
    WARN_LOG_FMT(VIDEO, "  frame {}: uniform {:#x}, vertex {:#x}, index {:#x}, texel {:#x}, upload {:#x}",
                 m_frame_number - m_ring_history.size() + i, ring[0], ring[1], ring[2], ring[3],
                 ring[4]);
  }

  // Nothing can be allocated after the device was removed.
  if (FAILED(g_dx_context->GetDevice()->GetDeviceRemovedReason()))
    return;

  if (Config::Get(Config::GFX_HACK_XBOX_UPLOAD_HEAP) & StreamBuffer::XBOX_REPLACE_AFTER_STALL)
  {
    const bool result = m_uniform_stream_buffer.Recreate();
    WARN_LOG_FMT(VIDEO, "Uniform buffer replaced: {}", result);
    if (result)
      UploadAllConstants();
  }
}

#ifdef _M_X86_64
// Copies whole blocks of 16 bytes, up to 15 bytes too much behind every vertex. The next vertex
// covers them.
template <u32 blocks>
static void CopyVertexBlocks(u8* target, const u8* source, const u16* indices, u32 count,
                             u32 stride)
{
  for (u32 i = 0; i < count; ++i, target += stride)
  {
    const u8* const vertex = source + static_cast<size_t>(indices[i]) * stride;
    for (u32 block = 0; block < blocks; ++block)
    {
      _mm_storeu_si128(reinterpret_cast<__m128i*>(target + block * 16),
                       _mm_loadu_si128(reinterpret_cast<const __m128i*>(vertex + block * 16)));
    }
  }
}
#endif

static void CopyVertices(u8* target, const u8* source, const u16* indices, u32 count, u32 stride)
{
#ifdef _M_X86_64
  switch ((stride + 15) / 16)
  {
  case 1:
    return CopyVertexBlocks<1>(target, source, indices, count, stride);
  case 2:
    return CopyVertexBlocks<2>(target, source, indices, count, stride);
  case 3:
    return CopyVertexBlocks<3>(target, source, indices, count, stride);
  case 4:
    return CopyVertexBlocks<4>(target, source, indices, count, stride);
  case 5:
    return CopyVertexBlocks<5>(target, source, indices, count, stride);
  case 6:
    return CopyVertexBlocks<6>(target, source, indices, count, stride);
  default:
    break;
  }
#endif
  for (u32 i = 0; i < count; ++i, target += stride)
    std::memcpy(target, source + static_cast<size_t>(indices[i]) * stride, stride);
}

void VertexManager::ResetBuffer(u32 vertex_stride)
{
  // Attempt to allocate from buffers
  const bool with_vertices = (m_draw_mode & INDEX_WITH_VERTICES) != 0;
  const bool from_memory =
      (m_draw_mode &
       (INDEX_WITH_VERTICES | INDEX_FROM_MEMORY | INDEX_32_BIT | INDEX_NONE)) != 0;
  const u32 index_space =
      MAXIBUFFERSIZE * ((m_draw_mode & INDEX_32_BIT) != 0 ? sizeof(u32) : sizeof(u16));
  const u32 vertex_space =
      MAXVBUFFERSIZE + (with_vertices ? MAXIBUFFERSIZE * sizeof(u16) + 4096 : 0);
  bool has_vbuffer_allocation = m_vertex_stream_buffer.ReserveMemory(vertex_space, vertex_stride);
  bool has_ibuffer_allocation =
      m_index_stream_buffer.ReserveMemory(index_space, m_index_alignment);
  if (!has_vbuffer_allocation || !has_ibuffer_allocation)
  {
    // Flush any pending commands first, so that we can wait on the fences
    WARN_LOG_FMT(VIDEO, "Executing command list while waiting for space in vertex/index buffer");
    Gfx::GetInstance()->ExecuteCommandList(false);

    // Attempt to allocate again, this may cause a fence wait
    if (!has_vbuffer_allocation)
      has_vbuffer_allocation = m_vertex_stream_buffer.ReserveMemory(vertex_space, vertex_stride);
    if (!has_ibuffer_allocation)
      has_ibuffer_allocation =
          m_index_stream_buffer.ReserveMemory(index_space, m_index_alignment);

    // If we still failed, that means the allocation was too large and will never succeed, so panic
    if (!has_vbuffer_allocation || !has_ibuffer_allocation)
      PanicAlertFmt("Failed to allocate space in streaming buffers for pending draw");
  }

  if (m_misalign_indices)
    m_index_stream_buffer.CommitMemory(sizeof(u16));

  // Update pointers
  m_base_buffer_pointer = m_vertex_stream_buffer.GetHostPointer();
  m_end_buffer_pointer = m_vertex_stream_buffer.GetCurrentHostPointer() + MAXVBUFFERSIZE;
  m_cur_buffer_pointer = m_vertex_stream_buffer.GetCurrentHostPointer();
  // Without indices the vertices are put in order in CommitBuffer, from normal memory.
  if ((m_draw_mode & INDEX_NONE) != 0)
  {
    m_base_buffer_pointer = m_cpu_vertex_buffer.data();
    m_cur_buffer_pointer = m_base_buffer_pointer;
    m_end_buffer_pointer = m_base_buffer_pointer + m_cpu_vertex_buffer.size() - 16;
  }
  m_index_generator.Start(from_memory ? m_cpu_index_buffer.data() :
                                        reinterpret_cast<u16*>(
                                            m_index_stream_buffer.GetCurrentHostPointer()));
}

void VertexManager::CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices,
                                 u32* out_base_vertex, u32* out_base_index)
{
  u32 vertex_data_size = num_vertices * vertex_stride;
  const u32 index_data_size = num_indices * sizeof(u16);

  *out_base_vertex =
      vertex_stride > 0 ? (m_vertex_stream_buffer.GetCurrentOffset() / vertex_stride) : 0;
  *out_base_index = m_index_stream_buffer.GetCurrentOffset() / sizeof(u16);

  // Every triangle gets its own vertices. They follow the shared ones, which nothing uses then.
  const u32 expanded_size = num_indices * vertex_stride;
  // The same, but the draws do not use the indices either, see Gfx::DrawIndexed.
  bool without_indices = false;
  if ((m_draw_mode & INDEX_NONE) != 0 && vertex_stride != 0)
  {
    u8* const target = m_vertex_stream_buffer.GetCurrentHostPointer();
    const u8* const loaded = m_cpu_vertex_buffer.data();
    const u16* const indices = m_cpu_index_buffer.data();
    bool in_order = num_indices == 0 || num_indices == num_vertices;
    for (u32 i = 0; in_order && i < num_indices; ++i)
      in_order = indices[i] == i;
    if (!in_order && expanded_size + 16 <= MAXVBUFFERSIZE)
    {
      CopyVertices(target, loaded, indices, num_indices, vertex_stride);
      vertex_data_size = expanded_size;
      without_indices = true;
    }
    else
    {
      std::memcpy(target, loaded, vertex_data_size);
      without_indices = in_order;
    }
  }
  Gfx::GetInstance()->SetDrawWithoutIndices(without_indices);

  if ((m_draw_mode & 2) != 0 && (m_draw_mode & (INDEX_WITH_VERTICES | INDEX_FROM_MEMORY)) == 0 &&
      vertex_stride != 0 &&
      num_indices > num_vertices && num_indices < UINT16_MAX &&
      !g_backend_info.bSupportsPrimitiveRestart &&
      vertex_data_size + expanded_size <= MAXVBUFFERSIZE)
  {
    const u8* const shared = m_vertex_stream_buffer.GetCurrentHostPointer();
    u8* own = m_vertex_stream_buffer.GetCurrentHostPointer() + vertex_data_size;
    u16* const indices = reinterpret_cast<u16*>(m_index_stream_buffer.GetCurrentHostPointer());
    for (u32 i = 0; i < num_indices; ++i, own += vertex_stride)
    {
      std::memcpy(own, shared + indices[i] * vertex_stride, vertex_stride);
      indices[i] = static_cast<u16>(i);
    }
    *out_base_vertex += num_vertices;
    vertex_data_size += expanded_size;
  }

  if ((m_draw_mode & INDEX_WITH_VERTICES) != 0)
  {
    const u32 index_offset =
        Common::AlignUp(m_vertex_stream_buffer.GetCurrentOffset() + vertex_data_size,
                        std::max(m_index_alignment, 4u));
    std::memcpy(m_vertex_stream_buffer.GetHostPointer() + index_offset, m_cpu_index_buffer.data(),
                index_data_size);
    *out_base_index = index_offset / sizeof(u16);
    m_vertex_stream_buffer.CommitMemory(index_offset + index_data_size -
                                        m_vertex_stream_buffer.GetCurrentOffset());
  }
  else if (without_indices)
  {
    *out_base_index = 0;
    m_vertex_stream_buffer.CommitMemory(vertex_data_size);
  }
  else if ((m_draw_mode & INDEX_32_BIT) != 0)
  {
    const u16* const source = m_cpu_index_buffer.data();
    u32* const target = reinterpret_cast<u32*>(m_index_stream_buffer.GetCurrentHostPointer());
    // The end of a strip is the largest number of the format.
    for (u32 i = 0; i < num_indices; ++i)
      target[i] = source[i] == UINT16_MAX ? UINT32_MAX : source[i];
    *out_base_index = m_index_stream_buffer.GetCurrentOffset() / sizeof(u32);
    m_vertex_stream_buffer.CommitMemory(vertex_data_size);
    m_index_stream_buffer.CommitMemory(num_indices * sizeof(u32));
  }
  else
  {
    if ((m_draw_mode & (INDEX_FROM_MEMORY | INDEX_NONE)) != 0)
    {
      std::memcpy(m_index_stream_buffer.GetCurrentHostPointer(), m_cpu_index_buffer.data(),
                  index_data_size);
    }
    if ((m_draw_mode & (INDEX_CHECK | INDEX_COPY)) != 0)
      AddIndexRange(m_index_stream_buffer.GetCurrentOffset(), index_data_size);
    m_vertex_stream_buffer.CommitMemory(vertex_data_size);
    m_index_stream_buffer.CommitMemory(index_data_size);
  }

  ADDSTAT(g_stats.this_frame.bytes_vertex_streamed, static_cast<int>(vertex_data_size));
  ADDSTAT(g_stats.this_frame.bytes_index_streamed, static_cast<int>(index_data_size));

  Gfx::GetInstance()->SetVertexBuffer(m_vertex_stream_buffer.GetGPUPointer(),
                                      m_vertex_srv.cpu_handle, vertex_stride,
                                      m_vertex_stream_buffer.GetSize());
  const StreamBuffer& index_buffer =
      (m_draw_mode & INDEX_WITH_VERTICES) != 0 ? m_vertex_stream_buffer : m_index_stream_buffer;
  Gfx::GetInstance()->SetIndexBuffer((m_draw_mode & INDEX_COPY) != 0 ?
                                         m_index_gpu_buffer->GetGPUVirtualAddress() :
                                         index_buffer.GetGPUPointer(),
                                     index_buffer.GetSize(),
                                     (m_draw_mode & INDEX_32_BIT) != 0 ? DXGI_FORMAT_R32_UINT :
                                                                         DXGI_FORMAT_R16_UINT);
}

void VertexManager::UploadUniforms()
{
  UpdateVertexShaderConstants();
  UpdateGeometryShaderConstants();
  UpdatePixelShaderConstants();
  UpdateCustomShaderConstants();
}

void VertexManager::UpdateVertexShaderConstants()
{
  auto& system = Core::System::GetInstance();
  auto& vertex_shader_manager = system.GetVertexShaderManager();

  if (!vertex_shader_manager.dirty || !ReserveConstantStorage())
    return;

  Gfx::GetInstance()->SetConstantBuffer(1, m_uniform_stream_buffer.GetCurrentGPUPointer());
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer(), &vertex_shader_manager.constants,
              sizeof(VertexShaderConstants));
  m_uniform_stream_buffer.CommitMemory(sizeof(VertexShaderConstants));
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, sizeof(VertexShaderConstants));
  vertex_shader_manager.dirty = false;
}

void VertexManager::UpdateGeometryShaderConstants()
{
  auto& system = Core::System::GetInstance();
  auto& geometry_shader_manager = system.GetGeometryShaderManager();

  if (!geometry_shader_manager.dirty || !ReserveConstantStorage())
    return;

  Gfx::GetInstance()->SetConstantBuffer(3, m_uniform_stream_buffer.GetCurrentGPUPointer());
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer(), &geometry_shader_manager.constants,
              sizeof(GeometryShaderConstants));
  m_uniform_stream_buffer.CommitMemory(sizeof(GeometryShaderConstants));
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, sizeof(GeometryShaderConstants));
  geometry_shader_manager.dirty = false;
}

void VertexManager::UpdatePixelShaderConstants()
{
  auto& system = Core::System::GetInstance();
  auto& pixel_shader_manager = system.GetPixelShaderManager();

  if (!pixel_shader_manager.dirty)
    return;

  // Copying the constants to the upload heap is slow, and many games only go back and forth between
  // a few textures. The buffer space of a command list is not used again before it has finished, so
  // a copy from the same command list with the same content is still good.
  const PixelShaderConstants& constants = pixel_shader_manager.constants;
  const u64 command_list = g_dx_context->GetCurrentFenceValue();
  static_assert(sizeof(constants.texdims) == 128 && sizeof(constants.pack2) == 128);
  for (const PixelConstantsCopy& copy : m_pixel_constants_copies)
  {
    if (m_reuse_pixel_constants && copy.version == pixel_shader_manager.non_texture_version &&
        copy.command_list == command_list && copy.texdims == constants.texdims &&
        copy.pack2 == constants.pack2)
    {
      Gfx::GetInstance()->SetConstantBuffer(0, copy.address);
      pixel_shader_manager.dirty = false;
      return;
    }
  }

  if (!ReserveConstantStorage())
    return;

  const D3D12_GPU_VIRTUAL_ADDRESS address = m_uniform_stream_buffer.GetCurrentGPUPointer();
  Gfx::GetInstance()->SetConstantBuffer(0, address);
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer(), &constants,
              sizeof(PixelShaderConstants));
  m_uniform_stream_buffer.CommitMemory(sizeof(PixelShaderConstants));
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, sizeof(PixelShaderConstants));
  pixel_shader_manager.dirty = false;

  m_pixel_constants_copies[m_next_pixel_constants_copy] = {
      pixel_shader_manager.non_texture_version, command_list, constants.texdims, constants.pack2,
      address};
  m_next_pixel_constants_copy = (m_next_pixel_constants_copy + 1) % m_pixel_constants_copies.size();
}

void VertexManager::UpdateCustomShaderConstants()
{
  auto& system = Core::System::GetInstance();
  auto& pixel_shader_manager = system.GetPixelShaderManager();

  if (!pixel_shader_manager.custom_constants_dirty || !ReserveConstantStorage())
    return;

  {
    Gfx::GetInstance()->SetConstantBuffer(2, m_uniform_stream_buffer.GetCurrentGPUPointer());
    std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer(),
                pixel_shader_manager.custom_constants.data(),
                pixel_shader_manager.custom_constants.size());
    m_uniform_stream_buffer.CommitMemory(
        static_cast<u32>(pixel_shader_manager.custom_constants.size()));
    pixel_shader_manager.custom_constants_dirty = false;
  }
}

bool VertexManager::ReserveConstantStorage()
{
  auto& system = Core::System::GetInstance();
  auto& pixel_shader_manager = system.GetPixelShaderManager();

  static constexpr u32 reserve_size =
      static_cast<u32>(std::max({sizeof(PixelShaderConstants), sizeof(VertexShaderConstants),
                                 sizeof(GeometryShaderConstants)}));
  const u32 custom_constants_size = static_cast<u32>(pixel_shader_manager.custom_constants.size());
  if (m_uniform_stream_buffer.ReserveMemory(reserve_size + custom_constants_size,
                                            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT))
  {
    return true;
  }

  // The only places that call constant updates are safe to have state restored.
  WARN_LOG_FMT(VIDEO, "Executing command list while waiting for space in uniform buffer");
  Gfx::GetInstance()->ExecuteCommandList(false);

  // Since we are on a new command buffer, all constants have been invalidated, and we need
  // to reupload them. We may as well do this now, since we're issuing a draw anyway.
  UploadAllConstants();
  return false;
}

void VertexManager::UploadAllConstants()
{
  auto& system = Core::System::GetInstance();
  auto& pixel_shader_manager = system.GetPixelShaderManager();

  // We are free to re-use parts of the buffer now since we're uploading all constants.
  const u32 pixel_constants_offset = 0;
  constexpr u32 vertex_constants_offset =
      Common::AlignUp(pixel_constants_offset + sizeof(PixelShaderConstants),
                      D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
  constexpr u32 geometry_constants_offset =
      Common::AlignUp(vertex_constants_offset + sizeof(VertexShaderConstants),
                      D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
  constexpr u32 custom_pixel_constants_offset =
      Common::AlignUp(geometry_constants_offset + sizeof(GeometryShaderConstants),
                      D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
  const u32 allocation_size = custom_pixel_constants_offset +
                              static_cast<u32>(pixel_shader_manager.custom_constants.size());

  // Allocate everything at once.
  // We should only be here if the buffer was full and a command buffer was submitted anyway.
  if (!m_uniform_stream_buffer.ReserveMemory(allocation_size,
                                             D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT))
  {
    PanicAlertFmt("Failed to allocate space for constants in streaming buffer");
    return;
  }

  // Update bindings
  Gfx::GetInstance()->SetConstantBuffer(0, m_uniform_stream_buffer.GetCurrentGPUPointer() +
                                               pixel_constants_offset);
  Gfx::GetInstance()->SetConstantBuffer(1, m_uniform_stream_buffer.GetCurrentGPUPointer() +
                                               vertex_constants_offset);
  Gfx::GetInstance()->SetConstantBuffer(2, m_uniform_stream_buffer.GetCurrentGPUPointer() +
                                               custom_pixel_constants_offset);
  Gfx::GetInstance()->SetConstantBuffer(3, m_uniform_stream_buffer.GetCurrentGPUPointer() +
                                               geometry_constants_offset);

  auto& vertex_shader_manager = system.GetVertexShaderManager();
  auto& geometry_shader_manager = system.GetGeometryShaderManager();

  // Copy the actual data in
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer() + pixel_constants_offset,
              &pixel_shader_manager.constants, sizeof(PixelShaderConstants));
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer() + vertex_constants_offset,
              &vertex_shader_manager.constants, sizeof(VertexShaderConstants));
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer() + geometry_constants_offset,
              &geometry_shader_manager.constants, sizeof(GeometryShaderConstants));
  if (!pixel_shader_manager.custom_constants.empty())
  {
    std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer() + custom_pixel_constants_offset,
                pixel_shader_manager.custom_constants.data(),
                pixel_shader_manager.custom_constants.size());
  }

  // Finally, flush buffer memory after copying
  m_uniform_stream_buffer.CommitMemory(allocation_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, allocation_size);

  // Clear dirty flags
  vertex_shader_manager.dirty = false;
  geometry_shader_manager.dirty = false;
  pixel_shader_manager.dirty = false;
}

void VertexManager::UploadUtilityUniforms(const void* data, u32 data_size)
{
  InvalidateConstants();
  if (!m_uniform_stream_buffer.ReserveMemory(data_size,
                                             D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT))
  {
    WARN_LOG_FMT(VIDEO, "Executing command buffer while waiting for ext space in uniform buffer");
    Gfx::GetInstance()->ExecuteCommandList(false);
  }

  Gfx::GetInstance()->SetConstantBuffer(0, m_uniform_stream_buffer.GetCurrentGPUPointer());
  Gfx::GetInstance()->SetConstantBuffer(1, m_uniform_stream_buffer.GetCurrentGPUPointer());
  Gfx::GetInstance()->SetConstantBuffer(2, m_uniform_stream_buffer.GetCurrentGPUPointer());
  std::memcpy(m_uniform_stream_buffer.GetCurrentHostPointer(), data, data_size);
  m_uniform_stream_buffer.CommitMemory(data_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, data_size);
}

bool VertexManager::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                      u32* out_offset)
{
  if (data_size > m_texel_stream_buffer.GetSize())
    return false;

  const u32 elem_size = GetTexelBufferElementSize(format);
  if (!m_texel_stream_buffer.ReserveMemory(data_size, elem_size))
  {
    // Try submitting cmdbuffer.
    WARN_LOG_FMT(VIDEO, "Submitting command buffer while waiting for space in texel buffer");
    Gfx::GetInstance()->ExecuteCommandList(false);
    if (!m_texel_stream_buffer.ReserveMemory(data_size, elem_size))
    {
      PanicAlertFmt("Failed to allocate {} bytes from texel buffer", data_size);
      return false;
    }
  }

  std::memcpy(m_texel_stream_buffer.GetCurrentHostPointer(), data, data_size);
  *out_offset = static_cast<u32>(m_texel_stream_buffer.GetCurrentOffset()) / elem_size;
  m_texel_stream_buffer.CommitMemory(data_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, data_size);
  Gfx::GetInstance()->SetTextureDescriptor(0, m_texel_buffer_views[format].cpu_handle);
  return true;
}

bool VertexManager::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                      u32* out_offset, const void* palette_data, u32 palette_size,
                                      TexelBufferFormat palette_format, u32* out_palette_offset)
{
  const u32 elem_size = GetTexelBufferElementSize(format);
  const u32 palette_elem_size = GetTexelBufferElementSize(palette_format);
  const u32 reserve_size = data_size + palette_size + palette_elem_size;
  if (reserve_size > m_texel_stream_buffer.GetSize())
    return false;

  if (!m_texel_stream_buffer.ReserveMemory(reserve_size, elem_size))
  {
    // Try submitting cmdbuffer.
    WARN_LOG_FMT(VIDEO, "Submitting command buffer while waiting for space in texel buffer");
    Gfx::GetInstance()->ExecuteCommandList(false);
    if (!m_texel_stream_buffer.ReserveMemory(reserve_size, elem_size))
    {
      PanicAlertFmt("Failed to allocate {} bytes from texel buffer", reserve_size);
      return false;
    }
  }

  const u32 palette_byte_offset = Common::AlignUp(data_size, palette_elem_size);
  std::memcpy(m_texel_stream_buffer.GetCurrentHostPointer(), data, data_size);
  std::memcpy(m_texel_stream_buffer.GetCurrentHostPointer() + palette_byte_offset, palette_data,
              palette_size);
  *out_offset = static_cast<u32>(m_texel_stream_buffer.GetCurrentOffset()) / elem_size;
  *out_palette_offset =
      (static_cast<u32>(m_texel_stream_buffer.GetCurrentOffset()) + palette_byte_offset) /
      palette_elem_size;

  m_texel_stream_buffer.CommitMemory(palette_byte_offset + palette_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, palette_byte_offset + palette_size);
  Gfx::GetInstance()->SetTextureDescriptor(0, m_texel_buffer_views[format].cpu_handle);
  Gfx::GetInstance()->SetTextureDescriptor(1, m_texel_buffer_views[palette_format].cpu_handle);
  return true;
}

}  // namespace DX12
