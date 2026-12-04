/*
 * vwmkdir statistics and build identity, readable from user space and from other kernel modules.
 *
 *   user:   int vwMkdirGetStats(VwMkdirStats *out, SceSize size);       (syscall, library "vwmkdir")
 *   kernel: int ksceVwMkdirGetStats(VwMkdirStats *out, SceSize size);   (library "vwmkdirForKernel")
 *
 * Both copy min(size, sizeof(VwMkdirStats)) bytes and return the number copied, or a negative error.
 * Link the stub library built by vwmkdir's CMake (libvwmkdir_stub.a / libvwmkdirForKernel_stub.a);
 * link it weakly (libvwmkdir_stub_weak.a) if the caller must also run without the plugin.
 *
 * Semantics
 *  - Counters count since module start (boot). They are never reset: take two snapshots and
 *    subtract. They are 32-bit and wrap modulo 2^32 (subtract unsigned).
 *  - Each counter is updated with a relaxed atomic add on the hook path, so no increment is lost.
 *    A snapshot reads the fields one by one: while mkdirs run on other threads the fields may come
 *    from slightly different instants; a snapshot taken with no mkdir in progress is exact.
 *  - Getting the stats never touches the file system (no writes on the hot path or on request).
 *  - Invariants once idle: coalesced * (units_per_cluster - 2) == skipped + skip_rewrites
 *    (64 KiB / 512 B: 126 per coalesced mkdir); every loop call is counted in exactly one of
 *    coalesced, skipped, skip_rewrites, fb_*; fallback calls ran the original code unchanged.
 */
#ifndef VWMKDIR_STATS_H
#define VWMKDIR_STATS_H
#include <stdint.h>

#define VWMKDIR_STATS_MAGIC    0x534B4D56u  /* 'VMKS' */
#define VWMKDIR_STATS_VERSION  1u

typedef struct {
  uint32_t coalesced;      /* idx-1 calls answered with one batched write of units 1..n-1 */
  uint32_t skipped;        /* idx >= 2 calls answered without writing (already written as zeros) */
  uint32_t skip_rewrites;  /* idx >= 2 calls in a coalesced loop whose buffer was not zero: original ran */
  uint32_t fb_geometry;    /* idx-1 calls with a geometry outside the accepted policy: original ran */
  uint32_t fb_nonzero;     /* idx-1 calls whose buffer was not all zero: original ran */
  uint32_t fb_slots;       /* idx-1 calls with all slots busy: original ran */
  uint32_t fb_unmatched;   /* idx >= 2 (or 0) calls without a matching slot: original ran */
  uint32_t write_errors;   /* batched writes that returned an error (returned to the loop) */
  int32_t  last_error;     /* last such error code, 0 if none */
  uint32_t stale_slots;    /* slots released because their thread started a new loop */
  uint32_t slots_hwm;      /* most slots ever in use at once */
} VwMkdirCounters;

typedef struct {
  uint32_t magic;          /* VWMKDIR_STATS_MAGIC */
  uint32_t version;        /* VWMKDIR_STATS_VERSION */
  uint32_t size;           /* sizeof(VwMkdirStats) of the module */
  uint32_t status_step;    /* install outcome, same codes as the README's status table (7 = hooked) */
  uint32_t status_a, status_b;
  uint32_t exfat_nid;      /* SceExfatfs module NID found */
  uint32_t policy;         /* 0 strict (64 KiB clusters / 512 B units only), 1 wide */
  uint32_t unit_bytes;     /* accepted geometry: unit size */
  uint32_t cluster_bytes;  /* accepted geometry: cluster size (0 = any, wide policy) */
  char     build_commit[16]; /* git commit (short) of the source, NUL-terminated */
  uint32_t build_dirty;    /* 1 if the working tree had uncommitted changes */
  uint32_t module_version; /* 0xMMmm */
  VwMkdirCounters c;
} VwMkdirStats;

_Static_assert(sizeof(VwMkdirCounters) == 44, "VwMkdirCounters ABI");
_Static_assert(sizeof(VwMkdirStats) == 108, "VwMkdirStats ABI");

#endif
