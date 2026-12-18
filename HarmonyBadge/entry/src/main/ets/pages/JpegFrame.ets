import { image } from '@kit.ImageKit'

const EDGE = 466

// Reflected CRC-32/IEEE over the exact compressed bytes, compatible with zlib.crc32.
export function jpegCrc32(data: ArrayBuffer): string {
  const bytes = new Uint8Array(data)
  let crc = 0xffffffff
  for (let i = 0; i < bytes.length; i++) {
    crc ^= bytes[i]
    for (let bit = 0; bit < 8; bit++) {
      crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0)
    }
  }
  return ('00000000' + ((crc ^ 0xffffffff) >>> 0).toString(16)).slice(-8)
}

// ImageKit does not expose a JPEG progressive-mode switch. Walk actual segment
// lengths (not arbitrary metadata bytes) and only transmit 8-bit baseline SOF0.
function isBaseline(data: ArrayBuffer): boolean {
  const b = new Uint8Array(data)
  if (b.length < 32 || b[0] !== 255 || b[1] !== 216 || b[b.length - 2] !== 255 || b[b.length - 1] !== 217) return false
  let offset = 2
  while (offset + 4 < b.length && b[offset] === 255) {
    while (offset < b.length && b[offset] === 255) offset++
    if (offset + 3 > b.length) return false
    const marker = b[offset++]
    const size = (b[offset] << 8) | b[offset + 1]
    if (size < 2 || offset + size > b.length || marker === 0xda) return false
    if (marker >= 0xc0 && marker <= 0xcf && marker !== 0xc4 && marker !== 0xc8 && marker !== 0xcc) {
      return marker === 0xc0 && size === 17 && b[offset + 2] === 8 && b[offset + 7] === 3 &&
        ((b[offset + 3] << 8) | b[offset + 4]) === EDGE && ((b[offset + 5] << 8) | b[offset + 6]) === EDGE
    }
    offset += size
  }
  return false
}

// Input is the existing little-endian RGB565 frame. Explicit RGBA expansion
// avoids platform-specific channel ordering and does not mutate the fallback.
export async function jpegFrame(raw: ArrayBuffer,limit:number=256*1024): Promise<ArrayBuffer | undefined> {
  if (raw.byteLength !== EDGE * EDGE * 2) return undefined
  const src = new Uint8Array(raw)
  const rgba = new Uint8Array(EDGE * EDGE * 4)
  for (let i = 0, j = 0; i < src.length; i += 2, j += 4) {
    const color = src[i] | (src[i + 1] << 8)
    const r = color >>> 11
    const g = (color >>> 5) & 63
    const b = color & 31
    rgba[j] = (r << 3) | (r >>> 2)
    rgba[j + 1] = (g << 2) | (g >>> 4)
    rgba[j + 2] = (b << 3) | (b >>> 2)
    rgba[j + 3] = 255
  }
  const px = await image.createPixelMap(rgba.buffer as ArrayBuffer, {
    size: { width: EDGE, height: EDGE }, srcPixelFormat: image.PixelMapFormat.RGBA_8888,
    pixelFormat: image.PixelMapFormat.RGBA_8888, editable: false
  })
  if (!px) return undefined
  try {
    const packer = image.createImagePacker()
    if (!packer) return undefined
    try {
      for(const quality of [85,78,68,55,42,30]) {
        const jpeg = await packer.packToData(px, { format: 'image/jpeg', quality: quality, bufferSize: 1024 * 1024 })
        if (jpeg && jpeg.byteLength <= limit && isBaseline(jpeg)) return jpeg
      }
      return undefined
    } finally { await packer.release() }
  } finally { await px.release() }
}

// Standalone local benchmark. The caller never needs to open Bluetooth.
export async function encodeFrame(data: ArrayBuffer): Promise<ArrayBuffer> {
  const frame = await jpegFrame(data)
  if (!frame) throw new Error('无法生成 466×466 基线 JPEG（最大 256 KiB）')
  return frame
}
