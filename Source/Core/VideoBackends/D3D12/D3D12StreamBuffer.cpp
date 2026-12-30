// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/D3D12/D3D12StreamBuffer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>

#include "Common/Align.h"
#include "Common/Assert.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

#include "Core/Config/GraphicsSettings.h"

#include "VideoBackends/D3D12/DX12Context.h"

#ifdef _M_X86_64
#include <emmintrin.h>
#endif

namespace DX12
{
StreamBuffer::StreamBuffer() = default;

StreamBuffer::~StreamBuffer()
{
  if (m_host_pointer)
  {
    const D3D12_RANGE written_range = {0, m_size};
    m_buffer->Unmap(0, &written_range);
  }

  // These get destroyed at shutdown anyway, so no need to defer destruction.
  if (m_buffer)
    m_buffer->Release();
}

bool StreamBuffer::AllocateBuffer(u32 size)
{
  D3D12_HEAP_PROPERTIES heap_properties = {D3D12_HEAP_TYPE_UPLOAD};
  m_xbox_flags = Config::Get(Config::GFX_HACK_XBOX_UPLOAD_HEAP);
  if (m_xbox_flags & XBOX_WRITE_BACK)
  {
    heap_properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    heap_properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    heap_properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
  }
  const D3D12_RESOURCE_DESC resource_desc = {D3D12_RESOURCE_DIMENSION_BUFFER,
                                             0,
                                             size,
                                             1,
                                             1,
                                             1,
                                             DXGI_FORMAT_UNKNOWN,
                                             {1, 0},
                                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                             D3D12_RESOURCE_FLAG_NONE};

  HRESULT hr = E_FAIL;
  if ((Config::Get(Config::GFX_HACK_XBOX_DRAW_MODE) & 256) != 0 &&
      size >= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
  {
    u64 offset = 0;
    if (ID3D12Heap* const heap = g_dx_context->AllocateStreamSpace(size, &offset))
    {
      hr = g_dx_context->GetDevice()->CreatePlacedResource(heap, offset, &resource_desc,
                                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                                           nullptr, IID_PPV_ARGS(&m_buffer));
    }
  }
  if (FAILED(hr))
  {
    hr = g_dx_context->GetDevice()->CreateCommittedResource(
        &heap_properties, D3D12_HEAP_FLAG_NONE, &resource_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&m_buffer));
  }
  ASSERT_MSG(VIDEO, SUCCEEDED(hr), "Failed to allocate buffer of size {}: {}", size,
             DX12HRWrap(hr));
  if (FAILED(hr))
    return false;

  static const D3D12_RANGE read_range = {};
  hr = m_buffer->Map(0, &read_range, reinterpret_cast<void**>(&m_host_pointer));
  ASSERT_MSG(VIDEO, SUCCEEDED(hr), "Failed to map buffer of size {}: {}", size, DX12HRWrap(hr));
  if (FAILED(hr))
    return false;

  // Touch every page before the GPU sees the buffer. The console seems to back the memory only when
  // it is written, while the GPU keeps reading zeros.
  if (m_xbox_flags & XBOX_PREFAULT)
  {
    std::memset(m_host_pointer, 0, size);
#ifdef _M_X86_64
    _mm_sfence();
#endif
  }

  m_size = size;
  m_gpu_pointer = m_buffer->GetGPUVirtualAddress();
  NOTICE_LOG_FMT(VIDEO, "Stream buffer of {} MiB at GPU address {:#x}, host {}", size >> 20,
                 m_gpu_pointer, fmt::ptr(m_host_pointer));
  m_current_offset = 0;
  m_current_gpu_position = 0;
  m_tracked_fences.clear();

  if (m_xbox_flags & XBOX_RESIDENT)
  {
    ID3D12Pageable* const pageable = m_buffer;
    const D3D12_RESIDENCY_PRIORITY priority = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
    ComPtr<ID3D12Device1> device1;
    hr = g_dx_context->GetDevice()->QueryInterface(IID_PPV_ARGS(&device1));
    if (SUCCEEDED(hr))
      hr = device1->SetResidencyPriority(1, &pageable, &priority);
    const HRESULT hr2 = g_dx_context->GetDevice()->MakeResident(1, &pageable);
    NOTICE_LOG_FMT(VIDEO, "Residency: priority {:#x}, resident {:#x}", static_cast<u32>(hr),
                   static_cast<u32>(hr2));
  }
  if (m_xbox_flags & XBOX_WARM_UP)
    WarmUp();
  return true;
}

void StreamBuffer::WarmUp()
{
  // All recorded GPU hangs happened while the buffers were used for the first time, none later.
  constexpr u32 CHUNK_SIZE = 1024 * 1024;
  ID3D12Device* const device = g_dx_context->GetDevice();
  const auto start = std::chrono::steady_clock::now();

  const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = CHUNK_SIZE;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

  ComPtr<ID3D12Resource> target;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&target))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&allocator))) ||
      FAILED(device->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&list))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
  {
    WARN_LOG_FMT(VIDEO, "Buffer warm-up is not possible");
    return;
  }

  for (u32 offset = 0; offset < m_size; offset += CHUNK_SIZE)
    list->CopyBufferRegion(target.Get(), 0, m_buffer, offset, std::min(CHUNK_SIZE, m_size - offset));
  list->Close();
  ID3D12CommandList* const lists[] = {list.Get()};
  g_dx_context->GetCommandQueue()->ExecuteCommandLists(1, lists);
  g_dx_context->GetCommandQueue()->Signal(fence.Get(), 1);
  // Without an event the call returns when the fence is reached.
  fence->SetEventOnCompletion(1, nullptr);

  const auto time = std::chrono::steady_clock::now() - start;
  NOTICE_LOG_FMT(VIDEO, "Buffer of {} MiB warmed up in {} ms, device {}", m_size >> 20,
                 std::chrono::duration_cast<std::chrono::milliseconds>(time).count(),
                 DX12HRWrap(device->GetDeviceRemovedReason()));
}

bool StreamBuffer::Remap()
{
  const u8* const old_host_pointer = m_host_pointer;
  const D3D12_RANGE written_range = {0, m_size};
  m_buffer->Unmap(0, &written_range);
  static const D3D12_RANGE read_range = {};
  const HRESULT hr = m_buffer->Map(0, &read_range, reinterpret_cast<void**>(&m_host_pointer));
  ASSERT_MSG(VIDEO, SUCCEEDED(hr), "Failed to map buffer again: {}", DX12HRWrap(hr));
  return m_host_pointer == old_host_pointer;
}

bool StreamBuffer::Recreate()
{
  ID3D12Resource* const old_buffer = m_buffer;
  u8* const old_host_pointer = m_host_pointer;
  m_buffer = nullptr;
  m_host_pointer = nullptr;
  // The old buffer stays alive during the allocation, so the new one gets another address.
  const bool result = AllocateBuffer(m_size);
  if (!result)
  {
    if (m_buffer)
      m_buffer->Release();
    m_buffer = old_buffer;
    m_host_pointer = old_host_pointer;
    return false;
  }
  g_dx_context->DeferResourceDestruction(old_buffer);
  old_buffer->Release();
  return true;
}

bool StreamBuffer::ReserveMemory(u32 num_bytes, u32 alignment)
{
  const u32 required_bytes = num_bytes + alignment;

  // Check for sane allocations
  if (required_bytes > m_size)
  {
    PanicAlertFmt("Attempting to allocate {} bytes from a {} byte stream buffer", num_bytes,
                  m_size);

    return false;
  }

  // Is the GPU behind or up to date with our current offset?
  UpdateCurrentFencePosition();

  // Start every command list on new memory pages. The GPU may have fetched the bytes after the
  // data of the previous list into its cache, before they were written.
  if (m_xbox_flags & XBOX_SEPARATE_LISTS)
  {
    const u64 fence = g_dx_context->GetCurrentFenceValue();
    if (fence != m_last_reserve_fence)
    {
      m_last_reserve_fence = fence;
      const u32 aligned = Common::AlignUp(m_current_offset, 4096u);
      const u32 limit =
          m_current_offset >= m_current_gpu_position ? m_size : m_current_gpu_position;
      if (aligned < limit)
        m_current_offset = aligned;
    }
  }
  if (m_current_offset >= m_current_gpu_position)
  {
    const u32 remaining_bytes = m_size - m_current_offset;
    if (required_bytes <= remaining_bytes)
    {
      // Place at the current position, after the GPU position.
      m_current_offset = Common::AlignUp(m_current_offset, alignment);
      m_last_allocation_size = num_bytes;
      return true;
    }

    // Check for space at the start of the buffer
    // We use < here because we don't want to have the case of m_current_offset ==
    // m_current_gpu_position. That would mean the code above would assume the
    // GPU has caught up to us, which it hasn't.
    if (required_bytes < m_current_gpu_position)
    {
      // Reset offset to zero, since we're allocating behind the gpu now
      m_current_offset = 0;
      m_last_allocation_size = num_bytes;
      return true;
    }
  }
  else
  {
    // We have from m_current_offset..m_current_gpu_position space to use.
    const u32 remaining_bytes = m_current_gpu_position - m_current_offset;
    if (required_bytes < remaining_bytes)
    {
      // Place at the current position, since this is still behind the GPU.
      m_current_offset = Common::AlignUp(m_current_offset, alignment);
      m_last_allocation_size = num_bytes;
      return true;
    }
  }

  // Can we find a fence to wait on that will give us enough memory?
  if (WaitForClearSpace(required_bytes))
  {
    m_current_offset = Common::AlignUp(m_current_offset, alignment);
    m_last_allocation_size = num_bytes;
    return true;
  }

  // We tried everything we could, and still couldn't get anything. This means that too much space
  // in the buffer is being used by the command buffer currently being recorded. Therefore, the
  // only option is to execute it, and wait until it's done.
  return false;
}

void StreamBuffer::CommitMemory(u32 final_num_bytes)
{
  ASSERT((m_current_offset + final_num_bytes) <= m_size);
  ASSERT(final_num_bytes <= m_last_allocation_size);
#ifdef _M_X86_64
  if ((m_xbox_flags & XBOX_FLUSH_LINES) && final_num_bytes != 0)
  {
    const auto start = reinterpret_cast<uintptr_t>(m_host_pointer) + m_current_offset;
    for (uintptr_t line = start & ~uintptr_t{63}; line < start + final_num_bytes; line += 64)
      _mm_clflush(reinterpret_cast<const void*>(line));
    _mm_sfence();
  }
#endif
  m_current_offset += final_num_bytes;
}

void StreamBuffer::UpdateCurrentFencePosition()
{
  // Don't create a tracking entry if the GPU is caught up with the buffer.
  if (m_current_offset == m_current_gpu_position)
    return;

  // Has the offset changed since the last fence?
  const u64 fence = g_dx_context->GetCurrentFenceValue();
  if (!m_tracked_fences.empty() && m_tracked_fences.back().first == fence)
  {
    // Still haven't executed a command buffer, so just update the offset.
    m_tracked_fences.back().second = m_current_offset;
    return;
  }

  UpdateGPUPosition();
  m_tracked_fences.emplace_back(fence, m_current_offset);
}

void StreamBuffer::UpdateGPUPosition()
{
  auto start = m_tracked_fences.begin();
  auto end = start;

  const u64 completed_counter = g_dx_context->GetCompletedFenceValue();
  while (end != m_tracked_fences.end() && completed_counter >= end->first)
  {
    m_current_gpu_position = end->second;
    ++end;
  }

  if (start != end)
    m_tracked_fences.erase(start, end);
}

bool StreamBuffer::WaitForClearSpace(u32 num_bytes)
{
  u32 new_offset = 0;
  u32 new_gpu_position = 0;

  auto iter = m_tracked_fences.begin();
  for (; iter != m_tracked_fences.end(); ++iter)
  {
    // Would this fence bring us in line with the GPU?
    // This is the "last resort" case, where a command buffer execution has been forced
    // after no additional data has been written to it, so we can assume that after the
    // fence has been signaled the entire buffer is now consumed.
    u32 gpu_position = iter->second;
    if (m_current_offset == gpu_position)
    {
      new_offset = 0;
      new_gpu_position = 0;
      break;
    }

    // Assuming that we wait for this fence, are we allocating in front of the GPU?
    if (m_current_offset > gpu_position)
    {
      // This would suggest the GPU has now followed us and wrapped around, so we have from
      // m_current_position..m_size free, as well as and 0..gpu_position.
      const u32 remaining_space_after_offset = m_size - m_current_offset;
      if (remaining_space_after_offset >= num_bytes)
      {
        // Switch to allocating in front of the GPU, using the remainder of the buffer.
        new_offset = m_current_offset;
        new_gpu_position = gpu_position;
        break;
      }

      // We can wrap around to the start, behind the GPU, if there is enough space.
      // We use > here because otherwise we'd end up lining up with the GPU, and then the
      // allocator would assume that the GPU has consumed what we just wrote.
      if (gpu_position > num_bytes)
      {
        new_offset = 0;
        new_gpu_position = gpu_position;
        break;
      }
    }
    else
    {
      // We're currently allocating behind the GPU. This would give us between the current
      // offset and the GPU position worth of space to work with. Again, > because we can't
      // align the GPU position with the buffer offset.
      u32 available_space_inbetween = gpu_position - m_current_offset;
      if (available_space_inbetween > num_bytes)
      {
        // Leave the offset as-is, but update the GPU position.
        new_offset = m_current_offset;
        new_gpu_position = gpu_position;
        break;
      }
    }
  }

  // Did any fences satisfy this condition?
  // Has the command buffer been executed yet? If not, the caller should execute it.
  if (iter == m_tracked_fences.end() || iter->first == g_dx_context->GetCurrentFenceValue())
    return false;

  // Wait until this fence is signaled. This will fire the callback, updating the GPU position.
  g_dx_context->WaitForFence(iter->first);
  m_tracked_fences.erase(m_tracked_fences.begin(),
                         m_current_offset == iter->second ? m_tracked_fences.end() : ++iter);
  m_current_offset = new_offset;
  m_current_gpu_position = new_gpu_position;
  return true;
}

}  // namespace DX12
