# WoFi · 电子吧唧

这个分支在 Waveshare ESP32-S3-Touch-AMOLED-1.75C（466 × 466）上增加了本地 Web 控制台。网页随固件一起构建，无需手机 App、外网或额外的 Web 服务器。原始源码保存在 [original-20261217](https://github.com/gaff6669/wofi/tree/original-20261217)。

## 内网演示版 R12

基于 gaff6669/wofi 的 feature/wannian-tongpin 分支 dd73e42，包含流光效果触摸修复和 Badge Cast 连续接收。16 MB 和 32 MB 版均已用 ESP-IDF 6.1 编译、烧写并验证启动。接收端已通过主机回环测试，手机连续传图仍待实机验证。

**仅用于可信局域网。** 演示模式允许同网段发送端免配对投图。设备连上已保存的 2.4 GHz Wi-Fi 后，在首页或 Cast 页面自动接收，收到有效新图才替换旧图。图片留在内存中。进入其他菜单或开启 Web 热点时暂停，返回首页后恢复。

### 复现演示配置

在 BadgeFirmware/muse-esp32s3-ml307c-engineering-20261208-r3/esp32 目录操作。

1. 将 ../../config/wofi_test.h.example 复制为 build-local/wofi_test.h。已有本地文件时合并宏定义。仅开发构建启用。移除该文件后重新编译可恢复手动确认。
2. 使用 ESP-IDF 6.1 和本机开发签名密钥 dev_signing_key.pem。新环境可用 `python -m espsecure generate-signing-key --version 2 dev_signing_key.pem` 生成新密钥。已锁定签名的设备须使用匹配的原密钥。
3. 按 ../../build-mac.sh 中的顺序加载 sdkconfig.defaults、devices/sdkconfig.muse、devices/sdkconfig.muse-waveshare-s3-175c 和 ../../config/sdkconfig.engineering。默认 32 MB。16 MB 版在 SDKCONFIG_DEFAULTS 末尾追加 `;../../config/sdkconfig.flash16`。两种容量使用独立构建目录和 sdkconfig，烧写前核对实际容量。

仓库不含本地网络凭据、固定 Web 热点密码、签名私钥或设备备份。Web 热点与 Badge Cast 所用局域网相互独立。

## 使用设备

1. 在带有本分支固件的吧唧上，从圆屏顶部下拉，点左下方的 **Web**。这里之前是尚未接入的碰一碰入口。原有 Wi-Fi 设置和蓝牙传图入口保留。
2. 用手机或电脑连接屏幕上的 **WOFI-XXXX** 热点，输入当次显示的 12 位密码。系统提示无互联网时保持连接。
3. 在浏览器地址栏输入 **http://192.168.4.1/**，使用 HTTP。页面没有外部字体、脚本或跟踪服务。
4. 选择本地图片，拖动并缩放构图，选择空位，点「发送并选中」。设备先保存再切换，切图成功会退出热点说明页。网络异常时先刷新图库检查写入结果。
5. 可从图库选图，设置亮度、静音、轮播，删除未选中的图片。Web 端不覆盖已有图片，满库须先腾出空位。旧 RGB565 可以选中，暂不提供网页缩略图。
6. 下拉并再次进入 **Web** 可查看剩余时间或点 **Stop**。热点仅允许一台终端连接，从开启起 10 分钟自动关闭。若手机保留了上一次热点，请以设备当前的名称和密码为准。

## 无硬件体验

使用 Python 3 在仓库根目录执行以下命令后，用浏览器打开生成的 WoFi-Demo.html。无需运行常驻服务。这份文件使用原包的四张测试图，模拟接口保留在页面内存中。刷新会重置所有操作。

```sh
python3 tests/make_demo.py
```

## 目录与构建

| 路径 | 用途 |
|---|---|
| [clients/web/console.html](clients/web/console.html) | 设备直接提供的响应式页面，包含本地裁剪、编码和 CRC32 |
| [BadgeFirmware](BadgeFirmware) | 保留原有 SDK 目录和构建脚本 |
| [HarmonyBadge](HarmonyBadge) | 兼容原有蓝牙协议的鸿蒙 App |
| [docs/web-api.md](docs/web-api.md) | 热点生命周期、HTTP 协议和验收清单 |
| [tests](tests) | 主机端、客户端和浏览器回归用例 |

按 [固件说明](BadgeFirmware/源码包说明.txt) 准备 ESP-IDF 6.1、依赖和个人开发签名，遵守原机 OTA 信任链。保留完整仓库结构，构建时会从固件目录引用根目录下的 clients/web/console.html。不要提交个人令牌、Wi-Fi 密码、签名私钥或本地配置。

```sh
cd BadgeFirmware
bash build-mac.sh
```

工程配置启用 CONFIG_MUSE_PIXEL_AVATAR、CONFIG_ESP_WIFI_SOFTAP_SUPPORT 和 CONFIG_WOFI_WEB_CONSOLE。使用过旧构建目录时，先备份自定义配置，使用全新构建目录核对生成的 sdkconfig。确认镜像小于当前 4 MiB OTA 分区。构建命令不烧录，不调整分区。鸿蒙构建沿用 [原说明](HarmonyBadge/源码包说明.txt)。

## 回归测试

从根目录运行。主机测试需要 Python 3、C 编译器和 Node.js 24。页面脚本测试需要 @napi-rs/canvas。真实浏览器测试另需 Python Playwright、Pillow 及 Chromium，可用 CHROMIUM_PATH 指定可执行文件。

```sh
python3 tests/test_firmware.py
python3 tests/test_batch.py
python3 tests/make_demo.py
node tests/test_console.cjs WoFi-Demo.html
python3 tests/test_web.py
cd BadgeFirmware/muse-esp32s3-ml307c-engineering-20261208-r3/esp32
python3 -m unittest discover -s tests -p test_muse_wifi_keeper.py
python3 -m unittest discover -s tests -p 'test_wifi*.py'
```

- 固件测试编译真实图库、命令处理、HTTP 业务函数和 JPEG 头解析，使用内存分区模拟 Flash，替代 NVS、无线电和 ROM 解码。无法覆盖射频、真实重启或供电行为。
- 鸿蒙用例从源码提取传输函数模拟三个连续上传及选图回执异常。Web 脚本用例用简化 DOM 和实际画布编码模拟上传回执丢失、切图失败、设置和删除。
- 浏览器用例将设备 HTML 连接到模拟 HTTP 接口，检查 390 和 1280 像素宽度及图片尺寸。设置 SCREENSHOTS 为已存在的目录可保存截图。
