/*
 * vwmkdir.skprx: faster exFAT mkdir for SceExfatfs on firmware 3.74 (VitaWorks).
 *
 * Problem (device/results/dump analysis, verified on device 1280/1280 with vwtrace):
 *   SceExfatfs's mkdir (text +0x86D8) clears a new folder cluster one cache unit (512 B) at a
 *   time: write_unit(cluster, 0) and then a loop (+0x89F4..+0x8A1C) calling write_unit(cluster, idx)
 *   for idx = 1 .. cluster_bytes/unit - 1 with the same zeroed buffer. With 64 KiB clusters that
 *   is 127 one-sector card writes, ~140 ms per mkdir.
 *
 * Patch: hook write_unit (+0x14700). When called from that loop (return address +0x8A19) with
 *   idx == 1, and the buffer the loop passes is all zeros, write units 1..n-1 with one call to
 *   the driver's own sector writer (+0x1315C) from a zero buffer, then answer the loop's following
 *   calls for the same thread/fs/cluster with success without writing. Same sectors, same data
 *   (zeros), fewer commands. Anything that does not match exactly takes the original path.
 *
 * Installs only if the module NID and the code bytes at every site match the analysed build.
 * Never unloads (hooks must not be released while a call may be inside them); reboot removes it.
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/io/fcntl.h>
#include <taihen.h>
#include <string.h>

int module_get_offset(SceUID pid, SceUID modid, int segidx, size_t offset, uintptr_t *addr);

#define EXFAT_NID_374   0x062E807B
#define OFF_WRITE_UNIT  0x14700
#define OFF_WRITE_SECT  0x1315C
#define OFF_MKDIR_LOOP  0x8A06
#define RET_MKDIR_LOOP  0x8A19          // return address of the loop's bl, Thumb bit set
#define ZERO_BUF_SIZE   (64 * 1024)
#define MAX_SLOTS       8
#define STATUS_PATH     "ux0:data/vwbench/vwmkdir_status.bin"

static const unsigned char SIG_WRITE_UNIT[] = {0xf0, 0xb5, 0x83, 0xb0, 0xd2, 0xf8, 0xb4, 0x40,
                                               0x02, 0x2c, 0x2d, 0xd0, 0xd2, 0xf8, 0xa4, 0x40};
static const unsigned char SIG_MKDIR_LOOP[] = {0xc6, 0xf8, 0x4c, 0x41, 0x48, 0x46, 0x21, 0x46,
                                               0x32, 0x46, 0xd6, 0xf8, 0x28, 0x31, 0x0b, 0xf0,
                                               0x74, 0xfe, 0x00, 0x28, 0xf0, 0xd0, 0x04, 0x46};
// sub_1315C prologue: push.w {r4-r11,lr}; sub sp,#0x2c; ldr r7,[sp,#0x50]; movw r6,#0x9f2c
static const unsigned char SIG_WRITE_SECT[] = {0x2d, 0xe9, 0xf0, 0x4f, 0x8b, 0xb0, 0x14, 0x9f,
                                               0x49, 0xf6, 0x2c, 0x76};

// sub_1315C(fs, unused, lba (64-bit, r2:r3), size_bytes [sp], buf [sp+4]) -> 0 or error
typedef int (*write_sectors_t)(void *fs, SceUInt32 unused, SceUInt64 lba, SceUInt32 size, const void *buf);

typedef struct {
  SceUID thid;   // 0 = free
  void *fs;
  SceUInt32 cluster;
  SceUInt32 next_idx;   // next loop idx expected
  SceUInt32 last_idx;   // final loop idx
} Slot;

static tai_hook_ref_t ref_unit;
static SceUID hook_unit = -1;
static uintptr_t text;
static write_sectors_t write_sectors;
static void *zero_buf;
static Slot slots[MAX_SLOTS];
static volatile SceUInt32 n_coalesced, n_skipped, n_fallback;

static void wait_ref(volatile tai_hook_ref_t *ref) {
  while (*ref == 0)
    ksceKernelDelayThread(100);
}

#define F32(fs, off) (*(SceUInt32 *)((char *)(fs) + (off)))
#define F16(fs, off) (*(SceUInt16 *)((char *)(fs) + (off)))

static int all_zero(const void *p, SceUInt32 n) {
  const SceUInt32 *w = p;
  for (SceUInt32 i = 0; i < n / 4; i++)
    if (w[i]) return 0;
  return 1;
}

static int hk_write_unit(SceUInt32 cluster, SceUInt32 idx, void *fs, void *buf) {
  uintptr_t lr = (uintptr_t)__builtin_return_address(0);
  wait_ref(&ref_unit);

  if (lr == text + RET_MKDIR_LOOP) {
    SceUID thid = ksceKernelGetThreadId();

    if (idx >= 2) {  // a unit we may already have written
      // A slot is only ever read or changed by the thread that claimed it, so no lock is needed.
      int hit = 0;
      for (int i = 0; i < MAX_SLOTS; i++) {
        Slot *s = &slots[i];
        if (__atomic_load_n(&s->thid, __ATOMIC_ACQUIRE) == thid && s->fs == fs && s->cluster == cluster &&
            s->next_idx == idx) {
          hit = 1;
          if (idx == s->last_idx) __atomic_store_n(&s->thid, 0, __ATOMIC_RELEASE); else s->next_idx++;
          break;
        }
      }
      if (hit) {
        n_skipped++;
        return 0;
      }
    } else if (idx == 1) {
      SceUInt32 type = F32(fs, 0xB4), spc = F32(fs, 0xC0), shift = F32(fs, 0xB8);
      SceUInt32 bps = F32(fs, 0xBC), unit = F32(fs, 0x420);
      SceUInt32 cluster_bytes = bps * spc;
      // Only the exact shape analysed: exFAT, 512 B sectors, unit = whole sectors, >= 3 units.
      if (type == 2 && cluster >= 2 && shift == 9 && bps == 512 && unit >= 512 && unit % 512 == 0 &&
          cluster_bytes % unit == 0 && cluster_bytes / unit >= 3 && all_zero(buf, unit)) {
        SceUInt32 last = cluster_bytes / unit - 1;
        SceUInt64 lba = (SceUInt64)F32(fs, 0xC) + F16(fs, 0x10) + (SceUInt64)(cluster - 2) * spc +
                        (SceUInt64)(unit >> shift);  // idx 1
        int slot = -1;
        for (int i = 0; i < MAX_SLOTS && slot < 0; i++) {
          SceUID expected = 0;
          if (__atomic_compare_exchange_n(&slots[i].thid, &expected, thid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            slots[i].fs = fs; slots[i].cluster = cluster; slots[i].next_idx = 2; slots[i].last_idx = last;
            slot = i;
          }
        }

        if (slot >= 0) {
          SceUInt32 remaining = cluster_bytes - unit;  // units 1..last
          int ret = 0;
          while (remaining && ret == 0) {
            SceUInt32 n = remaining < ZERO_BUF_SIZE ? remaining : ZERO_BUF_SIZE;
            ret = write_sectors(fs, 0, lba, n, zero_buf);
            lba += n >> 9;
            remaining -= n;
          }
          if (ret != 0) {
            __atomic_store_n(&slots[slot].thid, 0, __ATOMIC_RELEASE);  // the loop stops on this error, as originally
            return ret;
          }
          n_coalesced++;
          return 0;
        }
      }
    }
    n_fallback++;
  }
  return TAI_CONTINUE(int, ref_unit, cluster, idx, fs, buf);
}

static void write_status(SceUInt32 step, SceUInt32 a, SceUInt32 b) {
  SceUInt32 st[4] = {0x4B4D5756, step, a, b};  // 'VWMK'
  SceUID fd = ksceIoOpen(STATUS_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd >= 0) {
    ksceIoWrite(fd, st, sizeof(st));
    ksceIoClose(fd);
  }
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  tai_module_info_t ti = {0};
  ti.size = sizeof(ti);
  int r = taiGetModuleInfoForKernel(KERNEL_PID, "SceExfatfs", &ti);
  if (r < 0) { write_status(1, r, 0); return SCE_KERNEL_START_FAILED; }
  if (ti.module_nid != EXFAT_NID_374) { write_status(2, ti.module_nid, 0); return SCE_KERNEL_START_FAILED; }
  if (module_get_offset(KERNEL_PID, ti.modid, 0, 0, &text) < 0) { write_status(3, 0, 0); return SCE_KERNEL_START_FAILED; }
  if (memcmp((void *)(text + OFF_WRITE_UNIT), SIG_WRITE_UNIT, sizeof(SIG_WRITE_UNIT)) ||
      memcmp((void *)(text + OFF_MKDIR_LOOP), SIG_MKDIR_LOOP, sizeof(SIG_MKDIR_LOOP)) ||
      memcmp((void *)(text + OFF_WRITE_SECT), SIG_WRITE_SECT, sizeof(SIG_WRITE_SECT))) {
    write_status(4, text, 0);
    return SCE_KERNEL_START_FAILED;
  }
  write_sectors = (write_sectors_t)(text + OFF_WRITE_SECT + 1);  // Thumb

  SceUID blk = ksceKernelAllocMemBlock("vwmkdir_zero", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, ZERO_BUF_SIZE, NULL);
  if (blk < 0 || ksceKernelGetMemBlockBase(blk, &zero_buf) < 0) { write_status(5, blk, 0); return SCE_KERNEL_START_FAILED; }
  memset(zero_buf, 0, ZERO_BUF_SIZE);
  memset(slots, 0, sizeof(slots));

  hook_unit = taiHookFunctionOffsetForKernel(KERNEL_PID, &ref_unit, ti.modid, 0, OFF_WRITE_UNIT, 1, hk_write_unit);
  write_status(hook_unit < 0 ? 6 : 7, hook_unit, text);
  // On hook failure stay resident anyway: nothing is hooked, the zero buffer is harmless.
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_CANCEL;
}
