/*
 * vwmkdir_core: the decision logic of the vwmkdir hook, free of any PS Vita SDK dependency so the
 * same code is built into the kernel plugin and into the host equivalence tests (tests/).
 *
 * The plugin calls vwm_loop_call() for every SceExfatfs write_unit(cluster, idx, fs, buf) call
 * whose return address is the mkdir zero-fill loop. The core either answers the call itself
 * (VWM_HANDLED, result in *ret) or tells the caller to run the original function (VWM_PASS).
 *
 * Original behaviour being replaced (SceExfatfs 3.65, text +0x14700, verified by disassembly):
 *   write_unit computes lba = u32(fs+0xC) + u16(fs+0x10) + (cluster-2)*u32(fs+0xC0)
 *                             + idx*(u32(fs+0x420) >> u32(fs+0xB8))           (exFAT, cluster >= 2)
 *   and returns write_sectors(fs, idx, lba, u32(fs+0x420), buf). r1 is not read by write_sectors.
 *   The mkdir loop calls it for idx = 1 .. cluster_bytes/unit - 1 and stops at the first nonzero
 *   return, which becomes the mkdir result.
 */
#ifndef VWMKDIR_CORE_H
#define VWMKDIR_CORE_H
#include <stdint.h>
#include "include/vwmkdir_stats.h"

/* SceExfatfs 3.65 fs-structure fields used by write_unit and by the loop */
#define VWM_FS_DATA_START  0x0C   /* u32 */
#define VWM_FS_HDR         0x10   /* u16 */
#define VWM_FS_TYPE        0xB4   /* u32, 2 = exFAT */
#define VWM_FS_SHIFT       0xB8   /* u32, log2 sector size */
#define VWM_FS_BPS         0xBC   /* u32, bytes per sector */
#define VWM_FS_SPC         0xC0   /* u32, sectors per cluster */
#define VWM_FS_UNIT        0x420  /* u32, bytes per write unit */
#define VWM_FS_MIN_SIZE    0x424

#define VWM_MAX_SLOTS      8

/* Geometry policies. STRICT is what the device evidence covers and what the plugin is built with:
 * exFAT, 512-byte sectors, 512-byte units, 64 KiB clusters (SanDisk 1 TB, fw 3.65). WIDE is the
 * rule of vwmkdir <= 1.0 (any whole-sector unit, >= 3 units per cluster); it is kept only so the
 * host tests can show it is address/data equivalent. It has no device evidence. */
#define VWM_GEOM_STRICT    0
#define VWM_GEOM_WIDE      1

#define VWM_PASS           0
#define VWM_HANDLED        1

/* fs + unused + lba + size bytes + buffer -> 0 or a negative error (SceExfatfs sub_1315C) */
typedef int (*vwm_write_sectors_t)(void *fs, uint32_t unused, uint64_t lba, uint32_t size, const void *buf);

typedef struct {
  uint32_t thid;      /* owning thread, 0 = free; claimed with CAS, released with a release store */
  void *fs;           /* only read/written by the owning thread */
  uint32_t cluster;
  uint32_t next_idx;  /* next loop idx expected */
  uint32_t last_idx;  /* final loop idx */
} VwmSlot;

typedef struct {
  vwm_write_sectors_t write_sectors;
  const void *zero_buf;          /* zero_buf_size bytes of zeros, never written */
  uint32_t zero_buf_size;        /* multiple of 512 */
  uint32_t policy;               /* VWM_GEOM_* */
  VwmSlot slots[VWM_MAX_SLOTS];
  VwMkdirCounters c;             /* each field updated with relaxed atomic adds */
} VwmCore;

void vwm_init(VwmCore *k, vwm_write_sectors_t ws, const void *zero_buf, uint32_t zero_buf_size, uint32_t policy);

/* Never blocks; thid must be nonzero. Returns VWM_HANDLED (result in *ret) or VWM_PASS. */
int vwm_loop_call(VwmCore *k, uint32_t thid, uint32_t cluster, uint32_t idx, void *fs, const void *buf, int *ret);

/* The geometry decision alone (exposed for tests). 1 = coalescing allowed. */
int vwm_geometry_ok(const VwmCore *k, const void *fs, uint32_t cluster);

/* Relaxed snapshot of the counters: each field is exact, the set is not one atomic cut while
 * mkdirs are running (it is when the system is idle). */
void vwm_snapshot(const VwmCore *k, VwMkdirCounters *out);

#endif
