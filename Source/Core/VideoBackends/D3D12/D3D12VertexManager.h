// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <utility>
#include <vector>

#include "VideoBackends/D3D12/D3D12StreamBuffer.h"
#include "VideoBackends/D3D12/DescriptorHeapManager.h"
#include "VideoCommon/ConstantManager.h"
#include "VideoCommon/VertexManagerBase.h"

namespace DX12
{
class VertexManager final : public VertexManagerBase
{
public:
  VertexManager();
  ~VertexManager() override;

  bool Initialize() override;

  // Called after every presented frame. Logs the ring positions, and after a GPU stall optionally
  // replaces the uniform buffer: the GPU seems to lose a part of its memory.
  void CheckStall();

  // CPU address of vertices, indices or constants that a draw uses; nullptr for anything else.
  const u8* GetHostPointer(D3D12_GPU_VIRTUAL_ADDRESS address) const;

  // Bits 32 and 64 of XboxDrawMode. The first is called before a command list is closed, the second
  // when it has been closed and not yet been executed, the third when the GPU is done with it.
  void RecordIndexCheck();
  void CopyIndicesToGPU();
  void FinishIndexCheck();
  void RemapIndices() { m_index_stream_buffer.Remap(); }

  void UploadUtilityUniforms(const void* uniforms, u32 uniforms_size) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                         u32* out_offset) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format, u32* out_offset,
                         const void* palette_data, u32 palette_size,
                         TexelBufferFormat palette_format, u32* out_palette_offset) override;

protected:
  void ResetBuffer(u32 vertex_stride) override;
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override;
  void UploadUniforms() override;

  void UpdateVertexShaderConstants();
  void UpdateGeometryShaderConstants();
  void UpdatePixelShaderConstants();
  void UpdateCustomShaderConstants();

  // Allocates storage in the uniform buffer of the specified size. If this storage cannot be
  // allocated immediately, the current command buffer will be submitted and all stage's
  // constants will be re-uploaded. false will be returned in this case, otherwise true.
  bool ReserveConstantStorage();
  void UploadAllConstants();

  StreamBuffer m_vertex_stream_buffer;
  StreamBuffer m_index_stream_buffer;
  StreamBuffer m_uniform_stream_buffer;
  StreamBuffer m_texel_stream_buffer;
  std::array<DescriptorHandle, NUM_TEXEL_BUFFER_FORMATS> m_texel_buffer_views = {};
  DescriptorHandle m_vertex_srv = {};
  std::array<std::array<u32, 5>, 4> m_ring_history = {};
  u32 m_frame_number = 0;
  u32 m_seen_stalls = 0;

  // Pixel shader constants in the upload heap that can be used again, see UpdatePixelShaderConstants
  struct PixelConstantsCopy
  {
    u32 version = 0;
    u64 command_list = ~u64{0};
    decltype(PixelShaderConstants::texdims) texdims{};
    decltype(PixelShaderConstants::pack2) pack2{};
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
  };
  std::array<PixelConstantsCopy, 8> m_pixel_constants_copies;
  size_t m_next_pixel_constants_copy = 0;
  bool m_reuse_pixel_constants = true;

  static constexpr int INDEX_CHECK = 32;
  static constexpr int INDEX_COPY = 64;
  static constexpr int INDEX_WITH_VERTICES = 128;
  static constexpr int INDEX_REMAP = 512;
  static constexpr int INDEX_FROM_MEMORY = 1024;
  static constexpr int INDEX_BARRIERS = 2048;
  static constexpr int INDEX_32_BIT = 4096;
  static constexpr int INDEX_NONE = 8192;
  u32 m_index_buffer_size = INDEX_STREAM_BUFFER_SIZE;
  u32 m_index_alignment = sizeof(u16);
  bool m_misalign_indices = false;
  // At the first difference: what makes the written indices visible to the GPU again?
  void ExamineIndexBuffer(u32 offset, u32 size);
  u32 CountWrongIndices(u32 offset, u32 size);
  void LogMemoryState(const char* when);
  bool CreateIndexCopyResources();
  void AddIndexRange(u32 offset, u32 size);
  int m_draw_mode = 0;
  // Written parts of the index buffer in the current command list: offset and size
  std::vector<std::pair<u32, u32>> m_index_ranges;
  std::vector<u8> m_index_shadow;
  ComPtr<ID3D12Resource> m_index_readback;
  const u8* m_index_readback_pointer = nullptr;
  ComPtr<ID3D12Resource> m_index_gpu_buffer;
  struct CopyList
  {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    u64 fence = 0;
  };
  std::array<CopyList, 8> m_copy_lists;
  size_t m_next_copy_list = 0;
  u32 m_index_mismatches = 0;
  u32 m_index_checks = 0;
  bool m_index_dumped = false;
  ComPtr<ID3D12CommandAllocator> m_check_allocator;
  ComPtr<ID3D12GraphicsCommandList> m_check_list;
  ComPtr<ID3D12Fence> m_check_fence;
  u64 m_check_fence_value = 0;
  u32 m_page_faults = 0;
};

}  // namespace DX12
