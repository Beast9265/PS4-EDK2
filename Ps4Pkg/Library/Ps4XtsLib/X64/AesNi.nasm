;------------------------------------------------------------------------------
; AES-128 single-block primitives on AES-NI (Jaguar has it) for Ps4HddCryptDxe.
; Microsoft x64 calling convention; only the volatile xmm0/xmm1 are used.
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;------------------------------------------------------------------------------

    DEFAULT REL
    SECTION .text

;------------------------------------------------------------------------------
; VOID EFIAPI Ps4AesEncBlock (IN CONST UINT8 *RoundKeys, IN OUT UINT8 *Block);
;   RoundKeys: 11 encryption round keys (176 bytes)
;------------------------------------------------------------------------------
global ASM_PFX(Ps4AesEncBlock)
ASM_PFX(Ps4AesEncBlock):
    movdqu  xmm0, [rdx]
    movdqu  xmm1, [rcx]
    pxor    xmm0, xmm1
%assign r 1
%rep 9
    movdqu  xmm1, [rcx + r * 16]
    aesenc  xmm0, xmm1
%assign r r + 1
%endrep
    movdqu  xmm1, [rcx + 160]
    aesenclast xmm0, xmm1
    movdqu  [rdx], xmm0
    ret

;------------------------------------------------------------------------------
; VOID EFIAPI Ps4AesDecBlock (IN CONST UINT8 *DecRoundKeys, IN OUT UINT8 *Block);
;   DecRoundKeys: from Ps4AesInvKeys (equivalent inverse cipher order)
;------------------------------------------------------------------------------
global ASM_PFX(Ps4AesDecBlock)
ASM_PFX(Ps4AesDecBlock):
    movdqu  xmm0, [rdx]
    movdqu  xmm1, [rcx]
    pxor    xmm0, xmm1
%assign r 1
%rep 9
    movdqu  xmm1, [rcx + r * 16]
    aesdec  xmm0, xmm1
%assign r r + 1
%endrep
    movdqu  xmm1, [rcx + 160]
    aesdeclast xmm0, xmm1
    movdqu  [rdx], xmm0
    ret

;------------------------------------------------------------------------------
; VOID EFIAPI Ps4AesInvKeys (IN CONST UINT8 *RoundKeys, OUT UINT8 *DecRoundKeys);
;   Dec[0] = Enc[10], Dec[i] = InvMixColumns (Enc[10 - i]) for 1..9, Dec[10] = Enc[0]
;------------------------------------------------------------------------------
global ASM_PFX(Ps4AesInvKeys)
ASM_PFX(Ps4AesInvKeys):
    movdqu  xmm0, [rcx + 160]
    movdqu  [rdx], xmm0
%assign r 1
%rep 9
    movdqu  xmm0, [rcx + (10 - r) * 16]
    aesimc  xmm0, xmm0
    movdqu  [rdx + r * 16], xmm0
%assign r r + 1
%endrep
    movdqu  xmm0, [rcx]
    movdqu  [rdx + 160], xmm0
    ret
