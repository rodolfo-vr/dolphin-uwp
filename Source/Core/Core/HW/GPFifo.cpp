// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/GPFifo.h"

#include <cstddef>
#include <cstring>
#if defined(_MSC_VER) && defined(_M_X86_64)
#include <intrin.h>
#endif

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/PixelEngine.h"

namespace GPFifo
{
// Blocks that have to be left before the end of the FIFO for the direct mode: more than the JIT and the
// interpreter write between two checks of the pipe
constexpr u32 DIRECT_MODE_MARGIN = GATHER_PIPE_EXTRA_SIZE / GATHER_PIPE_SIZE + 1;

GPFifoManager::GPFifoManager(Core::System& system) : m_system(system)
{
}

// 32 Byte gather pipe with extra space
// Overfilling is no problem (up to the real limit), CheckGatherPipe will blast the
// contents in nicely sized chunks
//
// Other optimizations to think about:
// - If the GP is NOT linked to the FIFO, just blast to memory byte by word
// - If the GP IS linked to the FIFO, use a fast wrapping buffer and skip writing to memory
//
// Both of these should actually work! Only problem is that we have to decide at run time,
// the same function could use both methods. Compile 2 different versions of each such block?

size_t GPFifoManager::GetGatherPipeCount()
{
  const auto& ppc_state = m_system.GetPPCState();
  return ppc_state.gather_pipe_ptr - ppc_state.gather_pipe_base_ptr;
}

void GPFifoManager::SetGatherPipeCount(size_t size)
{
  auto& ppc_state = m_system.GetPPCState();
  ppc_state.gather_pipe_ptr = ppc_state.gather_pipe_base_ptr + size;
}

void GPFifoManager::DoState(PointerWrap& p)
{
  if (p.IsReadMode())
  {
    m_burst_pending = m_burst_blocks_left = 0;
    m_direct_mode = false;
    m_system.GetPPCState().gather_pipe_base_ptr = m_gather_pipe;
  }
  else
  {
    EndBursts();
  }

  p.Do(m_gather_pipe);
  u32 pipe_count = static_cast<u32>(GetGatherPipeCount());
  p.Do(pipe_count);
  SetGatherPipeCount(pipe_count);
}

void GPFifoManager::Init()
{
  m_burst_pending = m_burst_blocks_left = 0;
  m_direct_mode = false;
  m_system.GetPPCState().gather_pipe_base_ptr = m_gather_pipe;
  ResetGatherPipe();
  memset(m_gather_pipe, 0, sizeof(m_gather_pipe));
}

bool GPFifoManager::IsBNE() const
{
  // TODO: It's not clear exactly when the BNE (buffer not empty) bit is set.
  // The PPC 750cl manual says in section 2.1.2.12 "Write Pipe Address Register (WPAR)" (page 78):
  // "A mfspr WPAR is used to read the BNE bit to check for any outstanding data transfers."
  // In section 9.4.2 "Write Gather Pipe Operation" (page 327) it says:
  // "Software can check WPAR[BNE] to determine if the buffer is empty or not."
  // On page 327, it also says "The only way for software to flush out a partially full 32 byte
  // block is to fill up the block with dummy data,."
  // On page 328, it says: "Before disabling the write gather pipe, the WPAR[BNE] bit should be
  // tested to insure that all outstanding transfers from the buffer to the bus have completed."
  //
  // GXRedirectWriteGatherPipe and GXRestoreWriteGatherPipe (used for display lists) wait for
  // the bit to be 0 before continuing, so it can't be a case of any data existing in the FIFO;
  // it might be a case of over 32 bytes being stored pending transfer to memory? For now, always
  // return false since that prevents hangs in games that use display lists.
  return false;
}

void GPFifoManager::ResetGatherPipe()
{
  SetGatherPipeCount(0);
}

void GPFifoManager::UpdateGatherPipe()
{
  size_t pipe_count = GetGatherPipeCount();

  if (m_direct_mode)
  {
    const u32 bytes = static_cast<u32>(pipe_count) & ~(GATHER_PIPE_SIZE - 1);
    m_system.GetPPCState().gather_pipe_base_ptr += bytes;
    m_burst_ptr += bytes;
    m_burst_blocks_left -= bytes / GATHER_PIPE_SIZE;
    m_burst_pending += bytes;
#if defined(_MSC_VER) && defined(_M_X86_64)
    // The GPU thread has read these cache lines last, fetching them back takes a while
    if ((reinterpret_cast<uintptr_t>(m_burst_ptr) & 32) == 0)
      _m_prefetchw(m_burst_ptr + 4 * 64);
#endif
    if (m_burst_blocks_left < DIRECT_MODE_MARGIN)
      LeaveDirectMode();
    if (m_burst_pending >= m_burst_limit)
      PublishBursts();
    return;
  }

  const u8* source = m_gather_pipe;
  for (; pipe_count >= GATHER_PIPE_SIZE; pipe_count -= GATHER_PIPE_SIZE, source += GATHER_PIPE_SIZE)
  {
    if (m_burst_blocks_left != 0)
    {
#if defined(_MSC_VER) && defined(_M_X86_64)
      // The GPU thread has read these cache lines last, fetching them back takes a while
      if ((reinterpret_cast<uintptr_t>(m_burst_ptr) & 63) == 0)
        _m_prefetchw(m_burst_ptr + 4 * 64);
#endif
      std::memcpy(m_burst_ptr, source, GATHER_PIPE_SIZE);
      m_burst_ptr += GATHER_PIPE_SIZE;
      m_burst_pending += GATHER_PIPE_SIZE;
      if (--m_burst_blocks_left == 0 || m_burst_pending >= m_burst_limit)
        PublishBursts();
      continue;
    }

    // copy the GatherPipe
    auto& processor_interface = m_system.GetProcessorInterface();
    m_system.GetMemory().CopyToEmu(processor_interface.m_fifo_cpu_write_pointer, source,
                                   GATHER_PIPE_SIZE);

    // increase the CPUWritePointer
    if (processor_interface.m_fifo_cpu_write_pointer == processor_interface.m_fifo_cpu_end)
      processor_interface.m_fifo_cpu_write_pointer = processor_interface.m_fifo_cpu_base;
    else
      processor_interface.m_fifo_cpu_write_pointer += GATHER_PIPE_SIZE;

    m_system.GetCommandProcessor().GatherPipeBursted();

    if (m_burst_limit > GATHER_PIPE_SIZE)
      StartBursts();
  }
  // From here on without the copy, if possible
  const bool enter_direct_mode = m_burst_linked && m_burst_blocks_left > DIRECT_MODE_MARGIN;

  // Move back the spill bytes. There are less than 32 of them and room for more behind them.
  if (source != m_gather_pipe)
  {
    static_assert(GATHER_PIPE_EXTRA_SIZE >= 2 * GATHER_PIPE_SIZE);
    u8 spill[GATHER_PIPE_SIZE];
    if (source <= m_gather_pipe + sizeof(m_gather_pipe) - GATHER_PIPE_SIZE)
    {
      std::memcpy(spill, source, GATHER_PIPE_SIZE);
      std::memcpy(m_gather_pipe, spill, GATHER_PIPE_SIZE);
    }
  }
  SetGatherPipeCount(pipe_count);

  if (enter_direct_mode)
    EnterDirectMode();
}

void GPFifoManager::EnterDirectMode()
{
  auto& ppc_state = m_system.GetPPCState();
  const size_t pipe_count = GetGatherPipeCount();
  std::memcpy(m_burst_ptr, m_gather_pipe, pipe_count);
  ppc_state.gather_pipe_base_ptr = m_burst_ptr;
  SetGatherPipeCount(pipe_count);
  m_direct_mode = true;
}

void GPFifoManager::LeaveDirectMode()
{
  if (!m_direct_mode)
    return;
  auto& ppc_state = m_system.GetPPCState();
  const size_t pipe_count = GetGatherPipeCount();
  std::memcpy(m_gather_pipe, ppc_state.gather_pipe_base_ptr, pipe_count);
  ppc_state.gather_pipe_base_ptr = m_gather_pipe;
  SetGatherPipeCount(pipe_count);
  m_direct_mode = false;
}

void GPFifoManager::StartBursts()
{
  const auto& processor_interface = m_system.GetProcessorInterface();
  const u32 start = processor_interface.m_fifo_cpu_write_pointer;
  const u32 end = processor_interface.m_fifo_cpu_end;
  if (start < processor_interface.m_fifo_cpu_base || start >= end)
    return;

  bool linked;
  if (!m_system.GetCommandProcessor().CanBatchBursts(&linked))
    return;

  u8* const ptr = m_system.GetMemory().GetPointerForRange(start, end - start);
  if (!ptr)
    return;

  m_burst_ptr = ptr;
  m_burst_linked = linked;
  // The block at the end address itself still belongs to the FIFO, the slow way does that one
  m_burst_blocks_left = (end - start) / GATHER_PIPE_SIZE;
}

// GXSetDrawDone writes 61 45000002 and fills up the 32 byte block with zeros
bool GPFifoManager::HasDrawDone(const u8* data, u32 size)
{
  const u8* const end = data + size;
  for (const u8* p = data; end - p >= 5; ++p)
  {
    p = static_cast<const u8*>(std::memchr(p, 0x61, end - p - 4));
    if (!p)
      return false;
    if (p[1] != 0x45 || p[2] != 0 || p[3] != 0 || p[4] != 2)
      continue;
    const u8* rest = p + 5;
    while (rest < end && (reinterpret_cast<uintptr_t>(rest) & (GATHER_PIPE_SIZE - 1)) && *rest == 0)
      ++rest;
    if (rest == end || !(reinterpret_cast<uintptr_t>(rest) & (GATHER_PIPE_SIZE - 1)))
      return true;
  }
  return false;
}

void GPFifoManager::PublishBursts()
{
  if (m_burst_pending == 0)
    return;
  if (m_early_finish && m_burst_linked)
  {
    const bool done = HasDrawDone(m_burst_ptr - m_burst_pending, m_burst_pending);
    const u32 bytes = m_burst_pending;
    m_burst_pending = 0;
    m_system.GetProcessorInterface().m_fifo_cpu_write_pointer += bytes;
    m_system.GetCommandProcessor().BurstsWritten(bytes);
    if (done)
      m_system.GetPixelEngine().SetFinishFromCPU();
    return;
  }
  const u32 bytes = m_burst_pending;
  m_burst_pending = 0;
  m_system.GetProcessorInterface().m_fifo_cpu_write_pointer += bytes;
  m_system.GetCommandProcessor().BurstsWritten(m_burst_linked ? bytes : 0);
}

void GPFifoManager::EndBursts()
{
  LeaveDirectMode();
  PublishBursts();
  m_burst_blocks_left = 0;
}

void GPFifoManager::FastCheckGatherPipe()
{
  if (GetGatherPipeCount() >= GATHER_PIPE_SIZE)
  {
    UpdateGatherPipe();
  }
}

void GPFifoManager::CheckGatherPipe()
{
  if (GetGatherPipeCount() >= GATHER_PIPE_SIZE)
  {
    UpdateGatherPipe();

    // Profile where slow FIFO writes are occurring.
    m_system.GetJitInterface().CompileExceptionCheck(JitInterface::ExceptionType::FIFOWrite);
  }
}

void GPFifoManager::Write8(const u8 value)
{
  FastWrite8(value);
  CheckGatherPipe();
}

void GPFifoManager::Write16(const u16 value)
{
  FastWrite16(value);
  CheckGatherPipe();
}

void GPFifoManager::Write32(const u32 value)
{
  FastWrite32(value);
  CheckGatherPipe();
}

void GPFifoManager::Write64(const u64 value)
{
  FastWrite64(value);
  CheckGatherPipe();
}

void GPFifoManager::FastWrite8(const u8 value)
{
  auto& ppc_state = m_system.GetPPCState();
  *ppc_state.gather_pipe_ptr = value;
  ppc_state.gather_pipe_ptr += sizeof(u8);
}

void GPFifoManager::FastWrite16(u16 value)
{
  value = Common::swap16(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u16));
  ppc_state.gather_pipe_ptr += sizeof(u16);
}

void GPFifoManager::FastWrite32(u32 value)
{
  value = Common::swap32(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u32));
  ppc_state.gather_pipe_ptr += sizeof(u32);
}

void GPFifoManager::FastWrite64(u64 value)
{
  value = Common::swap64(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u64));
  ppc_state.gather_pipe_ptr += sizeof(u64);
}

void UpdateGatherPipe(GPFifoManager& gpfifo)
{
  gpfifo.UpdateGatherPipe();
}

void FastCheckGatherPipe(GPFifoManager& gpfifo)
{
  gpfifo.FastCheckGatherPipe();
}

void CheckGatherPipe(GPFifoManager& gpfifo)
{
  gpfifo.CheckGatherPipe();
}
}  // namespace GPFifo
