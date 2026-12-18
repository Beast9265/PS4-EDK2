/** @file
  Replace the Orbis/kexec ACPI tables the payload inherited with the PS4
  platform tables from Ps4Pkg/AcpiTables:

    removed : FACP (legacy PM blocks + SCI that cannot be delivered),
              its DSDT/FACS
    kept    : APIC (8 LAPICs), MCFG (ECAM 0xF8000000), SSDT (PowerNow),
              IVRS (Linux needs the IOMMU: without it no device
              interrupt arrives)
    added   : FADT (hardware-reduced), DSDT, HPET (Windows needs a
              reference timer: a hardware-reduced FADT has no PM timer)
    built   : (loader-ae C, docs/loader/README.md) MADT, MCFG and IVRS
              from the hardware instead of Orbis' / kexec's copies -
              opt-in at build time (genmadt genmcfg genivrs genall);
              IVRS is also built when no IVRS was inherited at all (the
              ps4-uefi payload no longer makes the "PS4KEXEC" one)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/AcpiSystemDescriptionTable.h>
#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/HighPrecisionEventTimerTable.h>
#include <IndustryStandard/SerialPortConsoleRedirectionTable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/PrintLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Guid/GlobalVariable.h>
#include <Guid/EventGroup.h>
#include <Guid/Ps4GpuFw.h>
#ifndef PS4_ACPI_GEN_TEST
#include <Library/Ps4IccLib.h>
#include <Library/Ps4SbLib.h>
#else
#define Ps4SbGetUartBase()  0xD0340000ULL
#define Ps4SbGetHpetBase()  0xD0382000ULL
#endif
#include <Protocol/MpService.h>

#define PS4_HPET_BASE    0xD0382000ULL
#define PS4_IOAPIC_BASE  0xFEC00000ULL   // GNB IOAPIC of the Liverpool root complex
#define PS4_IOAPIC_ID    8               // after the 8 LAPIC ids
#define PS4_IOMMU_BDF    0x0002          // 00:00.2
// Requester ID of the IOAPIC for the IVHD special entry.  Linux keeps
// interrupt remapping only if an IOAPIC is reported as the southbridge one,
// i.e. with RID 00:14.0 (amd_iommu check_ioapic_information(); seen in
// tools/qemu-acpi with 00:00.1: "No southbridge IOAPIC found", remapping
// off).  00:14.0 aliases to 00:14.4, whose table carries the 14.x MSIs.
// The GNB IOAPIC's real RID is not measured on the PS4.
#define PS4_IOAPIC_RID   0x00A0
#define PS4_SB_RID(Fn)   (0xA0 + (Fn))   // 00:14.fn
#define PS4_SB_IRQ_RID   PS4_SB_RID (4)  // 00:14.x MSIs arrive as 00:14.4 (issue #20)

// FILE_GUID of Ps4Pkg/AcpiTables/AcpiTables.inf
STATIC CONST EFI_GUID  mPs4AcpiTablesFile = {
  0x3c8d1f6e, 0x5a2b, 0x4e7c, { 0x9d, 0x0f, 0x8b, 0x6a, 0x4c, 0x2e, 0x1d, 0x93 }
};

STATIC
BOOLEAN
IsDropped (
  IN UINT32  Signature
  )
{
  return (Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) ||
         (Signature == EFI_ACPI_6_5_DIFFERENTIATED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE) ||
         (Signature == EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE) ||
         (Signature == EFI_ACPI_3_0_HIGH_PRECISION_EVENT_TIMER_TABLE_SIGNATURE);
}

/** Set the GNB IOAPIC's own id, mask every redirection entry; pin count. **/
STATIC
UINT32
Ps4IoApicInit (
  VOID
  )
{
  UINT32  Entries;
  UINT32  Pin;

  MmioWrite32 ((UINTN)PS4_IOAPIC_BASE, 0);
  MmioWrite32 ((UINTN)PS4_IOAPIC_BASE + 0x10, (UINT32)PS4_IOAPIC_ID << 24);
  MmioWrite32 ((UINTN)PS4_IOAPIC_BASE, 1);
  Entries = ((MmioRead32 ((UINTN)PS4_IOAPIC_BASE + 0x10) >> 16) & 0xFF) + 1;
  for (Pin = 0; Pin < Entries; Pin++) {
    MmioWrite32 ((UINTN)PS4_IOAPIC_BASE, 0x10 + 2 * Pin);
    MmioWrite32 ((UINTN)PS4_IOAPIC_BASE + 0x10, 0x00010000);
    MmioWrite32 ((UINTN)PS4_IOAPIC_BASE, 0x11 + 2 * Pin);
    MmioWrite32 ((UINTN)PS4_IOAPIC_BASE + 0x10, 0);
  }

  return Entries;
}

STATIC
VOID
AddIoApic (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN EFI_ACPI_SDT_PROTOCOL    *AcpiSdt
  )
{
  EFI_ACPI_SDT_HEADER                 *Hdr;
  EFI_ACPI_TABLE_VERSION              Version;
  UINTN                               Key;
  UINTN                               Index;
  UINT8                               *Madt;
  UINT8                               *P;
  UINT32                              Entries;
  EFI_ACPI_6_5_IO_APIC_STRUCTURE      *Io;
  UINTN                               NewKey;
  EFI_STATUS                          Status;

  for (Index = 0; ; Index++) {
    if (EFI_ERROR (AcpiSdt->GetAcpiTable (Index, &Hdr, &Version, &Key))) {
      return;
    }

    if (Hdr->Signature == EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE) {
      break;
    }
  }

  // already has one?
  for (P = (UINT8 *)Hdr + sizeof (EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER); P + 2 <= (UINT8 *)Hdr + Hdr->Length && P[1] != 0; P += P[1]) {
    if (P[0] == EFI_ACPI_6_5_IO_APIC) {
      return;
    }
  }

  Entries = Ps4IoApicInit ();

  Madt = AllocateZeroPool (Hdr->Length + sizeof (EFI_ACPI_6_5_IO_APIC_STRUCTURE));
  if (Madt == NULL) {
    return;
  }

  CopyMem (Madt, Hdr, Hdr->Length);
  Io                            = (EFI_ACPI_6_5_IO_APIC_STRUCTURE *)(Madt + Hdr->Length);
  Io->Type                      = EFI_ACPI_6_5_IO_APIC;
  Io->Length                    = sizeof (*Io);
  Io->IoApicId                  = PS4_IOAPIC_ID;
  Io->IoApicAddress             = (UINT32)PS4_IOAPIC_BASE;
  Io->GlobalSystemInterruptBase = 0;
  ((EFI_ACPI_SDT_HEADER *)Madt)->Length += sizeof (*Io);
  // as PSWloader's Windows MADT: PCAT_COMPAT (no 8259s answer here, both
  // Linux and Windows cope)
  ((EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER *)Madt)->Flags |= EFI_ACPI_6_5_PCAT_COMPAT;

  AcpiTable->UninstallAcpiTable (AcpiTable, Key);
  Status = AcpiTable->InstallAcpiTable (AcpiTable, Madt, ((EFI_ACPI_SDT_HEADER *)Madt)->Length, &NewKey);
  DEBUG ((DEBUG_INFO, "PS4 ACPI: MADT + IOAPIC %lx (%d pins, id %d): %r\n", PS4_IOAPIC_BASE, Entries, PS4_IOAPIC_ID, Status));
  FreePool (Madt);
}


//
// AMD extended APIC interrupt-enable filter (APIC+0x400 EFEAT bit0 IerCap,
// +0x410 ECTRL bit0 IerEn, IER0-7 at +0x480 step 0x10). With the filter on,
// vectors whose IER bit is clear are silently dropped (PSWloader found Orbis'
// sibling on PS5 leaves it on; Windows then never sees its clock interrupt).
//
typedef struct {
  UINT32    Efeat, Ectrl, Ier[8];
} PS4_EXTAPIC_REC;

STATIC PS4_EXTAPIC_REC  mExtApic[8];
STATIC BOOLEAN          mExtApicOpen;

STATIC
VOID
EFIAPI
Ps4ExtApicWorker (
  IN VOID  *Context
  )
{
  EFI_MP_SERVICES_PROTOCOL  *Mp;
  UINTN                     Cpu;
  UINTN                     Base;
  UINTN                     I;
  PS4_EXTAPIC_REC           *R;

  Mp  = Context;
  Cpu = 0;
  if (Mp != NULL) {
    Mp->WhoAmI (Mp, &Cpu);
  }

  if (Cpu >= ARRAY_SIZE (mExtApic)) {
    return;
  }

  R     = &mExtApic[Cpu];
  Base  = (UINTN)(AsmReadMsr64 (0x1B) & 0xFFFFF000ULL);
  R->Efeat = MmioRead32 (Base + 0x400);
  R->Ectrl = MmioRead32 (Base + 0x410);
  for (I = 0; I < 8; I++) {
    R->Ier[I] = MmioRead32 (Base + 0x480 + 0x10 * I);
  }

  if (mExtApicOpen && ((R->Efeat & BIT0) != 0)) {
    for (I = 0; I < 8; I++) {
      MmioWrite32 (Base + 0x480 + 0x10 * I, 0xFFFFFFFF);
    }
  }
}

STATIC
VOID
Ps4ExtApic (
  IN BOOLEAN  Open
  )
{
  EFI_MP_SERVICES_PROTOCOL  *Mp;
  UINTN                     Base;
  UINTN                     I;

  mExtApicOpen = Open;
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp))) {
    Mp = NULL;
  }

  Ps4ExtApicWorker (Mp);
  if (Mp != NULL) {
    Mp->StartupAllAPs (Mp, Ps4ExtApicWorker, FALSE, NULL, 2000000, Mp, NULL);
  }

  for (I = 0; I < ARRAY_SIZE (mExtApic); I++) {
    DEBUG ((
      DEBUG_INFO,
      "PS4 EXTAPIC cpu%d efeat %08x ectrl %08x ier %08x %08x %08x %08x %08x %08x %08x %08x%a\n",
      I, mExtApic[I].Efeat, mExtApic[I].Ectrl,
      mExtApic[I].Ier[0], mExtApic[I].Ier[1], mExtApic[I].Ier[2], mExtApic[I].Ier[3],
      mExtApic[I].Ier[4], mExtApic[I].Ier[5], mExtApic[I].Ier[6], mExtApic[I].Ier[7],
      Open ? " -> opened" : ""
      ));
  }

  {
    UINT32  A, B, C, D, Max;

    AsmCpuid (1, &A, &B, &C, &D);
    DEBUG ((DEBUG_INFO, "PS4 CPUID 1: eax %08x ecx %08x edx %08x (hypervisor bit %d)\n", A, C, D, (C >> 31) & 1));
    AsmCpuid (0x80000000, &Max, NULL, NULL, NULL);
    if (Max >= 0x80000007) {
      AsmCpuid (0x80000007, &A, &B, &C, &D);
      DEBUG ((DEBUG_INFO, "PS4 CPUID 80000007: edx %08x (invariant TSC %d)\n", D, (D >> 8) & 1));
    }
    AsmCpuid (0x40000000, &A, &B, &C, &D);
    DEBUG ((DEBUG_INFO, "PS4 CPUID 40000000: %08x %08x %08x %08x\n", A, B, C, D));
  }

  Base = (UINTN)(AsmReadMsr64 (0x1B) & 0xFFFFF000ULL);
  DEBUG ((DEBUG_INFO, "PS4 EXTAPIC bsp after: ier6 %08x\n", MmioRead32 (Base + 0x480 + 0x60)));
}

//
// ---- MADT / MCFG / IVRS built from the hardware (loader-ae C) -------------
//
// Issue #20: the inherited tables are Orbis' MADT (no IOAPIC) and MCFG, plus
// the kexec loader's IVRS (IVHD 00:14.0-14.7 only, no IOAPIC special entry,
// no 00:14.x -> 00:14.4 alias, EFR 0).  These builders take the facts from
// the CPU / IOMMU / IOAPIC instead.  The tables are installed through the
// ACPI table protocol like the ones they replace, so Ps4HvDxe's later edits
// at ExitBootServices (onecpu, hv.iocore hiding APIC 7, MCFG and IVRS hidden
// from Windows) apply to them unchanged.
//

#pragma pack(1)
typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER    Header;
  UINT64                         Reserved;
  UINT64                         Base;
  UINT16                         Segment;
  UINT8                          StartBus;
  UINT8                          EndBus;
  UINT32                         Reserved2;
} PS4_MCFG;
#pragma pack()

STATIC
VOID
Ps4InitHeader (
  OUT EFI_ACPI_DESCRIPTION_HEADER  *Hdr,
  IN  UINT32                       Signature,
  IN  UINT32                       Length,
  IN  UINT8                        Revision,
  IN  CONST CHAR8                  *TableId
  )
{
  Hdr->Signature = Signature;
  Hdr->Length    = Length;
  Hdr->Revision  = Revision;
  CopyMem (Hdr->OemId, "PS4EFI", 6);
  CopyMem (&Hdr->OemTableId, TableId, 8);
  Hdr->OemRevision     = 1;
  Hdr->CreatorId       = SIGNATURE_32 ('P', 'S', '4', 'U');
  Hdr->CreatorRevision = 1;
}

/** Uninstall every table with Signature, then install Table (if any). **/
STATIC
EFI_STATUS
Ps4ReplaceTable (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN EFI_ACPI_SDT_PROTOCOL    *AcpiSdt,
  IN UINT32                   Signature,
  IN VOID                     *Table
  )
{
  EFI_ACPI_SDT_HEADER     *Hdr;
  EFI_ACPI_TABLE_VERSION  Version;
  UINTN                   Key;
  UINTN                   Index;
  UINTN                   NewKey;

  for (Index = 0; !EFI_ERROR (AcpiSdt->GetAcpiTable (Index, &Hdr, &Version, &Key)); ) {
    if (Hdr->Signature == Signature) {
      AcpiTable->UninstallAcpiTable (AcpiTable, Key);
      continue;
    }

    Index++;
  }

  if (Table == NULL) {
    return EFI_SUCCESS;
  }

  return AcpiTable->InstallAcpiTable (AcpiTable, Table, ((EFI_ACPI_DESCRIPTION_HEADER *)Table)->Length, &NewKey);
}

STATIC
EFI_ACPI_SDT_HEADER *
Ps4FindTable (
  IN EFI_ACPI_SDT_PROTOCOL  *AcpiSdt,
  IN UINT32                 Signature
  )
{
  EFI_ACPI_SDT_HEADER     *Hdr;
  EFI_ACPI_TABLE_VERSION  Version;
  UINTN                   Key;
  UINTN                   Index;

  for (Index = 0; !EFI_ERROR (AcpiSdt->GetAcpiTable (Index, &Hdr, &Version, &Key)); Index++) {
    if (Hdr->Signature == Signature) {
      return Hdr;
    }
  }

  return NULL;
}

/**
  MADT: one Processor Local APIC entry per CPU that MP services reports
  (APIC ids in ascending order, ACPI UID = position), the GNB IOAPIC with
  GSI base 0 and PCAT_COMPAT, exactly the shape AddIoApic produced from
  Orbis' table - but from the CPUs that are really there.
**/
STATIC
VOID
Ps4BuildMadt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN EFI_ACPI_SDT_PROTOCOL    *AcpiSdt
  )
{
  EFI_MP_SERVICES_PROTOCOL                             *Mp;
  EFI_PROCESSOR_INFORMATION                            Info;
  UINTN                                                Cpus, Enabled, I, J;
  UINT32                                               Ids[16];
  UINTN                                                N;
  UINT8                                                *Madt;
  UINT32                                               Len;
  EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER  *Hdr;
  EFI_ACPI_6_5_PROCESSOR_LOCAL_APIC_STRUCTURE          *L;
  EFI_ACPI_6_5_IO_APIC_STRUCTURE                       *Io;
  UINT32                                               Pins;
  EFI_STATUS                                           Status;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp)) ||
      EFI_ERROR (Mp->GetNumberOfProcessors (Mp, &Cpus, &Enabled)))
  {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen MADT: no MP services, keeping the inherited MADT\n"));
    AddIoApic (AcpiTable, AcpiSdt);
    return;
  }

  N = 0;
  for (I = 0; I < Cpus && N < ARRAY_SIZE (Ids); I++) {
    if (EFI_ERROR (Mp->GetProcessorInfo (Mp, I, &Info)) || ((Info.StatusFlag & PROCESSOR_HEALTH_STATUS_BIT) == 0)) {
      continue;
    }

    Ids[N++] = (UINT32)Info.ProcessorId;
  }

  for (I = 1; I < N; I++) {
    for (J = I; J > 0 && Ids[J - 1] > Ids[J]; J--) {
      UINT32  T = Ids[J];
      Ids[J]     = Ids[J - 1];
      Ids[J - 1] = T;
    }
  }

  if ((N == 0) || (Ids[N - 1] > 0xFE)) {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen MADT: %d CPUs / bad APIC id, keeping the inherited MADT\n", N));
    AddIoApic (AcpiTable, AcpiSdt);
    return;
  }

  Len  = sizeof (*Hdr) + (UINT32)N * sizeof (*L) + sizeof (*Io);
  Madt = AllocateZeroPool (Len);
  if (Madt == NULL) {
    return;
  }

  Hdr = (VOID *)Madt;
  Ps4InitHeader (&Hdr->Header, EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE, Len, 3, "PS4MADT ");
  Hdr->LocalApicAddress = (UINT32)(AsmReadMsr64 (0x1B) & 0xFFFFF000ULL);
  Hdr->Flags            = EFI_ACPI_6_5_PCAT_COMPAT;
  L                     = (VOID *)(Hdr + 1);
  for (I = 0; I < N; I++, L++) {
    L->Type            = EFI_ACPI_6_5_PROCESSOR_LOCAL_APIC;
    L->Length          = sizeof (*L);
    L->AcpiProcessorUid = (UINT8)I;
    L->ApicId          = (UINT8)Ids[I];
    L->Flags           = EFI_ACPI_6_5_LOCAL_APIC_ENABLED;
  }

  Pins                          = Ps4IoApicInit ();
  Io                            = (VOID *)L;
  Io->Type                      = EFI_ACPI_6_5_IO_APIC;
  Io->Length                    = sizeof (*Io);
  Io->IoApicId                  = PS4_IOAPIC_ID;
  Io->IoApicAddress             = (UINT32)PS4_IOAPIC_BASE;
  Io->GlobalSystemInterruptBase = 0;

  Status = Ps4ReplaceTable (AcpiTable, AcpiSdt, EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE, Madt);
  DEBUG ((DEBUG_INFO, "PS4 ACPI: gen MADT: %d LAPICs (ids %d..%d), IOAPIC %lx id %d %d pins: %r\n",
    N, Ids[0], Ids[N - 1], PS4_IOAPIC_BASE, PS4_IOAPIC_ID, Pins, Status));
  FreePool (Madt);
}

/**
  MCFG from the CPU's MMIO configuration base MSR (C001_0058: bit 0 enable,
  [5:2] log2 bus count, [47:20] base).  If the MSR is off / unavailable the
  inherited table is left alone.
**/
STATIC
VOID
Ps4BuildMcfg (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN EFI_ACPI_SDT_PROTOCOL    *AcpiSdt
  )
{
  UINT32               Ebx, Ecx, Edx, Eax;
  UINT64               Msr;
  UINT64               Base;
  UINT32               Buses;
  PS4_MCFG             Mcfg;
  EFI_ACPI_SDT_HEADER  *Old;
  EFI_STATUS           Status;

  AsmCpuid (0, &Eax, &Ebx, &Ecx, &Edx);
  if ((Ebx != SIGNATURE_32 ('A', 'u', 't', 'h')) || (Edx != SIGNATURE_32 ('e', 'n', 't', 'i')) ||
      (Ecx != SIGNATURE_32 ('c', 'A', 'M', 'D')))
  {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen MCFG: not an AMD CPU, keeping the inherited MCFG\n"));
    return;
  }

  AsmCpuid (1, &Eax, NULL, NULL, NULL);
  if (((Eax >> 8) & 0xF) + (((Eax >> 8) & 0xF) == 0xF ? ((Eax >> 20) & 0xFF) : 0) < 0x10) {
    return;
  }

  Msr   = AsmReadMsr64 (0xC0010058);
  Base  = Msr & 0x0000FFFFFFF00000ULL;
  Buses = 1u << ((Msr >> 2) & 0xF);
  Old   = Ps4FindTable (AcpiSdt, SIGNATURE_32 ('M', 'C', 'F', 'G'));
  if (Old != NULL) {
    DEBUG ((DEBUG_INFO, "PS4 ACPI: inherited MCFG: base %lx bus %d-%d\n",
      ((PS4_MCFG *)Old)->Base, ((PS4_MCFG *)Old)->StartBus, ((PS4_MCFG *)Old)->EndBus));
  }

  if (((Msr & BIT0) == 0) || (Base == 0) || (Buses > 256)) {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen MCFG: MSR C0010058 = %lx (off), keeping the inherited MCFG\n", Msr));
    return;
  }

  ZeroMem (&Mcfg, sizeof (Mcfg));
  Ps4InitHeader (&Mcfg.Header, SIGNATURE_32 ('M', 'C', 'F', 'G'), sizeof (Mcfg), 1, "PS4MCFG ");
  Mcfg.Base     = Base;
  Mcfg.Segment  = 0;
  Mcfg.StartBus = 0;
  Mcfg.EndBus   = (UINT8)(Buses - 1);
  Status        = Ps4ReplaceTable (AcpiTable, AcpiSdt, SIGNATURE_32 ('M', 'C', 'F', 'G'), &Mcfg);
  DEBUG ((DEBUG_INFO, "PS4 ACPI: gen MCFG: MSR %lx -> ECAM %lx bus 0-%d: %r\n", Msr, Base, Buses - 1, Status));
}

STATIC
UINT32
Ps4Cfg (
  IN UINT16  Bdf,
  IN UINT8   Reg
  )
{
  IoWrite32 (0xCF8, 0x80000000u | ((UINT32)Bdf << 8) | (Reg & 0xFC));
  return IoRead32 (0xCFC);
}

/**
  IVRS from the IOMMU at 00:00.2: IVinfo and IOMMU info from its capability
  block, EFR from MMIO+0x30, an IVHD type 10h and 11h with the same device
  entries:
    00:14.0 SysMgt 11b, 00:14.1-14.7 (the PS4 kexec layout)
    alias 00:14.0-14.7 -> 00:14.4: the southbridge's MSIs carry 14.4's RID
    IOAPIC special entry (handle PS4_IOAPIC_ID, RID PS4_IOAPIC_RID)
  NoAlias drops the alias (plain select/range entries as kexec had).
**/
STATIC
VOID
Ps4BuildIvrs (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN EFI_ACPI_SDT_PROTOCOL    *AcpiSdt,
  IN BOOLEAN                  NoAlias
  )
{
  UINT8       Cap;
  UINT32      Hdr0, BaseLo, BaseHi, Misc0;
  UINT64      Base, Efr;
  UINT8       Dev[64];
  UINT32      DevLen;
  UINT8       *Ivrs, *P;
  UINT32      Len;
  UINTN       Pass;
  EFI_STATUS  Status;

  UINT16      Bdf = PS4_IOMMU_BDF;

 #ifdef PS4_ACPI_GEN_TEST
  // QEMU's amd-iommu is not at 00:00.2: take the first IOMMU-class function
  for (UINT16 D = 0; D < 0x100; D++) {
    if (((Ps4Cfg (D, 0) & 0xFFFF) == 0x1022) && ((Ps4Cfg (D, 8) >> 8) == 0x080600)) {
      Bdf = D;
      break;
    }
  }
 #endif

  if ((Ps4Cfg (Bdf, 0) & 0xFFFF) != 0x1022) {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen IVRS: no AMD IOMMU at 00:00.2 (%08x)\n", Ps4Cfg (Bdf, 0)));
    return;
  }

  for (Cap = (UINT8)Ps4Cfg (Bdf, 0x34); Cap != 0; Cap = (UINT8)(Ps4Cfg (Bdf, Cap) >> 8)) {
    if ((Ps4Cfg (Bdf, Cap) & 0xFF) == 0x0F) {
      break;
    }
  }

  if (Cap == 0) {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen IVRS: no IOMMU capability on 00:00.2\n"));
    return;
  }

  Hdr0   = Ps4Cfg (Bdf, Cap);
  BaseLo = Ps4Cfg (Bdf, Cap + 4);
  BaseHi = Ps4Cfg (Bdf, Cap + 8);
  Misc0  = Ps4Cfg (Bdf, Cap + 0x10);
  Base   = LShiftU64 (BaseHi, 32) | (BaseLo & 0xFFFFC000u);
  if (Base == 0) {
    DEBUG ((DEBUG_WARN, "PS4 ACPI: gen IVRS: IOMMU base not programmed\n"));
    return;
  }

  Efr = ((Hdr0 >> 27) & 1) ? MmioRead64 ((UINTN)Base + 0x30) : 0;   // CapExt: EFR present
  DEBUG ((DEBUG_INFO, "PS4 ACPI: IOMMU cap %02x hdr %08x base %lx misc0 %08x efr %lx\n", Cap, Hdr0, Base, Misc0, Efr));

  // device entries (shared by both IVHDs)
  P = Dev;
  if (NoAlias) {
    *P++ = 0x02; *P++ = (UINT8)PS4_SB_RID (0); *P++ = 0; *P++ = 0x30;          // select, SysMgt 11b
    *P++ = 0x03; *P++ = (UINT8)PS4_SB_RID (1); *P++ = 0; *P++ = 0x00;          // start of range
    *P++ = 0x04; *P++ = (UINT8)PS4_SB_RID (7); *P++ = 0; *P++ = 0x00;          // end of range
  } else {
    *P++ = 0x42; *P++ = (UINT8)PS4_SB_RID (0); *P++ = 0; *P++ = 0x30;          // alias select
    *P++ = 0;    *P++ = (UINT8)PS4_SB_IRQ_RID; *P++ = 0; *P++ = 0;
    *P++ = 0x43; *P++ = (UINT8)PS4_SB_RID (1); *P++ = 0; *P++ = 0x00;          // alias start of range
    *P++ = 0;    *P++ = (UINT8)PS4_SB_IRQ_RID; *P++ = 0; *P++ = 0;
    *P++ = 0x04; *P++ = (UINT8)PS4_SB_RID (7); *P++ = 0; *P++ = 0x00;          // end of range
  }

  *P++ = 0x48; *P++ = 0; *P++ = 0; *P++ = 0xD7;                                // special: INIT/EINT/NMI/LINT0/LINT1 pass
  *P++ = PS4_IOAPIC_ID; *P++ = (UINT8)PS4_IOAPIC_RID; *P++ = (UINT8)(PS4_IOAPIC_RID >> 8); *P++ = 0x01;   // IOAPIC
  DevLen = (UINT32)(P - Dev);

  Len  = 48 + (24 + DevLen) + (40 + DevLen);
  Ivrs = AllocateZeroPool (Len);
  if (Ivrs == NULL) {
    return;
  }

  Ps4InitHeader ((VOID *)Ivrs, SIGNATURE_32 ('I', 'V', 'R', 'S'), Len, 2, "PS4IVRS ");
  // IVinfo: GVA/PA/VA size and HtAtsResv as the capability reports, EFRSup
  *(UINT32 *)(Ivrs + 36) = (Misc0 & 0x007FFFE0u) | (Efr != 0 ? BIT0 : 0);
  P = Ivrs + 48;
  for (Pass = 0; Pass < 2; Pass++) {
    UINT32  HLen = (Pass == 0 ? 24 : 40);

    P[0]                   = Pass == 0 ? 0x10 : 0x11;
    P[1]                   = 0x28;                        // Coherent, Isoc (as kexec / Linux run it)
    *(UINT16 *)(P + 2)     = (UINT16)(HLen + DevLen);
    *(UINT16 *)(P + 4)     = Bdf;
    *(UINT16 *)(P + 6)     = Cap;
    *(UINT64 *)(P + 8)     = Base;
    *(UINT16 *)(P + 16)    = 0;                           // segment
    *(UINT16 *)(P + 18)    = (UINT16)(Misc0 & 0x1F);      // MSI number
    if (Pass == 0) {
      *(UINT32 *)(P + 20) = 0x80048020u;                  // feature reporting as kexec (HATS, PN*, IASup)
    } else {
      *(UINT32 *)(P + 20) = 0;                            // IOMMU attributes
      *(UINT64 *)(P + 24) = Efr;
    }

    CopyMem (P + HLen, Dev, DevLen);
    P += HLen + DevLen;
  }

  Status = Ps4ReplaceTable (AcpiTable, AcpiSdt, SIGNATURE_32 ('I', 'V', 'R', 'S'), Ivrs);
  DEBUG ((DEBUG_INFO, "PS4 ACPI: gen IVRS: IVHD 10h+11h base %lx efr %lx alias %a ioapic rid %04x: %r\n",
    Base, Efr, NoAlias ? "off" : "14.x->14.4", PS4_IOAPIC_RID, Status));
  FreePool (Ivrs);
}

/**
  Table edits applied at ReadyToBoot (see PROF_DEFAULT below; a
  no file overrides them).
**/
#define PROF_IOAPIC    BIT0
#define PROF_NO_IVRS   BIT1
#define PROF_NO_HPET   BIT2
#define PROF_NO_SSDT   BIT3
#define PROF_GEN_MADT  BIT4        // MADT from MP services + IOAPIC (replaces PROF_IOAPIC's edit)
#define PROF_GEN_MCFG  BIT5        // MCFG from MSR C001_0058
#define PROF_GEN_IVRS  BIT6        // IVRS from the IOMMU at 00:00.2
#define PROF_IVRS_NOALIAS BIT7     // generated IVRS without the 14.x -> 14.4 alias
//
// One table set for every OS (issue #2): Orbis' tables plus the GNB IOAPIC
// (Windows' HAL wants one; Linux is fine with it), IVRS kept (the PS4
// kernel routes Aeolia MSIs through AMD-Vi interrupt remapping - without
// it ICC times out), HPET (Belize's has no legacy replacement or routes)
// and SSDT (6 PowerNow states, only P0/P1 usable) dropped.
//
#define PROF_DEFAULT   (PROF_IOAPIC | PROF_NO_HPET | PROF_NO_SSDT)

STATIC
VOID
Ps4ApplyProfile (
  IN UINT32  Mask
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  EFI_ACPI_SDT_PROTOCOL    *AcpiSdt;
  EFI_ACPI_SDT_HEADER      *Hdr;
  EFI_ACPI_TABLE_VERSION   Version;
  UINTN                    Key;
  UINTN                    Index;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable)) ||
      EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&AcpiSdt)))
  {
    return;
  }

  DEBUG ((DEBUG_INFO, "PS4 ACPI: profile %x (ioapic %d drop ivrs %d hpet %d ssdt %d gen madt %d mcfg %d ivrs %d)\n", Mask,
    (Mask & PROF_IOAPIC) != 0, (Mask & PROF_NO_IVRS) != 0, (Mask & PROF_NO_HPET) != 0, (Mask & PROF_NO_SSDT) != 0,
    (Mask & PROF_GEN_MADT) != 0, (Mask & PROF_GEN_MCFG) != 0, (Mask & PROF_GEN_IVRS) != 0));
  if (Mask & PROF_GEN_MADT) {
    Ps4BuildMadt (AcpiTable, AcpiSdt);
  } else if (Mask & PROF_IOAPIC) {
    AddIoApic (AcpiTable, AcpiSdt);
  }

  if (Mask & PROF_GEN_MCFG) {
    Ps4BuildMcfg (AcpiTable, AcpiSdt);
  }

  // The ps4-uefi payload hands over no IVRS: build one, or Linux gets no
  // interrupt remapping (and no 00:14.x interrupts) at all.
  if (((Mask & PROF_NO_IVRS) == 0) &&
      (((Mask & PROF_GEN_IVRS) != 0) || (Ps4FindTable (AcpiSdt, SIGNATURE_32 ('I', 'V', 'R', 'S')) == NULL)))
  {
    if ((Mask & PROF_GEN_IVRS) == 0) {
      DEBUG ((DEBUG_INFO, "PS4 ACPI: no inherited IVRS, building one\n"));
    }

    Ps4BuildIvrs (AcpiTable, AcpiSdt, (Mask & PROF_IVRS_NOALIAS) != 0);
  }

  for (Index = 0; !EFI_ERROR (AcpiSdt->GetAcpiTable (Index, &Hdr, &Version, &Key)); ) {
    if (((Mask & PROF_NO_IVRS) && (Hdr->Signature == SIGNATURE_32 ('I', 'V', 'R', 'S'))) ||
        ((Mask & PROF_NO_HPET) && (Hdr->Signature == EFI_ACPI_3_0_HIGH_PRECISION_EVENT_TIMER_TABLE_SIGNATURE)) ||
        ((Mask & PROF_NO_SSDT) && (Hdr->Signature == EFI_ACPI_6_5_SECONDARY_SYSTEM_DESCRIPTION_TABLE_SIGNATURE)))
    {
      UINT32  Sig = Hdr->Signature;
      EFI_STATUS  St = AcpiTable->UninstallAcpiTable (AcpiTable, Key);
      DEBUG ((DEBUG_INFO, "PS4 ACPI: profile: drop %-4.4a: %r\n", (CHAR8 *)&Sig, St));
      if (EFI_ERROR (St)) {
        Index++;  // failed removal leaves the table in the list; do not spin forever
      }
      continue;   // on success the list shifted, same index again
    }

    Index++;
  }
}

STATIC
VOID
EFIAPI
Ps4AcpiReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT32  Mask;

  gBS->CloseEvent (Event);
  Ps4ExtApic (FALSE);
  Mask = PROF_DEFAULT;
  Ps4ApplyProfile (Mask);
#ifndef PS4_ACPI_GEN_TEST
  // The Baikal early-boot LED transaction has already caused faults on this
  // console. The handoff indicator is optional; do not repeat it here.
  if (!Ps4SbIsBaikal ()) {
    Ps4IccSetLed (0x00, 0xFF, 0x00);   // solid white: handing over to OS
  }
#endif
}

STATIC VOID
Ps4InstallGpuFwTable (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  EFI_GUID                     FwGuid = PS4_GPU_FW_HOB_GUID;
  EFI_HOB_GUID_TYPE            *Hob;
  CONST PS4_GPU_FW_HOB         *FwHob;
  CONST PS4_GPU_FW_STORE       *Store;
  EFI_ACPI_DESCRIPTION_HEADER  *Hdr;
  UINTN                        TableLen;
  UINTN                        NewKey;
  UINT32                       Index;
  EFI_STATUS                   Status;

  Hob = GetFirstGuidHob (&FwGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (PS4_GPU_FW_HOB))) {
    DEBUG ((DEBUG_INFO, "PS4 ACPI: no GPU firmware HOB\n"));
    return;
  }

  FwHob = (CONST PS4_GPU_FW_HOB *)GET_GUID_HOB_DATA (Hob);
  if ((FwHob->StorePhys == 0) ||
      (FwHob->TotalBytes < sizeof (PS4_GPU_FW_STORE)) ||
      (FwHob->TotalBytes > PS4_GPU_FW_MAX_TOTAL))
  {
    DEBUG ((DEBUG_ERROR, "PS4 ACPI: invalid GPU firmware HOB (%lx, %u)\n", FwHob->StorePhys, FwHob->TotalBytes));
    return;
  }

  Store = (CONST PS4_GPU_FW_STORE *)(UINTN)FwHob->StorePhys;
  if ((Store->Magic != PS4_GPU_FW_MAGIC) ||
      (Store->Version != PS4_GPU_FW_VERSION) ||
      (Store->TotalBytes != FwHob->TotalBytes))
  {
    DEBUG ((DEBUG_ERROR, "PS4 ACPI: invalid GPU firmware store header\n"));
    return;
  }

  for (Index = 0; Index < PS4_GPU_FW_COUNT; Index++) {
    UINT32  Off  = Store->Entries[Index].Offset;
    UINT32  Size = Store->Entries[Index].Size;
    if ((Size == 0) || (Off < sizeof (PS4_GPU_FW_STORE)) || (Off > Store->TotalBytes) || (Size > Store->TotalBytes - Off)) {
      DEBUG ((DEBUG_ERROR, "PS4 ACPI: invalid GPU firmware entry %u\n", Index));
      return;
    }
  }

  TableLen = sizeof (EFI_ACPI_DESCRIPTION_HEADER) + Store->TotalBytes;
  Hdr      = AllocateZeroPool (TableLen);
  if (Hdr == NULL) {
    DEBUG ((DEBUG_ERROR, "PS4 ACPI: out of memory for PS4F table\n"));
    return;
  }

  Hdr->Signature       = PS4_GPU_FW_ACPI_SIG;
  Hdr->Length          = (UINT32)TableLen;
  Hdr->Revision        = 1;
  CopyMem (Hdr->OemId, "PS4UEF", 6);
  Hdr->OemTableId      = PS4_GPU_FW_MAGIC;
  Hdr->OemRevision     = 1;
  Hdr->CreatorId       = SIGNATURE_32 ('P', 'S', '4', ' ');
  Hdr->CreatorRevision = 1;
  CopyMem ((UINT8 *)Hdr + sizeof (EFI_ACPI_DESCRIPTION_HEADER), Store, Store->TotalBytes);

  Status = AcpiTable->InstallAcpiTable (AcpiTable, Hdr, TableLen, &NewKey);
  DEBUG ((DEBUG_INFO, "PS4 ACPI: install PS4F len %u: %r\n", (UINT32)TableLen, Status));
  FreePool (Hdr);
}

EFI_STATUS
EFIAPI
Ps4AcpiDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  EFI_ACPI_SDT_PROTOCOL    *AcpiSdt;
  EFI_ACPI_SDT_HEADER      *Hdr;
  EFI_ACPI_TABLE_VERSION   Version;
  UINTN                    Key;
  UINTN                    Keys[16];
  UINTN                    NumKeys;
  UINTN                    Index;
  EFI_STATUS               Status;
  VOID                     *Table;
  UINTN                    Size;
  UINTN                    NewKey;

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  if (EFI_ERROR (Status)) {
    return Status;
  }

 #ifdef PS4_ACPI_GEN_TEST
  // tools/qemu-acpi: only the table builders, on OVMF's tables, right away
  Ps4ApplyProfile (PS4_ACPI_GEN_TEST);
  return EFI_SUCCESS;
 #endif

  Ps4IccSetLed (0xFF, 0x00, 0x00);   // solid blue: UEFI DXE / Setup active

  Status = gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&AcpiSdt);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 0. Orbis' MADT lists no IOAPIC; Ps4ApplyProfile adds the GNB one at
  //    ReadyToBoot.

  // 1. drop the inherited tables we replace
  NumKeys = 0;
  for (Index = 0; ; Index++) {
    Status = AcpiSdt->GetAcpiTable (Index, &Hdr, &Version, &Key);
    if (EFI_ERROR (Status)) {
      break;
    }

    DEBUG ((DEBUG_INFO, "PS4 ACPI: found %-4.4a len %d%a\n", (CHAR8 *)&Hdr->Signature, Hdr->Length, IsDropped (Hdr->Signature) ? " -> drop" : ""));
    if (IsDropped (Hdr->Signature) && (NumKeys < ARRAY_SIZE (Keys))) {
      Keys[NumKeys++] = Key;
    }
  }

  for (Index = 0; Index < NumKeys; Index++) {
    Status = AcpiTable->UninstallAcpiTable (AcpiTable, Keys[Index]);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "PS4 ACPI: uninstall key %lx: %r\n", (UINT64)Keys[Index], Status));
    }
  }

  // 2. install ours (DSDT before FADT so AcpiTableDxe links them)
  for (Index = 0; ; Index++) {
    Status = GetSectionFromFv (&mPs4AcpiTablesFile, EFI_SECTION_RAW, Index, &Table, &Size);
    if (EFI_ERROR (Status)) {
      break;
    }

    Hdr = (EFI_ACPI_SDT_HEADER *)Table;
    if (Hdr->Signature == EFI_ACPI_5_0_SERIAL_PORT_CONSOLE_REDIRECTION_TABLE_SIGNATURE) {
      EFI_ACPI_SERIAL_PORT_CONSOLE_REDIRECTION_TABLE  *Spcr;

      Spcr                      = (EFI_ACPI_SERIAL_PORT_CONSOLE_REDIRECTION_TABLE *)Table;
      Spcr->BaseAddress.Address = Ps4SbGetUartBase ();
      DEBUG ((DEBUG_INFO, "PS4 ACPI: SPCR UART base %lx\n", Spcr->BaseAddress.Address));
    }

    if (Hdr->Signature == EFI_ACPI_3_0_HIGH_PRECISION_EVENT_TIMER_TABLE_SIGNATURE) {
      EFI_ACPI_HIGH_PRECISION_EVENT_TIMER_TABLE_HEADER  *Hpet;
      UINT64                                            HpetBase;

      HpetBase                               = Ps4SbGetHpetBase ();
      Hpet                                   = (EFI_ACPI_HIGH_PRECISION_EVENT_TIMER_TABLE_HEADER *)Table;
      Hpet->BaseAddressLower32Bit.Address    = HpetBase;
      Hpet->EventTimerBlockId                = MmioRead32 ((UINTN)HpetBase);   // GCAP_ID low dword
      DEBUG ((DEBUG_INFO, "PS4 ACPI: HPET base %lx GCAP_ID %08x period %d fs\n", HpetBase, Hpet->EventTimerBlockId, MmioRead32 ((UINTN)HpetBase + 4)));
      {
        // timer capabilities: can a comparator interrupt reach the CPU?
        // Tn_CONFIG[63:32] = IOAPIC route mask, bit 15 = FSB (MSI) delivery,
        // bit 4 = periodic capable, bit 5 = 64-bit
        UINTN   B = (UINTN)HpetBase;
        UINT32  N = ((MmioRead32 (B) >> 8) & 0x1F) + 1;
        UINT32  T;
        UINT64  C0, C1;

        C0 = MmioRead64 (B + 0xF0);
        MicroSecondDelay (1000);
        C1 = MmioRead64 (B + 0xF0);
        DEBUG ((DEBUG_INFO, "PS4 HPET: gen_conf %lx int_status %lx counter %lx -> %lx (+%ld in 1 ms)\n",
          MmioRead64 (B + 0x10), MmioRead64 (B + 0x20), C0, C1, C1 - C0));
        for (T = 0; T < N; T++) {
          UINT64  Cfg = MmioRead64 (B + 0x100 + 0x20 * T);

          DEBUG ((DEBUG_INFO, "PS4 HPET: timer %d config %08x route_cap %08x (fsb %d periodic %d 64bit %d) cmp %lx fsb %lx\n",
            T, (UINT32)Cfg, (UINT32)(Cfg >> 32), (UINT32)(Cfg >> 15) & 1, (UINT32)(Cfg >> 4) & 1, (UINT32)(Cfg >> 5) & 1,
            MmioRead64 (B + 0x108 + 0x20 * T), MmioRead64 (B + 0x110 + 0x20 * T)));
        }
      }
    }

    Status = AcpiTable->InstallAcpiTable (AcpiTable, Table, Hdr->Length, &NewKey);
    DEBUG ((DEBUG_INFO, "PS4 ACPI: install %-4.4a len %d: %r\n", (CHAR8 *)&Hdr->Signature, Hdr->Length, Status));
    FreePool (Table);
  }

  Ps4InstallGpuFwTable (AcpiTable);

  {
    EFI_EVENT  Ev;

    gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, Ps4AcpiReadyToBoot, NULL, &gEfiEventReadyToBootGuid, &Ev);
  }

  return EFI_SUCCESS;
}
