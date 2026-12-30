# SSH 连接与命令手册

ESP32-S3 固件内置自研轻量 SSH-2 服务端（端口 22），支持交互式 shell 与单条命令执行（exec）。
串口（COMx，USB-Serial/JTAG）控制台与 SSH 共用同一套命令表。

---

## 1. 连接信息

| 项目 | 值 |
|---|---|
| 设备地址 | `192.168.1.50`（以 `wifi status` 或 `http://<ip>/api/status` 实际为准） |
| 端口 | `22`（可用 `ssh port <n>` 修改后 `svc restart ssh` 生效） |
| 用户名 | **校验账号**：默认管理员 `admin`；支持多用户（最多 8 个，`admin` / `user` 两种角色，见 §2.7b） |
| 默认密码 | **`esp32s3`**（属于 `admin` 用户；首次登录后请立即用 `passwd <新密码>` 修改自己的密码） |
| 主机密钥类型 | `ecdsa-sha2-nistp256`（首次启动生成并保存在 NVS） |
| 主机指纹 | `SHA256:device-host-key-fingerprint` |
| 认证方式 | 仅密码（password） |
| 加密算法 | kex `curve25519-sha256`、cipher `aes128-ctr`、mac `hmac-sha2-256`、压缩 `none` |
| 会话 | 每连接一个主会话：支持 pty/交互 shell、exec、窗口调整，附加 4 个 exec 通道与 SFTP 子系统；**最多 3 个客户端并发连接**；不支持端口转发/多路复用 |

> 修改密码：登录后在 shell 里执行 `passwd 新密码`（至少 4 位），或串口控制台执行同命令。

### 1.1 连上设备的前置条件与获取设备 IP

1. 设备已连上与你电脑同一个局域网 WiFi（首次可用串口 `wifi connect <SSID> [密码]`，或配网网页配置）。
2. **获取设备 IP 的四种方式**：
   - **方式 A：串口查看（最直接）**
     USB 连电脑 → 打开 **COMx**（115200 8N1）→ 等待启动结束出现 `esp32s3>` 提示符 → 输入 `wifi status`：
     ```
     status: connected
     service running: yes
     station ssid: MyWiFi
     station ip:   192.168.1.50
     rssi:         -65 dBm
     provisioning AP: off
     ```
     （打开 COMx 会复位芯片，属正常现象；也可用脚本：`python src\tools\serial_console.py COMx 6 "wifi status"`）
   - **方式 B：配网热点网页**
     设备未配网或连 WiFi 失败时会开启开放热点 **`ESP32S3-EA7D`**（名称 `ESP32S3-` + MAC 后两位）。手机/电脑连接该热点 → 浏览器打开 **http://192.168.4.1** → 页面"设备状态"显示 STA IP / 已连 SSID / 配网热点状态，并可在页面上填写 WiFi 名称密码完成配网；配网成功后配网热点自动关闭。
   - **方式 C：路由器 DHCP 终端列表**
     登录路由器管理页 → 在线/终端设备列表 → 找主机名 **`esp32s3`** 或 MAC **`aa:bb:cc:dd:ee:ff`**（`version` 命令也会打印 MAC）。
   - **方式 D：局域网扫描**
     电脑 `arp -a` 或手机扫描工具扫描同网段（如 192.168.1.0/24），结合串口换 IP 前后对比确认。
3. 设备启动后约 **9–14 秒** SSH 就绪（WiFi 重连 + DHCP 获取 IP）。
4. 注意：固件默认通过 DHCP 获取 IP，**路由器重启/租约到期后 IP 可能变化**；如需固定 IP，可在路由器里按 MAC `aa:bb:cc:dd:ee:ff` 添加静态 DHCP 绑定（当前固件未提供静态 IP 配置命令）。
5. 已知当前设备示例：IP `192.168.1.50`、账号 `admin`、密码 `esp32s3`。

### 1.2 OpenSSH（Windows 10/11 / Linux / macOS）

```powershell
# 交互式 shell（默认请求 pty）
ssh -p 22 admin@192.168.1.50

# 首次登录会提示确认主机指纹，应核对为 SHA256:device-host-key-fingerprint
# 输入密码 esp32s3（输入时不显示）

# 执行单条命令后立即退出（exec 模式）
ssh -p 22 admin@192.168.1.50 "version"
ssh -p 22 admin@192.168.1.50 "svc list"
ssh -p 22 admin@192.168.1.50 "pkg install webpanel"

# 仅校验主机指纹（不需要密码）
ssh-keyscan -t ecdsa 192.168.1.50

# 指定/保存密码的非交互方式（需系统有 sshpass，或使用下方 Python 脚本）
sshpass -p esp32s3 ssh -p 22 admin@192.168.1.50 "df"
```

### 1.3 PuTTY

- Session → Host Name: `192.168.1.50`，Port: `22`，Connection type: `SSH`
- 首次连接核对指纹后 Accept；用户名填 `admin`（或已创建的其他用户名）；密码 `esp32s3` / 对应用户密码
- 终端类型默认即可（固件支持 pty-req；未请求 pty 时也能用，只是本地不回显）

### 1.4 Python（paramiko）示例

仓库自带脚本 `src\tools\ssh_exec.py`（每条命令新建连接）：

```powershell
$py = "<python>"
& $py src\tools\ssh_exec.py 192.168.1.50 admin esp32s3 "version" "svc list" "app list"
```

### 1.4b SFTP 文件传输（FinalShell / WinSCP / FileZilla / `sftp` / paramiko）

- 固件实现 SFTP v3 子系统（`subsystem sftp`）：FinalShell 等客户端连上后在文件面板直接拖拽上传/下载即可；命令行可用 OpenSSH `sftp admin@192.168.1.50`（`ls`/`cd`/`get`/`put`/`mkdir`/`rm`/`rmdir`/`rename`）
- 虚拟根 `/` 列出 `apps/`（`/apps`，7MB）与 `storage/`（`/storage`，1MB），所有操作限制在这两个目录内；文件大小受各自 LittleFS 分区剩余空间限制
- 支持：列目录、stat/lstat、readdir、上传/下载（分块读写，单次读 ≤16KB）、创建/删除文件与空目录、重命名；最多 12 个并发句柄、3 个并发 SSH 客户端（可同时开 shell + SFTP）
- paramiko 示例：

```python
import paramiko
t = paramiko.Transport(("192.168.1.50", 22)); t.connect(username="admin", password="esp32s3")
sftp = paramiko.SFTPClient.from_transport(t)
print(sftp.listdir("/"), sftp.listdir("/storage"))
sftp.put("local.bin", "/storage/local.bin")
sftp.get("/storage/local.bin", "downloaded.bin")
sftp.mkdir("/storage/dir1"); sftp.rename("/storage/dir1", "/storage/dir2")
sftp.remove("/storage/local.bin"); sftp.rmdir("/storage/dir2")
sftp.close(); t.close()
```

- Windows 命令行也可用 `espman.py`（走设备网页 API，无需 SFTP 客户端）：`espman.py ls /storage`、`espman.py put local.bin /storage/local.bin`、`espman.py get /storage/local.bin local.bin`
- 网页文件管理：浏览器打开 `http://192.168.1.50/files`，可浏览 `/storage` `/apps`、拖拽上传、下载、新建目录、删除
- **FinalShell**：FinalShell 4.6.5 的文件面板不走 SFTP，而是通过额外 session 通道的 `exec` 执行 `ls --color=never -l --full-time -a ` 并解析 GNU `ls -l --full-time` 输出；固件已兼容这些选项/输出格式及 `;` 复合命令、`uname`、`ip addr`、`/etc/passwd` 等。若客户端支持 SFTP（WinSCP/FileZilla/MobaXterm/sftp/paramiko），也可直接使用上面的 SFTP 方式

### 1.5 交互式 shell 操作

- 提示符为 `<用户>@esp32s3:<当前目录>> `，显示完整绝对路径并随 `cd` 实时变化（SSH 新连接默认 `/`）：`admin@esp32s3:/> ` → `cd /apps` → `admin@esp32s3:/apps> ` → `cd webpanel` → `admin@esp32s3:/apps/webpanel> `；串口控制台仍为静态 `esp32s3> `
- 支持退格（Backspace/0x7f）、Ctrl-C 取消当前行
- 退出：输入 `exit` 或 `logout`，或按 Ctrl-D（空行时）；服务端发送 exit-status/EOF/CLOSE
- `reboot` 会立刻重启（连接断开，约 10 秒后再连）
- 最多 3 个 SSH 客户端同时连接（互不阻塞，可各自跑 shell/exec/SFTP，命令执行仍全局串行）；exec 模式执行完一条命令后连接关闭
- **附加通道（FinalShell 等客户端的服务器监控）**：交互 shell 运行期间，同一连接上允许再打开最多 4 个 `session` 通道并执行 `exec` 命令（输出/退出码/EOF/CLOSE 独立返回），主 shell 不受影响
- 空闲保活：交互 shell 空闲约 10 秒时服务端会自动发送 SSH_MSG_IGNORE 保活包，避免路由器/NAT/WiFi 空闲超时断开；如仍断开可在客户端加 `ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=3 admin@<ip>`，并查看设备 `dmesg` 中 `ssh: shell session receive ended rc=...` 定位原因
- 登录身份决定权限：`admin` 可用全部命令；`user` 只能执行查询/只读类命令（见 §2.7b），越权会返回 `permission denied (admin only)`（exit-status 126）；串口控制台默认 `admin`
- 串口控制台与 SSH 同时操作时命令串行执行（全局互斥）

---

## 2. 命令一览（按类别）

> 所有命令在串口与 SSH 里完全一致，返回 0 表示成功、非 0 表示失败（exec 模式下作为 exit-status）。
> 参数 `0x` 前缀或十进制均可（`gpio`/`i2c`/`nvs`/`ssh port` 等涉及数字处）。

### 2.1 系统

| 命令 | 含义 / 示例 |
|---|---|
| `help` | 列出所有已注册命令及简短说明 |
| `version` | 显示固件版本、ESP-IDF 版本、芯片型号/版本/核心数、MAC 地址 |
| `free` | 显示堆内存/PSRAM 使用：总空闲、历史最小、内部 RAM 空闲与最大块、PSRAM 空闲/总量 |
| `ps` | 列出 FreeRTOS 任务：名称、状态（RUN/READY/BLK/SUSP）、优先级、剩余栈、任务号 |
| `reboot` | 立即重启设备（OTA 后需执行此命令使新固件生效） |
| `uptime` | 显示开机运行时间（秒及 HH:MM:SS） |
| `loglevel [0..5]` | 查看/设置全局日志级别：0=none、1=error、2=warn、3=info（默认）、4=debug、5=verbose；例 `loglevel 2` 减少日志输出 |
| `dmesg [-c]` | 显示 8KB 环形缓冲区中的最近日志；`dmesg -c` 显示后清空 |
| `time` | 显示本地时间（时区 CST-8）与 SNTP 同步状态 |

### 2.2 网络 / WiFi / MQTT

| 命令 | 含义 / 示例 |
|---|---|
| `wifi status` | 查看 WiFi 服务状态、STA 连接状态、SSID、IP、RSSI、配网 AP 是否开启及名称 |
| `wifi scan` | 扫描周边 2.4GHz WiFi，输出 SSID / RSSI / 信道 / 加密方式（最多 16 条） |
| `wifi connect <ssid> [password]` | 保存凭据到 NVS 并连接（成功后自动关闭配网 AP）；无密码写开放网络；例 `wifi connect MyWiFi your-wifi-password` |
| `wifi disconnect` | 断开并停止使用 STA（NVS 中凭据保留，重启后仍会自动重连；彻底删除用 `wifi forget`） |
| `wifi forget` | 删除 NVS 中保存的 WiFi 凭据并断开（之后重启会进入配网 AP 模式） |
| `wifi ap on\|off` | 强制开启/关闭配网热点 `ESP32S3-XXXX`（开放热点，网关 192.168.4.1，状态持久化） |
| `ping <host> [count]` | 通过 lwIP ICMP 测试到主机的连通性；默认 4 次、最多 20 次；例 `ping 192.168.1.1 4` |
| `mqtt status` | 查看 MQTT broker 配置与连接状态（connected / connecting / 未配置） |
| `mqtt set <uri> [user] [pass]` | 保存并连接 MQTT broker，支持 `mqtt://`、`mqtts://`、`ws://`、`wss://`；例 `mqtt set mqtt://192.168.1.10:1883` |
| `mqtt pub <topic> <payload>` | 向指定主题发布 QoS0 消息；例 `mqtt pub test/hello hello_mqtt` |

### 2.3 硬件（GPIO / I2C）

| 命令 | 含义 / 示例 |
|---|---|
| `gpio mode <pin> <in\|out\|pullup\|pulldown>` | 配置 GPIO 引脚（0–48）方向/上下拉；例 `gpio mode 18 out`、`gpio mode 0 pullup` |
| `gpio set <pin> <0\|1>` | 设置输出电平（先配置为 out）；例 `gpio set 18 1`（板载 LAMP/示例引脚） |
| `gpio get <pin>` | 读取引脚电平（0/1）；例 `gpio get 0`（BOOT 按键） |
| `i2c scan` | 扫描共享 I2C 总线（SDA=GPIO41, SCL=GPIO42），列出应答的 7 位地址（0x08–0x77）；当前 OLED 未接时 0 设备 |
| `i2c read <addr> <reg> [len]` | 从 I2C 设备寄存器读取 1–64 字节并十六进制打印；例 `i2c read 0x3C 0x00 8` |
| `i2c write <addr> <reg> <byte...>` | 向 I2C 设备写寄存器+若干字节；例 `i2c write 0x3C 0x00 0xAE 0x00` |

### 2.4 文件系统（LittleFS，`/storage` 1MB、`/apps` 7MB）

| 命令 | 含义 / 示例 |
|---|---|
文件命令支持**绝对路径和相对路径**；每个 shell 会话有独立的当前目录（SSH 新连接默认 `/`，串口默认 `/`）；虚拟根目录 `/` 下显示 `storage/`（1MB）与 `apps/`（7MB），支持 `.` 与 `..`。

| 命令 | 含义 / 示例 |
|---|---|
| `pwd` | 显示当前目录 |
| `cd [dir]` | 切换当前目录；`cd` 无参数回到 `/`；支持 `cd ..`、`cd /apps/webpanel`、`cd webpanel`；目录不存在会报错 |
| `ls [-l] [-a] [path]` | 类 Linux ls：默认只列名称、两个空格分隔（如 `bootlog  gpioapp  wasiapp  webpanel`），默认隐藏 `.` 开头项；`-l` 长格式（类型/大小），`-a` 显示隐藏项；例 `ls /apps`、`ls -la /apps/webpanel` |
| `cat <file>` | 输出文件内容（文本/二进制原样）；例 `cat manifest.json` |
| `write <file> <text>` | 创建/覆盖文件并写入文本（admin）；例 `write note.txt hello` |
| `mv <src> <dst>` | 重命名文件或目录（admin）；例 `mv a.txt b.txt` |
| `rm <path>` | 删除文件或空目录（admin）；例 `rm b.txt` |
| `mkdir <dir>` | 创建目录（admin）；例 `mkdir logs` |
| `echo <text...>` | 打印文本到终端；例 `echo hello world` |
| `clear` | 清屏（发送 ANSI 转义序列） |
| `df` | 显示 LittleFS 分区容量/已用/剩余（storage 与 apps） |

### 2.5 NVS 键值存储

| 命令 | 含义 / 示例 |
|---|---|
| `nvs get <ns> <key>` | 读取字符串（或单字节数值）；例 `nvs get wifi ssid`、`nvs get pkg repo` |
| `nvs set <ns> <key> <value>` | 写入字符串并提交；例 `nvs set pkg repo http://192.168.1.10:8090` |
| `nvs erase <ns> <key>` | 删除键；例 `nvs erase ssh port` |

常见命名空间：`wifi`(ssid/pass/ap_force)、`ssh`(eckey/pass/port)、`pkg`(repo/pubkey)、`mqtt`(uri/user/pass)、`svc`(服务名→u8)。

### 2.6 服务管理

| 命令 | 含义 / 示例 |
|---|---|
| `svc list` | 列出全部服务及运行状态、是否开机自启：`wifi`(WiFi STA/AP)、`httpd`(网页/商店)、`ntpd`(SNTP)、`ssh`(SSH-2)、`appd`(WASM 运行时) |
| `svc start <name>` | 启动服务（已运行则直接返回成功） |
| `svc stop <name>` | 停止服务（`svc stop ssh` 会把当前连接断开） |
| `svc restart <name>` | 重启服务；例 `svc restart ssh`（修改端口后生效） |
| `svc status <name>` | 查看单个服务：名称/状态/自启/描述 |
| `svc enable <name>` | 设置开机自启（存 NVS `svc`），下次启动生效 |
| `svc disable <name>` | 取消开机自启 |

服务启动顺序：wifi(10) → httpd(20) → ntpd(30) → ssh(40) → appd(50)。

### 2.7 SSH 自身 / 账号

| 命令 | 含义 / 示例 |
|---|---|
| `passwd <new-password>` | 修改**当前登录用户**的密码（≥4 位，加盐 SHA-256 存 NVS）；任何角色可用；例 `passwd MyS3cret!`（立即生效） |
| `ssh status` | 查看 SSH 服务状态、端口、host key 类型、指纹（hex 与 base64）、是否仍为默认密码 |
| `ssh fingerprint` | 仅打印主机密钥指纹（同 `ssh status` 的指纹部分） |
| `ssh port [n]` | 查看或设置 SSH 端口（1–65535，存 NVS）；修改后需 `svc restart ssh` 生效；例 `ssh port 2222` |

### 2.7b 用户管理（仅 admin 可执行）

| 命令 | 含义 / 示例 |
|---|---|
| `user list` | 列出全部用户、角色（admin/user），并提示 admin 是否仍在使用默认密码 |
| `user add <name> <password> [admin\|user]` | 添加用户；用户名 1–15 位 `[A-Za-z0-9_-]`，密码 4–64 位，角色默认 `user`，最多 8 个用户；例 `user add bob bob1234 user`、`user add ops opsPass99 admin` |
| `user del <name>` | 删除用户；不能删除当前登录用户，也不能删除最后一个 admin |
| `user passwd <name> <new-password>` | 管理员重置任意用户的密码；例 `user passwd bob newpass1` |

**角色权限说明**

- `admin`：全部命令
- `user`（普通用户）可执行：`help version free ps uptime dmesg time`、`wifi status`/`wifi scan`、`ping`、`gpio get`、`i2c scan`/`i2c read`、`ls`/`cat`/`df`、`app list`/`app status`、`passwd`（改自己密码）
- 仅 `admin` 可执行：`reboot loglevel write rm mkdir nvs svc ssh mqtt pkg ota`、`user ...`、`wifi connect/disconnect/forget/ap`、`gpio set/mode`、`i2c write`、`app run/stop`
- 串口控制台（COMx）默认以 `admin` 身份运行，不受 SSH 账号影响

### 2.8 OTA 固件升级

| 命令 | 含义 / 示例 |
|---|---|
| `ota <url>` | 从 HTTP(S) URL 下载固件镜像写入下一个 OTA 分区（校验长度/写入、设置启动分区），完成后需 `reboot`；例 `ota http://192.168.1.10:8090/fw/esp32s3-platform.bin` |
| `ota status` | 显示当前运行分区、启动分区、下次 OTA 目标分区（如 running `ota_1`, next `ota_0`） |

也可通过 Web API 触发：`POST /api/ota?url=<url>`（设备网页所在 http 端口 80）。

### 2.9 应用商店 / 包管理（`.espkg`）

| 命令 | 含义 / 示例 |
|---|---|
| `pkg repo [url]` | 查看或设置仓库地址（需 `http://` 或 `https://` 开头）；例 `pkg repo http://192.168.1.10:8090` |
| `pkg update` | 从仓库下载 `index.json` 并缓存到 `/storage/repo_index.json`；显示包数量 |
| `pkg list` | 列出已安装应用（名称、版本、是否自启、描述） |
| `pkg search <kw>` | 在已缓存的仓库索引中按名称/描述搜索；例 `pkg search web` |
| `pkg info <name>` | 显示仓库中某包详情（版本、描述、作者、权限、大小、入口、已装/可升级状态） |
| `pkg install <name>` | 安装/覆盖安装：下载 → 校验文件与载荷 SHA-256 → Ed25519 验签（已配置公钥时强制）→ 解包到 `/apps/<name>/`；例 `pkg install gpioapp` |
| `pkg remove <name>` | 卸载应用并删除 `/apps/<name>/` 目录 |
| `pkg upgrade` | 对已安装且仓库中版本不同的应用逐个升级 |
| `pkg key` | 查看已配置的 Ed25519 仓库公钥（hex） |
| `pkg key set <64hex>` | 设置/更新 Ed25519 签名公钥（安装带签名包时校验签名）；当前值：`2699099cf46ef234ad7b71aece443aac56cdb865c03ddc4d63086e3085348b81` |
| `pkg key clear` | 清除公钥（之后带签名的包将因无密钥而拒绝安装） |

### 2.10 WASM 小应用（WAMR）

| 命令 | 含义 / 示例 |
|---|---|
| `app list` | 列出 `/apps` 下已安装应用：名称、版本、manifest 入口（entry）、是否 autostart、是否正在运行 |
| `app run <name>` | 在后台线程启动应用（同一时刻只允许一个应用运行）；例 `app run gpioapp` |
| `app stop` | 停止当前运行的应用（wasm 终止） |
| `app status` | 显示 WASM 运行时是否就绪、`appd` 服务状态、当前运行的应用名 |

使用提示：
- `gpioapp` 运行约 2 秒（闪烁 GPIO18、写 KV 计数、I2C 探测、HTTP GET、MQTT 发布）后自动结束，日志用 `dmesg` 或串口查看（`wasmapp:` 行）
- `bootlog` 为 `autostart=true`，开机由 `appd` 自动执行
- 应用输出通过 `host_log` 进入设备日志；串口 115200 或 `dmesg` 可见

---

## 3. 常见问题

| 现象 | 处理 |
|---|---|
| `Permission denied (password)` | 用户名不存在或密码错误（现在会校验用户名）；默认账号 `admin` / 密码 `esp32s3`；忘记密码可用串口以 admin 身份 `passwd <新密码>` 或 `user passwd admin <新密码>` 重置 |
| `permission denied (admin only)` | 当前登录的是 `user` 角色，该命令仅 `admin` 可用；改用 admin 账号或让管理员执行 |
| `Connection refused` / 超时 | 设备未连上同一网络或仍在启动/重启（等 ~10 秒）；用串口 `wifi status` 确认 IP；确认 `svc status ssh` 为运行 |
| 主机指纹不一致 | 设备 NVS 被擦除/重刷过会生成新主机密钥；串口 `ssh status` 查看新指纹；NVS 保留则指纹不变 |
| 同时第二个 SSH 连不上 | 固件为单会话，先断开已有连接 |
| 空闲几秒后连接断开 / FinalShell 动不动断开 | 有两个常见原因：① 空闲保活——服务端每 10 秒自动发 SSH_MSG_IGNORE，仍断可在客户端加 `-o ServerAliveInterval=15 -o ServerAliveCountMax=3`；② **FinalShell 的服务器监控**会在同一个 SSH 连接里额外开 session 通道执行 `exec` 命令，旧固件不支持导致其判定掉线重连；当前固件已支持交互 shell 期间额外 4 个 exec 通道（最多 4 个并发 session 通道）。若仍不稳定，可在 FinalShell 中关闭“服务器监控/状态栏监控”或调大超时/心跳；设备 `dmesg` 查看 `ssh: shell session receive ended rc=...`、`STA disconnected` 等日志 |
| 提示 `permission denied (admin only)` | 当前为 `user` 角色无权限；`cd/pwd/echo/clear/ls/cat/df` 等只读查询可用，`write/rm/mkdir/mv` 需 admin |
| 修改端口后连不上 | 旧连接仍可用；新端口需 `svc restart ssh` 生效，旧连接会断开；忘记端口可用串口 `ssh port` 查看 |
| exec 执行完就断开 | 设计如此（单 session，命令结束即关闭连接）；需要连续操作请用交互式 shell |
| `reboot` 后连接断开 | 正常，等待约 10 秒重新连接 |
| 串口 `COMx` 一打开设备就复位 | USB-Serial/JTAG 特性；被动看日志请用 `src\tools\serial_monitor.py` |
| 想恢复出厂网络/配置 | 串口命令 `wifi forget`、`nvs erase`，或 `esptool erase_flash` 后重刷（注意先备份） |

---

## 4. 快速示例流程

```text
# 1) 串口确认设备 IP
esp32s3> wifi status
station ip:   192.168.1.50

# 2) 电脑上 SSH 登录
ssh admin@192.168.1.50            # 默认账号 admin，密码 esp32s3（用户名会校验）

# 3) 第一次登录先改密码
esp32s3> passwd MyNewPass123
esp32s3> user add bob bob1234 user    # 可选：添加一个普通用户（admin 专属）

# 4) 常用自检
esp32s3> version
esp32s3> free
esp32s3> svc list
esp32s3> df
esp32s3> wifi status
esp32s3> time

# 5) 应用商店：装一个 WASM 小应用并运行
esp32s3> pkg update
esp32s3> pkg search gpio
esp32s3> pkg install gpioapp
esp32s3> app run gpioapp
esp32s3> app status
esp32s3> dmesg

# 6) MQTT
esp32s3> mqtt set mqtt://192.168.1.10:1883
esp32s3> mqtt status
esp32s3> mqtt pub test/hello hi

# 7) OTA 升级（镜像放在商店 HTTP 的 fw/ 目录）
esp32s3> ota http://192.168.1.10:8090/fw/esp32s3-platform.bin
esp32s3> ota status
esp32s3> reboot

# 8) 退出
esp32s3> exit
```

---

## 交互式 Shell 增强（行编辑 / 补全 / 管道 / 重定向）

- 行编辑：上下键历史（持久化 `/storage/.bash_history`）、左右键/Home/End/Delete、Ctrl-A/E/U/K/W/L/C/D、Ctrl-C 取消当前行；Tab 补全命令名与文件/目录路径（含虚拟 `/etc` `/proc` `/dev` 与根目录）。
- 提示符：`user@esp32s3:cwd#`（管理员）或 `$`（普通用户）。
- 语法：`;`、`&&`、`||`、管道 `|`、重定向 `>` `>>` `<`、`$VAR`/`${VAR}`、`~`、`*`/`?` glob；支持每会话环境变量 `export`/`unset`/`env`。
- 新增常用命令：`cp/touch/stat/du/find/tree/basename/dirname/realpath/grep/head/tail/wc/sort/uniq/cut/less/more/date/whoami/id/hostname/which/type/nslookup/dig/wget/curl/service/systemctl/poweroff/shutdown/ifconfig/journalctl/pstree`，以及 `rm -rf` 多目标、`mkdir -p`、`cat -n`、`time <cmd>`。
- FinalShell 兼容格式保持不变：exec 输出纯 LF，交互 shell 使用 CRLF；GNU `ls --full-time`、`free`、`top`、`ps -HewO lstart ex` 等输出继续保留。
