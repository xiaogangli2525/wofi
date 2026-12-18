import { photoAccessHelper } from '@kit.MediaLibraryKit'
import { fileIo as fs, fileUri } from '@kit.CoreFileKit'
import { image } from '@kit.ImageKit'
import { WifiCast, CastView } from './WifiCast'
import { encodeFrame } from './JpegFrame'
import { http } from '@kit.NetworkKit'
import { util } from '@kit.ArkTS'
import { abilityAccessCtrl } from '@kit.AbilityKit'
import { BadgeBle, BadgeDevice, BadgeStatus, BadgeListener, PictureMeta } from './BadgeBle'
import { GalleryCache } from './GalleryCache'
import { defaultModel, defaultUrl, endpoint, readService, storeService, forgetService } from './AiVault'

interface NearbyWifi { name:string; signal:number; secure:boolean }
PersistentStorage.persistProp('badgeIntervalSeconds',6)
interface GeneratedImage { b64_json?: string }
interface ImageResponse { data?: GeneratedImage[] }
interface ApiIssue { message?: string; code?: string; param?: string; type?: string; request_id?: string }
interface ApiFailure { error?: ApiIssue|string; message?: string; detail?: string; request_id?: string }

function describeFailure(status:number, body:string, key:string):string {
  let reason=''
  let requestId=''
  try {
    const result=JSON.parse(body) as ApiFailure
    const issue=result.error
    requestId=result.request_id||''
    if (typeof issue==='string') reason=issue
    else if (issue) {
      requestId=issue.request_id||requestId
      reason=[issue.param,issue.code,issue.message||issue.type].filter((v:string|undefined)=>!!v).join(' · ')
    }
    if(!reason) reason=result.message||result.detail||''
  } catch {
    if(!body.trim().startsWith('<')) reason=body.slice(0,2048)
  }
  const masked=String(reason).split(key).join('[已隐藏]').replace(/Bearer\s+\S+|sk-[\w-]+/gi,'[已隐藏]')
  if (/\bmoderation_blocked\b/i.test(masked)) {
    const match=masked.match(/request[ _-]?id\s*[:：=]?\s*([a-z0-9_-]{8,96})\b/i)
    const id=String(requestId||(match?match[1]:''))
    const valid=/^(?:req_[a-z0-9_-]{8,90}|[a-f0-9-]{16,64})$/i.test(id) && !id.includes(key)
    return '本次生成未通过服务端安全审核。请更换创作内容。如认为是误判，可联系服务商。'+(valid?'\n请求编号：'+id:'')
  }
  const safe=masked.replace(/[a-z0-9_-]{32,}/gi,'[已隐藏]').replace(/\s+/g,' ').trim().slice(0,220)
  const fallback=status===400?'请求被拒绝，服务未说明原因。请核对模型和接口地址。':status===401||status===403?'请检查密钥和模型权限':status===429?'请求过多或额度不足':'服务暂时不可用'
  return '生成失败（'+status+'）\n'+(safe||fallback)
}
const styles=['动漫','像素','写实','国风','Q版']
const cues=['动漫插画，清晰线稿，赛璐璐上色','像素艺术，方块轮廓，有限色板','写实摄影，自然光影，真实材质','东方国风，水墨晕染，工笔细节','Q版插画，圆润大头比例，明快配色']

const pink = '#FF98A8'
const muted = '#C0B5C7'
const panels = '#241F2B'
const tabs = ['首页','图库','创作','碰一碰','我的']
const icons: Resource[] = [$r('app.media.ic_home'),$r('app.media.ic_grid'),$r('app.media.ic_plus'),$r('app.media.ic_tap'),$r('app.media.ic_user')]
const art: Resource[] = [$r('app.media.gojo_00'),$r('app.media.gojo_01'),$r('app.media.gojo_02'),$r('app.media.gojo_03'),$r('app.media.gojo_04'),$r('app.media.gojo_05'),$r('app.media.gojo_06'),$r('app.media.gojo_07'),$r('app.media.gojo_08'),$r('app.media.gojo_09'),$r('app.media.gojo_10'),$r('app.media.gojo_11')]
const titles = ['术式反转 · 赫','无下限 · 凝视','领域前夜','指尖的红','银发与夜色','最强，登场','五条悟 · 成年立绘','五条悟 · 眼罩特写','五条悟 · 高专立绘','五条悟 · 高专墨镜','五条悟 · 剧场版立绘','五条悟 · 剧场版特写']
PersistentStorage.persistProp('chosen',0)
PersistentStorage.persistProp('favorites','[]')
PersistentStorage.persistProp('photos','[]')
PersistentStorage.persistProp('workNames','[]')

@Entry
@Component
struct Index {
  @StorageLink('chosen') current: number = 0
  @StorageLink('favorites') favorites: string = '[]'
  @StorageLink('photos') photos: string = '[]'
  @StorageLink('workNames') workNames:string='[]'
  @State editingName:boolean=false
  @State draftName:string=''
  @State tab: number = 0
  @State castOpen: boolean = false
  @State timedReveal: boolean = false
  @State castPhase: string = 'idle'
  @State castCode: string = ''
  @State castSeconds: number = 0
  @State castCount: number = 0
  @State castReady: number = 0
  @State castErrors: number = 0
  private castJob?: WifiCast
  private castGeneration: number = 0
  @State deviceOpen:boolean=false
  @State connected:boolean=false
  @State devices:BadgeDevice[]=[]
  @State bleInfo:string='请在吧唧上从顶部下拉，打开蓝牙传图。'
  @State status:BadgeStatus|undefined=undefined
  @State sending:boolean=false
  @State testing:boolean=false
  @State speedResult:string=''
  @State transferBytes:number=0
  @State sent:number=0
  @State selecting:boolean=false
  @State selected:number[]=[]
  @State batchIndex:number=0
  @State batchResult:string=''
  private stopBatch:boolean=false
  @State galleryOpen:boolean=false
  @State previews:Map<number,image.PixelMap>=new Map<number,image.PixelMap>()
  @State metadata:Map<number,PictureMeta>=new Map<number,PictureMeta>()
  @State editSlot:number=0
  @State hdProgress:number=-1
  @State slotDraft:string=''
  private deviceId:string=''
  private cache():GalleryCache { return new GalleryCache(this.getUIContext().getHostContext()!.filesDir) }
  @State syncMessage:string=''
  private syncGeneration:number=0
  @State replacing:boolean=false
  @State operation:boolean=false
  @State selectedName:string=''
  @State bound:string=''
  @State order:number[]=[]
  @State wifiPage:boolean=false
  @State ssid:string=''
  @State passphrase:string=''
  @State wifiInfo:string=''
  @State nearby:NearbyWifi[]=[]
  @State scanHint:string=''
  @State intervalOpen:boolean=false
  @StorageLink('badgeIntervalSeconds') intervalSeconds:number=6
  @State lastImage:image.PixelMap|undefined=undefined
  @State lastName:string=''
  private pollId:number=-1
  private polling:boolean=false
  private loadedSlot:number=-1
  private lastDevice:string=''
  // PixelMaps own native memory. Release them after the state replacement so
  // the current render pass never observes a disposed image.
  private releaseLater(px:image.PixelMap|undefined):void {
    if(!px)return
    setTimeout(()=>{px.release().catch(()=>{})},0)
  }
  private releasePreviews():void {
    const old=this.previews
    this.previews=new Map<number,image.PixelMap>()
    old.forEach((px:image.PixelMap)=>this.releaseLater(px))
  }
  private makeBle():BadgeBle {
    const listener:BadgeListener={
    onBinding:(id:string,name:string)=>{
      this.bound=id
      if(id){this.deviceId=id;this.selectedName=name}
      if(!id||this.lastDevice!==id){this.lastImage=undefined;this.lastName=''}
    },
    onDevices:(devices:BadgeDevice[])=>{this.devices=devices.slice()},
    onState:(ready:boolean,msg:string)=>{
      this.connected=ready;this.bleInfo=msg
      if(!ready){this.status=undefined;this.releasePreviews();this.metadata=new Map<number,PictureMeta>();this.editSlot=0;this.syncMessage='';this.syncGeneration++;this.loadedSlot=-1;this.order=[];this.passphrase='';this.wifiPage=false}
    },
    onStatus:(status:BadgeStatus)=>{this.status=status},
    onProgress:(done:number,total:number)=>{
      this.transferBytes=total
      if(total>0)this.sent=Math.min(100,Math.floor(done*100/total))
    }
    }
    return new BadgeBle(listener)
  }
  private ble:BadgeBle=this.makeBle()
  @State detail: number = -1
  @State filter: number = 0
  @State query: string = ''
  @State uri: string = ''
  @State ready: boolean = false
  @State zoom: number = 1
  @State ratio: number = 1
  @State shiftX: number = 0
  @State shiftY: number = 0
  private frameWidth: number = 0
  private startX: number = 0
  private startY: number = 0
  @State whiteEdge: boolean = false
  @State busy: boolean = false
  @State mode: number = 0
  @State settingsOpen:boolean=false
  @State configured:boolean=false
  @State configuring:boolean=false
  @State address:string=defaultUrl
  @State model:string=defaultModel
  @State draftKey:string=''
  @State styleIndex:number=-1
  private savedUrl:string=defaultUrl
  private savedModel:string=defaultModel
  @State idea:string = ''
  @State generating:boolean = false
  @State feedback:string = ''
  @State generated:image.PixelMap | undefined = undefined
  @State cropImage:image.PixelMap | undefined = undefined
  private scroll: Scroller = new Scroller()
  private indices: number[] = [0,1,2,3,4]

  aboutToAppear():void { this.loadConfig() }
  onPageShow():void {
    this.ble.setForeground(true)
    if(this.pollId<0)this.pollId=setInterval(()=>{this.pollHome()},2500)
  }
  onPageHide():void {
    this.closeCast()
    if(this.pollId>=0)clearInterval(this.pollId)
    this.pollId=-1;this.passphrase='';this.ble.setForeground(false)
  }
  async readOrder():Promise<void>{
    const response=await this.ble.extension('O?','OK order')
    const raw=response.slice(8).trim()
    if(!/^(\d\d){0,24}$/.test(raw))throw new Error('顺序格式不匹配')
    const result:number[]=[]
    for(let i=0;i<raw.length;i+=2)result.push(Number(raw.slice(i,i+2)))
    this.order=result
  }
  async pollHome():Promise<void>{
    if(this.polling||this.tab!==0||this.deviceOpen||!this.connected||this.sending||this.operation||this.ble.isBusy())return
    this.polling=true
    const device=this.deviceId
    try {
      const st=await this.ble.refresh()
      if(this.tab!==0||this.deviceOpen||this.sending||this.operation)return
      if(!this.order.length && st.occupied!=='-')await this.readOrder()
      if(st.slot<1||st.slot===this.loadedSlot||this.operation||this.deviceOpen)return
      const meta=await this.ble.info(st.slot)
      if(!this.connected||device!==this.deviceId||this.operation||this.deviceOpen)return
      if(this.metadata.get(st.slot)?.crc!==meta.crc)this.invalidatePreview(st.slot)
      this.putMeta(meta)
      const px=this.previews.get(st.slot)??await this.cache().load(device,meta)
      if(!this.connected||device!==this.deviceId||this.status?.slot!==st.slot)return
      if(px)this.putPreview(st.slot,px)
      this.loadedSlot=st.slot;this.lastName=this.titleFor(st.slot);this.lastImage=px;this.lastDevice=device
    }catch{ /* Retry only reads on next foreground tick. */ }
    finally{this.polling=false}
  }
  stepPicture(direction:number):void {
    const slots=this.deviceItems()
    if(slots.length<2){this.note('至少需要两张图片');return}
    const i=slots.indexOf(this.status?.slot??0)
    this.control('S'+slots[(i+direction+slots.length)%slots.length])
  }
  async moveItem(n:number,dir:number):Promise<void>{
    const list=this.deviceItems(),i=list.indexOf(n),j=i+dir
    if(this.operation||i<0||j<0||j>=list.length)return
    this.operation=true
    try{
      list[i]=list[j];list[j]=n
      await this.ble.extension('O='+list.map((v:number)=>('0'+v).slice(-2)).join(''),'OK sorted')
      await this.readOrder();this.note('已更新轮播顺序')
    }catch{this.note('排序未确认，请刷新图库')}finally{this.operation=false}
  }
  async loadConfig():Promise<void> {
    this.configuring=true
    try {
      const s=await readService()
      this.savedUrl=s?.url??defaultUrl
      this.savedModel=s?.model??defaultModel
      this.configured=!!s
    } catch { this.note('请解锁手机后重新打开应用') } finally { this.configuring=false }
  }
  showConfig():void {
    if(this.configuring || this.generating) return
    this.address=this.savedUrl; this.model=this.savedModel; this.draftKey=''
    this.settingsOpen=true
    this.scroll.scrollTo({xOffset:0,yOffset:0})
  }
  closeConfig():void { this.draftKey=''; this.settingsOpen=false }
  async applyConfig():Promise<void> {
    if(this.configuring) return
    const url=endpoint(this.address), model=this.model.trim()
    if(!url){this.note('请填写有效的 HTTPS 地址，不含参数');return}
    if(!model || /\s/.test(model)){this.note('请填写正确的模型名称');return}
    this.configuring=true
    try {
      let key=this.draftKey.trim()
      if(!key){
        const previous=await readService()
        if(!previous || previous.url!==url){this.note('首次配置或更换服务地址时请填写密钥');return}
        key=previous.key
      }
      if(!/^[!-~]{8,1024}$/.test(key)){this.note('请检查密钥长度和空格');return}
      await storeService(url,model,key)
      this.savedUrl=url;this.savedModel=model;this.configured=true;this.feedback=''
      this.closeConfig();this.note('已安全保存，生成时才会验证密钥')
    } catch { this.note('安全存储写入失败，请解锁后重试') } finally {this.configuring=false}
  }
  async clearService():Promise<void> {
    if(this.configuring) return
    this.configuring=true
    try {
      await forgetService()
      this.savedUrl=defaultUrl;this.savedModel=defaultModel;this.configured=false
      this.closeConfig();this.note('已清除本机 AI 配置')
    } catch {this.note('未能清除配置')} finally {this.configuring=false}
  }
  onBackPress(): boolean {
    if(this.castOpen){this.closeCast();return true}
    if(this.sending)return true
    if(this.wifiPage){this.passphrase='';this.wifiPage=false;return true}
    if(this.editSlot){this.editSlot=0;return true}
    if(this.galleryOpen){this.syncGeneration++;this.galleryOpen=false;this.replacing=false;return true}
    if(this.deviceOpen){this.closeDevice();return true}
    if(this.selecting){this.endSelection();return true}
    if(this.editingName){this.editingName=false;return true}
    if(this.settingsOpen){if(!this.configuring)this.closeConfig();return true}
    if (this.detail >= 0) { this.detail = -1; return true }
    if (this.tab !== 0) { this.go(0); return true }
    return false
  }
  go(i: number) {
    this.closeCast()
    if(this.sending)return
    this.endSelection()
    if(this.deviceOpen)this.closeDevice()
    if(this.settingsOpen && this.configuring)return
    this.closeConfig()
    this.editingName=false
    this.tab = i
    this.detail = -1
    this.query = ''
    this.scroll.scrollTo({xOffset:0,yOffset:0})
  }
  name(i:number): string {
    if(i<12) return titles[i]
    const names:string[]=JSON.parse(this.workNames)
    return names[i-12] || '我的作品 ' + (i-11)
  }
  saveName():void {
    const id=this.detail
    if(!this.editingName || id<12 || !this.saved().includes(id)) return
    const value=this.draftName.trim()
    if(!value){this.note('作品名称不能为空');return}
    const names:string[]=JSON.parse(this.workNames)
    while(names.length<=id-12) names.push('')
    names[id-12]=value
    this.workNames=JSON.stringify(names)
    this.editingName=false
    this.query=''
    this.note('名称已更新')
  }
  source(i:number): Resource|string {
    if (i < 12) return art[i]
    const paths: string[] = JSON.parse(this.photos)
    return fileUri.getUriFromPath(this.getUIContext().getHostContext()!.filesDir + '/' + paths[i-12])
  }
  saved(): number[] { return JSON.parse(this.favorites) as number[] }
  confirmDelete(id:number): void {
    if (id < 12 || !this.saved().includes(id)) return
    const fallback = this.current === id ? '首页将恢复默认主题图。' : ''
    this.getUIContext().showAlertDialog({
      title: '删除「'+this.name(id)+'」？',
      message: '仅删除收藏中的裁剪作品，不影响相册原图。'+fallback,
      primaryButton: { value:'取消', action:()=>{} },
      secondaryButton: { value:'确认删除', fontColor:'#D73B50', action:()=>this.deleteWork(id) }
    })
  }
  deleteWork(id:number): void {
    const paths:string[]=JSON.parse(this.photos)
    const filename=paths[id-12]
    if (id<12 || !filename || !/^art_[0-9]+\.png$/.test(filename) || !this.saved().includes(id)) return
    const path=this.getUIContext().getHostContext()!.filesDir+'/'+filename
    try {
      if (fs.accessSync(path)) fs.unlinkSync(path)
    } catch { this.note('删除失败，作品仍在收藏中'); return }
    if (this.current===id) this.current=0
    this.detail=-1
    this.favorites=JSON.stringify(this.saved().filter((n:number)=>n!==id))
    // IDs are offsets into this list. Keep the slot to preserve other works' IDs.
    paths[id-12]=''
    this.photos=JSON.stringify(paths)
    const names:string[]=JSON.parse(this.workNames)
    if(names[id-12]){names[id-12]='';this.workNames=JSON.stringify(names)}
    this.note('作品已删除')
  }
  list(): number[] {
    const ids: number[] = this.filter === 0 ? titles.map((t:string,i:number)=>i) : this.saved()
    return ids.filter((i:number)=>(this.name(i)+(i<12?'五条悟':'')).includes(this.query.trim()))
  }
  note(s:string): void { this.getUIContext().getPromptAction().showToast({message:s}) }
  async generate():Promise<void> {
    if(this.generating || this.busy || this.configuring) return
    if(!this.configured){this.showConfig();return}
    if(!this.idea.trim()) { this.feedback='请先描述你想要的画面'; return }
    const prompt=this.idea.trim()+(this.styleIndex<0?'':'。风格：'+cues[this.styleIndex])+'。方形构图，主体居中，适合圆形徽章，重要内容避开四角。'
    this.generating=true
    this.feedback='正在生成，请稍候…'
    const client=http.createHttp()
    try {
      const s=await readService()
      if(!s || s.url!==this.savedUrl || endpoint(s.url)!==s.url){this.feedback='请重新配置 AI 服务';return}
      const payload=JSON.stringify({model:s.model,prompt:prompt,size:'1024x1024',n:1})
      const reply=await client.request(s.url,{
        method:http.RequestMethod.POST,header:{'Authorization':'Bearer '+s.key,'Content-Type':'application/json'},
        extraData:new util.TextEncoder().encodeInto(payload).buffer as ArrayBuffer,
        expectDataType:http.HttpDataType.STRING,usingCache:false,maxRedirects:0,connectTimeout:15000,readTimeout:240000,maxLimit:24*1024*1024
      })
      const code=reply.responseCode
      if(code!==200) {
        this.feedback=describeFailure(code,reply.result as string,s.key)
        return
      }
      this.feedback='正在读取图片…'
      const result=JSON.parse(reply.result as string) as ImageResponse
      const content=result.data?.[0]?.b64_json
      if(!content) {this.feedback=describeFailure(code,reply.result as string,s.key);return}
      const bytes=await new util.Base64Helper().decode(content)
      const source=image.createImageSource(bytes.buffer as ArrayBuffer)
      try {
        const px=await source.createPixelMap()
        const old=this.generated
        const oldCrop=this.cropImage
        this.generated=px
        this.cropImage=undefined
        this.releaseLater(old)
        if(oldCrop && oldCrop!==old)this.releaseLater(oldCrop)
        this.feedback='已生成，点击下方按钮调整构图。'
      } finally { await source.release() }
    } catch {
      this.feedback=this.feedback.startsWith('正在读取')?'图片解析失败，请检查服务返回内容':'网络异常或请求超时，请先核对用量再重试'
    } finally {client.destroy();this.generating=false}
  }
  async pick() {
    if (this.busy) return
    try {
      const picker = new photoAccessHelper.PhotoViewPicker()
      const result = await picker.select({MIMEType:photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE,maxSelectNumber:1})
      if (result.photoUris.length) this.setPicture(result.photoUris[0])
    } catch { this.note('未选择图片') }
  }
  setPicture(uri:string): void {
    if (this.uri !== uri) { this.ready=false; this.ratio=1 }
    this.uri=uri
    this.resetCrop()
    this.whiteEdge=false
  }
  resetCrop(): void {
    this.zoom=1
    this.shiftX=0
    this.shiftY=0
  }
  moveCrop(x:number,y:number): void {
    // Displacements in frame widths, bounded so all four edges remain covered.
    const dx=(this.zoom*Math.max(1,this.ratio)-1)/2
    const dy=(this.zoom*Math.max(1,1/this.ratio)-1)/2
    this.shiftX=Math.max(-dx,Math.min(dx,x))
    this.shiftY=Math.max(-dy,Math.min(dy,y))
  }
  resizeCrop(v:number): void {
    const factor=v/this.zoom
    this.zoom=v
    this.moveCrop(this.shiftX*factor,this.shiftY*factor)
  }
  async save() {
    if (!this.uri || this.busy) return
    if (!this.ready) { this.note('请等图片加载完成后再保存'); return }
    this.busy=true
    let stage='读取圆框预览'
    try {
      // Only capture the local crop node. ImageFit, EXIF, zoom and the ring are already applied.
      const px=await this.getUIContext().getComponentSnapshot().get('badgeCrop',{waitUntilRenderFinished:true})
      let png:ArrayBuffer
      try {
        stage='调整图片尺寸'
        const size=(await px.getImageInfo()).size
        await px.scale(466/size.width,466/size.height)
        stage='编码图片'
        const pack=image.createImagePacker()
        try { png=await pack.packToData(px,{format:'image/png',quality:100}) } finally { await pack.release() }
      } finally { await px.release() }
      stage='写入收藏'
        const filename='art_'+Date.now()+'.png'
        const out=fs.openSync(this.getUIContext().getHostContext()!.filesDir+'/'+filename,fs.OpenMode.CREATE|fs.OpenMode.WRITE_ONLY)
        try { if (fs.writeSync(out.fd,png)!==png.byteLength) throw new Error('short write') } finally { fs.closeSync(out) }
        const paths:string[]=JSON.parse(this.photos)
        const id=12+paths.length
        paths.push(filename); this.photos=JSON.stringify(paths)
        this.favorites=JSON.stringify([id,...this.saved()]); this.filter=1; this.go(1)
        this.note('已保存到我的收藏')
    } catch (err) { console.error('BadgeCrop '+stage+' '+String(err)); this.note(stage+'失败，请重试') } finally { this.busy=false }
  }
  @Builder
  picture(id:number, width:string) {
    Image(this.source(id)).width(width).aspectRatio(1).objectFit(ImageFit.Cover).borderRadius(500).clip(true)
  }
  @Builder
  action(label:string, fn:()=>void) {
    Button(label,{type:ButtonType.Normal}).width('100%').height(52).fontSize(17).fontWeight(FontWeight.Medium).backgroundColor('#AB2D45').borderRadius(15).onClick(fn)
  }
  @Builder
  row(label:string,value:string,fn:()=>void) {
    Row() {
      Text(label).fontSize(16).fontColor('#F4EDF5').fontWeight(FontWeight.Medium)
      Blank()
      Text(value+'  ›').fontSize(14).fontColor(muted)
    }.width('100%').height(60).padding({left:17,right:17}).borderRadius(14).backgroundColor(panels).onClick(fn)
  }
  aboutToDisappear():void { this.closeCast(); this.ble.disconnect() }
  private closeCast(): void {
    if (!this.castOpen) return
    this.castGeneration++
    this.castJob?.stop(true)
    this.castJob = undefined
    this.castOpen = false
  }

  private async startCast(): Promise<void> {
    if (!this.castOpen || this.detail < 0 || this.sending || this.operation) return
    const generation = ++this.castGeneration
    this.castJob?.stop(true)
    this.castJob = undefined
    this.castPhase = 'opening'
    this.castCount = 0
    this.castErrors = 0
    this.castReady = 0
    this.castCode = ''
    try {
      const frame = await this.prepareFrame(this.detail)
      if (generation !== this.castGeneration) return
      const jpeg = await encodeFrame(frame)
      if (generation !== this.castGeneration) return
      const job = new WifiCast(jpeg, this.timedReveal, (state: CastView) => {
        if (generation !== this.castGeneration) return
        this.castPhase = state.phase
        this.castCode = state.code
        this.castCount = state.count
        this.castReady = state.ready
        this.castSeconds = state.seconds
        this.castErrors = state.errors
      })
      this.castJob = job
      await job.start()
    } catch {
      if (generation === this.castGeneration) this.castPhase = 'failed'
    }
  }

  @Builder
  castPanel() {
    Button('‹ 返回作品').fontColor(pink).backgroundColor(Color.Transparent)
      .alignSelf(ItemAlign.Start).onClick(() => this.closeCast())
    Text('万人同频').fontWeight(FontWeight.Bold).fontSize(26).fontColor(Color.White)
    this.picture(this.detail, '54%')
    Text(this.name(this.detail)).fontColor(Color.White).fontSize(17).maxLines(1)
    if (this.castPhase === 'casting') {
      Text('核对码  ' + this.castCode + '   ·   ' + this.castSeconds + ' 秒').fontSize(21).fontColor(pink)
      Text('在各台吧唧下拉打开 Cast，数字一致再点 OK。').fontColor(muted)
      Text('已送达 ' + this.castCount + ' 台' + (this.timedReveal ? '    已就绪 ' + this.castReady + ' 台' : ''))
        .fontColor(Color.White).fontSize(18)
      if (this.timedReveal) {
        Button('统一揭晓 · ' + this.castReady + ' 台').width('100%').height(52).backgroundColor('#AB2D45')
          .enabled(this.castReady > 0).onClick(() => { this.castJob?.show() })
        Text('只揭晓已就绪的设备，超时会取消。').fontColor(muted)
      }
      if (this.castSeconds <= 22 && !this.castReady && !this.castCount) {
        Text('暂无回应，请检查设备是否已加入相同的局域网并打开 Cast。').fontColor(muted)
      }
      Button('停止同频').backgroundColor(panels).onClick(() => { this.castJob?.stop() })
    } else if (this.castPhase === 'opening' || this.castPhase === 'draining') {
      Text(this.castPhase === 'opening' ? '正在准备同频图片…' : '正在核对送达结果…').fontColor(muted)
    } else {
      if (this.castPhase === 'done') {
        Text('同频已结束，已送达 ' + this.castCount + ' 台').fontColor(pink)
      } else if (this.castPhase === 'failed') {
        Text('同频暂不可用，请检查连接后重试。已送达 ' + this.castCount + ' 台').fontColor(pink)
      }
      Row() {
        Text('统一揭晓').fontColor(Color.White).fontSize(17)
        Blank()
        Toggle({type:ToggleType.Switch, isOn:this.timedReveal}).selectedColor(pink)
          .onChange((v:boolean) => { this.timedReveal=v })
      }.width('100%')
      Text(this.timedReveal ? '等大家就绪后，点击一次统一揭晓。' : '每台吧唧确认后立即展示，轻触屏幕恢复原图。').fontColor(muted)
      Text('测试版仅限可信局域网。组内其他人也可能下载本图，请勿发送私密内容。').fontColor(muted).fontSize(14)
      this.action('开始同频 · 30 秒', () => { this.startCast() })
    }
    if (this.castErrors > 0) {
      Text('未确认请求 ' + this.castErrors + ' 次，含重复尝试。').fontSize(14).fontColor(muted)
    }
  }

  device(): void {
    this.deviceOpen=true
    this.scroll.scrollTo({xOffset:0,yOffset:0})
    if(this.connected)this.control('')
  }
  closeDevice():void {this.passphrase='';this.wifiPage=false;this.loadedSlot=-1;this.editSlot=0;this.syncGeneration++;this.ble.stopScan();this.deviceOpen=false;this.galleryOpen=false;this.replacing=false}
  async scan():Promise<void> {
    try {
      const result=await abilityAccessCtrl.createAtManager().requestPermissionsFromUser(this.getUIContext().getHostContext()!,['ohos.permission.ACCESS_BLUETOOTH'])
      if(result.authResults[0]!==0){this.bleInfo='请在系统设置中允许蓝牙权限';return}
      if(this.deviceOpen){this.devices=[];this.ble.scan()}
    } catch { this.bleInfo='无法搜索，请检查蓝牙和附近设备权限' }
  }
  async control(cmd:string):Promise<void> {
    if(!this.connected||this.operation||this.sending)return
    this.operation=true
    try {
      const generation=this.syncGeneration
      for(let i=0;i<40 && this.polling;i++)await new Promise<void>((resolve)=>{setTimeout(resolve,50)})
      if(generation!==this.syncGeneration||!this.connected)return
      if(this.ble.isBusy()){this.note('正在同步，请稍后重试');return}
      if(cmd){
        if(cmd.startsWith('D')){
          const slot=Number(cmd.slice(1)), known=this.metadata.get(slot)
          const live=await this.ble.info(slot)
          if(!known || known.crc!==live.crc || this.editSlot!==slot){this.note('图片已变化，请刷新后再操作');return}
          if(this.status?.slot===slot){
            const next=this.deviceItems().find((id:number)=>id!==slot)
            if(!next){this.note('请至少保留一张展示图片');return}
            await this.ble.command('S'+next)
          }
        }
        await this.ble.command(cmd)
        if(cmd.startsWith('D')){this.editSlot=0;this.invalidatePreview(Number(cmd.slice(1)));this.syncMessage='图片已删除'}
      }
      else this.status=await this.ble.refresh()
    } catch(e){this.note((e as Error).message||'设备没有确认，请重试')}
    finally {this.operation=false}
  }
  slotTitle(slot:number):string {
    const occupied=this.status?.occupied??''
    if(!occupied)return '状态未知'
    if(this.status?.slot===slot)return '展示中'
    return occupied.split(',').includes(String(slot))?'有图':'空闲'
  }
  endSelection():void {
    this.selected=[];this.selecting=false;this.batchResult='';this.batchIndex=0
  }
  selectItem(id:number):void {
    if(this.operation||this.sending)return
    if(!this.selecting){this.detail=id;this.scroll.scrollTo({xOffset:0,yOffset:0});return}
    this.batchResult=''
    if(this.selected.includes(id))this.selected=this.selected.filter((n:number)=>n!==id)
    else if(this.selected.length>=(this.status?.available.length??24))this.note('超过设备当前容量')
    else this.selected=[...this.selected,id]
  }
  async planBatch():Promise<void> {
    if(this.operation||this.sending||!this.selected.length)return
    if(!this.connected){this.device();return}
    this.operation=true
    try {
      const status=await this.ble.refresh()
      if(!this.selecting||!this.selected.length||this.deviceOpen)return
      if(!status.occupied){this.note('槽位状态不完整，请重新连接');return}
      const all:number[]=status.available
      if(this.selected.length>all.length){this.note('当前最多可选 '+all.length+' 张');return}
      const slots=all.filter((n:number)=>this.slotTitle(n)==='空闲')
        .concat(all.filter((n:number)=>this.slotTitle(n)==='有图'))
        .concat(all.filter((n:number)=>this.slotTitle(n)==='展示中'))
      const ids=this.selected.slice()
      const lines=ids.map((id:number,i:number)=>this.name(id)+' → 槽位 '+slots[i]+(this.slotTitle(slots[i])==='空闲'?'（空闲）':'（覆盖）'))
      this.getUIContext().showAlertDialog({title:'发送 '+ids.length+' 张到吧唧？',message:lines.join('\n')+'\n\n按选择顺序发送，最后一张设为展示。',primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'确认发送',action:()=>{this.runBatch(ids,slots)}}})
    }catch{this.note('读取槽位失败，请重新连接')}finally{this.operation=false}
  }
  async runBatch(ids:number[],slots:number[]):Promise<void> {
    if(!this.connected||this.sending||!this.selecting||ids.join(',')!==this.selected.join(','))return
    this.sending=true;this.stopBatch=false;this.sent=0;this.batchIndex=0;this.batchResult=''
    const start=Date.now()
    let completed=0
    try {
      for(let i=0;i<ids.length;i++){
        this.batchIndex=i;this.sent=0;this.transferBytes=0
        if(this.stopBatch)throw new Error('已停止')
        const frame=await this.prepareFrame(ids[i])
        if(this.stopBatch)throw new Error('已停止')
        this.invalidatePreview(slots[i])
        const crc=await this.ble.upload(slots[i],frame,false)
        await this.rememberUpload(slots[i],ids[i],crc,frame)
        completed++
      }
      try {
        await this.ble.command('S'+slots[ids.length-1])
        this.current=ids[ids.length-1]
      }catch{
        this.batchResult='已保存 '+completed+' 张，切换未确认，请刷新设备图库'
        this.note(this.batchResult)
        return
      }
      this.batchResult='已发送 '+completed+' 张，用时 '+Math.ceil((Date.now()-start)/1000)+' 秒'
      this.note(this.batchResult)
    }catch(e){this.batchResult='已完成 '+completed+'/'+ids.length+' 张。'+((e as Error).message||'传输中断')}
    finally{this.sending=false;this.selected=ids.slice(completed);this.batchIndex=0;this.sent=0}
  }
  private preparedId:number=-1
  private prepared?:ArrayBuffer
  private async prepareFrame(id:number):Promise<ArrayBuffer> {
    const context=this.getUIContext().getHostContext()!
    let file:fs.File|undefined=undefined
    let src:image.ImageSource|undefined=undefined
    let pixel:image.PixelMap|undefined=undefined
    let stage='读取图片'
    try {
      if(id<12){
        const data=await context.resourceManager.getMediaContent(art[id].id)
        src=image.createImageSource(data.slice().buffer as ArrayBuffer)
      }else{
        const paths:string[]=JSON.parse(this.photos)
        const name=paths[id-12]
        if(!name || !/^art_[0-9]+\.png$/.test(name))throw new Error('invalid work')
        file=await fs.open(context.filesDir+'/'+name,fs.OpenMode.READ_ONLY)
        src=image.createImageSource(file.fd)
      }
      if(!src)throw new Error('missing source')
      stage='解码图片'
      pixel=await src.createPixelMap({desiredSize:{width:466,height:466},desiredPixelFormat:image.PixelMapFormat.RGBA_8888})
      if(!pixel)throw new Error('missing pixel map')
      stage='转换图片'
      const bytes=new ArrayBuffer(466*466*4)
      await pixel.readPixelsToBuffer(bytes)
      const rgba=new Uint8Array(bytes),out=new Uint8Array(466*466*2)
      for(let i=0,j=0;i<rgba.length;i+=4,j+=2){
        const v=rgba[i+3]===0?0:((rgba[i]>>3)<<11)|((rgba[i+1]>>2)<<5)|(rgba[i+2]>>3)
        out[j]=v&255;out[j+1]=v>>8
      }
      console.info('BadgeFrame ready '+(id<12?'theme':'local')+' '+out.byteLength)
      return out.buffer as ArrayBuffer
    }catch{
      throw new Error(stage+'失败，请检查作品是否完整')
    }finally{
      if(pixel){try{await pixel.release()}catch{}}
      if(src){try{await src.release()}catch{}}
      if(file){try{await fs.close(file)}catch{}}
    }
  }
  async chooseSlot(id:number):Promise<void> {
    if(this.sending||this.operation)return
    this.operation=true
    try {
      this.prepared=undefined
      this.preparedId=-1
      try {this.prepared=await this.prepareFrame(id)}catch(e){this.note((e as Error).message);return}
      if(this.detail!==id || this.deviceOpen)return
      this.preparedId=id
      if(!this.connected){this.device();return}
      this.status=await this.ble.refresh()
      if(this.detail!==id||this.deviceOpen)return
      const free=this.status.available.find((n:number)=>this.slotTitle(n)==='空闲')
      if(free!==undefined){this.confirmSend(id,free);return}
      this.replacing=true;this.galleryOpen=true;this.deviceOpen=true
      this.scroll.scrollTo({xOffset:0,yOffset:0})
    }catch{this.note('读取槽位失败，请重新连接吧唧')}finally{this.operation=false}
  }
  confirmSend(id:number,slot:number):void {
    const note=this.slotTitle(slot)==='空闲'?'使用空闲位置，不覆盖原图。':'将覆盖该位置原有图片。'
    this.getUIContext().showAlertDialog({title:'发送「'+this.name(id)+'」？',message:this.selectedName+' · 位置 '+slot+'\n'+note,primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'确认发送',action:()=>{if(this.deviceOpen)this.closeDevice();this.sendImage(id,slot)}}})
  }
  async sendImage(id:number,slot:number):Promise<void> {
    if(!this.connected||this.sending||this.operation||this.detail!==id)return
    this.sent=0;this.sending=true;this.transferBytes=0
    const start=Date.now()
    try {
      const frame=this.preparedId===id && this.prepared?this.prepared:await this.prepareFrame(id)
      this.prepared=undefined
      this.invalidatePreview(slot)
      const crc=await this.ble.upload(slot,frame)
      await this.rememberUpload(slot,id,crc,frame)
      this.current=id;this.sending=false;this.go(0);this.note('已保存并选中 · '+((Date.now()-start)/1000).toFixed(1)+' 秒')
    }catch(e){this.note((e as Error).message||'传输未完成')}finally{this.sending=false}
  }
  transferInfo():string {
    if(!this.transferBytes)return '准备图片中…'
    return (this.transferBytes===434312?'原图':'JPEG')+' · '+(this.transferBytes/1024).toFixed(1)+' KB'
  }
  async testSpeed():Promise<void>{
    if(!this.connected || this.sending || this.operation)return
    this.sending=true;this.testing=true;this.sent=0;this.speedResult=''
    const start=Date.now()
    try {
      const frame=await this.prepareFrame(0)
      const bytes=await this.ble.benchmark(frame)
      this.speedResult='实测 '+(bytes/1024).toFixed(1)+' KB · '+((Date.now()-start)/1000).toFixed(1)+' 秒（不写入槽位）'
    }catch(e){this.speedResult=(e as Error).message||'测速中断'}
    finally{this.testing=false;this.sending=false}
  }
  deviceItems():number[]{
    const used=(this.status?.available??[]).filter((n:number)=>this.slotTitle(n)==='展示中'||this.slotTitle(n)==='有图')
    return this.order.filter((n:number)=>used.includes(n)).concat(used.filter((n:number)=>!this.order.includes(n)))
  }
  invalidatePreview(n:number):void {
    const old=this.previews.get(n)
    const copy=new Map<number,image.PixelMap>(this.previews)
    copy.delete(n);this.previews=copy
    if(old)this.releaseLater(old)
    const entries=new Map<number,PictureMeta>(this.metadata)
    entries.delete(n);this.metadata=entries
  }
  titleFor(n:number):string { return this.metadata.get(n)?.name || '图片 '+n }
  putMeta(m:PictureMeta):void {
    const entries=new Map<number,PictureMeta>(this.metadata)
    entries.set(m.slot,m);this.metadata=entries
  }
  putPreview(n:number,px:image.PixelMap):void {
    const old=this.previews.get(n)
    const copy=new Map<number,image.PixelMap>(this.previews)
    copy.set(n,px);this.previews=copy
    if(old && old!==px)this.releaseLater(old)
  }
  async rememberUpload(slot:number,id:number,crc:string,frame:ArrayBuffer):Promise<void>{
    if(!this.status?.metadata || !crc)return
    const token=this.syncGeneration,device=this.deviceId
    const m:PictureMeta={slot:slot,crc:crc,name:this.name(id)}
    try{
      await this.ble.rename(m,m.name)
      if(token===this.syncGeneration)this.putMeta(m)
    }catch{this.note('图片已发送，名称未同步，可在设备图库改名')}
    try{
      const src=new Uint16Array(frame),rgba=new Uint8Array(466*466*4)
      for(let i=0;i<src.length;i++){
        const c=src[i],j=i*4
        rgba[j]=(c>>11)*255/31;rgba[j+1]=((c>>5)&63)*255/63;rgba[j+2]=(c&31)*255/31;rgba[j+3]=255
      }
      const px=await image.createPixelMap(rgba.buffer as ArrayBuffer,{size:{width:466,height:466},srcPixelFormat:image.PixelMapFormat.RGBA_8888,pixelFormat:image.PixelMapFormat.RGBA_8888})
      const keep=token===this.syncGeneration
      if(keep)this.putPreview(slot,px)
      await this.cache().save(device,m,px)
      if(!keep)this.releaseLater(px)
    }catch{this.note('图片已发送，预览可稍后重新同步')}
  }
  async readOriginal():Promise<void>{
    const slot=this.editSlot, meta=this.metadata.get(slot), device=this.deviceId, token=this.syncGeneration
    if(!meta || this.operation || !this.connected)return
    this.operation=true;this.hdProgress=0
    try{
      const px=await this.ble.thumbnail(slot,true,meta.crc,(pct:number)=>{this.hdProgress=pct})
      if(token!==this.syncGeneration){await px.release();return}
      this.putPreview(slot,px)
      await this.cache().save(device,meta,px)
      this.note('已更新高清预览')
    }catch(e){this.note((e as Error).message||'读取失败，已保留原预览')}
    finally{this.hdProgress=-1;this.operation=false}
  }
  async renameDeviceItem():Promise<void>{
    const m=this.metadata.get(this.editSlot),name=this.slotDraft.trim()
    if(!m || this.operation || !this.connected)return
    if(!name || new util.TextEncoder().encodeInto(name).byteLength>72){this.note('请输入有效名称，最多 72 字节');return}
    this.operation=true
    try {
      await this.ble.rename(m,name)
      if(this.connected){this.putMeta({slot:m.slot,crc:m.crc,name:name});this.editSlot=0;this.note('作品名称已更新')}
    }catch{this.note('改名未确认，请刷新后重试')}finally{this.operation=false}
  }
  async syncPictures():Promise<void>{
    if(this.operation||this.sending||!this.connected)return
    const token=++this.syncGeneration
    this.operation=true
    try{
      this.status=await this.ble.refresh()
      await this.readOrder()
      const ids=this.deviceItems(), device=this.deviceId, cache=this.cache()
      const entries:PictureMeta[]=[]
      let done=0,hits=0
      if(this.status.metadata){
        for(const id of ids){
          if(token!==this.syncGeneration||!this.galleryOpen)return
          this.syncMessage='核对图片 '+(entries.length+1)+' / '+ids.length
          const m=await this.ble.info(id)
          if(token!==this.syncGeneration)return
          if(this.metadata.get(id)?.crc!==m.crc)this.invalidatePreview(id)
          this.putMeta(m);entries.push(m)
          if(!this.previews.has(id)){
            const cached=await cache.load(device,m)
            if(token!==this.syncGeneration)return
            if(cached)this.putPreview(id,cached)
          }
          if(this.previews.has(id))hits++
        }
        cache.prune(device,entries)
      }
      for(const id of ids){
        if(token!==this.syncGeneration||!this.galleryOpen)return
        if(this.previews.has(id)){done++;continue}
        this.syncMessage='读取中 '+(done+1)+' / '+ids.length
        const px=await this.ble.thumbnail(id)
        if(token!==this.syncGeneration||!this.galleryOpen){await px.release();return}
        this.putPreview(id,px);done++
        const m=this.metadata.get(id)
        if(m)await cache.save(device,m,px)
      }
      this.syncMessage='已同步 '+done+' 张 · 复用 '+hits+' 张 · 新读取 '+(done-hits)+' 张'
    }catch(e){if(token===this.syncGeneration)this.syncMessage=(e as Error).message||'同步中断，可重试'}
    finally{this.operation=false;if(token!==this.syncGeneration)this.syncMessage=''}
  }
  deleteDeviceItem(n:number):void {
    if(this.operation||this.sending)return
    if(this.deviceItems().length<=1){this.note('请至少保留一张展示图片');return}
    this.getUIContext().showAlertDialog({title:'删除「'+this.titleFor(n)+'」？',message:'仅从吧唧删除，手机收藏不受影响。',primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'确认删除',action:()=>{this.control('D'+n)}}})
  }
  @Builder
  deviceGallery(){
    Button('‹ 返回').fontColor(pink).backgroundColor(Color.Transparent).onClick(()=>{if(this.editSlot){this.editSlot=0;return};this.syncGeneration++;if(this.replacing)this.closeDevice();else this.galleryOpen=false})
    if(this.editSlot){
      Text('修改设备作品名').fontColor(Color.White).fontSize(22)
      if(this.previews.has(this.editSlot)){Image(this.previews.get(this.editSlot)).width(158).height(158).borderRadius(79).interpolation(ImageInterpolation.High).clip(true)}
      if(this.hdProgress>=0){Text('读取高清图 '+this.hdProgress+'%').fontColor(muted)}
      else if((this.previews.get(this.editSlot)?.getImageInfoSync().size.width??0)<466){
        Button('从吧唧读取高清图').fontColor(pink).backgroundColor(panels).enabled(!this.operation).onClick(()=>{this.readOriginal()})
      }
      TextInput({text:this.slotDraft,placeholder:'请输入作品名称'}).maxLength(24).fontColor(Color.White).backgroundColor(panels).onChange((s:string)=>{this.slotDraft=s})
      this.action('保存名称',()=>{this.renameDeviceItem()})
      Row({space:12}){
        Button('向前移').enabled(!this.operation&&this.deviceItems().indexOf(this.editSlot)>0).backgroundColor(panels).onClick(()=>{this.moveItem(this.editSlot,-1)})
        Button('向后移').enabled(!this.operation&&this.deviceItems().indexOf(this.editSlot)<this.deviceItems().length-1).backgroundColor(panels).onClick(()=>{this.moveItem(this.editSlot,1)})
      }
      Button('删除设备图片').fontColor(pink).backgroundColor(Color.Transparent).onClick(()=>this.deleteDeviceItem(this.editSlot))
    }else{
    Text(this.replacing?'选择要替换的图片':'设备图库').fontColor(Color.White).fontSize(23)
    Text(this.connected?'已存 '+this.deviceItems().length+' 张 · 空闲 '+((this.status?.available.length??0)-this.deviceItems().length)+' 个位置':'请重新连接设备').fontColor(muted)
    if(this.status?.thumbnail && this.connected){
      Button('刷新预览').enabled(!this.operation).backgroundColor(panels).fontColor(pink).onClick(()=>{this.syncPictures()})
      if(this.syncMessage){Text(this.syncMessage).fontColor(muted).fontSize(13)}
    }
    Flex({wrap:FlexWrap.Wrap,justifyContent:FlexAlign.SpaceBetween}){
    ForEach(this.deviceItems(),(n:number)=>{
      Column({space:6}) {
        if(this.previews.has(n)){
          Image(this.previews.get(n)).width(98).height(98).borderRadius(49).objectFit(ImageFit.Cover).interpolation(ImageInterpolation.High).clip(true)
        }else{
          Image($r('app.media.ic_device')).width(98).height(98).opacity(0.45)
        }
        Text(this.titleFor(n)).fontColor(Color.White).fontSize(15).maxLines(1).textOverflow({overflow:TextOverflow.Ellipsis})
        Row(){
        Button(this.replacing?'替换':this.slotTitle(n)==='展示中'?'展示中':'展示').padding({left:8,right:8}).fontSize(14).fontColor(pink).backgroundColor(panels).onClick(()=>{
          if(this.replacing)this.confirmSend(this.detail,n);else this.control('S'+n)
        })
        if(!this.replacing){Button('管理').padding({left:8,right:8}).fontSize(14).fontColor(muted).backgroundColor(Color.Transparent).onClick(()=>{
          if(!this.metadata.has(n)){this.note('请刷新预览后再管理');return}
          this.slotDraft=this.titleFor(n);this.editSlot=n;this.scroll.scrollTo({xOffset:0,yOffset:0})
        })}
        }
      }.width('48%').padding(8).margin({bottom:12}).borderRadius(18).backgroundColor('#1C1922').enabled(!this.operation)
    },(n:number)=>n+':'+this.slotTitle(n)+':'+this.previews.has(n)+':'+this.titleFor(n))
    }.width('100%')
    }
  }
  async scanNetworks():Promise<void>{
    if(this.operation||!this.connected||!this.bound||!this.wifiPage)return
    const generation=this.syncGeneration
    this.operation=true;this.nearby=[];this.scanHint='吧唧正在扫描附近网络…'
    try{
      const old=(await this.ble.extension('WS','OK scan ')).split(' ')[2]
      let current='',count=1
      const rows:NearbyWifi[]=[]
      for(let i=0;i<count;i++){
        let line='OK ap busy'
        for(let attempt=0;attempt<15 && line==='OK ap busy';attempt++){
          if(attempt>0)await new Promise<void>((resolve)=>{setTimeout(resolve,500)})
          if(!this.wifiPage||generation!==this.syncGeneration||!this.connected)return
          line=await this.ble.extension('WL'+('0'+i).slice(-2),'OK ap ')
        }
        const parts=line.split(' ')
        if(parts[2]==='busy'||parts[2]===old||(current && current!==parts[2]))throw new Error('scan')
        current=parts[2];count=Number(parts[3])
        if(!Number.isInteger(count)||count<0||count>16)throw new Error('count')
        if(!count)break
        if(parts[6]==='-')continue
        const name=util.TextDecoder.create('utf-8').decodeToString(new util.Base64Helper().decodeSync(parts[6]))
        if(!name||name.includes('\uFFFD')||/[\x00-\x1f\x7f]/.test(name)||rows.some((v:NearbyWifi)=>v.name===name))continue
        rows.push({name:name,signal:Number(parts[4]),secure:parts[5]==='1'})
      }
      if(this.wifiPage&&generation===this.syncGeneration){this.nearby=rows;this.scanHint='发现 '+rows.length+' 个网络 · 选择后需确认才会切换'}
    }catch{this.scanHint='扫描未完成，请稍后重试'}finally{this.operation=false}
  }
  async wifiStatus():Promise<void>{
    if(this.operation||!this.connected)return
    this.operation=true
    try{
      const fields=(await this.ble.extension('W?','OK wifi ')).split(' ')
      const names=['已关闭','未配置','连接中','已连接','连接失败','不在范围内']
      const network=fields[4]==='-'?'':util.TextDecoder.create('utf-8').decodeToString(new util.Base64Helper().decodeSync(fields[4]))
      this.wifiInfo=(names[Number(fields[2])]??'未知')+' · '+network
    }catch{this.wifiInfo='读取网络状态失败'}finally{this.operation=false}
  }
  async joinWifi():Promise<void>{
    if(!this.connected||this.operation||!this.wifiPage||!this.bound)return
    const enc=new util.TextEncoder(),b64=new util.Base64Helper()
    const network=enc.encodeInto(this.ssid),password=enc.encodeInto(this.passphrase)
    if(!network.length||network.length>32||password.length<8||password.length>63){this.note('网络名限 1–32 字节，密码限 8–63 字节');return}
    this.operation=true;this.passphrase=''
    try {
      await this.ble.extension('W='+b64.encodeToStringSync(network)+','+b64.encodeToStringSync(password),'OK joining')
      this.wifiInfo='已提交，请稍后刷新确认联网结果'
    }catch{this.wifiInfo='配网未确认，请检查蓝牙连接'}finally{password.fill(0);this.operation=false}
  }
  @Builder
  wifiSettings(){
    Button('‹ 返回').fontColor(pink).backgroundColor(Color.Transparent).onClick(()=>{this.passphrase='';this.wifiPage=false})
    Text('吧唧网络').fontSize(25).fontColor(Color.White)
    Text(this.wifiInfo||'正在读取网络状态…').fontColor(muted).maxLines(2).textOverflow({overflow:TextOverflow.Ellipsis})
    Row({space:12}){
      Button('刷新状态').backgroundColor(panels).onClick(()=>{this.wifiStatus()})
      Button('扫描附近网络').backgroundColor(panels).fontColor(pink).onClick(()=>{this.scanNetworks()})
    }.enabled(!this.operation)
    Text('输入 2.4 GHz 网络信息，密码仅通过已配对的加密蓝牙发送。').fontColor(muted)
    TextInput({text:this.ssid,placeholder:'网络名称'}).fontColor(Color.White).backgroundColor(panels).maxLength(32).onChange((v:string)=>{this.ssid=v;this.passphrase=''})
    TextInput({text:this.passphrase,placeholder:'网络密码'}).type(InputType.Password).enableAutoFill(false).showPasswordIcon(false).maxLength(63).fontColor(Color.White).backgroundColor(panels).onChange((v:string)=>{this.passphrase=v})
    this.action('连接此网络',()=>{
      if(this.operation||!this.ssid||!this.passphrase){this.note('请先选择网络并输入密码');return}
      this.getUIContext().showAlertDialog({title:'切换吧唧网络？',message:'将连接 '+this.ssid+'，语音服务可能暂时中断。',primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'确认切换',action:()=>{this.joinWifi()}}})
    })
    if(this.scanHint){Text(this.scanHint).fontColor(muted).fontSize(13)}
    ForEach(this.nearby,(ap:NearbyWifi)=>{
      Row({space:10}){
        Text(ap.name).layoutWeight(1).fontColor(Color.White).maxLines(1).textOverflow({overflow:TextOverflow.Ellipsis})
        Text((ap.secure?'加密':'开放')+' · '+ap.signal+' dBm').fontColor(muted).fontSize(13)
      }.width('100%').padding(14).borderRadius(12).backgroundColor(panels).onClick(()=>{
        if(!ap.secure){this.note('暂不支持开放网络');return}
        this.ssid=ap.name;this.passphrase='';this.scroll.scrollTo({xOffset:0,yOffset:0})
      })
    },(ap:NearbyWifi)=>ap.name+':'+ap.signal+':'+ap.secure)
  }
  intervalLabel(n:number):string {return n===0?'关闭':n%60===0?n/60+' 分钟':n+' 秒'}
  @Builder
  devicePage(){
    Button('‹ 返回').enabled(!this.testing).backgroundColor(Color.Transparent).fontColor(pink).alignSelf(ItemAlign.Start).onClick(()=>this.closeDevice())
    Text('我的设备').fontSize(26).fontColor(Color.White).alignSelf(ItemAlign.Start)
    Text(this.bleInfo).fontSize(15).fontColor(muted)
    if(this.speedResult){Text(this.speedResult).fontSize(14).fontColor(pink)}
    if(!this.connected){
      if(this.bound){this.action('重新连接',()=>this.ble.reconnect())}
      else{this.action('搜索附近的吧唧',()=>{this.scan()})}
      ForEach(this.devices,(d:BadgeDevice)=>{
        this.row(d.name||'附近的吧唧',d.rssi+' dBm',()=>{this.deviceId=d.id;this.selectedName=d.name||'吧唧';this.ble.connect(d.id)})
      },(d:BadgeDevice)=>d.id)
      Button('停止连接').fontColor(muted).backgroundColor(Color.Transparent).onClick(()=>this.ble.disconnect())
    }else{
      this.row(this.selectedName,(this.status?.battery??-1)<0?'读取状态':String(this.status?.battery)+'%'+(this.status?.charging?' · 充电中':''),()=>{this.control('')})
      this.row('蓝牙测速',this.testing?this.sent+'%':'不覆盖图片',()=>{this.testSpeed()})
      if(this.bound){this.row('设备联网','加密连接',()=>{this.ssid='';this.passphrase='';this.wifiInfo='';this.nearby=[];this.scanHint='';this.wifiPage=true;this.wifiStatus()})}
      this.row('设备图库',this.deviceItems().length+' 张',()=>{this.galleryOpen=true;this.syncPictures();this.scroll.scrollTo({xOffset:0,yOffset:0})})
      Row(){
        Text('自动轮播').fontColor(Color.White).fontSize(16)
        Blank()
        Text(this.intervalLabel(this.status?.carousel??0)+(this.intervalOpen?'  −':'  ›')).fontColor(muted)
      }.width('100%').height(60).padding(17).borderRadius(14).backgroundColor(panels).onClick(()=>{this.intervalOpen=!this.intervalOpen})
      if(this.intervalOpen){
        Flex({wrap:FlexWrap.Wrap}){
          ForEach([0,5,6,10,30,60,300],(n:number)=>{
            Button(this.intervalLabel(n)).backgroundColor(this.status?.carousel===n?'#AB2D45':panels).margin(4).enabled(!this.operation).onClick(()=>{
              if(n && this.deviceItems().length<2){this.note('轮播需要至少两张图片');return}
              if(n)this.intervalSeconds=n
              this.control('R'+n);this.intervalOpen=false
            })
          })
        }.width('100%')
      }
      if((this.status?.brightness??-1)>=0){
        Text('屏幕亮度 '+this.status!.brightness+'%').fontColor(muted)
        Slider({min:20,max:100,step:5,value:this.status!.brightness}).selectedColor(pink).onChange((v:number,m:SliderChangeMode)=>{if(m===SliderChangeMode.End||m===SliderChangeMode.Click)this.control('B'+Math.round(v))})
      }
      if((this.status?.muted??-1)>=0){this.row('静音',this.status!.muted===1?'开':'关',()=>{this.control(this.status!.muted===1?'M0':'M1')})}
      Button('断开连接').enabled(!this.testing).backgroundColor(Color.Transparent).fontColor(pink).onClick(()=>this.ble.disconnect())
    }
    if(this.bound){
      Button('忘记设备').enabled(!this.sending).fontColor(muted).backgroundColor(Color.Transparent).onClick(()=>{
        this.getUIContext().showAlertDialog({title:'停止自动连接？',message:'本机将忘记吧唧。换手机还需在吧唧上解除绑定，并在系统蓝牙设置中取消配对。',primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'忘记设备',action:()=>this.ble.forget()}})
      })
    }
  }
  @Builder
  home() {
    Text(this.connected?'已连接  ·  '+((this.status?.battery??-1)>=0?this.status!.battery+'%':'读取电量中'):this.bound?'离线 · '+this.bleInfo:'五条悟  ·  赤与无下限').fontSize(14).fontColor(muted).margin({top:12})
    Stack() {
      if(this.connected){
        if(this.previews.has(this.status?.slot??0)){
          Image(this.previews.get(this.status?.slot??0)).width('96%').aspectRatio(1).borderRadius(500).clip(true).interpolation(ImageInterpolation.High)
        }else{Text('打开设备图库同步预览').fontColor(Color.White).onClick(()=>this.device())}
      }else if(this.bound && this.lastImage){Image(this.lastImage).width('96%').aspectRatio(1).borderRadius(500).clip(true)}
      else{this.picture(this.current,'96%')}
    }.width('91%').constraintSize({maxWidth:338}).aspectRatio(1).borderRadius(500).linearGradient({angle:145,colors:[['#EBDDE4',0],['#342536',0.43],['#A45769',0.84],['#D8C6D5',1]]}).shadow({radius:38,color:'#4FAB2C46',offsetY:10}).margin({top:20,bottom:20})
    .gesture(PanGesture({direction:PanDirection.Horizontal,distance:35}).onActionEnd((event:GestureEvent)=>{if(this.connected)this.stepPicture(event.offsetX<0?1:-1)}))
    Text(this.connected?'正在展示':this.bound&&this.lastImage?'上次同步':'手机预览').fontColor(muted).fontSize(13)
    Text(this.connected?this.titleFor(this.status?.slot??0):this.bound&&this.lastImage?this.lastName:this.name(this.current)).fontSize(23).fontColor(Color.White).fontWeight(FontWeight.Bold)
    if(this.connected){
      Row({space:8}){
        Button('上一张').backgroundColor(panels).onClick(()=>this.stepPicture(-1))
        Button((this.status?.carousel??0)>0?'暂停':'轮播').backgroundColor('#AB2D45').onClick(()=>this.control((this.status?.carousel??0)>0?'R0':'R'+this.intervalSeconds))
        Button('下一张').backgroundColor(panels).onClick(()=>this.stepPicture(1))
      }.enabled(!this.operation && this.deviceItems().length>1)
    }
    this.action('换一张',()=>{this.filter=0;this.go(1)})
    if(this.connected){
      this.row('我的吧唧','已连接',()=>this.device())
    }else{
      this.row('我的吧唧','未连接',()=>this.device())
    }
  }
  @Builder
  segments(labels:string[],idx:number,fn:(i:number)=>void) {
    Row() {
      ForEach(labels,(s:string,i:number)=>{
        Button(s,{type:ButtonType.Normal}).layoutWeight(1).height(42).borderRadius(10).fontSize(15).backgroundColor(i===idx?'#502536':Color.Transparent).fontColor(i===idx?'#FFCAD4':muted).onClick(()=>fn(i))
      })
    }.padding(4).backgroundColor(panels).borderRadius(13).width('100%')
  }
  @Builder
  gallery() {
    if(this.sending){
      this.picture(this.selected[this.batchIndex],'60%')
      Text('第 '+(this.batchIndex+1)+' / '+this.selected.length+' 张 · '+this.sent+'%').fontColor(Color.White)
      Progress({value:100*this.batchIndex+this.sent,total:100*this.selected.length,type:ProgressType.Linear}).width('100%').color(pink)
      Text(this.sent===100?'等待吧唧确认…':this.transferInfo()).fontColor(muted)
      Button('停止批量发送').fontColor(pink).backgroundColor(panels).onClick(()=>{this.stopBatch=true;this.ble.cancel()})
    }else{
    this.segments(['主题图库','我的收藏'],this.filter,(i:number)=>{this.filter=i;this.query=''})
    TextInput({placeholder:'搜索作品',text:this.query}).height(48).backgroundColor(panels).fontColor(Color.White).placeholderColor(muted).borderRadius(12).onChange((s:string)=>{this.query=s})
    if (!this.list().length) {
      Text(this.query?'没有匹配的作品':'点开一张主题图，收藏到这里').fontColor(muted).margin(30)
    }
    Flex({wrap:FlexWrap.Wrap,justifyContent:FlexAlign.SpaceBetween}) {
      ForEach(this.list(),(id:number)=>{
        Column({space:8}) {
          Stack({alignContent:Alignment.TopEnd}) {
            this.picture(id,'100%')
            if(this.selecting){
              Text(this.selected.includes(id)?String(this.selected.indexOf(id)+1):'').width(30).height(30).borderRadius(15).textAlign(TextAlign.Center)
                .fontColor(Color.White).backgroundColor(this.selected.includes(id)?'#AB2D45':panels).border({width:1,color:pink})
            }
          }.width('100%')
          Text(this.name(id)).fontColor('#EFEDF3').fontSize(14).maxLines(1).textOverflow({overflow:TextOverflow.Ellipsis})
        }.width('47%').margin({bottom:20}).onClick(()=>this.selectItem(id))
      },(id:number)=>id.toString()+':'+this.selecting+':'+this.selected.indexOf(id))
    }.width('100%')
    }
  }
  @Builder
  creation() {
    this.segments(['相册裁剪','AI 生图'],this.mode,(i:number)=>{this.mode=i})
    if (this.mode===0) {
      if (this.uri) {
        Stack() {
          Image(this.uri==='generated'?this.cropImage:(this.uri==='sample'?art[0]:this.uri)).width('100%').height('100%').objectFit(ImageFit.Fill)
            .draggable(false)
            .scale({x:this.zoom*Math.max(1,this.ratio),y:this.zoom*Math.max(1,1/this.ratio)})
            .translate({x:(this.shiftX*100)+'%',y:(this.shiftY*100)+'%'})
            .onComplete((event)=>{
              if (event && event.width>0 && event.height>0) {
                this.ratio=event.width/event.height
                this.moveCrop(this.shiftX,this.shiftY)
                this.ready=true
              }
            }).onError(()=>{this.ready=false;this.note('图片加载失败，请重新选图')})
          Circle().width('100%').height('100%').fill(Color.Transparent).stroke(Color.White).strokeWidth(this.whiteEdge?'6%':0)
        }.width('78%').aspectRatio(1).borderRadius(500).clip(true).id('badgeCrop')
          .onAreaChange((oldArea,area)=>{this.frameWidth=Number(area.width)})
          .priorityGesture(PanGesture({fingers:1,direction:PanDirection.All,distance:3})
            .onActionStart(()=>{this.startX=this.shiftX;this.startY=this.shiftY})
            .onActionUpdate((event:GestureEvent)=>{
              if(this.ready && !this.busy && this.frameWidth>0) {
                this.moveCrop(this.startX+event.offsetX/this.frameWidth,this.startY+event.offsetY/this.frameWidth)
              }
            }))
        Row() {
          Text('拖动图片调整位置').fontSize(14).fontColor(muted)
          Blank()
          Button('重置位置').backgroundColor(Color.Transparent).fontColor(pink).enabled(!this.busy).onClick(()=>this.resetCrop())
        }.width('100%')
        Slider({value:this.zoom,min:1,max:3,step:0.05}).enabled(!this.busy).selectedColor(pink).onChange((v:number)=>{this.resizeCrop(v)})
        this.row('白色描边',this.whiteEdge?'已开启':'已关闭',()=>{if(!this.busy)this.whiteEdge=!this.whiteEdge})
        this.action(this.busy?'保存中…':'保存到收藏',()=>{this.save()})
        Button('重新选图').backgroundColor(Color.Transparent).fontColor(muted).onClick(()=>{this.pick()})
      } else {
        Image($r('app.media.ic_plus')).width(70).margin({top:70})
        Text('裁成适合吧唧的圆形图片').fontColor(muted).margin({bottom:24})
        this.action('从相册选择',()=>{this.pick()})
        Button('用主题图试试').backgroundColor(Color.Transparent).fontColor(muted).onClick(()=>this.setPicture('sample'))
      }
    } else {
      TextArea({placeholder:'描述你想要的吧唧画面…',text:this.idea}).height(112).fontColor(Color.White).backgroundColor(panels).maxLength(600).enabled(!this.generating).onChange((s:string)=>{this.idea=s})
      Row({space:5}) {
        ForEach(styles,(name:string,i:number)=>{
          Button(name,{type:ButtonType.Normal}).layoutWeight(1).height(44).padding(0).borderRadius(12).fontSize(14)
            .backgroundColor(this.styleIndex===i?'#652A40':panels).fontColor(this.styleIndex===i?'#FFD5DE':muted)
            .enabled(!this.generating).onClick(()=>{this.styleIndex=this.styleIndex===i?-1:i})
        })
      }.width('100%')
      this.action(this.generating?'生成中…':this.configured?'生成我的吧唧':'设置 AI 服务',()=>{this.generate()})
      Text('风格可选 · 每次生成 1 张，可能扣费。仅发送文字描述。').fontSize(13).fontColor(muted).lineHeight(21)
      if(this.feedback){Text(this.feedback).fontSize(14).fontColor(pink)}
      if(this.generated && !this.generating){
        Image(this.generated).width('74%').aspectRatio(1).objectFit(ImageFit.Contain).borderRadius(16)
        this.action('调整圆框并收藏',()=>{
          this.cropImage=this.generated
          this.ready=false
          this.setPicture('generated')
          this.mode=0
          this.scroll.scrollTo({xOffset:0,yOffset:0})
        })
      }
    }
  }
  @Builder
  aiSettings() {
    Button('‹ 返回').backgroundColor(Color.Transparent).fontColor(pink).alignSelf(ItemAlign.Start).enabled(!this.configuring).onClick(()=>this.closeConfig())
    Text('AI 服务设置').fontSize(26).fontColor(Color.White).alignSelf(ItemAlign.Start)
    Text('服务地址').fontColor(muted).alignSelf(ItemAlign.Start)
    TextInput({text:this.address,placeholder:'https://www.xsf1.cc/v1'}).fontColor(Color.White).backgroundColor(panels).onChange((v:string)=>{this.address=v})
    Text('模型名称').fontColor(muted).alignSelf(ItemAlign.Start)
    TextInput({text:this.model}).maxLength(160).fontColor(Color.White).backgroundColor(panels).onChange((v:string)=>{this.model=v})
    Text('API Key').fontColor(muted).alignSelf(ItemAlign.Start)
    TextInput({text:this.draftKey,placeholder:this.configured && endpoint(this.address)===this.savedUrl?'已保存，留空保留原密钥':'粘贴服务密钥'}).type(InputType.Password).showPasswordIcon(false).enableAutoFill(false).fontColor(Color.White).backgroundColor(panels).onChange((v:string)=>{this.draftKey=v})
    Text('仅填写可信的 HTTPS 生图接口，需返回 b64_json。密钥保存在本机安全存储中，更换地址需重新填写。').fontColor(muted).fontSize(13).lineHeight(21)
    this.action(this.configuring?'保存中…':'保存设置',()=>{this.applyConfig()})
    if(this.configured){
      Button('清除本机配置').fontColor(pink).backgroundColor(Color.Transparent).enabled(!this.configuring).onClick(()=>{
        this.getUIContext().showAlertDialog({title:'清除 AI 服务设置？',message:'将移除本机保存的密钥、地址和模型，不影响已有作品。',primaryButton:{value:'取消',action:()=>{}},secondaryButton:{value:'确认清除',action:()=>{this.clearService()}}})
      })
    }
  }
  build() {
    Column() {
      Row({space:8}) {
        Image($r('app.media.ic_infinity')).width(32).height(32).fillColor(pink)
        Text('碰个头').fontSize(19).fontWeight(FontWeight.Bold).fontColor('#EFEDF3')
        if(this.tab===1 && this.detail<0 && !this.deviceOpen && !this.sending){
          Blank()
          Button(this.selecting?'取消多选':'多选').enabled(!this.operation).fontColor(pink).backgroundColor(Color.Transparent).onClick(()=>{
            if(this.selecting)this.endSelection();else this.selecting=true
          })
        }
      }.width('100%').height(56).padding({left:18})
      Scroll(this.scroll) {
        Column({space:14}) {
          if (this.castOpen) {
            this.castPanel()
          } else if (this.wifiPage) {
            this.wifiSettings()
          } else if (this.galleryOpen) {
            this.deviceGallery()
          } else if (this.deviceOpen) {
            this.devicePage()
          } else if (this.settingsOpen) {
            this.aiSettings()
          } else if (this.editingName && this.detail>=12) {
            Text('重命名作品').fontSize(24).fontColor(Color.White).alignSelf(ItemAlign.Start)
            TextInput({text:this.draftName,placeholder:'输入作品名称，最多 24 个字符'})
              .backgroundColor(panels).fontColor(Color.White).height(52).maxLength(24)
              .cancelButton({style:CancelButtonStyle.INPUT}).onChange((s:string)=>{this.draftName=s})
              .enterKeyType(EnterKeyType.Done).onSubmit(()=>this.saveName())
            this.action('保存名称',()=>this.saveName())
            Button('取消').fontColor(muted).backgroundColor(Color.Transparent).onClick(()=>{this.editingName=false})
          } else if (this.detail>=0) {
            Button('‹ 返回图库').enabled(!this.sending).fontColor(pink).backgroundColor(Color.Transparent).alignSelf(ItemAlign.Start).onClick(()=>{this.detail=-1})
            this.picture(this.detail,'82%')
            Row() {
              Text(this.name(this.detail)).fontSize(22).fontColor(Color.White).layoutWeight(1).maxLines(2).textOverflow({overflow:TextOverflow.Ellipsis})
              if(this.detail>=12 && !this.sending){
                Button('重命名').fontColor(pink).backgroundColor(Color.Transparent).height(48).onClick(()=>{
                  this.draftName=this.name(this.detail); this.editingName=true
                  this.scroll.scrollTo({xOffset:0,yOffset:0})
                })
              }
            }.width('100%')
            if(this.sending){
              Progress({value:this.sent,total:100,type:ProgressType.Linear}).width('100%').color(pink)
              Text(this.sent===100?'等待吧唧确认…':this.transferInfo()+' · '+this.sent+'%').fontColor(muted)
              Button('取消传输').enabled(this.sent<100).onClick(()=>this.ble.cancel())
            }else{
              this.action('发送到我的吧唧',()=>{this.chooseSlot(this.detail)})
              this.row('万人同频','多人同屏',()=>{
                if(this.operation)return
                this.castPhase='idle';this.castErrors=0;this.castOpen=true
                this.scroll.scrollTo({xOffset:0,yOffset:0})
              })
              this.row('设为首页预览','仅手机',()=>{this.current=this.detail;this.go(0)})
            }
            if (this.sending) {
              Text('请勿断开蓝牙').fontColor(muted)
            } else if (this.detail<12) {
              this.row(this.saved().includes(this.detail)?'取消收藏':'收藏','',()=>{
                const id=this.detail
                this.favorites=JSON.stringify(this.saved().includes(id)?this.saved().filter((n:number)=>n!==id):[id,...this.saved()])
              })
            } else {
              Button('删除作品').fontColor(pink).backgroundColor(Color.Transparent).height(48)
                .onClick(()=>this.confirmDelete(this.detail))
            }
          } else if (this.tab===0) {
            this.home()
          } else {
            Text(tabs[this.tab]).fontColor(Color.White).fontSize(27).fontWeight(FontWeight.Bold).alignSelf(ItemAlign.Start)
            if (this.tab===1) { this.gallery() }
            else if (this.tab===2) { this.creation() }
            else if (this.tab===3) {
              Image($r('app.media.ic_tap')).width(100).height(100).margin({top:70})
              Text('碰一碰，换吧唧').fontColor(Color.White).fontSize(23)
              Text('双方确认后才会交换图片。\n添加好友需要另行同意。').textAlign(TextAlign.Center).fontColor(muted).lineHeight(26)
              Text('碰一碰未接入').fontColor(pink)
            } else {
              this.row('我的设备',this.connected?'已连接':'未连接',()=>this.device())
              this.row('AI 服务设置',this.generating?'生成中':this.configured?'已配置':'未配置',()=>this.showConfig())
              this.row('家长守护','未接入',()=>this.note('内容审核与使用时段尚未接入'))
              this.row('隐私设置','本机存储',()=>this.note('照片只在本机裁剪，不上传至网络'))
            }
          }
        }.width('100%').padding({left:22,right:22,top:12,bottom:26})
      }.layoutWeight(1).width('100%').align(Alignment.Top).scrollBar(BarState.Off)
      if(this.selecting && !this.sending && !this.deviceOpen){
        Column({space:6}){
          if(this.batchResult){Text(this.batchResult).fontColor(muted).fontSize(14)}
          Button(this.selected.length?'发送到吧唧（'+this.selected.length+' 张）':'请选择要发送的图片').width('100%').height(48)
            .backgroundColor('#AB2D45').enabled(this.selected.length>0 && !this.operation).onClick(()=>{this.planBatch()})
        }.padding({left:20,right:20,top:6,bottom:8})
      }
      Row() {
        ForEach(this.indices,(i:number)=>{
          Column({space:4}) {
            Image(icons[i]).width(30).height(30).fillColor(this.tab===i?pink:muted)
            Text(tabs[i]).fontSize(13).fontColor(this.tab===i?pink:muted)
            Row().width(17).height(3).borderRadius(3).backgroundColor(this.tab===i?pink:Color.Transparent)
          }.layoutWeight(1).padding({top:9,bottom:10}).onClick(()=>this.go(i))
        })
      }.width('100%').backgroundColor('#1B1923')
    }.width('100%').height('100%').backgroundColor('#121219')
  }
}
