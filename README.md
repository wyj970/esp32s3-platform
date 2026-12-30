# ESP32-S3 Platform

把 ESP32-S3（16MB Flash / 8MB Octal PSRAM，`bread-compact-wifi` 板型）做成“像 Linux 一样用”的嵌入式设备平台：

- 串口 / **SSH-2** 交互式 shell（自写 SSH 服务端，支持多客户端）
- **SFTP v3** 子系统 + Web 文件管理 + CLI 文件工具
- **应用商店**：`.espkg` 包格式、Ed25519 签名校验、安装/卸载/升级
- **WAMR WASM 运行时**：示例应用、host API（GPIO/I2C/MQTT/HTTP/KV）、WASI 支持
- WiFi STA/AP 配网、LittleFS、OTA、MQTT 桥、服务管理、日志环、NVS
- Web 控制台：设备首页、应用商店、文件管理、硬件信息/实际引脚图/实时 GPIO 控制
- Windows 管理工具（CLI + WinForms）与打包/烧录/测试脚本

> 预编译固件与示例应用包发布在 [GitHub Releases](https://github.com/wyj970/esp32s3-platform/releases)。仓库只保留源码与资源，不提交编译产物。

## 硬件目标

| 项目 | 配置 |
|---|---|
| SoC | ESP32-S3，2 核 240MHz，16MB Flash，8MB Octal PSRAM |
| 板型 | `bread-compact-wifi` |
| 串口 | 原生 USB-Serial/JTAG，115200 8N1（端口按系统实际识别，如 `COMx` / `/dev/ttyACMx`） |
| 音频 | I2S MIC WS=4 SCK=5 DIN=6；SPK DOUT=7 BCLK=15 LRCK=16 |
| I2C | SDA=41 SCL=42（OLED 0x3C 预留） |
| 其他 | LED=48，LAMP=18，BOOT=0，TOUCH=47，VOL+=40，VOL-=39 |

### 实际排针顺序（`/hardware` 页面同款逻辑）

- 左侧（上到下 22 针）：`3V3, 3V3, RST, 4, 5, 6, 7, 15, 16, 17, 18, 8, 3, 46, 9, 10, 11, 12, 13, 14, 5V, GND`
- 右侧（上到下 22 针）：`GND, TX, RX, 1, 2, 42, 41, 40, 39, 38, 37, 36, 35, 0, 45, 48, 47, 21, 20, 19, GND, GND`

## 目录结构

```text
README.md / AGENTS.md / LICENSE / SECURITY.md / THIRD_PARTY_NOTICES.md
flash/                 可选烧录脚本（镜像由 Releases 或源码构建提供）
docs/                  烧录、SSH、设计说明
store/                 index.json + 打包/发布脚本生成的应用包目录
src/firmware/          ESP-IDF 工程（main/components/managed_components）
src/apps_src/          示例 WASM 应用（gpioapp/bootlog/wasiapp/webpanel）
src/tools/             构建、打包、管理端、测试、串口/烧录工具
```

## 环境要求

- ESP-IDF **v5.5.x**（按官方文档安装并在终端加载环境）
- Python **3.11+**，安装 `esptool`、`paramiko`、`cryptography`；编译 WASM 还需 `ziglang==0.13.0.post1`
- Windows 可选 PowerShell 工具；Linux/macOS 可直接使用 `idf.py` / `python`
- 无需安装本仓库以外的私有工具；`src/tools/idf.ps1` 只是可选的 ESP-IDF 环境加载包装

## 构建与烧录

```bash
# 进入已加载 ESP-IDF 环境的终端（Windows: $IDF_PATH\export.ps1；Linux/macOS: $IDF_PATH/export.sh）
idf.py -C src/firmware build
idf.py -C src/firmware -p <PORT> -b 460800 flash
idf.py -C src/firmware -p <PORT> monitor
```

`src/tools/idf.ps1` 是可选的 PowerShell 包装：设置好 `IDF_PATH` 后执行 `. .\src\tools\idf.ps1` 即可加载环境。

烧录文件生成在 `src/firmware/build/`；合并镜像可用：

```bash
python -m esptool --chip esp32s3 merge_bin -o flash/merged-firmware.bin \
  --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0 flash/bootloader.bin 0x8000 flash/partition-table.bin \
  0xf000 flash/ota_data_initial.bin 0x20000 flash/esp32s3-platform.bin
```

Windows 用户可使用 `flash/flash.ps1 -Port COMx`（但需先把镜像放到 `flash/`；开源仓库不包含 `.bin`）。

## 设备启动后

- 串口 115200 8N1 进入控制台；或 `ssh admin@<device-ip>`（默认密码 `esp32s3`，请及时修改）
- Web 首页：`http://<device-ip>/`
  - `/store` 应用商店
  - `/files` 网页文件管理（`/storage`、`/apps`）
  - `/hardware` 硬件信息、CPU/内存占用、实际排针图、GPIO 实时电平与推送
- 商店仓库地址在 NVS `pkg/repo` 配置（本地可用 `python -m http.server 8090 --directory store` 托管 `store/`，设备执行 `pkg repo http://<host-ip>:8090`）
- 应用管理：`pkg update|list|search|info|install|remove|upgrade|repo|key`、`app run|stop|list|status`

## 文档

- [docs/flash.md](docs/flash.md)：构建、烧录、OTA 与常见问题
- [docs/ssh.md](docs/ssh.md)：SSH/SFTP 连接、Shell 命令参考与安全说明
- [AGENTS.md](AGENTS.md)：开发者/AI 协作技术手册（架构与实现注意点）
- [SECURITY.md](SECURITY.md)：安全策略与漏洞报告
- [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)：第三方组件许可

## 测试

```bash
python src/tools/test_shell.py <device-ip>
python src/tools/ssh_test.py <device-ip> admin <password>
python src/tools/sftp_test.py <device-ip> admin <password>
python -m py_compile src/tools/*.py
```

Web/API 回归可检查：`/api/status`、`/api/store`、`/api/hw`、`/ws/gpio` 以及 `/api/gpio?pin=18&level=1`（测试后请恢复低电平）。

## 安全提示

- 默认 SSH 账号 `admin` / 密码 `esp32s3`，首次使用后执行 `passwd <新密码>`。
- Web `/store`、`/files`、`/hardware`、`/api/*`、`/ws/gpio` 默认无认证，只应部署在受信任局域网。
- 示例应用签名密钥不随仓库发布；生产请 `python src/tools/espkg.py keygen <keyfile>` 重新生成，并用 `pkg key set <64hex pubkey>` 更新设备公钥。
- 详细内容见 [SECURITY.md](SECURITY.md)。

## 许可证

本项目源码采用 [MIT License](LICENSE)。第三方组件（ESP-IDF、WAMR、LittleFS、TweetNaCl 等）遵循各自许可证，见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
