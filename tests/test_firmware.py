"""Exercise actual gallery, JPEG header, API handlers and controls with fake IDF I/O."""
import os, subprocess, tempfile, re
from pathlib import Path
root = Path(__file__).resolve().parents[1]
fw = next((root/'BadgeFirmware').glob('*/esp32'))
muse = fw/'components/muse'
main = fw/'main'
def source(path):
    text=path.read_text()
    return re.sub(r'^#include .+$','',text,flags=re.M)
gallery=source(muse/'muse_gallery.c')
api=source(main/'wofi_web.c').split('static bool start_http(')[0]
jpeg=source(main/'badge_jpeg.c').split('static UINT jpeg_input')[0]
jpeg+='''typedef unsigned UINT;
typedef struct { void *device; } JDEC;
typedef struct { unsigned left, right, top, bottom; } JRECT;
'''
jpeg+='static UINT jpeg_output'+source(main/'badge_jpeg.c').split('static UINT jpeg_output')[1].split('/* Caller owns')[0]
control=source(main/'badge_control.c')
with tempfile.TemporaryDirectory() as folder:
    p=Path(folder)
    (p/'test.c').write_text((root/'tests/host.h').read_text()+'\n'+jpeg+gallery+control+api+
        (root/'tests/handlers.c').read_text())
    subprocess.run(['cc','-std=gnu11','-Wall','-Werror','-Wno-unused-function',
        '-Wno-unused-variable','-Wno-unused-but-set-variable','-I',str(muse),
        str(p/'test.c'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
