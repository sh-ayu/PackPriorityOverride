import re
from pathlib import Path

src = Path(__file__).with_name('exports.txt')
names = []
with open(src, encoding='utf-8', errors='replace') as f:
    for line in f:
        m = re.match(r'\s*\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)', line)
        if m:
            names.append(m.group(1))
print('exports:', len(names))
print('sample:', names[:3])
with open(
    Path(__file__).with_name('LeviLamina.def'),
    'w',
    encoding='ascii',
) as f:
    f.write('LIBRARY LeviLamina\nEXPORTS\n')
    for n in names:
        f.write(n + '\n')

