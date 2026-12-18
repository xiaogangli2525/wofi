import { asset } from '@kit.AssetStoreKit'
import { util } from '@kit.ArkTS'
import { BusinessError } from '@kit.BasicServicesKit'

export const defaultUrl = 'https://www.xsf1.cc/v1/images/generations'
export const defaultModel = 'gpt-image-2.5-sunburst'
export interface Service { url:string; model:string; key:string }

export function endpoint(input:string):string {
  let url=input.trim().replace(/\/+$/, '')
  if (!/^https:\/\/[A-Za-z0-9.-]+(:[0-9]{1,5})?(\/[A-Za-z0-9._~-]+)*$/.test(url)) return ''
  if (url.endsWith('/v1')) url+='/images/generations'
  if (url.endsWith('/v1/images')) url+='/generations'
  return url
}

function lookup():asset.AssetMap {
  const map:asset.AssetMap=new Map()
  map.set(asset.Tag.ALIAS,new util.TextEncoder().encodeInto('badge.ai.v1'))
  return map
}

export async function readService():Promise<Service|undefined> {
  const q=lookup()
  q.set(asset.Tag.RETURN_TYPE,asset.ReturnType.ALL)
  try {
    const rows=await asset.query(q)
    if (!rows.length) return undefined
    const data=rows[0].get(asset.Tag.SECRET) as Uint8Array
    return JSON.parse(util.TextDecoder.create('utf-8').decodeToString(data)) as Service
  } catch (e) {
    if ((e as BusinessError).code===asset.ErrorCode.NOT_FOUND) return undefined
    throw new Error('安全存储不可用')
  }
}

export async function storeService(url:string,model:string,key:string):Promise<void> {
  const config:Service={url,model,key}
  const record=lookup()
  record.set(asset.Tag.ACCESSIBILITY,asset.Accessibility.DEVICE_UNLOCKED)
  record.set(asset.Tag.CONFLICT_RESOLUTION,asset.ConflictResolution.OVERWRITE)
  record.set(asset.Tag.SECRET,new util.TextEncoder().encodeInto(JSON.stringify(config)))
  await asset.add(record)
}

export async function forgetService():Promise<void> {
  await asset.remove(lookup())
}
