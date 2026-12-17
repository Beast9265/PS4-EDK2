/** @file
  ATOM command-table helpers for the PS4 display path (DCE 8 / Liverpool,
  DIG0 + UNIPHY link A in DP mode feeding the MN864729 bridge).

  Argument setup follows the Linux amdgpu atombios_{crtc,encoders,dp}.c
  code (MIT licensed, Copyright Advanced Micro Devices, Inc. / Red Hat
  Inc.), reduced to the table revisions this VBIOS (113-Starsha2-018)
  implements: UNIPHYTransmitterControl v1.5, DIGxEncoderControl v1.4,
  SetPixelClock v1.6, SetCRTC_UsingDTDTiming, EnableCRTC v1.1,
  BlankCRTC v1.1, EnableDispPowerGating v2.1, SelectCRTC_Source v1.2,
  ProcessAuxChannelTransaction v1.2.

  SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include "Ps4Display.h"
#include "atom.h"

#define ATOM_INDEX(Field)  \
  ((int)(OFFSET_OF (ATOM_MASTER_LIST_OF_COMMAND_TABLES, Field) / sizeof (USHORT)))
#define ATOM_DATA_INDEX(Field)  \
  ((int)(OFFSET_OF (ATOM_MASTER_LIST_OF_DATA_TABLES, Field) / sizeof (USHORT)))

#define CTX(Dev)  ((struct atom_context *)(Dev)->Atom)

/**
  Walk the ATOM object table and remember the (first) connector object id
  and the DIG encoder object driving it.
**/
EFI_STATUS
Ps4AtomParseObjects (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  struct atom_context  *Ctx;
  uint16_t             Off;
  uint8_t              Frev;
  uint8_t              Crev;
  ATOM_OBJECT_HEADER   *Hdr;
  ATOM_OBJECT_TABLE    *Con;
  ATOM_OBJECT_TABLE    *Enc;
  UINTN                Index;

  Ctx = CTX (Dev);
  if (!amdgpu_atom_parse_data_header (Ctx, ATOM_DATA_INDEX (Object_Header), NULL, &Frev, &Crev, &Off)) {
    return EFI_NOT_FOUND;
  }

  Hdr = (ATOM_OBJECT_HEADER *)((UINT8 *)Ctx->bios + Off);
  Con = (ATOM_OBJECT_TABLE *)((UINT8 *)Ctx->bios + Off + Hdr->usConnectorObjectTableOffset);
  Enc = (ATOM_OBJECT_TABLE *)((UINT8 *)Ctx->bios + Off + Hdr->usEncoderObjectTableOffset);

  for (Index = 0; Index < Con->ucNumberOfObjects; Index++) {
    UINT16  Id = Con->asObjects[Index].usObjectID;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: connector obj %04x (type %d enum %d)\n", Id, (Id & OBJECT_ID_MASK) >> OBJECT_ID_SHIFT, (Id & ENUM_ID_MASK) >> ENUM_ID_SHIFT));
    if (Dev->ConnectorObjId == 0) {
      UINT8  *Rec;

      Dev->ConnectorObjId = (UINT8)((Id & OBJECT_ID_MASK) >> OBJECT_ID_SHIFT);
      // records: find the I2C (= DP AUX) line
      Rec = (UINT8 *)Ctx->bios + Off + Con->asObjects[Index].usRecordOffset;
      while ((Rec[0] != ATOM_RECORD_END_TYPE) && (Rec[1] != 0)) {
        DEBUG ((DEBUG_INFO, "PS4 ATOM:   record type %d size %d data %02x %02x\n", Rec[0], Rec[1], Rec[2], Rec[3]));
        if (Rec[0] == ATOM_I2C_RECORD_TYPE) {
          Dev->AuxChannel = Rec[2];            // sucI2cId.ucAccess
        }

        Rec += Rec[1];
      }
    }
  }

  for (Index = 0; Index < Enc->ucNumberOfObjects; Index++) {
    UINT16  Id = Enc->asObjects[Index].usObjectID;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: encoder obj %04x (id %d enum %d)\n", Id, (Id & OBJECT_ID_MASK) >> OBJECT_ID_SHIFT, (Id & ENUM_ID_MASK) >> ENUM_ID_SHIFT));
  }

  return (Dev->ConnectorObjId != 0) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

STATIC
int
Exec (
  IN PS4_DISPLAY_DEV  *Dev,
  IN int              Index,
  IN VOID             *Args,
  IN UINTN            Size
  )
{
  // like amdgpu (which passes a union), give the table a roomy, zeroed
  // parameter space even when the struct for this revision is small
  uint32_t  Buf[16];

  ZeroMem (Buf, sizeof (Buf));
  CopyMem (Buf, Args, MIN (Size, sizeof (Buf)));
  return amdgpu_atom_execute_table (CTX (Dev), Index, Buf, sizeof (Buf));
}

/**
  Display engine clock (DCCG DFS), as amdgpu does in dce_v8_0_hw_init().
  DispClk10kHz in 10 kHz units.
**/
VOID
Ps4AtomSetDispEngPll (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           DispClk10kHz
  )
{
  PIXEL_CLOCK_PARAMETERS_V6  Args;
  int                        Rc;

  ZeroMem (&Args, sizeof (Args));
  Args.ulDispEngClkFreq = DispClk10kHz;
  Args.ucPpll           = ATOM_EXT_PLL1;
  Rc                    = Exec (Dev, ATOM_INDEX (SetPixelClock), &Args, sizeof (Args));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: SetDispEngPll %d0 kHz rc %d\n", DispClk10kHz, Rc));
}

/**
  UNIPHYTransmitterControl v1.5 for UNIPHY link A in DP mode.
  DpClockKhz: link rate symbol clock (162000 = 1.62 Gbps), LaneSet: DP
  voltage swing / pre-emphasis (ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH).
**/
VOID
Ps4AtomTransmitter (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT8            Action,
  IN UINT8            Lanes,
  IN UINT32           DpClockKhz,
  IN UINT8            LaneSet
  )
{
  DIG_TRANSMITTER_CONTROL_PARAMETERS_V1_5  Args;
  int                                      Rc;

  ZeroMem (&Args, sizeof (Args));
  Args.ucAction                 = Action;
  Args.usSymClock               = (UINT16)(DpClockKhz / 10);
  Args.ucPhyId                  = ATOM_PHY_ID_UNIPHYA;
  Args.ucLaneNum                = Lanes;
  Args.ucConnObjId              = Dev->ConnectorObjId;
  Args.ucDigMode                = ATOM_ENCODER_MODE_DP;
  Args.asConfig.ucPhyClkSrcId   = ENCODER_REFCLK_SRC_EXTCLK;   // VBIOS has a 100 MHz DP ext clock
  Args.asConfig.ucCoherentMode  = 1;                           // DP requires coherent
  Args.asConfig.ucHPDSel        = 1;                           // HPD1
  Args.ucDigEncoderSel          = 1 << 0;                      // DIG0
  Args.ucDPLaneSet              = LaneSet;
  Rc = Exec (Dev, ATOM_INDEX (UNIPHYTransmitterControl), &Args, sizeof (Args));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: transmitter action %d lanes %d clk %d lane_set %x rc %d\n", Action, Lanes, DpClockKhz, LaneSet, Rc));
}

/**
  The "hw_init" part of display bring-up: DCCG display clock and the DIG
  PHY init (amdgpu: amdgpu_atombios_crtc_set_disp_eng_pll +
  amdgpu_atombios_encoder_init_dig).
**/
EFI_STATUS
Ps4AtomDisplayHwInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  struct atom_context      *Ctx;
  uint16_t                 Off;
  uint8_t                  Frev;
  uint8_t                  Crev;
  ATOM_FIRMWARE_INFO_V2_2  *Fw;
  EFI_STATUS               Status;

  Ctx = CTX (Dev);
  if (Ctx == NULL) {
    return EFI_NOT_READY;
  }

  Status = Ps4AtomParseObjects (Dev);
  DEBUG ((DEBUG_INFO, "PS4 ATOM: connector object id %d (%r)\n", Dev->ConnectorObjId, Status));

  if (amdgpu_atom_parse_data_header (Ctx, ATOM_DATA_INDEX (FirmwareInfo), NULL, &Frev, &Crev, &Off)) {
    Fw = (ATOM_FIRMWARE_INFO_V2_2 *)((UINT8 *)Ctx->bios + Off);
    Ps4AtomSetDispEngPll (Dev, Fw->ulDefaultDispEngineClkFreq);
  }

  Ps4AtomTransmitter (Dev, ATOM_TRANSMITTER_ACTION_INIT, 4, 162000, 0);
  return EFI_SUCCESS;
}

STATIC
VOID
CrtcCmd (
  IN PS4_DISPLAY_DEV  *Dev,
  IN int              Index,
  IN CONST CHAR8      *Name,
  IN UINT8            Crtc,
  IN UINT8            State
  )
{
  ENABLE_CRTC_PS_ALLOCATION  Args;   // same layout as BLANK/POWER_GATING {crtc, state}
  int                        Rc;

  ZeroMem (&Args, sizeof (Args));
  Args.ucCRTC   = Crtc;
  Args.ucEnable = State;
  Rc            = Exec (Dev, Index, &Args, sizeof (Args));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: %a crtc %d state %d rc %d\n", Name, Crtc, State, Rc));
}

/**
  CRTC mode set for 1920x1080@60 (CEA VIC 16) on CRTC0, DIG0 in DP mode:
  amdgpu dce_v8_0 crtc_prepare / encoder_prepare / crtc_mode_set /
  crtc_commit order.  DP pixel clock comes from the DP DTO (PPLL invalid).
**/
EFI_STATUS
Ps4AtomCrtcModeSet (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  CONST UINT8                           Crtc = ATOM_CRTC1;
  SELECT_CRTC_SOURCE_PARAMETERS_V2      Src;
  PIXEL_CLOCK_PARAMETERS_V6             Pll;
  SET_CRTC_USING_DTD_TIMING_PARAMETERS  Dtd;
  int                                   Rc;

  if (Dev->Atom == NULL) {
    return EFI_NOT_READY;
  }

  // crtc_prepare
  CrtcCmd (Dev, ATOM_INDEX (EnableDispPowerGating), "PowerGate", Crtc, ATOM_DISABLE);
  CrtcCmd (Dev, ATOM_INDEX (UpdateCRTC_DoubleBufferRegisters), "Lock", Crtc, ATOM_ENABLE);
  CrtcCmd (Dev, ATOM_INDEX (BlankCRTC), "Blank", Crtc, ATOM_ENABLE);
  CrtcCmd (Dev, ATOM_INDEX (EnableCRTC), "EnableCRTC", Crtc, ATOM_DISABLE);

  // encoder_prepare: route CRTC0 -> DIG0 (DP)
  ZeroMem (&Src, sizeof (Src));
  Src.ucCRTC       = Crtc;
  Src.ucEncoderID  = ASIC_INT_DIG1_ENCODER_ID;
  Src.ucEncodeMode = ATOM_ENCODER_MODE_DP;
  Rc               = Exec (Dev, ATOM_INDEX (SelectCRTC_Source), &Src, sizeof (Src));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: SelectCRTC_Source rc %d\n", Rc));

  // set_pll (v1.6, DP: DTO from the link clock)
  ZeroMem (&Pll, sizeof (Pll));
  Pll.ulDispEngClkFreq = ((UINT32)Crtc << 24) | (148500 / 10);
  Pll.ucTransmitterID  = ENCODER_OBJECT_ID_INTERNAL_UNIPHY;
  Pll.ucEncoderMode    = ATOM_ENCODER_MODE_DP;
  Pll.ucPpll           = ATOM_PPLL_INVALID;
  Rc                   = Exec (Dev, ATOM_INDEX (SetPixelClock), &Pll, sizeof (Pll));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: SetPixelClock(DP DTO 148500) rc %d\n", Rc));

  // set_dtd_timing: 1920x1080, h 2008/2052/2200, v 1084/1089/1125, +h +v
  ZeroMem (&Dtd, sizeof (Dtd));
  Dtd.usH_Size          = 1920;
  Dtd.usH_Blanking_Time = 2200 - 1920;
  Dtd.usV_Size          = 1080;
  Dtd.usV_Blanking_Time = 1125 - 1080;
  Dtd.usH_SyncOffset    = 2008 - 1920;
  Dtd.usH_SyncWidth     = 2052 - 2008;
  Dtd.usV_SyncOffset    = 1084 - 1080;
  Dtd.usV_SyncWidth     = 1089 - 1084;
  Dtd.ucCRTC            = Crtc;
  Rc                    = Exec (Dev, ATOM_INDEX (SetCRTC_UsingDTDTiming), &Dtd, sizeof (Dtd));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: SetCRTC_UsingDTDTiming rc %d\n", Rc));

  // crtc_commit
  CrtcCmd (Dev, ATOM_INDEX (EnableCRTC), "EnableCRTC", Crtc, ATOM_ENABLE);
  CrtcCmd (Dev, ATOM_INDEX (BlankCRTC), "Blank", Crtc, ATOM_DISABLE);
  CrtcCmd (Dev, ATOM_INDEX (UpdateCRTC_DoubleBufferRegisters), "Lock", Crtc, ATOM_DISABLE);
  return EFI_SUCCESS;
}

/**
  DIGxEncoderControl v1.4 for DIG0, DP mode, 4 lanes @ 1.62 Gbps, 8 bpc.
**/
STATIC
VOID
DigEncoder (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT8            Action,
  IN UINT8            PanelMode
  )
{
  DIG_ENCODER_CONTROL_PARAMETERS_V4  Args;
  int                                Rc;

  ZeroMem (&Args, sizeof (Args));
  Args.ucAction     = Action;
  Args.usPixelClock = 148500 / 10;
  if (Action == ATOM_ENCODER_CMD_SETUP_PANEL_MODE) {
    Args.ucPanelMode = PanelMode;
  } else {
    Args.ucEncoderMode = ATOM_ENCODER_MODE_DP;
  }

  Args.ucLaneNum        = 4;
  Args.ucConfig         = ATOM_ENCODER_CONFIG_V4_DPLINKRATE_1_62GHZ;
  Args.acConfig.ucDigSel = 0;                  // DIG0
  Args.ucBitPerColor    = PANEL_8BIT_PER_COLOR;
  Args.ucHPD_ID         = 1;                   // HPD1
  Rc = Exec (Dev, ATOM_INDEX (DIGxEncoderControl), &Args, sizeof (Args));
  DEBUG ((DEBUG_INFO, "PS4 ATOM: DIG encoder action %x rc %d\n", Action, Rc));
}

STATIC
int
AuxXfer (
  IN     PS4_DISPLAY_DEV  *Dev,
  IN     UINT8            Request,
  IN     UINT32           Address,
  IN OUT UINT8            *Data,
  IN     UINT8            Size
  );

STATIC
VOID
DpcdW (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           Address,
  IN UINT8            Value
  )
{
  AuxXfer (Dev, 8, Address, &Value, 1);
}

/**
  Encoder DPMS on for DP (amdgpu_atombios_encoder_setup_dig(ATOM_ENABLE) +
  amdgpu_atombios_dp_link_train).  The Slim's MN864729 has no DPCD status to
  poll (amdgpu sets skip_status_check on 0x9923), so training is driven
  open-loop from the source; the bridge's DP receiver re-locks afterwards in
  Ps4BridgeBringUp.
**/
EFI_STATUS
Ps4AtomDpEnable (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  int      Rc;
  BOOLEAN  Enhanced;

  if (Dev->Atom == NULL) {
    return EFI_NOT_READY;
  }

  // encoder off first (Orbis left it running at its own link rate)
  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_VIDEO_OFF, 0);
  Ps4AtomTransmitter (Dev, ATOM_TRANSMITTER_ACTION_DISABLE, 4, 162000, 0);

  DigEncoder (Dev, ATOM_ENCODER_CMD_SETUP, 0);
  DigEncoder (Dev, ATOM_ENCODER_CMD_SETUP_PANEL_MODE, DP_PANEL_MODE_EXTERNAL_DP_MODE);
  Ps4AtomTransmitter (Dev, ATOM_TRANSMITTER_ACTION_ENABLE, 4, 162000, 0);

  // sink (MN864729 DP receiver) capabilities, for the log
  {
    UINT8  Cap[16];
    UINT8  Ls[6];

    ZeroMem (Cap, sizeof (Cap));
    Rc = AuxXfer (Dev, 9, 0x000, Cap, sizeof (Cap));
    DEBUG ((DEBUG_INFO, "PS4 AUX: ch %d DPCD rc %d: rev %02x maxrate %02x maxlanes %02x spread %02x\n", Dev->AuxChannel, Rc, Cap[0], Cap[1], Cap[2], Cap[3]));
    ZeroMem (Ls, sizeof (Ls));
    AuxXfer (Dev, 9, 0x100, Ls, 2);
    DEBUG ((DEBUG_INFO, "PS4 AUX: sink link bw %02x lanes %02x (as left)\n", Ls[0], Ls[1]));
    Enhanced = (Rc == 0) && ((Cap[2] & 0x80) != 0);
  }

  // amdgpu_atombios_dp_link_train_init
  DpcdW (Dev, 0x600, 1);                                  // SET_POWER D0
  DpcdW (Dev, 0x107, 0);                                  // no downspread
  DpcdW (Dev, 0x101, (UINT8)(4 | (Enhanced ? 0x80 : 0))); // LANE_COUNT_SET
  DpcdW (Dev, 0x100, 0x06);                               // LINK_BW_SET 1.62
  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_LINK_TRAINING_START, 0);
  DpcdW (Dev, 0x102, 0);

  // clock recovery: TPS1, swing 0 / pre-emph 0
  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN1, 0);
  DpcdW (Dev, 0x102, 1);
  Ps4AtomTransmitter (Dev, ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH, 4, 162000, 0);
  {
    UINT8  Zero[4] = { 0, 0, 0, 0 };
    AuxXfer (Dev, 8, 0x103, Zero, 4);
  }
  MicroSecondDelay (400);
  MicroSecondDelay (100);

  // channel equalization: TPS2
  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN2, 0);
  DpcdW (Dev, 0x102, 2);
  MicroSecondDelay (400);
  {
    UINT8  St[6];

    ZeroMem (St, sizeof (St));
    Rc = AuxXfer (Dev, 9, 0x202, St, sizeof (St));
    DEBUG ((DEBUG_INFO, "PS4 AUX: link status rc %d: %02x %02x %02x %02x\n", Rc, St[0], St[1], St[2], St[3]));
  }

  // finish
  MicroSecondDelay (400);
  DpcdW (Dev, 0x102, 0);
  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_LINK_TRAINING_COMPLETE, 0);

  DigEncoder (Dev, ATOM_ENCODER_CMD_DP_VIDEO_ON, 0);
  return EFI_SUCCESS;
}

/**
  One native AUX transaction through ProcessAuxChannelTransaction v1.2
  (amdgpu_atombios_dp_process_aux_ch).  Request/reply live in the ATOM
  FB scratch area.
**/
STATIC
int
AuxXfer (
  IN     PS4_DISPLAY_DEV  *Dev,
  IN     UINT8            Request,     // DP_AUX_NATIVE_WRITE 8 / READ 9
  IN     UINT32           Address,
  IN OUT UINT8            *Data,
  IN     UINT8            Size
  )
{
  struct atom_context                          *Ctx;
  PROCESS_AUX_CHANNEL_TRANSACTION_PARAMETERS_V2  Args;
  UINT8                                        Tx[20];
  UINT8                                        TxSize;
  UINT8                                        *Base;
  int                                          Rc;

  Ctx = CTX (Dev);
  if (Ctx->scratch == NULL) {
    Ctx->scratch_size_bytes = 20 * 1024;      // amdgpu_atom_allocate_fb_scratch default
    Ctx->scratch            = AllocateZeroPool (Ctx->scratch_size_bytes);
    if (Ctx->scratch == NULL) {
      return -1;
    }
  }

  Tx[0]  = (UINT8)Address;
  Tx[1]  = (UINT8)(Address >> 8);
  Tx[2]  = (UINT8)((Request << 4) | ((Address >> 16) & 0xF));
  Tx[3]  = (UINT8)(Size - 1);
  TxSize = 4;
  if (Request == 8) {
    CopyMem (Tx + 4, Data, Size);
    TxSize = (UINT8)(4 + Size);
  }

  Tx[3] |= (UINT8)(TxSize << 4);

  Base = (UINT8 *)(Ctx->scratch + 1);
  CopyMem (Base, Tx, TxSize);

  ZeroMem (&Args, sizeof (Args));
  Args.lpAuxRequest = 0 + 4;
  Args.lpDataOut    = 16 + 4;
  Args.ucChannelID  = Dev->AuxChannel;
  Args.ucDelay      = 0;
  Args.ucHPD_ID     = 0;                    // HPD1
  Rc                = amdgpu_atom_execute_table (Ctx, ATOM_INDEX (ProcessAuxChannelTransaction), (uint32_t *)&Args, sizeof (Args));
  // the table writes its results back into the args
  if ((Rc != 0) || (Args.ucReplyStatus != 0)) {
    DEBUG ((DEBUG_INFO, "PS4 AUX: %a %05x rc %d status %d\n", (Request == 8) ? "W" : "R", Address, Rc, Args.ucReplyStatus));
    return -1;
  }

  if (Request == 9) {
    CopyMem (Data, Base + 16, MIN (Size, Args.ucDataOutLen));
  }

  return 0;
}
