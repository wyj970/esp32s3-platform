# AGENTS.md — AI 协作者技术手册

本文件面向接手本项目的 AI/自动化代理，记录环境、结构、构建/烧录/测试流程、实现细节与踩过的坑。
人类使用说明见 `README.md`；原始需求/设计文档在 `docs/design/`。

## 0. 项目一句话

ESP32-S3（16MB Flash / 8MB Octal PSRAM，bread-compact-wifi）自研固件平台：
ESP-IDF v5.5.7 + 自写最小 SSH-2 服务端 + 服务管理 + WiFi 配网 + LittleFS + OTA +
WAMR WASM 运行时（host API）+ MQTT 桥 + `.espkg` 签名包管理 / 静态商店 + Windows 管理端（CLI + WinForms GUI）。

## 1. 目录布局（根：`C:\path\to\esp32s3-platform`）

```
README.md / AGENTS.md
flash/      merged-firmware.bin, esp32s3-platform.bin, bootloader.bin,
            partition-table.bin, ota_data_initial.bin, flash.ps1, SHA256SUMS.txt
src/firmware/                 ESP-IDF 工程（CMakeLists.txt, partitions.csv, sdkconfig, sdkconfig.defaults,
                              main/, components/, managed_components/, build/）
src/apps_src/{gpioapp,bootlog,wasiapp,webpanel}/   示例应用源码 + manifest.json (+ 已编译 app.wasm)
src/tools/                    idf.ps1 espkg.py mkrepo.py serve_store.ps1 build_wasm.ps1
                              mqtt_test_broker.py espman.py espman_gui.ps1
                              ssh_exec.py ssh_test.py ssh_reboot.py serial_console.py serial_monitor.py
                              backup_flash.py
store/       index.json, packages/*.espkg, fw/esp32s3-platform.bin, keys/ed25519.key（演示私钥，hex 32B）
backups/     local_backup.bin + nvs + partition_table + README.md（原小智备份/恢复）
docs/design/ 原 4 份中文设计文档
```

## 2. 本机环境（development environment）

- ESP-IDF v5.5.7 外部工具（D 盘）：`<ESP-IDF>`；编译器/cmake/ninja 等在 `<ESP-IDF>`（`<ESP-IDF>` 为安装包自带环境，已不再使用，可删）
- Python：Anaconda 位于 `<python>`（base 为 Python 3.9）；本项目专用环境 `esp-idf` = `<python>`（Python 3.11.16），已安装 IDF `requirements.core.txt`（约束文件 `<ESP-IDF>`）+ esptool 4.14.0 + paramiko 5.1.0 + cryptography + ziglang 0.13.0.post1。重建方法：`conda create -y -n esp-idf --offline python=3.11 pip`（tuna 在线求解在本机曾失败，离线 pkgs 缓存可用），再 `pip install -r ...requirements.core.txt -c ...constraints -i tsinghua` + `pip install paramiko ziglang==0.13.0.post1`
- 新会话先加载环境：`. .\src\tools\idf.ps1`（手动设置 IDF_TOOLS_PATH=<ESP-IDF> conda env 与 <ESP-IDF> 的 bin 加入 PATH；**不再调用 export.ps1**，不设置 IDF_PYTHON_ENV_PATH）
- **idf.py 兼容 shim**：idf.py 启动时会跑 `idf_tools.py check-python-dependencies`，它硬编码检查 `<IDF_TOOLS_PATH>\python_env\idf5.5_py3.11_env\Scripts\python.exe`。因此在 `<ESP-IDF>` 放了一个 15KB 的 C 转发器（w64devkit gcc 编译，CreateProcess 调 `<python>` 并转发参数/退出码），同目录有 `idf_version.txt`（内容 `5.5`）；原 venv 已删除。构建时 `IDF_PYTHON_ENV_PATH is missing` 警告可忽略；不要删除该 shim 目录，否则 idf.py 会报 "Requirements are not satisfied / doesn't exist"
- 构建必须带 `ESP_ROM_ELF_DIR`（idf.ps1 已设），否则 CMake 报 `OSError: ESP_ROM_ELF_DIR environment variable is not defined`（非致命但刷屏）
- 注意：从 C 盘迁移后旧 `C:\Espressif` 已删除/迁到 `<ESP-IDF>`；`<ESP-IDF>`、`idf-python-wheels` 是安装包残留，当前流程不用（可删）
- 编译：`idf.py -C src\firmware build`；烧录：`idf.py -C src\firmware -p COMx -b 460800 flash`
- 设备串口：COMx（原生 USB-Serial/JTAG，VID 303A:1001），115200 8N1。**打开 COMx 会复位芯片**
- 网络：设备连 `MyWiFi`，IP `192.168.1.50`；电脑（HTTP 商店/MQTT broker 宿主机）IP 假定 `192.168.1.10`（可能在 DHCP 后变化，用 `ipconfig` 确认并更新设备上 pkg repo / mqtt 配置）
- 设备 SSH：`admin@192.168.1.50:22`，任意用户名，密码默认 `esp32s3`
- 设备商店仓库（NVS pkg/repo）：`http://192.168.1.10:8090`；Ed25519 公钥（NVS pkg/pubkey）：`2699099cf46ef234ad7b71aece443aac56cdb865c03ddc4d63086e3085348b81`
- 设备 MQTT broker（NVS mqtt/uri）：`mqtt://192.168.1.10:1883`
- SSH 主机密钥指纹：`SHA256:device-host-key-fingerprint`（存 NVS `ssh/eckey`，97B：32B d + 65B 未压缩 Q）
- 运行分区 `ota_1`，下次 OTA 写 `ota_0`（`ota status` / `/api/status.ota`）
- 关键工具链注意：
  - PowerShell 5.1 下 `.ps1` 含中文必须 **UTF-8 with BOM**（`espman_gui.ps1` 已是）
  - PowerShell 解析 `-Wl,--no-entry` 会把逗号当数组分隔，需加引号；`python -m ziglang cc` 的 target 用 `-target wasm32-freestanding`（不能 `-target=...`）
  - 写 JSON manifest 避免 PowerShell `Set-Content -Encoding UTF8`（PS5 写 BOM）；`espkg.py/mkrepo.py` 已兼容 BOM
  - IDF 5.5 里 `esp_console` 组件名是 `console`（不是 esp_console）；`esp_random` 在 `esp_hw_support`
  - `CONFIG_LIBC_NEWLIB_NANO_FORMAT` 符号名（不是 CONFIG_NEWLIB_NANO_FORMAT）；已关闭以支持 `%lld`

## 3. 设备事实 / 硬件

- ESP32-S3 rev v0.2，240MHz，16MB Flash（QIO 80MHz，bootloader 在 0x0），8MB Octal PSRAM 80MHz（AP_3v3）
- 引脚（bread-compact-wifi）：I2C SDA=41 SCL=42（OLED 0x3C 但实际未接/无响应），LED=48，BOOT=0，TOUCH=47，VOL+/−=40/39，LAMP=18；I2S MIC WS=4 SCK=5 DIN=6，SPK DOUT=7 BCLK=15 LRCK=16
- 原固件 xiaozhi 1.9.2 整片备份在 `backups/`（SHA-256 `d4a232ce…ec41`）。`tools/backup_flash.py` 用 32KB 分块+MD5 校验+重连方式备份（USB-JTAG 大块 read_flash 会丢包）
- 当前安装应用：webpanel@1.0.0、gpioapp@1.1.0、bootlog@1.0.0（autostart）、wasiapp@1.0.0

## 4. 分区表（`src/firmware/partitions.csv`，16MB）

```
nvs       data nvs     0x9000    0x6000   (24K)
otadata   data ota     0xF000    0x2000   (8K)
phy_init  data phy     0x11000   0x1000   (4K)
ota_0     app  ota_0   0x20000   0x3F0000 (4032K)
ota_1     app  ota_1   0x410000  0x3F0000 (4032K)
storage   data spiffs  0x800000  0x100000 (1M, LittleFS 挂 /storage)
apps      data spiffs  0x900000  0x700000 (7M, LittleFS 挂 /apps)
```

烧录偏移：bootloader 0x0、分区表 0x8000、ota_data_initial 0xf000、app 0x20000（flash_mode dio / freq 80m / size 16MB）。`flash/merged-firmware.bin` 已合并。

## 5. 固件架构（`src/firmware`）

### 5.1 启动顺序（main/main.c）
1. `logring_init()` 装 vprintf hook（8KB 环形缓冲）
2. `nvs_flash_init()`（失败擦除重试）；TZ=CST-8
3. LittleFS 挂载 `/storage` (storage)、`/apps` (apps)（format_if_mount_failed=true）
4. `netcfg_init()` → `web_init()` → `ssh_init()` → `appstore_init()` → `wasmrt_init()` → `netmqtt_init()`；注册 `ntpd` svc；`register_commands()`
5. `svc_boot_start()`（按 order：wifi 10 → httpd 20 → ntpd 30 → ssh 40 → appd 50）
6. `netmqtt_start()`（必须在 svc_boot_start/网络栈初始化之后！）
7. `shell_serial_start()`（esp_console USB-Serial/JTAG REPL，起任务后返回）

### 5.2 组件（`components/`）

| 组件 | 作用 | 要点 |
|---|---|---|
| shell | 命令表 + 输出上下文 `shell_ctx_t`（write 回调；serial 走 stdout；ssh 走 CHANNEL_DATA；`username`/`role` 字段）；`shell_cmd_t.min_role`（0=user,1=admin，位置初始化默认 0），`shell_exec_line`/串口 trampoline 执行前检查角色，越权返回 126；`shell_exec_line` 用 `esp_console_split_argv`；互斥锁 |
| auth | 多用户账号表（NVS ns `auth` key `users` blob 536B：magic `AUTH`/version + 8×{used,role,name[16],salt16,hash32}）；`auth_check(user,pw,&role)` 校验用户名+密码；首次无表时创建 admin（优先迁移旧 `ssh/pass` blob 的 salt/hash，否则 admin/esp32s3）；`user` 命令（仅 admin）list/add/del/passwd；`passwd <new>` 改当前用户密码（ctx->username）；`auth_init()` 由 ssh_init 调用 | 串口 REPL 用 esp_console，新 REPL 会自动注册内建 help → 先 `esp_console_deregister_help_command()` 再注册我们的 help；REPL task stack 12288 |
| svc | 服务注册/启停/自启（NVS ns `svc` key=服务名 u8） | `is_running` 回调必须反映“服务已启动”，不能返回初始化标志（曾导致 appd 启动被跳过） |
| netcfg | WiFi STA/AP、NVS ns `wifi`（ssid/pass/ap_force）、监督任务重连/失败8次开 AP、扫描 | 默认 STA 连接成功且非 forced 时关闭 AP；AP SSID `ESP32S3-XXXX`（MAC后2字节），开放无密码，192.168.4.1 |
| web | esp_http_server :80；`/`、`/store`、`/files`（网页文件管理）、`/api/status`、`/api/wifi`、`/api/store`、`/api/pkg/update|install|remove`、`/api/ota`、`/api/fs/list|download|upload|mkdir|remove` | httpd stack 16384；`max_uri_handlers=24`；fs API 仅允许 `/` `/storage` `/apps`，upload 为 POST 原始 body ≤4MB；`/api/status` 含 version/uptime/heap/ota/wifi/services |
| ssh | 自写 SSH-2：X25519、ECDSA P-256 hostkey、aes128-ctr+hmac-sha2-256、password、每连接主 session（pty-req/shell/exec）+ 附加 4 exec 通道 + SFTP v3 子系统；最多 3 客户端并发 | `sftp_server.c/h`（`subsystem sftp`，虚拟根 `/`→apps/storage，12 句柄，READ/WRITE ≤16KB）；每客户端任务栈 20480；`s_kex_lock` 保护握手；算法见 §7 |
| appstore | `.espkg` 解析/验签/解包、`pkg` 命令、仓库 HTTP 客户端（index 缓存 `/storage/repo_index.json`） | 包下载临时文件 `/apps/.pkg.tmp`；安装到 `/apps/<name>/`；超时/大小限制 2MB；使用 cJSON |
| ed25519 | TweetNaCl（公版）Ed25519 验签封装 | `crypto_sign_open(m, ...)` 会往 m 写 `n=64+len` 字节：**m 必须分配 64+len+1**；randombytes 用 esp_fill_random |
| board | 共享 I2C 总线（I2C_NUM_0 SDA41 SCL42），命令与 wasmrt 共用 | 避免重复创建总线冲突 |
| wasmrt | WAMR 2.4.0~1 运行时、host API（模块 `env`）、`appd` 服务、`app` 命令 | 见 §8 |
| netmqtt | esp-mqtt 客户端（NVS ns `mqtt` uri/user/pass）、`mqtt` 命令 | 必须在 lwIP 初始化后 start（见 §9） |
| logring | ESP_LOG 环形缓冲 + `dmesg [-c]` | 512B 截断单行；hook 里禁止再打日志（递归） |
| otamgr | OTA 下载/写分区/切换 boot；命令与 Web 共用 | `esp_ota_begin(..., OTA_WITH_SEQUENTIAL_WRITES)`；支持 200 状态与长度校验 |

### 5.3 NVS 命名空间
- `wifi`: ssid, pass, ap_force
- `ssh`: eckey(blob 97B), port(u16)；旧 `pass`(blob 48B, salt16||sha256(salt||pw)) 仅作为首次迁移来源保留
- `auth`: users(blob 536B 用户表，见 §5.2 auth)
- `pkg`: repo(str), pubkey(blob 32B)
- `mqtt`: uri, user, pass
- `svc`: <name> u8
- 默认 SSH 密码 `esp32s3`（首启写入 pass blob；`ssh_has_custom_password()` 仅比较）

### 5.4 命令一览（main/commands.c + 各组件自注册）
系统 `help version free ps reboot uptime loglevel dmesg time`；网络 `wifi ping mqtt`；硬件 `gpio i2c`；文件 `pwd cd ls cat echo write mv rm mkdir clear df`（支持相对路径/`..`，`shell_ctx_t.cwd` 每会话独立，默认 `/` 虚拟根显示 `apps/ storage/`，`shell_resolve_path` 在 shell.c）；`nvs`；`svc`；`passwd ssh user`；`ota <url>|status`；`pkg ...`；`app run|stop|list|status`。

**角色权限**：`min_role` 设为 1（admin）的命令：reboot loglevel write rm mkdir nvs svc ssh mqtt pkg ota user；子命令级检查：wifi 仅 status/scan 允许 user，gpio 仅 get 允许，i2c 仅 scan/read 允许，app 仅 list/status 允许；passwd 任何登录用户可改自己密码；串口 ctx role=admin。

## 6. `.espkg` 规范与工具链

```
[64B header][manifest.json (manifest_len)][payload (payload_len)][可选 64B Ed25519 签名]
header(LE): "ESPK" | u16 version=1 | u16 flags(bit0=signed) | u32 manifest_len | u32 payload_len
            u8 payload_sha256[32] @16 | u8 reserved[16]
payload: 重复 [u16 type(0=file,1=dir) | u16 path_len | u32 data_len | path(bytes,相对,无前导/..) | data]
签名: Ed25519(sign(header||manifest||payload))，追加在末尾（即签名覆盖除签名外全部字节）
```
- manifest 必填 `name`（单段安全名）、`version`；可选 `description/author/entry/permissions[]/autostart/web`
- 安装：索引 `index.json`（`{"packages":[{name,version,description,author,file,sha256,size,permissions,autostart,web,entry}]}`）→ 下载 → SHA-256（index + header payload sha）→ 验签（flags bit0；用 NVS pkg/pubkey）→ 解包到 `/apps/<name>/` → 写 `manifest.json`
- 打包：`python src/tools/espkg.py pack <src_dir> <out.espkg> --key store/keys/ed25519.key`（自动跳过根 manifest.json 重复与隐藏文件，遇到 BOM 自动去除；载荷里 manifest 单独存放）
- 索引：`python src/tools/mkrepo.py store`
- 商店 HTTP：`src/tools/serve_store.ps1`（`python -m http.server 8090 --directory store`）
- 验签/查看：`espkg.py verify <file> <pubhex>`，`espkg.py inspect <file>`

## 7. SSH 实现细节与易错点（`components/ssh/ssh_server.c`）

- 算法：kex `curve25519-sha256,curve25519-sha256@libssh.org`；hostkey `ecdsa-sha2-nistp256`（NVS 持久化，ECDSA 用 `mbedtls_ecp_group_load(SECP256R1)+ecp_gen_keypair`，不用已私有的 ecp_keypair 字段）；cipher `aes128-ctr`；mac `hmac-sha2-256`；comp `none`
- **X25519 共享密钥 K 的 mpint**：mbedtls 返回的 z 是整数（内部大端 MPI）。SSH/OpenSSH 约定把 X25519 原始 32 字节输出**当大端字节串**编码 mpint → 用 `mbedtls_mpi_write_binary_le(&zz, zraw, 32)` 取原始 LE 字节，再 `wb_mpint(zraw,32)`（会剥前导零/高位置 1 补 0）。`mbedtls_ecdh_compute_shared` 必须传 rng（`mbedtls_ctr_drbg_random`），传 NULL 会返回 `-0x4F80` BAD_INPUT
- **交换哈希 H** = SHA256( string(V_C)||string(V_S)||string(I_C)||string(I_S)||string(K_S)||string(Q_C)||string(Q_S)||mpint(K) )；K_S blob = string("ecdsa-sha2-nistp256")+string("nistp256")+string(Q 未压缩65B)
- **签名**：ecdsa-sha2-nistp256 对 **SHA256(H)** 做 ECDSA（`mbedtls_ecdsa_sign(grp,&r,&s,&d, sha256(H), 32, rng)`，不是直接签 H）；签名 blob 结构：string("ecdsa-sha2-nistp256") || string( mpint(r) || mpint(s) )（注意内层 string 包装）
- **加密**：SSH 二进制包长度字段 `packet_length` **也被加密**（AES-CTR 从字节 0 开始加密整包，总长按 16 字节对齐；MAC 覆盖明文 seq||packet_length||padding_length||payload||padding）；CTR 每包从块边界重新开始（mbedtls_aes_crypt_ctr nc_off=0 每包调用，丢弃未用 key stream）
- 密钥派生 KDF：`HASH(mpint(K)||H||letter||session_id)`，A/B=IV c2s/s2c，C/D=key c2s/s2c，E/F=MAC key c2s/s2c；发送 NEWKEYS 后激活 tx，收到客户端 NEWKEYS 后激活 rx
- KEXINIT name-list 大小可达 400+ 字节（OpenSSH 列表很长）→ 用指针+长度 `nl_has/nl_first_is` 在原始数据上扫描，不能截断复制到小缓冲区；`conn->i_c` 4096B
- tcp 套接字：SO_RCVTIMEO 200ms、SO_SNDTIMEO 1s、TCP_NODELAY；shell 交互用 select(100ms) + `ssh_recv_packet`；**空闲保活**：交互 shell 中超过 10s 未收到客户端数据则发送 `SSH_MSG_IGNORE('ka')`（`ssh_send_keepalive`），避免路由器/NAT/WiFi 空闲断开；`ssh_recv_packet` 失败时打印 `shell session receive ended rc=...`；Ctrl-D/`exit`/`logout` 置 `exit_requested`，**处理 CHANNEL_DATA 的 for 循环后必须检查 exit_requested 并 break 外层 while**，否则不发送 exit-status/EOF/CLOSE
- 认证：先 SERVICE_REQUEST→SERVICE_ACCEPT "ssh-userauth"；method "none"/其它 → USERAUTH_FAILURE("password")；password 调用 `auth_check(user,pw,&role)`：**用户名必须存在且密码匹配**（用户不存在或密码错都失败）；成功后把 `c->username/c->role` 写入 `shell_ctx_t`（serial ctx 固定 admin/admin）；`ssh_set_password`/`ssh_verify_password`/`ssh_has_custom_password` 现在只是 admin 用户的 auth 包装
- 提示符：\ssh_send_prompt(c, sctx)\ 按 \<username>@esp32s3:<cwd>> \ 动态生成（读取 sctx->cwd，\cd\ 后自动变化）；串口 esp_console prompt 固定 \esp32s3> \n- 会话：主 shell channel id 0；pty-req → 本地回显/行编辑；shell → `shell_exec_line(ctx)`；exec → 执行一次后发 exit-status/EOF/CLOSE 并断连；`ssh_svc_stop` 在 SSH 自身任务内调用时只置 stop 标志不等待（避免自锁死），外部调用等待 `s_running=false`（4s）
- **终端换行 CRLF**：SSH 端 pty 是 raw 模式，命令输出若只有 \\n 不会回到行首（FinalShell 里表现为下一行提示符右移）。SSH 输出路径（\ssh_ctx_write\ / \ssh_extra_write\）统一经 \ssh_convert_crlf\ 把 \\n 转成 \\r\\n（已有 \\r 不重复加）；新增输出回调务必走文本转换
- **交互 shell 期间的附加 channel（FinalShell 服务器监控兼容）**：`ssh_conn_t.extra[4]`（local id=slot+1），shell 循环内处理 `SSH_MSG_CHANNEL_OPEN`（session→OPEN_CONFIRMATION，否则 OPEN_FAILURE）、按 recipient 分发的 WINDOW_ADJUST/EOF/CLOSE/REQUEST；附加 channel 的 `exec` 用 `ssh_extra_ctx_t`（独立 remote_channel/window/maxpacket）+ `ssh_extra_write` 同步执行 `shell_exec_line`，回 exit-status/EOF/CLOSE 后释放槽位；主 channel 的 EOF/CLOSE 行为不变
- 调试：`src/tools/ssh_test.py`（paramiko 全流程）、`src/tools/ssh_exec.py <host> <user> <pass> <cmd>...`、`ssh_reboot.py`；串口侧用 `serial_monitor.py` 抓 `ssh:` 日志
- **多客户端**：`SSH_MAX_CLIENTS 3`，每个连接独立任务 `ssh_client_task`（栈 20KB，`ssh_client_ctx_t` 内含自己 socket/加密上下文/主 channel/附加 channel/SFTP 状态）；握手阶段用全局 `s_kex_lock` 串行（hostkey 持久化/密钥交换不并发），会话阶段并行；`ssh_svc_stop` 关闭所有 client fd；sftp 主通道 `sftp_loop`（`recv` 回调 = 主 channel 数据，`send` = 主 channel 数据），附加通道 SFTP 在交互 shell 循环里用 `sftp_extra_send` 写回对应 recipient
- **SFTP v3 易错点**（`sftp_server.c`）：除 `SSH_FXP_INIT`（无 reqid）与 `VERSION` 外，**所有响应 body 首字段必须是 u32 request-id**——包括 `SSH_FXP_DATA`（`reqid + string(data)`，**绝对没有 handle 字段**！曾多塞 handle 导致 paramiko 每次只能读 4 字节、不断 +4 偏移重发 READ 看似挂起）、`SSH_FXP_NAME`（reqid + count + entries...，虚拟根和真实目录两个分支都要加 reqid）、`SSH_FXP_HANDLE/STATUS/ATTRS`。读写请求 body：`reqid + string(handle) + u64 offset + [len]`；handle 用 4 字节大端 id。测试脚本 `sftp_test.py`（并发 shell+SFTP、100KB 上传/下载校验、rename、rmdir）。Web 文件 API 已在 `web_server.c`（`fs_path_ok` 禁止 `..` 且仅 `/storage` `/apps`；upload 先写再返回 JSON；download 用 chunk 发送带 Content-Disposition）

## 8. WAMR 运行时细节（`components/wasmrt/wasmrt.c`）

- 组件 `espressif/wasm-micro-runtime: "2.4.0~1"`；sdkconfig：`CONFIG_WAMR_ENABLE_INTERP=y` + `CONFIG_WAMR_INTERP_CLASSIC=y`（**经典解释器**；快速解释器对大 WASI 模块报 `fast interpreter offset overflow`），关闭 AOT/LIB_PTHREAD/APP_FRAMEWORK，保留 LIBC_BUILTIN/LIBC_WASI
- 初始化：`RuntimeInitArgs`：`Alloc_With_Allocator` + `os_malloc/os_realloc/os_free`（来自 `bh_platform.h`）；`native_module_name="env"` + `native_symbols`；`wasm_runtime_full_init` 只一次；日志级别 ERROR
- **线程**：应用必须在 `pthread_create` 的线程里跑（pthread_attr_detached + stack 24576）；用 `xTaskCreate` 会因 WAMR/IDF `pthread_self()` 断言 `Failed to find current thread ID!` 崩溃
- 单应用槽：`s_app_running`/`s_running_inst`/`s_current_app`；`run_app()` 校验名字/已安装→pthread 启动 `app_task`；`app_task` 读 manifest→entry→wasm(≤1MB)→`wasm_runtime_load`→（WASI）`wasm_runtime_set_wasi_args`→`wasm_runtime_instantiate(32K stack, 16K heap)`→lookup `app_main`/`_start`/`main`→`create_exec_env`→`call_wasm`→异常检查→清理
- `appd` 服务：`order=50`，`default_enabled=true`；`appd_start()` 先扫 `/apps` 中 `autostart=true && entry!=""` 的第一个应用 `run_app`；`s_appd_running` 标志供 `is_running`（**不要用 s_inited**）
- `app` 命令：`run <name>|stop|list|status`；`stop_app()` 调 `wasm_runtime_terminate(s_running_inst)` 并轮询最多 2s
- host API（native 函数签名首参 `wasm_exec_env_t exec_env`，`NativeSymbol.signature` 不含 exec_env）：
  - `host_log(ptr,len)` `(ii)i`
  - `host_gpio_mode(pin,mode)` `(ii)i`（mode 0 in / 1 out / 2 pullup / 3 pulldown）
  - `host_gpio_set(pin,level)` `(ii)i`，`host_gpio_get(pin)` `(i)i`
  - `host_delay_ms(ms)` `(i)i`（≤60000），`host_uptime_ms()` `()i`
  - `host_http_get(url,url_len,out,out_max)` `(iiii)i`（out_max ≤8192，返回读取字节数或负错误码）
  - `host_kv_set(k,klen,v,vlen)` / `host_kv_get(k,klen,out,out_max)` `(iiii)i`（key `[A-Za-z0-9_-]` ≤40；文件 `/apps/<current_app>/.kv/<key>`）
  - `host_i2c_read(addr,reg,out,len)` / `host_i2c_write(addr,reg,ptr,len)` `(iiii)i`（共享 board 总线，len≤64）
  - `host_mqtt_publish(topic,tlen,data,dlen)` `(iiii)i`（tlen≤100, dlen≤512；成功 0，-1 未配置，-2 未连接/失败 -3）
  - 指针参数用 `(i)` + `wasm_ptr(env,off,len)`（`wasm_runtime_validate_app_addr` + `wasm_runtime_addr_app_to_native`）手工转换
- WASI：`wasm_runtime_set_wasi_args(module, dir_list, 1(host=/apps/<name>), NULL,0, NULL,0, argv=[entry],1)`；WASI stdout printf 会输出到设备 console（ESP_LOG 环缓也能看到）；**ESP-IDF port 下 WASI fopen/预打开不生效**（已尝试 `/::/host`、`/app::/host`、直传 host dir 均失败），WASI 应用存储用 `host_kv_*`
- 编译 WASM（`src/tools/build_wasm.ps1`，ziglang 0.13）：
  - freestanding：`python -m ziglang cc -target wasm32-freestanding -nostdlib -O2 -Wl,--no-entry -Wl,--export=app_main -o out.wasm app.c`（WASM 侧用 `__attribute__((import_module("env"), import_name("host_xxx")))` 声明导入）
  - WASI：`python -m ziglang cc -target wasm32-wasi -O2 -Wl,-z,stack-size=131072 -o out.wasm app.c`（不加 stack-size 默认 16MB 栈→257 页初始内存，8MB PSRAM 装不下）
- 示例：`gpioapp`（freestanding，manifest version 1.1.0：日志/uptime/KV计数/MQTT发布/GPIO18闪烁/GPIO0读取/I2C探测/HTTP GET），`bootlog`（autostart，KV boots 计数），`wasiapp`（707KB WASI 包，`_start`+printf+host_log）

## 9. 其他重要坑点 / 修复记录

- **netmqtt 启动时机**：不能在 lwIP/tcpip 初始化前 `esp_mqtt_client_start`，否则 `tcpip_send_msg_wait_sem (Invalid mbox)` 断言的 boot loop → `netmqtt_init()` 只注册命令+load 配置，`netmqtt_start()` 在 `svc_boot_start()` 之后调用
- **任务栈**：SSH 任务 20480；esp_console REPL task 12288；httpd 16384（OTA/商店 JSON/下载在 httpd/SSH 任务栈上，栈不足会写坏相邻堆块报 tlsf `block must be free`）
- **TweetNaCl** `crypto_sign_open` 需要 m 缓冲区 ≥ `64+len`（见 §5.2 ed25519）
- **espkg 与 BOM**：Windows 编辑器可能给 manifest.json 加 BOM；`espkg.py` pack 自动 strip，`mkrepo.py` 用 utf-8-sig 解码
- **`min_size`/`%lld`**：关闭 NEWLIB nano 格式化，否则 `%lld` 打印成 `ld`
- **USB-Serial/JTAG**：
  - `esptool read_flash` 大块读取会 `Corrupt data` 丢包 → 用 `tools/backup_flash.py`（32KB 分块、esptool stub MD5 校验、失败重连续传）
  - 写 flash 偶尔失败（COMx 忙/丢包）→ 重试；烧录工具偶发 `Cannot configure port` 是复位瞬态，重试即可
  - 串口监控/测试脚本：`serial_monitor.py` 用 dtr=False/rts=False 不复位；`serial_console.py` 打开即复位并发送命令（命令参数要加引号，如 `"svc list"`，PowerShell 不加引号会拆成两个参数）
- **web `/api/status`** 的 `services` 依赖 `svc.c` 的 `is_running`；`ota` 字段来自 `esp_ota_get_running_partition()`
- **OTA**：`esp_ota_get_next_update_partition(NULL)` 在 OTA 完成但未重启时可能仍返回刚写入的 boot 分区（IDF 语义按 running 分区算），重启后即正常（running=ota_1 → next=ota_0）
- **`store/keys/ed25519.key` 是演示私钥**（32 字节 hex seed），生产请替换；设备上 `pkg key set <64hex pubkey>` 对应公钥
- **串口/SSH 命令测试**：`python src/tools/ssh_exec.py 192.168.1.50 admin esp32s3 "svc list" "app list"`（每条命令新建连接；exec 单会话执行完即关连接）。`ssh_test.py` 还测交互 shell + Ctrl-D + exit-status
- **设备重启后**约 9–14s SSH 才可用（WiFi 重连/DHCP）；重启用 `tools/ssh_reboot.py` 或串口 `reboot`
- **商店页/API 中文**：终端 GBK 显示乱码属正常，JSON 本身是 UTF-8；`espman_gui.ps1` 必须保留 UTF-8 BOM

## 10. 测试/回归流程（改代码后）

1. 构建：`. .\src\tools\idf.ps1; idf.py -C src\firmware build`（确认 `Project build complete` 与 app size）
2. 烧录：`idf.py -C src\firmware -p COMx -b 460800 flash`（或 `flash/flash.ps1`；注意先停止任何占用 COMx 的 serial_monitor）
3. 等 ~11s，SSH 冒烟：
   `python src\tools\ssh_exec.py 192.168.1.50 admin esp32s3 "version" "svc list" "free" "df" "app status" "ota status"`
4. SSH 协议回归：`ssh_test.py 192.168.1.50 admin esp32s3 "SHA256:device-host-key-fingerprint"`（handshake/指纹/exec/交互 shell/exit 0）
5. 商店回归：确保 `serve_store.ps1`（8090）在跑；`pkg update; pkg install gpioapp; app run gpioapp`（串口 monitor 看 `wasmapp:` 日志 + broker 收到 `esp32s3/gpioapp`）
6. MQTT 回归：起 `mqtt_test_broker.py 1883 backups/mqtt_broker.log`；设备 `mqtt status` 应 connected；`mqtt pub test/hello hi`
7. autostart 回归：`ssh_reboot.py` 后查 `cat /apps/bootlog/.kv/boots` 递增 + dmesg 有 `wasmrt: autostart: started app 'bootlog'`
8. OTA 回归：`Copy-Item build app → store\fw\esp32s3-platform.bin`；`espman.py --host 192.168.1.50 ota http://192.168.1.10:8090/fw/esp32s3-platform.bin`；`ota status` 应 running=旧、boot=另一个；`reboot` 后 `/api/status` 的 `ota` 切换且 uptime 重置

## 11. 当前状态与后续方向

- 已完成并实测：Phase 0（备份/环境）、1（串口 CLI/服务/WiFi/网页/LittleFS/SNTP/GPIO/I2C/NVS）、2（SSH-2）、3 核心（WAMR+host API+autostart+MQTT）、4（`.espkg`+Ed25519+商店+网页商店）、5 部分（espman CLI/GUI、OTA、dmesg、MQTT 测试 broker）
- 最新完成：SSH 多客户端并发（3）、附加 exec 通道、CRLF/动态 prompt、`cd/pwd/ls`；**SFTP v3 子系统**（WinSCP/FileZilla/sftp/paramiko 上传下载，实测 100KB 校验/rename/rmdir 通过）；**网页文件管理 `/files` + `/api/fs/*`**；`espman.py ls/get/put/mkdir/rm`
- **FinalShell 4.6.5 文件面板兼容**：实测 FinalShell 4.6.5 不用 SFTP，而是同连接额外 exec 通道执行 `ls --color=never -l --full-time -a ` 并解析 GNU `ls -l --full-time` 文本（另有监控脚本 `ps -HewO lstart ex;echo finalshell_separator;...`，用 `;` 串联多条命令）。固件需保持：①`ls` 支持 `--full-time/--color=never/--all/-l/-a` 等并输出 `total N` + `.`/`..` + `权限 链接数 用户 组 大小 yyyy-MM-dd HH:mm:ss.nnnnnnnnn +0800 名称`（单空格、LF 行尾）；②exec 输出必须用 `ssh_extra_write_raw`/`ssh_ctx_write_raw`（**不要 CRLF 转换**，FinalShell 按 Linux exec 的 `\n` 解析；交互 shell 才用 CRLF）；③`shell_exec_line` 支持 `;` 命令链（引号内不拆），`SHELL_LINE_MAX=1024`；④exec `cmdbuf` ≥1024（FinalShell 监控命令 434+ 字节）；⑤提供 `uname`（-s/-n/-r/-v/-m/-p/-o/-a）、`ip addr`、`cat /etc/passwd` 虚拟文件，否则监控/解析脚本可能出错。排查时在 `ssh_server.c` 的 conn/shell 循环打印 msg 类型、channel request 和 exec 命令原文到 dmesg 最有效（调试后已清理日志）。
- 曾踩坑：FinalShell 解析空/错输出会在客户端抛 `NullPointerException: Cannot invoke "String.equals(Object)" because "<parameter1>" is null`（不是设备崩溃）。
- **FinalShell 左侧系统信息面板数据来源**：`ty_0` 通过 exec 每秒发 `export LANG="en_US";export LANGUAGE="en_US";export LC_ALL="en_US";free;echo finalshell_separator;uptime;echo finalshell_separator;cat /proc/net/dev;echo finalshell_separator;df;echo finalshell_separator;sleep 1;...`（两轮采样）；`运行/负载` 来自 uptime、`内存/交换` 来自 free、磁盘来自 df、网络来自 /proc/net/dev。**CPU 百分比**来自 `CB` 监控线程：它往主交互 shell 注入 `set +o history;` 和 `export LANG="en_US";...;top`，然后由终端屏幕缓冲抓 `%Cpu(s): ... id,` 的空闲率并写回 `Ty.KV`（`KV.g(float)`/`KV.x(float)`）。因此固件必须有标准 `top` 命令输出（`%Cpu(s)` 行含 ` id,`、`KiB Mem`/`KiB Swap` 行、进程表 PID/USER/RES/%CPU/%MEM/COMMAND），且主交互 shell 支持 `export`（no-op）、`sleep`、`;` 命令链和足够长的行缓冲（CB 命令 244~256 字节）。曾因没有 `top` 导致 CPU 永远 0%，其余内存/负载正常；修好 ps 输出对齐（W_ 解析器按 trim 后第 53 列截 COMMAND，任务名短会 StringIndexOutOfBounds）后整个面板才开始刷新。命令：`top`/`free`/`uptime`/`uname`/`ip`/`getconf`/`ss`/`netstat`/`export`/`sleep` + 虚拟 `/proc/stat` `/proc/meminfo` `/proc/cpuinfo` `/proc/net/dev` `/proc/net/tcp` `/etc/passwd` `/etc/issue` `/etc/os-release`。
- 未完成/可选：WASI 文件系统预打开替代方案；更多示例 app（WASM Web 面板/MQTT 桥/定时任务）；WASM 应用并发与资源配额；商店页展示运行状态；GUI 打包 exe；OTA 版本号对比与回滚；SSH 防爆破/HTTPS/索引签名；Web 文件接口/API 目前无认证（仅限局域网，按需加 HTTP 认证）
- 注意：`backups/README.md` 记录了原小智 Flash 的恢复命令（`esptool write_flash 0x0 backups\local_backup.bin`）

### Ubuntu-like shell (P0/P1/P2)
- Parser (`components/shell/shell.c`): supports `;`, `&&`, `||`, pipes `|`, redirection `> >> <`, `$VAR`/`${VAR}` expansion, tilde `~`, `*`/`?` globbing (virtual `/`, `/etc`, `/proc`, `/dev` included), per-session `export` env (USER/HOME/PWD/LANG/PATH/SHELL/TERM defaults), lock-free `sleep`/`time` so FinalShell polling is not blocked.
- SSH interactive (`components/ssh/ssh_server.c`): history (persisted `/storage/.bash_history`), Up/Down, Left/Right, Home/End, Delete, Ctrl-A/E/U/K/W/L, Ctrl-C/D, Tab completion for commands + paths (virtual dirs too). Prompt `user@esp32s3:cwd#` for admin, `$` for normal user. sshcli task stack increased to 32768 to survive deep shell/command call chains.
- Added commands (`main/commands.c`): `cp [-r]`, `touch`, `stat`, `du [-sh]`, `find [path] [-name pat] [-type f|d]`, `tree`, `basename`, `dirname`, `realpath`, `grep`, `head`, `tail`, `wc`, `sort`, `uniq`, `cut`, `less/more`, `date`, `whoami`, `id`, `hostname`, `env`, `unset`, `which/type`, `nslookup/dig`, `wget/curl`, `service/systemctl`, `poweroff/shutdown`, `ifconfig`, `journalctl`, `pstree`; enhanced `rm -rf <multiple>`, `mkdir -p`, `cat -n` (stdin/pipes + virtual files), `ls -h/-R/-t/-S/-r` (virtual `/`, `/etc`, `/proc`, `/dev`), `df -h`, `echo -n/-e`, `time <cmd>`, `cd` (HOME, `cd -`, OLDPWD), and `--help` for every command.
- Virtual layout: `/` (shell ls) shows apps/storage/etc/home/proc/dev/tmp; `/tmp`→`/storage/tmp`, `/home/<user>`→`/storage/home/<user>`, `/root`→`/storage/home/admin`; `/etc/{passwd,group,hostname,hosts,os-release,issue,motd,...}`, `/proc/{stat,meminfo,cpuinfo,loadavg,uptime,version,mounts,net/*}`, `/dev/{null,zero,urandom}`. Boot creates `/storage/tmp`, `/storage/home`, `/storage/home/admin`.
- Recursive helpers (`find/du/tree/copy/remove`) must read child names and `closedir()` before recursing; holding nested LittleFS DIR handles caused hangs/stack overflow. `test_shell.py` covers core shell behavior.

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
