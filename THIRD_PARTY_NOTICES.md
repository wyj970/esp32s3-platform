# Third-Party Notices

This project uses the following open-source components. Their own license files
remain authoritative and are included with the corresponding component sources.

| Component | Location | License |
|---|---|---|
| ESP-IDF | ESP-IDF toolchain / SDK | Apache License 2.0 |
| WAMR (WebAssembly Micro Runtime) | `src/firmware/managed_components/espressif__wasm-micro-runtime` | Apache License 2.0 |
| LittleFS (ESP-IDF port) | `src/firmware/managed_components/joltwallet__littlefs` | BSD 3-Clause (LittleFS) / Apache 2.0 (port) |
| TweetNaCl | `src/firmware/components/ed25519` | Public Domain |
| Zig / WASI libc (for sample WASM builds) | build toolchain | MIT / Apache 2.0 with LLVM exception |

Additional details:

- ESP-IDF: https://github.com/espressif/esp-idf (Apache-2.0)
- WAMR: https://github.com/bytecodealliance/wasm-micro-runtime (Apache-2.0)
- LittleFS: https://github.com/littlefs-project/littlefs (BSD-3-Clause)
- TweetNaCl: public domain cryptography library

`FinalShell` is a third-party client and is not included in this repository.
