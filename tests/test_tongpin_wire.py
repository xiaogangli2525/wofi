"""Run the actual phone codec in Node 24 and exchange bytes with the firmware C codec."""
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'HarmonyBadge/entry/src/main/ets/pages'
MAIN = next((ROOT / 'BadgeFirmware').glob('*/esp32/main'))

# No Harmony ImageKit dependency for the pure CRC function.
jpeg = (APP / 'JpegFrame.ets').read_text()
start = jpeg.index('export function jpegCrc32')
crc = jpeg[start:jpeg.index('\n}', start) + 2]
phone = (APP / 'TongpinWire.ets').read_text() + '\n' + crc + r"""
import assert from 'node:assert/strict'
const hex = (b) => Buffer.from(b).toString('hex')
const bytes = (s) => Uint8Array.from(Buffer.from(s, 'hex')).buffer
const offer = new CastOffer(0xf1234567, 57409, 'fe012345', 45822)
for (const size of [0, -1, 1.5, 262145]) {
  assert.throws(() => new CastOffer(1, size, '00000000'))
}
assert.throws(() => new CastOffer(0, 1, '00000000'))
assert.throws(() => new CastOffer(1, 1, 'notacrc!'))
for (const port of [0, 65536]) assert.throws(() => new CastOffer(1, 1, '00000000', port))
assert.throws(() => offer.response(5))
if (process.argv.length === 2) {
  console.log(hex(offer.announcement()))
  for (let status=0; status<=4; ++status) console.log(hex(offer.response(status)))
  const body = new Uint8Array(262144).fill(0x78)
  console.log(hex(new CastOffer(1, body.length, jpegCrc32(body.buffer)).announcement()))
} else {
  const receipts = new CastReceipts()
  let count = 0
  for (const arg of process.argv.slice(2)) {
    const req = bytes(arg)
    const id = offer.requestDevice(req)
    assert.equal(id, [0, 1, 65535, 65536, 0xfedcba98][count])
    assert.equal(offer.requestDevice(req.slice(0, 11)), undefined)
    for (const idx of [0, 4]) {
      const bad = req.slice(0)
      new Uint8Array(bad)[idx] ^= 1
      assert.equal(offer.requestDevice(bad), undefined)
    }
    for (const code of ['', '0000', '01', '02', '03', 'ff']) {
      assert.equal(receipts.record(id, bytes(code)), count)
    }
    assert.equal(receipts.record(id, bytes('00')), ++count)
    assert.equal(receipts.record(id, bytes('00')), count)
  }
  assert.equal(count, 5)
}
"""

badge = r"""
#include "tongpin_wire.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    uint8_t data[1 + 22 + 18 * 5 + 22];
    uint8_t *ann = data + 1; // exercise unaligned buffers
    assert(fread(ann, 1, sizeof(data)-1, stdin) == sizeof(data)-1);
    tp_offer_t o;
    for (size_t n=0; n<22; ++n) assert(!tp_parse_offer(ann,n,&o));
    for (int i=0; i<8; ++i) {
        ann[i] ^= 1;
        assert(!tp_parse_offer(ann,22,&o));
        ann[i] ^= 1;
    }
    const int offsets[] = {8, 12, 14};
    for (int i=0; i<3; ++i) {
        uint8_t bad[22];
        memcpy(bad,ann,22);
        memset(bad+offsets[i],0,i==1?2:4);
        assert(!tp_parse_offer(bad,22,&o));
    }
    assert(tp_parse_offer(ann+112,22,&o) && o.length == TP_MAX_JPEG);
    ann[112+14] = 1;
    assert(!tp_parse_offer(ann+112,22,&o));
    assert(tp_parse_offer(ann,22,&o));
    assert(o.session==0xf1234567 && o.port==45822 && o.length==57409 && o.crc==0xfe012345);
    uint8_t *resp = ann+22;
    for (int i=0; i<=4; ++i) assert((int)tp_parse_response(resp+i*18,18,&o)==i);
    for (int n=0; n<18; ++n) assert(tp_parse_response(resp,n,&o)==TP_INVALID);
    for (int i=0; i<18; ++i) {
        resp[i] ^= 0x80;
        assert(tp_parse_response(resp,18,&o)==TP_INVALID);
        resp[i] ^= 0x80;
    }
    uint32_t devices[] = {0, 1, 65535, 65536, 0xfedcba98};
    for (size_t i=0; i<5; ++i) {
        uint8_t req[TP_REQ_SIZE];
        tp_request(req,&o,devices[i]);
        assert(fwrite(req,1,sizeof(req),stdout)==sizeof(req));
    }
}
"""

with tempfile.TemporaryDirectory() as folder:
    path = Path(folder)
    (path / 'phone.mts').write_text(phone)
    (path / 'badge.c').write_text(badge)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(MAIN),
                    'badge.c', '-o', 'badge'], cwd=path, check=True)
    node = ['node', '--experimental-transform-types', 'phone.mts']
    frames = [bytes.fromhex(x) for x in subprocess.check_output(node, cwd=path, text=True).splitlines()]
    assert frames[0] == struct.pack('<4sBBBBIHII', b'BCC1', 1, 1, 1, 0, 0xf1234567, 45822, 57409, 0xfe012345)
    assert frames[1] == struct.pack('<4sBBHHII', b'BCR1', 0, 1, 466, 466, 57409, 0xfe012345)
    assert frames[-1][-4:] == struct.pack('<I', zlib.crc32(b'x' * 262144))
    requests = subprocess.check_output(['./badge'], cwd=path, input=b''.join(frames))
    assert len(requests) == 60
    subprocess.run(node + [requests[i:i+12].hex() for i in range(0,60,12)], cwd=path, check=True)
print('PASS: v1 phone/C wire round trip, malformed packets, CRC and five unique receipts')
