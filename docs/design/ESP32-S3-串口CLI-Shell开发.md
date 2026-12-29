# ESP32-S3 串口 CLI Shell 开发

- 记录日期：2026-12-28
- 工作目录：`C:\Users\<user>\Desktop\data`（当前为空，将作为工程目录）
- 关联文档：`ESP32-S3-SSH与应用商店开发.md`（SSH、服务管理、应用商店、Windows 端）

---

## 1. 目标

- 在串口（COMx / USB-Serial-JTAG，115200 8N1）上提供交互式命令行，像本地控制台一样敲命令控制板子
- **串口 shell 与 SSH shell 共用同一套命令表/命令分发器**
- 用来替代当前“只能看日志”的串口状态，作为开发调试和本地管理入口

---

## 2. 设备与串口现状（实测）

- 芯片：ESP32-S3（chip rev v0.2，Xtensa LX7，240MHz）
- 内存：8MB Octal PSRAM（80MHz 实测可用）；内部 SRAM 512KB
- Flash：Boya（SPI QIO），容量待用 esptool 确认（预计 16MB）
- USB 连接：
  - 原生 USB Serial/JTAG：`VID 303A&PID 1001`，占用 **COMx**，串口参数 115200 8N1
  - 设备 MAC：`aa:bb:cc:dd:ee:ff`
  - 另有一个 CH340 在 **COM8**，打开报“拒绝访问”（可能被占用/另有一块板，待查）
  - 注意：打开 COMx 会触发芯片复位（每次打开会看到 boot 日志）
- 当前固件（小智，会占着 Flash，刷自制固件前必须备份）：
  - `xiaozhi-esp32` 版本 **1.9.2**，ESP-IDF **v5.5**，编译 2025-09-16
  - 板型 `bread-compact-wifi`（CompactWifiBoard），UUID `50ad7604-72a2-4551-b1b9-cba42da5688b`
  - 无 WiFi 配置时自开 AP **Xiaozhi-EA7D** / `192.168.4.1`（配网页，不是控制台）
  - MCP 工具：`self.lamp.get_state / turn_on / turn_off`
  - 空闲 SRAM 约 178KB
- 已知问题：SSD1306 OLED 初始化失败，I2C NACK（`panel_ssd1306_init ... SSD1306_CMD_SET_MULTIPLEX failed`）→ 屏幕没接/接线松/地址不对（常见 0x3C）
- **已实测**：往 COMx 发送 `help` → 写入超时、无回复；当前固件只输出日志、不读输入，**没有交互 shell**

---

## 3. 本机环境

- development environment
- 已装：git（`D:\Program Files\Git\cmd\git.exe`）、cmake/ninja（w64devkit）
- 未装：esptool、ESP-IDF、PlatformIO、arduino-cli
- `python` 是 WindowsApps 空壳（执行无输出），不可直接用；装 ESP-IDF 时会自带 Python
- C 盘剩余约 12.6GB；github.com / dl.espressif.com 可访问
- 已有调试脚本：`C:\Users\<user>\AppData\Local\Temp\dev\serial_probe.ps1`（带超时的串口探测）

---

## 4. 设计

- 组件：ESP-IDF `esp_console`（内含 linenoise：行编辑、历史、Tab 补全）
- 通道：绑定 USB-Serial/JTAG（或 UART0）；串口与 SSH 各自输入，最终都调用同一个命令分发器（dispatcher）
- 命令注册：`esp_console_cmd_register(&(esp_console_cmd_t){ .command=..., .help=..., .hint=..., .func=... })`
- 命令原型统一 `int cmd_xxx(int argc, char **argv)`，返回 0 成功、非 0 失败，同一份命令同时给串口和 SSH 用
- 建议首批命令：
  - 系统：`help`、`version`、`free`、`ps`、`reboot`、`uptime`、`loglevel <n>`
  - 网络：`wifi status|scan|connect <ssid> <pass>|disconnect|ap <ssid>`、`ping <ip>`
  - 硬件：`gpio get|set|mode <pin> [in|out|pullup|pulldown]`、`i2c scan|read|write <addr> <reg> [len]`
  - 存储/升级：`ls`、`cat`、`rm`、`df`、`ota <url>`、`nvs get|set`
  - 服务/包（配合另一文档实现）：`svc list|start|stop|restart|status`、`pkg update|list|search|install|remove|upgrade`
  - 调试：`i2c scan` 用来排查当前 OLED NACK
- 鉴权：串口属本地物理访问，默认免密（可选加锁屏）；SSH 必须密码
- 日志干扰：串口和日志共用通道时日志可能打断输入显示 → 日志级别可调/可临时静音，交互时暂停日志刷新
- 区分其它串口能力（不是 shell）：
  - ROM bootloader / esptool：读写擦 Flash、查芯片、烧固件
  - USB JTAG（OpenOCD + GDB）：暂停/断点/看内存与 FreeRTOS 任务

---

## 5. 实施步骤

- **Phase 0 环境与备份**
  - 安装 ESP-IDF（约 2GB）或先装 esptool；确认 Flash 大小/分区/引脚
  - `esptool read_flash` 备份整片 Flash（含 NVS）
  - 核对 `bread-compact-wifi` 板级定义（GitHub `78/xiaozhi-esp32`）
- **Phase 1 串口 CLI 最小可用**
  - ESP-IDF 工程：串口 console（esp_console）+ 基础命令（help/version/free/ps/reboot）
  - 接上 WiFi/NVS/GPIO/I2C 等命令
- **Phase 2 命令与服务**
  - 命令表接口化（供 SSH 复用）
  - 加 `svc`、`pkg` 命令（与另一文档的 SSH/包管理对接）
- **Phase 3 可选**
  - 远程终端（TCP/WebSocket）；真正 SSH 见另一文档

---

## 6. 风险与注意

- 刷机会覆盖当前小智固件 → 必须先备份 Flash/NVS
- 打开 COMx 会触发复位（调试脚本/终端注意）
- 串口日志与交互输入共用通道，需处理日志干扰
- 无 MMU：shell 是单固件内任务，不是 Linux 进程/用户模型

---

## 7. 关键日志摘录（供复用）

- 启动：`Project name: xiaozhi`，`App version: 1.9.2`，`ESP-IDF: v5.5`，`Board: UUID=50ad7604-72a2-4551-b1b9-cba42da5688b SKU=bread-compact-wifi`
- PSRAM：`Found 8MB PSRAM device`，`Speed: 80MHz`
- WiFi：`mode : sta (aa:bb:cc:dd:ee:ff) + softAP (6c:e2:10:68:ea:7d)`，`Access Point started with SSID Xiaozhi-EA7D`，`DHCP server ... 192.168.4.1`
- 报错：`CompactWifiBoard: Failed to initialize display`（原因：I2C NACK）
- 配网提示：手机连接到 `Xiaozhi-EA7D`，浏览器访问 `http://192.168.4.1`
- 收尾：`SystemInfo: free sram: ~178KB`，周期性 `AudioCodec: Set input enable to false`（空闲状态）
