# ESP32-S3 SSH 与应用商店开发

- 记录日期：2026-12-28
- 工作目录：`C:\Users\<user>\Desktop\data`（当前为空，将作为工程目录）
- 关联文档：`ESP32-S3-串口CLI-Shell开发.md`（串口 CLI shell，命令表与 SSH 共用）

---

## 1. 目标需求（用户愿景）

把这块 ESP32-S3 做成一个“像 Linux 一样用”的嵌入式设备平台：

1. **轻量 SSH 服务端**：OpenSSH/PuTTY 可连，密码登录，能敲命令（不是 Linux，单固件内任务 shell）
2. **服务管理**：`svc list/start/stop/restart/status/enable`（启停固件内服务/任务）
3. **包管理 / 应用商店**：`pkg update/list/search/info/install/remove/upgrade`，可查看、下载、安装、卸载“小软件”
4. **小软件（App）**：manifest + 代码/资源打包为 `.espkg`；可声明权限（GPIO/网络等）、开机自启、依赖；SHA-256 + 可选 Ed25519 签名
5. **Windows 侧生态**：管理端（浏览商店/推送安装包/日志/OTA/启停服务）+ SDK/打包工具 + 示例小软件
6. **其他**：串口 shell 与 SSH shell 共用命令表；OTA；WiFi AP 配网 + STA；后续考虑把小智合并成内置服务

---

## 2. 设备概览（详见串口文档）

- 芯片：ESP32-S3（rev v0.2，240MHz），8MB Octal PSRAM，Flash 预计 16MB（待 esptool 确认）
- USB：原生 USB Serial/JTAG = **COMx**（VID `303A:1001`），MAC `aa:bb:cc:dd:ee:ff`；CH340 在 COM8（拒绝访问）
- 当前固件：`xiaozhi-esp32` 1.9.2（ESP-IDF v5.5，板型 `bread-compact-wifi`，UUID `50ad7604-72a2-4551-b1b9-cba42da5688b`）；无 WiFi 配置 → AP `Xiaozhi-EA7D` / `192.168.4.1` 配网页
- 当前固件**无 SSH、无交互 shell**；OLED 有 I2C NACK 错误（0x3C/接线待查）
- 刷机覆盖小智 → 必须先备份整片 Flash + NVS

---

## 3. 本机环境

- development environment；工作目录为空
- 已装：git、cmake/ninja（w64devkit）
- 未装：esptool、ESP-IDF、PlatformIO、arduino-cli；`python` 为 WindowsApps 空壳
- C 盘剩余约 12.6GB；github.com / dl.espressif.com 可访问

---

## 4. 架构与选型（待确认）

- 系统底座：ESP-IDF（FreeRTOS + lwIP + mbedTLS），不尝试 Linux
- **SSH**：
  - 自写“最小 SSH-2 服务端”（推荐）：版本交换、KEXINIT、`curve25519-sha256`、ECDSA P-256 host key、`aes128-ctr` + `hmac-sha2-256`、密码认证、单 session（pty-req + shell/exec、窗口调整、exit-status）
  - 不做：sftp/scp、端口转发、多会话、X11
  - host key 首次生成存 NVS，指纹打印到串口供核对
  - 备选：移植 wolfSSH + wolfSSL（体积大、GPLv3、FreeRTOS/lwIP 需适配）
  - 不可行：OpenSSH/Dropbear（依赖 fork/进程模型等）
- **小应用运行时（三选一或组合，需确认）**：
  1. **WASM（推荐）**：WAMR / esp-wasmachine，`wasm32` 应用（C/Rust 写），host API 暴露 GPIO/WiFi/HTTP/MQTT/KV/日志；可沙箱、限内存/时间、崩溃不拖死系统；需验证 S3 上表现
  2. **Lua 脚本**：最简单，适合规则/传感器/转发类；慢、能力弱
  3. **原生 ELF（实验级）**：ESP-IDF `esp_elf` 加载器；共享地址空间、无隔离、符号表受限、崩了整机重启；只适合可信高性能 app
- **服务管理器**：统一 `init/start/stop/status` 接口；FreeRTOS 任务 + 事件组；开机自启存 NVS；`ssh` 自身不随意外层可停（或带确认/超时恢复）
- **存储分区**：NVS + OTA + apps LittleFS 分区（16MB 下建议 app 分区 4~6MB，待确认 Flash 实际大小后定分区表）
- **商店仓库**：静态 `index.json` + `.espkg` 文件，放本机/NAS HTTP 或公网静态托管
- **Windows 端**：Tauri/Electron/Python GUI + CLI，走设备 REST API 或 SSH
- 兼容说明：Windows `.exe` 不能跑；只能做“功能等价”的小应用

---

## 5. 待用户确认（开工前先问）

1. 应用运行时选型：**WASM / Lua / 原生 ELF / 组合**？
2. 管理入口优先级：**SSH CLI / 设备网页商城 / Windows GUI**？
3. 商店仓库放哪：本机/NAS 局域网 Web，还是公网静态？要不要签名体系？
4. 小智固件：**完全替换**还是以后合并成内置服务？（刷机前先备份）
5. 主要想装哪类小软件（传感器/下载/网页/文件/MQTT/其他）→ 决定 host API 范围
6. 是否同意安装 ESP-IDF（约 2GB）并先备份整片 Flash + NVS

---

## 6. 分阶段计划

- **Phase 0 环境与备份**
  - 安装 ESP-IDF（或先装 esptool）；确认 Flash 大小/分区/引脚
  - `esptool read_flash` 备份整片 Flash（含 NVS）
  - 核对 `bread-compact-wifi` 板级定义（GitHub `78/xiaozhi-esp32`）
- **Phase 1 基线固件 + 串口 CLI**（详见串口文档）
  - WiFi STA + AP 配网、NVS 配置、`esp_console` 串口 shell、LittleFS、服务管理器、OTA、日志、时间同步
- **Phase 2 SSH**
  - 传输层：版本交换 → KEXINIT → curve25519 → host key → aes-ctr/hmac → NEWKEYS
  - 认证（password）→ session 通道 → shell 循环接命令表；用 OpenSSH/PuTTY 逐阶段实测
  - 持久化 host key/指纹打印；防爆破、仅局域网/VPN
- **Phase 3 应用运行时**
  - 跑通 WASM 或 Lua 最小示例，定 host API 与 SDK
- **Phase 4 包管理与商店**
  - `.espkg` 格式、manifest/权限/校验、`pkg` 命令、apps 分区、静态仓库索引、设备 Web 商城
- **Phase 5 Windows 侧**
  - 管理端 GUI/CLI、打包工具、示例 app（GPIO 控制、Web 面板、MQTT 桥等）
- **Phase 6 可选**
  - 原生 ELF 插件、定时任务/事件总线/日志系统、小智合并、蓝牙相关

---

## 7. 限制与风险

- 无 MMU：不能跑 Linux/容器/任意 ELF 动态链接；没有进程/用户隔离
- WASM/Lua 相对安全；原生 ELF 模块崩溃会拖死整机
- 资源有限：Flash 约 16MB（待确认）、PSRAM 8MB 需同时供 SSH/WASM/网络缓冲/UI；并发 app 数量少
- 安全：SSH 只建议局域网/VPN；密码/签名/权限模型要做；指纹需人工核对
- 刷机会覆盖当前小智固件 → 必须先备份 Flash/NVS
- 主要技术风险点：mbedTLS X25519/ECDSA API 细节、SSH 包状态机、WAMR 在 S3 上实测、LittleFS 分区空间与 OTA 兼容
- 当前固件（小智）无 SSH/无交互 shell 是既定事实，不要期望在现有固件上“直接开服务”
