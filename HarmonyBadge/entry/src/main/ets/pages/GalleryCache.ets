import { fileIo as fs } from '@kit.CoreFileKit'
import { image } from '@kit.ImageKit'
import { util } from '@kit.ArkTS'
import { PictureMeta } from './BadgeBle'

// Keep cache paths separate from art_*.png originals. Device IDs never become
// path components and a user-supplied picture name is never used as a filename.
function prefixOf(device: string): string {
  if (!device || device.length > 80 || /[\x00-\x1f\x7f]/.test(device)) return ''
  const bytes = new util.TextEncoder().encodeInto(device)
  if (bytes.length > 80) return ''
  let id = ''
  for (let i = 0; i < bytes.length; i++) id += ('0' + bytes[i].toString(16)).slice(-2)
  return 'badge_preview_v1_' + id + '_'
}

function suffixOf(meta: PictureMeta): string {
  if (!Number.isInteger(meta.slot) || meta.slot < 1 || meta.slot > 24 || !/^[0-9a-f]{8}$/.test(meta.crc)) return ''
  return meta.slot + '_' + meta.crc + '.png'
}

let sequence = 0
export class GalleryCache {
  private dir: string
  constructor(dir: string) {
    this.dir = dir && dir.startsWith('/') && !dir.split('/').includes('..') && dir !== '/' ? dir.replace(/\/+$/, '') : ''
  }
  private path(device: string, meta: PictureMeta): string {
    const prefix = prefixOf(device)
    const suffix = suffixOf(meta)
    return (this.dir && prefix && suffix) ? this.dir + '/' + prefix + suffix : ''
  }
  async load(device: string, meta: PictureMeta): Promise<image.PixelMap | undefined> {
    let file: fs.File | undefined = undefined
    let source: image.ImageSource | undefined = undefined
    try {
      const path = this.path(device, meta)
      if (!path) return undefined
      file = await fs.open(path, fs.OpenMode.READ_ONLY | fs.OpenMode.NOFOLLOW)
      const stat = await fs.stat(file.fd)
      if (!stat.isFile() || stat.size <= 0 || stat.size > 1024 * 1024) return undefined
      source = image.createImageSource(file.fd)
      if (!source) return undefined
      const info = await source.getImageInfo()
      if (info.size.width !== info.size.height || info.size.width < 1 || info.size.width > 466) return undefined
      return await source.createPixelMap()
    } catch { return undefined }
    finally {
      if (source) { try { await source.release() } catch {} }
      if (file) { try { await fs.close(file) } catch {} }
    }
  }
  async save(device: string, meta: PictureMeta, px: image.PixelMap): Promise<void> {
    let temp = ''
    try {
      const path = this.path(device, meta)
      if (!path) return
      const size = (await px.getImageInfo()).size
      if (size.width !== size.height || size.width < 1 || size.width > 466) return
      const pack = image.createImagePacker()
      let bytes: ArrayBuffer
      try { bytes = await pack.packToData(px, { format: 'image/png', quality: 100 }) }
      finally { await pack.release() }
      if (!bytes.byteLength || bytes.byteLength > 1024 * 1024) return
      temp = path + '.' + Date.now() + '_' + (++sequence) + '.tmp'
      const file = await fs.open(temp, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC | fs.OpenMode.NOFOLLOW)
      try {
        if (await fs.write(file.fd, bytes) !== bytes.byteLength) return
      } finally { await fs.close(file) }
      await fs.rename(temp, path)
      temp = ''
    } catch { /* Cache I/O never changes the result of a device operation. */ }
    finally { if (temp) { try { await fs.unlink(temp) } catch {} } }
  }
  // Only prune after the caller obtained a complete metadata snapshot.
  prune(device: string, entries: PictureMeta[]): void {
    this.pruneAsync(device, entries)
  }
  private async pruneAsync(device: string, entries: PictureMeta[]): Promise<void> {
    try {
      const prefix = prefixOf(device)
      if (!this.dir || !prefix) return
      const keep = new Set<string>()
      for (const entry of entries) {
        const key = suffixOf(entry)
        if (!key) return
        keep.add(key)
      }
      const files = await fs.listFile(this.dir)
      for (const file of files) {
        if (!file.startsWith(prefix)) continue
        const suffix = file.slice(prefix.length)
        if (!/^([1-9]|1\d|2[0-4])_[0-9a-f]{8}\.png$/.test(suffix) || keep.has(suffix)) continue
        try { await fs.unlink(this.dir + '/' + file) } catch {}
      }
    } catch { /* Missing cache or inaccessible storage is not a BLE error. */ }
  }
}
