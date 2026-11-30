# skyro.wtf — TP Guard BI Pass

![skyro.wtf](https://github.com/skyr0cc/tpguard-bypass/raw/main/assets/skyro-logo.png)

**Credits: f9nkz on Discord for all testing.**

Windows GUI and executor Lua helper for current-server deep links. Power starts **ON**. Saved logs are never loaded back in.

Tutorial video: [media/tpguard-tutorial.mp4](https://github.com/skyr0cc/tpguard-bypass/raw/main/media/tpguard-tutorial.mp4).

## Quick start

1. Grab the Windows zip from [Releases](https://github.com/skyr0cc/tpguard-bypass/releases/latest) and run `skyro.wtf.exe`.
2. Power is already **ON** in the top bar. Set delay and retry if needed.
3. Press `REJOIN` to send the current server deep link. Power turns itself off after the send.
4. Press `GET LUA SCRIPT`. It writes `lua\skyro_wtf.lua` beside the exe.
5. Put `skyro_wtf.lua` in your executor's `auto execute` folder.

## What it does

- GUI reads the live `game.JobId` and builds `roblox://experiences/start?placeId=<id>&gameInstanceId=<job>`.
- Generated Lua uses executor request functions only: `syn.request`, `http.request`, `http_request`, `fluxus.request`, `request`.
- Generated Lua listens to live `request`, `writefile`, `appendfile`, and `setclipboard` calls. No function hooks, no read-only table writes.
- No `readfile`, no `listfiles`, no startup sweep, no replay of saved logs. Files are outputs only.
- Both `REJOIN` and `RECONNECT` force the current server through the same deep link path.
- Auto-joiner scripts that expose `__aj_boot` are stopped before a deep link via `set_panel_live(false)`, `stop`, and `shutdown`.
- GUI is a 640×600 layered Win32 window with a DX11/ImGui renderer and smooth wheel scrolling.
- GUI reads Roblox Player logs from disk (`%LOCALAPPDATA%\Roblox\logs`), captures every `! Joining game '<jobId>' place <id>` line, and deep-links those jobs. This is the same capture method as `roblox_rejoin_1080p.py`.

## Build

MSVC, from a Developer Command Prompt:

```bat
build.bat
```

MinGW cross-build on Linux:

```bash
make
# or
./build.sh
```

Host-side checks for the capture logic (runs on Linux, no Windows needed):

```bash
make test
```

CMake:

```bash
cmake -S . -B out -A x64
cmake --build out --config Release
```

Each build copies `assets/` next to the executable. The logo is for this README; the GUI backdrop still comes from `assets\login.jpg`.

## macOS and Linux (terminal version)

The GUI is Windows-only (Win32 and DirectX 11). `skyro_rejoin` is the same capture logic as a terminal app.

```bash
./skyro_rejoin --logs "$HOME/Library/Logs/Roblox"   # macOS default if --logs is omitted
ROBLOX_LOGS=/path/to/logs ./skyro_rejoin             # Linux: the logs folder must be given
```

- Lists only JOINs written after the program started. Old JOINs are never listed or joined.
- Keys: `1`-`9` join that row, `r` rejoin the current job, `a` auto-join on/off, `p` power on/off, `c` clear, `q` quit.
- Client states and deep links match the Windows GUI. Deep links are opened with `open` (macOS) or `xdg-open` (Linux).
- The Roblox process name is matched by prefix `RobloxPlayer`. The logs folder on Linux depends on how Roblox is installed (for example a Flatpak or Sober install), so pass it with `--logs`.

Build from source: `make cli` (Linux), or `make cli CXX_HOST=clang++` on a Mac.

## Controls

| Control | Behaviour |
| --- | --- |
| Power | Starts **ON**. Toggles the GUI service state. Clicking it cancels an armed auto-stop. |
| TOP | Toggles `SetWindowPos` between `HWND_TOPMOST` and `HWND_NOTOPMOST`. |
| Delay Between Each Join | Defaults to `0.15` seconds. Clamps to `0.01..60.00`. |
| Retry | Defaults to `10`. Clamps to `1..1000`. |
| Auto-join new JobIds | With power ON, each newly captured JobId is deep-linked once. A job some other client is already in is skipped. |
| REJOIN | Sends the deep link for the job the newest in-game client is in (or the newest captured job), then powers off after `1.2` s. |
| JOIN / COPY | Per captured job: deep-link it now, or copy the JobId. |
| CLEAR | Empties the captured job list. Old logs are never replayed. |
| GET LUA SCRIPT | Writes `lua\skyro_wtf.lua` beside the exe with the current delay and retry values. |
| Scroll | Wheel over the content eases the scroll target. The right rail can be clicked or dragged. |

`Esc` closes the window. Drag the top bar to move it.

## GUI log capture

- Every `*Player*.log` in the folder is tracked. A log created after the window opened is read from its first line, so each JOIN in it is new.
- A log that already existed is followed from its current end. Only JOINs written after the window opened are listed. The current job of that log is read from its tail, so the connection state is right, but its old JOINs never appear in the list.
- Each log keeps its read position for as long as the file exists. A log that goes quiet and then writes again never replays old JOINs.
- Partial lines across writes are joined. A leave marker (`NetworkClient:Remove`, `game_leave`, ...) ends the in-game state of that log.
- Connection state: each running `RobloxPlayerBeta.exe` process is matched to its own log by the start time in the log name (within 5 minutes). A client shows `IN GAME` only while its matched log has a JOIN with no leave after it. `STARTING` means the process is under 60 seconds old and has no log yet. `MENU` means its log exists and it is not in a game. The top bar shows the total.
- The client name `RobloxPlayerBeta.exe` is the default Roblox player exe name. Launcher, installer and crash-handler exes are excluded. Check the name with `tasklist | findstr /i roblox`.
- Deep links use `roblox://experiences/start?placeId=<id>&gameInstanceId=<job>` through `ShellExecuteW`. The delay and retry settings apply to failed sends.
- Nothing is injected into Roblox and no game memory is read.
- The window opens with a loading screen. It fades out once the first log listing and client scan are done.

## Generated Lua

`src/tp_guard_lua.h` is the single source for the generated script. The panel only substitutes delay and retry.

- Job ids come from live tapped payloads, logged output, and `game.JobId`.
- `__aj_boot` and `odyssey_api` are scanned at load, on taps, before deep links, and every 2 seconds for late ODY loads.
- `RESCAN ODY` in the Lua panel forces an immediate ODY API rescan.
- Joins are blocked while `AUTO ON` is off.
- ODY's script and `queue_on_teleport` are left untouched.
- Console, warn, rconsole, messagebox, and Roblox `LogService.MessageOut` output is tapped.
- Plain-text job ids in logs are parsed from UUIDs, `jobId:`, `jobId=`, and `gameInstanceId=`, then driven through the same deep-link path.
- `__odyssey_entry_job` is read at load, on `AUTO ON`, on `RESCAN ODY`, and every 0.25 s; a changed job id goes through the same deep-link path.
- Every deep link logs which ODY APIs are present before the join.
- Deep links are parsed from `gameInstanceId` and `placeId` in live data.
- Captured jobs appear in the GUI's CAPTURED JOBS table with `JOIN` and `COPY` buttons.
- `AUTO ON`, `RESCAN ODY`, `REJOIN`, `RECONNECT`, and `CLEAR` sit in the Lua panel.
- Outputs are written to `tp_guard/server.json` and `tp_guard/rejoin.txt`. Nothing is read back.
- If the executor refuses the scheme, fallbacks run through `ExperienceService`, `TeleportService`, web start, clipboard, and `GuiService`.

## Repo layout

```text
.
├── assets/
│   ├── login.jpg                    # GUI backdrop
│   ├── skyro-logo.svg               # README logo, vector
│   └── skyro-logo.png               # README logo, raster
├── media/
│   ├── tpguard-tutorial.mp4         # tutorial video
│   └── tpguard-tutorial-thumb.png   # tutorial thumbnail
├── src/
│   ├── skyro_wtf.cpp                # Win32 shell, DX11 renderer, ImGui UI
│   └── tp_guard_lua.h               # generated Lua source
├── tools/
│   ├── tpguard.sh                   # original shell deep-link example
│   └── tpguard.bat                  # original batch deep-link example
├── vendor/imgui/                    # Dear ImGui 1.90.9 + Win32/DX11 backends
├── .gitignore
├── CMakeLists.txt
├── Makefile
├── build.bat
└── build.sh
```

## Runtime

The executable is statically linked. No runtime DLLs ship with it. Imports are `KERNEL32.dll`, `USER32.dll`, `GDI32.dll`, `gdiplus.dll`, `msvcrt.dll`, `d3d11.dll`, `dxgi.dll`, `D3DCOMPILER_47.dll`, `dwmapi.dll`. MSVC uses `/MT`; MinGW uses `-static -static-libgcc -static-libstdc++`.
