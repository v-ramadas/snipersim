#ifndef __CACHESIM_MEMORY_MANAGER_H
#define __CACHESIM_MEMORY_MANAGER_H

// caching_protocol/type = cachesim: CacheSim (../../CacheSim, libcachesim_embed.so) is the whole cache hierarchy
// and DRAM model. Built on the fast_nehalem plumbing (MemoryManagerFast): no NoC, directory, Sniper DRAM or MMU;
// the core model gets each access's latency from CacheSim. One CacheSim instance serves every core; Sniper simulates
// cores on parallel host threads and CacheSim locks internally (src/embed.cc: L1D hits under a per-core spin lock,
// everything else under a global one).
//
// Config ([caching_protocol/cachesim]):
//   args = "<cachesim_multi options>"   e.g. "--config /path/sniper_gainestown.yaml --replacement-policy srrip"
// Statistics: <output dir>/cachesim.out. Instruction fetches are perfect (latency 0).

#include "memory_manager_fast.h"

namespace CacheSimMM
{
   class MemoryManager : public MemoryManagerFast
   {
      public:
         MemoryManager(Core* core, Network* network, ShmemPerfModel* shmem_perf_model);
         ~MemoryManager();

         // Detailed path (Core::initiateMemoryAccess): has the instruction address.
         HitWhere::where_t coreInitiateMemoryAccess(
               IntPtr eip,
               MemComponent::component_t mem_component,
               Core::lock_signal_t lock_signal,
               Core::mem_op_t mem_op_type,
               IntPtr address, UInt32 offset,
               Byte* data_buf, UInt32 data_length,
               Core::MemModeled modeled);

         // Cache-only / fast-forward path (Core::accessMemoryFast).
         SubsecondTime coreInitiateMemoryAccessFast(bool icache, Core::mem_op_t mem_op_type, IntPtr address);

         void enableModels();
         void disableModels();

      private:
         SubsecondTime access(bool icache, Core::mem_op_t mem_op_type, IntPtr address, IntPtr eip, SubsecondTime now);
         bool m_enabled;
         // Per-core stats for Sniper's sim.out (gen_simout.py needs dram.reads / dram.writes):
         // dram.reads = this core's demand accesses served by memory; dram.writes = 0 (CacheSim counts writebacks).
         UInt64 m_dram_reads, m_dram_writes;
         SubsecondTime m_dram_latency;   // dram.total-access-latency: full latency of the accesses DRAM served
         UInt64 m_loads, m_stores, m_load_misses, m_store_misses;   // L1-D
   };
}

#endif // __CACHESIM_MEMORY_MANAGER_H
