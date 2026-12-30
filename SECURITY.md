# Security Policy

## Reporting a Vulnerability

请通过 GitHub 仓库的 **Security → Report a vulnerability**（私密漏洞报告）联系维护者，不要在公开 Issue 中披露可利用细节。报告中请包含：

- 受影响版本或提交
- 复现步骤（如涉及固件，请说明板型/配置）
- 影响范围与建议修复方式

## Security Notes

- 默认 SSH 账号为 `admin`，默认密码 `esp32s3`。首次使用后请立即执行 `passwd <新密码>`。
- Web 页面 `/files`、`/store`、`/hardware`、`/api/*` 和 `/ws/gpio` **默认没有认证**，仅应部署在受信任的局域网；不要在公网直接暴露 80/22 端口。
- 仓库不包含真实设备备份、WiFi 凭据、SSH 私钥或 Ed25519 签名私钥。`store/keys/` 与 `backups/` 已加入 `.gitignore`。
- 演示应用包的签名私钥不应直接用于生产；请使用 `python src/tools/espkg.py keygen <keyfile>` 生成新密钥，并通过 `pkg key set <64hex pubkey>` 更新设备公钥。
- OTA/应用商店仅通过 HTTP 下载，部署到不可信网络前请使用可信网络或自行增加 TLS/代理。
- 物理 GPIO 操作会改变引脚输出；请确认外部电路安全后再操作。
