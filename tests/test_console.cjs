const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm');
const {createCanvas,Image}=require('@napi-rs/canvas');
// Minimal DOM, real canvas codec. Run from the repository root with Node 24.
const doc=fs.readFileSync(process.argv[2] || 'WoFi-Demo.html','utf8');
const objects=new Map();let serial=0;
class El {
 constructor(){this.children=[];this.style={};this.classList={toggle(){}};this.value='';this.options=[]}
 replaceChildren(...args){this.children=args;this.options=args;this.value=args[0]?.value??''}
 add(e){this.options.push(e)}
 append(...els){this.children.push(...els);this.firstChild=this.children[0]}
 setAttribute(k,v){this[k]=v}
 scrollIntoView(){}
}
const ids={};for (const m of doc.matchAll(/ id="(\w+)"/g))ids[m[1]]=new El();
ids.zoom.value='1';
let screen=createCanvas(466,466);ids.face.getContext=()=>screen.getContext('2d');ids.face.toBlob=(cb,t,q)=>cb(new Blob([screen.toBuffer(t,Math.round(q*100))],{type:t}));
const c=vm.createContext({window:null,document:{getElementById:k=>ids[k],createElement:tag=>tag==='canvas'?createCanvas(1,1):new El()},Option:class{constructor(t,v){this.value=String(v)}},Blob,Response,AbortController,atob,Uint8Array,confirm:()=>true,URL:{createObjectURL(bl){objects.set(++serial,bl);return serial},revokeObjectURL(k){objects.delete(k)}},Image:class extends Image{
 set src(id){this.local=id;objects.get(id).arrayBuffer().then(b=>{super.src=Buffer.from(b)})}
 get src(){return this.local}
},setTimeout,clearTimeout,setInterval:()=>1,clearInterval(){},console,performance,innerWidth:390});
c.window=c;
for(let m of doc.matchAll(/<script>([\s\S]*?)<\/script>/g)) vm.runInContext(m[1],c);
let ev=s=>vm.runInContext(s,c);
async function until(s){for(let t=0;t<200;t++){if(ev(s))return;await new Promise(r=>setTimeout(r,10))}throw Error(s+' '+ids.message.textContent)}
(async()=>{
 await until('!busy && images.size===4');
 // An OK alone must not override a contradictory state readback.
 const adapter=c.fetch;
 c.fetch=async(p,o)=>p==='/api/control?E51'?new Response('OK effects 51'):adapter(p,o);
 await ids.fxPreset.onclick();
 assert.equal(ev('state.effects'),32);
 assert.equal(ids.message.className,'bad');
 assert.match(ids.message.textContent,/未确认/);
 assert.equal(ids.fx1['aria-pressed'],'false');
 c.fetch=adapter;
 await ids.fxPreset.onclick();assert.equal(ev('state.effects'),51);
 await ids.fx4.onclick();await ids.fx8.onclick();assert.equal(ev('state.effects'),63);
 const firstFrame=screen.toBuffer('image/png');
 await new Promise(r=>setTimeout(r,180));
 assert(!screen.toBuffer('image/png').equals(firstFrame));
 await ids.fxOff.onclick();await until('!fxTimer && state.effects===32');
 await ids.fxAll.onclick();assert.equal(ev('state.effects'),63);
 await ids.fxOff.onclick();await until('!fxTimer && state.effects===32');
 let real=c.fetch,log=[];
 c.fetch=async(p,o)=>{if(o.method==='POST')log.push(p);
 if(p==='/api/control?S6')return new Response('busy',{status:409});
 const r=await real(p,o);
 if(o.method==='POST'&&p.startsWith('/api/image?5,'))throw TypeError("reply lost");
 return r};
 for(let i=5;i<=6;i++){
 ids.file.files=[new Blob([fs.readFileSync('HarmonyBadge/entry/src/main/resources/base/media/gojo_0'+i+'.webp')])];
 await ids.file.onchange();assert(ev('!!edit'));ids.zoom.value='1.5';ids.zoom.oninput();
 await ids.send.onclick();assert.equal(ev('state.items.length'),i);assert.equal(ev('state.slot'),5);
 assert(ids.message.textContent.includes(i===5?'已保存并选中':'无需重发'),ids.message.textContent)
 }
 await ids.refresh.onclick();await until('images.size===6');
 await ids.mute.onclick();await ids.brightness.onchange({target:{value:'78'}});await ids.period.onchange({target:{value:'10'}});
 assert(ev('state.mute===1 && state.period===10 && state.brightness===78'));
 ids.tiles.children[4].onclick();assert(ids.remove.disabled);
 ids.tiles.children[0].onclick();await ids.remove.onclick();assert.equal(ev('state.items.length'),5);
 assert.equal(log.filter(p=>p.startsWith('/api/image')).length,2);
 // A failing preview must neither disable controls nor stop the rest of the gallery.
 let retries=0;
 const failure=ev("new TypeError('preview unavailable')");
 c.fetch=async(p,o)=>{
   if(p.startsWith('/api/image?2,')){retries++;throw failure}
   return real(p,o);
 };
 await until('images.size===5');
 ev('for(const img of images.values())URL.revokeObjectURL(img.src);images.clear()');
 await ids.refresh.onclick();await until('images.size===4');
 assert.equal(retries,2);
 assert(ev('connected && !busy'));
 c.fetch=real;
 await ids.refresh.onclick();await until('images.size===5');
 console.log('PASS actual canvas crop / JPEG / readback, missing upload response, rejected select, switches and deletion',log)
})().catch(e=>{console.error(e);process.exitCode=1})
