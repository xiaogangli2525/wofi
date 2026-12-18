"""Build a self-contained, offline example. This adapter never goes into firmware."""
from pathlib import Path
import base64, json, sys

root = Path(__file__).resolve().parents[1]
media = root/'HarmonyBadge/entry/src/main/resources/base/media'
art = [base64.b64encode((media/f'gojo_{n:02}.webp').read_bytes()).decode() for n in [1,3,6,9]]
adapter = """<script>
window.wofiDemo=true;
(()=>{
  const pictures=new Map();
  const art=ART_DATA;
  for(const [i,s] of art.entries()){
    const bytes=Uint8Array.from(atob(s),c=>c.charCodeAt(0));
    pictures.set(i+1,new Blob([bytes],{type:'image/webp'}));
  }
  const device={slot:1,battery:86,charging:0,brightness:70,mute:0,period:0,effects:32,seconds:600,available:16777215};
  let timer=0;
  window.fetch=async(path,opts)=>{
    const [api,q]=path.split('?');
    const fail=()=>new Response('conflict',{status:409});
    if(api==='/api/state'){
      const items=[];
      for(const [id,data] of pictures)items.push({id,crc:await checksum(data),jpeg:1});
      return new Response(JSON.stringify({...device,items}));
    }
    if(api==='/api/control'){
      const n=Number(q.slice(1));
      if(q[0]==='S'&&!pictures.has(n))return fail();
      device[{S:'slot',R:'period',B:'brightness',M:'mute',E:'effects'}[q[0]]]=n;
      if(q[0]==='R'){
        clearInterval(timer);
        if(n)timer=setInterval(()=>{
          const order=[...pictures.keys()];
          device.slot=order[(order.indexOf(device.slot)+1)%order.length];
          if(!edit&&!focus&&!busy){state.slot=device.slot;render()}
        },n*1000);
      }
      return new Response('OK demo');
    }
    const [n,hash]=q.split(','),id=Number(n),old=pictures.get(id);
    if(opts.method==='GET')return old?new Response(old):fail();
    if(api==='/api/remove'){
      if(!old||device.slot===id||pictures.size<=1||await checksum(old)!==hash)return fail();
      pictures.delete(id);
    }else if(api==='/api/image'&&!old&&await checksum(opts.body)===hash){
      pictures.set(id,opts.body);
    }else return fail();
    return new Response('OK demo');
  };
})();
</script>""".replace('ART_DATA', json.dumps(art))
doc=(root/'clients/web/console.html').read_text().replace('<!-- TEST_ADAPTER -->',adapter)
doc=doc.replace('图片只发送到当前吧唧。按设备电源键返回展示，热点到期自动关闭。','离线体验版 · 不连接真实设备，刷新页面会清空本次操作。')
dest=Path(sys.argv[1] if len(sys.argv)>1 else 'WoFi-Demo.html')
dest.write_text(doc)
