# 构建与烧录说明（ESP32-S3 Platform）

> 开源仓库不包含编译后的 `.bin` 文件。请从 [GitHub Releases](https://github.com/wyj970/esp32s3-platform/releases) 下载 `flash/` 下的镜像，或按第 3 节从源码构建后复制到 `flash/`。`flash/flash.ps1` 保留用于 Windows 一键烧录。

## 1. 烧录文件

| 文件 | 偏移 | 说明 |
|---|---|---|
| `bootloader.bin` | `0x0` | 引导程序 |
| `partition-table.bin` | `0x8000` | 分区表 |
| `ota_data_initial.bin` | `0xf000` | OTA 初始数据 |
| `esp32s3-platform.bin` | `0x20000` | 应用镜像（也可用于 OTA） |
| `merged-firmware.bin` | `0x0` | 合并镜像（一次写入全部分区） |

## 2. 准备

- 设备通过 USB 连接电脑，使用原生 **USB-Serial/JTAG** 串口（`COMx` / `/dev/ttyACMx`，115200 8N1）。
- 安装 `esptool`：`python -m pip install esptool`。
- 烧录期间不要同时打开串口监视器占用端口；打开串口通常会复位芯片，属正常现象。
- 芯片参数：ESP32-S3，16MB Flash，8MB PSRAM，flash_mode `dio`，freq `80m`。

## 3. 烧录合并镜像

```bash
python -m esptool --chip esp32s3 --port <PORT> --baud 460800 \
  --before default_reset --after hard_reset write_flash 0x0 flash/merged-firmware.bin
```

Windows 也可用：

```powershell
.\flash\flash.ps1 -Port COMx
# 或使用仓库外任意位置的镜像：
.\flash\flash.ps1 -Port COMx -NoMerged
```

## 4. 从源码构建

需要 ESP-IDF **v5.5.x** 和 Python 3.11+（`esptool`、`paramiko`、`cryptography`、`ziglang==0.13.0.post1` 用于 WASM 示例）。

```bash
# 先按 ESP-IDF 官方方式加载环境（Windows: export.ps1；Linux/macOS: export.sh）
idf.py -C src/firmware build
idf.py -C src/firmware -p <PORT> -b 460800 flash
idf.py -C src/firmware -p <PORT> monitor
```

可选的 PowerShell 包装：设置好 `IDF_PATH` 后执行 `. .\src\tools\idf.ps1`。

合并镜像（如需要）：

```bash
python -m esptool --chip esp32s3 merge_bin -o flash/merged-firmware.bin \
  --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0 flash/bootloader.bin 0x8000 flash/partition-table.bin \
  0xf000 flash/ota_data_initial.bin 0x20000 flash/esp32s3-platform.bin
```

## 5. OTA 升级

电脑端启动 HTTP 服务托管 `store/`（例如 `python -m http.server 8090 --directory store`），将应用镜像放到 `store/fw/esp32s3-platform.bin`，然后在设备上执行：

```sh
ota http://<host-ip>:8090/fw/esp32s3-platform.bin
ota status
reboot
```

也可通过 Web `POST /api/ota?url=...` 触发。OTA 只接受应用镜像（`esp32s3-platform.bin`），不是 merged 全片镜像。

## 6. 验证

1. 串口（115200）出现启动日志：`esp32s3-platform booting`、服务启动日志。
2. SSH：`ssh admin@<device-ip>`（默认密码 `esp32s3`，首次登录后请 `passwd` 修改）。
3. `version`、`svc list`、`wifi status`、`free`、`df`、`app list`、`ota status` 正常。
4. Web：`http://<device-ip>/`、`/store`、`/files`、`/hardware` 可访问。

## 7. 常见问题

| 现象 | 处理 |
|---|---|
| 串口被占用/无法打开 | 关闭串口助手、`idf.py monitor`、`serial_monitor.py` 等占用端口的程序；确认端口号 |
| 大块写入偶发失败 | USB-Serial/JTAG 偶发丢包，重试；必要时降低波特率 |
| 无法进入下载模式 | 按住 BOOT（GPIO0）再点按 RST，然后重试烧录 |
| 烧录后无输出 | 确认端口与 115200 8N1；确认烧录的是 `merged-firmware.bin` 到 `0x0` |
| 刷完无法 SSH | 等待 9–14 秒设备联网并获取 DHCP；用串口 `wifi status` 或路由器查看 IP |
| 需要完全清空 | `python -m esptool --chip esp32s3 -p <PORT> erase_flash` 后重新烧 `merged-firmware.bin`（会清除 NVS 与 LittleFS） |

## 8. 恢复原设备固件

仓库不提供原设备 Flash/NVS 备份。刷机前如需保留原厂/旧固件，请自行使用 `src/tools/backup_flash.py` 备份整片 Flash 与 NVS，并自行保存；恢复会覆盖当前平台固件。
