#!/usr/bin/env bash
# Firmware TPM EK certificate authority (Ps4Pkg/TpmCa), made once.
#   root.crt     "42EDK II fTPM Root CA"     - its key stays in private/ on this machine only
#   issuing.crt  "42EDK II fTPM EK Issuing CA" - signed by the root; its key goes into the
#                firmware (Ps4TpmCore signs each console's EK certificate with it)
# The TPM has no hardware secret, so the issuing key can be read out of the firmware:
# an EK certificate from this CA only says "a TPM made by this firmware".
set -e
D=$(cd "$(dirname "$0")/../Ps4Pkg/TpmCa" && pwd)
mkdir -p "$D/private"
[ -f "$D/.gitignore" ] || echo private/ > "$D/.gitignore"
cd "$D"
if [ ! -f private/root.key ]; then
  openssl req -new -x509 -newkey rsa:3072 -sha256 -days 9125 -nodes -keyout private/root.key \
    -subj "/O=42EDK II/CN=42EDK II fTPM Root CA" \
    -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" \
    -outform DER -out root.crt
fi
if [ ! -f private/issuing.key ]; then
  openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -outform DER -out private/issuing.key
  openssl req -new -key private/issuing.key -keyform DER -subj "/O=42EDK II/CN=42EDK II fTPM EK Issuing CA" -out private/issuing.csr
  openssl x509 -req -in private/issuing.csr -CA root.crt -CAform DER -CAkey private/root.key -sha256 -days 9125 \
    -set_serial 0x$(openssl rand -hex 8) \
    -extfile <(printf "basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid\n") \
    -outform DER -out issuing.crt
  rm -f private/issuing.csr
fi
openssl x509 -inform DER -in issuing.crt -noout -subject -issuer
