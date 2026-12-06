#ifndef __CACHESIM_MSHR_MODEL_H
#define __CACHESIM_MSHR_MODEL_H

// L1-D MSHR model of the cachesim memory manager (memory_manager.cc), kept free of Sniper types so that
// tests/mshr_test.cc can drive it with scripted access times against the real CacheSim library. Times are in
// femtoseconds.
//
// A core's MSHRs are a ring of its last `history` misses as [start, end) intervals tagged with the 64B line.
//  - An access issued at `now` may start at the earliest t >= now at which fewer than n recorded misses cover t.
//  - CacheSim is called at that start time; a miss then holds an MSHR for [start, start + latency).
//  - A hit (CacheSim installs a line when its miss starts) to a line whose miss is still in flight waits for it.

#include <cstdint>
#include <vector>

namespace CacheSimMM
{

class MshrModel
{
   public:
      struct Entry { uint64_t start, end, line; };

      struct Options
      {
         uint32_t n = 10;               // MSHRs (0: no limit, no in-flight tracking)
         uint32_t history = 80;         // misses remembered (in flight or queued for an MSHR); must be > n. The plug
                                        // sets it to the core's load + store queue entries, the most memops a core
                                        // can have outstanding
         bool inflight_hits = true;     // a hit to a line in flight waits for its miss
         bool wait_before_start = true; // ... also when the hit issues before that miss's (delayed) start
      };

      // Corner-case counters (the stats the tests and the Sniper run report).
      struct Stats
      {
         uint64_t misses = 0;
         uint64_t waits = 0;              // misses that waited for a free MSHR
         uint64_t outoforder = 0;         // accesses issued before an earlier access's issue time
         uint64_t overwrite_active = 0;   // ring slot reused while its miss was still in flight
         uint64_t overfull = 0;           // a new miss pushes occupancy above n somewhere in its interval
         uint64_t inflight_loads = 0, inflight_stores = 0;   // hits charged for a miss in flight
         uint64_t hit_before_start = 0;   // hit issued before its line's miss starts (its MSHR wait)
         uint64_t hit_during_wait = 0;    // hit issued while all MSHRs are busy (CacheSim saw the delayed time)
         uint64_t double_miss = 0;        // miss to a line whose earlier miss is still in flight
         uint64_t mshr_wait_fs = 0, inflight_wait_fs = 0;
      };

      struct Result
      {
         uint64_t latency;      // charged to the core, from now
         uint64_t start;        // when the access reached CacheSim
         int served_by;         // CacheSim's level (0 = L1D)
         bool inflight;         // a hit that waited for a miss in flight
         uint64_t mshr_wait;    // miss: start - now
         uint64_t inflight_wait;// in-flight hit: time beyond CacheSim's hit latency
      };

      explicit MshrModel(const Options& o)
         : m_opt(o), m_ring(o.history, Entry{0, 0, ~uint64_t(0)}), m_next(0), m_last_now(0), m_max_start(0) {}

      const Options& options() const { return m_opt; }
      const Stats& stats() const { return m_stats; }
      Stats& stats() { return m_stats; }   // for registering the counters with Sniper's statistics
      bool enabled() const { return m_opt.n > 0; }

      // Recorded misses covering t.
      uint32_t busyAt(uint64_t t) const
      {
         uint32_t busy = 0;
         for (const Entry& e : m_ring)
            if (e.start <= t && t < e.end)
               ++busy;
         return busy;
      }

      // Earliest t >= now with a free MSHR. Occupancy only falls at an interval's end, so the candidates are now and
      // the ends after it.
      uint64_t startTime(uint64_t now) const
      {
         uint64_t t = now;
         while (true)
         {
            uint32_t busy = 0;
            uint64_t next = UINT64_MAX;
            for (const Entry& e : m_ring)
               if (e.start <= t && t < e.end)
               {
                  ++busy;
                  if (e.end < next) next = e.end;
               }
            if (busy < m_opt.n)
               return t;
            t = next;
         }
      }

      // End of the latest miss to `line` in flight at `now` (now < end; with require_started also start <= now),
      // 0 if none.
      uint64_t inflightEnd(uint64_t line, uint64_t now, bool require_started) const
      {
         uint64_t end = 0;
         for (const Entry& e : m_ring)
            if (e.line == line && now < e.end && (!require_started || e.start <= now) && e.end > end)
               end = e.end;
         return end;
      }

      // One access. cachesim(start_fs, &served_by) performs it in CacheSim and returns CacheSim's latency (fs).
      template <class F>
      Result access(uint64_t now, uint64_t address, bool is_write, F&& cachesim)
      {
         const uint64_t line = address & ~uint64_t(63);
         if (!enabled())
         {
            int served_by = 0;
            uint64_t fs = cachesim(now, &served_by);
            return Result{fs, now, served_by, false, 0, 0};
         }
         if (now < m_last_now) ++m_stats.outoforder;
         else m_last_now = now;

         const uint64_t start = startTime(now);
         int served_by = 0;
         const uint64_t fs = cachesim(start, &served_by);
         Result r{fs, start, served_by, false, 0, 0};
         if (served_by > 0)
         {
            ++m_stats.misses;
            if (start > now) { ++m_stats.waits; m_stats.mshr_wait_fs += start - now; }
            if (inflightEnd(line, start, true)) ++m_stats.double_miss;
            r.latency = (start - now) + fs;
            r.mshr_wait = start - now;
            insert(now, Entry{start, start + fs, line});
         }
         else
         {
            if (start > now) ++m_stats.hit_during_wait;
            if (inflightEnd(line, now, false) && !inflightEnd(line, now, true)) ++m_stats.hit_before_start;
            if (m_opt.inflight_hits)
            {
               const uint64_t done = inflightEnd(line, now, !m_opt.wait_before_start);
               if (done > now + fs)
               {
                  r.inflight = true;
                  ++(is_write ? m_stats.inflight_stores : m_stats.inflight_loads);
                  m_stats.inflight_wait_fs += done - now - fs;
                  r.inflight_wait = done - now - fs;
                  r.latency = done - now;
               }
            }
         }
         return r;
      }

   private:
      void insert(uint64_t now, const Entry& n)
      {
         Entry& slot = m_ring[m_next];
         if (slot.end > now) ++m_stats.overwrite_active;
         // Occupancy was checked at n.start only; misses recorded to start later inside [n.start, n.end) could now
         // exceed n. Check at each such start (rare: needs a recorded start after n.start).
         slot = Entry{0, 0, ~uint64_t(0)};
         if (n.start < m_max_start)
         {
            bool over = false;
            for (const Entry& e : m_ring)
               if (e.start > n.start && e.start < n.end && busyAt(e.start) + 1 > m_opt.n) { over = true; break; }
            if (over) ++m_stats.overfull;
         }
         slot = n;
         if (n.start > m_max_start) m_max_start = n.start;
         m_next = (m_next + 1) % m_opt.history;
      }

      Options m_opt;
      std::vector<Entry> m_ring;
      uint32_t m_next;
      uint64_t m_last_now, m_max_start;
      Stats m_stats;
};

}

#endif // __CACHESIM_MSHR_MODEL_H
