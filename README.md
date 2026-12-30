# XeBridge

XeSS upscaling, XeSS Frame Generation (2x to 4x) and XeLL for native Linux Vulkan games that already use FSR or DLSS, on Intel GPUs, without changing the game.

<p align="center">
  <img src="docs/images/menu-main.png" width="940" alt="The in-game menu, Main tab: XeSS Upscaling on, Sharpness at 0%, Frame Generation at 3x, Low Latency, FPS Lock, Frame Pacing and V-Sync, with an explanation of Frame Generation on the right">
  <br>
  <em>The in-game menu (Home key). Drawn by the menu test outside any game, so the fps in its header are placeholders.</em>
</p>

**Status:** early preview. It has been tested on one machine, with an Arc B580 and three games.

This project is not affiliated with Intel.

> **Do not use it with online games or games with anti-cheat.** XeBridge loads a Vulkan layer, a Wine runtime and third-party code into the game's process and hooks its input functions. An anti-cheat system may treat that as cheating and ban the account.

## Features

- **XeSS in place of the game's upscaler:** FSR 2, 3 or 4, or DLSS.
- **Frame generation** at 2x, 3x or 4x with Intel's XeFG.
- **Sharpness** for XeSS's image (AMD's RCAS), off by default.
- **Low Latency**, **FPS Lock**, three **Frame Pacing** modes and a **V-Sync** override.
- **Intel's XMX kernels:** XeSS and XeFG run on the GPU's matrix units, through [xess-xmx](https://github.com/HHHHanasak1/xess-xmx-linux).
- **In-game menu** that explains each option, and a **performance HUD** as a list or a single line.

<p align="center">
  <img src="docs/images/hud-list.png" width="344" alt="Performance HUD as a list: upscaler FSR3 to XeSS, game 58.6 fps, shown 169.7 fps, XeFG 3x, 1% low, and two frame pacing graphs">
  <br>
  <em>HUD as a list, captured in Castlevania: Curse of Darkness, FSR 3 to XeSS, 3x.</em>
</p>

<p align="center">
  <img src="docs/images/hud-bar.png" width="1536" alt="Performance HUD as one line: upscaler DLSS to XeSS, game 66 fps, shown 197 fps, XeFG 3x, pacing mode, 1% low and a short frame time graph">
  <br>
  <em>HUD as a single line, captured in The Lantern, DLSS to XeSS, 3x.</em>
</p>

"Shown" is the rate of images sent to the screen, generated ones included. Above the monitor's refresh rate, some of them are never displayed.

## Requirements

- **GPU:** Intel Arc B-series (Battlemage). Tested only on an **Arc B580**. The installer also accepts Lunar Lake and Panther Lake, which have not been tested. Alchemist (Arc A-series) is not supported.
- **System:** x86_64 with **glibc 2.38** and **libwayland-client 1.24** or newer, because of the bundled graphics driver. Debian 13 and Ubuntu 24.04 are too old.
- **Game:** a **native Linux Vulkan** game with FSR 2, 3 or 4 built in, or with DLSS. Windows games running under Proton are not the target and have not been tested.
- Flatpak Steam is not supported.

## Install

Download `xebridge-VERSION.tar.xz` from this repository's Releases page, then:

```sh
tar -xf xebridge-VERSION.tar.xz
cd xebridge
./install.sh
```

It installs into `~/.local/share/xebridge`, without root and without touching Proton, your drivers or other games. It needs `curl` or `wget`, and `unzip`, `bsdtar` or `python3`.

The installer downloads three things that the package does not carry, and checks each file against a SHA-256:

- **Intel's graphics compiler** (a download of about 35 MB), which builds the XeSS kernels on your machine.
- **Two DLLs of xess-xmx**, `igdext64.dll` and `ControlLib.dll`, from its official release (a download of about 34 MB). Both carry parts of Microsoft's C/C++ runtime, so the package does not redistribute them. They are not modified.
- **Intel's XeSS, XeFG and XeLL DLLs**, from the XeSS SDK (a download of about 77 MB). It shows Intel's license and asks you to accept it first. The DLLs are not modified.

Installed, everything takes about 313 MB of disk. On first use, about 108 MB more are written to `cache/pages` in that folder: copies of Intel's three DLLs, laid out so that the system can load their pages from disk instead of holding them all in RAM. They are made on your machine from your own DLLs, and an update or uninstall removes them.

## Use

In Steam, open the game's properties and set its **launch options** to:

```
xebridge %command%
```

If Steam does not find it, use `~/.local/share/xebridge/xebridge %command%`. Outside Steam, put `xebridge` before the game's command. Starting through Steam has **not been tested yet**.

Then turn on FSR or DLSS in the game's settings, and press **Home** to open the menu.

**The first start stops the picture for about 10 seconds** while the XeSS kernels are compiled. The bridge shows no message on screen during that time, and the game then carries on by itself. Measured on three starts of The Lantern on 26 December 2026: 10.2 to 10.4 seconds, with an Arc B580 and a Ryzen 5 7600. A slower processor may take longer. The kernels are cached for later starts.

If something it needs is missing (a file, a supported GPU, XMX), the game starts and runs with its own upscaler, and the reason is printed to the game's standard error and shown in the menu.

**DLSS** is off unless you ask for it: `XESSB_SPOOF=ngx xebridge %command%` offers it to the game while the GPU still reports as Intel; `XESSB_SPOOF=nvidia` is for games that check the GPU vendor. Only The Lantern has been tested with DLSS: with the release package, at 3x and `XESSB_SPOOF=ngx`, on 26 December 2026. `nvidia` has not been tested with the release package.

## Update and remove

To update, unpack the newer package and run its `./install.sh`. Your settings are kept.

To remove, run `~/.local/share/xebridge/uninstall.sh`. It asks before deleting your settings and the compiled kernels.

## Tested games

On 26 December 2026 the release package was tested with all three games at 3x, and The Lantern also at 1x, 2x and 4x. The tables below are from 23 December 2026, made with the development setup, not with the release package.

| Game | Upscalers tried | Notes |
|---|---|---|
| The Lantern | FSR 3, FSR 4, DLSS | 1280x720 to 1920x1080, in a 2560x1440 window, HDR |
| Longshot | FSR 3.1 | 1743x981 to 2560x1440; has its own 60 fps cap |
| Castlevania: Curse of Darkness | FSR 3 | 2560x1440, used as anti-aliasing; has its own 60 fps cap |

Measured on 23 December 2026, Arc B580, 165 Hz monitor, no FPS Lock, Frame Pacing on Balanced, V-Sync on Game (The Lantern and Longshot ask for Mailbox). "Game" is what the game renders; "shown" is what was sent to the screen. One short run each.

| Game | Frame generation | Game fps | Shown fps |
|---|---|---|---|
| The Lantern, FSR 3 to XeSS | 1x | 93.2 | 93.2 |
| | 2x | 77.6 | 155.2 |
| | 3x | 69.9 | 209.6 |
| | 4x | 64.1 | 256.5 |
| Longshot | 3x | 59.7 | 179.1 |
| Castlevania | 3x | 60.0 | 180.0 |

Frame generation costs GPU time: in The Lantern the game's own rate drops as the multiplier goes up. Rates above 165 are not all displayed.

## Menu options

Press **Home**, or **Start+Select** on a gamepad, to open the menu. Settings are per game: each is saved in `~/.config/xessb/<executable>.conf`, named after the game's executable, so programs that run under the same one (an emulator, an interpreter, Proton) share a file. Until a game has its own, it reads `~/.config/xessb/config`, the file earlier versions used for every game; the bridge does not write to it, unless it cannot read the executable's name.

On a gamepad, the d-pad or the left stick moves, **A** confirms, **B** closes and **L1/R1** change tabs. **Menu button**, in the Advanced tab, takes another button or up to four held together; A, B, the d-pad, L1 and R1 only count in a combination, and triggers do not count.

While the menu is open the game gets no input from the gamepad, keyboard or mouse, and what is still held when it closes stays hidden from the game until it is let go.

| Option | What it does | What it costs |
|---|---|---|
| **XeSS Upscaling** | Replaces the game's FSR or DLSS. The render resolution still comes from the game's settings. Off: the game's own upscaler runs, with no frame generation. | About 0.2 frame of lag at 120 fps if fps does not rise (test application). |
| **Sharpness** | 0 to 100%, in steps of 5; 0 (the default) is off. Takes the place of the sharpening of the game's FSR, which does not run with XeSS on; if the game also sharpens after the upscaler, the two add up. Needs XeSS on. | About 0.1 ms of GPU time per game frame at 1440p (Arc B580, outside a game). |
| **Frame Generation** (1x to 4x) | Adds generated frames: more fps shown and smoother motion. | **Adds input lag** and uses GPU time. The game still responds at its own fps. |
| **Low Latency** (off by default) | Holds the game until the GPU is nearly free, so what you see follows a fresher input. Helps when the GPU is at its limit. | Costs fps, and with frame generation can make pacing uneven. In The Lantern at 3x it cost 4.4% of fps (23 December 2026). |
| **FPS Lock (shown)** | Caps the fps shown, generated frames included: a cap of 90 at 3x runs the game at 30. | A cap a bit under what the GPU reaches cuts lag. |
| **Frame Pacing** | When each frame is shown with frame generation. **Balanced** (default): even, first one sent at once. **Smooth**: the first one may wait up to 8 ms. **Legacy**: the older behaviour. | See the table below. |
| **V-Sync** | **Game** (default): as the game asks. **On**: no tearing. **Off**: shortest queue, may tear. **Relaxed**: like On, but a late image may tear. **Mailbox** (recommended): newest image, no tearing. | **On** adds lag, much more with frame generation. |

The **HUD** tab sets the format, position, scale and items of the HUD. The **Advanced** tab has the menu scale, the menu key and button, how the HUD is drawn (HUD copy), **Interpolate Game HUD**, **Warn on every HUD loss**, and XeSS settings that can stay at their defaults.

**Interpolate Game HUD** (off by default): Frame Generation interpolates the game's HUD together with the scene. Turn it on if the game's HUD flickers or leaves trails with Frame Generation. The game's HUD may then warp when the camera moves.

**The game's HUD with Frame Generation:** the bridge finds the game's HUD by itself, so that it is not interpolated. When it cannot, it interpolates the HUD with the scene and says so: once on screen for 3 seconds (`Game HUD not found: it is interpolated with the scene`), and in the menu for as long as it lasts. This needs no action from you. It happens when the upscaled image is not the size of the screen, when the game's image formats are not supported, or when the game's last pass cannot be matched. Nothing is said before XeSS has upscaled a frame of the game, nor once the HUD has been found in that launch.

**Warn on every HUD loss** (off by default): say it each time the HUD is lost, also after it was found. Each loss is one 3 second notice and a line in the menu while it lasts. A large game menu over the scene can count as a loss.

<p align="center">
  <img src="docs/images/menu-hud.png" width="940" alt="The menu's HUD tab: show performance HUD, format, position, scale, and a switch for each item">
  <br>
  <em>The HUD tab, drawn by the menu test outside any game.</em>
</p>

**Low Latency** is off by default because it costs fps. At 1x it is the bridge's own wait; at 2x and up it is the wait of xess-xmx, whose code ships with the bridge. In The Lantern at 1x it made no measurable difference.

### Input lag

**Frame generation adds lag.** These are the figures the menu shows. They come from the project's **own test application** (23 December 2026), **not from a game**; a game can add lag of its own, and input lag in games has not been measured.

<p align="center">
  <img src="docs/images/menu-pacing.png" width="940" alt="The menu's Frame Pacing explanation, with a table of the lag frame generation adds over 1x for each pacing mode, at 60 and 120 fps">
  <br>
  <em>Frame Pacing in the menu, drawn by the menu test outside any game.</em>
</p>

Lag added over 1x, in game frames:

| Frame Pacing | 60 fps: 2x | 3x | 4x | 120 fps: 2x | 3x | 4x |
|---|---|---|---|---|---|---|
| Legacy | 0.2 | 0.7 | 0.7 | 1.2 | 1.4 | 1.6 |
| Balanced | 0.2 | 0.7 | 0.8 | 1.1 | 1.3 | 1.5 |
| Smooth | 0.3 | 0.8 | 1.2 | 1.3 | 1.5 | 1.5 |

When the GPU is at its limit (same test application):

| | 1x | 3x |
|---|---|---|
| Low Latency | -1.0 frame (23 December 2026) | 27 to 28 ms less, with 25 ms of GPU work per frame (26 December 2026) |
| FPS Lock a bit under what the GPU reaches | -0.9 frame | about -0.8 frame |

With Low Latency left on for about a minute at 3x, the test application's lag crept up from 42-44 ms to 54-55 ms (26 December 2026). This was not seen in The Lantern over 200 seconds.

**Avoid V-Sync On with frame generation and no FPS Lock.** In the test application at 3x (23 December 2026) it took 170 ms from input to screen, against 37 ms with Mailbox.

## How it works

1. A Vulkan layer sits between the game and the driver.
2. It recognizes the game's FSR passes by the names inside their shaders, skips them and runs XeSS instead. For DLSS, it stands in for NVIDIA's library.
3. For frame generation, it hands each frame to XeFG and presents the real and generated images itself.
4. Intel's `libxess`, `libxess_fg` and `libxell` DLLs run inside the game's process, through a cut-down Wine runtime. They are not modified, neither on disk nor in memory.
5. XeSS's matrix kernels reach the GPU's XMX units through xess-xmx's `igdext64.dll`, Vulkan layer and Mesa driver, used only for games started with `xebridge`.

## Building from source

This repository holds source only. On x86_64 with `gcc`, the C library headers, `curl`, `tar`, `xz` and `unzip`:

```sh
./build.sh layer native pe    # the Vulkan layer, the native bridge and the Wine side
bash release/make-package.sh dist
```

The build downloads what else it needs (llvm-mingw, Intel's SDK headers, xess-xmx and Proton-CachyOS), each pinned by SHA-256.

## Known limits

**Not supported**

- FSR 4 loaded from an external library (`amd_fidelityfx_upscaler_vk.so`). Only the FSR 4 built into the game (v07 INT8) works.
- Games whose FSR shaders have their names stripped, or that use their own FSR variant: the game's upscaler runs as usual.
- Frame generation above 4x.

**Things you may notice**

- FSR 2 support has only been tested outside a game.
- The menu needs a game that takes input through SDL2 or SDL3 in its own process (the shared library, or built into the game with its functions exported). Windows narrower than 964 pixels get no menu or HUD.
- A game that reads the controller some other way, such as through another process or from SDL's raw joystick events, keeps receiving it while the menu is open; through another process there is no gamepad menu either. A game that asks SDL for the keyboard array only once, at startup, still sees the keys.
- Real mouse clicks on the menu have not been tested in a game.
- With frame generation on, game menus and loading screens are shown without the HUD. A stall in the game can also hide it for a few frames.
- Changing the window size or render resolution pauses frame generation; it came back by itself within a second in tests.
- Occasional long frames were seen in testing. Their cause is not settled.
- V-Sync values the display does not offer are greyed out. In Longshot (windowed, XWayland), On did not hold the frame rate to the refresh rate.
- With a 60 Hz screen mirroring the main one on Wayland, V-Sync held Wayland games to 60 shown fps.
- Other Vulkan layers may conflict with XeSS. This happened with the project's own latency probe; common overlays have not been tested.

## License

XeBridge is under the [MIT License](LICENSE). The package also carries Wine, vkd3d-proton, DXVK, xess-xmx, Mesa and SPIRV-Tools, each under its own license: see [THIRD_PARTY.md](THIRD_PARTY.md). Intel's DLLs are downloaded from Intel, under Intel's license.

This project is not affiliated with or endorsed by Intel, AMD, NVIDIA or the owners of the games named here.
