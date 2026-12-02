# sm64coopdx on the PS5

A homebrew PS5 title, **PPSA99640**. It renders with Vulkan through RADV (PS5_Vulkan), presents through VK_KHR_display on VideoOut, and runs at 60 fps. Online play works with CoopNet lobbies and with direct connect on UDP 7777.

## Layout on the console

| Path (`/app0` = `/data/homebrew/PPSA99640`) | What |
|---|---|
| `/app0/eboot.bin`, `sce_sys/`, `lang/`, `mods/`, `palettes/`, `dynos/` | the title, written by `build.sh --deploy` |
| `/app0/user/` | the save folder: `sm64config.txt`, saves, the ROM, `spvcache/` (compiled shaders). Deploys never touch it. |
| `/app0/sm64-log.txt` | the log (stderr and printf); the previous run's log is `sm64-log.prev.txt` |
| `/app0/sm64-args.txt` | optional command line, e.g. `--client 192.168.1.20 7777` or `--server 7777` |
| `/app0/sm64-env.txt` | optional `NAME=VALUE` lines: `SM64_RES=2160` for 4K output, `SM64_NETTEST=1` for the socket self-test |
| `/app0/dump.txt` | create it while the game runs and every thread's stack goes to the log (`[dump]`); symbolize with `ps5/tools/sym.sh` |

**ROM:** the player supplies their own unmodified **US** Super Mario 64 ROM (MD5 `20b854b239203baf6c961b850a4a51a2`). Any `*.z64` in `/app0/user` or `/app0` is checked, and a good one is copied to `user/baserom.us.z64`.

## Building

Build in Arch WSL with the PS5 payload SDK (`~/khdays-build/ps5-sdk`). You also need `C:\kb\PS5_Vulkan` (RADV, ps5-native-tool, libc.prx) and the AGC link stubs (`~/pkp-ps5-build/agc-stubs`).

```sh
ps5/tools/build-deps.sh        # once: Lua, zlib, SDL2 headers, glslang, CoopNet + libjuice -> ~/sm64-ps5/deps/prefix
ps5/build.sh                   # make TARGET_PS5=1, convert + sign -> ~/sm64-ps5/dist/PPSA99640
ps5/build.sh --deploy [ip]     # ... and upload over FTP (port 2121), eboot.bin last
```

`build-deps.sh` copies glslang from an existing console build (`$GLSLANG_PREFIX`). The default is the GoW: Ascension port's prefix. CoopNet gets one patch, `patches/coopnet-freebsd-socket.patch`: the console reports interface addresses as AF_LINK, the same as macOS.

## Port files

- `src/gfx_vulkan.c`: the renderer (a GfxRenderingAPI on RADV).
  - The GL combiner shader generator is rewritten as GLSL 450 and compiled on the console with glslang (`spirv_compile.cpp`). Results are cached in `user/spvcache`.
  - Uses push constants, push descriptors and dynamic rendering.
  - Two frames in flight; each frame's fence is waited on before present.
- `src/gfx_ps5.c`: the window API: video mode, events, text input.
- `src/sdl2_ps5.c`: the subset of SDL2 the game uses.
  - ScePad for the controller and rumble.
  - SceAudioOut, with 32 kHz resampled to 48 kHz.
  - The prefs path.
- `src/ime_ps5.c`: the system on-screen keyboard, sceImeDialog.
  - It opens when a DJUI inputbox gets the focus. OK sets the text and presses Enter; cancel presses Escape.
  - Chat opens with R3.
- `src/ps5_main.c`: the title entry point, which sets up the log, args and env, then calls `sm64_main`.
- `src/ps5_dump.c`: the thread stack dumper.
- `src/update_checker_ps5.c`: stubs; the updater is off.
- `link.sh`: the title link, following the GoW/Pokopia ps5.cmake link.
  - `title/` holds the CRT and libc wraps, taken from GoW with thread stacks fully committed.
  - RADV is linked whole.
  - The AGC stubs are linked.
  - `stubs/` builds the libSceCommonDialog stub.
- `build.sh`, `upload.py`: build, sign and deploy.
- `param.json`, `art/icon0.png`: title metadata.

Game-side changes are all under `TARGET_PS5`:
- `Makefile`
- `pc_main.c` (backend selection; `main` becomes `sm64_main`)
- `platform.c` (exe path)
- `mumble.c` (off)
- `configfile.c` (chat on R3)
- `socket_linux.c`: non-blocking mode. The console refuses `O_NONBLOCK` and `FIONBIO`; Sony's `SO_NBIO` (0x1200) works.

## Gotchas

- An empty non-TLS `.tbss` in the linker script makes the converter fail with "no room for PS5 process parameters".
- Game-defined libc names, such as `atan2f`, must be local in the version map. If they are exported, the converter fails with "does not yet publish application exports".
- On the console, `sceKernelDlsym` by name finds nothing in the system dialog modules. Call them as title imports instead.
- gfx_pc can start a frame while the previous one is still open. The renderer ends the open frame first, because a fence that was reset but never submitted hangs.
