/** @file
  Ps4TpmCore entry: the PS4_TPM_CORE_API table (Include/Ps4TpmCore.h).

  Built with the TPM reference code's headers only (they clash with the
  UEFI ones), so the table is laid out here with C types; the layout must
  match PS4_TPM_CORE_API.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Platform.h"

#define PS4_TPM_CORE_SIGNATURE  0x4D505450u    // 'PTPM'
#define PS4_TPM_CORE_VERSION    1u

extern unsigned char  g_Ps4TpmSeed[32];
extern uint64_t       g_Ps4TpmTscPerMs;
extern volatile int   g_Ps4TpmNvDirty;

void EFIAPI Ps4TpmHeapInit (void *Heap, unsigned long long Size);
void EFIAPI ProcessLibraryConstructorList (void);   // AutoGen.c

typedef struct {
  uint32_t    Signature;
  uint32_t    Version;
  int32_t (EFIAPI *Init)(const void *Nv, const uint8_t *Seed, uint64_t TscPerMs);
  uint32_t (EFIAPI *Execute)(uint8_t Locality, const uint8_t *Cmd, uint32_t CmdSize, uint8_t *Rsp, uint32_t RspMax);
  uint8_t * (EFIAPI *Nv)(uint8_t *Dirty);
  void (EFIAPI *SetLog)(void (EFIAPI *Log)(const char *Msg, uint64_t V));
  int32_t (EFIAPI *ProvisionEk)(const uint8_t *CaKey, uint32_t CaKeyLen, const uint8_t *CaCert, uint32_t CaCertLen, uint64_t Now);
  int32_t (EFIAPI *PlatformOff)(void);
  int32_t (EFIAPI *PersistKeys)(void);
} PS4_TPM_CORE_API_C;

int32_t Ps4TpmPersistKeys (void);
static int32_t EFIAPI CorePersistKeys (void) { return Ps4TpmPersistKeys (); }

int32_t Ps4TpmProvisionEk (const uint8_t *CaKey, uint32_t CaKeyLen, const uint8_t *CaCert, uint32_t CaCertLen, uint64_t Now);   // EkCert.c
int32_t Ps4TpmPlatformOff (void);

static int32_t EFIAPI CoreProvisionEk (const uint8_t *K, uint32_t KL, const uint8_t *C, uint32_t CL, uint64_t Now) { return Ps4TpmProvisionEk (K, KL, C, CL, Now); }
static int32_t EFIAPI CorePlatformOff (void) { return Ps4TpmPlatformOff (); }

void (EFIAPI *g_Ps4TpmLog)(const char *Msg, uint64_t V);

static void EFIAPI CoreSetLog (void (EFIAPI *Log)(const char *Msg, uint64_t V)) { g_Ps4TpmLog = Log; }

static unsigned char  s_Rsp[MAX_RESPONSE_SIZE];

static int32_t EFIAPI
CoreInit (
  const void     *Nv,
  const uint8_t  *Seed,
  uint64_t       TscPerMs
  )
{
  memcpy (g_Ps4TpmSeed, Seed, sizeof (g_Ps4TpmSeed));
  if (TscPerMs != 0) {
    g_Ps4TpmTscPerMs = TscPerMs;
  }

  if (_plat__NVEnable (NULL, 0) < 0) {
    return 1;
  }

  if (Nv != NULL) {
    memcpy (s_NV, Nv, NV_MEMORY_SIZE);
  } else {
    // a new TPM: primary seeds, EK and SRK templates, empty NV
    if (TPM_Manufacture (TRUE) != 0) {
      return 2;
    }

    g_Ps4TpmNvDirty = 1;
  }

  _plat__Signal_PowerOn ();
  _plat__SetNvAvail ();
  _plat__Signal_Reset ();             // _TPM_Init
  return 0;
}

static uint32_t EFIAPI
CoreExecute (
  uint8_t        Locality,
  const uint8_t  *Cmd,
  uint32_t       CmdSize,
  uint8_t        *Rsp,
  uint32_t       RspMax
  )
{
  uint32_t       Size = sizeof (s_Rsp);
  unsigned char  *Out = s_Rsp;

  _plat__LocalitySet (Locality);
  _plat__RunCommand (CmdSize, (unsigned char *)Cmd, &Size, &Out);
  if (Size > RspMax) {
    Size = RspMax;
  }

  memcpy (Rsp, Out, Size);
  return Size;
}

/** Commands of the core itself (EkCert.c), locality 0. **/
uint32_t
Ps4TpmExec (
  const uint8_t  *Cmd,
  uint32_t       CmdSize,
  uint8_t        *Rsp,
  uint32_t       RspMax
  )
{
  return CoreExecute (0, Cmd, CmdSize, Rsp, RspMax);
}

static uint8_t * EFIAPI
CoreNv (
  uint8_t  *Dirty
  )
{
  *Dirty          = (uint8_t)(g_Ps4TpmNvDirty != 0);
  g_Ps4TpmNvDirty = 0;
  return s_NV;
}

static PS4_TPM_CORE_API_C  s_Api = {
  PS4_TPM_CORE_SIGNATURE, PS4_TPM_CORE_VERSION, CoreInit, CoreExecute, CoreNv, CoreSetLog, CoreProvisionEk, CorePlatformOff, CorePersistKeys
};

PS4_TPM_CORE_API_C * EFIAPI
_ModuleEntryPoint (
  void                *Heap,
  unsigned long long  HeapSize
  )
{
  Ps4TpmHeapInit (Heap, HeapSize);
  ProcessLibraryConstructorList ();     // OpensslLib's (AutoGen.h is included by the build)
  return &s_Api;
}
