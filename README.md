<p align="center">
  <img src="docs/ps5/ps5-icon.png" alt="SM64CoopDX PS5 Edition home-screen icon" width="192">
</p>

# SM64CoopDX PS5 Edition

Play **Super Mario 64 Coop Deluxe** on a homebrew-enabled PS5. This is [sm64coopdx](https://github.com/coop-deluxe/sm64coopdx), the online multiplayer Super Mario 64 PC port, running natively on the PS5 at 60 fps. It has its own launcher, a built-in mod browser, DualSense controls and the PS5's on-screen keyboard, and you can play online with other PS5 and PC players.

<p align="center">
  <img src="docs/ps5/launcher.jpg" alt="The SM64CoopDX PS5 Edition launcher" width="720">
</p>

## Install V1.2

1. Download `SM64CoopDX.PS5.Edition.V1.2.zip` from [GitHub Releases](https://github.com/KongaTime/SM64CoopDX-PS5-Edition/releases/tag/v1.2).
2. Extract the `PPSA99643` folder to `/data/homebrew/` on a PS5 set up to run homebrew. Register the title with ShadowMount+.
3. Put your Super Mario 64 ROM in `PPSA99643/user/`.
4. Open **SM64CoopDX** on the PS5 and choose **PLAY**.

The game reads its data from your ROM, the same as the PC version. It needs an unmodified **US** ROM in `.z64` format (MD5 `20b854b239203baf6c961b850a4a51a2`). The file can have any name. EU, JP and Shindou ROMs aren't supported.

Saves, settings, the ROM and mods you install are kept in `PPSA99643/user/`. Updating the port never touches that folder.

**Updating from V1.0 or V1.1:** the title ID changed from `PPSA99640` to `PPSA99643` because the old ID clashed with another app. Extract V1.2, then move the `user/` folder from `PPSA99640` into `PPSA99643` to keep your ROM, saves and mods. Register the new title, and delete the old `PPSA99640` folder and its home-screen entry.

## Features

- **Native PS5 build at 60 fps.** The game renders with Vulkan on the PS5's own GPU.
- **Online co-op with PS5 and PC players.** Host or join CoopNet lobbies, or connect directly by IP on port 7777. PC players need sm64coopdx v1.5.1.
- **Launcher.** Your first screen, with **PLAY**, **MODS** and **EXIT**.
- **Mod browser.** Browse [mods.sm64coopdx.com](https://mods.sm64coopdx.com) on the console:
  - Sort by recently updated, top rated, most downloaded or newest.
  - Press Cross to download and install a mod. It's installed the same way as dropping it on the PC version.
  - Mods hosted on GitHub are fetched from their latest release.
  - Installed mods are remembered, and a newer version shows **Update**.
  - Turn a mod on in **Host > Mods**.
- **PS5 on-screen keyboard** for every text field: your name, lobby passwords, the join address and chat.
- **DualSense controls.**

## Screenshots

Captured on a PS5.

<p align="center">
  <img src="docs/ps5/castle-grounds.jpg" alt="Playing as Kid Goku on the castle grounds" width="720">
</p>
<p align="center">
  <img src="docs/ps5/mods.jpg" alt="The mod browser" width="720">
</p>
<p align="center">
  <img src="docs/ps5/character-select.jpg" alt="Character Select, installed from the mod browser" width="720">
</p>

Character Select and Kid Goku were installed on the console with the mod browser.

## Controls

| Button | In game | In menus |
| --- | --- | --- |
| Left stick | Move | Move between items |
| Right stick | Camera | |
| Cross | Jump (A) | Select |
| Circle | Punch / kick (B) | Back |
| Square / Triangle | X / Y (used by some mods) | |
| L2 or L3 | Crouch (Z) | |
| R1 or R2 | Camera mode (R) | Next page in lists |
| L1 | L | Previous page in lists |
| D-pad | D-pad (emotes and mod menus) | Move between items |
| Options | Pause (Start) | |
| Touchpad click | Player list | |
| R3 | Chat (opens the keyboard) | |

## Playing online

- **Your own lobby:** choose **PLAY**, then **Host**, and pick **CoopNet**. Friends on PS5 or PC find it in **Join > Public Lobbies** (or private lobbies, with your password).
- **Direct connect:** host with **Direct Connection**, then friends join with your IP address and port 7777. Over the internet, the host forwards UDP port 7777 on their router.

Tested so far: a PS5 and a PC on the same home network, each hosting and joining, over CoopNet and direct connect. Public lobbies hosted by strangers show up in the list, but the CoopNet server doesn't complete the PS5's join to them, so they stay on loading. If a friend in another house can't get into your CoopNet lobby, use direct connect.

## Build and source

The PS5 port lives in [ps5/](ps5): the Vulkan renderer, the window, controller, audio and keyboard layers, the launcher and mod browser, and the build, sign and deploy scripts. The build notes are in [ps5/README.md](ps5/README.md). Game-side changes are marked with `TARGET_PS5`.

Building needs the PS5 payload SDK and the [PS5 Vulkan](https://github.com/mihawk-99/PS5_Vulkan) runtime. The game data comes from your own ROM when the game runs; no ROM or game assets are part of this repository.

The original sm64coopdx README is in [docs/UPSTREAM-README.md](docs/UPSTREAM-README.md).

## Credits

- **KongaTime** for the PS5 port and console testing.
- **The Coop Deluxe Team and contributors** for [sm64coopdx](https://github.com/coop-deluxe/sm64coopdx), and **djoslin0** for sm64ex-coop, which it continues. The full list is in [credits.txt](credits.txt).
- **The SM64 decompilation and sm64ex projects**, which the PC port is built on.
- **mihawk-99 and the Mesa/RADV contributors** for the Vulkan stack that runs the renderer on PS5. [PS5 Vulkan](https://github.com/mihawk-99/PS5_Vulkan)
- **The mods.sm64coopdx.com mod authors** whose mods the browser installs.
- **Mbed TLS**, **CoopNet** and **libjuice** for the networking.

Super Mario 64 and Mario are trademarks of Nintendo. This is an unofficial fan project, not affiliated with or endorsed by Nintendo or Sony. You need your own copy of the game: no ROM or game files are included.
