<div align="center">

<img src="assets/app.png" alt="Microsoft Store Package Downloader Logo" width="96" height="96">

# Microsoft Store Package Downloader

**Ultra-lightweight, standalone native C++17 / Win32 desktop application for directly downloading official Microsoft Store packages (`.msix`, `.appx`, `.msixbundle`, `.appxbundle`) via Microsoft FE3 SOAP APIs — zero third-party proxies, zero runtime dependencies.**

[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C.svg)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/Platform-Windows%2010%20%7C%2011-0078D6.svg)](https://www.microsoft.com/windows)
[![UI](https://img.shields.io/badge/GUI-Native%20Win32%20API-informational.svg)](https://learn.microsoft.com/en-us/windows/win32/controls/common-controls-intro)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Zero 3rd-Party APIs](https://img.shields.io/badge/API-Direct%20Microsoft%20FE3-success.svg)](#architecture)

<br>

<img src="assets/preview.png" alt="Microsoft Store Package Downloader Preview" width="840">

</div>

---

## Key Features

- **Pure Native C++17 & Classic Win32 UI:** Built exclusively on native Windows OS APIs (`WinHTTP`, `BCrypt` CNG, `ComCtl32`, `Shell32`, `RpcRt4`). Standalone portable single-file `.exe` (~700 KB) with low RAM footprint (~3 MB private / ~12 MB working set) and **0% idle CPU** (event-driven `PostMessageW`, no polling timers).
- **Direct Microsoft FE3 SOAP Connection:** Connects directly to Microsoft's official DisplayCatalog and Windows Update / FE3 servers (`fe3.delivery.mp.microsoft.com`) with parallel DisplayCatalog + GetCookie lookup and up to 8-thread parallel CDN URL resolution.
- **HTTP Range Resume Download (`Range: bytes={have}-`):** Interrupted or cancelled downloads preserve partial `.part` files automatically and resume seamlessly from the exact byte offset, including automatic expired CDN URL refresh (HTTP 401/403/404/410).
- **Dual SHA-256 & SHA-1 Integrity Verification:** Hardware-accelerated streaming hash verification via Windows CNG (`bcrypt.dll`), preferring SHA-256 (`<AdditionalDigest>`) with automatic SHA-1 fallback (Base64 and Hex) before atomic file replacement.
- **Built-in Package Extractor ("Extract package files"):** Zero-dependency C++ ZIP/ZIP64 + RFC 1951 Inflate extractor with CRC-32 verification, zip-slip protection, disk space check, live percentage progress, and Explorer launch.
- **Session Persistence & Reconciliation:** Atomically saves and restores your query, ring, architecture filter, package list, checkboxes, and download states in `%USERPROFILE%\.msstore_downloader.json`, reconciling interrupted `.part` downloads on startup.
- **Classic High-DPI Native Interface:** Per-Monitor V2 DPI aware, crisp native ListView with checkboxes & header Select-All toggle, Shift+Click range selection, Ctrl+A, Space toggle, color-coded status column, and native context menu.

---

## Quick Start

### Download Pre-built Binary

Download the standalone portable `MSStoreDownloader.exe` (~715 KB, zero external DLLs or installation required) from [GitHub Releases](https://github.com/trieuntt/msstore-package-downloader/releases/latest) and run it directly on Windows 10/11 (x64).

### Build from Source

Requires **CMake 3.20+** and **Visual Studio 2022 Build Tools (MSVC)** (or **MinGW-w64 GCC**):

```bat
build.bat
```

This compiles the optimized Release executable to `dist\MSStoreDownloader.exe` and runs the automated C++ unit test suite (`msstore_tests.exe`).

To launch directly (auto-builds if missing):

```bat
run.bat
```

---

## How to Use

1. **Search:** Enter any Microsoft Store URL (e.g. `https://apps.microsoft.com/detail/9N0DX20HK701`) or 12-character Product ID (e.g. `9N0DX20HK701` for Windows Terminal), choose a Ring, and click **Search** (or press **Enter**).
2. **Select:** Filter by CPU architecture (`x64`, `x86`, `ARM64`, `ARM`, `Neutral`), then check the packages you want (supports header checkbox, Shift+Click range, Space, Ctrl+A, and Ctrl+D).
3. **Download:** Click **Download selected** to stream packages with live progress, Range resume, and SHA-256/SHA-1 verification.
4. **Context Menu:** Right-click any row to:
   - **Download selected / Download this package / Cancel download**
   - **Copy download link** or **Copy package name**
   - **Open file location** (highlights the file in Windows Explorer)
   - **Extract package files** (unpacks `.msix`/`.appx`/`.msixbundle`/`.appxbundle` into a subfolder)

---

## Architecture

```mermaid
sequenceDiagram
    autonumber
    actor User
    participant App as Native Win32 App (C++17)
    participant DC as Microsoft DisplayCatalog
    participant FE3 as Microsoft FE3 SOAP Service
    participant CDN as Microsoft Delivery CDN

    User->>App: Input Product ID / Store URL
    par Parallel Lookup
        App->>DC: GET /v7.0/products/{product_id} (WinHTTP)
        App->>FE3: POST GetCookie SOAP (WinHTTP)
    end
    DC-->>App: Product Title, Publisher, WuCategoryId
    FE3-->>App: Session Token (EncryptedData)
    App->>FE3: POST SyncUpdates SOAP (WuCategoryId)
    FE3-->>App: Package Metadata & SHA-256 / SHA-1 Digests
    App->>FE3: Parallel POST GetExtendedUpdateInfo2 (8 threads)
    FE3-->>App: Official CDN Download URLs
    User->>App: Click Download Selected
    App->>CDN: GET Stream (HTTP Range if .part exists)
    CDN-->>App: HTTP 206 Partial / 200 OK Stream
    App->>App: CNG SHA-256 / SHA-1 Verify & Atomic Replace
    App-->>User: Download Complete!
```

---

## Project Structure

```text
├── CMakeLists.txt              # CMake build (MSVC /MT static & MinGW-w64)
├── assets/
│   ├── app.ico                 # Multi-resolution Windows icon (embedded)
│   ├── app.png                 # Logo image
│   └── preview.png             # Application screenshot preview
├── resources/
│   ├── app.rc                  # Win32 icon, version info & manifest
│   ├── app.manifest            # Common Controls v6 + PerMonitorV2 DPI
│   └── resource.h              # Win32 control & command IDs
├── src/
│   ├── main.cpp                # WinMain entry point & dialog message loop
│   ├── main_window.hpp/.cpp    # Classic native Win32 GUI & ListView UI
│   ├── ms_store_api.hpp/.cpp   # Direct FE3 SOAP client & Range downloader
│   ├── http_client.hpp/.cpp    # Native WinHTTP client (retry, stream, abort)
│   ├── soap_templates.hpp/.cpp # MS-WUSP dynamic SOAP XML builders
│   ├── crypto.hpp/.cpp         # Windows CNG (BCrypt) SHA-256 / SHA-1 hasher
│   ├── zip_extractor.hpp/.cpp  # Pure C++ ZIP64 + RFC 1951 Inflate extractor
│   ├── config.hpp/.cpp         # Atomic JSON config & session persistence
│   ├── json.hpp/.cpp           # Lightweight zero-dep JSON parser/serializer
│   ├── utils.hpp/.cpp          # UTF-8/16, formatting, arch, UUID, filesystem
│   ├── strings.hpp             # English UI string resources
│   └── types.hpp               # Core data structures & exceptions
├── tests/
│   └── test_suite.cpp          # Automated C++ unit test suite
├── build.bat                   # 1-click Release build + test runner
├── run.bat                     # 1-click launcher
└── push_to_github.bat          # GitHub push helper
```

---

## Disclaimer

This project is an independent open-source tool and is not affiliated with, endorsed by, or sponsored by Microsoft Corporation. *Microsoft*, *Windows*, *Microsoft Store*, and *Windows Update* are registered trademarks of Microsoft Corporation. All packages are retrieved directly from official Microsoft Content Delivery Network servers without any cracking, modification, or DRM circumvention.

---

## License

This project is licensed under the [MIT License](LICENSE).
