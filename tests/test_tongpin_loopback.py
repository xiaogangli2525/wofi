"""Linux loopback test. Needs Python/Pillow, cc, pthreads and Node 24."""
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory
from PIL import Image

tests=Path(__file__).resolve().parent
app=tests.parent/'HarmonyBadge/entry/src/main/ets/pages'
fw=next((tests.parent/'BadgeFirmware').glob('*/esp32'))
main=fw/'main'
muse=fw/'components/muse'

with TemporaryDirectory() as tmp:
    work=Path(tmp)
    # Substitute chip calls and UI at the boundary only.
    body=(main/'tongpin.c').read_text()
    (work/'tongpin.c').write_text('\n'.join(line for line in body.splitlines()
        if not line.startswith('#include "') or 'tongpin_wire.h' in line))
    subprocess.run(['cc','-std=gnu11','-Wall','-Wextra','-Werror','-pthread',
                    '-I',tmp,'-I',str(muse),'-I',str(main),str(tests/'tongpin_host.c'),
                    '-o',str(work/'badge')],check=True)
    jpeg=(app/'JpegFrame.ets').read_text()
    start=jpeg.index('export function jpegCrc32')
    crc=jpeg[start:jpeg.index('\n}',start)+2]
    cast=(app/'WifiCast.ets').read_text()
    source=crc+'\n'+(app/'TongpinWire.ets').read_text()+'\n'+'\n'.join(
        line for line in cast.splitlines() if not line.startswith('import '))
    (work/'session.mts').write_text((tests/'tongpin_loopback.mts').read_text().replace('// SOURCE',source))
    Image.effect_noise((466,466),65).convert('RGB').save(work/'demo.jpg',quality=80)
    subprocess.run(['node','--experimental-transform-types','session.mts'],cwd=tmp,check=True,timeout=40)
