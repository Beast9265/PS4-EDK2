#!/usr/bin/env python3
"""Make the WDK/SDK NuGet headers usable on a case-sensitive file system.

Windows headers include each other with whatever case the author typed
("DriverSpecs.h" for driverspecs.h).  For every #include name that does not
exist with that exact case in an include directory but does exist with
another case, add a symlink with the spelling that is asked for.

    python3 wdk-fixcase.py DIR [DIR...]
"""
import os, re, sys

dirs = [os.path.abspath(d) for d in sys.argv[1:]]
inc = re.compile(rb'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)
lower = {}                                  # dir -> {lowercase relpath: real relpath}
for d in dirs:
    m = {}
    for root, _, files in os.walk(d):
        for f in files:
            rel = os.path.relpath(os.path.join(root, f), d)
            m[rel.lower()] = rel
    lower[d] = m

wanted = set()
for d in dirs:
    for root, _, files in os.walk(d):
        for f in files:
            if f.lower().endswith(('.h', '.hpp', '.inl', '.idl')):
                with open(os.path.join(root, f), 'rb') as fh:
                    for n in inc.findall(fh.read()):
                        wanted.add(n.decode('latin-1').replace('\\', '/'))

made = 0
for name in sorted(wanted):
    for d in dirs:
        p = os.path.join(d, name)
        if os.path.exists(p):
            break
        real = lower[d].get(name.lower())
        if real:
            os.makedirs(os.path.dirname(p), exist_ok=True)
            os.symlink(os.path.relpath(os.path.join(d, real), os.path.dirname(p)), p)
            made += 1
            break
print(f"{made} case links")
