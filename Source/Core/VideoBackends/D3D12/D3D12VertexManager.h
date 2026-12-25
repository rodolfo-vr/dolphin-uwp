// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>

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
};

}  // namespace DX12
