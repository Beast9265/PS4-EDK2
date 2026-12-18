#ifndef PS4_HV_BAIKAL_USB_H_
#define PS4_HV_BAIKAL_USB_H_
#include <Base.h>

extern UINT32 gHvBaikalCap, gHvBaikalCapSize;
extern UINT64 gHvBaikalBspVmcb;
extern volatile UINT32 gHvBaikalUsbActive;

BOOLEAN HvBaikalUsbInit (VOID);
VOID HvBaikalUsbHandoff (VOID);
VOID EFIAPI HvBaikalUsbCfg (UINT8 *Vmcb, UINT32 Offset);
VOID HvBaikalUsbPoll (VOID);

#endif
