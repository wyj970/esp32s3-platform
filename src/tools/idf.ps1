# Optional ESP-IDF environment loader for PowerShell.
# Usage: set IDF_PATH (and optionally IDF_TOOLS_PATH), then: . .\src\tools\idf.ps1
if (-not $env:IDF_PATH) {
    Write-Error "IDF_PATH is not set. Install ESP-IDF v5.5.x and run its export script first, or set IDF_PATH."
    exit 1
}
$export = Join-Path $env:IDF_PATH "export.ps1"
if (Test-Path $export) {
    . $export
} else {
    Write-Host "Using existing ESP-IDF environment: IDF_PATH=$($env:IDF_PATH)"
}
