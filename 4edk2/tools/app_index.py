"""Sign a channel-specific 42EDK II application and firmware index."""
import hashlib
import pathlib
import subprocess
import sys
import tempfile

def openssl(*args):
    return subprocess.check_output(['openssl', *args])

def public(der, header):
    if len(der) != 44 or der[:12] != bytes.fromhex('302a300506032b6570032100'):
        raise ValueError('expected an Ed25519 release key')
    header.write_text('static const unsigned char kReleaseKey[32] = {' +
                      ','.join(map(str, der[12:])) + '};\n')

def sign(key, root, channel):
    line, title = (root / '42edk2-update-v2.txt').read_bytes().splitlines()
    fields = line.split()
    if len(fields) != 7 or fields[0] != b'42EDK2-2':
        raise ValueError('invalid package manifest')
    data = (root / '42edk2.self').read_bytes()
    if not 0 < len(data) <= 16777216:
        raise ValueError('invalid application size')
    fields[0] = b'42EDK2-APP-1/' + channel.encode('ascii')
    fields[5:] = [str(len(data)).encode(), hashlib.sha256(data).hexdigest().encode()]
    text = b' '.join(fields) + b'\n' + title + b'\n'
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp) / 'index'
        path.write_bytes(text)
        sig = openssl('pkeyutl', '-sign', '-inkey', key, '-rawin', '-in', path)
    if len(sig) != 64 or len(text) > 512:
        raise ValueError('invalid signed index')
    (root / '42edk2-app-v1.bin').write_bytes(sig + text)

if __name__ == '__main__':
    mode, key, path, *extra = sys.argv[1:]
    if mode == 'public':
        public(openssl('pkey', '-in', key, '-pubout', '-outform', 'DER'), pathlib.Path(path))
    elif mode == 'header':
        public(pathlib.Path(key).read_bytes(), pathlib.Path(path))
    elif mode == 'sign':
        sign(key, pathlib.Path(path), *extra)
    else:
        sys.exit('expected public or sign')
