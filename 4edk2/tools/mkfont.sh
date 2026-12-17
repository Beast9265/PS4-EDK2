#!/bin/sh
# Builds assets/fonts/NotoSansJP-{Regular,Medium}.otf: Noto Sans CJK JP
# (SIL OFL 1.1) cut down to the glyphs the app can show - printable ASCII,
# Latin-1, kana, common punctuation/symbols and every character used in
# any source file under src/.  Needs fontTools (pip install fonttools).
#   tools/mkfont.sh [/path/to/NotoSansCJK-Regular.ttc] [/path/to/NotoSansCJK-Medium.ttc]
set -e
cd "$(dirname "$0")/.."
REG=${1:-/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc}
MED=${2:-/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc}
PY=${PYTHON:-python3}
TEXT=$($PY -c "
import glob
s=''.join(open(f,encoding='utf-8').read() for f in glob.glob('src/**/*.[ch]*',recursive=True))
print(''.join(sorted(set(c for c in s if ord(c)>126))))")
UNI="U+0020-007E,U+00A0-00FF,U+2010-2027,U+2190-2193,U+2715,U+25A1,U+25CB,U+25B3,U+3000-30FF,U+FF01-FF5E"
mkdir -p assets/fonts
for W in Regular:$REG Medium:$MED; do
  N=${W%%:*}; F=${W#*:}
  $PY -m fontTools.subset "$F" --font-number=0 --unicodes="$UNI" --text="$TEXT" \
      --layout-features='kern,palt' --no-hinting --desubroutinize \
      --name-IDs='*' --output-file=assets/fonts/NotoSansJP-$N.otf
done
cp tools/OFL.txt assets/fonts/LICENSE-OFL.txt 2>/dev/null || true
ls -l assets/fonts
