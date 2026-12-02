# sm64coopdx on the PS5

A homebrew PS5 title, **PPSA99640** ("PS5 Edition"). It renders with Vulkan through RADV (PS5_Vulkan), presents through VK_KHR_display on VideoOut, and runs at 60 fps.

It starts on a launcher with three choices:
- **PLAY** opens the normal coop main menu.
- **MODS** browses mods.sm64coopdx.com and installs mods into the game.
- **EXIT** quits.

Online play works in your own CoopNet lobbies and with direct connect on UDP 7777. Public lobbies hosted by others don't accept the PS5 build: the CoopNet server adds it to the lobby but never completes the join. That check is on the server side.

## Layout on the console

| Path (`/app0` = `/data/homebrew/PPSA99640`) | What |
|---|---|
| `/app0/eboot.bin`, `sce_sys/`, `lang/`, `mods/`, `palettes/`, `dynos/` | the title, written by `build.sh --deploy` |
| `/app0/ps5/` | `launcher_bg.png` (the launcher art, 2048×1024) and `cacert.pem` (the CA bundle used to check HTTPS) |
| `/app0/user/` | the save folder: `sm64config.txt`, saves, the ROM, installed mods (`mods/`, `dynos/`), `spvcache/` (compiled shaders), `ps5_mods_installed.txt`. Deploys never touch it. |
| `/app0/sm64-log.txt` | the log (stderr and printf); the previous run's log is `sm64-log.prev.txt` |
| `/app0/sm64-args.txt` | optional command line, e.g. `--client 192.168.1.20 7777` or `--server 7777` |
| `/app0/sm64-env.txt` | optional `NAME=VALUE` lines; see the table below |
| `/app0/dump.txt` | create it while the game runs and every thread's stack goes to the log (`[dump]`); symbolize with `ps5/tools/sym.sh` |
| `/app0/shot.txt` | create it while the game runs and the next frame is saved to `/app0/shot.bmp` (1920×1080) |

The env switches for `sm64-env.txt`:

| Line | Effect |
|---|---|
| `SM64_RES=2160` | 4K output |
| `SM64_NETTEST=1` | socket self-test |
| `SM64_OPEN_MODS=1` | open the mod browser at start |
| `SM64_LAUNCHER_DEBUG=1` | log the launcher menu state |

**ROM:** the player supplies their own unmodified **US** Super Mario 64 ROM (MD5 `20b854b239203baf6c961b850a4a51a2`). Any `*.z64` in `/app0/user` or `/app0` is checked, and a good one is copied to `user/baserom.us.z64`.

## Building

Build in Arch WSL with the PS5 payload SDK (`~/khdays-build/ps5-sdk`). You also need `C:\kb\PS5_Vulkan` (RADV, ps5-native-tool, libc.prx) and the AGC link stubs (`~/pkp-ps5-build/agc-stubs`).

```sh
ps5/tools/build-deps.sh        # once: Lua, zlib, SDL2 headers, glslang, mbedTLS, CoopNet + libjuice -> ~/sm64-ps5/deps/prefix
ps5/build.sh                   # make TARGET_PS5=1, convert + sign -> ~/sm64-ps5/dist/PPSA99640
ps5/build.sh --deploy [ip]     # ... and upload over FTP (port 2121), eboot.bin last
```

What `build-deps.sh` does beyond plain builds:
- **glslang** is copied from an existing console build (`$GLSLANG_PREFIX`). The default is the GoW: Ascension port's prefix.
- **mbedTLS 3.6.8** is downloaded and checked against its sha256 (`tools/build-mbedtls.sh`). Its entropy comes from the kernel's `arc4random` (`deps/mbedtls_ps5_config.h`).
- **CoopNet and libjuice** are built by `tools/build-coopnet.sh` with the console patches in `patches/`:
  - Sockets are made non-blocking with Sony's `SO_NBIO`. The console refuses `O_NONBLOCK`, `FIONBIO` and `FIONREAD`.
  - Interface addresses are AF_LINK, the same as on macOS.
  - The executable hashed at sign-in is `/app0/eboot.bin`.
  - libjuice uses its own address lookups (`juice_ps5_netdb.c`), because the console's `getaddrinfo` fails for passive binds.
- **`COOPNET_LOGGING=1 tools/build-coopnet.sh`** builds CoopNet with its logging on. Peer-connection details then go to the log.

## Port files

- `src/launcher_ps5.c`: the launcher and the mod browser, both DJUI panels.
  - The browser reads the mods.sm64coopdx.com listing pages, which are XenForo HTML: sort order, 20 mods per page, icons.
  - Cross downloads a mod and installs it with the game's own importer (`mod_import_file`), the same as drag-and-drop on PC.
  - Mods whose download link goes to a GitHub release are fetched from the release's `.zip` asset, found through api.github.com.
  - Installed site ids and versions are kept in `user/ps5_mods_installed.txt`, so a newer version shows "Update".
  - Network work runs on one worker thread. Results reach DJUI each frame through `ps5_launcher_poll`.
- `src/https_ps5.c`: HTTPS GET over mbedTLS. It follows redirects, handles chunked bodies, and verifies certificates against `ps5/cacert.pem`.
- `src/gfx_vulkan.c`: the renderer (a GfxRenderingAPI on RADV).
  - The GL combiner shader generator is rewritten as GLSL 450 and compiled on the console with glslang (`spirv_compile.cpp`). Results are cached in `user/spvcache`.
  - Uses push constants, push descriptors and dynamic rendering.
  - Two frames in flight; each frame's fence is waited on before present.
  - Debug screenshots (`shot.txt`).
- `src/gfx_ps5.c`: the window API: video mode, events, text input.
- `src/sdl2_ps5.c`: the subset of SDL2 the game uses.
  - ScePad for the controller and rumble.
  - SceAudioOut, with 32 kHz resampled to 48 kHz.
  - The prefs path.
- `src/ime_ps5.c`: the system on-screen keyboard, sceImeDialog.
  - It opens when a DJUI inputbox gets the focus. OK sets the text and presses Enter; cancel presses Escape.
  - Chat opens with R3.
- `src/ps5_main.c`: the title entry point. It sets up the log, args and env, sends libjuice's log to the log file, then calls `sm64_main`.
- `src/ps5_dump.c`: the thread stack dumper.
- `src/update_checker_ps5.c`: stubs; the updater is off.
- `link.sh`: the title link, following the GoW/Pokopia ps5.cmake link.
  - `title/` holds the CRT and libc wraps, taken from GoW with thread stacks fully committed.
  - RADV is linked whole.
  - The AGC stubs are linked.
  - `stubs/` builds the libSceCommonDialog stub.
- `build.sh`, `upload.py`: build, sign and deploy.
- `param.json`, `art/icon0.png`: title metadata.
- `art/launcher_source.webp`: the launcher art as supplied. `art/launcher_bg.png` is the same image with the baked-in menu blurred out, at 2048×1024.

Game-side changes are all under `TARGET_PS5`:
- `Makefile`
- `pc_main.c` (backend selection; `main` becomes `sm64_main`)
- `platform.c` (exe path)
- `mumble.c` (off)
- `configfile.c` (chat on R3)
- `djui.c` (the launcher replaces the first main menu)
- `socket_linux.c` (non-blocking with `SO_NBIO`)

## Gotchas

- An empty non-TLS `.tbss` in the linker script makes the converter fail with "no room for PS5 process parameters".
- Game-defined libc names, such as `atan2f`, must be local in the version map. If they are exported, the converter fails with "does not yet publish application exports".
- On the console, `sceKernelDlsym` by name finds nothing in the system dialog modules. Call them as title imports instead.
- gfx_pc can start a frame while the previous one is still open. The renderer ends the open frame first, because a fence that was reset but never submitted hangs.
- A DJUI three-panel treats its first three children as its header, body (a flow layout) and footer. Add those before any of your own children.
- DJUI images must be power-of-two sized.
- Sockets: `fcntl(O_NONBLOCK)`, `ioctl(FIONBIO)` and `ioctl(FIONREAD)` fail with errno 13. `setsockopt(SOL_SOCKET, 0x1200)` makes a socket non-blocking.
