# ESP32-S3 Platform（esp32s3-platform）

把 ESP32-S3（16MB Flash / 8MB PSRAM，板型 bread-compact-wifi）做成"像 Linux 一样用"的嵌入式设备平台：
串口 / SSH shell、服务管理、WiFi 配网、LittleFS、OTA、WASM 小应用运行时（WAMR）、MQTT 桥、包管理 / 应用商店（`.espkg` + Ed25519 签名），以及 Windows 管理端 / 打包工具。

> 烧录说明见 [docs/flash.md](docs/flash.md)；SSH 连接方式与命令手册见 [docs/ssh.md](docs/ssh.md)；给 AI 协作者的详细技术手册见 [AGENTS.md](AGENTS.md)。原始设计文档见 `docs/design/`。

---

## 1. 项目目录

```
esp32s3-platform/
├── README.md                 本文件（给人看）
├── AGENTS.md                 给 AI 看的技术手册（架构/命令/坑点/测试流程）
├── flash/                    烧录文件（可直接刷机）
│   ├── merged-firmware.bin   合并镜像（bootloader+分区表+otadata+app，烧到 0x0）
│   ├── esp32s3-platform.bin  应用镜像（0x20000，也可用于 OTA）
│   ├── bootloader.bin        (0x0)
│   ├── partition-table.bin   (0x8000)
│   ├── ota_data_initial.bin  (0xf000)
│   ├── flash.ps1             一键烧录脚本（默认 COMx / 460800）
│   └── SHA256SUMS.txt
├── src/
│   ├── firmware/             ESP-IDF v5.5.7 工程（sdkconfig、分区表、components、main）
│   │   └── components/       shell svc netcfg web ssh appstore ed25519 board wasmrt netmqtt logring otamgr
│   ├── apps_src/             示例小应用源码
│   │   ├── gpioapp/          freestanding WASM：GPIO 闪烁 + KV 计数 + I2C + HTTP + MQTT
│   │   ├── bootlog/          freestanding WASM：autostart 开机自启 + 启动计数
│   │   ├── wasiapp/          WASI libc 示例：_start + printf + host_log
│   │   └── webpanel/         静态网页面板（示例资源包）
│   └── tools/                开发/管理脚本
│       ├── idf.ps1           加载 ESP-IDF 环境（新终端先点源）
│       ├── espkg.py          .espkg 打包/验签/密钥生成/查看
│       ├── mkrepo.py         生成商店 index.json
│       ├── serve_store.ps1   启动局域网商店 HTTP（8090）
│       ├── build_wasm.ps1    编译 WASM 应用（ziglang；-Wasi 编译 WASI 应用）
│       ├── mqtt_test_broker.py 极简 MQTT 测试 broker（1883）
│       ├── espman.py         Windows 管理端 CLI（HTTP API）
│       ├── espman_gui.ps1    Windows WinForms 图形管理端
│       ├── ssh_exec.py / ssh_test.py / ssh_reboot.py
│       ├── serial_console.py / serial_monitor.py
│       └── backup_flash.py   整片 Flash 分块校验备份
├── store/                    静态应用商店仓库（可直接用 HTTP 托管）
│   ├── index.json            仓库索引
│   ├── packages/*.espkg      已发布应用包（webpanel/gpioapp/bootlog/wasiapp）
│   ├── fw/esp32s3-platform.bin  OTA 镜像目录
│   └── keys/ed25519.key      Ed25519 私钥（32 字节 hex，注意保密）
├── backups/                  (本地保留，已 gitignore，不随开源仓库发布)
└── docs/
    ├── flash.md            烧录说明（烧录文件选择/烧录/OTA/恢复原厂/排障）
    ├── ssh.md              SSH 连接与命令手册
    └── design/             原始设计/需求文档（4 份）
```

---

## 2. 硬件与设备现状

- 设备：ESP32-S3（rev v0.2，240MHz，16MB QIO Flash，8MB Octal PSRAM），板型 `bread-compact-wifi`
- 串口：原生 USB-Serial/JTAG = **COMx**，115200 8N1，MAC `aa:bb:cc:dd:ee:ff`
- 板级引脚：OLED SSD1306 128x32 I2C SDA=41 / SCL=42（0x3C）；LED=48；BOOT=0；TOUCH=47；VOL+/−=40/39；LAMP=18；I2S MIC WS=4 SCK=5 DIN=6 / SPK DOUT=7 BCLK=15 LRCK=16
- 当前设备状态（2026-12-29）：
  - WiFi 已连 `MyWiFi`，IP `192.168.1.50`（配网 AP `ESP32S3-EA7D` 回退，http://192.168.4.1）
  - SSH：端口 22，用户名任意，**密码默认 `esp32s3`（请用 `passwd` 修改）**
  - 主机密钥指纹：`SHA256:device-host-key-fingerprint`
  - 服务：`wifi / httpd / ssh / ntpd / appd` 全部运行
  - 运行分区：`ota_1`（OTA 实测后），下次 OTA 写入 `ota_0`
  - 已安装应用：`webpanel@1.0.0`、`gpioapp@1.1.0`、`bootlog@1.0.0`(autostart)、`wasiapp@1.0.0`
  - 商店仓库：`http://192.168.1.10:8090`；Ed25519 公钥：`2699099cf46ef234ad7b71aece443aac56cdb865c03ddc4d63086e3085348b81`
  - MQTT broker：`mqtt://192.168.1.10:1883`

---

## 3. 功能总览

### 3.0 设备网页文件管理
- 浏览器 `http://<ip>/files`：拖拽/选择上传（≤4MB/文件）、下载、新建目录、删除、目录导航
- 仅允许 `/`（虚拟根）、`/storage`、`/apps` 路径；`/api/fs/upload` 为 POST 原始请求体 + `?path=/storage/xxx`

### 3.1 Shell（串口与 SSH 共用命令表）
`help version free ps reboot uptime loglevel dmesg time wifi ping gpio i2c pwd cd ls cat echo write mv rm mkdir clear df nvs svc passwd ssh user ota pkg app mqtt`

### 3.2 服务管理
`svc list|start <n>|stop <n>|restart <n>|status <n>|enable <n>|disable <n>`
服务：`wifi`(10) → `httpd`(20) → `ntpd`(30) → `ssh`(40) → `appd`(50)；自启开关存 NVS `svc` 命名空间。

### 3.3 网络与网页
- STA 自动重连；无凭据或失败 8 次后自动开配网 AP；`wifi connect <ssid> [pass]` 保存并连接
- 设备网页 `http://<ip>/`（状态 / WiFi 配网）与 `http://<ip>/store`（应用商店：更新索引/安装/卸载）、`http://<ip>/files`（网页文件管理：浏览/上传/下载/新建目录/删除，仅限 `/storage` `/apps`）
- REST API：`/api/status`、`/api/wifi`、`/api/store`、`/api/pkg/update|install|remove`、`/api/ota?url=...`
- 文件 REST API：`/api/fs/list?path=`、`/api/fs/download?path=`、`/api/fs/upload?path=`（POST 原始字节，≤4MB）、`/api/fs/mkdir?path=`、`/api/fs/remove?path=`（POST）

### 3.4 SSH-2 服务端（自写最小实现）
- 算法：`curve25519-sha256`、`ecdsa-sha2-nistp256` 主机密钥（首次生成存 NVS）、`aes128-ctr` + `hmac-sha2-256`、密码认证
- **多用户与用户名校验**：登录时校验用户名+密码（默认管理员 `admin`/`esp32s3`，最多 8 个用户，角色 `admin`/`user`）；`user list|add|del|passwd` 管理用户；`passwd <new>` 修改当前用户密码；`user` 角色仅可执行只读/查询类命令（`reboot/pkg/ota/svc/nvs/mqtt/gpio set/i2c write/wifi connect/app run` 等仅 admin），串口控制台默认 admin
- 支持 pty/交互 shell（本地回显/退格/Ctrl-C/Ctrl-D/exit、`cd`/`pwd` 等 Linux 风格文件命令）、exec、exit-status；**最多 3 个客户端并发**（各自任务 20KB 栈），交互 shell 期间兼容客户端监控的额外 4 个 exec 通道（FinalShell 等）；空闲 10s 自动 SSH_MSG_IGNORE 保活；已通过 paramiko 5.1、OpenSSH 9.5 验证
- **SFTP v3 子系统**：主会话或同连接附加通道均可 `subsystem sftp`（FinalShell/WinSCP/FileZilla/`sftp`/paramiko 原生拖拽上传下载）；支持 OPEN/READ/WRITE/CLOSE/STAT/LSTAT/FSTAT/OPENDIR/READDIR/MKDIR/RMDIR/REMOVE/RENAME/REALPATH，虚拟根 `/` 列 `apps/ storage/`，路径限制在 `/storage` `/apps`；12 个并发句柄、单次 READ ≤16KB
- Windows 管理端 `src/tools/espman.py` 新增文件命令：`ls [path]`、`get <remote> [local]`、`put <local> [remote]`、`mkdir <path>`、`rm <path>`
- **FinalShell 4.6.5 文件面板兼容**：FinalShell 不走 SFTP，而是通过附加 SSH exec 通道执行 `ls --color=never -l --full-time -a [path]` 等 shell 命令并解析；固件已支持 GNU 风格 `ls` 长选项（`-l -a -h -F --full-time --color=...` 等，`total` 行、`.`/`..`）、`;` 多命令链、`uname`、`ip addr`、虚拟 `/etc/passwd`，并让 exec 输出使用 LF 换行（交互 shell 仍 CRLF）

### 3.5 存储 / 分区（16MB）

| 名称 | 类型 | 偏移 | 大小 | 用途 |
|---|---|---|---|---|
| nvs | data/nvs | 0x9000 | 24KB | 配置（wifi/ssh/pkg/mqtt/svc） |
| otadata | data/ota | 0xF000 | 8KB | OTA 启动选择 |
| phy_init | data/phy | 0x11000 | 4KB | RF 校准 |
| ota_0 | app | 0x20000 | 4032KB | OTA 槽 0 |
| ota_1 | app | 0x410000 | 4032KB | OTA 槽 1 |
| storage | LittleFS `/storage` | 0x800000 | 1MB | 仓库索引缓存等 |
| apps | LittleFS `/apps` | 0x900000 | 7MB | 已安装应用 + 数据（`.kv/`） |

### 3.6 WASM 运行时（WAMR 2.4.0，经典解释器）
- 服务 `appd`：开机自动启动 `autostart=true` 且带 `entry` 的小应用
- 命令：`app run <name> | app stop | app list | app status`
- 应用包内 manifest：`name/version/description/author/entry/permissions/autostart/web`
- host API（WASM 导入模块 `env`，函数首参为 `wasm_exec_env_t`，签名不含它）：
  - `host_log(ptr,len)`、`host_gpio_mode(pin,mode)`、`host_gpio_set(pin,level)`、`host_gpio_get(pin)`
  - `host_delay_ms(ms)`、`host_uptime_ms()`、`host_http_get(url,url_len,out,out_max)`
  - `host_kv_get/host_kv_set`（持久化到 `/apps/<app>/.kv/`）
  - `host_i2c_read/i2c_write`（共享 I2C 总线 GPIO41/42）
  - `host_mqtt_publish(topic,topic_len,data,data_len)`（返回 0 成功，负值失败）
- 入口：`app_main`（freestanding）或 `_start`（WASI）；WASI 的 stdout printf 输出到设备日志；WASI `fopen` 预打开当前不可用，存储请用 host KV
- 所需存储：应用解包到 `/apps/<name>/`，wasm 文件在 manifest.entry 指定

### 3.7 MQTT 桥
`mqtt status | set <uri> [user] [pass] | pub <topic> <payload>`；broker 配置存 NVS `mqtt`；断线自动重连；WASM 可用 `host_mqtt_publish`。

### 3.8 包管理 / 商店（`.espkg`）
- `.espkg` 布局：`[64B 头][manifest.json][归档载荷][可选 64B Ed25519 签名]`
  - 头：`"ESPK"`、u16 version=1、u16 flags(bit0=签名)、u32 manifest_len、u32 payload_len、u8 payload_sha256[32]、u8 reserved[16]
  - 载荷：连续条目 `u16 type(0 文件/1 目录) | u16 path_len | u32 data_len | path | data`
  - 签名：Ed25519 覆盖头+manifest+载荷（签名之前的所有字节）
- 命令：`pkg update|list|search <kw>|info <name>|install <name>|remove <name>|upgrade|repo [url]|key [show|set <hex>|clear]`
- 校验：索引/头部 SHA-256、签名（配置了公钥时验签）、路径安全（拒绝绝对路径/`..`）、Ed25519（TweetNaCl）

### 3.9 OTA
- `ota <url>`、`ota status`；Web `POST /api/ota?url=...`；`espman.py ota <url>`
- 流程：HTTP 下载 → 写下一个 OTA 分区 → 校验 `esp_ota_end` → `set_boot_partition` → 重启生效
- 实测：`ota_0` 运行中 OTA 自身镜像 → 重启后运行 `ota_1`

### 3.10 日志
`loglevel <0..5>`、`dmesg [-c]`（8KB 环形缓冲，ESP_LOG 自动镜像）。

---

## 4. 快速开始

### 4.1 烧录（不需要编译环境）
```powershell
cd flash
.\flash.ps1                        # COMx，合并镜像写 0x0（bootloader+分区表+otadata+app）
.\flash.ps1 -Port COM5             # 指定端口
.\flash.ps1 -NoMerged              # 分别写 0x0/0x8000/0xf000/0x20000
```
或手动：`python -m esptool --chip esp32s3 --port COMx --baud 460800 write_flash 0x0 flash\merged-firmware.bin`
刷机前请自行备份原设备的整片 Flash / NVS（备份文件不随仓库发布）；注意 `flash.ps1` 使用 Anaconda 环境 `esp-idf` 的 Python `<python>`。

### 4.2 编译（ESP-IDF v5.5.7 工具链在 `<ESP-IDF>`，Python 用 Anaconda 环境 `esp-idf`：`<python>`）
```powershell
. .\src\tools\idf.ps1
idf.py -C src\firmware build
idf.py -C src\firmware -p COMx -b 460800 flash
```
说明：
- 每次新 PowerShell 会话先点源 `src\tools\idf.ps1`（它设置 `IDF_PATH` / `IDF_TOOLS_PATH` / `OPENOCD_SCRIPTS` / `ESP_ROM_ELF_DIR`，并把 Anaconda 环境 `esp-idf` 及 `<ESP-IDF>` 下的编译器、cmake、ninja 等加入 PATH，不调用 export.ps1）。
- Python 全部来自 Anaconda 环境 `esp-idf`（Python 3.11，已装 IDF requirements + esptool + paramiko + cryptography + ziglang），没有独立的 python_env。
- `<ESP-IDF>` 只是一个 15KB 的转发 shim（把调用转给 conda 环境的 python），因为 idf.py 的依赖检查默认会去这个路径找解释器；构建时出现 `IDF_PYTHON_ENV_PATH is missing` 警告可忽略。

### 4.3 串口控制台
```powershell
& "<python>" src\tools\serial_console.py COMx 5 "svc list" "wifi status"
```
打开 COMx 会复位芯片；`serial_monitor.py` 可被动抓日志（不复位）。

### 4.4 WiFi 配网 / SSH
```text
串口或 SSH：
  wifi connect MyWiFi <密码>      # 保存并连接；失败会自动开热点 ESP32S3-EA7D
  passwd <新密码>                         # 修改 SSH 密码（默认 esp32s3）
  ssh status                              # 查看端口/指纹/用户数
  user list                               # 查看用户（admin 专属）
  user add bob bob1234 user               # 添加普通用户（admin 专属）
电脑：ssh admin@192.168.1.50              # OpenSSH / PuTTY
```

### 4.5 应用商店与发布新包
```powershell
# 启动局域网商店（电脑，端口 8090；设备仓库设为 http://<电脑IP>:8090）
.\src\tools\serve_store.ps1
# 设备上：
#   pkg repo http://192.168.1.10:8090 ; pkg update ; pkg search web ; pkg install webpanel

# 电脑端打包 + 重建索引
$py = "<python>"
& $py src\tools\espkg.py keygen store\keys\ed25519.key                      # 新建私钥
& $py src\tools\espkg.py pack src\apps_src\webpanel store\packages\webpanel-1.0.0.espkg --key store\keys\ed25519.key
& $py src\tools\mkrepo.py store
# 设备上：pkg key set <公钥hex> ; pkg update ; pkg install webpanel
```

### 4.6 编译并发布 WASM 小应用
```powershell
$py = "<python>"
.\src\tools\build_wasm.ps1 -Src src\apps_src\gpioapp\app.c -Out src\apps_src\gpioapp\app.wasm
& $py src\tools\espkg.py pack src\apps_src\gpioapp store\packages\gpioapp-1.1.0.espkg --key store\keys\ed25519.key
& $py src\tools\mkrepo.py store
# WASI 应用：.\src\tools\build_wasm.ps1 -Src src\apps_src\wasiapp\app.c -Out src\apps_src\wasiapp\app.wasm -Wasi
# 设备上：pkg update ; pkg install gpioapp ; app run gpioapp ; app list ; app status
```
依赖：`ziglang==0.13.0.post1` 已安装在 Anaconda 环境 `esp-idf`（`python -m ziglang cc`）。

### 4.7 MQTT 测试
```powershell
$py = "<python>"
& $py src\tools\mqtt_test_broker.py 1883 backups\mqtt_broker.log
# 设备上：mqtt set mqtt://192.168.1.10:1883 ; mqtt status ; mqtt pub test/hello hi ; app run gpioapp
```

### 4.8 OTA 推送
```powershell
# 把新固件放到商店 HTTP 的 fw/ 下（serve_store 会把 store/ 整个作为静态目录）
Copy-Item src\firmware\build\esp32s3-platform.bin store\fw\esp32s3-platform.bin -Force
$py = "<python>"
& $py src\tools\espman.py --host 192.168.1.50 ota http://192.168.1.10:8090/fw/esp32s3-platform.bin
# 然后重启设备（ssh 或串口 reboot）；验证：/api/status 的 ota 字段或串口 "ota status"
```

### 4.9 Windows 管理端
```powershell
$py = "<python>"
& $py src\tools\espman.py --host 192.168.1.50 status
& $py src\tools\espman.py --host 192.168.1.50 store
& $py src\tools\espman.py --host 192.168.1.50 install gpioapp
powershell -ExecutionPolicy Bypass -File src\tools\espman_gui.ps1   # WinForms GUI
```

---

## 5. 已知限制与待办

- **安全**：SSH 默认管理员 `admin` / 密码 `esp32s3` 请尽快 `passwd` 修改；已支持多用户与角色（最多 8 个），但无 SSH 防爆破限速；商店仅局域网 HTTP；`store/keys/ed25519.key` 为演示私钥，生产请更换并妥善保管
- **WASM**：快速解释器对大模块不支持（已用经典解释器）；WASI 文件系统预打开（fopen）在 ESP-IDF port 不生效，存储用 `host_kv_*`；单应用运行槽（同一时刻仅 1 个应用）；无应用级资源配额
- **WASM 编译**：需要 `ziglang` pip 包（示例 freestanding 与 WASI 均可用）；WASI 默认 16MB 栈需 `-Wl,-z,stack-size=131072`
- **OTA**：无版本号对比/签名/回滚策略；依赖 HTTP 可访问
- **其他**：OLED 仍未接/未驱动（I2C scan 0 设备）；`espman_gui.ps1` 仅做过语法校验；原小智固件未合并；本地备份不入库
- 后续可选：WASI 文件方案、更多示例 app（Web 面板/MQTT 桥/定时任务）、商店展示运行状态、GUI 打包 exe

## 最新功能（Ubuntu 风格 Shell / 网页 / 硬件页 / 实时 GPIO）

### Shell 与 SSH 交互
- SSH 交互式 shell 支持历史记录（持久化 `/storage/.bash_history`）、上下/左右/Home/End/Delete、Ctrl-A/E/U/K/W/L/C/D 行编辑，Tab 补全命令与路径；提示符 `user@esp32s3:cwd#`（管理员）/`$`（普通用户）。
- 解析器支持 `;`、`&&`、`||`、管道 `|`、重定向 `>` `>>` `<`、`$VAR`/`${VAR}` 展开、`~`、`*`/`?` glob，以及每会话环境变量（`export`/`unset`/`env`）。
- 新增命令：`cp [-r] touch stat du [-sh] find tree basename dirname realpath grep head tail wc sort uniq cut less more date whoami id hostname which type nslookup dig wget curl service systemctl poweroff shutdown ifconfig journalctl pstree`，并增强 `rm -rf`（多目标）、`mkdir -p`、`cat -n`（stdin/管道/虚拟文件）、`ls -h/-R/-t/-S/-r`、`df -h`、`echo -n/-e`、`time <cmd>`、`cd ~`/`cd -`、`--help`。
- 虚拟目录：shell 根目录显示 `apps storage etc home proc dev tmp`；`/tmp`→`/storage/tmp`，`/home/<user>`→`/storage/home/<user>`，`/root`→`/storage/home/admin`；内置虚拟 `/etc/*`、`/proc/*`、`/dev/*` 文件。
- 测试脚本：`src/tools/test_shell.py`（paramiko exec 回归）。

### 网页
- 首页 `/`：重新布局为 WiFi 配网 + 设备状态双栏、4 个快捷工具卡片（应用商店/文件管理/硬件信息/SSH 终端，2×2 网格，SSH 命令自动换行）。
- 应用商店 `/store`：改为统一应用列表 + 状态摘要 + 筛选标签（全部/已安装/可更新/未安装）；状态徽标显示已安装/未安装/可升级/自启/本地应用，不再重复显示“已安装”区块；仓库中缺失的本地应用也能展示并卸载。
- 硬件页 `/hardware`：显示芯片/板型/Flash/PSRAM/MAC/IP/固件等硬件信息，CPU/内部 SRAM/PSRAM 占用条；引脚图按开发板实际排针顺序绘制（左侧 22 针 `3V3,3V3,RST,4,5,6,7,15,16,17,18,8,3,46,9,10,11,12,13,14,5V,GND`，右侧 22 针 `GND,TX,RX,1,2,42,41,40,39,38,37,36,35,0,45,48,47,21,20,19,GND,GND`），标注含义/占用状态；可操作引脚带低/高按钮及实时电平。
- 硬件 API：`GET /api/hw`（硬件信息/资源/引脚/电平），`POST /api/gpio?pin=<n>&level=<0|1>`（设置输出），`POST /api/gpio?pin=<n>&mode=in`（读取）。输出操作仅允许 GPIO18/48 及通用 GPIO `1,2,8,9,10,11,12,13,14,17,21,38`；输入只读 GPIO0/39/40/47；I2C/I2S/USB/Flash/PSRAM/启动/UART 等引脚拒绝操作。通用 GPIO 未设为输出时配置为输入+内部下拉，避免浮空串扰；通过硬件输出使能位读取程序输出的实际电平。
- 实时推送：启用 `CONFIG_HTTPD_WS_SUPPORT=y`，新增 WebSocket `/ws/gpio`；后台任务每 20ms 扫描可操作引脚，任意引脚变化立即推送 `{"type":"gpio","levels":{...}}`，页面自动重连并即时更新电平；CPU/内存等资源仍每 3 秒轮询 `/api/hw`。
- 新增/修改 Web 组件依赖：`esp_driver_gpio spi_flash esp_hw_support heap`；`commands.h` 暴露 `system_monitor_cpu` 供硬件页 CPU 占用统计。

### 已知说明
- 页面引脚“低/高”用于输出控制；“输入/读”按钮已移除，固定输入引脚和通用 GPIO 的电平自动刷新/实时推送。
- 物理 BOOT 键（GPIO0）运行中按下只拉低电平，页面实时显示；RST（EN）会复位芯片，页面 WebSocket 会断开并在设备重启后自动重连。
- LittleFS 文件 mtime 仍可能显示 1970；`loadavg` 为近似值，`/proc/net/dev` 为占位数据。

---

## 开源说明 / License

- 本项目源码采用 **MIT License**（见 `LICENSE`）。
- 第三方组件（ESP-IDF、WAMR、LittleFS、TweetNaCl 等）遵循各自许可证，详见 `THIRD_PARTY_NOTICES.md`。
- 安全提示与漏洞报告方式见 `SECURITY.md`。
- 仓库中不包含任何真实设备备份、WiFi 密码、SSH 私钥或 Ed25519 签名私钥；示例固件/应用包仅用于演示，**部署前请修改默认密码 `esp32s3` 并使用 `espkg.py keygen` 重新生成签名密钥**。
- 文档中的 IP、SSID、MAC、主机密钥指纹均为示例值，请按实际环境替换。

---

## 预编译固件与应用包（GitHub Releases）

仓库只保留源码；预编译固件和示例应用包不随 Git 仓库提交，统一发布在：

- https://github.com/wyj970/esp32s3-platform/releases

Release 附件包含：`merged-firmware.bin`、`esp32s3-platform.bin`、`bootloader.bin`、`partition-table.bin`、`ota_data_initial.bin`、`SHA256SUMS.txt`、`store/fw/esp32s3-platform.bin` 以及 `store/packages/*.espkg`。下载后可放回本地 `flash/`、`store/fw/`、`store/packages/` 使用，或用 `src/tools/` 从源码重新构建。
