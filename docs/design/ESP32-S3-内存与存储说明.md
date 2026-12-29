# ESP32-S3 内存与存储说明

- 记录日期：2026-12-28
- 设备：ESP32-S3（COMx，当前小智固件 1.9.2）

## 总览（类比电脑）

| ESP32-S3 里的存储 | 容量 | 类比电脑 | 掉电后 |
|---|---|---|---|
| 内部 SRAM | 512KB | **内存**（最快，CPU 直接用） | 丢失 |
| 外部 PSRAM（Octal） | **8MB**（实测可用） | **内存的扩展**（较慢，走 SPI 总线） | 丢失 |
| SPI Flash（Boya，QIO） | 预计 ~16MB（待用 esptool 实测确认） | **硬盘 / SSD**（存固件、NVS 配置、LittleFS 文件/应用） | 保存 |
| ROM | 少量 | 固化的引导程序（改不了） | 保存 |

## 关键结论

- **8MB 是“内存”（RAM），不是硬盘**；掉电即丢失
- **硬盘是那块约 16MB 的 Flash**：小智固件、配网信息（NVS）、以后安装的小软件都存在这里
- 整体相当于“一台内存 8.5MB（512KB + 8MB）、硬盘约 16MB 的电脑”
- 8MB PSRAM 要同时供 WiFi 协议栈、SSH、WASM/应用、网络缓冲、网页资源、音频缓冲等使用，所以资源紧张
- 这个量级决定：跑不了 Linux、容器、NAS、大数据库；只适合做单片机/嵌入式控制平台

## 备注

- 之前实测日志：`Found 8MB PSRAM device`（Octal PSRAM，80MHz，vendor 0x0d AP，density 0x03 = 64Mbit）
- 内部 SRAM 在空闲时约剩 178KB（小智固件运行时）
- Flash 容量与分区布局：明天用 esptool 读取确认（`esptool flash_id` / 读分区表）
- 刷自写固件会覆盖 Flash 里的固件；应用/文件需另开 LittleFS 分区，先备份整片 Flash + NVS
