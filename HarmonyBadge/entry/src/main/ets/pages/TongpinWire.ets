// Phone-side v1 wire format. No sockets, UI state or timers in this module.
export const TP_UDP_PORT = 45821
export const TP_TCP_PORT = 45822
export const TP_REQUEST_SIZE = 12
export const TP_MAX_JPEG = 262144

export enum CastStatus {
  Ok = 0, Ended = 1, Busy = 2, Unsupported = 3, Internal = 4
}

function uint32(value: number): boolean {
  return Number.isInteger(value) && value >= 0 && value <= 0xffffffff
}

// One instance per cast. Supply the hex string returned by jpegCrc32().
export class CastOffer {
  readonly session: number
  readonly length: number
  readonly crc: number
  readonly port: number

  constructor(session: number, length: number, crcHex: string, port: number = TP_TCP_PORT) {
    if (!uint32(session) || session === 0 || !uint32(length) || length === 0 ||
        length > TP_MAX_JPEG || !/^[0-9a-fA-F]{8}$/.test(crcHex) ||
        !uint32(port) || port === 0 || port > 65535) {
      throw new Error('Invalid cast offer')
    }
    this.session = session
    this.length = length
    this.crc = Number.parseInt(crcHex, 16)
    this.port = port
  }

  announcement(reveal: boolean = false): ArrayBuffer {
    const data = new ArrayBuffer(22)
    const v = new DataView(data)
    v.setUint32(0, 0x42434331, false) // BCC1
    v.setUint8(4, 1)
    v.setUint8(5, 1)
    v.setUint8(6, 1)
    v.setUint8(7, reveal ? 2 : 0) // explicit READY/SHOW extension
    v.setUint16(12, this.port, true)
    v.setUint32(8, this.session, true)
    v.setUint32(14, this.length, true)
    v.setUint32(18, this.crc, true)
    return data
  }

  // TCP callers accumulate a full request first. Device ID zero is valid.
  requestDevice(data: ArrayBuffer): number | undefined {
    if (data.byteLength !== TP_REQUEST_SIZE) return undefined
    const v = new DataView(data)
    if (v.getUint32(0, false) !== 0x42435131 ||
        v.getUint32(4, true) !== this.session) return undefined
    return v.getUint32(8, true)
  }

  response(status: CastStatus): ArrayBuffer {
    if (!uint32(status) || status > CastStatus.Internal) throw new Error('Invalid cast status')
    const data = new ArrayBuffer(18)
    const v = new DataView(data)
    v.setUint32(0, 0x42435231, false) // BCR1
    v.setUint8(4, status)
    if (status === CastStatus.Ok) {
      v.setUint8(5, 1)
      v.setUint16(6, 466, true)
      v.setUint16(8, 466, true)
      v.setUint32(10, this.length, true)
      v.setUint32(14, this.crc, true)
    }
    return data
  }
}

// Keep one counter per session. Pass only IDs from accepted requests.
export class CastReceipts {
  private delivered: Set<number> = new Set<number>()

  record(device: number, receipt: ArrayBuffer): number {
    if (uint32(device) && receipt.byteLength === 1 && new Uint8Array(receipt)[0] === 0) {
      this.delivered.add(device)
    }
    return this.delivered.size
  }
}
