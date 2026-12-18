"""Run actual ArkTS transfer and batch methods in Node 24, substituting BLE and ImageKit."""
from pathlib import Path
import tempfile, subprocess
app=Path(__file__).resolve().parents[1]/'HarmonyBadge/entry/src/main/ets/pages'
def extract(file, key, indent=''):
    s=(app/(file+'.ets')).read_text()
    start=s.index(indent+key)
    end=s.index('\n'+indent+'}',start)
    return s[start:end+len(indent)+2]+'\n'
def method(file,key):
    return extract(file,key,'  ')
source = ''.join(extract('BadgeBle',key) for key in ['function numberField','function statusOf','function expectedAck'])
source+=extract('JpegFrame','export function jpegCrc32')
source+="""
import assert from 'node:assert/strict'
const FRAME_BYTES=434312
const jpegFrame=async()=>new Uint8Array(1000).buffer
class Client {
  connected=true; sending=false; selecting=true; selected=[5,6,7]; syncGeneration=1
  failure=''; log=[];counter=0;link={dat:{},mtu:247};ble=this
  prepareFrame=async()=>new ArrayBuffer(FRAME_BYTES)
  invalidatePreview=()=>{}
  rememberUpload=async()=>{}
  note=()=>{}
  listener={onState:()=>{},onProgress:()=>{}}
  reserve=()=>this.link
  check=()=>{}
  read=async()=> 'ST auth=1 kind=0 jpg=1 v=2 used=000007 avail=ffffff '+
      (this.failure==='missing'&&this.counter? '': 'slot='+this.counter)
  request=async(_s,cmd,ack)=>{
    this.log.push(cmd.split(',')[0])
    if(cmd.startsWith('S')){
      if(this.failure==='reject')throw Error('selection failed')
      this.counter=Number(cmd.slice(1))
    }
    return ack
  }
  transmit=async(s,dat,payload)=>{s.received=payload.byteLength}
"""+method('Index','async runBatch(')+method('BadgeBle','async command(')+method('BadgeBle','async upload(')+method('BadgeBle','private async transfer(')+"""
}
for(const failure of ['','reject','missing']){
 const m=new Client()
 m.failure=failure
 await m.runBatch(m.selected,[1,2,3])
 assert.deepEqual(m.log,['J1','C','J2','C','J3','C','S3'])
 assert.deepEqual(m.selected,[])
 assert.equal(m.batchResult.includes('切换未确认'),!!failure)
}
const m=new Client()
m.failure='missing'
await assert.rejects(m.upload(1,await m.prepareFrame()),/未确认展示/)
console.log('PASS batch and single selection checks')
"""
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)/'batch.mts'
    path.write_text(source)
    subprocess.run(['node',str(path)],check=True)
