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
#include "itostr.h"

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
   , m_mshr_enabled(Sim()->getCfg()->getBoolDefault("caching_protocol/cachesim/mshr", true))
   , m_mshr_sniper(Sim()->getCfg()->hasKey("caching_protocol/cachesim/mshr_model")
                   && Sim()->getCfg()->getString("caching_protocol/cachesim/mshr_model") == "sniper")
   , m_mshr_count(Sim()->getCfg()->getIntArray("perf_model/l1_dcache/outstanding_misses", core->getId()))
   , m_mshr([&]{
        MshrModel::Options o;
        o.n = m_mshr_enabled && !m_mshr_sniper ? m_mshr_count : 0;
        o.inflight_hits = Sim()->getCfg()->getBoolDefault("caching_protocol/cachesim/mshr_inflight_hits", true);
        o.wait_before_start = Sim()->getCfg()->getBoolDefault("caching_protocol/cachesim/mshr_wait_before_start", true);
        o.history = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_loads", core->getId())
                  + Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_stores", core->getId());
        return o; }())
   , m_l1_mshr("L1-D-mshr", core->getId(), m_mshr_enabled && m_mshr_sniper ? m_mshr_count : 0)
   , m_mshr_latency(SubsecondTime::Zero()), m_inflight_latency(SubsecondTime::Zero())
   , m_load_overlapping(0), m_store_overlapping(0)
   , m_mshr_log(NULL), m_mshr_log_left(0)
{
   if (m_mshr_enabled && m_mshr_count == 0)
      LOG_PRINT_ERROR("cachesim: perf_model/l1_dcache/outstanding_misses must be > 0 with caching_protocol/cachesim/mshr");
   if (m_mshr.enabled())
   {
      if (m_mshr_count >= m_mshr.options().history)
         LOG_PRINT_ERROR("cachesim: %u MSHRs need a longer miss history than %u (mshr_model.h)", m_mshr_count, m_mshr.options().history);
      MshrModel::Stats& st = m_mshr.stats();
      registerStatsMetric("L1-D-mshr", core->getId(), "num-requests", &st.misses);
      registerStatsMetric("L1-D-mshr", core->getId(), "num-waits", &st.waits);
      registerStatsMetric("L1-D-mshr", core->getId(), "requests-out-of-order", &st.outoforder);
      registerStatsMetric("L1-D-mshr", core->getId(), "overwrite-active", &st.overwrite_active);
      registerStatsMetric("L1-D-mshr", core->getId(), "overfull", &st.overfull);
      registerStatsMetric("L1-D-mshr", core->getId(), "hit-before-start", &st.hit_before_start);
      registerStatsMetric("L1-D-mshr", core->getId(), "hit-during-wait", &st.hit_during_wait);
      registerStatsMetric("L1-D-mshr", core->getId(), "double-miss", &st.double_miss);
   }
   if (const char* log = getenv("CACHESIM_MSHR_LOG"))
   {
      String path = String(log) + "." + itostr(core->getId());
      m_mshr_log = fopen(path.c_str(), "wb");
      LOG_ASSERT_ERROR(m_mshr_log, "cachesim: cannot open %s", path.c_str());
      const char* max = getenv("CACHESIM_MSHR_LOG_MAX");
      m_mshr_log_left = max ? strtoull(max, NULL, 10) : 20000000;
   }
   registerStatsMetric("L1-D", core->getId(), "mshr-latency", &m_mshr_latency);
   registerStatsMetric("L1-D", core->getId(), "inflight-hit-latency", &m_inflight_latency);
   registerStatsMetric("L1-D", core->getId(), "load-overlapping-misses", &m_load_overlapping);
   registerStatsMetric("L1-D", core->getId(), "store-overlapping-misses", &m_store_overlapping);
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
   if (m_mshr_log) fclose(m_mshr_log);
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
   const UInt64 line = address & ~UInt64(63);   // the L1-D's 64B line, whatever block size the LLC uses
   // No lock here: cachesim_embed::access locks itself (per-core spin lock for L1D hits, global one otherwise).
   auto cachesim = [&](uint64_t t_fs, int* sb) {
      return cachesim_embed::access(core->getId(), address, eip, is_write, t_fs, instructions, sb); };
   SubsecondTime latency, start = now;
   int served_by = 0;
   bool inflight = false;
   if (m_mshr_enabled && m_mshr_sniper)
   {
      // Sniper's ContentionModel: getStartTime treats an issue time older than the last miss's start as free.
      start = m_l1_mshr.getStartTime(now);
      UInt64 fs = cachesim(start.getFS(), &served_by);
      latency = SubsecondTime::FS(fs);
      if (served_by > 0)
      {
         latency += start - now;
         m_mshr_latency += start - now;
         m_l1_mshr.getCompletionTime(start, SubsecondTime::FS(fs), line);
      }
      else if (m_mshr.options().inflight_hits)
      {
         SubsecondTime done = m_l1_mshr.getTagCompletionTime(line);
         if (done != SubsecondTime::MaxTime() && done > now + latency)
         {
            inflight = true;
            m_inflight_latency += done - now - latency;
            latency = done - now;
         }
      }
   }
   else
   {
      // mshr_model.h (pass-through when the limit is off).
      MshrModel::Result r = m_mshr.access(now.getFS(), address, is_write, cachesim);
      latency = SubsecondTime::FS(r.latency);
      start = SubsecondTime::FS(r.start);
      served_by = r.served_by;
      inflight = r.inflight;
      m_mshr_latency += SubsecondTime::FS(r.mshr_wait);
      m_inflight_latency += SubsecondTime::FS(r.inflight_wait);
   }
   if (inflight) ++(is_write ? m_store_overlapping : m_load_overlapping);
   if (m_mshr_log && m_mshr_log_left)
   {
      --m_mshr_log_left;
      UInt64 rec[5] = { now.getFS(), start.getFS(), latency.getFS(), line,
                        UInt64(is_write) | (UInt64(inflight) << 1) | (UInt64(served_by) << 8) };
      fwrite(rec, sizeof(rec), 1, m_mshr_log);
   }
   if (is_write) { ++m_stores; if (served_by > 0) ++m_store_misses; }
   else          { ++m_loads;  if (served_by > 0) ++m_load_misses; }
   if (served_by >= cachesim_embed::num_levels())
   {
      ++m_dram_reads;
      m_dram_latency += latency;
   }
   return latency;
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
