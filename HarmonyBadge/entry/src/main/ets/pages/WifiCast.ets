import { socket, connection } from '@kit.NetworkKit'
import { util } from '@kit.ArkTS'
import { jpegCrc32 } from './JpegFrame'
import { CastOffer, CastReceipts, CastStatus, TP_UDP_PORT, TP_TCP_PORT, TP_REQUEST_SIZE } from './TongpinWire'

// A single foreground session. Never reuse a client, timer or counter across sessions.
export interface CastView {
  phase: string
  code: string
  seconds: number
  ready: number
  count: number
  errors: number
}

// Prefer the subnet broadcast when a router is the default route. A phone
// sharing cellular data may expose no Wi-Fi default network. In that case
// keep the limited broadcast and let the OS route it; do not gate on bearer.
function subnetBroadcast(): string {
  try {
    const net = connection.getDefaultNetSync()
    const caps = connection.getNetCapabilitiesSync(net)
    if (caps.bearerTypes.includes(connection.NetBearType.BEARER_WIFI)) {
      const addresses = connection.getConnectionPropertiesSync(net).linkAddresses
      for (const link of addresses) {
        const ip = link.address.address.split('.')
        const prefix = link.prefixLength
        if (ip.length !== 4 || prefix < 1 || prefix > 30) continue
        const host = 0xffffffff >>> prefix
        const octets: number[] = []
        for (let i = 0; i < 4; ++i) {
          octets.push(Number(ip[i]) | ((host >>> (24 - i*8)) & 255))
        }
        return octets.join('.')
      }
    }
  } catch {}
  return '255.255.255.255'
}

class Receiver {
  socket: socket.TCPSocketConnection
  request: Uint8Array = new Uint8Array(TP_REQUEST_SIZE)
  used: number = 0
  device: number = -1
  stage: string = 'request'
  timeout: number = -1

  constructor(client: socket.TCPSocketConnection) {
    this.socket = client
  }
}

export class WifiCast {
  private offer: CastOffer
  private jpeg: ArrayBuffer
  private reveal: boolean
  private notify: (state: CastView) => void
  private clients: Receiver[] = []
  private receipts: CastReceipts = new CastReceipts()
  private tcp: socket.TCPSocketServer = socket.constructTCPSocketServerInstance()
  private udp: socket.UDPSocket = socket.constructUDPSocketInstance()
  private phase: string = 'opening'
  private end: number = 0
  private timer: number = -1
  private drain: number = -1
  private count: number = 0
  private errors: number = 0
  private broadcastIP: string = subnetBroadcast()
  private limited: boolean = false
  private failedSends: number = 0
  private broadcasting: boolean = false

  constructor(jpeg: ArrayBuffer, reveal: boolean, notify: (state: CastView) => void) {
    const id = Number.parseInt(util.generateRandomUUID().slice(0, 8), 16) || 1
    this.offer = new CastOffer(id, jpeg.byteLength, jpegCrc32(jpeg), TP_TCP_PORT)
    this.jpeg = jpeg
    this.reveal = reveal
    this.notify = notify
  }

  private publish(): void {
    const unique: Set<number> = new Set<number>()
    this.clients.forEach((peer: Receiver) => {
      if (peer.stage === 'ready') unique.add(peer.device)
    })
    this.notify({
      phase: this.phase, code: ('000000' + (this.offer.session % 1000000)).slice(-6),
      seconds: Math.max(0, Math.ceil((this.end - Date.now()) / 1000)),
      ready: unique.size, count: this.count, errors: this.errors
    })
  }

  async start(): Promise<void> {
    if (this.phase !== 'opening') return
    try {
      await this.tcp.listen({address:'0.0.0.0', family:1, port:TP_TCP_PORT})
      if (this.phase !== 'opening') { this.closeListeners(); return }
      this.tcp.on('connect', (client: socket.TCPSocketConnection) => this.accept(client))
      this.tcp.on('error', () => this.fail())
      this.udp.on('error', () => this.fail())
      const local = await this.tcp.getLocalAddress()
      if (local.port !== TP_TCP_PORT) throw new Error('port unavailable')
      if (this.phase !== 'opening') return
      await this.udp.bind({address:'0.0.0.0', family:1, port:TP_UDP_PORT})
      if (this.phase !== 'opening') { this.closeListeners(); return }
      await this.udp.setExtraOptions({broadcast:true})
      if (this.phase !== 'opening') return
      this.end = Date.now() + 30000
      this.phase = 'casting'
      this.timer = setInterval(() => this.tick(), 500)
      this.tick()
    } catch {
      this.fail()
    }
  }

  private tick(): void {
    if (this.phase !== 'casting') return
    if (Date.now() >= this.end) { this.stop(); return }
    this.publish()
    if (!this.broadcasting) this.announce()
  }

  private async announce(): Promise<void> {
    this.broadcasting = true
    try {
      const target = this.limited ? '255.255.255.255' : this.broadcastIP
      this.limited = !this.limited
      await this.udp.send({data:this.offer.announcement(this.reveal),
        address:{address:target, family:1, port:TP_UDP_PORT}})
      this.failedSends = 0
    } catch {
      if (++this.failedSends >= 3) this.fail()
    } finally { this.broadcasting = false }
  }

  private arm(peer: Receiver, ms: number): void {
    clearTimeout(peer.timeout)
    peer.timeout = setTimeout(() => this.drop(peer, true), ms)
  }

  private drop(peer: Receiver, error: boolean = false): void {
    if (peer.stage === 'closed') return
    peer.stage = 'closed'
    clearTimeout(peer.timeout)
    const idx = this.clients.indexOf(peer)
    if (idx >= 0) this.clients.splice(idx, 1)
    if (error) this.errors++
    try { peer.socket.close().catch(() => {}) } catch {}
    if (this.phase === 'draining' && this.clients.length === 0) this.finish(false)
    else if (this.phase === 'casting' || this.phase === 'draining') this.publish()
  }

  private accept(client: socket.TCPSocketConnection): void {
    if (this.phase !== 'casting' || this.clients.length >= 17) {
      try { client.close().catch(() => {}) } catch {}
      return
    }
    const peer = new Receiver(client)
    this.clients.push(peer)
    this.arm(peer, 3000)
    client.on('close', () => this.drop(peer, true))
    client.on('error', () => this.drop(peer, true))
    client.on('message', (info: socket.SocketMessageInfo) => this.input(peer, info.message))
  }

  private input(peer: Receiver, data: ArrayBuffer): void {
    if (peer.stage === 'closed') return
    const bytes = new Uint8Array(data)
    if (peer.stage === 'request') {
      if (bytes.length + peer.used > TP_REQUEST_SIZE) { this.drop(peer, true); return }
      peer.request.set(bytes, peer.used)
      peer.used += bytes.length
      if (peer.used === TP_REQUEST_SIZE) this.serve(peer)
      return
    }
    if (bytes.length !== 1) { this.drop(peer, true); return }
    if (peer.stage === 'prepare' && bytes[0] === 0x10 && this.phase === 'casting') {
      peer.stage = 'ready'
      this.arm(peer, Math.max(1, this.end - Date.now() + 200))
      this.publish()
      return
    }
    if (peer.stage === 'ack' && bytes[0] === 0) {
      this.count = this.receipts.record(peer.device, data)
      this.drop(peer)
    } else this.drop(peer, true)
  }

  private async serve(peer: Receiver): Promise<void> {
    const device = this.offer.requestDevice(peer.request.buffer as ArrayBuffer)
    const status = device === undefined ? CastStatus.Ended :
      (this.clients.indexOf(peer) >= 16 ? CastStatus.Busy : CastStatus.Ok)
    peer.stage = 'header'
    this.arm(peer, 10000)
    try {
      await peer.socket.send({data:this.offer.response(status)})
      if (this.clients.indexOf(peer) < 0) return
      if (device === undefined || status !== CastStatus.Ok) { this.drop(peer); return }
      peer.device = device
      peer.stage = this.reveal ? 'prepare' : 'ack'
      await peer.socket.send({data:this.jpeg})
      if (peer.stage === 'prepare' || peer.stage === 'ack') this.arm(peer, 2000)
    } catch { this.drop(peer, true) }
  }

  private closeListeners(): void {
    // A page can disappear while either socket is still opening.
    try { this.udp.close().catch(() => {}) } catch {}
    try { this.tcp.close().catch(() => {}) } catch {}
  }

  // Stop discovery before releasing staged images. Only READY clients receive SHOW.
  show(): void {
    if (this.phase === 'casting' && Date.now() >= this.end) { this.stop(); return }
    if (!this.reveal || this.phase !== 'casting' ||
        !this.clients.some((peer: Receiver) => peer.stage === 'ready')) return
    this.beginDrain(true)
  }

  private async sendShow(peer: Receiver): Promise<void> {
    try { await peer.socket.send({data:new Uint8Array([0x11]).buffer as ArrayBuffer}) }
    catch { this.drop(peer, true) }
  }

  private beginDrain(show: boolean): void {
    this.phase = 'draining'
    clearInterval(this.timer)
    this.closeListeners()
    this.drain = setTimeout(() => this.finish(false), 5000)
    this.clients.slice().forEach((peer: Receiver) => {
      if (show && peer.stage === 'ready') {
        peer.stage = 'ack'
        this.arm(peer, 2000)
        this.sendShow(peer)
      } else if (this.reveal || peer.stage === 'request') this.drop(peer)
    })
    if (this.clients.length === 0) this.finish(false)
    else this.publish()
  }

  stop(immediate: boolean = false): void {
    if (immediate || this.phase === 'opening') this.finish(false)
    else if (this.phase === 'casting') this.beginDrain(false)
  }

  private fail(): void {
    if (this.phase === 'opening' || this.phase === 'casting') this.finish(true)
  }

  private finish(failed: boolean): void {
    if (this.phase === 'done' || this.phase === 'failed') return
    const listenersOpen = this.phase !== 'draining'
    this.phase = failed ? 'failed' : 'done'
    clearInterval(this.timer)
    clearTimeout(this.drain)
    if (listenersOpen) this.closeListeners()
    this.clients.slice().forEach((peer: Receiver) => this.drop(peer))
    this.jpeg = new ArrayBuffer(0)
    this.publish()
  }
}
