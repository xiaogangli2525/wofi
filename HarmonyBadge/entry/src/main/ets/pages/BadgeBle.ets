import { ble, constant, connection } from '@kit.ConnectivityKit'
import { image } from '@kit.ImageKit'
import { util } from '@kit.ArkTS'
import { jpegFrame, jpegCrc32 } from './JpegFrame'

// MSPX only. The older firmware advertises Muse's primary UUID rather than MSPX.
const MSPX = '4d505853-0001-4000-8000-6c696e6b6267'
const MUSE = '7fdd3d1c-38ea-46cf-8b46-314ecf5f240c'
const CMD = '4d505853-0002-4000-8000-6c696e6b6267'
const DAT = '4d505853-0003-4000-8000-6c696e6b6267'
const STA = '4d505853-0004-4000-8000-6c696e6b6267'
const FRAME_BYTES = 466 * 466 * 2
// Only the device reference lives here. HarmonyOS keeps the pairing keys.
const BOND_REF = 'badgeTrustedDeviceV1'
PersistentStorage.persistProp(BOND_REF, '')
interface BondRef { id: string; name: string }
function restoredBond(): BondRef | undefined {
  const raw = AppStorage.get<string>(BOND_REF)
  if (!raw) return undefined
  try {
    const ref = JSON.parse(raw) as BondRef
    if (/^([0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(ref.id) && typeof ref.name === 'string') return ref
  } catch { /* A corrupt reference never authorizes a scan or connection. */ }
  return undefined
}
function bonded(id: string): boolean {
  try { return connection.getPairState(id) === connection.BondState.BOND_STATE_BONDED }
  catch { return false }
}

export interface BadgeDevice {
  id: string
  name: string
  rssi: number
}
export interface PictureMeta {
  slot: number
  crc: string
  name: string
}
export interface BadgeStatus {
  battery: number
  charging: boolean
  slot: number
  occupied: string // '' unknown; '-' verified empty; otherwise comma-separated slot IDs
  available: number[]
  brightness: number
  muted: number
  carousel: number
  thumbnail: boolean
  metadata: boolean
}
export interface BadgeListener {
  onBinding?: (id: string, name: string) => void
  onDevices: (devices: BadgeDevice[]) => void
  onState: (ready: boolean, message: string) => void
  onStatus: (status: BadgeStatus) => void
  onProgress: (done: number, total: number) => void
}

function numberField(line: string, key: string): number {
  const token = line.split(' ').find((s: string) => s.startsWith(key + '='))
  if (!token) return -1
  const value = token.slice(key.length + 1)
  return /^\d+$/.test(value) ? Number(value) : -1
}
function statusOf(line: string): BadgeStatus {
  const slots = line.match(/(?:^| )occ=(-|[123](?:,[123]){0,2})(?: |$)/)
  let occupied=slots?slots[1]:''
  let available:number[]=[1,2,3]
  if(numberField(line,'v')===2){
    const used=line.match(/(?:^| )used=([0-9a-f]{6})(?: |$)/i)
    const avail=line.match(/(?:^| )avail=([0-9a-f]{6})(?: |$)/i)
    if(!used||!avail)throw new Error('设备图库状态不完整，请重新连接')
    const mask=parseInt(used[1],16), capacity=parseInt(avail[1],16)
    if((mask&capacity)!==mask)throw new Error('图库状态变动，请刷新')
    available=[]
    const ids:number[]=[]
    for(let i=0;i<24;i++){
      if(capacity&(1<<i))available.push(i+1)
      if(mask&(1<<i))ids.push(i+1)
    }
    occupied=ids.length?ids.join(','):'-'
  }
  return {
    battery: numberField(line, 'bat'), charging: numberField(line, 'chg') === 1,
    slot: numberField(line, 'slot'), occupied: occupied,available:available,
    brightness: numberField(line, 'br'), muted: numberField(line, 'mute'),
    carousel: numberField(line, 'car'), thumbnail: numberField(line, 'thumb') === 1,
    metadata: numberField(line, 'meta') === 1
  }
}
function text(bytes: ArrayBuffer): string {
  return util.TextDecoder.create('utf-8').decodeToString(new Uint8Array(bytes)).trim()
}
function nameHex(value: string): string {
  const bytes = new util.TextEncoder().encodeInto(value)
  if (!bytes.length || bytes.length > 72 || /[\x00-\x1f\x7f]/.test(value)) throw new Error('名称不能为空或超过 72 个 UTF-8 字节')
  let hex = ''
  for (let i = 0; i < bytes.length; i++) hex += ('0' + bytes[i].toString(16)).slice(-2)
  return hex
}
function parseInfo(line: string, slot: number): PictureMeta {
  const parts = line.match(/^OK info ([1-9]|1\d|2[0-4]) ([0-9a-f]{8}) (-|(?:[0-9a-fA-F]{2}){1,72})$/)
  if (!parts || Number(parts[1]) !== slot) throw new Error('设备图片信息不完整，请重新读取')
  const hex = parts[3]
  let name = ''
  if (hex !== '-') {
    const bytes = new Uint8Array(hex.length / 2)
    for (let i = 0; i < bytes.length; i++) bytes[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16)
    name = util.TextDecoder.create('utf-8').decodeToString(bytes)
    if (nameHex(name) !== hex.toLowerCase()) throw new Error('图片名称编码错误')
  }
  return { slot: slot, crc: parts[2], name: name }
}
function expectedAck(cmd: string): string {
  if (/^S([1-9]|1\d|2[0-4])$/.test(cmd)) return 'OK select ' + cmd.slice(1)
  if (/^D([1-9]|1\d|2[0-4])$/.test(cmd)) return 'OK clear ' + cmd.slice(1)
  if (/^R(0|[1-9]\d{0,3})$/.test(cmd) && Number(cmd.slice(1)) <= 3600) return 'OK carousel ' + cmd.slice(1)
  if (/^B([2-9]\d|100)$/.test(cmd)) return 'OK brightness ' + cmd.slice(1)
  if (/^M[01]$/.test(cmd)) return 'OK mute ' + cmd.slice(1)
  if (cmd === 'E') return 'OK exit'
  throw new Error('不支持的设备指令')
}

// All callbacks, deadlines and transfers are scoped to a single GATT connection.
class Session {
  client: ble.GattClientDevice
  device: BadgeDevice
  automatic: boolean
  authenticated: boolean = false
  bondChanged?: (change: connection.BondStateParam) => void
  ready: boolean = false
  busy: boolean = false
  discovering: boolean = false
  uploading: boolean = false
  cancelled: boolean = false
  committing: boolean = false
  reliableOnly: boolean = false
  metadata: boolean = false
  uploadedCrc: string = ''
  mtu: number = 23
  timer: number = -1
  cmd?: ble.BLECharacteristic
  dat?: ble.BLECharacteristic
  sta?: ble.BLECharacteristic
  ack?: (line: string) => void
  thumbReply?: (packet: Uint8Array) => void
  interrupt?: () => void
  received: number = 0
  total: number = 0
  constructor(client: ble.GattClientDevice, device: BadgeDevice, automatic: boolean) {
    this.client = client
    this.device = device
    this.automatic = automatic
  }
}

export class BadgeBle {
  private listener: BadgeListener
  private devices: BadgeDevice[] = []
  private scanTimer: number = -1
  private link?: Session
  private trusted: BondRef | undefined = restoredBond()
  private foreground: boolean = false
  private manualStop: boolean = false
  private autoScan: boolean = false
  private retryTimer: number = -1
  private retryDelay: number = 1500
  constructor(listener: BadgeListener) { this.listener = listener }
  isReady(): boolean { return this.link?.ready === true }
  isBusy(): boolean { return this.link?.busy === true }
  boundId(): string { return this.trusted?.id ?? '' }
  private clearRetry(): void {
    if (this.retryTimer >= 0) clearTimeout(this.retryTimer)
    this.retryTimer = -1
  }
  private announceBinding(): void {
    this.listener.onBinding?.(this.boundId(), this.trusted?.name ?? '')
  }
  setForeground(active: boolean): void {
    this.foreground = active
    if (!active) {
      this.clearRetry()
      this.stopScan()
      if (this.link?.automatic && !this.link.ready) this.drop(this.link, '重连已暂停')
      return
    }
    this.announceBinding()
    if (!this.manualStop && !this.link && this.scanTimer < 0 && this.trusted) this.reconnect()
  }
  private scheduleRetry(): void {
    if (!this.foreground || !this.trusted || this.manualStop || this.link || this.scanTimer >= 0 || this.retryTimer >= 0) return
    this.retryTimer = setTimeout(() => {
      this.retryTimer = -1
      if (!this.manualStop) this.reconnect()
    }, this.retryDelay)
    this.retryDelay = Math.min(this.retryDelay * 2, 30000)
  }
  reconnect(): void {
    if (!this.foreground || this.link || !this.trusted) return
    this.manualStop = false
    this.clearRetry()
    this.stopScan()
    if (!bonded(this.trusted.id)) {
      this.listener.onState(false, '请检查蓝牙、附近设备权限与系统配对；配对已失效时请重新绑定')
      this.scheduleRetry()
      return
    }
    this.beginScan(true)
  }
  forget(): void {
    this.disconnect()
    this.trusted = undefined
    AppStorage.setOrCreate<string>(BOND_REF, '')
    this.devices = []
    this.listener.onDevices([])
    this.announceBinding()
    this.listener.onState(false, '已忘记此设备，请在系统蓝牙设置和吧唧端分别解除配对')
  }

  private found = (results: ble.ScanResult[]): void => {
    if (this.scanTimer < 0) return
    for (const r of results) {
      if (!r.deviceId || !r.connectable) continue
      if (this.autoScan) {
        if (!this.foreground || this.manualStop || !this.trusted || this.trusted.id !== r.deviceId || !bonded(r.deviceId)) continue
        const known: BadgeDevice = { id: this.trusted.id, name: this.trusted.name, rssi: r.rssi }
        this.stopScan()
        this.open(known, true)
        return
      }
      const index = this.devices.findIndex((d: BadgeDevice) => d.id === r.deviceId)
      const item: BadgeDevice = { id: r.deviceId, name: r.deviceName || (index >= 0 ? this.devices[index].name : '吧唧候选设备'), rssi: r.rssi }
      if (index < 0) this.devices.push(item)
      else this.devices[index] = item
    }
    this.listener.onDevices(this.devices.slice())
  }
  scan(): void {
    if (this.link) return
    this.clearRetry()
    this.manualStop = true
    this.beginScan(false)
  }
  private beginScan(auto: boolean): void {
    this.stopScan()
    this.autoScan = auto
    this.devices = []
    this.listener.onDevices([])
    try {
      this.scanTimer = setTimeout(() => {
        this.stopScan()
        if (auto) {
          this.listener.onState(false, '已绑定的吧唧不在附近，稍后自动重试')
          this.scheduleRetry()
          return
        }
        this.listener.onState(false, this.devices.length ? '请选择要连接的吧唧' : '未发现吧唧，请开启设备蓝牙广播后重试')
      }, 12000)
      ble.on('BLEDeviceFind', this.found)
      ble.startBLEScan([{ serviceUuid: MSPX }, { serviceUuid: MUSE }], { dutyMode: ble.ScanDuty.SCAN_MODE_LOW_LATENCY })
      this.listener.onState(false, auto ? '正在寻找已绑定的吧唧…' : '正在搜索附近的吧唧…')
    } catch {
      this.stopScan()
      this.listener.onState(false, '扫描失败，请打开蓝牙并允许蓝牙权限')
      if (auto) this.scheduleRetry()
    }
  }
  stopScan(): void {
    if (this.scanTimer < 0) return
    clearTimeout(this.scanTimer)
    this.scanTimer = -1
    this.autoScan = false
    try { ble.off('BLEDeviceFind', this.found) } catch {}
    try { ble.stopBLEScan() } catch {}
  }
  connect(id: string): void {
    if (this.link) return
    const chosen = this.devices.find((it: BadgeDevice) => it.id === id)
    if (!chosen) {
      this.listener.onState(false, '请先扫描并选择附近的吧唧')
      return
    }
    if (this.trusted && this.trusted.id !== id) {
      this.listener.onState(false, '请先忘记原来的吧唧，再绑定另一台')
      this.announceBinding()
      return
    }
    this.clearRetry()
    this.stopScan()
    this.open(chosen, false)
  }
  private open(device: BadgeDevice, automatic: boolean): void {
    if (this.link || (automatic && (!this.foreground || this.manualStop || this.boundId() !== device.id || !bonded(device.id)))) return
    try {
      const client = ble.createGattClientDevice(device.id)
      const s = new Session(client, device, automatic)
      this.link = s
      s.timer = setTimeout(() => this.drop(s, '连接或配对超时，请重新连接'), automatic ? 25000 : 90000)
      s.bondChanged = (change: connection.BondStateParam): void => {
        if (this.link !== s || change.deviceId !== s.device.id) return
        if (change.state === connection.BondState.BOND_STATE_INVALID) {
          this.manualStop = true
          this.drop(s, '系统未完成配对，请核对两端数字并分别确认')
        }
      }
      connection.on('bondStateChange', s.bondChanged)
      client.on('BLEConnectionStateChange', (ev: ble.BLEConnectionChangeState) => {
        if (s !== this.link) return
        if (ev.state === constant.ProfileConnectionState.STATE_DISCONNECTED) this.drop(s, '蓝牙连接已断开')
        if (ev.state === constant.ProfileConnectionState.STATE_CONNECTED && !s.discovering) {
          s.discovering = true
          this.prepare(s)
        }
      })
      client.on('BLEMtuChange', (mtu: number) => { if (mtu >= 23) s.mtu = mtu })
      client.on('BLECharacteristicChange', (ch: ble.BLECharacteristic) => {
        if (s === this.link && ch.serviceUuid.toLowerCase() === MSPX && ch.characteristicUuid.toLowerCase() === STA) {
          const packet = new Uint8Array(ch.characteristicValue)
          if (packet[0] === 0x54) {
            // T packets contain binary JPEG data, not UTF-8 status messages.
            s.thumbReply?.(packet.slice())
          } else {
            this.receive(s, text(ch.characteristicValue))
          }
        }
      })
      this.listener.onState(false, '正在连接吧唧…')
      client.connect()
    } catch {
      if (this.link) this.drop(this.link, '无法连接，请检查蓝牙权限和设备状态')
      else { this.listener.onState(false, '无法建立蓝牙连接'); if (automatic) this.scheduleRetry() }
    }
  }
  private async pair(s: Session): Promise<void> {
    if (bonded(s.device.id)) return
    if (s.automatic || s !== this.link) throw new Error('系统未配对')
    this.listener.onState(false, '请核对两端数字，一致时在吧唧和手机分别确认')
    // pairDevice() only starts the system procedure; never accept a PIN in app code.
    // The badge also sends a security request on CONNECT. Give the OS dialog a
    // head start; request pairing ourselves only if the OS has not started it.
    await new Promise<void>((resolve) => { setTimeout(resolve, 900) })
    if (s !== this.link || bonded(s.device.id)) return
    if (connection.getPairState(s.device.id) === connection.BondState.BOND_STATE_INVALID) {
      try { await connection.pairDevice(s.device.id) }
      catch {
        if (connection.getPairState(s.device.id) === connection.BondState.BOND_STATE_INVALID) throw new Error('配对未完成')
      }
    }
    while (s === this.link && !bonded(s.device.id)) {
      await new Promise<void>((resolve) => { setTimeout(resolve, 300) })
    }
  }
  private async prepare(s: Session): Promise<void> {
    try {
      this.listener.onState(false, '正在识别传图服务…')
      const services = await s.client.getServices()
      if (s !== this.link) return
      const svc = services.find((v: ble.GattService) => v.serviceUuid.toLowerCase() === MSPX)
      if (!svc) { this.drop(s, '未发现 MSPX 服务，请确认吧唧固件版本'); return }
      s.cmd = svc.characteristics.find((v: ble.BLECharacteristic) => v.characteristicUuid.toLowerCase() === CMD)
      s.dat = svc.characteristics.find((v: ble.BLECharacteristic) => v.characteristicUuid.toLowerCase() === DAT)
      s.sta = svc.characteristics.find((v: ble.BLECharacteristic) => v.characteristicUuid.toLowerCase() === STA)
      if (!s.cmd || !s.dat || !s.sta) { this.drop(s, '吧唧传图服务不完整'); return }
      await this.pair(s)
      if (s !== this.link || !bonded(s.device.id)) { this.drop(s, '请完成蓝牙配对'); return }
      this.listener.onState(false, '正在验证安全连接…')
      try {
        s.client.setBLEMtuSize(256)
        await new Promise<void>((resolve) => { setTimeout(resolve, 550) })
      } catch { /* Until the callback arrives the actual payload is at most 20 bytes. */ }
      if (s !== this.link) return
      let subscribed = false
      let verified = false
      for (let attempt = 0; attempt < 20 && s === this.link; attempt++) {
        if (!bonded(s.device.id)) break
        try {
          if (!subscribed) {
            await s.client.setCharacteristicChangeNotification(s.sta, true)
            subscribed = true
          }
          if (s !== this.link) return
          const status = await this.guarded(s, s.client.readCharacteristicValue(s.sta), 7000)
          if (s !== this.link) return
          const line = text(status.characteristicValue)
          if (line.startsWith('ST ') && numberField(line, 'auth') === 1 && bonded(s.device.id)) {
            const parsed = statusOf(line)
            s.authenticated = true
            if (!s.automatic) {
              const ref: BondRef = { id: s.device.id, name: s.device.name }
              AppStorage.setOrCreate<string>(BOND_REF, JSON.stringify(ref))
              this.trusted = ref
            }
            this.announceBinding()
            s.metadata = parsed.metadata
            this.listener.onStatus(parsed)
            verified = true
            break
          }
        } catch { /* The firmware may still be finishing encryption. */ }
        await new Promise<void>((resolve) => { setTimeout(resolve, 400) })
      }
      if (s !== this.link) return
      if (!verified) {
        this.manualStop = true
        this.drop(s, '安全认证失败，请核对固件、配对码及绑定状态')
        return
      }
      this.manualStop = false
      this.retryDelay = 1500
      clearTimeout(s.timer)
      s.ready = true
      this.listener.onState(true, '已连接')
    } catch { this.drop(s, '配对或服务初始化失败，请在吧唧上开启绑定后重试') }
  }
  private drop(s: Session, reason: string): void {
    if (s !== this.link) return
    this.link = undefined
    clearTimeout(s.timer)
    s.ready = false
    s.authenticated = false
    s.interrupt?.()
    if (s.bondChanged) { try { connection.off('bondStateChange', s.bondChanged) } catch {} }
    try { s.client.off('BLECharacteristicChange') } catch {}
    try { s.client.off('BLEMtuChange') } catch {}
    try { s.client.off('BLEConnectionStateChange') } catch {}
    try { s.client.disconnect() } catch {}
    try { s.client.close() } catch {}
    this.listener.onState(false, reason)
    this.scheduleRetry()
  }
  disconnect(): void {
    this.manualStop = true
    this.clearRetry()
    this.stopScan()
    if (this.link) this.drop(this.link, '已断开')
    else this.listener.onState(false, '未连接')
  }
  private reserve(): Session {
    const s = this.link
    if (!s || !s.ready) throw new Error('请先连接吧唧')
    if (!s.authenticated || s.device.id !== this.boundId() || !bonded(s.device.id)) {
      this.manualStop = true
      this.drop(s, '安全连接失效，请重新绑定')
      throw new Error('安全连接失效')
    }
    if (s.busy) throw new Error('设备正忙，请稍后再试')
    s.busy = true
    return s
  }
  // One ATT operation at a time. A timed-out write may still have arrived;
  // tear down the connection rather than duplicating a chunk without offsets.
  private async guarded<T>(s: Session, op: Promise<T>, ms: number): Promise<T> {
    let timer = -1
    const deadline = new Promise<T>((resolve, reject) => {
      s.interrupt = () => reject(new Error('蓝牙连接已断开'))
      timer = setTimeout(() => {
        reject(new Error('等待吧唧响应超时，请重新连接'))
        this.drop(s, '设备响应超时，请重新连接')
      }, ms)
    })
    try { return await Promise.race([op, deadline]) }
    finally { clearTimeout(timer); s.interrupt = undefined }
  }
  private receive(s: Session, line: string): void {
    if (line.startsWith('P ') && s.uploading) {
      const counts = line.slice(2).split('/')
      const done = Number(counts[0])
      if (Number(counts[1]) === s.total && done > s.received && done <= s.total) {
        s.received = done
        this.listener.onProgress(done, s.total)
      }
      return
    }
    if (line.startsWith('OK ') || line.startsWith('ERR ')) s.ack?.(line)
  }
  private async read(s: Session): Promise<string> {
    if (s !== this.link || !s.sta) throw new Error('设备未连接')
    const value = await this.guarded(s, s.client.readCharacteristicValue(s.sta), 8000)
    if (s !== this.link) throw new Error('设备已断开')
    const line = text(value.characteristicValue)
    if (!line.startsWith('ST ')) throw new Error('设备状态格式不兼容')
    if (numberField(line, 'auth') !== 1) {
      this.manualStop = true
      this.drop(s, '设备未授权，已断开')
      throw new Error('设备未授权')
    }
    const status = statusOf(line)
    s.metadata = status.metadata
    this.listener.onStatus(status)
    return line
  }
  async refresh(): Promise<BadgeStatus> {
    const s = this.reserve()
    try { return statusOf(await this.read(s)) } finally { s.busy = false }
  }
  private async write(s: Session, ch: ble.BLECharacteristic, data: ArrayBuffer, type: ble.GattWriteType): Promise<void> {
    if (s !== this.link || !s.authenticated || !s.ready) throw new Error('安全连接不可用')
    ch.characteristicValue = data
    await s.client.writeCharacteristicValue(ch, type)
  }
  private async request(s: Session, cmd: string, expected: string, prefix: boolean = false): Promise<string> {
    if (!s.cmd || s !== this.link) throw new Error('设备未连接')
    // NimBLE may deliver the business response before the ATT write completes.
    const reply = new Promise<string>((resolve) => {
      s.ack = (line: string) => { if ((prefix ? line.startsWith(expected) : line === expected) || line.startsWith('ERR ')) resolve(line) }
    })
    const bytes = new util.TextEncoder().encodeInto(cmd).buffer as ArrayBuffer
    try {
      const sent = this.write(s, s.cmd, bytes, ble.GattWriteType.WRITE)
      const line = await this.guarded(s, sent.then(() => reply), cmd === 'C' || cmd.startsWith('D') ? 35000 : 9000)
      if (line === 'ERR unknown') throw new Error('当前固件不支持该指令')
      if (line.startsWith('ERR ')) throw new Error('吧唧拒绝操作：' + line.slice(4, 48))
      return line
    } finally { s.ack = undefined }
  }
  async command(cmd: string): Promise<string> {
    const s = this.reserve()
    try {
      if (cmd === '?') return await this.read(s)
      const reply = await this.request(s, cmd, expectedAck(cmd))
      const after = statusOf(await this.read(s))
      if (cmd.startsWith('S') && after.slot !== Number(cmd.slice(1))) throw new Error('当前槽位未确认')
      return reply
    } finally { s.busy = false }
  }
  async extension(cmd: string, prefix: string): Promise<string> {
    if (!/^[OW]/.test(cmd) || /[\x00\r\n]/.test(cmd) || !prefix.startsWith('OK ')) throw new Error('扩展指令无效')
    const s = this.reserve()
    try {
      if (new util.TextEncoder().encodeInto(cmd).byteLength > Math.min(s.mtu - 3, 191)) throw new Error('指令过长，请缩短内容')
      try { return await this.request(s, cmd, prefix, true) }
      catch { throw new Error('设备未确认扩展指令，请检查连接或设置') }
    } finally { s.busy = false }
  }
  async info(slot: number): Promise<PictureMeta> {
    if (!Number.isInteger(slot) || slot < 1 || slot > 24) throw new Error('图片位置无效')
    const s = this.reserve()
    try {
      if (!s.metadata) throw new Error('当前固件不支持图片名称')
      const line = await this.request(s, 'I' + slot, 'OK info ', true)
      return parseInfo(line, slot)
    } finally { s.busy = false }
  }
  async rename(meta: PictureMeta, name: string): Promise<void> {
    const slot = meta.slot
    if (!Number.isInteger(slot) || slot < 1 || slot > 24 || !/^[0-9a-f]{8}$/.test(meta.crc)) throw new Error('请重新读取设备图片信息')
    const command = 'N' + slot + ',' + meta.crc + ',' + nameHex(name.trim())
    const s = this.reserve()
    try {
      if (!s.metadata) throw new Error('当前固件不支持图片名称')
      if (command.length > s.mtu - 3 || command.length > 512) throw new Error('蓝牙包长不足，请缩短名称或重新连接')
      await this.request(s, command, 'OK name ' + slot)
    } finally { s.busy = false }
  }
  private async thumbnailPacket(s: Session, slot: number, offset: number, direct:boolean, mini:boolean): Promise<Uint8Array> {
    if (!s.cmd || this.link !== s) throw new Error('蓝牙已断开')
    if (direct && s.sta) {
      const query=new util.TextEncoder().encodeInto((mini?'U':'Q')+slot+','+offset)
      for(let attempt=0;attempt<2;attempt++){
        try {
          await this.guarded(s,this.write(s,s.cmd,query.buffer as ArrayBuffer,ble.GattWriteType.WRITE),5000)
          const response=await this.guarded(s,s.client.readCharacteristicValue(s.sta),5000)
          const data=new Uint8Array(response.characteristicValue)
          if(data.length>6 && data[0]===0x54)return data
        }catch{
          if(this.link!==s)throw new Error('读取超时，请重新开启传图并连接')
        }
      }
      throw new Error('读取图片 '+slot+' 失败，已接收 '+offset+' 字节')
    }
    const cmd = new util.TextEncoder().encodeInto('T' + slot + ',' + offset)
    let failure = ''
    // Install both listeners before the write: the notification can arrive first.
    const reply = new Promise<Uint8Array>((resolve) => {
      s.thumbReply = (packet: Uint8Array) => { resolve(packet) }
      s.ack = (line: string) => {
        if (!line.startsWith('ERR ')) return
        failure = line
        resolve(new Uint8Array(0))
      }
    })
    try {
      const sent = this.write(s, s.cmd, cmd.buffer as ArrayBuffer, ble.GattWriteType.WRITE)
      const packet = await this.guarded(s, sent.then(() => reply), 5000)
      if (this.link !== s) throw new Error('蓝牙已断开')
      if (failure === 'ERR thumb') throw new Error('该图片暂无 JPEG 预览，原图未变更')
      if (failure === 'ERR busy') throw new Error('设备正忙，请稍后重试')
      if (failure) throw new Error('设备拒绝读取图片，请检查传图授权')
      return packet
    } finally { s.thumbReply = undefined; s.ack = undefined }
  }
  // Call only for a user-confirmed image. No prefetch, persistence or slot mutation.
  async thumbnail(slot: number, full:boolean=false, expectedCrc:string='', progress?:(pct:number)=>void): Promise<image.PixelMap> {
    if (!Number.isInteger(slot) || slot < 1 || slot > 24) throw new Error('图片位置无效')
    const s = this.reserve()
    try {
      const line = await this.read(s)
      const status = statusOf(line)
      if (!status.thumbnail) throw new Error('当前固件不支持读取图片')
      if (numberField(line, 'kind') !== 0) throw new Error('设备正忙，请稍后重试')
      if (!status.occupied.split(',').includes(String(slot))) throw new Error('图片已不存在，请刷新图库')
      const mini=!full && numberField(line,'mini')===48
      if(full && numberField(line,'qr')!==1)throw new Error('当前设备不支持高清读取')
      if(mini)await this.request(s,'V'+slot,'OK mini '+slot)
      let offset = 0
      let data = new Uint8Array(0)
      do {
        const packet = await this.thumbnailPacket(s, slot, offset,numberField(line,'qr')===1,mini)
        const length = packet.byteLength - 6
        const total = packet[4] | (packet[5] << 8)
        if (length < 1 || length > 244 || packet[1] !== slot || (packet[2] | (packet[3] << 8)) !== offset ||
          total < 64 || total > 65516 || offset + length > total || (offset > 0 && total !== data.byteLength)) {
          throw new Error('图片分包异常，请重新读取')
        }
        if (offset === 0) data = new Uint8Array(total)
        data.set(packet.subarray(6), offset)
        offset += length
        if(progress)progress(Math.floor(100*offset/total))
        if (!mini && offset >= 2 && (data[0] !== 255 || data[1] !== 216)) throw new Error('设备图片不是 JPEG 格式')
      } while (offset < data.byteLength)
      if(mini){
        if(data.length!==48*48*2)throw new Error('缩略图长度错误')
        const rgba=new Uint8Array(48*48*4)
        for(let i=0,j=0;i<data.length;i+=2,j+=4){
          const v=data[i]|(data[i+1]<<8)
          rgba[j]=(v>>11)*255/31;rgba[j+1]=((v>>5)&63)*255/63;rgba[j+2]=(v&31)*255/31;rgba[j+3]=255
        }
        return await image.createPixelMap(rgba.buffer as ArrayBuffer,{size:{width:48,height:48},srcPixelFormat:image.PixelMapFormat.RGBA_8888,pixelFormat:image.PixelMapFormat.RGBA_8888})
      }
      if (data[offset - 2] !== 255 || data[offset - 1] !== 217) throw new Error('图片不完整，请重新读取')
      if(expectedCrc && jpegCrc32(data.buffer as ArrayBuffer)!==expectedCrc)throw new Error('图片已变更，请刷新预览')
      const source=image.createImageSource(data.buffer as ArrayBuffer)
      if(!source)throw new Error('无法读取图片')
      try{return await source.createPixelMap()}finally{await source.release()}
    } finally { s.busy = false }
  }
  cancel(): void {
    const s = this.link
    if (s && s.uploading && !s.committing) s.cancelled = true
  }
  private check(s: Session): void {
    if (this.link !== s) throw new Error('蓝牙已断开')
    if (s.cancelled) throw new Error('已取消传图')
  }
  private async transmit(s:Session, dat:ble.BLECharacteristic, data:ArrayBuffer, fast:boolean, kind:number):Promise<void> {
    // Only the final packet of a small burst needs a peer response.
    // Keep the payload below both the negotiated MTU and a single 251-byte LL PDU.
    const chunk=Math.min(s.mtu-3,244)
    let sent=0
    let count=0
    const total=data.byteLength
    while(sent<total){
      this.check(s)
      const end=Math.min(total,sent+chunk)
      count++
      const burst=fast && count%4!==0 && end!==total
      const type=burst?ble.GattWriteType.WRITE_NO_RESPONSE:ble.GattWriteType.WRITE
      await this.guarded(s,this.write(s,dat,data.slice(sent,end),type),8000)
      sent=end
      if(burst)await new Promise<void>((resolve)=>{setTimeout(resolve,8)})
      if(!burst && (sent-s.received>=16384 || sent===total)){
        const line=await this.read(s)
        if(numberField(line,'kind')!==kind || numberField(line,'len')!==sent || numberField(line,'cap')!==total){
          throw new Error('设备接收长度不匹配')
        }
        s.received=sent
        this.listener.onProgress(sent,total)
      }
    }
  }
  async upload(slot: number, data: ArrayBuffer, select: boolean = true): Promise<string> {
    if (!Number.isInteger(slot) || slot<1 || slot>24 || data.byteLength !== FRAME_BYTES) throw new Error('请检查图库位置和图片尺寸')
    const s = this.link
    if (!s) throw new Error('请先连接吧唧')
    await this.transfer(slot, data, select)
    return s.uploadedCrc
  }
  async benchmark(data: ArrayBuffer): Promise<number> {
    if (data.byteLength !== FRAME_BYTES) throw new Error('测速需要 466×466 RGB565 图片')
    return this.transfer(0, data)
  }
  private async transfer(slot: number, data: ArrayBuffer, select: boolean = true): Promise<number> {
    const test = slot === 0
    const s = this.reserve()
    s.uploading = true
    s.total = 0
    const startMs = Date.now()
    s.received = 0
    s.cancelled = false
    s.committing = false
    let started = false
    let saved = false
    let stage='读取设备状态'
    try {
      const dat = s.dat
      if (!dat) throw new Error('传图服务不可用')
      const initial = await this.read(s)
      this.check(s)
      const expanded=numberField(initial,'v')===2
      if(!test && !statusOf(initial).available.includes(slot))throw new Error('此位置当前不可写，请刷新')
      if (numberField(initial, 'kind') !== 0) throw new Error('设备已有传输，请稍后重试')
      let jpeg: ArrayBuffer | undefined = undefined
      if (numberField(initial, 'jpg') === 1) {
        this.listener.onState(true, '正在压缩图片…')
        try { jpeg = await jpegFrame(data,expanded?65516:256*1024) } catch { jpeg = undefined }
        this.check(s)
      }
      if (test && !jpeg) throw new Error('测速需要支持 JPEG 的吧唧和有效的基线 JPEG 图片')
      if (expanded && !jpeg) throw new Error('图片无法压缩到设备要求的大小，未写入')
      const payload = jpeg ?? data
      const kind = jpeg ? 3 : 2
      const format = jpeg ? 'jpeg' : 'rgb565'
      const crc = jpegCrc32(payload)
      const begin = jpeg ? 'J' + slot + ',' + payload.byteLength + ',' + crc : 'G' + slot + ',' + payload.byteLength
      const ack = (jpeg ? 'OK jpeg ' : 'OK gallery ') + slot + ' ' + payload.byteLength
      s.total = payload.byteLength
      console.info('MSPX begin ' + format + ' bytes=' + s.total + ' mtu=' + s.mtu + ' prepareMs=' + (Date.now() - startMs))
      for(let attempt=0;attempt<2;attempt++) {
        this.check(s)
        stage='申请接收图片'
        s.received=0
        this.listener.onProgress(0,s.total)
        await this.request(s,begin,ack)
        started=true
        const fast=!s.reliableOnly && dat.properties?.writeNoResponse===true && s.mtu>=100
        stage=fast?'快速传输':'兼容传输'
        this.listener.onState(true,stage)
        try {
          await this.transmit(s,dat,payload,fast,kind)
          console.info('MSPX received bytes=' + s.received + ' elapsedMs=' + (Date.now() - startMs))
          break
        }catch(err){
          if(!fast || s.cancelled || this.link!==s || attempt!==0)throw new Error((err as Error).message || '传输中断')
          s.reliableOnly=true
          stage='重置未完成传输'
          await new Promise<void>((resolve)=>{setTimeout(resolve,400)})
          started=false
          await this.request(s,'X','OK abort')
          const reset=await this.read(s)
          if(numberField(reset,'kind')!==0 || numberField(reset,'len')!==0)throw new Error('设备未清空接收缓存')
        }
      }
      this.check(s)
      s.committing = true
      stage='写入槽位'
      this.listener.onState(true, test ? '正在校验测速数据…' : '正在写入吧唧…')
      await this.request(s, 'C', 'OK commit')
      if (test) {
        console.info('MSPX benchmark bytes=' + s.total + ' elapsedMs=' + (Date.now() - startMs))
        return s.total
      }
      saved = true
      if (select) {
        await this.request(s, 'S' + slot, 'OK select ' + slot)
        const after = statusOf(await this.read(s))
        if (after.slot !== slot) throw new Error('当前槽位未确认')
      }
      s.uploadedCrc = crc
      console.info('MSPX done ' + format + ' bytes=' + s.total + ' elapsedMs=' + (Date.now() - startMs))
      return s.total
    } catch (e) {
      if (saved) throw new Error('已保存到槽位 ' + slot + '，未确认展示，请刷新设备状态')
      if (started && !s.committing && this.link === s) {
        try { await this.request(s, 'X', 'OK abort') } catch { this.drop(s, '请重新连接吧唧') }
      }
      if (s.committing && this.link !== s) throw new Error('提交结果未确认，请重连核对槽位')
      const reason=(e as Error).message||''
      const detail=/operation failed/i.test(reason)||!reason?'蓝牙写入失败，请重新开启吧唧传图并连接':reason
      throw new Error(stage+'（槽位 '+slot+'，已收 '+s.received+' 字节）：'+detail)
    } finally {
      s.uploading = false
      s.total = 0
      s.committing = false
      s.busy = false
      if (this.link === s) this.listener.onState(true, '已连接')
    }
  }
}
