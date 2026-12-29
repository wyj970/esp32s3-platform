# ESP32-S3 烧录说明

本文说明如何把本项目的固件烧录到设备（ESP32-S3，16MB Flash / 8MB PSRAM，COMx USB-Serial/JTAG），
包括烧录文件选择、常规烧录、编译后烧录、OTA 升级、恢复原小智固件以及常见问题。

---

## 1. 烧录文件在哪、烧哪个

目录：`esp32s3-platform/flash/`

| 文件 | 大小 | 烧录地址 | 说明 |
|---|---|---|---|
| **`merged-firmware.bin`** | ~1.37MB | **0x0** | **推荐一键烧录**：bootloader + 分区表 + ota_data + 应用 的合并镜像，写入整个固件区 |
| `esp32s3-platform.bin` | ~1.24MB | 0x20000 | 仅应用镜像：用于单独更新应用（配 `-NoMerged`）或作为 OTA 镜像 |
| `bootloader.bin` | ~22KB | 0x0 | 二级引导程序（ESP32-S3 的 bootloader 在 0x0） |
| `partition-table.bin` | 3KB | 0x8000 | 分区表（16MB 布局，见下） |
| `ota_data_initial.bin` | 8KB | 0xf000 | OTA 启动选择初始数据（默认从 ota_0 启动） |
| `flash.ps1` | - | - | 一键烧录脚本（默认 `COMx`、`460800`） |
| `SHA256SUMS.txt` | - | - | 上述 bin 的 SHA-256 校验值 |

判断方法：**刷整机/空片/换回本项目固件 → 用 `merged-firmware.bin`（或 `flash.ps1`）**；
只做 OTA 升级 → 把 `esp32s3-platform.bin` 放到商店 HTTP 的 `store/fw/` 下由设备 OTA 下载。

> 固件不是 Linux 系统：这是一个 ESP-IDF 应用 + bootloader + 分区表组成的固件平台（含 SSH/shell/WASM/商店等）。

### 分区表（`src/firmware/partitions.csv`，16MB）

| 名称 | 类型 | 偏移 | 大小 | 用途 |
|---|---|---|---|---|
| nvs | data/nvs | 0x9000 | 24KB | 配置（wifi/ssh/auth/pkg/mqtt/svc） |
| otadata | data/ota | 0xF000 | 8KB | OTA 启动分区选择 |
| phy_init | data/phy | 0x11000 | 4KB | RF 校准 |
| ota_0 | app | 0x20000 | 4032KB | 应用槽 0 |
| ota_1 | app | 0x410000 | 4032KB | 应用槽 1（OTA 交替写入） |
| storage | LittleFS | 0x800000 | 1MB | 挂载 `/storage`（仓库索引缓存等） |
| apps | LittleFS | 0x900000 | 7MB | 挂载 `/apps`（已安装的 `.espkg` 应用及 KV 数据） |

---

## 2. 前置条件

- 设备通过 USB 连接电脑，**原生 USB-Serial/JTAG** 串口为 `COMx`（VID:PID `303A:1001`，MAC `aa:bb:cc:dd:ee:ff`）；`COM8` 是 CH340，不用它。
- Python 使用 Anaconda 环境 `esp-idf`：`<python>`（已装 esptool 4.14.0）。
- **先备份原固件**：`backups/local_backup.bin` 是刷本项目前的小智 1.9.2 整片 16MB 备份（含 NVS），恢复方法见 `backups/README.md`。
- 烧录期间不要同时打开串口监视器/串口助手占用 COMx；烧录完成后设备自动复位。
- ⚠️ 打开 COMx 会触发芯片复位（属正常现象）。

---

## 3. 方式一：一键烧录合并镜像（推荐，无需编译环境）

```powershell
cd C:\path\to\esp32s3-platform\flash
.\flash.ps1                      # 默认 COMx，460800 波特率，写 merged-firmware.bin 到 0x0
.\flash.ps1 -Port COM5           # 指定其他串口
.\flash.ps1 -NoMerged            # 改为分别写 bootloader/分区表/ota_data/app（偏移 0x0/0x8000/0xf000/0x20000）
```

等价的手动命令（在项目根目录执行）：

```powershell
$py = "<python>"
& $py -m esptool --chip esp32s3 --port COMx --baud 460800 --before default_reset --after hard_reset write_flash 0x0 flash\merged-firmware.bin
```

或分别烧录：

```powershell
& $py -m esptool --chip esp32s3 --port COMx --baud 460800 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB `
  0x0 flash\bootloader.bin 0x8000 flash\partition-table.bin 0xf000 flash\ota_data_initial.bin 0x20000 flash\esp32s3-platform.bin
```

成功标志：输出 `Hash of data verified.`、`Leaving...`、`Hard resetting via RTS pin...`、`Done`。

---

## 4. 方式二：源码编译后烧录（开发时）

环境说明：ESP-IDF v5.5.7 工具链在 `<ESP-IDF>`，Python 用 Anaconda 环境 `esp-idf`
（`<python>`，含 requirements、esptool、paramiko、ziglang）。
`src\tools\idf.ps1` 会设置 `IDF_PATH`/`IDF_TOOLS_PATH`/`ESP_ROM_ELF_DIR`/`OPENOCD_SCRIPTS` 与 PATH。

```powershell
cd C:\path\to\esp32s3-platform
. .\src\tools\idf.ps1                 # 每个新 PowerShell 会话先执行一次
idf.py -C src\firmware build          # 编译（约 1-3 分钟，首次较久）
idf.py -C src\firmware -p COMx -b 460800 flash   # 烧录
# 可选：查看串口日志（会退出时复位；Ctrl+] 退出）
idf.py -C src\firmware -p COMx monitor
```

说明：
- 首次编译会自动从 `managed_components`（已随仓库提交，含 WAMR 与 LittleFS）构建，无需联网下载组件。
- 若从仓库全新克隆且缺少 `sdkconfig`，可按 `sdkconfig.defaults` 重新生成（当前仓库已包含 `sdkconfig`）。
- 编译产物在 `src\firmware\build\`：`esp32s3-platform.bin`（0x20000）、`bootloader\bootloader.bin`（0x0）、`partition_table\partition-table.bin`（0x8000）、`ota_data_initial.bin`（0xf000）；`build\flash_args` 列出完整偏移。
- 构建时 `IDF_PYTHON_ENV_PATH is missing` 警告可忽略（为兼容 idf.py 依赖检查所做的转发 shim，详见 AGENTS.md）。
- 发布新的一键烧录包：把 `build\` 下上述 bin 复制到 `flash\`，并重新生成合并镜像与 `SHA256SUMS.txt`：
  ```powershell
  $py = "<python>"
  & $py -m esptool --chip esp32s3 merge_bin -o flash\merged-firmware.bin --flash_mode dio --flash_freq 80m --flash_size 16MB `
    0x0 flash\bootloader.bin 0x8000 flash\partition-table.bin 0xf000 flash\ota_data_initial.bin 0x20000 flash\esp32s3-platform.bin
  Get-ChildItem flash -Filter *.bin | ForEach-Object { "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower(), $_.Name } | Set-Content flash\SHA256SUMS.txt
  ```

---

## 5. 方式三：OTA 在线升级（不接 USB）

设备启动后从当前运行分区的另一个 OTA 分区写入新镜像，重启切换：

```powershell
# 1) 把新应用镜像放到商店 HTTP 的 fw/ 目录（设备可访问 http://<电脑IP>:8090/fw/...）
Copy-Item src\firmware\build\esp32s3-platform.bin store\fw\esp32s3-platform.bin -Force
.\src\tools\serve_store.ps1        # 若尚未启动（端口 8090）
# 2) 触发 OTA（HTTP API，也可在 SSH/串口里执行 ota <url>）
$py = "<python>"
& $py src\tools\espman.py --host 192.168.1.50 ota http://192.168.1.10:8090/fw/esp32s3-platform.bin
# 3) 重启使新固件生效
& $py src\tools\ssh_reboot.py 192.168.1.50 admin esp32s3
```

验证：`/api/status` 的 `ota` 字段（或 SSH `ota status`）显示运行分区切换（如 `ota_0` ↔ `ota_1`），`uptime` 重置。
注意：OTA 镜像必须是 `esp32s3-platform.bin`（应用镜像），不能是 merged 全片镜像；大小需小于 4032KB。

---

## 6. 烧录后验证

1. 串口（COMx，115200）应输出启动日志：`esp32s3-platform booting`、`wifi/httpd/ssh/appd/ntpd` 服务启动；
   ```
   python src\tools\serial_console.py COMx 6 "version" "svc list" "wifi status"
   ```
   （打开 COMx 会复位设备；脚本参数为要发送的命令，含空格需加引号。）
2. 网络：设备连上已保存的 WiFi 后，用 `wifi status` 查看 IP，或浏览器访问 `http://<ip>/`。
3. SSH（默认账号 `admin`、密码 `esp32s3`，用户名会校验）：`ssh admin@<ip> "svc list"`。
4. 芯片/Flash 核对：
   ```powershell
   & $py -m esptool --chip esp32s3 --port COMx --baud 460800 flash_id
   ```
   应显示 `Chip is ESP32-S3 (QFN56) (revision v0.2)`、`Embedded PSRAM 8MB`、`Detected flash size: 16MB`。

---

## 7. 恢复原小智固件

原始整片备份：`backups/local_backup.bin`（16MB，SHA-256 `d4a232ce…ec41`），恢复会覆盖当前平台固件（NVS/分区表/应用全部回到小智时代）：

```powershell
$py = "<python>"
& $py -m esptool --chip esp32s3 --port COMx --baud 460800 write_flash 0x0 backups\local_backup.bin
```
详见 `backups/README.md`。

---

## 8. 常见问题

| 现象 | 处理 |
|---|---|
| `Could not open COMx, the port is busy or doesn't exist` / `Cannot configure port` | 关闭占用 COMx 的串口工具（`serial_monitor.py`/串口助手/`idf.py monitor`），稍等重试；偶发瞬态重试一次即可 |
| 写入/读取大块时 `Corrupt data`、`Write timeout`、`A fatal error occurred` | USB-Serial/JTAG 大块传输偶发丢包：重试；烧录用 460800 或更低；**备份读取用 `src\tools\backup_flash.py`**（32KB 分块 + MD5 校验 + 断点续传），不要用单次 `read_flash` 读整片 |
| 打不开串口 / 设备没反应 | 确认数据线支持数据传输、端口是原生 USB（VID 303A:1001）；可按住 BOOT(GPIO0) 再点按 RESET 进入下载模式后重试 |
| 烧录成功但串口无输出 | 确认打开的是 COMx、115200 8N1；打开 COMx 会复位芯片；查看是否烧到了 `merged-firmware.bin`（0x0）而非仅应用镜像 |
| 刷完无法 SSH | 等 9–14 秒（WiFi 重连 + DHCP）；串口 `wifi status` 查 IP；确认用账号 `admin` 和密码 `esp32s3`（用户名错误会被拒）；`svc status ssh` 是否运行 |
| 刷 merged 后原应用/NVS 还在吗 | 合并镜像只覆盖 bootloader/分区表/otadata/app（0x0–0x410000 范围内对应区），不擦除 `storage`(0x800000) 与 `apps`(0x900000) 分区；NVS(0x9000) 也不被 merged 覆盖，但**分区表变化或擦除 NVS（`esptool erase_flash`/`erase_region 0x9000 …`）会清空配置**，WiFi/SSH 用户/商店配置需重配 |
| 需要完全清空重来 | `esptool --chip esp32s3 --port COMx erase_flash` 后重新烧 `flash\merged-firmware.bin`（会清除 NVS、应用与 `apps/storage` 数据） |
| 修改了分区表 | 必须重烧 bootloader+分区表+app（用 merged 或 `-NoMerged`），并注意 LittleFS 分区内容可能需要重新格式化（首次挂载自动格式化） |
