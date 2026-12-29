# Flash the merged firmware image (bootloader + partition table + otadata + app) to ESP32-S3.
# Usage:
#   .\flash.ps1                 # COMx, 460800 baud
#   .\flash.ps1 -Port COM5
#   .\flash.ps1 -NoMerged       # write individual bin files (same result as merged)
param(
    [string]$Port = "COMx",
    [int]$Baud = 460800,
    [switch]$NoMerged
)
$ErrorActionPreference = "Stop"
$py = "<python>"
if (-not (Test-Path $py)) { $py = "python" }
$dir = $PSScriptRoot
if ($NoMerged) {
    & $py -m esptool --chip esp32s3 --port $Port --baud $Baud --before default_reset --after hard_reset `
        write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB `
        0x0 "$dir\bootloader.bin" 0x8000 "$dir\partition-table.bin" 0xf000 "$dir\ota_data_initial.bin" 0x20000 "$dir\esp32s3-platform.bin"
} else {
    & $py -m esptool --chip esp32s3 --port $Port --baud $Baud --before default_reset --after hard_reset `
        write_flash 0x0 "$dir\merged-firmware.bin"
}
if ($LASTEXITCODE -eq 0) { Write-Host "Flash OK. Device resets and boots on COMx (USB-Serial/JTAG console, 115200)." }
else { Write-Error "Flash failed (exit $LASTEXITCODE). On USB-Serial/JTAG large transfers may occasionally drop; retry." }
