import os
import subprocess
import sys
from pathlib import Path

if diagnostic := os.environ.get('PROBE_ERROR'):
    sys.exit(diagnostic)

rows = '''0;;instructions:u;0;100.00;;
12;;branches:u;0;100.00;;
2;;branch-misses:u;0;100.00;;
<not counted>;;cache-references:u;0;0.00;;
<not supported>;;cache-misses:u;0;100.00;;
'''
if 'ALL_SUPPORTED' in os.environ:
    rows = rows.replace('<not counted>', '9').replace('<not supported>', '3')
if 'MISSING_ROW' in os.environ:
    rows = rows.splitlines(keepends=True)[0]
if '-o' in sys.argv:
    Path(sys.argv[sys.argv.index('-o') + 1]).write_text(rows)
else:
    sys.stderr.write(rows)
sys.exit(subprocess.run(sys.argv[sys.argv.index('--') + 1:]).returncode)
