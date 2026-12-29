# 启动局域网静态商店服务 (Python http.server)
param([int]$Port = 8090, [string]$Root = "$PSScriptRoot\..\..\store")
$py = "<python>"
if (-not (Test-Path $py)) { $py = "python" }
Write-Host "Serving $Root on http://0.0.0.0:$Port"
& $py -m http.server $Port --bind 0.0.0.0 --directory $Root
