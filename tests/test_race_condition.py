import subprocess
from pathlib import Path
import tempfile
import sys
exe = Path(sys.argv[1] if len(sys.argv)>1 else './demo').resolve()
if not exe.exists() and len(sys.argv)==1:
    exe=Path('build/demo').resolve()
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([str(exe)],cwd=tmp,check=True,timeout=60)
    lines=Path(tmp,'orders.log').read_text().splitlines()
    assert len(lines)==100
    assert [int(x.split()[1]) for x in lines]==list(range(1,101))
    assert all(x.startswith('BOOK ') for x in lines)
print('journal logging PASS')
