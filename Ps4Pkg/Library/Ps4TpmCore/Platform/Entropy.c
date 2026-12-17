/** @file
  Ps4TpmCore entropy: the PS4 APU (Jaguar) has no RDRAND.  Each request
  mixes the seed handed over by the firmware (which carries forward the
  TPM's own DRBG output saved in NV, plus boot-time jitter) with TSC jitter
  around memory accesses through SHA-256.  The TPM runs its own DRBG on top.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "Platform.h"
#include <openssl/sha.h>

unsigned char g_Ps4TpmSeed[32];
static uint64_t s_Counter;

LIB_EXPORT int32_t _plat__GetEntropy(unsigned char* entropy, uint32_t amount)
{
    SHA256_CTX         Ctx;
    unsigned char      Out[SHA256_DIGEST_LENGTH];
    volatile uint32_t  Sink = 0;
    uint64_t           T;
    uint32_t           Done, I, N;

    if(amount == 0)
        return 0;     // the TPM asks for 0 bytes to reset; nothing to reset here
    for(Done = 0; Done < amount; Done += N)
    {
        SHA256_Init(&Ctx);
        SHA256_Update(&Ctx, g_Ps4TpmSeed, sizeof(g_Ps4TpmSeed));
        s_Counter++;
        SHA256_Update(&Ctx, &s_Counter, sizeof(s_Counter));
        for(I = 0; I < 64; I++)
        {
            T = __builtin_ia32_rdtsc();
            Sink += (uint32_t)(T * 2654435761u) ^ (Sink >> 3);
            SHA256_Update(&Ctx, &T, sizeof(T));
        }
        SHA256_Final(Out, &Ctx);
        N = amount - Done < sizeof(Out) ? amount - Done : sizeof(Out);
        memcpy(entropy + Done, Out, N);
        // ratchet the seed so earlier outputs cannot be recomputed from it
        SHA256(Out, sizeof(Out), g_Ps4TpmSeed);
    }
    return (int32_t)amount;
}
