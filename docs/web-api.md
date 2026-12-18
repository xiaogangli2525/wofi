# 本地 Web 控制台协议

## 连接范围

在设备上手动开启。固件沿用已有 STA 驱动，临时进入 APSTA 模式。每次重新启动热点生成新的 SSID 和 WPA2 密码，停止后恢复 STA。Web 服务器只绑定热点网卡，接口要求 Host 为 192.168.4.1 或 192.168.4.1:80，所有 API 请求带 X-Wofi 头且值为 1。浏览器业务请求同源，不开放跨域访问。

热点密码是本版的访问凭据。知道当次密码并接入的终端可读写图库，蓝牙绑定身份和 Web 会话互相独立。HTTP 没有额外 TLS 层。请勿转发到公网。量产前应核对实体按键授权、屏幕凭据可见范围、热点重启和退出行为。

## HTTP 接口

| 方法和地址 | 请求 | 成功结果 |
|---|---|---|
| GET / | 无需自定义头 | 自包含 HTML |
| GET /api/state | 无请求体 | JSON 状态和图库顺序 |
| GET /api/image?3,0123abcd | 槽号和图片 CRC32 | JPEG 原始字节 |
| POST /api/image?3,0123abcd | Content-Type 为 image/jpeg，原始 JPEG 字节 | OK stored，只存空位 |
| POST /api/control?S3 | 无请求体 | OK select 3，已选择该帧 |
| POST /api/control?B80 | 亮度 20 至 100 | OK brightness 80 |
| POST /api/control?M1 | 1 静音，0 恢复 | OK mute 1 |
| POST /api/control?R10 | 轮播 0 至 3600 秒，0 关闭 | OK carousel 10 |
| POST /api/remove?3,0123abcd | 槽号与删除前读取的 CRC32 | OK removed |

状态字段包括 battery、charging、slot、brightness、mute、period、seconds、available 和 items。seconds 是热点剩余秒数。available 为可见槽位的十进制位图，第 0 位表示 1 号位。空位是可见槽位减去 items 中已有的 id。items 按轮播顺序返回 id、crc 和 jpeg 标志。slot 为 0 表示尚未选中图片。

图片为 466 × 466 的三通道基线 JPEG，64 至 65,516 字节。查询串 CRC 为实际发送字节的 CRC32，使用 8 位小写十六进制。上传会核对完整长度、CRC 和 ROM 解码，再在图库写锁内确认空位。Flash 写入后读回，最后写文件头。删除检查内容版本并拒绝当前图与最后一张图。Web 控制命令与 BLE 通过 badge_control.c 共享，JPEG 解码在 badge_jpeg.c 中实现。

400 表示参数、长度或图片校验异常，403 表示会话或请求头不匹配，409 表示忙、槽位变化或操作被拒，413 和 415 表示大小或类型不符合要求，503 表示内存不足。上传回执丢失时先读状态，通过 id 和 crc 核对，已保存则仅重试切图。选图成功表示设备已经切换当前帧，面板实际刷新时刻需另测。

## 真机验收清单

- 全新构建确认 Web 页面已嵌入，签名镜像符合 4 MiB OTA 限制。核对亮屏、语音和已有 BLE 配对。
- 无已知 Wi-Fi 和已连接路由器各开关热点 20 次。检查口令轮换、倒计时、提前停止、STA 恢复和空闲电流。
- 分别用 iOS、Android、鸿蒙和电脑浏览器打开页面。验证保持无互联网连接、裁剪方向、中文、横竖屏、发送 24 张、满库提示和删除保护。
- 上传中断连、提交后断连、同时使用 BLE、热点到期时上传。重新连接后逐张核对 CRC，检查没有覆盖其他图片。
- 在实际硬件上测量写入、首帧、堆内存、功耗和 APSTA 共存。蓝牙旧版覆盖写入仍有断电风险，Web 端采用只写空位规避该操作。
