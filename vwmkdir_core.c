/* vwmkdir_core: see vwmkdir_core.h. Portable C11 with GCC atomics; no SDK headers. */
#include "vwmkdir_core.h"

#define F32(fs, off) (*(const uint32_t *)((const char *)(fs) + (off)))
#define F16(fs, off) (*(const uint16_t *)((const char *)(fs) + (off)))
#define INC(k, f) __atomic_fetch_add(&(k)->c.f, 1, __ATOMIC_RELAXED)

void vwm_init(VwmCore *k, vwm_write_sectors_t ws, const void *zero_buf, uint32_t zero_buf_size, uint32_t policy) {
  char *p = (char *)k;
  for (unsigned i = 0; i < sizeof(*k); i++) p[i] = 0;
  k->write_sectors = ws;
  k->zero_buf = zero_buf;
  k->zero_buf_size = zero_buf_size & ~511u;
  k->policy = policy;
}

static int all_zero(const void *p, uint32_t n) {
  const uint32_t *w = p;
  for (uint32_t i = 0; i < n / 4; i++)
    if (w[i]) return 0;
  return 1;
}

int vwm_geometry_ok(const VwmCore *k, const void *fs, uint32_t cluster) {
  uint32_t type = F32(fs, VWM_FS_TYPE), shift = F32(fs, VWM_FS_SHIFT), bps = F32(fs, VWM_FS_BPS);
  uint32_t spc = F32(fs, VWM_FS_SPC), unit = F32(fs, VWM_FS_UNIT);
  if (type != 2 || cluster < 2 || shift != 9 || bps != 512)
    return 0;
  if (k->policy == VWM_GEOM_STRICT)
    return unit == 512 && spc == 128;  /* 64 KiB clusters, 512 B units: the measured configuration */
  /* WIDE (host-validated only): whole-sector units, >= 3 units, clusters up to 32 MiB */
  if (unit < 512 || unit % 512 || spc == 0 || spc > 65536)
    return 0;
  uint32_t cluster_bytes = bps * spc;
  return cluster_bytes % unit == 0 && cluster_bytes / unit >= 3;
}

static void note_hwm(VwmCore *k) {
  uint32_t used = 0;
  for (int i = 0; i < VWM_MAX_SLOTS; i++)
    used += __atomic_load_n(&k->slots[i].thid, __ATOMIC_RELAXED) != 0;
  uint32_t cur = __atomic_load_n(&k->c.slots_hwm, __ATOMIC_RELAXED);
  while (used > cur && !__atomic_compare_exchange_n(&k->c.slots_hwm, &cur, used, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    ;
}

int vwm_loop_call(VwmCore *k, uint32_t thid, uint32_t cluster, uint32_t idx, void *fs, const void *buf, int *ret) {
  if (thid == 0)
    return VWM_PASS;

  if (idx >= 2) {
    /* A slot's fields are only read or written by the thread that owns it (thid match first). */
    for (int i = 0; i < VWM_MAX_SLOTS; i++) {
      VwmSlot *s = &k->slots[i];
      if (__atomic_load_n(&s->thid, __ATOMIC_ACQUIRE) == thid && s->fs == fs && s->cluster == cluster &&
          s->next_idx == idx) {
        if (idx == s->last_idx) __atomic_store_n(&s->thid, 0, __ATOMIC_RELEASE); else s->next_idx++;
        /* The sector already holds zeros. If the loop's buffer is not zero any more the original
         * would write that data: let it run, so the card ends up exactly as without the patch. */
        if (!all_zero(buf, F32(fs, VWM_FS_UNIT))) {
          INC(k, skip_rewrites);
          return VWM_PASS;
        }
        INC(k, skipped);
        *ret = 0;
        return VWM_HANDLED;
      }
    }
    INC(k, fb_unmatched);
    return VWM_PASS;
  }
  if (idx != 1) {
    INC(k, fb_unmatched);
    return VWM_PASS;
  }

  /* idx == 1: a new loop on this thread. A thread runs one loop at a time, so any slot it still
   * owns belongs to an earlier loop that did not run to the end: release it. */
  for (int i = 0; i < VWM_MAX_SLOTS; i++)
    if (__atomic_load_n(&k->slots[i].thid, __ATOMIC_ACQUIRE) == thid) {
      __atomic_store_n(&k->slots[i].thid, 0, __ATOMIC_RELEASE);
      INC(k, stale_slots);
    }

  if (!vwm_geometry_ok(k, fs, cluster)) {
    INC(k, fb_geometry);
    return VWM_PASS;
  }
  uint32_t unit = F32(fs, VWM_FS_UNIT), spc = F32(fs, VWM_FS_SPC), shift = F32(fs, VWM_FS_SHIFT);
  if (!all_zero(buf, unit)) {
    INC(k, fb_nonzero);
    return VWM_PASS;
  }
  uint32_t cluster_bytes = spc << shift;
  uint32_t last = cluster_bytes / unit - 1;
  int slot = -1;
  for (int i = 0; i < VWM_MAX_SLOTS && slot < 0; i++) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&k->slots[i].thid, &expected, thid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      k->slots[i].fs = fs;
      k->slots[i].cluster = cluster;
      k->slots[i].next_idx = 2;
      k->slots[i].last_idx = last;
      slot = i;
    }
  }
  if (slot < 0) {
    INC(k, fb_slots);
    return VWM_PASS;
  }
  note_hwm(k);

  uint64_t lba = (uint64_t)F32(fs, VWM_FS_DATA_START) + F16(fs, VWM_FS_HDR) + (uint64_t)(cluster - 2) * spc +
                 (uint64_t)(unit >> shift);  /* idx 1, same formula as write_unit */
  uint32_t remaining = cluster_bytes - unit;   /* units 1..last */
  int r = 0;
  while (remaining && r == 0) {
    uint32_t n = remaining < k->zero_buf_size ? remaining : k->zero_buf_size;
    r = k->write_sectors(fs, 0, lba, n, k->zero_buf);
    lba += n >> shift;
    remaining -= n;
  }
  if (r != 0) {
    /* The loop stops on this error, as it would have at the first failing unit. */
    __atomic_store_n(&k->slots[slot].thid, 0, __ATOMIC_RELEASE);
    INC(k, write_errors);
    __atomic_store_n(&k->c.last_error, r, __ATOMIC_RELAXED);
    *ret = r;
    return VWM_HANDLED;
  }
  INC(k, coalesced);
  *ret = 0;
  return VWM_HANDLED;
}

void vwm_snapshot(const VwmCore *k, VwMkdirCounters *out) {
  const uint32_t *src = (const uint32_t *)&k->c;
  uint32_t *dst = (uint32_t *)out;
  for (unsigned i = 0; i < sizeof(*out) / 4; i++)
    dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}
