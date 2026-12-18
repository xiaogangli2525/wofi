// Stand in for NetworkKit with real IPv4 UDP and TCP, no external interface.
import dgram from 'node:dgram'
import net from 'node:net'
import {readFileSync} from 'node:fs'
import {spawn} from 'node:child_process'
import {randomUUID} from 'node:crypto'
import assert from 'node:assert/strict'
import {setTimeout as sleep} from 'node:timers/promises'
const util={generateRandomUUID:randomUUID}
const connection={
  NetBearType:{BEARER_WIFI:1},
  getDefaultNetSync:()=>({}),
  getNetCapabilitiesSync:()=>({bearerTypes:mode==='reveal'?[1]:[0]}),
  getConnectionPropertiesSync:()=>({linkAddresses:[{address:{address:'192.168.5.33'},prefixLength:28}]})
}
let corrupt=false, mode='', sent=0
const socket={
  constructTCPSocketServerInstance(){
    const server=net.createServer()
    return {
      listen:({port})=>new Promise((ok,fail)=>server.once('error',fail).listen(port,'127.0.0.1',ok)),
      getLocalAddress:async()=>server.address(),
      close:async()=>{server.close()},
      on(name,fn){
        assert.ok(server.listening)
        if(name!=='connect') {server.on(name,fn);return}
        server.on('connection',s=>{
          s.setNoDelay(true)
          const client={
            on(event,cb){
              if(event!=='message') {s.on(event,cb);return}
              s.on('data',buf=>{
                // Deliver a request in three fragments.
                const parts=buf.length===12?[buf.subarray(0,1),buf.subarray(1,9),buf.subarray(9)]:[buf]
                for(const part of parts) cb({message:Uint8Array.from(part).buffer})
              })
            },
            close:async()=>s.end(),
            async send({data}){
              const b=Buffer.from(new Uint8Array(data))
              if (b.length>18) {
                sent++
                if(corrupt) {b[40]^=1;corrupt=false}
              }
              s.write(b.subarray(0,1))
              if(b.length>1){await sleep(2);s.write(b.subarray(1))}
            }
          }
          fn(client)
        })
      }
    }
  },
  constructUDPSocketInstance(){
    const udp=dgram.createSocket('udp4')
    return {
      on:(name,fn)=>udp.on(name,fn),
      bind:({port})=>new Promise((ok,fail)=>udp.once('error',fail).bind(port,'127.0.0.1',ok)),
      setExtraOptions:async()=>udp.setBroadcast(true),
      close:async()=>udp.close(),
      async send({data,address}){
        assert.ok(address.address==='255.255.255.255'||(mode==='reveal' && address.address==='192.168.5.47'))
        // Duplicate the broadcast on local loopback only, one IP per receiver.
        for(let i=2;i<=6;i++)udp.send(new Uint8Array(data),address.port,'127.0.0.'+i)
      }
    }
  }
}
// SOURCE
const jpeg=Uint8Array.from(readFileSync('demo.jpg')).buffer
for(mode of ['instant','reveal','cancel','decode','retry']) {
  const n=mode==='instant'||mode==='reveal'?5:1
  const kids=[]
  for(let i=2;i<2+n;i++){
    const child=spawn('./badge',[String(i),mode],{stdio:'inherit'})
    kids.push(new Promise(resolve=>child.on('exit',code=>resolve(code))))
  }
  let state, shown=false
  assert.equal(subnetBroadcast(),mode==='reveal'?'192.168.5.47':'255.255.255.255')
  const staged=mode==='reveal'||mode==='cancel'
  corrupt=mode==='retry';sent=0
  const cast=new WifiCast(jpeg,staged,v=>{state=v})
  await cast.start()
  for(let j=0;j<600;j++){
    if(staged&&state?.ready===n&&!shown){
      assert.equal(state.count,0)
      shown=true
      if(mode==='cancel') cast.stop()
      else cast.show()
    }
    if(state?.count===n || state?.phase==='done'||(mode==='decode'&&state?.errors))break
    await sleep(10)
  }
  const codes=await Promise.all(kids)
  cast.stop(true)
  assert.deepEqual(codes,Array(n).fill(0))
  assert.equal(state.phase,'done')
  assert.equal(state.count,(mode==='cancel'||mode==='decode')?0:n)
  assert.equal(sent,mode==='retry'?2:n)
  console.log('PASS',mode,'sent',sent,'receipts',state.count)
  await sleep(70)
}
