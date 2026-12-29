# Build a wasm32 app with ziglang (pip install ziglang==0.13.0.post1)
#   freestanding (host API only): -Entry app_main, no -Wasi
#   WASI libc command app (_start): pass -Wasi
param(
    [Parameter(Mandatory=$true)][string]$Src,
    [Parameter(Mandatory=$true)][string]$Out,
    [string]$Entry = "app_main",
    [switch]$Wasi
)
$py = "<python>"
if ($Wasi) {
    # zig's default WASI stack is 16MB; reduce it so the module fits in 8MB PSRAM
    & $py -m ziglang cc -target wasm32-wasi -O2 "-Wl,-z,stack-size=131072" -o $Out $Src
} else {
    & $py -m ziglang cc -target wasm32-freestanding -nostdlib -O2 "-Wl,--no-entry" "-Wl,--export=$Entry" -o $Out $Src
}
if ($LASTEXITCODE -ne 0) { Write-Error "wasm build failed"; exit 1 }
Write-Host "built $Out ($((Get-Item $Out).Length) bytes)"
