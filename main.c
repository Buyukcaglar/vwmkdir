/*
 * vwmkdir.skprx: faster exFAT mkdir for SceExfatfs on firmware 3.65 (VitaWorks).
 *
 * Problem (device/results/dump analysis, verified on device 1280/1280 with vwtrace):
 *   SceExfatfs's mkdir (text +0x86D8) clears a new folder cluster one cache unit (512 B) at a
 *   time: write_unit(cluster, 0) and then a loop (+0x89F4..+0x8A1C) calling write_unit(cluster, idx)
 *   for idx = 1 .. cluster_bytes/unit - 1 with the same zeroed buffer. With 64 KiB clusters that
 *   is 127 one-sector card writes, ~140 ms per mkdir.
 *
 * Patch: hook write_unit (+0x14700). When called from that loop (return address +0x8A19) the call
 *   goes to vwmkdir_core (vwmkdir_core.c, host-tested in tests/): for idx == 1 with the measured
 *   geometry (64 KiB clusters, 512 B units and sectors) and an all-zero buffer it writes units
 *   1..n-1 with one call to the driver's own sector writer (+0x1315C) from a zero buffer, then
 *   answers the loop's following calls for the same thread/fs/cluster with success without writing.
 *   Same sectors, same data (zeros), fewer commands. Anything else takes the original path.
 *
 * Installs only if the module NID and the code bytes at every site match the analysed build.
 * Never unloads (hooks must not be released while a call may be inside them); reboot removes it.
 * Counters and build identity: vwMkdirGetStats() (include/vwmkdir_stats.h).
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/cpu.h>
#include <psp2kern/io/fcntl.h>
#include <taihen.h>
#include <string.h>
#include "vwmkdir_core.h"

#ifndef VWMKDIR_GIT
#define VWMKDIR_GIT "unknown"
#endif
#ifndef VWMKDIR_DIRTY
#define VWMKDIR_DIRTY 1
#endif
#ifndef VWMKDIR_POLICY
#define VWMKDIR_POLICY VWM_GEOM_STRICT
#endif

int module_get_offset(SceUID pid, SceUID modid, int segidx, size_t offset, uintptr_t *addr);

#define EXFAT_NID_374   0x062E807B
#define OFF_WRITE_UNIT  0x14700
#define OFF_WRITE_SECT  0x1315C
#define OFF_MKDIR_LOOP  0x8A06
#define RET_MKDIR_LOOP  0x8A19          // return address of the loop's bl, Thumb bit set
#define ZERO_BUF_SIZE   (64 * 1024)
#define STATUS_PATH     "ux0:data/vwbench/vwmkdir_status.bin"
#define MODULE_VERSION  0x0101

static const unsigned char SIG_WRITE_UNIT[] = {0xf0, 0xb5, 0x83, 0xb0, 0xd2, 0xf8, 0xb4, 0x40,
                                               0x02, 0x2c, 0x2d, 0xd0, 0xd2, 0xf8, 0xa4, 0x40};
static const unsigned char SIG_MKDIR_LOOP[] = {0xc6, 0xf8, 0x4c, 0x41, 0x48, 0x46, 0x21, 0x46,
                                               0x32, 0x46, 0xd6, 0xf8, 0x28, 0x31, 0x0b, 0xf0,
                                               0x74, 0xfe, 0x00, 0x28, 0xf0, 0xd0, 0x04, 0x46};
// sub_1315C prologue: push.w {r4-r11,lr}; sub sp,#0x2c; ldr r7,[sp,#0x50]; movw r6,#0x9f2c
static const unsigned char SIG_WRITE_SECT[] = {0x2d, 0xe9, 0xf0, 0x4f, 0x8b, 0xb0, 0x14, 0x9f,
                                               0x49, 0xf6, 0x2c, 0x76};

static tai_hook_ref_t ref_unit;
static SceUID hook_unit = -1;
static uintptr_t text;
static VwmCore core;
static SceUInt32 status_step, status_a, status_b, exfat_nid;

static void wait_ref(volatile tai_hook_ref_t *ref) {
  while (*ref == 0)
    ksceKernelDelayThread(100);
}

static int hk_write_unit(SceUInt32 cluster, SceUInt32 idx, void *fs, void *buf) {
  uintptr_t lr = (uintptr_t)__builtin_return_address(0);
  wait_ref(&ref_unit);
  if (lr == text + RET_MKDIR_LOOP) {
    int ret;
    if (vwm_loop_call(&core, (uint32_t)ksceKernelGetThreadId(), cluster, idx, fs, buf, &ret) == VWM_HANDLED)
      return ret;
  }
  return TAI_CONTINUE(int, ref_unit, cluster, idx, fs, buf);
}

static void fill_stats(VwMkdirStats *s) {
  memset(s, 0, sizeof(*s));
  s->magic = VWMKDIR_STATS_MAGIC;
  s->version = VWMKDIR_STATS_VERSION;
  s->size = sizeof(*s);
  s->status_step = status_step;
  s->status_a = status_a;
  s->status_b = status_b;
  s->exfat_nid = exfat_nid;
  s->policy = core.policy;
  s->unit_bytes = 512;
  s->cluster_bytes = core.policy == VWM_GEOM_STRICT ? 65536 : 0;
  strncpy(s->build_commit, VWMKDIR_GIT, sizeof(s->build_commit) - 1);
  s->build_dirty = VWMKDIR_DIRTY;
  s->module_version = MODULE_VERSION;
  vwm_snapshot(&core, &s->c);
}

/* Kernel callers. */
int ksceVwMkdirGetStats(VwMkdirStats *out, SceSize size) {
  VwMkdirStats s;
  if (!out) return -1;
  fill_stats(&s);
  if (size > sizeof(s)) size = sizeof(s);
  memcpy(out, &s, size);
  return (int)size;
}

/* User callers (syscall). */
int vwMkdirGetStats(VwMkdirStats *out, SceSize size) {
  int state;
  ENTER_SYSCALL(state);
  VwMkdirStats s;
  fill_stats(&s);
  if (size > sizeof(s)) size = sizeof(s);
  int r = out ? ksceKernelMemcpyKernelToUser(out, &s, size) : -1;
  EXIT_SYSCALL(state);
  return r < 0 ? r : (int)size;
}

/* Written once at module start (boot), never on the hot path. */
static void write_status(SceUInt32 step, SceUInt32 a, SceUInt32 b) {
  status_step = step;
  status_a = a;
  status_b = b;
  SceUInt32 st[4] = {0x4B4D5756, step, a, b};  // 'VWMK'
  SceUID fd = ksceIoOpen(STATUS_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd >= 0) {
    ksceIoWrite(fd, st, sizeof(st));
    ksceIoClose(fd);
  }
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
/* Every failure stays resident and inert (nothing hooked, the status says why) instead of failing the
 * start: a start failure unloads the module after its libraries were registered, and loading a second
 * copy over vwmkdir 1.0 that way reset the console 3 of 3 times (2026-12-11). */
int module_start(SceSize args, void *argp) {
  tai_module_info_t ti = {0};
  ti.size = sizeof(ti);
  int r = taiGetModuleInfoForKernel(KERNEL_PID, "SceExfatfs", &ti);
  if (r < 0) { write_status(1, r, 0); return SCE_KERNEL_START_SUCCESS; }
  exfat_nid = ti.module_nid;
  if (ti.module_nid != EXFAT_NID_374) { write_status(2, ti.module_nid, 0); return SCE_KERNEL_START_SUCCESS; }
  if (module_get_offset(KERNEL_PID, ti.modid, 0, 0, &text) < 0) { write_status(3, 0, 0); return SCE_KERNEL_START_SUCCESS; }
  if (memcmp((void *)(text + OFF_WRITE_UNIT), SIG_WRITE_UNIT, sizeof(SIG_WRITE_UNIT)) ||
      memcmp((void *)(text + OFF_MKDIR_LOOP), SIG_MKDIR_LOOP, sizeof(SIG_MKDIR_LOOP)) ||
      memcmp((void *)(text + OFF_WRITE_SECT), SIG_WRITE_SECT, sizeof(SIG_WRITE_SECT))) {
    write_status(4, text, 0);
    return SCE_KERNEL_START_SUCCESS;
  }

  void *zero_buf = NULL;
  SceUID blk = ksceKernelAllocMemBlock("vwmkdir_zero", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, ZERO_BUF_SIZE, NULL);
  if (blk < 0 || ksceKernelGetMemBlockBase(blk, &zero_buf) < 0) { write_status(5, blk, 0); return SCE_KERNEL_START_SUCCESS; }
  memset(zero_buf, 0, ZERO_BUF_SIZE);
  // Thumb entry of sub_1315C
  vwm_init(&core, (vwm_write_sectors_t)(text + OFF_WRITE_SECT + 1), zero_buf, ZERO_BUF_SIZE, VWMKDIR_POLICY);

  hook_unit = taiHookFunctionOffsetForKernel(KERNEL_PID, &ref_unit, ti.modid, 0, OFF_WRITE_UNIT, 1, hk_write_unit);
  write_status(hook_unit < 0 ? 6 : 7, hook_unit, text);
  // On hook failure, too, stay resident: nothing is hooked, the zero buffer is harmless, and the stats
  // export still reports step 6.
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_CANCEL;
}
