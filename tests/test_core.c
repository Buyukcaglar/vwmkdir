/*
 * Host equivalence tests for vwmkdir_core (build/run: tests/run.sh).
 *
 * A mock SceExfatfs: an fs structure with the 3.65 field offsets, a sector image, the sector writer
 * sub_1315C (with fault injection) and write_unit exactly as disassembled (+0x14700). Every case runs
 * the mkdir zero-fill loop twice from the same starting image, once calling the original write_unit
 * and once through the hook (vwm_loop_call, then the original on VWM_PASS), and compares the final
 * image byte for byte, the loop's result, and the counters.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../vwmkdir_core.h"

static int failures, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---------------- mock device ---------------- */
typedef struct {
  unsigned char *img;
  uint64_t nsect;
  pthread_mutex_t mtx;
  int calls;            /* write_sectors calls */
  int fail_at;          /* 1-based call number that fails, 0 = none */
  int fail_code;
  int fail_partial;     /* failing call writes its first half before failing */
  int fail_every;       /* concurrent test: fail when (call % fail_every) == 0 */
} Dev;
static Dev dev;

typedef struct {
  unsigned char raw[VWM_FS_MIN_SIZE];
  Dev *d;
} MockFs;

#define W32(fs, off, v) (*(uint32_t *)((fs)->raw + (off)) = (v))
#define W16(fs, off, v) (*(uint16_t *)((fs)->raw + (off)) = (v))
#define R32(fs, off) (*(uint32_t *)((char *)(fs) + (off)))
#define R16(fs, off) (*(uint16_t *)((char *)(fs) + (off)))

static int mock_write_sectors(void *fsv, uint32_t unused, uint64_t lba, uint32_t size, const void *buf) {
  (void)unused;
  Dev *d = ((MockFs *)fsv)->d;
  if (size & 511) return -12;                     /* sub_1315C rejects non-multiples of 512 */
  pthread_mutex_lock(&d->mtx);
  int call = ++d->calls;
  int fail = (d->fail_at && call == d->fail_at) || (d->fail_every && call % d->fail_every == 0);
  uint64_t n = size / 512;
  if (lba + n > d->nsect) { pthread_mutex_unlock(&d->mtx); return -22; }
  if (fail && d->fail_partial) memcpy(d->img + lba * 512, buf, (n / 2) * 512);
  if (!fail) memcpy(d->img + lba * 512, buf, size);
  pthread_mutex_unlock(&d->mtx);
  return fail ? d->fail_code : 0;
}

/* write_unit +0x14700 for exFAT, cluster >= 2 (the only branch the hook can take over) */
static int orig_write_unit(uint32_t cluster, uint32_t idx, void *fs, const void *buf) {
  if (R32(fs, VWM_FS_TYPE) != 2 || cluster < 2) {
    /* other branches: not modelled; the hook never handles them, so route them to a sentinel */
    return -99;
  }
  uint32_t unit = R32(fs, VWM_FS_UNIT);
  uint64_t lba = (uint64_t)R32(fs, VWM_FS_DATA_START) + R16(fs, VWM_FS_HDR) +
                 (uint64_t)(cluster - 2) * R32(fs, VWM_FS_SPC) + (uint32_t)(idx * (unit >> R32(fs, VWM_FS_SHIFT)));
  return mock_write_sectors(fs, idx, lba, unit, buf);
}

static VwmCore core;
static unsigned char zero_buf[64 * 1024];

static int hooked_write_unit(uint32_t thid, uint32_t cluster, uint32_t idx, void *fs, const void *buf) {
  int ret;
  if (vwm_loop_call(&core, thid, cluster, idx, fs, buf, &ret) == VWM_HANDLED) return ret;
  return orig_write_unit(cluster, idx, fs, buf);
}

/* The mkdir loop (+0x89F4..+0x8A1C): idx 1 .. cluster_bytes/unit - 1, stop on the first error.
 * mutate_at: before that idx, write a nonzero byte into the loop's buffer (data-change case). */
static int mkdir_loop(int hooked, uint32_t thid, uint32_t cluster, MockFs *fs, unsigned char *buf, uint32_t stop_after,
                      uint32_t mutate_at) {
  uint32_t unit = R32(fs, VWM_FS_UNIT);
  uint32_t cluster_bytes = R32(fs, VWM_FS_SPC) * R32(fs, VWM_FS_BPS);
  uint32_t n = cluster_bytes / unit;
  for (uint32_t idx = 1; idx < n; idx++) {
    if (stop_after && idx > stop_after) return 1;  /* loop abandoned (not something 3.65 does) */
    if (mutate_at && idx == mutate_at) buf[unit / 2] = 0x5A;
    int r = hooked ? hooked_write_unit(thid, cluster, idx, fs, buf) : orig_write_unit(cluster, idx, fs, buf);
    if (r) return r;
  }
  return 0;
}

/* ---------------- fixtures ---------------- */
typedef struct { uint32_t spc, unit, clusters, data_start; uint16_t hdr; } Geom;

static void make_fs(MockFs *fs, const Geom *g) {
  memset(fs, 0, sizeof(*fs));
  W32(fs, VWM_FS_DATA_START, g->data_start);
  W16(fs, VWM_FS_HDR, g->hdr);
  W32(fs, VWM_FS_TYPE, 2);
  W32(fs, VWM_FS_SHIFT, 9);
  W32(fs, VWM_FS_BPS, 512);
  W32(fs, VWM_FS_SPC, g->spc);
  W32(fs, VWM_FS_UNIT, g->unit);
  fs->d = &dev;
}

static void dev_reset(const Geom *g, unsigned seed) {
  free(dev.img);
  dev.nsect = g->data_start + g->hdr + (uint64_t)(g->clusters + 2) * g->spc;
  dev.img = malloc(dev.nsect * 512);
  srand(seed);
  for (uint64_t i = 0; i < dev.nsect * 512; i++) dev.img[i] = (unsigned char)(rand() | 1);  /* never zero */
  dev.calls = dev.fail_at = dev.fail_code = dev.fail_partial = dev.fail_every = 0;
}

typedef struct { unsigned char *img; int ret; int calls; } Outcome;

/* Run one loop (original or hooked) on a fresh image; returns the final image and result. */
static Outcome run_one(int hooked, const Geom *g, uint32_t policy, uint32_t zbuf, uint32_t cluster, int fail_at,
                       int fail_partial, int nonzero_buf, uint32_t mutate_at) {
  MockFs fs;
  make_fs(&fs, g);
  dev_reset(g, 1234);
  dev.fail_at = fail_at;
  dev.fail_code = -0x7000 - fail_at;
  dev.fail_partial = fail_partial;
  vwm_init(&core, mock_write_sectors, zero_buf, zbuf, policy);
  unsigned char *buf = calloc(1, g->unit);
  if (nonzero_buf) buf[g->unit - 1] = 1;
  Outcome o;
  o.ret = mkdir_loop(hooked, 77, cluster, &fs, buf, 0, mutate_at);
  o.calls = dev.calls;
  o.img = malloc(dev.nsect * 512);
  memcpy(o.img, dev.img, dev.nsect * 512);
  free(buf);
  return o;
}

static int slots_used(void) {
  int n = 0;
  for (int i = 0; i < VWM_MAX_SLOTS; i++) n += core.slots[i].thid != 0;
  return n;
}

/* ---------------- tests ---------------- */
static const Geom GEOMS[] = {
  {128, 512, 6, 32768, 0},     /* 64 KiB clusters, 512 B units: the measured configuration */
  {128, 512, 6, 1000, 37},     /* odd partition offset + header */
  {8, 512, 6, 100, 3},         /* 4 KiB */
  {16, 512, 6, 100, 3},        /* 8 KiB */
  {64, 512, 6, 100, 3},        /* 32 KiB */
  {256, 512, 6, 100, 3},       /* 128 KiB: 2 batches with a 64 KiB zero buffer */
  {512, 512, 4, 100, 3},       /* 256 KiB */
  {128, 1024, 6, 100, 3},      /* 1 KiB units */
  {128, 4096, 6, 100, 3},      /* 4 KiB units */
  {6, 1024, 6, 100, 3},        /* 3 units per cluster (minimum) */
  {4, 1024, 6, 100, 3},        /* 2 units: never coalesced */
  {128, 1536, 6, 100, 3},      /* unit does not divide the cluster */
  {128, 256, 6, 100, 3},       /* sub-sector unit */
};
#define NGEOM (int)(sizeof(GEOMS) / sizeof(GEOMS[0]))

static int expect_coalesce(const Geom *g, uint32_t policy) {
  uint32_t cb = g->spc * 512;
  if (policy == VWM_GEOM_STRICT) return g->spc == 128 && g->unit == 512;
  return g->unit >= 512 && g->unit % 512 == 0 && cb % g->unit == 0 && cb / g->unit >= 3;
}

static void compare(const char *what, const Geom *g, Outcome a, Outcome b) {
  CHECK(a.ret == b.ret, "%s spc=%u unit=%u: ret orig %d hooked %d", what, g->spc, g->unit, a.ret, b.ret);
  CHECK(memcmp(a.img, b.img, dev.nsect * 512) == 0, "%s spc=%u unit=%u: images differ", what, g->spc, g->unit);
  free(a.img);
  free(b.img);
}

static void test_geometries(void) {
  for (int p = 0; p < 2; p++)
    for (int gi = 0; gi < NGEOM; gi++)
      for (uint32_t zb = 4096; zb <= 65536; zb *= 16)
        for (uint32_t cl = 2; cl <= 5; cl += 3) {
          const Geom *g = &GEOMS[gi];
          Outcome a = run_one(0, g, p, zb, cl, 0, 0, 0, 0);
          Outcome b = run_one(1, g, p, zb, cl, 0, 0, 0, 0);
          int co = expect_coalesce(g, p) && g->unit % 512 == 0;
          uint32_t units = g->spc * 512 / g->unit;
          CHECK(core.c.coalesced == (uint32_t)co, "geom spc=%u unit=%u policy=%d coalesced %u", g->spc, g->unit, p,
                core.c.coalesced);
          if (co) {
            uint32_t batches = ((units - 1) * g->unit + zb - 1) / zb;
            CHECK((uint32_t)b.calls == batches, "geom spc=%u unit=%u: %d device writes, expected %u", g->spc, g->unit,
                  b.calls, batches);
            CHECK(core.c.skipped == units - 2, "skipped %u expected %u", core.c.skipped, units - 2);
          } else if (g->unit % 512 == 0) {
            CHECK(core.c.fb_geometry == 1 && core.c.skipped == 0, "geom fallback counters (spc=%u unit=%u p=%d)",
                  g->spc, g->unit, p);
          }
          CHECK(slots_used() == 0, "slot leaked");
          compare("geometry", g, a, b);
        }
}

static void test_rejected_fields(void) {
  /* fields outside the analysed shape always take the original path */
  const Geom *g = &GEOMS[0];
  struct { uint32_t off, val; } bad[] = {
    {VWM_FS_TYPE, 1}, {VWM_FS_SHIFT, 12}, {VWM_FS_BPS, 4096}, {VWM_FS_UNIT, 0}, {VWM_FS_SPC, 0}};
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    for (int p = 0; p < 2; p++) {
      MockFs fs;
      make_fs(&fs, g);
      W32(&fs, bad[i].off, bad[i].val);
      vwm_init(&core, mock_write_sectors, zero_buf, sizeof(zero_buf), p);
      CHECK(!vwm_geometry_ok(&core, &fs, 2), "field 0x%x=%u accepted", bad[i].off, bad[i].val);
    }
  MockFs fs;
  make_fs(&fs, g);
  vwm_init(&core, mock_write_sectors, zero_buf, sizeof(zero_buf), VWM_GEOM_STRICT);
  CHECK(!vwm_geometry_ok(&core, &fs, 1) && !vwm_geometry_ok(&core, &fs, 0), "cluster < 2 accepted");
  unsigned char buf[512] = {0};
  int ret = 0;
  CHECK(vwm_loop_call(&core, 0, 2, 1, &fs, buf, &ret) == VWM_PASS, "thid 0 handled");
  CHECK(vwm_loop_call(&core, 5, 2, 0, &fs, buf, &ret) == VWM_PASS && core.c.fb_unmatched == 1, "idx 0 handled");
  CHECK(vwm_loop_call(&core, 5, 1, 1, &fs, buf, &ret) == VWM_PASS && core.c.fb_geometry == 1, "cluster 1 handled");
}

static void test_nonzero(void) {
  for (int p = 0; p < 2; p++) {
    const Geom *g = &GEOMS[p ? 7 : 0];
    /* nonzero buffer at idx 1: original runs every unit */
    Outcome a = run_one(0, g, p, 65536, 3, 0, 0, 1, 0);
    Outcome b = run_one(1, g, p, 65536, 3, 0, 0, 1, 0);
    CHECK(core.c.fb_nonzero == 1 && core.c.coalesced == 0, "nonzero idx1 counters");
    compare("nonzero-idx1", g, a, b);
    /* buffer becomes nonzero later in the loop: the hook must let the original write that data */
    for (uint32_t m = 2; m < 9; m += 3) {
      a = run_one(0, g, p, 65536, 3, 0, 0, 0, m);
      b = run_one(1, g, p, 65536, 3, 0, 0, 0, m);
      uint32_t units = g->spc * 512 / g->unit;
      CHECK(core.c.coalesced == 1 && core.c.skip_rewrites == units - m && core.c.skipped == m - 2,
            "mutate@%u: coalesced %u skipped %u rewrites %u", m, core.c.coalesced, core.c.skipped,
            core.c.skip_rewrites);
      compare("nonzero-later", g, a, b);
    }
  }
}

static void test_errors(void) {
  /* Fail each batched write in turn. The device fails a command before writing (and, separately,
   * after writing half of it). The original loop is failed at the unit that starts the failing
   * batch, so with fail-before-write devices both leave identical images and return the same error. */
  for (int gi = 0; gi < NGEOM; gi++) {
    const Geom *g = &GEOMS[gi];
    if (!expect_coalesce(g, VWM_GEOM_WIDE)) continue;
    uint32_t zb = 4096, units = g->spc * 512 / g->unit;
    uint32_t batches = ((units - 1) * g->unit + zb - 1) / zb;
    for (uint32_t k = 1; k <= batches; k++) {
      uint32_t first_unit = 1 + (k - 1) * (zb / g->unit);           /* unit index starting batch k */
      Outcome b = run_one(1, g, VWM_GEOM_WIDE, zb, 4, (int)k, 0, 0, 0);
      int code = -0x7000 - (int)k;
      CHECK(b.ret == code, "err batch %u: hooked ret %d want %d", k, b.ret, code);
      CHECK(core.c.write_errors == 1 && core.c.last_error == code && core.c.coalesced == 0,
            "err batch %u counters", k);
      CHECK(slots_used() == 0, "slot leaked after error");
      /* after the error the next mkdir on the same thread coalesces normally */
      MockFs fs;
      make_fs(&fs, g);
      dev.fail_at = 0;
      unsigned char *buf = calloc(1, g->unit);
      CHECK(mkdir_loop(1, 77, 5, &fs, buf, 0, 0) == 0 && core.c.coalesced == 1, "recover after error");
      free(buf);
      Outcome a = run_one(0, g, VWM_GEOM_WIDE, zb, 4, (int)first_unit, 0, 0, 0);
      a.ret = a.ret == -0x7000 - (int)first_unit ? code : a.ret;   /* same device error, other call number */
      compare("error", g, a, b);
      /* partial failing write: both end with an error; the zeroed prefix may differ, as for any
       * failed multi-sector command. Only check the error propagates and nothing outside the
       * cluster changed. */
      Outcome c = run_one(1, g, VWM_GEOM_WIDE, zb, 4, (int)k, 1, 0, 0);
      CHECK(c.ret == code, "partial err batch %u ret %d", k, c.ret);
      Outcome ref = run_one(0, g, VWM_GEOM_WIDE, zb, 4, 0, 0, 0, 0);
      uint64_t lo = (g->data_start + g->hdr + (uint64_t)(4 - 2) * g->spc) * 512, hi = lo + g->spc * 512ull;
      CHECK(memcmp(c.img, ref.img, lo) == 0 && memcmp(c.img + hi, ref.img + hi, dev.nsect * 512 - hi) == 0,
            "partial error wrote outside the cluster");
      free(c.img);
      free(ref.img);
    }
  }
}

static void test_unmatched(void) {
  const Geom *g = &GEOMS[0];
  MockFs fs, fs2;
  make_fs(&fs, g);
  make_fs(&fs2, g);
  dev_reset(g, 9);
  vwm_init(&core, mock_write_sectors, zero_buf, sizeof(zero_buf), VWM_GEOM_STRICT);
  unsigned char buf[512] = {0};
  int ret;
  CHECK(vwm_loop_call(&core, 7, 3, 1, &fs, buf, &ret) == VWM_HANDLED && ret == 0, "idx1");
  CHECK(vwm_loop_call(&core, 8, 3, 2, &fs, buf, &ret) == VWM_PASS, "other thread matched");
  CHECK(vwm_loop_call(&core, 7, 3, 2, &fs2, buf, &ret) == VWM_PASS, "other fs matched");
  CHECK(vwm_loop_call(&core, 7, 4, 2, &fs, buf, &ret) == VWM_PASS, "other cluster matched");
  CHECK(vwm_loop_call(&core, 7, 3, 3, &fs, buf, &ret) == VWM_PASS, "out-of-order idx matched");
  CHECK(vwm_loop_call(&core, 7, 3, 2, &fs, buf, &ret) == VWM_HANDLED, "in-order idx not matched");
  CHECK(core.c.fb_unmatched == 4, "fb_unmatched %u", core.c.fb_unmatched);
  /* abandoned loop: the same thread starting a new loop releases the stale slot */
  CHECK(vwm_loop_call(&core, 7, 9, 1, &fs, buf, &ret) == VWM_HANDLED && core.c.stale_slots == 1 && slots_used() == 1,
        "stale slot release (stale %u used %d)", core.c.stale_slots, slots_used());
  for (uint32_t i = 2; i < 128; i++) vwm_loop_call(&core, 7, 9, i, &fs, buf, &ret);
  CHECK(slots_used() == 0, "slot not freed after last idx");
}

static void test_slot_exhaustion(void) {
  /* 10 loops interleaved round-robin from 10 threads: 8 coalesce, 2 fall back; all images equal */
  const Geom *g = &GEOMS[0];
  enum { N = 10 };
  MockFs fs;
  make_fs(&fs, g);
  Geom gg = *g;
  gg.clusters = N + 2;
  for (int hooked = 0; hooked < 2; hooked++) {
    dev_reset(&gg, 55);
    vwm_init(&core, mock_write_sectors, zero_buf, sizeof(zero_buf), VWM_GEOM_STRICT);
    unsigned char buf[512] = {0};
    int done[N] = {0};
    for (uint32_t idx = 1; idx < 128; idx++)
      for (int t = 0; t < N; t++)
        if (!done[t]) {
          int r = hooked ? hooked_write_unit(100 + t, 2 + t, idx, &fs, buf) : orig_write_unit(2 + t, idx, &fs, buf);
          if (r) done[t] = 1;
        }
    static unsigned char *ref;
    if (!hooked) {
      ref = malloc(dev.nsect * 512);
      memcpy(ref, dev.img, dev.nsect * 512);
    } else {
      CHECK(core.c.coalesced == 8 && core.c.fb_slots == 2 && core.c.slots_hwm == 8,
            "exhaustion: coalesced %u fb_slots %u hwm %u", core.c.coalesced, core.c.fb_slots, core.c.slots_hwm);
      CHECK(core.c.fb_unmatched == 2 * 126, "exhaustion: unmatched %u", core.c.fb_unmatched);
      CHECK(memcmp(ref, dev.img, dev.nsect * 512) == 0, "exhaustion: images differ");
      CHECK(slots_used() == 0, "exhaustion: slot leaked");
      free(ref);
    }
  }
}

/* ---------------- concurrency ---------------- */
#define CT_THREADS 12
#define CT_LOOPS   60
static MockFs cfs[2];
typedef struct { int t; int errors; } CtArg;

static void *ct_worker(void *p) {
  CtArg *a = p;
  unsigned char buf[512] = {0};
  unsigned seed = (unsigned)a->t * 7919u;
  for (int i = 0; i < CT_LOOPS; i++) {
    uint32_t cluster = 2 + (uint32_t)(a->t * CT_LOOPS + i);
    MockFs *fs = &cfs[a->t & 1];
    uint32_t n = 128;
    for (uint32_t idx = 1; idx < n; idx++) {
      if ((rand_r(&seed) & 7) == 0) sched_yield();
      int r = hooked_write_unit(1000 + a->t, cluster, idx, fs, buf);
      if (r) { a->errors++; break; }
    }
  }
  return NULL;
}

static void test_concurrent(int fail_every) {
  Geom g = GEOMS[0];
  g.clusters = CT_THREADS * CT_LOOPS + 2;
  make_fs(&cfs[0], &g);
  make_fs(&cfs[1], &g);
  /* both fs structures describe the same device geometry, at different partition offsets */
  W32(&cfs[1], VWM_FS_DATA_START, g.data_start);
  dev_reset(&g, 99);
  dev.fail_every = fail_every;
  dev.fail_code = -5;
  vwm_init(&core, mock_write_sectors, zero_buf, sizeof(zero_buf), VWM_GEOM_STRICT);
  pthread_t th[CT_THREADS];
  CtArg args[CT_THREADS];
  for (int t = 0; t < CT_THREADS; t++) {
    args[t] = (CtArg){t, 0};
    pthread_create(&th[t], NULL, ct_worker, &args[t]);
  }
  int errors = 0;
  for (int t = 0; t < CT_THREADS; t++) {
    pthread_join(th[t], NULL);
    errors += args[t].errors;
  }
  /* every cluster whose loop succeeded holds zeros in units 1..127; unit 0 and everything else
   * keeps the initial pattern (unit 0 is written by mkdir itself, outside the loop) */
  uint64_t base = g.data_start + g.hdr;
  int bad = 0;
  for (uint32_t c = 0; c < (uint32_t)(CT_THREADS * CT_LOOPS); c++) {
    unsigned char *p = dev.img + (base + (uint64_t)c * g.spc) * 512;
    if (p[0] == 0) bad++;
    int zeros = 1;
    for (uint32_t i = 512; i < g.spc * 512u; i++) if (p[i]) { zeros = 0; break; }
    if (!fail_every && !zeros) bad++;
  }
  VwMkdirCounters s;
  vwm_snapshot(&core, &s);
  uint32_t loops = CT_THREADS * CT_LOOPS;
  CHECK(bad == 0, "concurrent(fail_every=%d): %d bad clusters", fail_every, bad);
  CHECK(s.coalesced + s.write_errors + s.fb_slots == loops, "concurrent: coalesced %u errors %u fb_slots %u (loops %u)",
        s.coalesced, s.write_errors, s.fb_slots, loops);
  CHECK((uint32_t)errors >= s.write_errors, "concurrent: %d loop errors < %u batched errors", errors, s.write_errors);
  if (!fail_every)
    CHECK(errors == 0 && s.skipped + s.fb_unmatched == (s.coalesced + s.fb_slots) * 126,
          "concurrent: skipped %u unmatched %u", s.skipped, s.fb_unmatched);
  CHECK(s.slots_hwm <= VWM_MAX_SLOTS && slots_used() == 0, "concurrent: hwm %u used %d", s.slots_hwm, slots_used());
  printf("concurrent(fail_every=%d): loops %u coalesced %u skipped %u fb_slots %u fb_unmatched %u errors %u hwm %u\n",
         fail_every, loops, s.coalesced, s.skipped, s.fb_slots, s.fb_unmatched, s.write_errors, s.slots_hwm);
}

int main(void) {
  pthread_mutex_init(&dev.mtx, NULL);
  test_geometries();
  test_rejected_fields();
  test_nonzero();
  test_errors();
  test_unmatched();
  test_slot_exhaustion();
  test_concurrent(0);
  test_concurrent(37);
  printf("%d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
