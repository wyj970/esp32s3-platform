# Load ESP-IDF v5.5.7 environment.
# External tools live in <ESP-IDF> Python comes from Anaconda env "esp-idf"
# (<python> Python 3.11 with IDF requirements + esptool + paramiko + ziglang).
$env:IDF_TOOLS_PATH = "<ESP-IDF>"
$env:IDF_PATH = "<ESP-IDF>"
$condaEnv = "<python>"
# note: do NOT set IDF_PYTHON_ENV_PATH to the conda env (IDF expects a venv layout <env>\Scripts\python.exe);
# the conda env python is simply first on PATH.

$dirs = @(
    $condaEnv,
    "$condaEnv\Scripts",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>",
    "<ESP-IDF>"
)
$env:PATH = ($dirs -join ";") + ";" + $env:PATH
$env:OPENOCD_SCRIPTS = "<ESP-IDF>"
$env:ESP_ROM_ELF_DIR = "<ESP-IDF>"
