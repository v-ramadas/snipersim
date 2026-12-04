#include "memory_manager.h"
#include "simulator.h"
#include "config.h"
#include "config.hpp"
#include "core.h"
#include "performance_model.h"
#include "lock.h"
#include "log.h"
#include "stats.h"

#include <cstdlib>

// CacheSim's embedding API (plain types only; CacheSim's other headers clash with Sniper's Core / Cache).
#include CACHESIM_EMBED_HEADER

namespace CacheSimMM
{

namespace {
   // "${CACHESIM_DIR}" in caching_protocol/cachesim/args expands to $CACHESIM_DIR from the environment if set,
   // else to the CacheSim checkout the simulator was built against (CMake CACHESIM_DIR), so configs carry no
   // machine-specific paths.
   String expandCacheSimDir(String args)
   {
      const String key = "${CACHESIM_DIR}";
      const char* env = getenv("CACHESIM_DIR");
      const String dir = (env && *env) ? String(env) : String(CACHESIM_DIR);
      for (size_t pos = args.find(key); pos != String::npos; pos = args.find(key, pos + dir.size()))
         args.replace(pos, key.size(), dir);
      return args;
   }

   Lock g_lock;             // construction / destruction (init, finish); accesses lock inside CacheSim (embed.cc)
   UInt32 g_live = 0;       // memory managers alive; the last one to go prints CacheSim's stats
   bool g_initialised = false;
}

MemoryManager::MemoryManager(Core* core, Network* network, ShmemPerfModel* shmem_perf_model)
   : MemoryManagerFast(core, network, shmem_perf_model)
   , m_enabled(false)
   , m_dram_reads(0), m_dram_writes(0), m_dram_latency(SubsecondTime::Zero()), m_loads(0), m_stores(0), m_load_misses(0), m_store_misses(0)
{
   registerStatsMetric("dram", core->getId(), "reads", &m_dram_reads);
   registerStatsMetric("dram", core->getId(), "writes", &m_dram_writes);
   registerStatsMetric("dram", core->getId(), "total-access-latency", &m_dram_latency);
   registerStatsMetric("L1-D", core->getId(), "loads", &m_loads);
   registerStatsMetric("L1-D", core->getId(), "stores", &m_stores);
   registerStatsMetric("L1-D", core->getId(), "load-misses", &m_load_misses);
   registerStatsMetric("L1-D", core->getId(), "store-misses", &m_store_misses);
   ScopedLock sl(g_lock);
   ++g_live;
   if (!g_initialised)
   {
      String args = expandCacheSimDir(Sim()->getCfg()->hasKey("caching_protocol/cachesim/args") ? Sim()->getCfg()->getString("caching_protocol/cachesim/args") : String(""));
      String stats = Sim()->getConfig()->formatOutputFileName("cachesim.out");
      UInt32 cores = Sim()->getConfig()->getApplicationCores();
      char err[1024] = "";
      if (!cachesim_embed::init(args.c_str(), cores, stats.c_str(), err, sizeof(err)))
         LOG_PRINT_ERROR("cachesim memory manager: %s", err);
      // CacheSim's latencies are in its own cycles (cpu_frequency); warn if the core runs at another frequency.
      UInt64 core_period_fs = SubsecondTime::NS(1).getFS() * 1000 / UInt64(Sim()->getCfg()->getFloat("perf_model/core/frequency") * 1000);
      if (cachesim_embed::period_fs() != core_period_fs)
         fprintf(stderr, "[cachesim] note: CacheSim clock period %lu fs, core clock period %lu fs (lookup cycles are CacheSim's)\n",
                 (unsigned long)cachesim_embed::period_fs(), (unsigned long)core_period_fs);
      g_initialised = true;
   }
}

MemoryManager::~MemoryManager()
{
   ScopedLock sl(g_lock);
   if (--g_live == 0 && g_initialised)
   {
      cachesim_embed::finish();
      g_initialised = false;
   }
}

void MemoryManager::enableModels() { m_enabled = true; }
void MemoryManager::disableModels() { m_enabled = false; }

SubsecondTime MemoryManager::access(bool icache, Core::mem_op_t mem_op_type, IntPtr address, IntPtr eip, SubsecondTime now)
{
   // Perfect instruction cache; only the region of interest (models enabled) reaches CacheSim.
   if (icache || !m_enabled)
      return SubsecondTime::Zero();
   Core* core = getCore();
   if ((UInt32)core->getId() >= Sim()->getConfig()->getApplicationCores())
      return SubsecondTime::Zero();
   bool is_write = mem_op_type != Core::READ;   // WRITE, or READ_EX (read for ownership)
   UInt64 instructions = core->getPerformanceModel()->getInstructionCount();
   // No lock here: cachesim_embed::access locks itself (per-core spin lock for L1D hits, global one otherwise).
   int served_by = 0;
   UInt64 fs = cachesim_embed::access(core->getId(), address, eip, is_write, now.getFS(), instructions, &served_by);
   if (is_write) { ++m_stores; if (served_by > 0) ++m_store_misses; }
   else          { ++m_loads;  if (served_by > 0) ++m_load_misses; }
   if (served_by >= cachesim_embed::num_levels())
   {
      ++m_dram_reads;
      m_dram_latency += SubsecondTime::FS(fs);
   }
   return SubsecondTime::FS(fs);
}

HitWhere::where_t MemoryManager::coreInitiateMemoryAccess(
      IntPtr eip,
      MemComponent::component_t mem_component,
      Core::lock_signal_t lock_signal,
      Core::mem_op_t mem_op_type,
      IntPtr address, UInt32 offset,
      Byte* data_buf, UInt32 data_length,
      Core::MemModeled modeled)
{
   assert(data_buf == NULL);
   // Core::initiateMemoryAccess set the USER_THREAD time to the access's issue time; address is line-aligned.
   SubsecondTime now = getShmemPerfModel()->getElapsedTime(ShmemPerfModel::_USER_THREAD);
   SubsecondTime latency = access(mem_component == MemComponent::L1_ICACHE, mem_op_type, address + offset, eip, now);
   getShmemPerfModel()->incrElapsedTime(latency, ShmemPerfModel::_USER_THREAD);
   if (latency > SubsecondTime::Zero())
      return HitWhere::MISS;
   else
      return HitWhere::where_t(mem_component);
}

SubsecondTime MemoryManager::coreInitiateMemoryAccessFast(bool icache, Core::mem_op_t mem_op_type, IntPtr address)
{
   return access(icache, mem_op_type, address, 0, getCore()->getPerformanceModel()->getElapsedTime());
}

}
