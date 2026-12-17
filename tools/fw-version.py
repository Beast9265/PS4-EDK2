"""Emit validated EDK II build macros for a release tag or local build."""
import datetime
import re
import sys

name = sys.argv[1]
if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9.+-]{0,62}", name):
    sys.exit("Invalid firmware version (use up to 63 ASCII tag characters)")
match = re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)(?:[-+].+)?", name)
major, minor, patch = map(int, match.groups()) if match else (0, 0, 0)
if major >= 255 or minor >= 255 or patch > 65535:
    sys.exit("Version exceeds the firmware revision field")
print("PS4_VERSION=" + name)
print(f"PS4_REVISION=0x{major:02X}{minor:02X}{patch:04X}")
print("PS4_DATE=" + datetime.datetime.now(datetime.timezone.utc).strftime("%m/%d/%Y"))
