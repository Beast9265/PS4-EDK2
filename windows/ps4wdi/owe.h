/*
 * owe.h - Opportunistic Wireless Encryption (RFC 8110, "Enhanced Open")
 * done inside ps4wdi.  Windows 10's WLAN service has no OWE (Windows 11
 * added it, and only for WiFiCx drivers), so an OWE network is shown to
 * the OS as an open one and the driver does the rest itself:
 *   - an ECDH P-256 key pair; its public x goes into the association
 *     request (OWE Diffie-Hellman Parameter element, ext id 32, group 19)
 *   - PMK = HKDF-Expand(HKDF-Extract(C | A | group, z), "OWE Key Generation")
 *   - the EAPOL-Key 4-way handshake (AKM 18: key descriptor version 0,
 *     KDF-SHA256 PTK, HMAC-SHA256-128 MIC, AES key wrap for the key data)
 *   - PTK, GTK and IGTK go to the firmware; the OS sees an open link.
 * Crypto: the kernel's CNG (ksecdd) for ECDH, SHA-256/HMAC, AES and random
 * numbers; only the square root that recovers the AP's y coordinate from
 * its x is computed here (P-256: p = 3 mod 4, y = rhs^((p+1)/4)).
 * All PASSIVE_LEVEL.
 */
#pragma once
#include <bcrypt.h>

/* ---- P-256 field arithmetic, 8 little-endian 32-bit limbs ---- */
typedef ULONG FE[8];
static const FE P256_P = { 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0, 0, 1, 0xFFFFFFFF };
static const FE P256_B = { 0x27D2604B, 0x3BCE3C3E, 0xCC53B0F6, 0x651D06B0, 0x769886BC, 0xB3EBBD55, 0xAA3A93E7, 0x5AC635D8 };

static int FeCmp(const ULONG *a, const ULONG *b)
{
    for (int i = 7; i >= 0; i--) if (a[i] != b[i]) return a[i] > b[i] ? 1 : -1;
    return 0;
}
static ULONG FeAddRaw(ULONG *r, const ULONG *a, const ULONG *b)
{
    ULONG64 c = 0;
    for (int i = 0; i < 8; i++) { c += (ULONG64)a[i] + b[i]; r[i] = (ULONG)c; c >>= 32; }
    return (ULONG)c;
}
static ULONG FeSubRaw(ULONG *r, const ULONG *a, const ULONG *b)
{
    LONG64 c = 0;
    for (int i = 0; i < 8; i++) { c += (LONG64)a[i] - b[i]; r[i] = (ULONG)c; c >>= 32; }
    return c ? 1 : 0;
}
static void FeAdd(ULONG *r, const ULONG *a, const ULONG *b)
{
    FE t;
    ULONG c = FeAddRaw(t, a, b);
    if (c || FeCmp(t, P256_P) >= 0) FeSubRaw(t, t, P256_P);
    RtlCopyMemory(r, t, sizeof(FE));
}
static void FeSub(ULONG *r, const ULONG *a, const ULONG *b)
{
    FE t;
    if (FeSubRaw(t, a, b)) FeAddRaw(t, t, P256_P);
    RtlCopyMemory(r, t, sizeof(FE));
}
static void FeMul(ULONG *r, const ULONG *a, const ULONG *b)
{
    FE acc = { 0 };
    for (int i = 255; i >= 0; i--) {
        FeAdd(acc, acc, acc);
        if ((b[i / 32] >> (i % 32)) & 1) FeAdd(acc, acc, a);
    }
    RtlCopyMemory(r, acc, sizeof(FE));
}
static void FePow(ULONG *r, const ULONG *a, const ULONG *e)
{
    FE acc = { 1 };
    for (int i = 255; i >= 0; i--) {
        FeMul(acc, acc, acc);
        if ((e[i / 32] >> (i % 32)) & 1) FeMul(acc, acc, a);
    }
    RtlCopyMemory(r, acc, sizeof(FE));
}
static void FeFromBe(ULONG *r, const UCHAR *b)
{
    for (int i = 0; i < 8; i++) r[i] = ((ULONG)b[31 - 4 * i]) | ((ULONG)b[30 - 4 * i] << 8) | ((ULONG)b[29 - 4 * i] << 16) | ((ULONG)b[28 - 4 * i] << 24);
}
static void FeToBe(UCHAR *b, const ULONG *r)
{
    for (int i = 0; i < 8; i++) { b[31 - 4 * i] = (UCHAR)r[i]; b[30 - 4 * i] = (UCHAR)(r[i] >> 8); b[29 - 4 * i] = (UCHAR)(r[i] >> 16); b[28 - 4 * i] = (UCHAR)(r[i] >> 24); }
}
/* y for x on y^2 = x^3 - 3x + b; FALSE if x is not on the curve */
static BOOLEAN P256Y(const UCHAR *xbe, UCHAR *ybe)
{
    FE x, t, rhs, y, e, three = { 3 }, one = { 1 };
    FeFromBe(x, xbe);
    if (FeCmp(x, P256_P) >= 0) return FALSE;
    FeMul(t, x, x); FeMul(t, t, x);             /* x^3 */
    FeMul(rhs, three, x);
    FeSub(rhs, t, rhs);
    FeAdd(rhs, rhs, P256_B);
    FeAddRaw(e, P256_P, one);                   /* (p + 1) / 4; p + 1 fits */
    for (int i = 0; i < 8; i++) e[i] = (e[i] >> 2) | (i < 7 ? e[i + 1] << 30 : 0);
    FePow(y, rhs, e);
    FeMul(t, y, y);
    if (FeCmp(t, rhs) != 0) return FALSE;
    FeToBe(ybe, y);
    return TRUE;
}

/* ---- CNG ---- */
static BCRYPT_ALG_HANDLE gHmac, gSha, gAes, gEcdh;

static NTSTATUS CryptoInit()
{
    NTSTATUS st;
    if (gEcdh) return STATUS_SUCCESS;
    if (!NT_SUCCESS(st = BCryptOpenAlgorithmProvider(&gHmac, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) return st;
    if (!NT_SUCCESS(st = BCryptOpenAlgorithmProvider(&gSha, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return st;
    if (!NT_SUCCESS(st = BCryptOpenAlgorithmProvider(&gAes, BCRYPT_AES_ALGORITHM, nullptr, 0))) return st;
    st = BCryptSetProperty(gAes, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
    if (!NT_SUCCESS(st)) return st;
    return BCryptOpenAlgorithmProvider(&gEcdh, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0);
}

static void CryptoFree()
{
    if (gHmac) BCryptCloseAlgorithmProvider(gHmac, 0);
    if (gSha) BCryptCloseAlgorithmProvider(gSha, 0);
    if (gAes) BCryptCloseAlgorithmProvider(gAes, 0);
    if (gEcdh) BCryptCloseAlgorithmProvider(gEcdh, 0);
    gHmac = gSha = gAes = gEcdh = nullptr;
}

struct PART { const void *p; ULONG n; };

static NTSTATUS Hash(BCRYPT_ALG_HANDLE alg, const UCHAR *key, ULONG klen, const PART *parts, ULONG np, UCHAR out[32])
{
    BCRYPT_HASH_HANDLE h = nullptr;
    NTSTATUS st = BCryptCreateHash(alg, &h, nullptr, 0, (PUCHAR)key, klen, 0);
    for (ULONG i = 0; NT_SUCCESS(st) && i < np; i++) if (parts[i].n) st = BCryptHashData(h, (PUCHAR)parts[i].p, parts[i].n, 0);
    if (NT_SUCCESS(st)) st = BCryptFinishHash(h, out, 32, 0);
    if (h) BCryptDestroyHash(h);
    return st;
}
static NTSTATUS Hmac(const UCHAR *key, ULONG klen, const PART *parts, ULONG np, UCHAR out[32]) { return Hash(gHmac, key, klen, parts, np, out); }

/* IEEE 802.11 KDF-SHA256 (12.7.1.7.2) */
static NTSTATUS Kdf256(const UCHAR *key, ULONG klen, const char *label, const UCHAR *ctx, ULONG clen, ULONG bits, UCHAR *out)
{
    UCHAR b[32];
    USHORT len = (USHORT)bits;
    ULONG bytes = (bits + 7) / 8, pos = 0;
    for (USHORT i = 1; pos < bytes; i++) {
        PART p[4] = { { &i, 2 }, { label, (ULONG)strlen(label) }, { ctx, clen }, { &len, 2 } };
        NTSTATUS st = Hmac(key, klen, p, 4, b);
        if (!NT_SUCCESS(st)) return st;
        ULONG n = min(32u, bytes - pos);
        RtlCopyMemory(out + pos, b, n);
        pos += n;
    }
    RtlSecureZeroMemory(b, sizeof(b));
    return STATUS_SUCCESS;
}

/* RFC 3394 unwrap; out gets len - 8 bytes */
static BOOLEAN AesUnwrap(const UCHAR kek[16], const UCHAR *in, ULONG len, UCHAR *out)
{
    if (len < 24 || len % 8) return FALSE;
    BCRYPT_KEY_HANDLE k = nullptr;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(gAes, &k, nullptr, 0, (PUCHAR)kek, 16, 0))) return FALSE;
    ULONG n = len / 8 - 1;
    UCHAR A[8], B[16], R[16];
    RtlCopyMemory(A, in, 8);
    RtlCopyMemory(out, in + 8, len - 8);
    BOOLEAN ok = TRUE;
    for (int j = 5; j >= 0 && ok; j--)
        for (ULONG i = n; i >= 1 && ok; i--) {
            ULONG64 t = (ULONG64)n * j + i;
            RtlCopyMemory(B, A, 8);
            for (int b = 0; b < 8; b++) B[7 - b] ^= (UCHAR)(t >> (8 * b));
            RtlCopyMemory(B + 8, out + (i - 1) * 8, 8);
            ULONG got = 0;
            ok = NT_SUCCESS(BCryptDecrypt(k, B, 16, nullptr, nullptr, 0, R, 16, &got, 0));
            RtlCopyMemory(A, R, 8);
            RtlCopyMemory(out + (i - 1) * 8, R + 8, 8);
        }
    BCryptDestroyKey(k);
    for (int b = 0; b < 8 && ok; b++) if (A[b] != 0xA6) ok = FALSE;
    RtlSecureZeroMemory(A, sizeof(A)); RtlSecureZeroMemory(B, sizeof(B)); RtlSecureZeroMemory(R, sizeof(R));
    return ok;
}

/* ---- OWE key agreement ---- */
struct OWE {
    BCRYPT_KEY_HANDLE Key;
    UCHAR Pub[32];               /* our x */
    UCHAR Pmk[32];
    UCHAR Ptk[48];               /* KCK 16 | KEK 16 | TK 16 */
    UCHAR ANonce[32], SNonce[32];
    UCHAR Replay[8];
    BOOLEAN PtkOk;
    UCHAR Rsn[40];               /* our RSN element (id, len, body), also M2's key data */
    UCHAR RsnLen;
    BOOLEAN Mfp;
};

static NTSTATUS OweKeyPair(OWE *o)
{
    NTSTATUS st = CryptoInit();
    if (!NT_SUCCESS(st)) return st;
    if (o->Key) { BCryptDestroyKey(o->Key); o->Key = nullptr; }
    if (!NT_SUCCESS(st = BCryptGenerateKeyPair(gEcdh, &o->Key, 256, 0))) return st;
    if (!NT_SUCCESS(st = BCryptFinalizeKeyPair(o->Key, 0))) return st;
    UCHAR blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
    ULONG n = 0;
    if (!NT_SUCCESS(st = BCryptExportKey(o->Key, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof(blob), &n, 0))) return st;
    RtlCopyMemory(o->Pub, blob + sizeof(BCRYPT_ECCKEY_BLOB), 32);
    return STATUS_SUCCESS;
}

/* apX: the AP's public x from its DH element */
static NTSTATUS OwePmk(OWE *o, const UCHAR *apX)
{
    UCHAR blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64], z[32], prk[32];
    auto *h = (BCRYPT_ECCKEY_BLOB *)blob;
    h->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    h->cbKey = 32;
    RtlCopyMemory(blob + sizeof(*h), apX, 32);
    if (!P256Y(apX, blob + sizeof(*h) + 32)) return STATUS_INVALID_PARAMETER;
    BCRYPT_KEY_HANDLE peer = nullptr;
    BCRYPT_SECRET_HANDLE sec = nullptr;
    NTSTATUS st = BCryptImportKeyPair(gEcdh, nullptr, BCRYPT_ECCPUBLIC_BLOB, &peer, blob, sizeof(blob), 0);
    if (NT_SUCCESS(st)) st = BCryptSecretAgreement(o->Key, peer, &sec, 0);
    ULONG n = 0;
    if (NT_SUCCESS(st)) st = BCryptDeriveKey(sec, BCRYPT_KDF_RAW_SECRET, nullptr, z, sizeof(z), &n, 0);
    if (sec) BCryptDestroySecret(sec);
    if (peer) BCryptDestroyKey(peer);
    /* the ECDH private key is single-use: gone once z exists (or the agreement failed) */
    if (o->Key) { BCryptDestroyKey(o->Key); o->Key = nullptr; }
    if (!NT_SUCCESS(st) || n != 32) { RtlSecureZeroMemory(z, sizeof(z)); return NT_SUCCESS(st) ? STATUS_INTERNAL_ERROR : st; }
    for (int i = 0; i < 16; i++) { UCHAR t = z[i]; z[i] = z[31 - i]; z[31 - i] = t; }   /* raw secret is little-endian */
    /* HKDF-Extract(salt = C | A | group, z), HKDF-Expand(prk, "OWE Key Generation", 32) */
    USHORT grp = 19;
    UCHAR salt[66];
    RtlCopyMemory(salt, o->Pub, 32); RtlCopyMemory(salt + 32, apX, 32); salt[64] = (UCHAR)grp; salt[65] = 0;
    PART p1[1] = { { z, 32 } };
    st = Hmac(salt, sizeof(salt), p1, 1, prk);
    static const char info[] = "OWE Key Generation";
    UCHAR one = 1;
    PART p2[2] = { { info, sizeof(info) - 1 }, { &one, 1 } };
    if (NT_SUCCESS(st)) st = Hmac(prk, 32, p2, 2, o->Pmk);
    RtlSecureZeroMemory(z, sizeof(z)); RtlSecureZeroMemory(prk, sizeof(prk));
    return st;
}

/* drop the key pair and every secret (PMK, PTK, nonces, replay counter) */
static void OweWipe(OWE *o)
{
    if (o->Key) BCryptDestroyKey(o->Key);
    RtlSecureZeroMemory(o, sizeof(*o));
}

/* ---- EAPOL-Key ---- */
#define KI_PAIRWISE 0x0008
#define KI_INSTALL  0x0040
#define KI_ACK      0x0080
#define KI_MIC      0x0100
#define KI_SECURE   0x0200
#define KI_ENCDATA  0x1000
/* offsets in the 802.1X frame (version byte = 0) */
#define EK_INFO   5
#define EK_REPLAY 9
#define EK_NONCE  17
#define EK_RSC    65
#define EK_MIC    81
#define EK_DLEN   97
#define EK_DATA   99

/* length of the 802.1X frame f per its own header (4 + body length), 0 if it does
   not fit in the fl received bytes or is too short for an EAPOL-Key frame;
   Ethernet padding past it is not covered by the MIC */
static ULONG EapolFrameLen(const UCHAR *f, ULONG fl)
{
    if (fl < 4) return 0;
    ULONG n = 4 + (((ULONG)f[2] << 8) | f[3]);
    return (n <= fl && n >= EK_DATA && f[1] == 3) ? n : 0;
}

static NTSTATUS EapolMic(const UCHAR *kck, UCHAR *f, ULONG len, UCHAR mic[16])
{
    UCHAR save[16], h[32];
    RtlCopyMemory(save, f + EK_MIC, 16);
    RtlZeroMemory(f + EK_MIC, 16);
    PART p[1] = { { f, len } };
    NTSTATUS st = Hmac(kck, 16, p, 1, h);
    RtlCopyMemory(f + EK_MIC, save, 16);
    RtlCopyMemory(mic, h, 16);
    return st;
}

static NTSTATUS OwePtk(OWE *o, const UCHAR *aa, const UCHAR *spa)
{
    UCHAR ctx[76];
    BOOLEAN aLow = memcmp(aa, spa, 6) < 0, nLow = memcmp(o->ANonce, o->SNonce, 32) < 0;
    RtlCopyMemory(ctx, aLow ? aa : spa, 6); RtlCopyMemory(ctx + 6, aLow ? spa : aa, 6);
    RtlCopyMemory(ctx + 12, nLow ? o->ANonce : o->SNonce, 32); RtlCopyMemory(ctx + 44, nLow ? o->SNonce : o->ANonce, 32);
    return Kdf256(o->Pmk, 32, "Pairwise key expansion", ctx, sizeof(ctx), 384, o->Ptk);
}

/* build an EAPOL-Key reply into e (Ethernet II); returns its length */
static ULONG EapolBuild(OWE *o, UCHAR *e, const UCHAR *ap, const UCHAR *me, UCHAR ver, USHORT info,
                        const UCHAR *nonce, const UCHAR *kd, USHORT kdLen)
{
    RtlZeroMemory(e, 14 + EK_DATA + kdLen);
    RtlCopyMemory(e, ap, 6); RtlCopyMemory(e + 6, me, 6); e[12] = 0x88; e[13] = 0x8E;
    UCHAR *f = e + 14;
    USHORT body = (USHORT)(EK_DATA - 4 + kdLen);
    f[0] = ver; f[1] = 3; f[2] = (UCHAR)(body >> 8); f[3] = (UCHAR)body;
    f[4] = 2;                                                       /* RSN descriptor */
    f[EK_INFO] = (UCHAR)(info >> 8); f[EK_INFO + 1] = (UCHAR)info;
    RtlCopyMemory(f + EK_REPLAY, o->Replay, 8);
    if (nonce) RtlCopyMemory(f + EK_NONCE, nonce, 32);
    f[EK_DLEN] = (UCHAR)(kdLen >> 8); f[EK_DLEN + 1] = (UCHAR)kdLen;
    if (kdLen) RtlCopyMemory(f + EK_DATA, kd, kdLen);
    UCHAR mic[16];
    EapolMic(o->Ptk, f, EK_DATA + kdLen, mic);
    RtlCopyMemory(f + EK_MIC, mic, 16);
    return 14 + EK_DATA + kdLen;
}

struct OWE_KEYS {
    UCHAR Gtk[32]; UCHAR GtkLen, GtkId; UCHAR Rsc[8]; BOOLEAN HaveGtk;
    UCHAR Igtk[16]; USHORT IgtkId; UCHAR Ipn[6]; BOOLEAN HaveIgtk;
    UCHAR Rsne[2 + 255]; USHORT RsneLen;             /* first RSNE in the key data (id, len, body) */
};

static void ParseKde(const UCHAR *d, ULONG n, OWE_KEYS *k)
{
    for (ULONG p = 0; p + 2 <= n; p += 2 + d[p + 1]) {
        if (d[p] == 0xDD && d[p + 1] == 0) break;                   /* padding */
        if (p + 2 + d[p + 1] > n) break;
        if (d[p] == 48 && !k->RsneLen) { k->RsneLen = (USHORT)(2 + d[p + 1]); RtlCopyMemory(k->Rsne, d + p, k->RsneLen); continue; }
        if (d[p] != 0xDD || d[p + 1] < 4 || d[p + 2] != 0x00 || d[p + 3] != 0x0F || d[p + 4] != 0xAC) continue;
        const UCHAR *v = d + p + 6;
        ULONG vl = d[p + 1] - 4;
        if (d[p + 5] == 1 && vl >= 2 + 16 && vl - 2 <= 32) {             /* GTK */
            k->GtkId = v[0] & 3; k->GtkLen = (UCHAR)(vl - 2); RtlCopyMemory(k->Gtk, v + 2, k->GtkLen); k->HaveGtk = TRUE;
        } else if (d[p + 5] == 9 && vl >= 2 + 6 + 16) {                  /* IGTK */
            k->IgtkId = (USHORT)(v[0] | (v[1] << 8)); RtlCopyMemory(k->Ipn, v + 2, 6); RtlCopyMemory(k->Igtk, v + 8, 16); k->HaveIgtk = TRUE;
        }
    }
}

/* check MIC and decrypt the key data of a received EAPOL-Key frame f (802.1X, len bytes
   = EapolFrameLen(), no padding) */
static BOOLEAN EapolOpen(OWE *o, UCHAR *f, ULONG len, OWE_KEYS *k)
{
    UCHAR mic[16];
    if (!NT_SUCCESS(EapolMic(o->Ptk, f, len, mic)) || memcmp(mic, f + EK_MIC, 16)) return FALSE;
    USHORT info = (USHORT)((f[EK_INFO] << 8) | f[EK_INFO + 1]);
    ULONG dl = (f[EK_DLEN] << 8) | f[EK_DLEN + 1];
    if (EK_DATA + dl > len) return FALSE;
    RtlZeroMemory(k, sizeof(*k));
    RtlCopyMemory(k->Rsc, f + EK_RSC, 8);
    if (!(info & KI_ENCDATA) || !dl) return TRUE;
    static UCHAR plain[512];                        /* worker thread only */
    if (dl > sizeof(plain) + 8) return FALSE;
    BOOLEAN ok = AesUnwrap(o->Ptk + 16, f + EK_DATA, dl, plain);
    if (ok) ParseKde(plain, dl - 8, k);
    RtlSecureZeroMemory(plain, sizeof(plain));
    if (!ok) RtlSecureZeroMemory(k, sizeof(*k));
    return ok;
}
