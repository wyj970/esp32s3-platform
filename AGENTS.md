# AGENTS.md — 开发者 / AI 协作技术手册

## 0. 项目概览

ESP32-S3（16MB Flash / 8MB Octal PSRAM，`bread-compact-wifi`）上的轻量 Linux 风格固件平台：
ESP-IDF v5.5.x + SSH-2 服务端 + SFTP v3 + Shell + 服务管理 + WiFi 配网 + LittleFS + OTA +
WAMR WASM 运行时 + MQTT 桥 + `.espkg` Ed25519 签名包管理 + 静态应用商店 + Web 硬件/文件/商店页面。

文档中不包含任何真实网络、设备、账号或本地机器路径；配置示例请按实际环境替换。

## 1. 目录

```text
src/firmware/                 ESP-IDF 工程
  main/                       commands.c / main.c / board 配置
  components/
    shell/                    命令表、解析器（; && || | > >> < $VAR ~ glob）、环境、补全辅助
    ssh/                      SSH-2、pty shell、exec、SFTP v3、多客户端
    web/                      Web 页面与 REST/WebSocket API
    netcfg/ wifi_manager/     STA/AP 配网
    appstore/ ed25519/        .espkg 安装/验签/仓库
    wasmrt/                   WAMR 运行时 + host API + appd
    netmqtt/ svc/ board/ logring/ otamgr/
  managed_components/         由 ESP-IDF 组件管理器拉取的 WAMR / LittleFS（保留许可证）
src/apps_src/                 示例 WASM 应用源码
src/tools/                    espkg.py mkrepo.py build_wasm.ps1 espman.py 测试/调试脚本
store/                        index.json（二进制包由 Releases 或本地构建提供）
flash/                        可选烧录脚本（镜像由 Releases 或构建生成）
docs/                         flash.md / ssh.md / design/
```

## 2. 环境与构建

- 需要 ESP-IDF **v5.5.x**；按官方方式加载环境（Windows `export.ps1`，Linux/macOS `export.sh`）。
- `src/tools/idf.ps1` 是可选 PowerShell 包装：需预先设置 `IDF_PATH`，然后 `. .\src\tools\idf.ps1`。
- Python 3.11+，安装 `esptool`、`paramiko`、`cryptography`；WASM 构建需要 `ziglang==0.13.0.post1`。
- 构建：`idf.py -C src/firmware build`
- 烧录：`idf.py -C src/firmware -p <PORT> -b 460800 flash`
- 串口监视：`idf.py -C src/firmware -p <PORT> monitor`
- 编译产物不提交 Git：`flash/*.bin`、`store/fw/*.bin`、`store/packages/*.espkg` 已忽略，发布走 GitHub Releases。

## 3. 固件要点

- 分区表：NVS / otadata / phy_init / ota_0 / ota_1 / storage(LittleFS 1MB) / apps(LittleFS 7MB)；运行分区可用 `ota status` 查看。
- Shell 解析器支持 `;`、`&&`、`||`、`|`、`>`、`>>`、`<`、`$VAR`、`~`、`*`/`?` glob、每会话 `export` 环境；`sleep`/`time` 不占全局命令锁。
- `SHELL_LINE_MAX=1024`；SSH client 任务栈 32768，避免深递归/管道调用栈溢出。
- 虚拟路径：shell 根目录显示 `apps storage etc home proc dev tmp`；`/tmp`→`/storage/tmp`，`/home/u`→`/storage/home/u`，`/root`→`/storage/home/admin`；`/etc` `/proc` `/dev` 为虚拟文件。
- 递归目录工具（find/du/tree/copy/remove）必须先读取子项并 `closedir()` 再递归，避免嵌套 LittleFS 目录句柄问题。
- SSH 交互 shell：历史持久化 `/storage/.bash_history`、方向键/Home/End/Delete、Ctrl-A/E/U/K/W/L/C/D、Tab 补全；exec 输出纯 LF，pty 输出 CRLF。
- FinalShell 兼容：GNU `ls --full-time` 输出格式（含 `total`、`.`/`..`、`+0800`）、`ps -HewO lstart ex` 对齐、`uname`/`ip addr`/`/etc/passwd`/`top`/`free`/`mounts` 等虚拟命令需保持。
- OTA：`otamgr_update_from_url` 写下一 OTA 分区，完成后 `reboot` 生效。

## 4. Web 与 API

- 页面：`/` 首页（WiFi/状态/快捷入口）、`/store`（合并列表+筛选）、`/files`（文件管理）、`/hardware`（硬件信息/CPU/内存/实际排针/GPIO）。
- REST：`/api/status`、`/api/wifi`、`/api/store`、`/api/pkg/update|install|remove`、`/api/ota?url=`、`/api/fs/list|download|upload|mkdir|remove`、`/api/hw`、`/api/gpio?pin=&level=|mode=in`。
- 实时推送：`CONFIG_HTTPD_WS_SUPPORT=y`，`/ws/gpio` 在握手后客户端发送 `hello` 注册，后台任务每 20ms 扫描可操作引脚并广播 `{"type":"gpio","levels":{...}}`。
- 页面引脚操作只允许安全集合：输出 GPIO18/48 + 通用 GPIO `1,2,8,9,10,11,12,13,14,17,21,38`；输入只读 0/39/40/47；其余占用/保留引脚拒绝。
- 读取引脚电平：输出引脚读硬件输出使能位与输出寄存器（即使程序只用 `GPIO_MODE_OUTPUT` 也能读到）；输入引脚读输入寄存器。通用 GPIO 未设为输出时配置输入+内部下拉，防止浮空串扰。
- 硬件页按开发板实际排针顺序（左 22 / 右 22）布局，修改引脚表时保持 `pos/side/gpio/num/name/desc/kind` 字段。

## 5. WASM / 应用商店

- WAMR 2.4.0 经典解释器；应用在 pthread 中运行；单应用槽；`appd` 启动 autostart 应用。
- host API：`host_log/gpio_mode/gpio_set/gpio_get/delay_ms/uptime_ms/http_get/kv_set/kv_get/i2c_read/i2c_write/mqtt_publish`；GPIO 输出使用 `GPIO_MODE_INPUT_OUTPUT` 以支持页面读取实际输出。
- `.espkg`：`ESPK` header + manifest + payload + Ed25519 签名；安装需校验 index SHA256、payload SHA256、签名（公钥在 NVS `pkg/pubkey`）；临时文件 `/apps/.pkg.tmp`。
- 打包/索引：`python src/tools/espkg.py pack <src> <out.espkg> --key <keyfile>`；`python src/tools/mkrepo.py store`。
- 仓库不包含签名私钥；`store/keys/` 已忽略。生产请 `espkg.py keygen` 生成新密钥。

## 6. 测试与回归

```bash
python -m py_compile src/tools/*.py
python src/tools/test_shell.py <device-ip>
python src/tools/ssh_test.py <device-ip> admin <password>
python src/tools/sftp_test.py <device-ip> admin <password>
```

手工重点：
- 启动后 SSH/Web 可用，`version`/`svc list`/`ota status` 正常
- Shell 管道/重定向/glob/历史/Tab 补全正常；FinalShell 文件面板与监控面板不受影响
- `/hardware` 引脚电平按钮与 `/ws/gpio` 推送正常；GPIO 操作后恢复低电平
- 商店安装/卸载应用、OTA 写入与重启、autostart 功能正常

## 7. 注意点

- 安全：默认账号 `admin`/`esp32s3` 必须修改；Web 无认证，仅限受信局域网；不要提交真实备份、密钥、WiFi 凭据或设备数据。
- 第三方库（`managed_components/`）保留其许可证；项目整体采用 MIT（见 `LICENSE`）。
- `.gitignore` 忽略构建目录、本地备份 `backups/`、签名密钥 `store/keys/`、日志和发布用二进制。
- 文档中 IP/SSID/MAC/密文/端口均为示例占位，避免写入个人环境信息。
