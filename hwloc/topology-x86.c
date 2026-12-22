/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright © 2010-2026 Inria.  All rights reserved.
 * Copyright © 2010-2013 Université Bordeaux
 * Copyright © 2010-2011 Cisco Systems, Inc.  All rights reserved.
 * See COPYING in top-level directory.
 *
 *
 * This backend is mostly used when the operating system does not export
 * the necessary hardware topology information to user-space applications.
 * Currently, FreeBSD and NetBSD only add PUs and then fallback to this
 * backend for CPU/Cache discovery.
 *
 * Other backends such as Linux have their own way to retrieve various
 * pieces of hardware topology information from the operating system
 * on various architectures, without having to use this x86-specific code.
 * But this backend is still used after them to annotate some objects with
 * additional details (CPU info in Package, Inclusiveness in Caches).
 * It may also be enabled manually to work-around bugs in native OS discovery.
 */

#include "private/autogen/config.h"
#include "hwloc.h"
#include "private/private.h"
#include "private/debug.h"
#include "private/misc.h"
#include "private/cpuid-x86.h"

#include <sys/types.h>
#ifdef HAVE_DIRENT_H
#include <dirent.h>
#endif
#ifdef HAVE_VALGRIND_VALGRIND_H
#include <valgrind/valgrind.h>
#endif

struct hwloc_x86_backend_data_s {
#define HWLOC_X86_STATE_INIT (1UL<<0) /* only init done */
#define HWLOC_X86_STATE_FEATURES (1UL<<1) /* queried features from the current CPU */
#define HWLOC_X86_STATE_FEATURES_FAILED (1UL<<2) /* failed to get features */
#define HWLOC_X86_STATE_QUERIED (1UL<<3) /* queried everything from all CPUs */
#define HWLOC_X86_STATE_QUERY_FAILED (1UL<<4) /* query failed */
#define HWLOC_X86_STATE_OBJECTS (1UL<<5) /* built/inserted objects */
#define HWLOC_X86_STATE_CPUKINDS (1UL<<6) /* built cpukinds */
  unsigned long state;

  char pu_support;
  unsigned nbprocs;

  unsigned highest_cpuid;
  unsigned highest_ext_cpuid;
  enum hwloc_x86_vendor {
    HWLOC_X86_VENDOR_UNKNOWN = 0,
    HWLOC_X86_VENDOR_INTEL,
    HWLOC_X86_VENDOR_AMD,
    HWLOC_X86_VENDOR_ZHAOXIN,
    HWLOC_X86_VENDOR_HYGON,
  } vendor;
  /* cpuid features with the same indexing as Linux:
   * [0] = 0x1 edx
   * [1] = 0x80000001 edx
   * [4] = 0x1 ecx
   * [6] = 0x80000001 ecx
   * [9] = 0x7/0 ebx
   * [16] = 0x7/0 ecx
   * [18] = 0x7/0 edx
   */
  unsigned features[19];

  hwloc_bitmap_t apicid_set;
  int apicid_unique;

  int is_knl;
  int is_hybrid; /* -1 if unknown */
  int has_power_efficiency_ranking;

  int found_die_ids;
  int found_complex_ids;
  int found_unit_ids;
  int found_module_ids;
  int found_tile_ids;

  struct procinfo {
    unsigned present;
    unsigned apicid;
#define PKG 0
#define CORE 1
#define NODE 2 /* not used for building NUMA nodes, but still used to identify objects (e.g. same core ids in different NUMA nodes on Hygon Dhyana) */
#define UNIT 3
#define TILE 4
#define MODULE 5
#define DIE 6
#define COMPLEX 7
#define HWLOC_X86_PROCINFO_ID_NR 8
    unsigned ids[HWLOC_X86_PROCINFO_ID_NR];
    unsigned *otherids;
    unsigned levels; /* total number of levels.
                      * IDs are either stored in otherids[level]
                      * or in ids[type] with otherids[level] = UINT_MAX
                      */

    char cpuvendor[13];
    char cpumodel[3*4*4+1];
    unsigned cpustepping;
    unsigned cpumodelnumber;
    unsigned cpufamilynumber;

    unsigned hybridcoretype;
    unsigned hybridnativemodel; /* not documented on Intel but:
     * 0x0 = E-cores on Lakefield (Tremont)
     * 0x1 = E-cores on AlderLake (Gracemont)
     * 0x2 = E-cores and LP-E-cores on MeteorLake and ArrowLake (Crestmont)
     * 0x3 = E-cores and LP-E-cores on LunarLake (Skymont)
     * on ArrowLake-H, E-cores = 0x3 while LP-E = 0x2 (used in Linux PMU detection code)
     * 0x4 = PantherLake (Darkmont) ?
     *
     * Always 0 on AMD for now.
     */
    unsigned power_efficiency_ranking;
    unsigned basefreq;
    unsigned maxfreq;

    unsigned numcaches;
    struct cacheinfo {
      hwloc_obj_cache_type_t type;
      unsigned level;
      unsigned nbthreads_sharing;
      unsigned cacheid;

      unsigned linesize;
      unsigned linepart;
      int inclusive;
      int ways;
      unsigned sets;
      unsigned long size;
    } *cache;
  } *procinfos;

  struct cpuiddump {
    unsigned nr;
    struct cpuiddump_entry {
      unsigned inmask; /* which of ine[abcd]x are set on input */
      unsigned ineax;
      unsigned inebx;
      unsigned inecx;
      unsigned inedx;
      unsigned outeax;
      unsigned outebx;
      unsigned outecx;
      unsigned outedx;
    } *entries;
  } *cpuiddumps;
};

/************************************
 * Management of cpuid dump as input
 */

static int
cpuiddump_read(struct cpuiddump *cpuiddump, const char *dirpath, unsigned idx)
{
  struct cpuiddump_entry *cur;
  size_t filenamelen;
  char *filename;
  FILE *file;
  char line[128];
  unsigned nr, maxnr;

  filenamelen = strlen(dirpath) + 15;
  filename = malloc(filenamelen);
  if (!filename)
    goto out;
  snprintf(filename, filenamelen, "%s/pu%u", dirpath, idx);
  file = fopen(filename, "r");
  if (!file) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Could not read dumped cpuid file %s (%s), ignoring cpuiddump.\n", filename, strerror(errno));
    goto out_with_filename;
  }

  nr = 0;
  while (fgets(line, sizeof(line), file))
    nr++;
  cpuiddump->entries = malloc(nr * sizeof(struct cpuiddump_entry));
  if (!cpuiddump->entries) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Failed to allocate %u cpuiddump entries for PU #%u (%s), ignoring cpuiddump.\n", nr, idx, strerror(errno));
    goto out_with_file;
  }

  fseek(file, 0, SEEK_SET);
  cur = &cpuiddump->entries[0];
  /* don't store more entries than counted above if the file grew meanwhile */
  maxnr = nr;
  nr = 0;
  while (nr < maxnr && fgets(line, sizeof(line), file)) {
    if (*line == '#')
      continue;
    if (sscanf(line, "%x %x %x %x %x => %x %x %x %x",
	      &cur->inmask,
	      &cur->ineax, &cur->inebx, &cur->inecx, &cur->inedx,
	      &cur->outeax, &cur->outebx, &cur->outecx, &cur->outedx) == 9) {
      cur++;
      nr++;
    }
  }

  cpuiddump->nr = nr;
  fclose(file);
  free(filename);
  return 0;

 out_with_file:
  fclose(file);
 out_with_filename:
  free(filename);
 out:
  return -1;
}

static void
cpuiddump_find_by_input(unsigned *eax, unsigned *ebx, unsigned *ecx, unsigned *edx, struct cpuiddump *cpuiddump)
{
  unsigned i;

  /* only eax and ecx are cpuid inputs, ebx and edx are outputs only
   * (see hwloc_x86_cpuid()), hence callers don't initialize them before
   * the first call of their cpuid loops. Clear them instead of looking
   * at uninitialized stack contents below, otherwise the entry we return
   * is random, and two identical loops may not even get the same entries.
   */
  *ebx = 0;
  *edx = 0;

  for(i=0; i<cpuiddump->nr; i++) {
    struct cpuiddump_entry *entry = &cpuiddump->entries[i];
    if ((entry->inmask & 0x1) && *eax != entry->ineax)
      continue;
    if ((entry->inmask & 0x2) && *ebx != entry->inebx)
      continue;
    if ((entry->inmask & 0x4) && *ecx != entry->inecx)
      continue;
    if ((entry->inmask & 0x8) && *edx != entry->inedx)
      continue;
    *eax = entry->outeax;
    *ebx = entry->outebx;
    *ecx = entry->outecx;
    *edx = entry->outedx;
    return;
  }

  fprintf(stderr, "hwloc/x86: Couldn't find %x,%x,%x,%x in dumped cpuid, returning 0s.\n",
	  *eax, *ebx, *ecx, *edx);
  *eax = 0;
  *ebx = 0;
  *ecx = 0;
  *edx = 0;
}

static void cpuid_or_from_dump(unsigned *eax, unsigned *ebx, unsigned *ecx, unsigned *edx, struct cpuiddump *src_cpuiddump)
{
  if (src_cpuiddump) {
    cpuiddump_find_by_input(eax, ebx, ecx, edx, src_cpuiddump);
  } else {
    hwloc_x86_cpuid(eax, ebx, ecx, edx);
  }
}

/*******************************
 * Core detection routines and structures
 */

enum hwloc_x86_disc_flags {
  HWLOC_X86_DISC_FLAG_FULL = (1<<0), /* discover everything instead of only annotating */
};

#define on_intel() (vendor == HWLOC_X86_VENDOR_INTEL)
#define on_amd() (vendor == HWLOC_X86_VENDOR_AMD)
#define on_zhaoxin() (vendor == HWLOC_X86_VENDOR_ZHAOXIN)
#define on_hygon() (vendor == HWLOC_X86_VENDOR_HYGON)

#define has_topoext() (features[6] & (1 << 22))
#define has_x2apic() (features[4] & (1 << 21))
#define has_hybrid() (features[18] & (1 << 15))

/* AMD legacy cache information from specific CPUID 0x80000005-6 leaves */
static void setup__amd_cache_legacy(struct procinfo *infos, unsigned level, hwloc_obj_cache_type_t type, unsigned nbthreads_sharing, unsigned cpuid)
{
  struct cacheinfo *cache, *tmpcaches;
  unsigned cachenum;
  unsigned long size = 0;

  if (level == 1)
    size = ((cpuid >> 24)) << 10;
  else if (level == 2)
    size = ((cpuid >> 16)) << 10;
  else if (level == 3)
    size = ((cpuid >> 18)) << 19;
  if (!size)
    return;

  tmpcaches = realloc(infos->cache, (infos->numcaches+1)*sizeof(*infos->cache));
  if (!tmpcaches)
    /* failed to allocated, ignore that cache */
    return;
  infos->cache = tmpcaches;
  cachenum = infos->numcaches++;

  cache = &infos->cache[cachenum];

  cache->type = type;
  cache->level = level;
  cache->nbthreads_sharing = nbthreads_sharing;
  cache->linesize = cpuid & 0xff;
  cache->linepart = 0;
  cache->inclusive = 0; /* old AMD (K8-K10) supposed to have exclusive caches */

  if (level == 1) {
    cache->ways = (cpuid >> 16) & 0xff;
    if (cache->ways == 0xff)
      /* Fully associative */
      cache->ways = -1;
  } else {
    static const unsigned ways_tab[] = { 0, 1, 2, 0, 4, 0, 8, 0, 16, 0, 32, 48, 64, 96, 128, -1 };
    unsigned ways = (cpuid >> 12) & 0xf;
    cache->ways = ways_tab[ways];
  }
  cache->size = size;
  cache->sets = 0;

  hwloc_debug("cache L%u t%u linesize %u ways %d size %luKB\n", cache->level, cache->nbthreads_sharing, cache->linesize, cache->ways, cache->size >> 10);
}

/* AMD legacy cache information from CPUID 0x80000005-6 leaves */
static void read_amd_caches_legacy(struct procinfo *infos, struct cpuiddump *src_cpuiddump, unsigned legacy_max_log_proc)
{
  unsigned eax, ebx, ecx, edx;

  eax = 0x80000005;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  setup__amd_cache_legacy(infos, 1, HWLOC_OBJ_CACHE_DATA, 1, ecx); /* private L1d */
  setup__amd_cache_legacy(infos, 1, HWLOC_OBJ_CACHE_INSTRUCTION, 1, edx); /* private L1i */

  eax = 0x80000006;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  if (ecx & 0xf000)
    /* This is actually supported on Intel but LinePerTag isn't returned in bits 8-11.
     * Could be useful if some Intels (at least before Core micro-architecture)
     * support this leaf without leaf 0x4.
     */
    setup__amd_cache_legacy(infos, 2, HWLOC_OBJ_CACHE_UNIFIED, 1, ecx); /* private L2u */
  if (edx & 0xf000)
    setup__amd_cache_legacy(infos, 3, HWLOC_OBJ_CACHE_UNIFIED, legacy_max_log_proc, edx); /* package-wide L3u */
}

/* AMD caches from CPUID 0x8000001d leaf (topoext) */
static void read_amd_caches_topoext(struct procinfo *infos, struct cpuiddump *src_cpuiddump)
{
  unsigned eax, ebx, ecx, edx;
  unsigned cachenum;
  struct cacheinfo *cache;

  /* the code below doesn't want any other cache yet */
  assert(!infos->numcaches);

  for (cachenum = 0; cachenum<16 /* guard */; cachenum++) {
    eax = 0x8000001d;
    ecx = cachenum;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    if ((eax & 0x1f) == 0)
      break;
    infos->numcaches++;
  }

  cache = infos->cache = malloc(infos->numcaches * sizeof(*infos->cache));
  if (cache) {
    for (cachenum = 0; cachenum<16 /* guard */; cachenum++) {
      unsigned long linesize, linepart, ways, sets;
      eax = 0x8000001d;
      ecx = cachenum;
      cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);

      if ((eax & 0x1f) == 0)
	break;
      switch (eax & 0x1f) {
      case 1: cache->type = HWLOC_OBJ_CACHE_DATA; break;
      case 2: cache->type = HWLOC_OBJ_CACHE_INSTRUCTION; break;
      default: cache->type = HWLOC_OBJ_CACHE_UNIFIED; break;
      }

      cache->level = (eax >> 5) & 0x7;
      /* Note: actually number of cores */
      cache->nbthreads_sharing = ((eax >> 14) &  0xfff) + 1;

      cache->linesize = linesize = (ebx & 0xfff) + 1;
      cache->linepart = linepart = ((ebx >> 12) & 0x3ff) + 1;
      ways = ((ebx >> 22) & 0x3ff) + 1;

      if (eax & (1 << 9))
	/* Fully associative */
	cache->ways = -1;
      else
	cache->ways = ways;
      cache->sets = sets = ecx + 1;
      cache->size = linesize * linepart * ways * sets;
      cache->inclusive = !!(edx & 0x2);

      hwloc_debug("cache %u L%u%c t%u linesize %lu linepart %lu ways %lu sets %lu, size %luKB\n",
		  cachenum, cache->level,
		  cache->type == HWLOC_OBJ_CACHE_DATA ? 'd' : cache->type == HWLOC_OBJ_CACHE_INSTRUCTION ? 'i' : 'u',
		  cache->nbthreads_sharing, linesize, linepart, ways, sets, cache->size >> 10);

      cache++;
    }
  } else {
    infos->numcaches = 0;
  }
}

/* Intel cache info from CPUID 0x04 leaf */
static void read_intel_caches(struct hwloc_x86_backend_data_s *data, struct procinfo *infos, struct cpuiddump *src_cpuiddump)
{
  unsigned level;
  struct cacheinfo *tmpcaches;
  unsigned eax, ebx, ecx, edx;
  unsigned oldnumcaches = infos->numcaches; /* in case we got caches above */
  unsigned cachenum;
  struct cacheinfo *cache;

  for (cachenum = 0; cachenum<16 /* guard */; cachenum++) {
    eax = 0x04;
    ecx = cachenum;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);

    hwloc_debug("cache %u type %u\n", cachenum, eax & 0x1f);
    if ((eax & 0x1f) == 0)
      break;
    level = (eax >> 5) & 0x7;
    if (data->is_knl && level == 3)
      /* KNL reports wrong L3 information (size always 0, cpuset always the entire machine, ignore it */
      break;
    infos->numcaches++;
  }

  tmpcaches = realloc(infos->cache, infos->numcaches * sizeof(*infos->cache));
  if (!tmpcaches) {
    infos->numcaches = oldnumcaches;
  } else {
    infos->cache = tmpcaches;
    cache = &infos->cache[oldnumcaches];

    for (cachenum = 0; cachenum<16 /* guard */; cachenum++) {
      unsigned long linesize, linepart, ways, sets;
      eax = 0x04;
      ecx = cachenum;
      cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);

      if ((eax & 0x1f) == 0)
	break;
      level = (eax >> 5) & 0x7;
      if (data->is_knl && level == 3)
	/* KNL reports wrong L3 information (size always 0, cpuset always the entire machine, ignore it */
	break;
      switch (eax & 0x1f) {
      case 1: cache->type = HWLOC_OBJ_CACHE_DATA; break;
      case 2: cache->type = HWLOC_OBJ_CACHE_INSTRUCTION; break;
      default: cache->type = HWLOC_OBJ_CACHE_UNIFIED; break;
      }

      cache->level = level;
      cache->nbthreads_sharing = ((eax >> 14) & 0xfff) + 1;

      cache->linesize = linesize = (ebx & 0xfff) + 1;
      cache->linepart = linepart = ((ebx >> 12) & 0x3ff) + 1;
      ways = ((ebx >> 22) & 0x3ff) + 1;
      if (eax & (1 << 9))
        /* Fully associative */
        cache->ways = -1;
      else
        cache->ways = ways;
      cache->sets = sets = ecx + 1;
      cache->size = linesize * linepart * ways * sets;
      cache->inclusive = !!(edx & 0x2);

      hwloc_debug("cache %u L%u%c t%u linesize %lu linepart %lu ways %lu sets %lu, size %luKB\n",
		  cachenum, cache->level,
		  cache->type == HWLOC_OBJ_CACHE_DATA ? 'd' : cache->type == HWLOC_OBJ_CACHE_INSTRUCTION ? 'i' : 'u',
		  cache->nbthreads_sharing, linesize, linepart, ways, sets, cache->size >> 10);
      cache++;
    }
  }
}

/* AMD core/thread info from CPUID 0x80000008 leaf */
static void read_amd_cores_legacy(struct procinfo *infos, struct cpuiddump *src_cpuiddump)
{
  unsigned eax, ebx, ecx, edx;
  unsigned max_nbcores;
  unsigned max_nbthreads;
  unsigned coreidsize;
  unsigned logprocid;
  unsigned threadid __hwloc_attribute_unused;

  eax = 0x80000008;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);

  coreidsize = (ecx >> 12) & 0xf;
  hwloc_debug("core ID size: %u\n", coreidsize);
  if (!coreidsize) {
    max_nbcores = (ecx & 0xff) + 1;
  } else
    max_nbcores = 1 << coreidsize;
  hwloc_debug("Thus max # of cores: %u\n", max_nbcores);

  /* No multithreaded AMD for this old CPUID leaf */
  max_nbthreads = 1 ;
  hwloc_debug("and max # of threads: %u\n", max_nbthreads);

  /* legacy_max_log_proc is deprecated, it can be smaller than max_nbcores,
   * which is the maximum number of cores that the processor could theoretically support
   * (see "Multiple Core Calculation" in the AMD CPUID specification).
   * Recompute packageid/coreid accordingly.
   */
  infos->ids[PKG] = infos->apicid / max_nbcores;
  logprocid = infos->apicid % max_nbcores;
  infos->ids[CORE] = logprocid / max_nbthreads;
  threadid = logprocid % max_nbthreads;
  hwloc_debug("this is thread %u of core %u\n", threadid, infos->ids[CORE]);
}

/* AMD unit/node from CPUID 0x8000001e leaf (topoext) */
static void read_amd_cores_topoext(struct hwloc_x86_backend_data_s *data, struct procinfo *infos, struct cpuiddump *src_cpuiddump)
{
  unsigned apic_id;
  unsigned eax, ebx, ecx, edx;

  eax = 0x8000001e;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  infos->apicid = apic_id = eax;

    if (infos->cpufamilynumber == 0x16) {
      /* ecx is reserved */
      infos->ids[NODE] = 0;
    } else {
      /* AMD other families or Hygon family 18h */
      infos->ids[NODE] = ecx & 0xff;
    }

  if (infos->cpufamilynumber <= 0x16) { /* topoext appeared in 0x15 and compute-units were only used in 0x15 and 0x16 */
    unsigned cores_per_unit;
    /* coreid was obtained from read_amd_cores_legacy() earlier */
    infos->ids[UNIT] = ebx & 0xff;
    data->found_unit_ids = 1;
    cores_per_unit = ((ebx >> 8) & 0xff) + 1;
    hwloc_debug("topoext %08x, node %u, %u cores in unit %u\n", apic_id, infos->ids[NODE], cores_per_unit, infos->ids[UNIT]);
    /* coreid and unitid are package-wide (core 0-15 and unit 0-7 on 16-core 2-NUMAnode processor).
     * The Linux kernel reduces theses to NUMA-node-wide (by applying %core_per_node and %unit_per node respectively).
     * It's not clear if we should do this as well.
     */
  } else {
    unsigned threads_per_core;
    infos->ids[CORE] = ebx & 0xff;
    threads_per_core = ((ebx >> 8) & 0xff) + 1;
    hwloc_debug("topoext %08x, node %u, %u threads in core %u\n", apic_id, infos->ids[NODE], threads_per_core, infos->ids[CORE]);
  }
}

/* Intel core/thread or even die/module/tile from CPUID 0x0b or 0x1f leaves (v1 and v2 extended topology enumeration)
 * or AMD core/thread or even complex/ccd from CPUID 0x0b or 0x80000026 (extended CPU topology)
 */
static void read_extended_topo(struct hwloc_x86_backend_data_s *data, struct procinfo *infos, unsigned leaf, struct cpuiddump *src_cpuiddump)
{
  unsigned level, apic_nextshift, apic_type, apic_id = 0, apic_shift = 0, id;
  unsigned threadid __hwloc_attribute_unused = 0; /* shut-up compiler */
  unsigned eax, ebx, ecx = 0, edx;
  int apic_packageshift = 0;

  for (level = 0; level<32 /* guard */; level++) {
    ecx = level;
    eax = leaf;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    /* Intel specifies that the 0x0b/0x1f loop should stop when we get "invalid domain" (0 in ecx[8:15])
     * (if so, we also get 0 in eax/ebx for invalid subleaves). Zhaoxin implements this too.
     * However AMD rather says that the 0x80000026/0x0b loop should stop when we get "no thread at this level" (0 in ebx[0:15]).
     *
     * Linux kernel <= 6.8 used "invalid domain" for both Intel and AMD (in detect_extended_topology())
     * but x86 discovery revamp in 6.9 now properly checks both Intel and AMD conditions (in topo_subleaf()).
     * So let's assume we are allowed to break-out once one of the Intel+AMD conditions is met.
     */
    if (!(ebx & 0xffff) || !(ecx & 0xff00))
      break;
    apic_packageshift = eax & 0x1f;
  }

  if (level) {
    infos->otherids = malloc(level * sizeof(*infos->otherids));
    if (infos->otherids) {
      infos->levels = level;
      for (level = 0; level<32 /* guard */; level++) {
	ecx = level;
	eax = leaf;
	cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
        if (!(ebx & 0xffff) || !(ecx & 0xff00))
          break;
	apic_nextshift = eax & 0x1f;
	apic_type = (ecx & 0xff00) >> 8;
	apic_id = edx;
	/* Only extract the id bits when the window is non-empty, otherwise
	 * there are no bits to keep. */
	if (apic_packageshift > (int) apic_shift)
	  id = (apic_id >> apic_shift) & ((1U << (apic_packageshift - apic_shift)) - 1);
	else
	  id = 0;
	hwloc_debug("x2APIC %08x %u: nextshift %u nextnumber %2u type %u id %2u\n",
                    apic_id,
                    level,
                    apic_nextshift,
                    ebx & 0xffff /* number of threads in next level */,
                    apic_type,
                    id);
	infos->apicid = apic_id;
	infos->otherids[level] = UINT_MAX;

        switch (apic_type) {
        case 1:
          threadid = id;

          if (leaf == 0x80000026) {
            /* AMD 0x80000026 also reports info about cpukinds.
             * bit eax[31] = AsymmetricCores
             *   set if cores are asymmetric (different numbers of threads per core),
             *   set for apic_type == 2 (core level)
             * bit eax[30] = HeterogeneousCoreTopology
             *   set when not all instances at the current hierarchy level have the same Core Type topology (E-Core vs P-Core)
             *   set for all levels
             * bit eax[29] = EfficiencyRankingAvailable
             *   ebx[16:23] = EfficiencyRanking is valid and varies between individual cores.
             *   set for apic_type == 1 (thread level)
             */
            if (eax & 0x40000000) {
              data->is_hybrid = 1;
              if (eax & 0x20000000) {
                data->has_power_efficiency_ranking = 1;
                infos->power_efficiency_ranking = (ebx >> 16) & 0xff;
              }
              /* if rankings aren't available, keep everything to 0 and only use hybridcoretype */
            }
            infos->hybridcoretype = (ebx >> 28) & 0xf; /* 0 = P, 1 = E, 2 = LP */
            infos->hybridnativemodel = (ebx >> 24) & 0xf; /* always 0 for Zen4 or Zen5 hybrid so far */
          }
          break;
        case 2:
          infos->ids[CORE] = id;
          break;
        case 3:
          if (leaf == 0x80000026) {
            data->found_complex_ids = 1;
            infos->ids[COMPLEX] = id;
          } else {
            data->found_module_ids = 1;
            infos->ids[MODULE] = id;
          }
          break;
        case 4:
          if (leaf == 0x80000026) {
            data->found_die_ids = 1;
            infos->ids[DIE] = id;
          } else {
            data->found_tile_ids = 1;
            infos->ids[TILE] = id;
          }
          break;
        case 5:
          if (leaf == 0x80000026) {
            goto unknown_type;
          } else {
            data->found_die_ids = 1;
            infos->ids[DIE] = id;
          }
          break;
        case 6:
          /* TODO: "DieGrp" on Intel */
          /* fallthrough */
        default:
        unknown_type:
          hwloc_debug("x2APIC %u: unknown type %u\n", level, apic_type);
          infos->otherids[level] = apic_id >> apic_shift;
          break;
        }
        apic_shift = apic_nextshift;
      }
      infos->apicid = apic_id;
      infos->ids[PKG] = apic_id >> apic_shift;
      hwloc_debug("x2APIC remainder: %u\n", infos->ids[PKG]);
      hwloc_debug("this is thread %u of core %u\n", threadid, infos->ids[CORE]);
    }
  }
}

/* Fetch information from the processor itself thanks to cpuid and store it in
 * infos for summarize to analyze them globally */
static void look_proc(hwloc_topology_t topology, struct hwloc_x86_backend_data_s *data, struct procinfo *infos, struct cpuiddump *src_cpuiddump)
{
  unsigned highest_cpuid = data->highest_cpuid;
  unsigned highest_ext_cpuid = data->highest_ext_cpuid;
  enum hwloc_x86_vendor vendor = data->vendor;
  unsigned *features = data->features;
  unsigned eax, ebx, ecx = 0, edx;
  unsigned cachenum;
  struct cacheinfo *cache;
  unsigned regs[4];
  unsigned legacy_max_log_proc; /* not valid on Intel processors with > 256 threads, or when cpuid 0x80000008 is supported */
  unsigned legacy_log_proc_id;
  unsigned _model, _extendedmodel, _family, _extendedfamily;

  infos->present = 1;

  /* Get apicid, legacy_max_log_proc, packageid, legacy_log_proc_id from cpuid 0x01 */
  eax = 0x01;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  infos->apicid = ebx >> 24;
  if (edx & (1 << 28)) {
    unsigned ebx_16_23 = (ebx >> 16) & 0xff;
    if (ebx_16_23) {
      legacy_max_log_proc = 1 << hwloc_flsl(ebx_16_23 - 1);
    } else {
      hwloc_debug("HTT bit set in CPUID 0x01.edx, but legacy_max_proc = 0 in ebx, assuming legacy_max_log_proc = 1\n");
      legacy_max_log_proc = 1;
    }
  } else {
    hwloc_debug("HTT bit not set in CPUID 0x01.edx, assuming legacy_max_log_proc = 1\n");
    legacy_max_log_proc = 1;
  }

  hwloc_debug("APIC ID 0x%02x legacy_max_log_proc %u\n", infos->apicid, legacy_max_log_proc);
  infos->ids[PKG] = infos->apicid / legacy_max_log_proc;
  legacy_log_proc_id = infos->apicid % legacy_max_log_proc;
  hwloc_debug("phys %u legacy thread %u\n", infos->ids[PKG], legacy_log_proc_id);

  /* Get cpu model/family/stepping numbers from same cpuid.
   * Note that Cyrix CPUs (very old) would need specific quirks
   * (see arch/x86/kernel/cpu/cyrix.c in Linux).
   */
  _model          = (eax>>4) & 0xf;
  _extendedmodel  = (eax>>16) & 0xf;
  _family         = (eax>>8) & 0xf;
  _extendedfamily = (eax>>20) & 0xff;
  if (_family >= 0xf) {
    infos->cpufamilynumber = _family + _extendedfamily;
  } else {
    infos->cpufamilynumber = _family;
  }
  if (_family >= 0x6) {
    infos->cpumodelnumber = _model + (_extendedmodel << 4);
  } else {
    infos->cpumodelnumber = _model;
  }
  infos->cpustepping = eax & 0xf;

  if (on_intel() && infos->cpufamilynumber == 0x6 &&
      (infos->cpumodelnumber == 0x57 || infos->cpumodelnumber == 0x85))
    data->is_knl = 1; /* KNM is the same as KNL */

  /* Get cpu vendor string from cpuid 0x00 */
  memset(regs, 0, sizeof(regs));
  regs[0] = 0;
  cpuid_or_from_dump(&regs[0], &regs[1], &regs[3], &regs[2], src_cpuiddump);
  memcpy(infos->cpuvendor, regs+1, 4*3);
  /* infos was calloc'ed, already ends with \0 */

  /* Get cpu model string from cpuid 0x80000002-4 */
  if (highest_ext_cpuid >= 0x80000004) {
    memset(regs, 0, sizeof(regs));
    regs[0] = 0x80000002;
    cpuid_or_from_dump(&regs[0], &regs[1], &regs[2], &regs[3], src_cpuiddump);
    memcpy(infos->cpumodel, regs, 4*4);
    regs[0] = 0x80000003;
    cpuid_or_from_dump(&regs[0], &regs[1], &regs[2], &regs[3], src_cpuiddump);
    memcpy(infos->cpumodel + 4*4, regs, 4*4);
    regs[0] = 0x80000004;
    cpuid_or_from_dump(&regs[0], &regs[1], &regs[2], &regs[3], src_cpuiddump);
    memcpy(infos->cpumodel + 4*4*2, regs, 4*4);
    /* infos was calloc'ed, already ends with \0 */
  }

  if ((!on_amd() && !on_hygon()) && highest_cpuid >= 0x04) {
    /* Get core/thread information from first cache reported by cpuid 0x04
     * (not supported on AMD)
     */
    eax = 0x04;
    ecx = 0;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    if ((eax & 0x1f) != 0) {
      /* cache looks valid */
      unsigned max_nbcores;
      unsigned max_nbthreads;
      unsigned threadid __hwloc_attribute_unused;
      hwloc_debug("Trying to get core/thread IDs from 0x04...\n");
      max_nbcores = ((eax >> 26) & 0x3f) + 1;
      hwloc_debug("found %u cores max\n", max_nbcores);
      /* some VMs (e.g. issue#525) don't report valid information, check things before dividing by 0. */
      if (!max_nbcores) {
        hwloc_debug("cannot detect core/thread IDs from 0x04 without a valid max of cores\n");
      } else {
        max_nbthreads = legacy_max_log_proc / max_nbcores;
        hwloc_debug("found %u threads max\n", max_nbthreads);
        if (!max_nbthreads) {
          hwloc_debug("cannot detect core/thread IDs from 0x04 without a valid max of threads\n");
        } else {
          threadid = legacy_log_proc_id % max_nbthreads;
          infos->ids[CORE] = legacy_log_proc_id / max_nbthreads;
          hwloc_debug("this is thread %u of core %u\n", threadid, infos->ids[CORE]);
        }
      }
    }
  }

  if (highest_cpuid >= 0x1a && has_hybrid()) {
    data->is_hybrid = 1;
    /* Get hybrid cpu information from cpuid 0x1a on Intel */
    eax = 0x1a;
    ecx = 0;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    infos->hybridcoretype = eax >> 24;
    infos->hybridnativemodel = eax & 0xffffff;
    /* Get base and max freq from cpuid 0x16 on Intel */
    eax = 0x16;
    ecx = 0;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    infos->basefreq = eax & 0xffff;
    infos->maxfreq = ebx & 0xffff;
printf("base %u max %u\n", infos->basefreq, infos->maxfreq);
  }

  /*********************************************************************************
   * Get the hierarchy of thread, core, die, package, etc. from CPU-specific leaves
   */

  if (!on_intel() && !on_zhaoxin() && highest_ext_cpuid >= 0x80000008 && !has_x2apic()) {
    /* Get core/thread information from cpuid 0x80000008
     * (not supported on Intel)
     */
    read_amd_cores_legacy(infos, src_cpuiddump);
  }

  if (!on_intel() && !on_zhaoxin() && has_topoext()) {
    /* Get apicid, nodeid, unitid/coreid from cpuid 0x8000001e (AMD topology extension).
     * Must be combined with read_amd_cores_legacy() for coreid on family 0x15-16 (no support for x2apic).
     */
    read_amd_cores_topoext(data, infos, src_cpuiddump);
  }

  if (on_amd() && highest_ext_cpuid >= 0x80000026) {
    /* Get socket/die/complex/core/thread information from cpuid 0x80000026
     * (AMD Extended CPU Topology)
     */
    read_extended_topo(data, infos, 0x80000026, src_cpuiddump);

  } else if ((on_intel() || on_zhaoxin()) && highest_cpuid >= 0x1f) {
    /* Get package/die/module/tile/core/thread information from cpuid 0x1f
     * (Intel v2 Extended Topology Enumeration)
     */
    read_extended_topo(data, infos, 0x1f, src_cpuiddump);

  } else if ((on_intel() || on_amd() || on_zhaoxin())
	     && highest_cpuid >= 0x0b && has_x2apic()) {
    /* Get package/core/thread information from cpuid 0x0b
     * (Intel v1 Extended Topology Enumeration)
     */
    read_extended_topo(data, infos, 0x0b, src_cpuiddump);
  }

 if (topology->want_some_cpu_caches) {
  /**************************************
   * Get caches from CPU-specific leaves
   */

  infos->numcaches = 0;
  infos->cache = NULL;

  if (!on_intel() && !on_zhaoxin() && has_topoext()) {
    /* Get cache information from cpuid 0x8000001d (AMD topology extension) */
    read_amd_caches_topoext(infos, src_cpuiddump);

  } else if (!on_intel() && !on_zhaoxin() && highest_ext_cpuid >= 0x80000006) {
    /* If there's no topoext,
     * get cache information from cpuid 0x80000005 and 0x80000006.
     * (not supported on Intel)
     * It looks like we cannot have 0x80000005 without 0x80000006.
     */
    read_amd_caches_legacy(infos, src_cpuiddump, legacy_max_log_proc);
  }

  if ((!on_amd() && !on_hygon()) && highest_cpuid >= 0x04) {
    /* Get cache information from cpuid 0x04
     * (not supported on AMD)
     */
    read_intel_caches(data, infos, src_cpuiddump);
  }

  /* Now that we have all info, compute cacheids and apply quirks */
  for (cachenum = 0; cachenum < infos->numcaches; cachenum++) {
    cache = &infos->cache[cachenum];

    /* default cacheid value */
    cache->cacheid = infos->apicid / cache->nbthreads_sharing;

    if (on_intel()) {
      /* round nbthreads_sharing to nearest power of two to build a mask (for clearing lower bits) */
      unsigned bits = hwloc_flsl(cache->nbthreads_sharing-1);
      unsigned mask = ~((1U<<bits) - 1);
      cache->cacheid = infos->apicid & mask;

    } else if (on_amd()) {
      /* AMD quirks */
      if (infos->cpufamilynumber >= 0x17 && cache->level == 3) {
	/* AMD family 0x19 always shares L3 between 16 APIC ids (8 HT cores).
         * while Family 0x17 shares between 8 APIC ids (4 HT cores).
         * But many models have less APIC ids enabled and reported in nbthreads_sharing.
         * It means we must round-up nbthreads_sharing to the nearest power of 2
         * before computing cacheid.
	 */
        unsigned nbapics_sharing = cache->nbthreads_sharing;
        if (nbapics_sharing & (nbapics_sharing-1))
          /* not a power of two, round-up */
          nbapics_sharing = 1U << hwloc_flsl(nbapics_sharing - 1);

	cache->cacheid = infos->apicid / nbapics_sharing;

      } else if (infos->cpufamilynumber== 0x10 && infos->cpumodelnumber == 0x9
	  && cache->level == 3
	  && (cache->ways == -1 || (cache->ways % 2 == 0)) && cache->nbthreads_sharing >= 8) {
	/* Fix AMD family 0x10 model 0x9 (Magny-Cours) with 8 or 12 cores.
	 * The L3 (and its associativity) is actually split into two halves).
	 */
	if (cache->nbthreads_sharing == 16)
	  cache->nbthreads_sharing = 12; /* nbthreads_sharing is a power of 2 but the processor actually has 8 or 12 cores */
	cache->nbthreads_sharing /= 2;
	cache->size /= 2;
	if (cache->ways != -1)
	  cache->ways /= 2;
	/* AMD Magny-Cours 12-cores processor reserve APIC ids as AAAAAABBBBBB....
	 * among first L3 (A), second L3 (B), and unexisting cores (.).
	 * On multi-socket servers, L3 in non-first sockets may have APIC id ranges
	 * such as [16-21] that are not aligned on multiple of nbthreads_sharing (6).
	 * That means, we can't just compare apicid/nbthreads_sharing to identify siblings.
	 */
	cache->cacheid = (infos->apicid % legacy_max_log_proc) / cache->nbthreads_sharing /* cacheid within the package */
	  + 2 * (infos->apicid / legacy_max_log_proc); /* add 2 caches per previous package */

      } else if (infos->cpufamilynumber == 0x15
		 && (infos->cpumodelnumber == 0x1 /* Bulldozer */ || infos->cpumodelnumber == 0x2 /* Piledriver */)
		 && cache->level == 3 && cache->nbthreads_sharing == 6) {
	/* AMD Bulldozer and Piledriver 12-core processors have same APIC ids as Magny-Cours above,
	 * but we can't merge the checks because the original nbthreads_sharing must be exactly 6 here.
	 */
	cache->cacheid = (infos->apicid % legacy_max_log_proc) / cache->nbthreads_sharing /* cacheid within the package */
	  + 2 * (infos->apicid / legacy_max_log_proc); /* add 2 cache per previous package */
      }
    } else if (on_hygon()) {
      if (infos->cpufamilynumber == 0x18
	  && cache->level == 3 && cache->nbthreads_sharing == 6) {
        /* Hygon family 0x18 always shares L3 between 8 APIC ids,
         * even when only 6 APIC ids are enabled and reported in nbthreads_sharing
         * (on 24-core CPUs).
         */
        cache->cacheid = infos->apicid / 8;
      }
    }
  }
 }

  if (hwloc_bitmap_isset(data->apicid_set, infos->apicid))
    data->apicid_unique = 0;
  else
    hwloc_bitmap_set(data->apicid_set, infos->apicid);
}

static void
hwloc_x86_add_cpuinfos(hwloc_obj_t obj, struct procinfo *info)
{
  /* these attributes may have been set by somebody else earlier, so always try to replace */
  char number[12];
  if (info->cpuvendor[0])
    hwloc__replace_infos(&obj->infos, "CPUVendor", info->cpuvendor);
  snprintf(number, sizeof(number), "%u", info->cpufamilynumber);
  hwloc__replace_infos(&obj->infos, "CPUFamilyNumber", number);
  snprintf(number, sizeof(number), "%u", info->cpumodelnumber);
  hwloc__replace_infos(&obj->infos, "CPUModelNumber", number);
  if (info->cpumodel[0]) {
    const char *c = info->cpumodel;
    while (*c == ' ')
      c++;
    hwloc__replace_infos(&obj->infos, "CPUModel", c);
  }
  snprintf(number, sizeof(number), "%u", info->cpustepping);
  hwloc__replace_infos(&obj->infos, "CPUStepping", number);
}

static void
hwloc_x86_add_groups(hwloc_topology_t topology,
		     struct procinfo *infos,
		     unsigned nbprocs,
		     hwloc_bitmap_t remaining_cpuset,
		     unsigned type,
		     const char *subtype,
		     unsigned kind,
		     int dont_merge)
{
  hwloc_bitmap_t obj_cpuset;
  hwloc_obj_t obj;
  unsigned i, j;

  while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
    unsigned packageid = infos[i].ids[PKG];
    unsigned id = infos[i].ids[type];

    if (id == (unsigned)-1) {
      hwloc_bitmap_clr(remaining_cpuset, i);
      continue;
    }

    obj_cpuset = hwloc_bitmap_alloc();
    for (j = i; j < nbprocs; j++) {
      if (infos[j].ids[type] == (unsigned) -1) {
	hwloc_bitmap_clr(remaining_cpuset, j);
	continue;
      }

      if (infos[j].ids[PKG] == packageid && infos[j].ids[type] == id) {
	hwloc_bitmap_set(obj_cpuset, j);
	hwloc_bitmap_clr(remaining_cpuset, j);
      }
    }

    obj = hwloc_alloc_setup_object(topology, HWLOC_OBJ_GROUP, id);
    obj->cpuset = obj_cpuset;
    obj->subtype = strdup(subtype);
    obj->attr->group.kind = kind;
    obj->attr->group.dont_merge = dont_merge;
    hwloc_debug_2args_bitmap("os %s %u has cpuset %s\n",
			     subtype, id, obj_cpuset);
    hwloc__insert_object_by_cpuset(topology, NULL, obj, "x86:group");
  }
}

/* Analyse information stored in infos, and build/annotate topology levels accordingly */
static void summarize(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data, unsigned long flags)
{
  unsigned nbprocs = data->nbprocs;
  struct procinfo *infos = data->procinfos;
  hwloc_bitmap_t complete_cpuset = hwloc_bitmap_alloc();
  unsigned i, j, l, level;
  int one = -1;
  hwloc_bitmap_t remaining_cpuset;
  int fulldiscovery = (flags & HWLOC_X86_DISC_FLAG_FULL);

#ifdef HWLOC_DEBUG
  hwloc_debug("\nSummary of x86 CPUID topology:\n");
  for(i=0; i<nbprocs; i++) {
    hwloc_debug("PU %u present=%u apicid=%u on PKG %d CORE %d DIE %d NODE %d\n",
                i, infos[i].present, infos[i].apicid,
                infos[i].ids[PKG], infos[i].ids[CORE], infos[i].ids[DIE], infos[i].ids[NODE]);
  }
  hwloc_debug("\n");
#endif

  for (i = 0; i < nbprocs; i++)
    if (infos[i].present) {
      hwloc_bitmap_set(complete_cpuset, i);
      one = i;
    }

  if (one == -1) {
    hwloc_bitmap_free(complete_cpuset);
    return;
  }

  remaining_cpuset = hwloc_bitmap_alloc();

  /* Ideally, when fulldiscovery=0, we could add any object that doesn't exist yet.
   * But what if the x86 and the native backends disagree because one is buggy? Which one to trust?
   * We only add missing caches, and annotate other existing objects for now.
   */

  if (hwloc_filter_check_keep_object_type(topology, HWLOC_OBJ_PACKAGE)) {
    /* Look for packages */
    hwloc_obj_t package;

    hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
    while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
      if (fulldiscovery) {
	unsigned packageid = infos[i].ids[PKG];
	hwloc_bitmap_t package_cpuset = hwloc_bitmap_alloc();

	for (j = i; j < nbprocs; j++) {
	  if (infos[j].ids[PKG] == packageid) {
	    hwloc_bitmap_set(package_cpuset, j);
	    hwloc_bitmap_clr(remaining_cpuset, j);
	  }
	}
	package = hwloc_alloc_setup_object(topology, HWLOC_OBJ_PACKAGE, packageid);
	package->cpuset = package_cpuset;

	hwloc_x86_add_cpuinfos(package, &infos[i]);

	hwloc_debug_1arg_bitmap("os package %u has cpuset %s\n",
				packageid, package_cpuset);
	hwloc__insert_object_by_cpuset(topology, NULL, package, "x86:package");

      } else {
	/* Annotate packages previously-existing packages */
	hwloc_bitmap_t set = hwloc_bitmap_alloc();
	hwloc_bitmap_set(set, i);
	package = hwloc_get_next_obj_covering_cpuset_by_type(topology, set, HWLOC_OBJ_PACKAGE, NULL);
	hwloc_bitmap_free(set);
	if (package) {
	  /* Found package above that PU, annotate */
	  hwloc_x86_add_cpuinfos(package, &infos[i]);
	  hwloc_bitmap_andnot(remaining_cpuset, remaining_cpuset, package->cpuset);
	} else {
	  /* No package, annotate the root object */
	  hwloc_x86_add_cpuinfos(hwloc_get_root_obj(topology), &infos[i]);
	  break;
	}
      }
    }
  }

  if (hwloc_filter_check_keep_object_type(topology, HWLOC_OBJ_GROUP)) {
    if (fulldiscovery) {
      if (data->found_unit_ids) {
        /* Look for AMD Complex inside packages */
        hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
        hwloc_x86_add_groups(topology, infos, nbprocs, remaining_cpuset,
                             COMPLEX, "Complex",
                             HWLOC_GROUP_KIND_AMD_COMPLEX, 0);
      }
      if (data->found_unit_ids) {
        /* Look for AMD Compute units inside packages */
        hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
        hwloc_x86_add_groups(topology, infos, nbprocs, remaining_cpuset,
                             UNIT, "Compute Unit",
                             HWLOC_GROUP_KIND_AMD_COMPUTE_UNIT, 0);
      }
      if (data->found_module_ids) {
        /* Look for Intel Modules inside packages */
        hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
        hwloc_x86_add_groups(topology, infos, nbprocs, remaining_cpuset,
                             MODULE, "Module",
                             HWLOC_GROUP_KIND_INTEL_MODULE, 0);
      }
      if (data->found_tile_ids) {
        /* Look for Intel Tiles inside packages */
        hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
        hwloc_x86_add_groups(topology, infos, nbprocs, remaining_cpuset,
                             TILE, "Tile",
                             HWLOC_GROUP_KIND_INTEL_TILE, 0);
      }

      /* Look for unknown objects */
      if (infos[one].otherids) {
	for (level = infos[one].levels-1; level <= infos[one].levels-1; level--) {
	  if (infos[one].otherids[level] != UINT_MAX) {
	    hwloc_bitmap_t unknown_cpuset;
	    hwloc_obj_t unknown_obj;

	    hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
	    while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
	      unsigned unknownid;

	      /* this PU may report fewer extended topology levels than "one"
	       * (heterogeneous CPUs, or a partial cpuid dump), or none at all,
	       * in which case it has no otherids[] entry at this level */
	      if (!infos[i].otherids || level >= infos[i].levels) {
		hwloc_bitmap_clr(remaining_cpuset, i);
		continue;
	      }
	      unknownid = infos[i].otherids[level];

	      unknown_cpuset = hwloc_bitmap_alloc();
	      for (j = i; j < nbprocs; j++) {
		if (infos[j].otherids && level < infos[j].levels
		    && infos[j].otherids[level] == unknownid) {
		  hwloc_bitmap_set(unknown_cpuset, j);
		  hwloc_bitmap_clr(remaining_cpuset, j);
		}
	      }
	      unknown_obj = hwloc_alloc_setup_object(topology, HWLOC_OBJ_GROUP, unknownid);
	      unknown_obj->cpuset = unknown_cpuset;
	      unknown_obj->attr->group.kind = HWLOC_GROUP_KIND_INTEL_EXTTOPOENUM_UNKNOWN;
	      unknown_obj->attr->group.subkind = level;
	      hwloc_debug_2args_bitmap("os unknown%u %u has cpuset %s\n",
				       level, unknownid, unknown_cpuset);
	      hwloc__insert_object_by_cpuset(topology, NULL, unknown_obj, "x86:group:unknown");
	    }
	  }
	}
      }
    }
  }

  if (data->found_die_ids
      && hwloc_filter_check_keep_object_type(topology, HWLOC_OBJ_DIE)) {
    /* Look for Intel Dies inside packages */
    if (fulldiscovery) {
      hwloc_bitmap_t die_cpuset;
      hwloc_obj_t die;

      hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
      while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
	unsigned packageid = infos[i].ids[PKG];
	unsigned dieid = infos[i].ids[DIE];

	if (dieid == (unsigned) -1) {
	  hwloc_bitmap_clr(remaining_cpuset, i);
	  continue;
	}

	die_cpuset = hwloc_bitmap_alloc();
	for (j = i; j < nbprocs; j++) {
	  if (infos[j].ids[DIE] == (unsigned) -1) {
	    hwloc_bitmap_clr(remaining_cpuset, j);
	    continue;
	  }

	  if (infos[j].ids[PKG] == packageid && infos[j].ids[DIE] == dieid) {
	    hwloc_bitmap_set(die_cpuset, j);
	    hwloc_bitmap_clr(remaining_cpuset, j);
	  }
	}
	die = hwloc_alloc_setup_object(topology, HWLOC_OBJ_DIE, dieid);
	die->cpuset = die_cpuset;
	hwloc_debug_1arg_bitmap("os die %u has cpuset %s\n",
				dieid, die_cpuset);
	hwloc__insert_object_by_cpuset(topology, NULL, die, "x86:die");
      }
    }
  }

  if (hwloc_filter_check_keep_object_type(topology, HWLOC_OBJ_CORE)) {
    /* Look for cores */
    if (fulldiscovery) {
      hwloc_bitmap_t core_cpuset;
      hwloc_obj_t core;

      hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
      while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
	unsigned packageid = infos[i].ids[PKG];
	unsigned nodeid = infos[i].ids[NODE];
	unsigned coreid = infos[i].ids[CORE];

	if (coreid == (unsigned) -1) {
	  hwloc_bitmap_clr(remaining_cpuset, i);
	  continue;
	}

	core_cpuset = hwloc_bitmap_alloc();
	for (j = i; j < nbprocs; j++) {
	  if (infos[j].ids[CORE] == (unsigned) -1) {
	    hwloc_bitmap_clr(remaining_cpuset, j);
	    continue;
	  }

	  if (infos[j].ids[PKG] == packageid && infos[j].ids[NODE] == nodeid && infos[j].ids[CORE] == coreid) {
	    hwloc_bitmap_set(core_cpuset, j);
	    hwloc_bitmap_clr(remaining_cpuset, j);
	  }
	}
	core = hwloc_alloc_setup_object(topology, HWLOC_OBJ_CORE, coreid);
	core->cpuset = core_cpuset;
	hwloc_debug_1arg_bitmap("os core %u has cpuset %s\n",
				coreid, core_cpuset);
	hwloc__insert_object_by_cpuset(topology, NULL, core, "x86:core");
      }
    }
  }

  /* Look for PUs (cannot be filtered-out) */
  if (fulldiscovery) {
    hwloc_debug("%s", "\n\n * CPU cpusets *\n\n");
    for (i=0; i<nbprocs; i++)
      if(infos[i].present) { /* Only add present PU. We don't know if others actually exist */
       struct hwloc_obj *obj = hwloc_alloc_setup_object(topology, HWLOC_OBJ_PU, i);
       obj->cpuset = hwloc_bitmap_alloc();
       hwloc_bitmap_only(obj->cpuset, i);
       hwloc_debug_1arg_bitmap("PU %u has cpuset %s\n", i, obj->cpuset);
       obj = hwloc__insert_object_by_cpuset(topology, NULL, obj, "x86:pu");
       /* the PU might get merged in case another backend already added PUs,
        * use the resulting PU obj to add attributes
        */
       obj->attr->pu.hw_id = infos[i].apicid;
     }
    topology->support.discovery->pu_hw_id = 1;
  }

  /* Look for caches */
  /* First find max level */
  level = 0;
  for (i = 0; i < nbprocs; i++)
    for (j = 0; j < infos[i].numcaches; j++)
      if (infos[i].cache[j].level > level)
        level = infos[i].cache[j].level;
  while (level > 0) {
    hwloc_obj_cache_type_t type;
    HWLOC_BUILD_ASSERT(HWLOC_OBJ_CACHE_DATA == HWLOC_OBJ_CACHE_UNIFIED+1);
    HWLOC_BUILD_ASSERT(HWLOC_OBJ_CACHE_INSTRUCTION == HWLOC_OBJ_CACHE_DATA+1);
    for (type = HWLOC_OBJ_CACHE_UNIFIED; type <= HWLOC_OBJ_CACHE_INSTRUCTION; type++) {
      /* Look for caches of that type at level level */
      hwloc_obj_type_t otype;
      hwloc_obj_t cache;

      otype = hwloc_cache_type_by_depth_type(level, type);
      if (otype == HWLOC_OBJ_TYPE_NONE)
	continue;
      if (!hwloc_filter_check_keep_object_type(topology, otype))
	continue;

      hwloc_bitmap_copy(remaining_cpuset, complete_cpuset);
      while ((i = hwloc_bitmap_first(remaining_cpuset)) != (unsigned) -1) {
	hwloc_bitmap_t puset;

	for (l = 0; l < infos[i].numcaches; l++) {
	  if (infos[i].cache[l].level == level && infos[i].cache[l].type == type)
	    break;
	}
	if (l == infos[i].numcaches) {
	  /* no cache Llevel of that type in i */
	  hwloc_bitmap_clr(remaining_cpuset, i);
	  continue;
	}

	puset = hwloc_bitmap_alloc();
	hwloc_bitmap_set(puset, i);
	cache = hwloc_get_next_obj_covering_cpuset_by_type(topology, puset, otype, NULL);
	hwloc_bitmap_free(puset);

	if (cache) {
	  /* Found cache above that PU, annotate if no such attribute yet */
          cache->attr->cache.inclusive = infos[i].cache[l].inclusive;
	  hwloc_bitmap_andnot(remaining_cpuset, remaining_cpuset, cache->cpuset);
	} else {
	  /* Add the missing cache */
	  hwloc_bitmap_t cache_cpuset;
	  unsigned packageid = infos[i].ids[PKG];
	  unsigned cacheid = infos[i].cache[l].cacheid;
	  /* Now look for others sharing it */
	  cache_cpuset = hwloc_bitmap_alloc();
	  for (j = i; j < nbprocs; j++) {
	    unsigned l2;
	    for (l2 = 0; l2 < infos[j].numcaches; l2++) {
	      if (infos[j].cache[l2].level == level && infos[j].cache[l2].type == type)
		break;
	    }
	    if (l2 == infos[j].numcaches) {
	      /* no cache Llevel of that type in j */
	      hwloc_bitmap_clr(remaining_cpuset, j);
	      continue;
	    }
	    if (infos[j].ids[PKG] == packageid && infos[j].cache[l2].cacheid == cacheid) {
	      hwloc_bitmap_set(cache_cpuset, j);
	      hwloc_bitmap_clr(remaining_cpuset, j);
	    }
	  }
	  cache = hwloc_alloc_setup_object(topology, otype, HWLOC_UNKNOWN_INDEX);
          /* We don't specify the os_index of caches because we want to be
           * 100% sure they are identical to what the Linux kernel reports
           * (so that things like resctrl work).
           * However, vendor/model-specific quirks in the x86 code above
           * make this difficult.
           *
           * Caveat: if the x86 backend is used on Linux to avoid kernel bugs,
           * IDs won't be available to resctrl users. But resctrl heavily
           * relies on the kernel x86 discovery being non-buggy anyway.
           *
           * TODO: make this optional? or only disable it on Linux?
           */
	  cache->attr->cache.depth = level;
	  cache->attr->cache.size = infos[i].cache[l].size;
	  cache->attr->cache.linesize = infos[i].cache[l].linesize;
	  cache->attr->cache.associativity = infos[i].cache[l].ways;
	  cache->attr->cache.type = infos[i].cache[l].type;
          cache->attr->cache.inclusive = infos[i].cache[l].inclusive;
	  cache->cpuset = cache_cpuset;
	  hwloc_debug_2args_bitmap("os L%u cache %u has cpuset %s\n",
				   level, cacheid, cache_cpuset);
	  hwloc__insert_object_by_cpuset(topology, NULL, cache, "x86:cache");
	}
      }
    }
    level--;
  }

  /* FIXME: if KNL and L2 disabled, add tiles instead of L2 */

  hwloc_bitmap_free(remaining_cpuset);
  hwloc_bitmap_free(complete_cpuset);
}

static int
hwloc_x86_build_objects(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data)
{
  /* the caller must have allocated root sets */
  assert(topology->levels[0][0]->cpuset);

  if (data->pu_support)
    topology->support.discovery->pu = 1;

  if (data->state & HWLOC_X86_STATE_QUERY_FAILED) {
    /* we failed to query, just add PUs if none */
    if (!topology->levels[0][0]->cpuset) {
      hwloc_alloc_root_sets(topology->levels[0][0]);
      hwloc_setup_pu_level(topology, data->nbprocs);
    }
    data->state |= HWLOC_X86_STATE_OBJECTS;
    return 0;
  }
  assert(data->state & HWLOC_X86_STATE_QUERIED);

  if (!hwloc_bitmap_iszero(topology->levels[0][0]->cpuset)) {
    /* somebody else discovered things, reconnect levels so that we can look at them */
    hwloc__reconnect(topology, 0);
    if (topology->nb_levels != 2 || topology->level_nbobjects[1] != data->nbprocs) {
      /* either more than a PU level was discovered, or the number of PUs doesn't match,
       * just annotate the existing objects */
      summarize(topology, data, 0);
      hwloc__add_info(&topology->infos, "Backend", "x86");
      data->state |= HWLOC_X86_STATE_OBJECTS;
      return 0;
    }
  }

  summarize(topology, data, HWLOC_X86_DISC_FLAG_FULL);
  hwloc__add_info(&topology->infos, "Backend", "x86");

  if (!data->cpuiddumps) { /* CPUID dump works for both x86 and x86_64 */
#ifdef HAVE_UNAME
    hwloc_add_uname_info(topology, NULL); /* we already know is_thissystem() is true */
#else
    /* uname isn't available, manually setup the "Architecture" info */
#ifdef HWLOC_X86_64_ARCH
    hwloc_obj_add_info(topology->levels[0][0], "Architecture", "x86_64");
#else
    hwloc_obj_add_info(topology->levels[0][0], "Architecture", "x86");
#endif
#endif
  }

  data->state |= HWLOC_X86_STATE_OBJECTS;
  return 0;
}

static void
look_cpukinds_intel(struct hwloc_topology *topology,
                    unsigned nbprocs, struct procinfo *infos)
{
  hwloc_bitmap_t lpset = hwloc_bitmap_alloc();
  hwloc_bitmap_t atomset = hwloc_bitmap_alloc();
  hwloc_bitmap_t coreset = hwloc_bitmap_alloc();
  int has_lp = 0, has_atom = 0, has_core = 0;
  unsigned max_cache_levels = 0;
  unsigned i;

  for(i=0; i<nbprocs; i++) {
    if (infos[i].numcaches > max_cache_levels)
      max_cache_levels = infos[i].numcaches;
  }

  for(i=0; i<nbprocs; i++) {
    if (!infos[i].present)
      continue;
    switch (infos[i].hybridcoretype) {
    case 0x20: /* Atom */
      /* TODO:
       * On ARL-H, we could also use hybridnativemodel = 0x2 for LPE-cores (Crestmont) vs 0x3 for E-cores (Skymont),
       * that's how Linux distinguishes cores with different PMUs.
       * That's the only case where hybridnativemodel is different between E and LPE as of Linux 7.2.
       * Other CPUs with LPE-cores have same id for E and LPE (see hybridnativemodel definition above).
       * This isn't needed as long as the L3-quirk below works, and Intel plans to keep with no L3 in the LP island.
       * Otherwise we would build an array of sets per hybridnativemodel and assume lower ones are LP?
       */
      /* On Family 6 and 18 hybrids, Atom cores without an L3 cache are low-power cores */
      if ((infos[i].cpufamilynumber == 6 || infos[i].cpufamilynumber == 18) && infos[i].numcaches < max_cache_levels) {
        has_lp = 1;
        hwloc_bitmap_set(lpset, i);
      } else {
        has_atom = 1;
        hwloc_bitmap_set(atomset, i);
      }
      break;
    case 0x40: /* Core */
      has_core = 1;
      hwloc_bitmap_set(coreset, i);
      break;
    default:
      if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_X86))
        fprintf(stderr, "hwloc/x86: Unexpected Intel core type %x\n", infos[i].hybridcoretype);
    }
  }

  /* register IntelLowPower set if any */
  if (has_lp) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "IntelLowPower";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, lpset, 0, &_infos, 0);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(lpset);
  }
  /* register IntelAtom set if any */
  if (has_atom) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "IntelAtom";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, atomset, 0, &_infos, 0);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(atomset);
  }
  /* register IntelCore set if any */
  if (has_core) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "IntelCore";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, coreset, 0, &_infos, 0);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(coreset);
  }
}

static void
look_cpukinds_amd(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data,
                  unsigned nbprocs, struct procinfo *infos)
{
  hwloc_bitmap_t lpset = hwloc_bitmap_alloc();
  hwloc_bitmap_t eset = hwloc_bitmap_alloc();
  hwloc_bitmap_t pset = hwloc_bitmap_alloc();
  int has_lp = 0, has_e = 0, has_p = 0;
  unsigned lpeff = 0, eeff = 0, peff = 0;
  unsigned long register_flags = 0;
  unsigned i;

  for(i=0; i<nbprocs; i++) {
    if (!infos[i].present)
      continue;
    switch (infos[i].hybridcoretype) {
    case 0: /* P-core */
      has_p = 1;
      hwloc_bitmap_set(pset, i);
      peff = infos[i].power_efficiency_ranking; /* assume all cores of the same type have the same efficiency ranking */
      break;
    case 1: /* E-core */
      has_e = 1;
      hwloc_bitmap_set(eset, i);
      eeff = infos[i].power_efficiency_ranking; /* assume all cores of the same type have the same efficiency ranking */
      break;
    case 2: /* LP-core */
      has_lp = 1;
      hwloc_bitmap_set(lpset, i);
      lpeff = infos[i].power_efficiency_ranking; /* assume all cores of the same type have the same efficiency ranking */
      break;
    default:
      if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_X86))
        fprintf(stderr, "hwloc/x86: Unexpected AMD core type %x\n", infos[i].hybridcoretype);
    }
  }

  if (data->has_power_efficiency_ranking) {
    /* TODO: Build a bitmap of efficiency rankings for each kind.
     * They should not intersect.
     * If there's more than one ranking per kind, split them below.
     *
     * However most models seem to just report no ranking or 0 for all kinds
     * (e.g. StrixPoint, and some newer ones)
     */
    if (peff || eeff || lpeff)
      register_flags = HWLOC_CPUKINDS_REGISTER_FLAG_OVERWRITE_FORCED_EFFICIENCY;
    else
      hwloc_debug("hwloc/x86: Ignoring AMD power efficiency rankings, they are all 0\n");
  } else
    hwloc_debug("hwloc/x86: AMD power efficiency ranking not supported, only setting core types\n");

  /* register AMD LowPower set if any */
  if (has_lp) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "AMDLowPower";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, lpset, lpeff, &_infos, register_flags);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(lpset);
  }
  /* register AMD E-Core set if any */
  if (has_e) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "AMDEfficiency";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, eset, eeff, &_infos, register_flags);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(eset);
  }
  /* register AMD P-Core set if any */
  if (has_p) {
    struct hwloc_infos_s _infos;
    struct hwloc_info_s infoattr;
    infoattr.name = (char *) "CoreType";
    infoattr.value = (char *) "AMDPerformance";
    hwloc__init_infos_static(&_infos, 1, &infoattr);
    hwloc_internal_cpukinds_register(topology, pset, peff, &_infos, register_flags);
    /* the cpuset is given to the callee */
  } else {
    hwloc_bitmap_free(pset);
  }
}

static int
hwloc_x86_build_cpukinds(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data)
{
  if (data->state & HWLOC_X86_STATE_QUERY_FAILED) {
    data->state |= HWLOC_X86_STATE_CPUKINDS;
    return 0;
  }

  if (data->is_hybrid < 1 /* either not hybrid, or we don't know and have no way to build cpukinds */
      || data->nbprocs == 1
      || (topology->flags & HWLOC_TOPOLOGY_FLAG_NO_CPUKINDS)) {
    data->state |= HWLOC_X86_STATE_CPUKINDS;
    return 0;
  }

  /* use hybrid info for cpukinds */
  enum hwloc_x86_vendor vendor = data->vendor;
  if (on_intel())
    look_cpukinds_intel(topology, data->nbprocs, data->procinfos);
  else if (on_amd())
    look_cpukinds_amd(topology, data, data->nbprocs, data->procinfos);

  data->state |= HWLOC_X86_STATE_CPUKINDS;
  return 0;
}

#if defined HWLOC_FREEBSD_SYS && defined HAVE_CPUSET_SETID
#include <sys/param.h>
#include <sys/cpuset.h>
typedef cpusetid_t hwloc_x86_os_state_t;
static void hwloc_x86_os_state_save(hwloc_x86_os_state_t *state)
{
  /* temporary make all cpus available during discovery */
  cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, state);
  cpuset_setid(CPU_WHICH_PID, -1, 0);
}
static void hwloc_x86_os_state_restore(hwloc_x86_os_state_t *state)
{
  /* restore initial cpuset */
  cpuset_setid(CPU_WHICH_PID, -1, *state);
}
#else /* !defined HWLOC_FREEBSD_SYS || !defined HAVE_CPUSET_SETID */
typedef void * hwloc_x86_os_state_t;
static void hwloc_x86_os_state_save(hwloc_x86_os_state_t *state __hwloc_attribute_unused) { }
static void hwloc_x86_os_state_restore(hwloc_x86_os_state_t *state __hwloc_attribute_unused) { }
#endif /* !defined HWLOC_FREEBSD_SYS || !defined HAVE_CPUSET_SETID */

static int
look_procs(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data,
	   int (*get_cpubind)(hwloc_topology_t topology, hwloc_cpuset_t set, int flags),
	   int (*set_cpubind)(hwloc_topology_t topology, hwloc_const_cpuset_t set, int flags),
           hwloc_bitmap_t restrict_set)
{
  unsigned nbprocs = data->nbprocs;
  hwloc_x86_os_state_t os_state;
  struct procinfo *infos = data->procinfos;
  hwloc_bitmap_t orig_cpuset = NULL;
  hwloc_bitmap_t set = NULL;
  unsigned i;

  if (!data->cpuiddumps) {
    hwloc_x86_os_state_save(&os_state);

    orig_cpuset = hwloc_bitmap_alloc();
    if (get_cpubind(topology, orig_cpuset, HWLOC_CPUBIND_STRICT)) {
      hwloc_bitmap_free(orig_cpuset);
      hwloc_x86_os_state_restore(&os_state);
      return -1;
    }
    set = hwloc_bitmap_alloc();
  }

  for (i = 0; i < nbprocs; i++) {
    if (restrict_set && !hwloc_bitmap_isset(restrict_set, i)) {
      /* skip this CPU outside of the binding mask */
      continue;
    }

    if (!data->cpuiddumps) {
      hwloc_bitmap_only(set, i);
      hwloc_debug("binding to CPU%u\n", i);
      if (set_cpubind(topology, set, HWLOC_CPUBIND_STRICT)) {
	hwloc_debug("could not bind to CPU%u: %s\n", i, strerror(errno));
	continue;
      }
    }

    look_proc(topology, data, &infos[i], data->cpuiddumps ? &data->cpuiddumps[i] : NULL);
  }

  if (!data->cpuiddumps) {
    set_cpubind(topology, orig_cpuset, 0);
    hwloc_bitmap_free(set);
    hwloc_bitmap_free(orig_cpuset);
    hwloc_x86_os_state_restore(&os_state);
  }
  return 0;
}

/* GenuineIntel */
#define INTEL_EBX ('G' | ('e'<<8) | ('n'<<16) | ('u'<<24))
#define INTEL_EDX ('i' | ('n'<<8) | ('e'<<16) | ('I'<<24))
#define INTEL_ECX ('n' | ('t'<<8) | ('e'<<16) | ('l'<<24))

/* AuthenticAMD */
#define AMD_EBX ('A' | ('u'<<8) | ('t'<<16) | ('h'<<24))
#define AMD_EDX ('e' | ('n'<<8) | ('t'<<16) | ('i'<<24))
#define AMD_ECX ('c' | ('A'<<8) | ('M'<<16) | ('D'<<24))

/* HYGON "HygonGenuine" */
#define HYGON_EBX ('H' | ('y'<<8) | ('g'<<16) | ('o'<<24))
#define HYGON_EDX ('n' | ('G'<<8) | ('e'<<16) | ('n'<<24))
#define HYGON_ECX ('u' | ('i'<<8) | ('n'<<16) | ('e'<<24))

/* (Zhaoxin) CentaurHauls */
#define ZX_EBX ('C' | ('e'<<8) | ('n'<<16) | ('t'<<24))
#define ZX_EDX ('a' | ('u'<<8) | ('r'<<16) | ('H'<<24))
#define ZX_ECX ('a' | ('u'<<8) | ('l'<<16) | ('s'<<24))
/* (Zhaoxin) Shanghai */
#define SH_EBX (' ' | (' '<<8) | ('S'<<16) | ('h'<<24))
#define SH_EDX ('a' | ('n'<<8) | ('g'<<16) | ('h'<<24))
#define SH_ECX ('a' | ('i'<<8) | (' '<<16) | (' '<<24))

static int
hwloc_x86_get_features(struct hwloc_x86_backend_data_s *data)
{
  struct cpuiddump *src_cpuiddump = data->cpuiddumps ? &data->cpuiddumps[0] : NULL;
  unsigned eax, ebx, ecx = 0, edx;
  unsigned highest_cpuid;
  unsigned highest_ext_cpuid;
  enum hwloc_x86_vendor vendor;

  assert(data->state == HWLOC_X86_STATE_INIT);

  eax = 0x00;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  highest_cpuid = eax;

  vendor = HWLOC_X86_VENDOR_UNKNOWN;
  if (ebx == INTEL_EBX && ecx == INTEL_ECX && edx == INTEL_EDX)
    vendor = HWLOC_X86_VENDOR_INTEL;
  else if (ebx == AMD_EBX && ecx == AMD_ECX && edx == AMD_EDX)
    vendor = HWLOC_X86_VENDOR_AMD;
  else if ((ebx == ZX_EBX && ecx == ZX_ECX && edx == ZX_EDX)
	   || (ebx == SH_EBX && ecx == SH_ECX && edx == SH_EDX))
    vendor = HWLOC_X86_VENDOR_ZHAOXIN;
  else if (ebx == HYGON_EBX && ecx == HYGON_ECX && edx == HYGON_EDX)
    vendor = HWLOC_X86_VENDOR_HYGON;

  hwloc_debug("highest cpuid %x, vendor %u\n", highest_cpuid, vendor);
  if (highest_cpuid < 0x01)
    goto error;

  data->highest_cpuid = highest_cpuid;
  data->vendor = vendor;

  eax = 0x01;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  data->features[0] = edx;
  data->features[4] = ecx;

  eax = 0x80000000;
  cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
  data->highest_ext_cpuid = highest_ext_cpuid = eax;

  hwloc_debug("highest extended cpuid %x\n", highest_ext_cpuid);

  if (highest_cpuid >= 0x7) {
    eax = 0x7;
    ecx = 0;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    data->features[9] = ebx;
    data->features[16] = ecx;
    data->features[18] = edx;
  }

  if (!on_intel() && highest_ext_cpuid >= 0x80000001) {
    eax = 0x80000001;
    cpuid_or_from_dump(&eax, &ebx, &ecx, &edx, src_cpuiddump);
    data->features[1] = edx;
    data->features[6] = ecx;
  }

  if (on_intel() || on_amd())
    /* AMD and Intel aren't "unknown", we'll get "hybrid" during query */
    data->is_hybrid = 0;
  /* other vendors don't have hybrid CPU yet, and we don't know where to check, keep "unknown" */

  data->state |= HWLOC_X86_STATE_FEATURES;
  return 0;

 error:
  data->state |= HWLOC_X86_STATE_FEATURES_FAILED;
  return -1;
}

/* fake cpubind for when nbprocs=1 and no binding support */
static int fake_get_cpubind(hwloc_topology_t topology __hwloc_attribute_unused,
			    hwloc_cpuset_t set __hwloc_attribute_unused,
			    int flags __hwloc_attribute_unused)
{
  return 0;
}
static int fake_set_cpubind(hwloc_topology_t topology __hwloc_attribute_unused,
			    hwloc_const_cpuset_t set __hwloc_attribute_unused,
			    int flags __hwloc_attribute_unused)
{
  return 0;
}

static
int hwloc_x86_query_all(struct hwloc_topology *topology, struct hwloc_x86_backend_data_s *data)
{
  unsigned nbprocs = data->nbprocs;
  unsigned i;
  struct procinfo *infos = NULL;
  struct hwloc_binding_hooks hooks;
  struct hwloc_topology_support support;
  struct hwloc_topology_membind_support memsupport __hwloc_attribute_unused;
  int (*get_cpubind)(hwloc_topology_t topology, hwloc_cpuset_t set, int flags) = NULL;
  int (*set_cpubind)(hwloc_topology_t topology, hwloc_const_cpuset_t set, int flags) = NULL;
  hwloc_bitmap_t restrict_set = NULL;
  int ret = -1;

  if (data->state & HWLOC_X86_STATE_FEATURES_FAILED)
    goto error;
  assert(data->state & HWLOC_X86_STATE_FEATURES);

  if (data->nbprocs > 1 && !data->cpuiddumps && (topology->flags & HWLOC_TOPOLOGY_FLAG_DONT_CHANGE_BINDING))
    goto error;

  /* check if binding works */
  memset(&hooks, 0, sizeof(hooks));
  support.membind = &memsupport;
  /* We could just copy the main hooks (except in some corner cases),
   * but the current overhead is negligible, so just always reget them.
   */
  hwloc_set_native_binding_hooks(&hooks, &support);
  /* in theory, those are only needed if !data->cpuiddumps || HWLOC_TOPOLOGY_FLAG_RESTRICT_TO_BINDING
   * but that's the vast majority of cases anyway, and the overhead is very small.
   */

  if (!data->cpuiddumps) {
    /* Using real hardware.
     * However we don't enforce topology->is_thissystem so that
     * we may still force use this backend when debugging with !thissystem.
     */

    if (hooks.x86_get_cpubind && hooks.x86_set_cpubind) {
      get_cpubind = hooks.x86_get_cpubind;
      set_cpubind = hooks.x86_set_cpubind;
    } else if (hooks.get_thisthread_cpubind && hooks.set_thisthread_cpubind) {
      get_cpubind = hooks.get_thisthread_cpubind;
      set_cpubind = hooks.set_thisthread_cpubind;
    } else if (hooks.get_thisproc_cpubind && hooks.set_thisproc_cpubind) {
      /* FIXME: if called by a multithreaded program, we will restore the original process binding
       * for each thread instead of their own original thread binding.
       * See issue #158.
       */
      get_cpubind = hooks.get_thisproc_cpubind;
      set_cpubind = hooks.set_thisproc_cpubind;
    } else {
      /* we need binding support if there are multiple PUs */
      if (nbprocs > 1)
	goto error;
      get_cpubind = fake_get_cpubind;
      set_cpubind = fake_set_cpubind;
    }
  }

  if (topology->flags & HWLOC_TOPOLOGY_FLAG_RESTRICT_TO_CPUBINDING) {
    restrict_set = hwloc_bitmap_alloc();
    if (!restrict_set)
      goto error;
    if (hooks.get_thisproc_cpubind)
      hooks.get_thisproc_cpubind(topology, restrict_set, 0);
    else if (hooks.get_thisthread_cpubind)
      hooks.get_thisthread_cpubind(topology, restrict_set, 0);
    if (hwloc_bitmap_iszero(restrict_set)) {
      hwloc_bitmap_free(restrict_set);
      restrict_set = NULL;
    }
  }

  data->procinfos = infos = calloc(nbprocs, sizeof(struct procinfo));
  if (NULL == infos)
    goto error;
  for (i = 0; i < nbprocs; i++) {
    infos[i].ids[PKG] = (unsigned) -1;
    infos[i].ids[CORE] = (unsigned) -1;
    infos[i].ids[NODE] = (unsigned) -1;
    infos[i].ids[UNIT] = (unsigned) -1;
    infos[i].ids[TILE] = (unsigned) -1;
    infos[i].ids[MODULE] = (unsigned) -1;
    infos[i].ids[DIE] = (unsigned) -1;
  }

  ret = look_procs(topology, data,
		   get_cpubind, set_cpubind, restrict_set);
  if (!ret) {
    /* success */
    if (!data->apicid_unique) {
      hwloc_debug("x86 APIC IDs aren't unique, x86 discovery ignored.\n");
      goto error;
    }

  }
  else if (nbprocs == 1) {
    /* look_procs() fails but there's only one processor, try without binding */
    look_proc(topology, data, &infos[0], data->cpuiddumps ? &data->cpuiddumps[0] : NULL);
    ret = 0;
  } else {
    /* couldn't query all CPUs */
    goto error;
  }

  hwloc_bitmap_free(restrict_set);
  data->state |= HWLOC_X86_STATE_QUERIED;
  return ret;

 error:
  hwloc_bitmap_free(restrict_set);
  data->state |= HWLOC_X86_STATE_QUERY_FAILED;
  return -1;
}

static int
hwloc_x86_check_cpuiddump_input(const char *src_cpuiddump_path, hwloc_bitmap_t set)
{

#if !(defined HWLOC_WIN_SYS && !defined __MINGW32__ && !defined __CYGWIN__) /* needs a lot of work */
  struct dirent *dirent;
  DIR *dir;
  char *path;
  FILE *file;
  char line [32];

  dir = opendir(src_cpuiddump_path);
  if (!dir) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Couldn't open dumped cpuid directory `%s' (%s)\n", src_cpuiddump_path, strerror(errno));
    return -1;
  }

  path = malloc(strlen(src_cpuiddump_path) + strlen("/hwloc-cpuid-info") + 1);
  if (!path)
    goto out_with_dir;
  sprintf(path, "%s/hwloc-cpuid-info", src_cpuiddump_path);
  file = fopen(path, "r");
  if (!file) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Couldn't open dumped cpuid summary `%s' (%s)\n", path, strerror(errno));
    goto out_with_path;
  }
  if (!fgets(line, sizeof(line), file)) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Failed to read dumped cpuid summary in `%s' (%s)\n", path, strerror(errno));
    fclose(file);
    errno = EINVAL;
    goto out_with_path;
  }
  fclose(file);
  if (strncmp(line, "Architecture: x86", 17)) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Found non-x86 dumped cpuid summary in `%s': %s\n", path, line);
    errno = EINVAL;
    goto out_with_path;
  }
  free(path);

  while ((dirent = readdir(dir)) != NULL) {
    if (!strncmp(dirent->d_name, "pu", 2)) {
      char *end;
      unsigned long idx = strtoul(dirent->d_name+2, &end, 10);
      if (!*end)
	hwloc_bitmap_set(set, idx);
      else if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
        fprintf(stderr, "hwloc/x86: Ignoring invalid dirent `%s' in dumped cpuid directory `%s'\n",
                dirent->d_name, src_cpuiddump_path);
    }
  }
  closedir(dir);

  if (hwloc_bitmap_iszero(set)) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Did not find any valid pu%%u entry in dumped cpuid directory `%s'\n",
              src_cpuiddump_path);
    errno = EINVAL;
    return -1;
  } else if (hwloc_bitmap_last(set) != hwloc_bitmap_weight(set) - 1) {
    /* The x86 backends enforces contigous set of PUs starting at 0 so far */
    fprintf(stderr, "hwloc/x86: Found non-contigous pu%%u range in dumped cpuid directory `%s'\n",
	    src_cpuiddump_path);
    errno = EINVAL;
    return -1;
  }

  return 0;

 out_with_path:
  free(path);
 out_with_dir:
  closedir(dir);
#else /* HWLOC_WIN_SYS & !__MINGW32__ needs a lot of work */
  errno = ENOTSUP;
#endif /* HWLOC_WIN_SYS & !__MINGW32__ needs a lot of work */
  return -1;
}

static int
hwloc_x86_setup(struct hwloc_x86_backend_data_s *data)
{
  const char *src_cpuiddump_path;

  /* non-zero default values (data was memset'ed) */
  data->vendor = HWLOC_X86_VENDOR_UNKNOWN;
  data->apicid_unique = 1;
  data->is_hybrid = -1; /* unknown */

  data->apicid_set = hwloc_bitmap_alloc();
  if (!data->apicid_set)
    goto out;

  src_cpuiddump_path = getenv("HWLOC_CPUID_PATH");
  if (src_cpuiddump_path) {
    hwloc_bitmap_t set = hwloc_bitmap_alloc();
    if (set && !hwloc_x86_check_cpuiddump_input(src_cpuiddump_path, set)) {
      unsigned nbprocs = hwloc_bitmap_weight(set);
      assert(!hwloc_bitmap_iszero(set)); /* enforced by hwloc_x86_check_cpuiddump_input() */
      data->cpuiddumps = malloc(nbprocs * sizeof(struct cpuiddump));
      if (NULL != data->cpuiddumps) {
        unsigned i;
        for(i=0; i<nbprocs; i++) {
          data->cpuiddumps[i].nr = 0;
          cpuiddump_read(&data->cpuiddumps[i], src_cpuiddump_path, i);
        }
        data->nbprocs = nbprocs;
        data->pu_support = 1;
      }
    }
    if (!data->cpuiddumps && HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL|HWLOC_SHOWMSG_USER))
      fprintf(stderr, "hwloc/x86: Ignoring dumped cpuid directory (%s).\n", strerror(errno));
    hwloc_bitmap_free(set);
  }

  if (!data->cpuiddumps) {
    int nbprocs;

    if (!hwloc_have_x86_cpuid())
      goto out_with_apicid_set;

#if HAVE_DECL_RUNNING_ON_VALGRIND
    if (RUNNING_ON_VALGRIND) {
      fprintf(stderr, "hwloc x86 backend cannot work under Valgrind, disabling.\n"
              "May be reenabled by dumping CPUIDs with hwloc-gather-cpuid\n"
              "and reloading them under Valgrind with HWLOC_CPUID_PATH.\n");
      goto out_with_apicid_set;
    }
#endif

    nbprocs = hwloc_fallback_nbprocessors(HWLOC_FALLBACK_NBPROCESSORS_INCLUDE_OFFLINE);
    if (nbprocs >= 1)
      data->pu_support = 1;
    else
      nbprocs = 1;
    data->nbprocs = (unsigned) nbprocs;
  }

  data->state = HWLOC_X86_STATE_INIT;
  return 0;

 out_with_apicid_set:
  hwloc_bitmap_free(data->apicid_set);
 out:
  data->state = 0;
  return -1;
}

void
hwloc_x86_prepare(struct hwloc_topology *topology)
{
  struct hwloc_x86_backend_data_s *data;
  const char *env;

  env = getenv("HWLOC_X86");
  if (env) {
    topology->x86_env = env;
    if (!strcmp(env, "none")) {
      topology->x86_mode = HWLOC_X86_MODE_NONE;
      return;
    }
    else if (!strcmp(env, "last"))
      topology->x86_mode = HWLOC_X86_MODE_LAST;
    else if (!strcmp(env, "first"))
      topology->x86_mode = HWLOC_X86_MODE_FIRST;
    else if (!strcmp(env, "only"))
      topology->x86_mode = HWLOC_X86_MODE_ONLY;
    else
      topology->x86_mode = HWLOC_X86_MODE_CUSTOM;
  }

  data = calloc(1, sizeof(*data));
  if (!data)
    goto out;
  if (hwloc_x86_setup(data) < 0)
    goto out_with_data;
  topology->x86_data = data;

  if (data->cpuiddumps)
    HWLOC_MARK_SHOULD_DISABLE_THISSYSTEM(topology, 1 /* forced cpuid is always by envvar */);

  return;

 out_with_data:
  free(data);
 out:
  topology->x86_mode = HWLOC_X86_MODE_NONE;
  if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_X86|HWLOC_SHOWMSG_CRITICAL))
    fprintf(stderr, "hwloc/x86: failed to prepare backend data, disabling.\n");
  return;
}

enum hwloc_x86_mode_e
hwloc_x86_fixup_mode(struct hwloc_topology *topology,
                     enum hwloc_x86_mode_e dflt, int maybecustom,
                     const char *osname)
{
  if (topology->x86_mode == HWLOC_X86_MODE_CUSTOM && !maybecustom) {
    if (HWLOC_SHOW_ERRORS(HWLOC_SHOWMSG_USER|HWLOC_SHOWMSG_X86))
      fprintf(stderr, "hwloc/%s: no custom x86 mode, using default.\n", osname);
    topology->x86_mode = dflt;
  } else if (topology->x86_mode == HWLOC_X86_MODE_DEFAULT) {
    topology->x86_mode = dflt;
  }
  return topology->x86_mode;
}

void
hwloc_x86_exit(hwloc_topology_t topology)
{
  struct hwloc_x86_backend_data_s *data = topology->x86_data;
  if (data) {
    if (NULL != data->procinfos) {
      unsigned i;
      for (i = 0; i < data->nbprocs; i++) {
        free(data->procinfos[i].cache);
        free(data->procinfos[i].otherids);
      }
      free(data->procinfos);
    }
    if (NULL != data->cpuiddumps) {
      unsigned i;
      for (i = 0; i < data->nbprocs; i++)
        if (data->cpuiddumps[i].nr)
          free(data->cpuiddumps[i].entries);
      free(data->cpuiddumps);
    }
    hwloc_bitmap_free(data->apicid_set);
    free(data);
  }
  hwloc_x86_init(topology);
}

static void
hwloc__x86_do_until(hwloc_topology_t topology,
                    struct hwloc_x86_backend_data_s *data,
                    unsigned long until_state)
{
  assert(topology->x86_mode != HWLOC_X86_MODE_NONE);
  assert(data);
  assert(data->state & HWLOC_X86_STATE_INIT);

  if ((until_state & HWLOC_X86_STATE_FEATURES)
      && !(data->state & (HWLOC_X86_STATE_FEATURES|HWLOC_X86_STATE_FEATURES_FAILED))) {
    /* query features from current CPU (or CPU#0 dump) */
    hwloc_x86_get_features(data);
  }

  if ((until_state & HWLOC_X86_STATE_QUERIED)
      && !(data->state & (HWLOC_X86_STATE_QUERIED|HWLOC_X86_STATE_QUERY_FAILED))) {
    /* query all CPUs, requires features */
    hwloc_x86_query_all(topology, data);
  }

  if ((until_state & HWLOC_X86_STATE_OBJECTS)
      && !(data->state & HWLOC_X86_STATE_OBJECTS)) {
    /* build/insert objects, requires query */
    hwloc_x86_build_objects(topology, data);
  }

  if ((until_state & HWLOC_X86_STATE_CPUKINDS)
      && !(data->state & HWLOC_X86_STATE_CPUKINDS)) {
    /* build cpukinds, require query*/
    hwloc_x86_build_cpukinds(topology, data);
  }
}

int
hwloc_x86_discover_all(hwloc_topology_t topology)
{
  struct hwloc_x86_backend_data_s *data = topology->x86_data;

  assert(data);
  assert(topology->x86_mode != HWLOC_X86_MODE_NONE);
  assert(topology->x86_mode != HWLOC_X86_MODE_DONE);

  hwloc__x86_do_until(topology, data, HWLOC_X86_STATE_FEATURES|HWLOC_X86_STATE_QUERIED|HWLOC_X86_STATE_OBJECTS|HWLOC_X86_STATE_CPUKINDS);

  topology->x86_mode = HWLOC_X86_MODE_DONE;
  return 0;
}

int
hwloc_x86_maybe_hybrid(hwloc_topology_t topology)
{
  struct hwloc_x86_backend_data_s *data = topology->x86_data;

  if (!data)
    /* we won't know */
    return -1;
  assert(topology->x86_mode != HWLOC_X86_MODE_NONE);

  if (topology->x86_mode != HWLOC_X86_MODE_DONE)
    hwloc__x86_do_until(topology, data, HWLOC_X86_STATE_FEATURES|HWLOC_X86_STATE_QUERIED);

  return data->is_hybrid;
}

int hwloc_x86_has_pu_hw_ids(hwloc_topology_t topology)
{
  struct hwloc_x86_backend_data_s *data = topology->x86_data;

  if (!data)
    return 0;
  assert(topology->x86_mode != HWLOC_X86_MODE_NONE);

  if (topology->x86_mode != HWLOC_X86_MODE_DONE)
    hwloc__x86_do_until(topology, data, HWLOC_X86_STATE_FEATURES|HWLOC_X86_STATE_QUERIED);

  if (data->state & HWLOC_X86_STATE_QUERIED)
    return 1;
  else
    return 0;
}

int hwloc_x86_set_pu_hw_id(hwloc_topology_t topology, hwloc_obj_t pu)
{
  struct hwloc_x86_backend_data_s *data = topology->x86_data;

  /* must have called hwloc_x86_has_pu_hw_ids() earlier */
  assert(data);
  assert(topology->x86_mode != HWLOC_X86_MODE_NONE);

  assert(pu->type == HWLOC_OBJ_PU);

  /* the OS backend may report a PU whose os_index is beyond what the x86
   * backend enumerated (sparse/offline CPUs in sysfs, or a cpuid dump that
   * covers fewer PUs than the OS), so bound the index against procinfos.
   */
  if (pu->os_index < data->nbprocs && data->procinfos[pu->os_index].present)
    pu->attr->pu.hw_id = data->procinfos[pu->os_index].apicid;
  else
    pu->attr->pu.hw_id = (hwloc_uint64_t) -1;
  return 0;
}
