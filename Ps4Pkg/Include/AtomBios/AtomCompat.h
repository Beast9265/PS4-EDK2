/** @file
  Minimal Linux-kernel compatibility layer so the (MIT licensed) amdgpu ATOM
  BIOS interpreter and headers build unchanged-ish inside EDK2.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ATOM_COMPAT_H_
#define ATOM_COMPAT_H_

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>

typedef UINT8   u8;
typedef UINT16  u16;
typedef UINT32  u32;
typedef UINT64  u64;
typedef INT8    s8;
typedef INT16   s16;
typedef INT32   s32;
typedef INT64   s64;
typedef UINT8   uint8_t;
typedef UINT16  uint16_t;
typedef UINT32  uint32_t;
typedef UINT64  uint64_t;
typedef INT8    int8_t;
typedef INT16   int16_t;
typedef INT32   int32_t;
typedef INT64   int64_t;
typedef UINT16  __le16;
typedef UINT32  __le32;
typedef UINT64  __le64;
typedef UINT16  __be16;
typedef UINT32  __be32;
typedef UINTN   size_t;

#if !defined (__cplusplus) && (!defined (__STDC_VERSION__) || __STDC_VERSION__ < 202311L)
typedef BOOLEAN  bool;
#define true   TRUE
#define false  FALSE
#endif

#define likely(x)    (x)
#define unlikely(x)  (x)
#define __packed     __attribute__((packed))
#define __iomem
#define __counted_by(x)

#define EINVAL  22
#define ELOOP   40
#define ENOMEM  12

#define lower_32_bits(n)  ((UINT32)((n) & 0xFFFFFFFFu))
#define upper_32_bits(n)  ((UINT32)(((UINT64)(n)) >> 32))
/* Linux do_div(): n = n / base (in place), evaluates to the remainder */
#define do_div(n, base)  ({ UINT32 __rem; (n) = DivU64x32Remainder ((n), (base), &__rem); __rem; })

#define le16_to_cpu(x)  ((UINT16)(x))
#define le32_to_cpu(x)  ((UINT32)(x))
#define cpu_to_le16(x)  ((UINT16)(x))
#define cpu_to_le32(x)  ((UINT32)(x))

#define get_unaligned_le16(p)  ReadUnaligned16 ((CONST UINT16 *)(p))
#define get_unaligned_le32(p)  ReadUnaligned32 ((CONST UINT32 *)(p))

#define GFP_KERNEL  0
#define kzalloc(sz, gfp)       AllocateZeroPool (sz)
#define kmalloc(sz, gfp)       AllocatePool (sz)
#define kcalloc(n, sz, gfp)    AllocateZeroPool ((n) * (sz))
#define kfree(p)               do { if ((p) != NULL) { FreePool ((VOID *)(p)); } } while (0)

struct mutex {
  int    Unused;
};
#define mutex_init(m)    do { } while (0)
#define mutex_lock(m)    do { } while (0)
#define mutex_unlock(m)  do { } while (0)

#define udelay(us)        MicroSecondDelay (us)
#define mdelay(ms)        MicroSecondDelay ((UINTN)(ms) * 1000)
#define msleep(ms)        MicroSecondDelay ((UINTN)(ms) * 1000)
#define drm_can_sleep()   0

unsigned long
AtomJiffies (
  VOID
  );

#define jiffies                AtomJiffies ()
#define time_after(a, b)       ((long)((b) - (a)) < 0)
#define jiffies_to_msecs(j)    ((unsigned int)(j))

VOID
EFIAPI
AtomLog (
  IN CONST CHAR8  *Format,
  ...
  );

#define KERN_DEBUG  ""
#define KERN_INFO   ""
#define KERN_ERR    ""
#define printk(...)            AtomLog (__VA_ARGS__)
#define pr_info(...)           AtomLog (__VA_ARGS__)
#define pr_err(...)            AtomLog (__VA_ARGS__)
#define pr_warn(...)           AtomLog (__VA_ARGS__)
#define DRM_ERROR(...)         AtomLog (__VA_ARGS__)
#define DRM_INFO(...)          AtomLog (__VA_ARGS__)
#define DRM_DEBUG(...)         do { } while (0)
#define DRM_DEBUG_KMS(...)     do { } while (0)

#define memcpy(d, s, n)        CopyMem ((d), (s), (n))
#define memset(d, v, n)        SetMem ((d), (n), (UINT8)(v))
#define memcmp(a, b, n)        CompareMem ((a), (b), (n))
#define strncmp(a, b, n)       AsciiStrnCmp ((CONST CHAR8 *)(a), (CONST CHAR8 *)(b), (n))
#define strlen(s)              AsciiStrLen ((CONST CHAR8 *)(s))
#define strscpy(d, s, n)       AtomStrscpy ((CHAR8 *)(d), (CONST CHAR8 *)(s), (n))
#define str_yes_no(b)          ((b) ? "yes" : "no")
#define strnlen(s, n)          AsciiStrnLenS ((CONST CHAR8 *)(s), (n))
#define OPTIMIZER_HIDE_VAR(v)  __asm__ ("" : "=r" (v) : "0" (v))
#define scnprintf(buf, size, ...)  AtomSnprintf ((CHAR8 *)(buf), (size), __VA_ARGS__)
#define drm_info(dev, ...)     AtomLog (__VA_ARGS__)
#define kzalloc_obj(t, ...)    ((t *)AllocateZeroPool (sizeof (t)))

int
EFIAPI
AtomSnprintf (
  OUT CHAR8        *Buffer,
  IN  UINTN        Size,
  IN  CONST CHAR8  *Format,
  ...
  );

INTN
AtomStrscpy (
  OUT CHAR8        *Dst,
  IN  CONST CHAR8  *Src,
  IN  UINTN        Size
  );

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a)  (sizeof (a) / sizeof ((a)[0]))
#endif
#define min(a, b)  (((a) < (b)) ? (a) : (b))
#define max(a, b)  (((a) > (b)) ? (a) : (b))
#define min_t(t, a, b)  ((t)(a) < (t)(b) ? (t)(a) : (t)(b))

#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)

#define BIT(n)  (1u << (n))

#endif
