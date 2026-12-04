import subprocess
from pathlib import Path
subprocess.run(['./demo'], check=True)
lines=Path('orders.log').read_text().splitlines()
books=sum(x.startswith('BOOK ') for x in lines)
cancels=sum(x.startswith('CANCEL ') for x in lines)
print(f'MQ log: BOOK={books}/51 CANCEL={cancels}/1')
if (books,cancels)!=(51,1):
    print('WARNING: nonblocking MQ dropped events; shared memory remains authoritative')
