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
//   mshr = true                  limit each core's L1-D misses in flight to perf_model/l1_dcache/outstanding_misses
//                                (as the parametric cache controller does; false = only the core's load queue limits)
//   mshr_inflight_hits = true    an L1-D hit to a line whose miss is still in flight waits for that miss
//   mshr_model = interval        interval: MSHR occupancy is counted at each miss's own issue time, whatever order
//                                misses arrive in (the ROB core issues out of time order); sniper: Sniper's
//                                ContentionModel, which lets a miss older than the last one through for free
//   mshr_wait_before_start = true   interval: a hit issued before its line's (MSHR-delayed) miss starts also waits
// Debug: CACHESIM_MSHR_LOG=<prefix> writes <prefix>.<core>, 5 x uint64 per access: now fs, start fs, latency fs,
// line, flags (bit 0 write, bit 1 in-flight hit, bits 8+ served_by); CACHESIM_MSHR_LOG_MAX records per core (20M).
// Statistics: <output dir>/cachesim.out. Instruction fetches are perfect (latency 0).

#include "memory_manager_fast.h"
#include "contention_model.h"
#include "mshr_model.h"

#include <cstdio>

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
         // L1-D MSHRs (mshr_model.h): one entry per 64B line miss in flight, held until the miss completes. Only
         // this core's thread uses them (no lock).
         bool m_mshr_enabled, m_mshr_sniper;
         UInt32 m_mshr_count;
         MshrModel m_mshr;                         // mshr_model = interval
         ContentionModel m_l1_mshr;                // mshr_model = sniper
         SubsecondTime m_mshr_latency;             // L1-D.mshr-latency: waiting for a free MSHR
         SubsecondTime m_inflight_latency;         // L1-D.inflight-hit-latency: hits waiting for their line's miss
         UInt64 m_load_overlapping, m_store_overlapping;   // L1-D.{load,store}-overlapping-misses
         FILE* m_mshr_log;                         // $CACHESIM_MSHR_LOG.<core>: one record per access (tests)
         UInt64 m_mshr_log_left;
   };
}

#endif // __CACHESIM_MEMORY_MANAGER_H
