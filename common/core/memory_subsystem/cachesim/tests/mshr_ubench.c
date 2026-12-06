// MSHR microbenchmarks for Sniper (ROI = the timed loop). Single thread.
//   mshr_ubench <mode> <accesses> [array MB = 256]
//   chase   dependent pointer chase over random lines: one miss at a time, MLP 1 whatever the MSHRs
//   indep   independent loads to random lines: MLP up to min(MSHRs, the core's window)
//   seq8    sequential 8B loads: 1 miss + 7 hits per line, the hits to a line in flight
//   store   one store per line, sequential lines (write-allocate misses)
//   rwr     per random line: load word 0, store word 1, load word 2 (the store and 2nd load hit the line in flight)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sim_api.h"

static inline uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; return x; }

int main(int argc, char** argv)
{
   if (argc < 3) { fprintf(stderr, "usage: %s chase|indep|seq8|store|rwr accesses [MB]\n", argv[0]); return 2; }
   const char* mode = argv[1];
   const uint64_t n = strtoull(argv[2], 0, 10);
   const uint64_t mb = argc > 3 ? strtoull(argv[3], 0, 10) : 256;
   const uint64_t lines = mb << 14;           // 64B lines
   const uint64_t mask = lines - 1;           // lines is a power of two
   uint64_t* a = aligned_alloc(64, lines * 64);
   memset(a, 0, lines * 64);
   if (!strcmp(mode, "chase"))
   {
      // Sattolo: one cycle over every line; a[l*8] = next line
      uint64_t* p = malloc(lines * sizeof(uint64_t));
      for (uint64_t i = 0; i < lines; ++i) p[i] = i;
      for (uint64_t i = lines - 1; i > 0; --i) { uint64_t j = mix(i) % i; uint64_t t = p[i]; p[i] = p[j]; p[j] = t; }
      for (uint64_t i = 0; i < lines; ++i) a[p[i] * 8] = p[(i + 1) % lines];
      free(p);
   }
   volatile uint64_t sink = 0;
   uint64_t s = 0;
   SimRoiStart();
   if (!strcmp(mode, "chase"))      { uint64_t c = 0; for (uint64_t i = 0; i < n; ++i) c = a[c * 8]; s = c; }
   else if (!strcmp(mode, "indep")) { for (uint64_t i = 0; i < n; ++i) s += a[(mix(i) & mask) * 8]; }
   else if (!strcmp(mode, "seq8"))  { for (uint64_t i = 0; i < n; ++i) s += a[i]; }
   else if (!strcmp(mode, "store")) { for (uint64_t i = 0; i < n; ++i) a[(i & mask) * 8] = i; }
   else if (!strcmp(mode, "rwr"))   { for (uint64_t i = 0; i < n; ++i) { uint64_t l = (mix(i) & mask) * 8; uint64_t x = a[l]; a[l + 1] = x + i; s += a[l + 2]; } }
   else { fprintf(stderr, "unknown mode %s\n", mode); return 2; }
   SimRoiEnd();
   sink = s;
   printf("%s %llu done %llu\n", mode, (unsigned long long)n, (unsigned long long)sink);
   return 0;
}
