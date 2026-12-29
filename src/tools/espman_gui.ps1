# espman_gui - Windows Forms GUI for esp32s3-platform (PowerShell 5.1, no extra deps)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$script:hostIp = "192.168.1.50"
$form = New-Object System.Windows.Forms.Form
$form.Text = "ESP32-S3 Platform 管理端"
$form.Size = New-Object System.Drawing.Size(820, 620)
$form.StartPosition = "CenterScreen"

$lblHost = New-Object System.Windows.Forms.Label
$lblHost.Text = "设备 IP:"; $lblHost.Location = New-Object System.Drawing.Point(12, 16); $lblHost.AutoSize = $true
$txtHost = New-Object System.Windows.Forms.TextBox
$txtHost.Text = $script:hostIp; $txtHost.Location = New-Object System.Drawing.Point(72, 12); $txtHost.Width = 150
$btnStatus = New-Object System.Windows.Forms.Button
$btnStatus.Text = "刷新状态"; $btnStatus.Location = New-Object System.Drawing.Point(232, 10); $btnStatus.Width = 90
$btnUpdate = New-Object System.Windows.Forms.Button
$btnUpdate.Text = "更新仓库索引"; $btnUpdate.Location = New-Object System.Drawing.Point(328, 10); $btnUpdate.Width = 110
$btnRefresh = New-Object System.Windows.Forms.Button
$btnRefresh.Text = "刷新商店"; $btnRefresh.Location = New-Object System.Drawing.Point(444, 10); $btnRefresh.Width = 90
$btnInstall = New-Object System.Windows.Forms.Button
$btnInstall.Text = "安装/升级选中"; $btnInstall.Location = New-Object System.Drawing.Point(540, 10); $btnInstall.Width = 110
$btnRemove = New-Object System.Windows.Forms.Button
$btnRemove.Text = "卸载选中"; $btnRemove.Location = New-Object System.Drawing.Point(656, 10); $btnRemove.Width = 90

$lblStatus = New-Object System.Windows.Forms.Label
$lblStatus.Location = New-Object System.Drawing.Point(12, 44); $lblStatus.Size = New-Object System.Drawing.Size(780, 48)
$lblStatus.Font = New-Object System.Drawing.Font("Consolas", 9)

$list = New-Object System.Windows.Forms.ListView
$list.Location = New-Object System.Drawing.Point(12, 98); $list.Size = New-Object System.Drawing.Size(782, 250)
$list.View = "Details"; $list.FullRowSelect = $true; $list.MultiSelect = $false
[void]$list.Columns.Add("名称", 110); [void]$list.Columns.Add("版本", 70)
[void]$list.Columns.Add("已安装", 80); [void]$list.Columns.Add("权限", 110); [void]$list.Columns.Add("描述", 380)

$lblWifi = New-Object System.Windows.Forms.Label
$lblWifi.Text = "WiFi 配网:"; $lblWifi.Location = New-Object System.Drawing.Point(12, 362); $lblWifi.AutoSize = $true
$txtSsid = New-Object System.Windows.Forms.TextBox
$txtSsid.Location = New-Object System.Drawing.Point(88, 358); $txtSsid.Width = 170
$txtSsid.Text = ""; $txtHost.Add_TextChanged({})
$txtPass = New-Object System.Windows.Forms.TextBox
$txtPass.Location = New-Object System.Drawing.Point(268, 358); $txtPass.Width = 170; $txtPass.UseSystemPasswordChar = $true
$btnWifi = New-Object System.Windows.Forms.Button
$btnWifi.Text = "连接并保存"; $btnWifi.Location = New-Object System.Drawing.Point(448, 356); $btnWifi.Width = 100
$lblLog = New-Object System.Windows.Forms.Label
$lblLog.Text = "日志:"; $lblLog.Location = New-Object System.Drawing.Point(12, 392); $lblLog.AutoSize = $true
$txtLog = New-Object System.Windows.Forms.TextBox
$txtLog.Location = New-Object System.Drawing.Point(12, 414); $txtLog.Size = New-Object System.Drawing.Size(782, 155)
$txtLog.Multiline = $true; $txtLog.ScrollBars = "Vertical"; $txtLog.ReadOnly = $true

$form.Controls.AddRange(@($lblHost, $txtHost, $btnStatus, $btnUpdate, $btnRefresh, $btnInstall, $btnRemove,
    $lblStatus, $list, $lblWifi, $txtSsid, $txtPass, $btnWifi, $lblLog, $txtLog))

function Base { return "http://" + $txtHost.Text.Trim() }
function AppendLog([string]$m) { $txtLog.AppendText(("[" + (Get-Date -Format "HH:MM:ss") + "] " + $m + "`r`n")) }
function Api([string]$path, [string]$method = "GET", [string]$body = $null, [string]$ctype = $null) {
    $params = @{ Uri = (Base + $path); Method = $method; TimeoutSec = 40; UseBasicParsing = $true }
    if ($body) { $params.Body = $body; $params.ContentType = $ctype }
    $r = Invoke-WebRequest @params
    return ($r.Content | ConvertFrom-Json)
}

function RefreshStatus {
    try {
        $j = Api "/api/status"
        $w = $j.wifi
        $svc = ($j.services | ForEach-Object { $_.name + "=" + $(if ($_.running) { "on" } else { "off" }) }) -join "  "
        $lblStatus.Text = "固件 " + $j.version + " | 运行 " + $j.uptime + "s | 内存 " + [math]::Round($j.heap / 1024) + "KB`r`nWiFi " + $w.status + " " + $w.ip + " (" + $w.ssid + ")  服务: " + $svc
    } catch { AppendLog ("刷新状态失败: " + $_.Exception.Message) }
}
function RefreshStore {
    try {
        $j = Api "/api/store"
        $list.Items.Clear()
        foreach ($p in $j.packages) {
            $it = New-Object System.Windows.Forms.ListViewItem($p.name)
            [void]$it.SubItems.Add($p.version)
            [void]$it.SubItems.Add($(if ($p.installed) { $p.installed } else { "-" }))
            [void]$it.SubItems.Add($p.permissions)
            [void]$it.SubItems.Add($p.description)
            $list.Items.Add($it)
        }
        AppendLog ("商店包: " + $j.packages.Count + "  已安装: " + $j.installed.Count)
    } catch { AppendLog ("刷新商店失败: " + $_.Exception.Message) }
}
function SelectedName {
    if ($list.SelectedItems.Count -eq 0) { AppendLog "请先在列表中选择一个包"; return $null }
    return $list.SelectedItems[0].Text
}

$btnStatus.Add_Click({ RefreshStatus })
$btnRefresh.Add_Click({ RefreshStore })
$btnUpdate.Add_Click({
    try { $r = Api "/api/pkg/update" "POST"; AppendLog ("更新索引: " + $r.msg); RefreshStore }
    catch { AppendLog ("更新失败: " + $_.Exception.Message) }
})
$btnInstall.Add_Click({
    $n = SelectedName; if (-not $n) { return }
    try { $r = Api ("/api/pkg/install?name=" + [uri]::EscapeDataString($n)) "POST"; AppendLog ("安装 " + $n + ": " + $r.msg); RefreshStore }
    catch { AppendLog ("安装失败: " + $_.Exception.Message) }
})
$btnRemove.Add_Click({
    $n = SelectedName; if (-not $n) { return }
    try { $r = Api ("/api/pkg/remove?name=" + [uri]::EscapeDataString($n)) "POST"; AppendLog ("卸载 " + $n + ": " + $r.msg); RefreshStore }
    catch { AppendLog ("卸载失败: " + $_.Exception.Message) }
})
$btnWifi.Add_Click({
    try {
        $body = "ssid=" + [uri]::EscapeDataString($txtSsid.Text) + "&pass=" + [uri]::EscapeDataString($txtPass.Text)
        $r = Api "/api/wifi" "POST" $body "application/x-www-form-urlencoded"
        AppendLog ("WiFi: " + $(if ($r.ok) { "已保存，正在连接" } else { "失败 " + $r.error }))
    } catch { AppendLog ("WiFi 配网失败: " + $_.Exception.Message) }
})

$form.Add_Shown({
    AppendLog "管理端已启动，目标 " + (Base)
    RefreshStatus
    RefreshStore
})
[void]$form.ShowDialog()
