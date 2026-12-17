/** @file
  MemoryAllocationLib for Ps4TpmCore: a first-fit heap in one buffer handed
  over by the loader (Ps4TpmHeapInit), so the core needs no UEFI services
  and keeps working in the hypervisor host after ExitBootServices.

  Blocks: an 16-byte header (size of the whole block, in-use flag) then the
  data, 16-byte aligned.  Free merges with the following free blocks.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>

typedef struct {
  UINT64    Size;     ///< bytes of the whole block, header included
  UINT64    Used;
} HEAP_BLOCK;

STATIC UINT8  *mHeap;
STATIC UINTN  mHeapSize;
UINTN         mAllocFailures;   ///< AllocatePool that found no room (diagnostics)
UINTN         mForeignFrees;    ///< FreePool of memory that is not ours (diagnostics)

#define BLOCK_AT(Off)  ((HEAP_BLOCK *)(mHeap + (Off)))

VOID
EFIAPI
Ps4TpmHeapInit (
  IN VOID   *Heap,
  IN UINTN  Size
  )
{
  mHeap               = Heap;
  mHeapSize           = Size & ~(UINTN)15;
  BLOCK_AT (0)->Size  = mHeapSize;
  BLOCK_AT (0)->Used  = 0;
}

VOID *
EFIAPI
AllocatePool (
  IN UINTN  AllocationSize
  )
{
  UINTN       Off, Need;
  HEAP_BLOCK  *B, *N;

  if ((mHeap == NULL) || (AllocationSize > mHeapSize)) {
    return NULL;
  }

  Need = ALIGN_VALUE (AllocationSize, 16) + sizeof (HEAP_BLOCK);
  for (Off = 0; Off < mHeapSize; Off += B->Size) {
    B = BLOCK_AT (Off);
    if (B->Used) {
      continue;
    }

    // merge the free blocks that follow
    while ((Off + B->Size < mHeapSize) && !BLOCK_AT (Off + B->Size)->Used) {
      B->Size += BLOCK_AT (Off + B->Size)->Size;
    }

    if (B->Size < Need) {
      continue;
    }

    if (B->Size - Need >= 2 * sizeof (HEAP_BLOCK)) {
      N       = BLOCK_AT (Off + Need);
      N->Size = B->Size - Need;
      N->Used = 0;
      B->Size = Need;
    }

    B->Used = 1;
    return B + 1;
  }

  mAllocFailures++;
  return NULL;
}

VOID
EFIAPI
FreePool (
  IN VOID  *Buffer
  )
{
  // only blocks of this heap (OpenSSL may be handed BIGNUMs whose words live elsewhere)
  if ((Buffer != NULL) && ((UINT8 *)Buffer > mHeap) && ((UINT8 *)Buffer < mHeap + mHeapSize)) {
    ((HEAP_BLOCK *)Buffer - 1)->Used = 0;
  } else if (Buffer != NULL) {
    mForeignFrees++;
  }
}

VOID *
EFIAPI
AllocateZeroPool (
  IN UINTN  AllocationSize
  )
{
  VOID  *P;

  P = AllocatePool (AllocationSize);
  if (P != NULL) {
    ZeroMem (P, AllocationSize);
  }

  return P;
}

VOID *
EFIAPI
AllocateCopyPool (
  IN UINTN       AllocationSize,
  IN CONST VOID  *Buffer
  )
{
  VOID  *P;

  P = AllocatePool (AllocationSize);
  if (P != NULL) {
    CopyMem (P, Buffer, AllocationSize);
  }

  return P;
}

VOID *
EFIAPI
ReallocatePool (
  IN UINTN  OldSize,
  IN UINTN  NewSize,
  IN VOID   *OldBuffer  OPTIONAL
  )
{
  VOID  *P;

  P = AllocatePool (NewSize);
  if ((P != NULL) && (OldBuffer != NULL)) {
    CopyMem (P, OldBuffer, MIN (OldSize, NewSize));
    FreePool (OldBuffer);
  }

  return P;
}

VOID *
EFIAPI
AllocateRuntimePool (
  IN UINTN  AllocationSize
  )
{
  return AllocatePool (AllocationSize);
}

VOID *
EFIAPI
AllocateReservedPool (
  IN UINTN  AllocationSize
  )
{
  return AllocatePool (AllocationSize);
}

VOID *
EFIAPI
AllocateRuntimeZeroPool (
  IN UINTN  AllocationSize
  )
{
  return AllocateZeroPool (AllocationSize);
}

VOID *
EFIAPI
AllocateReservedZeroPool (
  IN UINTN  AllocationSize
  )
{
  return AllocateZeroPool (AllocationSize);
}

VOID *
EFIAPI
AllocateRuntimeCopyPool (
  IN UINTN       AllocationSize,
  IN CONST VOID  *Buffer
  )
{
  return AllocateCopyPool (AllocationSize, Buffer);
}

VOID *
EFIAPI
AllocateReservedCopyPool (
  IN UINTN       AllocationSize,
  IN CONST VOID  *Buffer
  )
{
  return AllocateCopyPool (AllocationSize, Buffer);
}

VOID *
EFIAPI
ReallocateRuntimePool (
  IN UINTN  OldSize,
  IN UINTN  NewSize,
  IN VOID   *OldBuffer  OPTIONAL
  )
{
  return ReallocatePool (OldSize, NewSize, OldBuffer);
}

VOID *
EFIAPI
ReallocateReservedPool (
  IN UINTN  OldSize,
  IN UINTN  NewSize,
  IN VOID   *OldBuffer  OPTIONAL
  )
{
  return ReallocatePool (OldSize, NewSize, OldBuffer);
}

// Pages are not used by the TPM core or OpenSSL.
VOID *EFIAPI AllocatePages (IN UINTN Pages) { return NULL; }
VOID *EFIAPI AllocateRuntimePages (IN UINTN Pages) { return NULL; }
VOID *EFIAPI AllocateReservedPages (IN UINTN Pages) { return NULL; }
VOID EFIAPI FreePages (IN VOID *Buffer, IN UINTN Pages) { }
VOID *EFIAPI AllocateAlignedPages (IN UINTN Pages, IN UINTN Alignment) { return NULL; }
VOID *EFIAPI AllocateAlignedRuntimePages (IN UINTN Pages, IN UINTN Alignment) { return NULL; }
VOID *EFIAPI AllocateAlignedReservedPages (IN UINTN Pages, IN UINTN Alignment) { return NULL; }
VOID EFIAPI FreeAlignedPages (IN VOID *Buffer, IN UINTN Pages) { }
