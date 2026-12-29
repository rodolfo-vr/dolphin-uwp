// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

class PointerWrap;

namespace Core
{
class System;
}

namespace GPFifo
{
// This address is configurable in the WPAR SPR, but all games put it at this address
// (and presumably the hardware backing this system uses this address).
constexpr u32 GATHER_PIPE_PHYSICAL_ADDRESS = 0x0C008000;

constexpr u32 GATHER_PIPE_SIZE = 32;
constexpr u32 GATHER_PIPE_EXTRA_SIZE = GATHER_PIPE_SIZE * 16;

class GPFifoManager final
{
public:
  explicit GPFifoManager(Core::System& system);

  // Init
  void Init();
  void DoState(PointerWrap& p);

  // ResetGatherPipe
  void ResetGatherPipe();
  void UpdateGatherPipe();
  void CheckGatherPipe();
  void FastCheckGatherPipe();

  // Fast way for the blocks that go to the same FIFO one after the other: they are written to memory
  // at once, but the pointers and the GPU thread only hear about several of them together. Whoever
  // looks at the pointers calls PublishBursts first, whoever changes them or the way the FIFOs are
  // linked calls EndBursts. CPU thread only.
  void SetBurstBatch(u32 blocks) { m_burst_limit = blocks * GATHER_PIPE_SIZE; }
  // Look for the command that ends a picture, see PixelEngineManager::SetFinishFromCPU
  void SetEarlyFinish(bool enable) { m_early_finish = enable; }
  void PublishBursts();
  void EndBursts();

  bool IsBNE() const;

  // Write
  void Write8(u8 value);
  void Write16(u16 value);
  void Write32(u32 value);
  void Write64(u64 value);

  // These expect pre-byteswapped values
  // Also there's an upper limit of about 512 per batch
  // Most likely these should be inlined into JIT instead
  void FastWrite8(u8 value);
  void FastWrite16(u16 value);
  void FastWrite32(u32 value);
  void FastWrite64(u64 value);

private:
  void StartBursts();
  void EnterDirectMode();
  void LeaveDirectMode();
  static bool HasDrawDone(const u8* data, u32 size);

  size_t GetGatherPipeCount();
  void SetGatherPipeCount(size_t size);

  // More room for the fastmodes
  alignas(GATHER_PIPE_SIZE) u8 m_gather_pipe[GATHER_PIPE_EXTRA_SIZE]{};

  u8* m_burst_ptr = nullptr;
  u32 m_burst_blocks_left = 0;  // until the pointer has to go back to the start, 0 = the slow way
  u32 m_burst_pending = 0;      // bytes in memory the pointers do not cover yet
  u32 m_burst_limit = GATHER_PIPE_SIZE;
  bool m_burst_linked = false;
  bool m_early_finish = false;

  // In the direct mode the pointers of the gather pipe point right into the FIFO in memory, so that
  // nothing has to be copied. Only for the FIFO the GPU is reading: up to a pipe full of bytes
  // behind the write pointer is written early, and there is always room for that in this one.
  bool m_direct_mode = false;

  Core::System& m_system;
};

// For use from the JIT.
void UpdateGatherPipe(GPFifoManager& gpfifo);
void FastCheckGatherPipe(GPFifoManager& gpfifo);
void CheckGatherPipe(GPFifoManager& gpfifo);
}  // namespace GPFifo
