#!/usr/bin/env bash
# Secure Boot and Custom Kernel Signers (CKS) key set for 42EDK II, made once.
#
#   PS4PK.crt         "42EDK II PS4 Platform Key"     PK.  Replaces the old PS4PK.crt.
#   PS4KEK.crt        "42EDK II PS4 KEK"              KEK, issued by the PK.  Signs SiPolicy.p7b.
#   PS4DrvRoot.crt    "42EDK II Driver Root CA"       The CKS signer that SiPolicy trusts.
#   PS4DrvSign.crt    "42EDK II Driver Signing"       Issued by the root.  Signs .sys and .cat.
#
# Every private key is written to private/, encrypted with AES-256 (PKCS#8, PBKDF2).
# The script asks for each passphrase once and keeps it only in memory while it runs.
# PK, KEK and the driver root CA are root keys.  Move them offline after running this
# (encrypted USB or HSM, two copies).  Keep only private/PS4DrvSign.pfx on the build machine.
#
# Key sizes: RSA 4096 for every key by default.  Override with PK_BITS, KEK_BITS, ROOT_BITS, SIGN_BITS
# (for example KEK_BITS=2048) if a real-device test shows that a component rejects 4096.
set -euo pipefail
umask 077

PK_BITS=${PK_BITS:-4096}
KEK_BITS=${KEK_BITS:-4096}
ROOT_BITS=${ROOT_BITS:-4096}
SIGN_BITS=${SIGN_BITS:-4096}
O="42EDK II"

D=$(cd "$(dirname "$0")/../Ps4Pkg/SecureBootKeys" && pwd)
P="$D/private"
mkdir -p "$P"
[ -f "$D/.gitignore" ] || echo private/ > "$D/.gitignore"
cd "$D"

for k in PS4PK PS4KEK PS4DrvRoot PS4DrvSign; do
  if [ -e "$P/$k.key" ]; then
    echo "private/$k.key already exists: refusing to overwrite. Move the old key set away first." >&2
    exit 1
  fi
done

serial() { echo "0x$(openssl rand -hex 16)"; }

# Every passphrase is asked for once, up front, and kept only in this shell's memory.  OpenSSL reads it from a
# pipe (file:/dev/fd/N): never a command-line argument, never a file on disk.
askpw() {  # name prompt
  local a b
  while :; do
    printf '%s: ' "$2" >&2; IFS= read -rs a; echo >&2
    printf 'Again: ' >&2; IFS= read -rs b; echo >&2
    if [ "$a" != "$b" ]; then echo "  Not the same. Once more." >&2
    elif [ ${#a} -lt 16 ]; then echo "  At least 16 characters, please." >&2
    else break; fi
  done
  printf -v "PW_$1" '%s' "$a"
}
pw() { local v="PW_$1"; printf '%s' "${!v}"; }

echo "One passphrase per key, each one different (a password manager's random ones are best)."
echo "Typing or pasting shows nothing.  Save each in your password manager before you enter it."
askpw PS4PK      "Passphrase for the platform key (PS4PK)"
askpw PS4KEK     "Passphrase for the KEK (PS4KEK)"
askpw PS4DrvRoot "Passphrase for the driver root CA (PS4DrvRoot)"
askpw PS4DrvSign "Passphrase for the driver signing key (PS4DrvSign)"
askpw PFX        "Passphrase for PS4DrvSign.pfx (goes into CI as PS4_SIGN_PFX_PASSWORD)"

genkey() {  # name bits
  echo ">> $1: RSA $2"
  openssl genpkey -algorithm RSA -pkeyopt "rsa_keygen_bits:$2" -aes-256-cbc \
    -pass file:<(pw "$1") -out "$P/$1.key"
}

selfsign() {  # name cn days ext
  openssl req -new -x509 -key "$P/$1.key" -passin file:<(pw "$1") -sha256 -days "$3" -set_serial "$(serial)" \
    -subj "/O=$O/CN=$2" -extensions v3 \
    -config <(printf "[req]\ndistinguished_name=dn\n[dn]\n[v3]\n%b" "$4") \
    -outform DER -out "$1.crt"
}

issue() {  # name cn days issuer ext
  openssl req -new -key "$P/$1.key" -passin file:<(pw "$1") -subj "/O=$O/CN=$2" -out "$P/$1.csr"
  openssl x509 -req -in "$P/$1.csr" -CA "$4.crt" -CAform DER -CAkey "$P/$4.key" -passin file:<(pw "$4") \
    -sha256 -days "$3" -set_serial "$(serial)" -extfile <(printf "%b" "$5") \
    -outform DER -out "$1.crt"
  rm -f "$P/$1.csr"
}

ROOT_EXT="basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign,digitalSignature\nsubjectKeyIdentifier=hash\n"

# Platform Key, 20 years
[ -f PS4PK.crt ] && mv PS4PK.crt "$P/PS4PK.old.crt"
genkey PS4PK "$PK_BITS"
selfsign PS4PK "42EDK II PS4 Platform Key" 7300 "$ROOT_EXT"

# KEK, issued by the PK, 20 years
genkey PS4KEK "$KEK_BITS"
issue PS4KEK "42EDK II PS4 KEK" 7300 PS4PK \
  "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid\n"

# Driver root CA, 20 years; only issues signing certificates
genkey PS4DrvRoot "$ROOT_BITS"
selfsign PS4DrvRoot "42EDK II Driver Root CA" 7300 \
  "basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\n"

# Driver signing certificate, 3 years; renew with the root, the policy stays valid
genkey PS4DrvSign "$SIGN_BITS"
issue PS4DrvSign "42EDK II Driver Signing" 1095 PS4DrvRoot \
  "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=critical,codeSigning\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid\n"

# PFX for signtool: signing key + chain, AES-256
echo ">> PS4DrvSign.pfx"
openssl pkcs12 -export -inkey "$P/PS4DrvSign.key" -passin file:<(pw PS4DrvSign) -passout file:<(pw PFX) \
  -in <(openssl x509 -inform DER -in PS4DrvSign.crt) \
  -certfile <(openssl x509 -inform DER -in PS4DrvRoot.crt) \
  -keypbe AES-256-CBC -certpbe AES-256-CBC -macalg sha256 \
  -name "42EDK II Driver Signing" -out "$P/PS4DrvSign.pfx"

unset PW_PS4PK PW_PS4KEK PW_PS4DrvRoot PW_PS4DrvSign PW_PFX
for c in PS4PK PS4KEK PS4DrvRoot PS4DrvSign; do
  openssl x509 -inform DER -in "$c.crt" -noout -subject -issuer -enddate | paste -sd' ' -
  openssl x509 -inform DER -in "$c.crt" -noout -fingerprint -sha256
done
echo "Done.  Back up private/ offline now; PS4PK, PS4KEK and PS4DrvRoot keys should leave this machine."
