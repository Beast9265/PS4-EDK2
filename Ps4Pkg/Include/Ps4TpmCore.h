/** @file
  Ps4TpmCore - the firmware TPM 2.0 (Microsoft TPM 2.0 reference code on
  OpenSSL) as a self-contained PE image.

  The image is stored as a raw file (PS4_TPM_CORE_FILE_GUID) in the firmware
  volume.  Ps4HvDxe loads it once into reserved memory and relocates it to
  that address; it is never touched by SetVirtualAddressMap, so the same
  copy serves the firmware (Tcg2Dxe, before the OS) and then the hypervisor
  host (the CRB interface the OS sees).  It needs nothing from UEFI: its
  heap, entropy and clock are its own.

  _ModuleEntryPoint (HeapBase, HeapSize) returns the PS4_TPM_CORE_API table.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_TPM_CORE_H_
#define PS4_TPM_CORE_H_

#define PS4_TPM_CORE_FILE_GUID \
  { 0xe41158d9, 0x15a1, 0x4241, { 0x87, 0x1f, 0x18, 0xfb, 0x33, 0x45, 0xf5, 0x66 } }

#define PS4_TPM_CORE_SIGNATURE  SIGNATURE_32 ('P', 'T', 'P', 'M')
#define PS4_TPM_CORE_VERSION    1
#define PS4_TPM_NV_SIZE         16384     ///< NV_MEMORY_SIZE of the TPM profile
#define PS4_TPM_HEAP_SIZE       SIZE_8MB  ///< OpenSSL's heap inside the core

typedef struct {
  UINT32    Signature;
  UINT32    Version;

  /**
    Power the TPM on.
    @param Nv        PS4_TPM_NV_SIZE bytes saved from an earlier boot, or NULL
                     for a new TPM (manufactured now: new seeds, new EK).
    @param Seed      32 bytes of boot entropy for the platform entropy source.
    @param TscPerMs  TSC ticks per millisecond.
    @retval 0 ok, else a failure code
  **/
  INT32 (EFIAPI *Init)(
    IN CONST VOID   *Nv,
    IN CONST UINT8  *Seed,
    IN UINT64       TscPerMs
    );

  /**
    Run one TPM command.  Rsp receives at most RspMax bytes.
    @return the response size
  **/
  UINT32 (EFIAPI *Execute)(
    IN  UINT8        Locality,
    IN  CONST UINT8  *Cmd,
    IN  UINT32       CmdSize,
    OUT UINT8        *Rsp,
    IN  UINT32       RspMax
    );

  /**
    The TPM's NV image (PS4_TPM_NV_SIZE bytes) and whether it changed since
    the last call (the flag is cleared).
  **/
  UINT8 * (EFIAPI *Nv)(
    OUT BOOLEAN  *Dirty
    );

  /** Diagnostics: where the core's log lines go (NULL: nowhere). **/
  VOID (EFIAPI *SetLog)(
    IN VOID (EFIAPI *Log)(IN CONST CHAR8 *Msg, IN UINT64 V)
    );

  /**
    Store the RSA EK's certificate in NV 0x01C00002 if it is not there,
    signed with the issuing CA (PKCS#8 DER key, DER certificate).  After
    Startup.  Now: seconds since 1970 for notBefore.
    @retval 0 stored, 1 already there, < 0 failure
  **/
  INT32 (EFIAPI *ProvisionEk)(
    IN CONST UINT8  *CaKey,
    IN UINT32       CaKeyLen,
    IN CONST UINT8  *CaCert,
    IN UINT32       CaCertLen,
    IN UINT64       Now
    );

  /** Platform hierarchy off until the next TPM2_Startup (the last firmware step). **/
  INT32 (EFIAPI *PlatformOff)(
    VOID
    );

  /**
    EK at 0x81010001 and SRK at 0x81000001 if missing (RSA primaries are
    slow: done in the firmware, not while the OS waits).
    @return number of keys made, < 0 failure
  **/
  INT32 (EFIAPI *PersistKeys)(
    VOID
    );
} PS4_TPM_CORE_API;

#define PS4_TPM_CA_KEY_FILE_GUID \
  { 0x7c2e4a1d, 0x5b39, 0x4f60, { 0x9a, 0x17, 0x3e, 0x8d, 0x21, 0xc4, 0x6b, 0x52 } }
#define PS4_TPM_CA_CERT_FILE_GUID \
  { 0x7c2e4a1d, 0x5b39, 0x4f60, { 0x9a, 0x17, 0x3e, 0x8d, 0x21, 0xc4, 0x6b, 0x53 } }

typedef
PS4_TPM_CORE_API *
(EFIAPI *PS4_TPM_CORE_ENTRY)(
  IN VOID   *Heap,
  IN UINTN  HeapSize
  );

#endif
