/** @file
  Ps4TpmCore: the EK certificate (TCG EK Credential Profile 2.x) and the
  end of the firmware's work with the platform hierarchy.

  At first provisioning: the RSA 2048 EK (template L-1) is derived, an X.509
  certificate for it is signed with the issuing CA's key the firmware hands
  over (Ps4Pkg/TpmCa: Root CA -> EK Issuing CA -> this certificate), and it
  is stored in NV index 0x01C00002 under the platform hierarchy, then
  write-locked.  Every boot the platform hierarchy is switched off before the
  OS runs, so the OS cannot remove or replace the certificate.

  The TPM has no hardware secret: the issuing key is in the firmware, so the
  certificate says "a TPM made by this firmware", nothing more.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdint.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/rand.h>
#include <openssl/core_names.h>
#include <openssl/param_build.h>

uint32_t Ps4TpmExec (const uint8_t *Cmd, uint32_t CmdSize, uint8_t *Rsp, uint32_t RspMax);   // Entry.c

#define EK_CERT_INDEX   0x01C00002u
#define RH_PLATFORM     0x4000000Cu
#define RH_ENDORSEMENT  0x4000000Bu
#define RS_PW           0x40000009u

static uint8_t  s_Cmd[2048], s_Rsp[2048], *s_P;

static void P8 (uint32_t V)  { *s_P++ = (uint8_t)V; }
static void P16 (uint32_t V) { P8 (V >> 8); P8 (V); }
static void P32 (uint32_t V) { P16 (V >> 16); P16 (V); }
static void Begin (uint16_t Tag, uint32_t Cc) { s_P = s_Cmd; P16 (Tag); P32 (0); P32 (Cc); }
static void PwSession (void) { P32 (9); P32 (RS_PW); P16 (0); P8 (0); P16 (0); }   // empty password

static uint32_t Be32 (const uint8_t *B) { return ((uint32_t)B[0] << 24) | ((uint32_t)B[1] << 16) | ((uint32_t)B[2] << 8) | B[3]; }

/** Run the command built in s_Cmd; returns the response code (or ~0u). **/
static uint32_t Run (uint32_t *Len)
{
  uint32_t  N = (uint32_t)(s_P - s_Cmd);

  s_Cmd[2] = (uint8_t)(N >> 24);
  s_Cmd[3] = (uint8_t)(N >> 16);
  s_Cmd[4] = (uint8_t)(N >> 8);
  s_Cmd[5] = (uint8_t)N;
  N        = Ps4TpmExec (s_Cmd, N, s_Rsp, sizeof (s_Rsp));
  if (Len != NULL) {
    *Len = N;
  }

  return (N >= 10) ? Be32 (s_Rsp + 6) : ~0u;
}

static const uint8_t  s_PolicyA[32] = {
  0x83, 0x71, 0x97, 0x67, 0x44, 0x84, 0xB3, 0xF8, 0x1A, 0x90, 0xCC, 0x8D, 0x46, 0xA5, 0xD7, 0x24,
  0xFD, 0x52, 0xD7, 0x6E, 0x06, 0x52, 0x0B, 0x64, 0xF2, 0xA1, 0xDA, 0x1B, 0x33, 0x14, 0x69, 0xAA
};

/**
  TPM2_CreatePrimary of an RSA 2048 restricted decryption key (AES-128-CFB):
  the EK (TCG template L-1: endorsement, policy A) or the SRK (TCG storage
  template: owner, no policy).  Handle and, if Mod, the modulus.
**/
static int CreatePrimaryRsa (uint32_t Hierarchy, uint32_t Attributes, const uint8_t *Policy, uint32_t *Handle, uint8_t *Mod)
{
  uint8_t   *Pub;
  uint32_t  Len, O;

  Begin (0x8002, 0x131);
  P32 (Hierarchy);
  PwSession ();
  P16 (4); P16 (0); P16 (0);                 // inSensitive
  Pub = s_P;
  P16 (0);
  P16 (0x0001); P16 (0x000B); P32 (Attributes);
  if (Policy != NULL) {
    P16 (32); memcpy (s_P, Policy, 32); s_P += 32;
  } else {
    P16 (0);
  }

  P16 (0x0006); P16 (128); P16 (0x0043);     // AES-128-CFB
  P16 (0x0010); P16 (2048); P32 (0);
  P16 (256); memset (s_P, 0, 256); s_P += 256;
  Pub[0] = (uint8_t)((s_P - Pub - 2) >> 8);
  Pub[1] = (uint8_t)(s_P - Pub - 2);
  P16 (0); P32 (0);
  if (Run (&Len) != 0) {
    return -1;
  }

  // handle, parameterSize, outPublic: size, type, nameAlg, attributes, policy, sym, scheme, bits, exponent, unique
  *Handle = Be32 (s_Rsp + 10);
  O       = 10 + 4 + 4 + 2 + 2 + 2 + 4 + 2 + ((Policy != NULL) ? 32 : 0) + 6 + 2 + 2 + 4;
  if ((Len < O + 2 + 256) || (s_Rsp[O] != 0x01) || (s_Rsp[O + 1] != 0x00)) {
    return -2;
  }

  if (Mod != NULL) {
    memcpy (Mod, s_Rsp + O + 2, 256);
  }

  return 0;
}

static void Flush (uint32_t Handle)
{
  Begin (0x8001, 0x165);                     // TPM2_FlushContext
  P32 (Handle);
  Run (NULL);
}

static int EkModulus (uint8_t *Mod)
{
  uint32_t  Handle = 0;
  int       Rc     = CreatePrimaryRsa (RH_ENDORSEMENT, 0x000300B2, s_PolicyA, &Handle, Mod);

  if (Handle != 0) {
    Flush (Handle);
  }

  return Rc;
}

/**
  The EK at 0x81010001 and the SRK at 0x81000001 (TCG provisioning handles),
  made here in the firmware: deriving an RSA primary takes seconds on this
  CPU, too long for the OS's TPM driver to wait on a CPU held by the
  hypervisor.  The OS then finds both keys and never derives them itself.
**/
int32_t Ps4TpmPersistKeys (void)
{
  static const struct { uint32_t Persistent, Hierarchy, Attributes; const uint8_t *Policy; } Key[2] = {
    { 0x81010001u, RH_ENDORSEMENT, 0x000300B2, s_PolicyA },     // EK
    { 0x81000001u, 0x40000001u,    0x00030472, NULL      },     // SRK (owner)
  };
  uint32_t  I, Handle;
  int32_t   Made = 0;

  for (I = 0; I < 2; I++) {
    Begin (0x8001, 0x173);                   // TPM2_ReadPublic
    P32 (Key[I].Persistent);
    if (Run (NULL) == 0) {
      continue;
    }

    Handle = 0;
    if (CreatePrimaryRsa (Key[I].Hierarchy, Key[I].Attributes, Key[I].Policy, &Handle, NULL) != 0) {
      return -1 - (int32_t)I;
    }

    Begin (0x8002, 0x120);                   // TPM2_EvictControl
    P32 (0x40000001u);                       // owner
    P32 (Handle);
    PwSession ();
    P32 (Key[I].Persistent);
    if (Run (NULL) != 0) {
      Flush (Handle);
      return -3 - (int32_t)I;
    }

    Flush (Handle);
    Made++;
  }

  return Made;
}

/** directoryName with the TPM manufacturer, model and version (one RDN, as the profile asks). **/
static GENERAL_NAMES *TpmSan (void)
{
  static const char  *Oid[3] = { "2.23.133.2.1", "2.23.133.2.2", "2.23.133.2.3" };
  static const char  *Val[3] = { "id:50533446", "42EDK II fTPM", "id:00010000" };   // "PS4F"
  X509_NAME          *Name   = X509_NAME_new ();
  GENERAL_NAME       *Gn     = GENERAL_NAME_new ();
  GENERAL_NAMES      *Gns    = sk_GENERAL_NAME_new_null ();
  int                I;

  for (I = 0; (Name != NULL) && (I < 3); I++) {
    ASN1_OBJECT  *Obj = OBJ_txt2obj (Oid[I], 1);

    X509_NAME_add_entry_by_OBJ (Name, Obj, MBSTRING_UTF8, (const unsigned char *)Val[I], -1, -1, (I == 0) ? 0 : 1);
    ASN1_OBJECT_free (Obj);
  }

  if ((Name == NULL) || (Gn == NULL) || (Gns == NULL)) {
    X509_NAME_free (Name);
    GENERAL_NAME_free (Gn);
    sk_GENERAL_NAME_free (Gns);
    return NULL;
  }

  GENERAL_NAME_set0_value (Gn, GEN_DIRNAME, Name);
  sk_GENERAL_NAME_push (Gns, Gn);
  return Gns;
}

/**
  Seconds since 1970 as an X.509 time (UTCTime before 2050).  The SEC CRT has
  no gmtime(), which ASN1_TIME_set() needs.  0 (no clock): 2026-01-01.
**/
static int SetTime (ASN1_TIME *T, uint64_t Now)
{
  char      S[20];
  uint64_t  Days, Sec;
  int64_t   Z, Era, Doe, Yoe, Doy, Mp;
  unsigned  Y, M, D;

  if (Now == 0) {
    Now = 1767225600ull;
  }

  Days = Now / 86400;
  Sec  = Now % 86400;
  // civil date from a day count (H. Hinnant's algorithm)
  Z   = (int64_t)Days + 719468;
  Era = Z / 146097;
  Doe = Z - Era * 146097;
  Yoe = (Doe - Doe / 1460 + Doe / 36524 - Doe / 146096) / 365;
  Doy = Doe - (365 * Yoe + Yoe / 4 - Yoe / 100);
  Mp  = (5 * Doy + 2) / 153;
  D   = (unsigned)(Doy - (153 * Mp + 2) / 5 + 1);
  M   = (unsigned)(Mp < 10 ? Mp + 3 : Mp - 9);
  Y   = (unsigned)(Yoe + Era * 400 + (M <= 2));
  if ((Y < 1950) || (Y >= 2050)) {
    return 0;
  }

  S[0]  = (char)('0' + (Y / 10) % 10);  S[1]  = (char)('0' + Y % 10);
  S[2]  = (char)('0' + M / 10);         S[3]  = (char)('0' + M % 10);
  S[4]  = (char)('0' + D / 10);         S[5]  = (char)('0' + D % 10);
  S[6]  = (char)('0' + Sec / 36000);    S[7]  = (char)('0' + (Sec / 3600) % 10);
  S[8]  = (char)('0' + (Sec % 3600) / 600); S[9] = (char)('0' + (Sec % 600) / 60);
  S[10] = (char)('0' + (Sec % 60) / 10);    S[11] = (char)('0' + Sec % 10);
  S[12] = 'Z';
  S[13] = 0;
  return ASN1_TIME_set_string (T, S);
}

static int AddExt (X509 *Cert, X509V3_CTX *Ctx, int Nid, const char *Value)
{
  X509_EXTENSION  *Ex = X509V3_EXT_conf_nid (NULL, Ctx, Nid, Value);
  int             Ok  = (Ex != NULL) && X509_add_ext (Cert, Ex, -1);

  X509_EXTENSION_free (Ex);
  return Ok;
}

/** DER of the EK certificate in *Der (OPENSSL_free), or a negative error. **/
static int MakeCert (const uint8_t *Mod, const uint8_t *CaKey, uint32_t CaKeyLen, const uint8_t *CaCert,
                     uint32_t CaCertLen, uint64_t Now, unsigned char **Der)
{
  const unsigned char  *Kp = CaKey, *Cp = CaCert;
  EVP_PKEY             *Issuer = d2i_AutoPrivateKey (NULL, &Kp, (long)CaKeyLen);
  X509                 *Ca     = d2i_X509 (NULL, &Cp, (long)CaCertLen);
  X509                 *Cert   = X509_new ();
  EVP_PKEY             *Ek     = NULL;
  EVP_PKEY_CTX         *Pc     = EVP_PKEY_CTX_new_from_name (NULL, "RSA", NULL);
  OSSL_PARAM_BLD       *Bld    = OSSL_PARAM_BLD_new ();
  OSSL_PARAM           *Prm    = NULL;
  BIGNUM               *N      = BN_bin2bn (Mod, 256, NULL);
  BIGNUM               *E      = BN_new ();
  ASN1_INTEGER         *Serial = ASN1_INTEGER_new ();
  BIGNUM               *Sbn    = BN_new ();
  GENERAL_NAMES        *San    = TpmSan ();
  X509V3_CTX           Ctx;
  unsigned char        Rnd[16];
  int                  Len     = -1;
  int                  Step    = 0;

  *Der = NULL;
  if ((Issuer == NULL) || (Ca == NULL) || (Cert == NULL) || (Pc == NULL) || (Bld == NULL) || (N == NULL) ||
      (E == NULL) || (Serial == NULL) || (Sbn == NULL) || (San == NULL) || !BN_set_word (E, 65537))
  {
    { Step = 1; goto Done; }
  }

  // the EK's public key
  if (!OSSL_PARAM_BLD_push_BN (Bld, OSSL_PKEY_PARAM_RSA_N, N) || !OSSL_PARAM_BLD_push_BN (Bld, OSSL_PKEY_PARAM_RSA_E, E) ||
      ((Prm = OSSL_PARAM_BLD_to_param (Bld)) == NULL) || (EVP_PKEY_fromdata_init (Pc) <= 0) ||
      (EVP_PKEY_fromdata (Pc, &Ek, EVP_PKEY_PUBLIC_KEY, Prm) <= 0))
  {
    { Step = 2; goto Done; }
  }

  // positive 128-bit serial
  if (RAND_bytes (Rnd, sizeof (Rnd)) <= 0) {
    { Step = 3; goto Done; }
  }

  Rnd[0] &= 0x7F;
  Rnd[0] |= 0x40;
  if ((BN_bin2bn (Rnd, sizeof (Rnd), Sbn) == NULL) || (BN_to_ASN1_INTEGER (Sbn, Serial) == NULL)) {
    { Step = 4; goto Done; }
  }

  // profile: v3, issuer = the issuing CA, empty subject with a critical SAN, no expiry
  if (!X509_set_version (Cert, 2) || !X509_set_serialNumber (Cert, Serial)) {
    { Step = 7; goto Done; }
  }

  if (!X509_set_issuer_name (Cert, X509_get_subject_name (Ca))) {
    { Step = 8; goto Done; }
  }

  if (!SetTime (X509_getm_notBefore (Cert), Now)) {
    { Step = 9; goto Done; }
  }

  if (!ASN1_TIME_set_string (X509_getm_notAfter (Cert), "99991231235959Z")) {
    { Step = 10; goto Done; }
  }

  if (!X509_set_pubkey (Cert, Ek)) {
    { Step = 5; goto Done; }
  }

  X509V3_set_ctx (&Ctx, Ca, Cert, NULL, NULL, 0);
  if (!AddExt (Cert, &Ctx, NID_basic_constraints, "critical,CA:FALSE") ||
      !AddExt (Cert, &Ctx, NID_key_usage, "critical,keyEncipherment") ||
      !AddExt (Cert, &Ctx, NID_ext_key_usage, "2.23.133.8.1") ||
      !AddExt (Cert, &Ctx, NID_authority_key_identifier, "keyid:always") ||
      !X509_add1_ext_i2d (Cert, NID_subject_alt_name, San, 1, 0) ||
      (X509_sign (Cert, Issuer, EVP_sha256 ()) <= 0))
  {
    { Step = 6; goto Done; }
  }

  Len = i2d_X509 (Cert, Der);

Done:
  GENERAL_NAMES_free (San);
  BN_free (Sbn);
  ASN1_INTEGER_free (Serial);
  BN_free (E);
  BN_free (N);
  OSSL_PARAM_free (Prm);
  OSSL_PARAM_BLD_free (Bld);
  EVP_PKEY_CTX_free (Pc);
  EVP_PKEY_free (Ek);
  X509_free (Cert);
  X509_free (Ca);
  EVP_PKEY_free (Issuer);
  return (Len > 0) ? Len : -100 - Step;
}

/**
  Put the EK certificate in NV if it is not there yet.
  @retval 0 stored now, 1 was there already, < 0 failure (the TPM works without it)
**/
int32_t Ps4TpmProvisionEk (const uint8_t *CaKey, uint32_t CaKeyLen, const uint8_t *CaCert, uint32_t CaCertLen, uint64_t Now)
{
  uint8_t        Mod[256];
  unsigned char  *Der = NULL;
  int            Len, Rc;
  uint32_t       Off, N;

  Begin (0x8001, 0x169);                     // TPM2_NV_ReadPublic
  P32 (EK_CERT_INDEX);
  if (Run (NULL) == 0) {
    return 1;
  }

  if ((CaKey == NULL) || (CaCert == NULL)) {
    return -10;
  }

  if ((Rc = EkModulus (Mod)) != 0) {
    return Rc;
  }

  Len = MakeCert (Mod, CaKey, CaKeyLen, CaCert, CaCertLen, Now, &Der);
  if ((Len < 0) || (Len > 2048)) {
    OPENSSL_free (Der);
    return (Len < 0) ? Len : -4;
  }

  // TPM2_NV_DefineSpace: platform-created, platform-written once, readable by owner and auth
  Begin (0x8002, 0x12A);
  P32 (RH_PLATFORM);
  PwSession ();
  P16 (0);                                   // auth
  P16 (4 + 2 + 4 + 2 + 2);                   // TPM2B_NV_PUBLIC
  P32 (EK_CERT_INDEX);
  P16 (0x000B);                              // SHA-256
  P32 (0x42072001);                          // PPWRITE WRITEDEFINE PPREAD OWNERREAD AUTHREAD NO_DA PLATFORMCREATE
  P16 (0);                                   // authPolicy
  P16 ((uint32_t)Len);
  if ((Rc = (int)Run (NULL)) != 0) {
    OPENSSL_free (Der);
    return -0x1000 - Rc;
  }

  for (Off = 0; Off < (uint32_t)Len; Off += N) {
    N = ((uint32_t)Len - Off > 768) ? 768 : (uint32_t)Len - Off;
    Begin (0x8002, 0x137);                   // TPM2_NV_Write
    P32 (RH_PLATFORM);
    P32 (EK_CERT_INDEX);
    PwSession ();
    P16 (N);
    memcpy (s_P, Der + Off, N);
    s_P += N;
    P16 (Off);
    if ((Rc = (int)Run (NULL)) != 0) {
      OPENSSL_free (Der);
      return -0x2000 - Rc;
    }
  }

  OPENSSL_free (Der);
  Begin (0x8002, 0x138);                     // TPM2_NV_WriteLock: never written again
  P32 (RH_PLATFORM);
  P32 (EK_CERT_INDEX);
  PwSession ();
  Rc = (int)Run (NULL);
  return (Rc == 0) ? 0 : -0x3000 - Rc;
}

/** Before the OS: platform hierarchy off until the next TPM2_Startup(CLEAR). **/
int32_t Ps4TpmPlatformOff (void)
{
  Begin (0x8002, 0x121);                     // TPM2_HierarchyControl
  P32 (RH_PLATFORM);
  PwSession ();
  P32 (RH_PLATFORM);                         // enable: phEnable
  P8 (0);                                    // state: NO
  return (int32_t)Run (NULL);
}
