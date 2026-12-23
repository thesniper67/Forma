# FormaUI

External Win32 + WebView2 desktop UI for **Forma** — built as a standalone project. It does **not** require `FormaModule` or `Emulator` source projects at build time: the installer downloads the emulator and module from GitHub releases and places them **directly inside the Roblox files** (no DLL sidecars next to `FormaUI.exe`).

- SUQUI-style WebUI: 52 built-in theme palettes (default **Dark**), minimal premium look with low-alpha translucent panels over a subtle ASCII halftone dot backdrop (15 fields) and an adjustable visible panel blur, Windows 11 caption buttons, quartic-eased motion (embedded HTML/CSS/JS + Monaco editor, Solar icon atlas)
- Dedicated **Accounts** tab (SUQUI-style): browser login or `.ROBLOSECURITY` cookie paste with validation, multi-instance info, quick join, saved account cards with launch / copy-cookie / remove
- Rounded native DWM window, smooth custom drag, SUQUI-style boot/loading screen (`BootWindow` 1:1)
- Bridge client for the Forma module (`127.0.0.1:6970–6984`, bearer token)
- Automatic module deploy + automatic emulator install into the active Roblox version folder
- Explorer, ScriptBlox browser (host WinHTTP, no module needed), OUTPUT panel, clients, Accounts tab, Settings → Appearance (theme + ASCII field + blur), Settings → Emulator

## Installation into Roblox

`FormaUI.exe` ships alone; nothing is placed next to it. The setup dialog / updater downloads from GitHub releases and installs directly into Roblox:

| Component | Installed location |
|---|---|
| `Module.dll` | `%LOCALAPPDATA%\Roblox\Versions\Forma\Module.dll` |
| `RobloxPlayerBeta.dll` (emulator) | Active Roblox version folder (e.g. `%LOCALAPPDATA%\Roblox\Versions\version-c1f9d027352b4852\RobloxPlayerBeta.dll`), stock DLL backed up once under `%LOCALAPPDATA%\Forma\emulator-backup\` |

Until they are installed the UI shows `Module missing` / `Emulator not installed` and keeps **Inject**/attach disabled.

## How it works

```
FormaUI.exe  ──(WinHTTP JSON /bridge)──►  Module.dll bridge (127.0.0.1:6970–6984)
     │                                              ▲
     │ side-by-side files: Module.dll,              │ forma_emu_attach(api)
     │ RobloxPlayerBeta.dll (emulator)              │
     ▼                                              │
RobloxPlayerBeta.exe  ◄──(stealth / payload)──  Emulator (RobloxPlayerBeta.dll)
```

- **Module**: the installer downloads `Module.dll` into `%LOCALAPPDATA%\Roblox\Versions\Forma\Module.dll`; the host injector loads that file directly. Nothing is written next to `FormaUI.exe`.
- **Emulator**: the installer downloads `RobloxPlayerBeta.dll` directly into the active Roblox version folder (stock DLL backed up once). `FormaUI.exe` also extracts `WebView2Loader.dll` and WebUI assets to `%LOCALAPPDATA%\Forma`.
- **`forma.ini`**: written next to the installed emulator DLL with an absolute `module_dll` path pointing at `Versions\Forma\Module.dll` and `load_module = false`; inject the module manually from FormaUI.
- **Attach guard**: attach/inject/bridge are only allowed while the emulator is installed in the Roblox folder and `Module.dll` exists in `Versions\Forma`. If Roblox is already running and `RobloxPlayerBeta.dll` is not installed, FormaUI warns and keeps **Inject** disabled. Close Roblox completely and run Install/Reinstall from FormaUI.
- **Settings → Emulator**: shows all 14 emulator flags (`live` / `next launch`), live toggles through the bridge, console open/close, HWID profile, and a live status snapshot. Flags/HWID are always visible even when no client is running and are persisted to `forma.ini`.

## Build

Requirements:
- Windows 10 / 11 x64
- Visual Studio 2022 or 2026 with the **Desktop development with C++** workload and Windows 10/11 SDK
- No Python, Node, vcpkg or other dependencies — WebView2 headers, `WebView2Loader.dll`, icons and Monaco are vendored in this repository.

### One command

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

Optional toolset override:

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Toolset v143
```

### MSBuild / Visual Studio

```powershell
msbuild FormaUI.sln /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
```

Or open `FormaUI.sln` in Visual Studio, select **Release | x64** and build.

Output:
- `build\bin\x64\Release\FormaUI.exe`

`FormaUI.vcxproj` defaults to platform toolset **v145** (VS 2026); pass `/p:PlatformToolset=v143` (or `-Toolset v143`) to build with the VS 2022 toolset. CI builds with `v143`.

## Running

1. Make sure Roblox is **not running**.
2. Start `FormaUI.exe` and complete the setup dialog (or use Updates → Install / Reinstall). The emulator DLL is downloaded directly into the Roblox version folder and `Module.dll` directly into `Versions\Forma`; nothing is placed next to `FormaUI.exe`.
3. Launch Roblox normally and click **Inject** in FormaUI. The module starts its bridge and FormaUI connects automatically.
4. If **Roblox is already running** while the emulator is not installed, close Roblox completely and run Install again.

## Data locations

| Path | Contents |
|---|---|
| `%LOCALAPPDATA%\Roblox\Versions\Forma\` | `Module.dll`, `Workspace/`, `Scripts/`, `autoexec/`, settings, `Logs.log` |
| `%LOCALAPPDATA%\Roblox\Versions\Forma2..Forma6\` | Locked-file fallback copies of `Module.dll` |
| `%LOCALAPPDATA%\Forma\bridge-<pid>.json` | Module bridge registration (port, bearer token, pid) |
| `%LOCALAPPDATA%\Forma\accounts\` | Saved accounts (`<id>.json` + `<id>.dat` cookie copy) |
| `%LOCALAPPDATA%\Forma\ui\` | Extracted WebUI assets for WebView2 |
| `%LOCALAPPDATA%\Forma\emulator-backup\<version>\RobloxPlayerBeta.dll` | One-time backup of the stock Roblox DLL |
| `<Roblox version folder>\forma.ini` | Emulator config managed by FormaUI |
| `<Roblox version folder>\emu_status.txt` / `boot.log` | Emulator diagnostics (when enabled) |

## Releases

- Release version lives in `RELEASE_VERSION` at the repository root (currently `1.0.0`). The in-app/module version (`FORMA_VERSION`) is independent.
- `.github/workflows/release.yml` runs on every push to `main` (and `workflow_dispatch`). It reads `RELEASE_VERSION`, checks whether tag `v<version>` exists, and when the tag is new:
  1. builds `FormaUI.sln` on `windows-2022` (`build.ps1 -Toolset v143`),
  2. prepares the standalone `FormaUI.exe` (no zip) plus `SHA256SUMS.txt` (UI only — runtime sidecar DLLs are distributed separately),
  3. publishes a GitHub Release named **FormaUI v<version>** with `FormaUI.exe` and checksums attached directly.
- To publish a new release, bump `RELEASE_VERSION` (e.g. `1.0.0` → `1.0.1`) and push to `main`.

## Diagnostics

- Module logs: `%LOCALAPPDATA%\Roblox\Versions\Forma\Logs.log`
- Module bridge: `http://127.0.0.1:6970..6984/bridge` (POST JSON `{"method": "...", "params": {...}}`, header `Authorization: Bearer <token>`)
- Emulator: `forma.ini` flags (`debug_log`, `debug_console`, `status_file`), `boot.log`, and **Settings → Emulator → Status**
- `FORMAUI_DEBUG_PORT=9222` before starting `FormaUI.exe` enables WebView2 CDP on port 9222

## Credits

- Forma module and emulator credits: nil (nildadev), 27km (32mms), vinyx (rqxcq), angek (angek0870), Liveplayer19; emulator violation reader adapted from TrulyyGold's Violation Reader by @trulyy.gold; offsets/payload from Credoxy by credosde_v.
- Vendored UI libraries: WebView2 SDK headers/loader, Monaco Editor, Solar/Forma icon atlases.
