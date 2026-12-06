// Tests of the cachesim memory manager's L1-D MSHR model (../mshr_model.h).
//   model:            scripted hit/miss outcomes (no CacheSim) - timing rules and corner-case counters
//   rwr [shared]:     read -> write -> read of one line while its miss is in flight, against the real CacheSim
//                     library (libcachesim_embed.so): the write and the second read wait for the miss and are L1D
//                     hits (no second MSHR or memory request); 'shared': another core reads the line first
//   dirty <r|w>:      R (+W) of a line, then conflicting lines evict it to memory: DRAM writes are printed to
//                     the stats file, so 'w' must show one more DRAM write than 'r'
// Build: see build.sh next to this file.
#include "../mshr_model.h"
#include CACHESIM_EMBED_HEADER

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using CacheSimMM::MshrModel;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a != _b) { \
   std::printf("  FAIL %s:%d  %s = %llu, expected %llu\n", __FILE__, __LINE__, #a, (unsigned long long)_a, (unsigned long long)_b); ++g_fail; } } while (0)

// Scripted CacheSim: the next outcome is (served_by, latency); records the time it was called at.
struct Fake
{
   int served_by = 0; uint64_t fs = 0; uint64_t called_at = 0;
   uint64_t operator()(uint64_t t, int* sb) { called_at = t; *sb = served_by; return fs; }
};

static MshrModel::Options opt(uint32_t n, uint32_t history = 80, bool wbs = true)
{
   MshrModel::Options o; o.n = n; o.history = history; o.wait_before_start = wbs; return o;
}
static MshrModel::Result miss(MshrModel& m, uint64_t now, uint64_t addr, uint64_t lat, Fake& f, bool w = false)
{
   f.served_by = 2; f.fs = lat; return m.access(now, addr, w, f);
}
static MshrModel::Result hit(MshrModel& m, uint64_t now, uint64_t addr, Fake& f, bool w = false)
{
   f.served_by = 0; f.fs = 0; return m.access(now, addr, w, f);
}

static void test_model()
{
   Fake f;
   std::printf("T1 one MSHR serialises misses\n");
   { MshrModel m(opt(1));
     CHECK_EQ(miss(m, 0, 0x000, 100, f).latency, 100u);
     CHECK_EQ(miss(m, 0, 0x040, 100, f).latency, 200u); CHECK_EQ(f.called_at, 100u);
     CHECK_EQ(miss(m, 0, 0x080, 100, f).latency, 300u); CHECK_EQ(f.called_at, 200u);
     CHECK_EQ(m.stats().waits, 2u); CHECK_EQ(m.stats().mshr_wait_fs, 300u); }

   std::printf("T2 two MSHRs: third miss starts at the earliest end\n");
   { MshrModel m(opt(2));
     miss(m, 0, 0x000, 100, f); miss(m, 0, 0x040, 50, f);
     MshrModel::Result r = miss(m, 0, 0x080, 100, f);
     CHECK_EQ(r.start, 50u); CHECK_EQ(r.latency, 150u);
     CHECK_EQ(miss(m, 10, 0x0c0, 10, f).start, 100u); }

   std::printf("T3 boundaries: end is exclusive\n");
   { MshrModel m(opt(1));
     miss(m, 0, 0x000, 100, f);
     CHECK_EQ(hit(m, 99, 0x008, f).latency, 1u);     // still in flight at 99
     CHECK_EQ(hit(m, 100, 0x010, f).latency, 0u);    // arrived at 100
     CHECK_EQ(miss(m, 100, 0x040, 100, f).start, 100u); }

   std::printf("T4 in-flight hit waits for its own line only\n");
   { MshrModel m(opt(10));
     miss(m, 0, 0x1000, 200, f);
     MshrModel::Result r = hit(m, 50, 0x1038, f);
     CHECK(r.inflight); CHECK_EQ(r.latency, 150u);
     CHECK_EQ(hit(m, 50, 0x1040, f).latency, 0u);    // next line: an ordinary hit
     MshrModel::Options o = opt(10); o.inflight_hits = false; MshrModel m2(o);
     miss(m2, 0, 0x1000, 200, f); CHECK_EQ(hit(m2, 50, 0x1000, f).latency, 0u); }

   std::printf("T5 read -> write -> read while the miss is in flight (scripted)\n");
   { MshrModel m(opt(10));
     CHECK_EQ(miss(m, 0, 0x2000, 200, f).latency, 200u);
     MshrModel::Result w = hit(m, 10, 0x2008, f, true);
     CHECK(w.inflight); CHECK_EQ(w.latency, 190u);
     MshrModel::Result r = hit(m, 20, 0x2010, f);
     CHECK(r.inflight); CHECK_EQ(r.latency, 180u);
     CHECK_EQ(m.stats().misses, 1u); CHECK_EQ(m.stats().inflight_stores, 1u); CHECK_EQ(m.stats().inflight_loads, 1u); }

   std::printf("T6 corner 1: hit issued before its line's MSHR-delayed miss starts\n");
   { MshrModel m(opt(1, 80, false));
     miss(m, 0, 0x000, 100, f);                       // [0, 100)
     MshrModel::Result a = miss(m, 10, 0x3000, 200, f);// waits: [100, 300)
     CHECK_EQ(a.start, 100u);
     MshrModel::Result h = hit(m, 20, 0x3008, f);
     CHECK_EQ(h.latency, 0u);                         // mshr_wait_before_start = false: free (optimistic)
     CHECK_EQ(m.stats().hit_before_start, 1u);
     MshrModel m2(opt(1));                            // default: waits until the data arrives
     miss(m2, 0, 0x000, 100, f); miss(m2, 10, 0x3000, 200, f);
     CHECK_EQ(hit(m2, 20, 0x3008, f).latency, 280u); }

   std::printf("T7 corner 5: a hit while every MSHR is busy reaches CacheSim at the delayed time\n");
   { MshrModel m(opt(1));
     miss(m, 0, 0x000, 100, f);
     MshrModel::Result h = hit(m, 10, 0x4000, f);
     CHECK_EQ(h.latency, 0u); CHECK_EQ(f.called_at, 100u); CHECK_EQ(m.stats().hit_during_wait, 1u); }

   std::printf("T8 corner 2: a miss arriving out of time order can exceed n\n");
   { MshrModel m(opt(2));
     miss(m, 100, 0x000, 100, f); miss(m, 100, 0x040, 100, f);   // [100,200) x2
     MshrModel::Result r = miss(m, 50, 0x080, 100, f);            // free at 50, overlaps both at 100
     CHECK_EQ(r.start, 50u); CHECK_EQ(m.stats().outoforder, 1u); CHECK_EQ(m.stats().overfull, 1u); }

   std::printf("T9 corner 3: more queued misses than the history loses busy MSHRs\n");
   { MshrModel m(opt(2, 4));
     for (int i = 0; i < 5; ++i) miss(m, 0, 0x1000 * (i + 1), 1000, f);   // starts 0,0,1000,1000,2000
     CHECK_EQ(m.stats().overwrite_active, 1u);
     MshrModel::Result r = miss(m, 0, 0x9000, 1000, f);
     std::printf("     6th miss starts at %llu (correct: 2000)\n", (unsigned long long)r.start);
     CHECK_EQ(m.stats().overwrite_active, 2u); }

   std::printf("T10 corner 6: a second miss to a line in flight takes a second MSHR\n");
   { MshrModel m(opt(10));
     miss(m, 0, 0x5000, 200, f); miss(m, 10, 0x5000, 200, f);
     CHECK_EQ(m.stats().double_miss, 1u); CHECK_EQ(m.busyAt(15), 2u); }

   std::printf("T11 n = 0: pass-through\n");
   { MshrModel m(opt(0));
     miss(m, 0, 0, 100, f); CHECK_EQ(miss(m, 0, 0x40, 100, f).latency, 100u); CHECK_EQ(hit(m, 10, 0, f).latency, 0u); }
}

// ---- against the real CacheSim ----
static std::string g_args;
static void init(uint32_t cores, const char* stats)
{
   char err[1024] = "";
   if (!cachesim_embed::init(g_args.c_str(), cores, stats, err, sizeof(err))) { std::printf("init: %s\n", err); std::exit(2); }
}
struct Real
{
   uint32_t core; uint64_t addr; bool w; int sb = -1;
   uint64_t operator()(uint64_t t, int* s) { uint64_t fs = cachesim_embed::access(core, addr, 0x400000, w, t, 1000, s); sb = *s; return fs; }
};
static MshrModel::Result real(MshrModel& m, uint32_t core, uint64_t now, uint64_t addr, bool w, int* sb)
{
   Real r{core, addr, w}; MshrModel::Result res = m.access(now, addr, w, r); *sb = r.sb; return res;
}
static const uint64_t NS = 1000000;   // fs

static void test_rwr(bool shared)
{
   std::printf("RWR%s: read -> write -> read of one line while its miss is in flight (real CacheSim)\n", shared ? " shared" : "");
   init(2, "/dev/null");
   MshrModel m0(opt(10)), m1(opt(10));
   const int mem = cachesim_embed::num_levels();
   const uint64_t a = 0x10000000;
   int sb;
   uint64_t t = 1000 * NS;
   if (shared)
   {
      MshrModel::Result p = real(m1, 1, t, a, false, &sb);
      std::printf("  core 1 R  served_by %d latency %.1f ns\n", sb, p.latency / double(NS));
      t += 1000 * NS;   // core 1's miss has completed
   }
   MshrModel::Result r1 = real(m0, 0, t, a, false, &sb);
   std::printf("  R  @0      served_by %d latency %.1f ns\n", sb, r1.latency / double(NS));
   CHECK(sb > 0); if (!shared) CHECK_EQ(sb, mem);
   const uint64_t done = t + r1.latency;
   MshrModel::Result w = real(m0, 0, t + 5 * NS, a + 8, true, &sb);
   std::printf("  W  @5ns    served_by %d latency %.1f ns inflight %d (CacheSim's own %.1f ns: coherence upgrade)\n", sb,
               w.latency / double(NS), int(w.inflight), (w.latency - w.inflight_wait) / double(NS));
   CHECK_EQ(sb, 0);                      // L1D hit: merges with the miss, no upgrade / second request
   CHECK(w.inflight); CHECK_EQ(t + 5 * NS + w.latency, done);
   MshrModel::Result r2 = real(m0, 0, t + 10 * NS, a + 16, false, &sb);
   std::printf("  R  @10ns   served_by %d latency %.1f ns inflight %d\n", sb, r2.latency / double(NS), int(r2.inflight));
   CHECK_EQ(sb, 0); CHECK(r2.inflight); CHECK_EQ(t + 10 * NS + r2.latency, done);
   MshrModel::Result r3 = real(m0, 0, done + 1 * NS, a + 24, false, &sb);
   CHECK_EQ(sb, 0); CHECK_EQ(r3.latency, 0u); CHECK(!r3.inflight);
   CHECK_EQ(m0.stats().misses, 1u);
   if (shared)
   {
      // The write must have taken the line from core 1: core 1 now misses on it.
      MshrModel::Result p = real(m1, 1, done + 100 * NS, a, false, &sb);
      std::printf("  core 1 R after core 0's write: served_by %d latency %.1f ns\n", sb, p.latency / double(NS));
      CHECK(sb > 0);
   }
   cachesim_embed::finish();
}

static void test_dirty(bool write, const char* stats)
{
   init(1, stats);
   MshrModel m(opt(10));
   const uint64_t a = 0x10000000;
   int sb;
   uint64_t t = 1000 * NS;
   real(m, 0, t, a, false, &sb);
   if (write) real(m, 0, t + 5 * NS, a + 8, true, &sb);
   real(m, 0, t + 10 * NS, a + 16, false, &sb);
   // Evict it: 64 lines in the same L1D set and LLC set (LLC sets x 64B apart, a multiple of the L1D's stride).
   t += 10000 * NS;
   for (int i = 1; i <= 64; ++i) { real(m, 0, t, a + uint64_t(i) * 8192 * 64, false, &sb); t += 1000 * NS; }
   cachesim_embed::finish();
}

int main(int argc, char** argv)
{
   const char* dir = getenv("CACHESIM_DIR");
   std::string cfg = std::string(dir ? dir : CACHESIM_DIR) + "/configs/sniper_fastnh.yaml";
   g_args = "--config " + cfg + " --dram-latency 45 --dram-bandwidth 7.6 --dram-controllers -1 --dram-controllers-interleaving 4"
            " --dram-queue-enabled true --dram-queue-model history_list";
   std::string what = argc > 1 ? argv[1] : "model";
   if (what == "model") test_model();
   else if (what == "rwr") test_rwr(argc > 2 && !strcmp(argv[2], "shared"));
   else if (what == "dirty") test_dirty(argc > 2 && argv[2][0] == 'w', argc > 3 ? argv[3] : "/dev/stdout");
   else { std::printf("usage: %s model | rwr [shared] | dirty r|w [stats]\n", argv[0]); return 2; }
   std::printf(g_fail ? "%d FAILED\n" : "PASS\n", g_fail);
   return g_fail ? 1 : 0;
}
