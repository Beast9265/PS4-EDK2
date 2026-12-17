#!/usr/bin/env python3
"""Add the PS4 GPU (Liverpool, 1002:9923) to AMD's Windows display INF.

Liverpool is a Sea Islands (GCN 2) APU - Linux amdgpu runs it as
CHIP_LIVERPOOL|AMD_IS_APU next to Kaveri - so it gets the Kaveri desktop
install section.  Only the INF changes; the driver binaries keep AMD's
signatures.  The catalog is rebuilt and test-signed on the PS4
(install-gpu.ps1).

    python3 patch-inf.py <AMD WT6A_INF dir> <out dir>
"""
import os, shutil, sys

src, out = sys.argv[1], sys.argv[2]
inf = 'U0382934.inf'
if os.path.exists(out):
    shutil.rmtree(out)
shutil.copytree(src, out, symlinks=False)

p = os.path.join(out, inf)
t = open(p, 'rb').read().decode('ascii')
sec = '[ATI.Mfg.NTamd64.10.0...16299]\r\n'
assert sec in t, 'models section not found'
line = '"%AMD9923.1%" = ati2mtag_Kaveri_Desktop, PCI\\VEN_1002&DEV_9923&SUBSYS_99231002\r\n'
line += '"%AMD9923.1%" = ati2mtag_Kaveri_Desktop, PCI\\VEN_1002&DEV_9923\r\n'
t = t.replace(sec, sec + line, 1)
s = '[Strings]\r\n'
assert s in t
t = t.replace(s, s + 'AMD9923.1 = "AMD Radeon PS4 Liverpool (Kaveri path)"\r\n', 1)
open(p, 'wb').write(t.encode('ascii'))
# the AMD catalog no longer matches the INF: install-gpu.ps1 makes a new
# one under a plain name
old = 'CatalogFile=U0382934.CAT' + chr(13) + chr(10)
assert old in t
t = t.replace(old, 'CatalogFile=ps4amd.cat' + chr(13) + chr(10), 1)
open(p, 'wb').write(t.encode('ascii'))
os.remove(os.path.join(out, 'u0382934.cat'))
print('patched', p)
