# ARMS Rearmed

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A static recompilation of *ARMS* (Nintendo Switch, version 5.5.1 or 5.4.0: the base game with one of those updates) into a native
Windows x86-64 program, built on [LAS Recomp](https://github.com/peiikai/LASRecomp)'s recompiler and Switch runtime
(by way of MUA3 Recomp and DOAX3 Recomp). The game's ARM64 code is translated to C and compiled for the PC; a Switch
runtime takes the console's place (graphics through Vulkan, audio, input, files, services).

**Status: playable offline.** Every offline mode has been played through at 60 fps with keyboard, mouse and
controller input: Grand Prix, Versus (Fight, Team Fight, V-Ball, Hoops, Skillshot, Hedlok Scramble, 1-on-100,
ARMS Test), Training, and the Badges, Gallery, Replays, Dashboard and Get ARMS screens. Shaders are prepared before
the game appears (a few seconds; about 12 s the first time after an install), so there is no stutter while it
starts and no model shows up late. **Local** (the Switch's local wireless) works between PCs on the same network, see
below. Online play, the web manual and the eShop aren't available: the game says so and stays in its menus. Details: [docs/CHANGES.md](docs/CHANGES.md).

No game files are included or ever committed, and the releases hold no game code: the game code is recompiled from
your own copy on your own PC. You need your own legally obtained copy of the game, its 5.5.1 or 5.4.0 update and the keys from
your own console.

![ARMS Rearmed's icon (original art, no game assets)](docs/icon/icon.png)

## Play with RecompLauncher

ARMS Rearmed works with [RecompLauncher](https://recomplauncher.com): install it from the launcher, then give Easy
Setup your ARMS XCI or NSP, its update NSP (5.5.1 or 5.4.0) and your `prod.keys`. The setup step recompiles the game for your PC
(about 10 minutes; nothing else to install), then Play starts it. Video, sound and controller settings are on the
game's page. Keep your XCI / NSP files where they are: the game reads its data from them.

## Play with the release zip

1. Download `ARMS-Rearmed-v<version>-Windows-x64.zip` from [Releases](https://github.com/VirtuaQuest/Arms-Rearmed/releases)
   and unzip it somewhere you can write to (Documents or Desktop, not Program Files).
2. Run `armslauncher.exe`. On **GAME FILES**, choose your base game (XCI or NSP), its update (NSP: 5.5.1 or
   5.4.0) and your `prod.keys`, then **INSTALL** (about 10 minutes the first time: extract, recompile, build, prepare the shaders).
3. **FIGHT!** on the PLAY page.

Needs Windows 10 or 11 (64-bit), a CPU with AVX2 (Intel 4th gen / AMD Ryzen or newer), a graphics driver with Vulkan
1.3, 8 GB of RAM (16 GB recommended) and about 2 GB free for the setup.

## Build from source (Windows)

1. Install [MSYS2](https://www.msys2.org) to `C:\msys64`, then in its UCRT64 shell:
   `pacman -S mingw-w64-ucrt-x86_64-clang mingw-w64-ucrt-x86_64-lld make mingw-w64-ucrt-x86_64-SDL3
   mingw-w64-ucrt-x86_64-ffmpeg mingw-w64-ucrt-x86_64-vulkan-devel mingw-w64-ucrt-x86_64-shaderc`
   (as LAS Recomp's `tools/setup_windows.ps1`).
2. Install [Python 3.12](https://www.python.org) (the `py` launcher).
3. Build the launcher once, from Git Bash or the MSYS2 UCRT64 shell in this folder:
   `export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"; make launcher dlls` (`dlls` copies the MSYS2 DLLs
   next to it, so it starts from Explorer).
4. Run `build\armslauncher.exe`. On **GAME FILES**, choose your base game (XCI or NSP), its update (NSP: 5.5.1 or
   5.4.0) and your `prod.keys`, then **INSTALL**: it makes the Python environment, extracts the game's code, recompiles it and
   builds the PC version (about 10 minutes the first time). Then **FIGHT!** on the PLAY page.

Only the game's code (exefs) and control data are copied out; the game data is read in place from your files through
`extracted/romfs.src`, which holds your title key: keep it private.

### By hand

```sh
py -V:3.12 -m venv .venv
.venv/Scripts/python -m pip install unicorn==2.1.4 capstone==5.0.9 lz4==4.4.5 pycryptodome==3.23.0 pillow==13.0.0
export MSYS_NO_PATHCONV=1 PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
.venv/Scripts/python -I tools/nsp_extract.py "C:/path/ARMS.xci" "C:/path/prod.keys" extracted --update "C:/path/update.nsp"
make gen PY=.venv/Scripts/python.exe      # about 30 s
make -j16 PY=.venv/Scripts/python.exe     # about 8 minutes the first time
tools/run.sh                              # or build/armsrecomp.exe extracted (log: arms.log)
```

## Playing

| Action | Keyboard / mouse | Controller (by position, as on the Switch) |
|---|---|---|
| Move, curve a punch | W A S D | Left stick |
| Left / right punch | Left / right mouse (or Backspace / Enter) | Bottom / right face button (B / A) |
| Grab | Middle mouse, or both mouse buttons | Both punches (A + B) |
| Jump / dash | Space / Left Shift | Top / left face button (X / Y) |
| Guard | Left Ctrl | Left stick press |
| Rush | Q or E | L or R |
| Pause (+) / (-) | Tab / M | Start / Back |
| Menu (controls, video, audio) | Esc or F1 | Home / Guide, or Back + Start together |

Everything can be rebound in game (Esc or F1, then Controls): keys, mouse buttons and controller buttons. Any
controller SDL 3 knows works (Xbox, PlayStation, Switch Pro, and more), with rumble. The launcher's GRAPHICS page
(and the in-game Video tab) set the window mode and size, the internal resolution (up to 4x, or dynamic), FSR 1
upscaling, SMAA and the aspect ratio. ARMS runs at its own 60 fps: its fights step once a frame. **3D detail** (Video
tab): Full keeps the fights' 3D at the game's highest resolution instead of letting the game lower it, which makes
4-player split screen much sharper (the default, except on integrated graphics).

**FSR 3 anti-aliasing (experimental).** Anti-aliasing has a third choice, AMD FSR 3: temporal anti-aliasing that builds
each picture over several frames, for the smoothest edges and steadier fine detail. The recomp gives it the motion of
everything on screen (the camera, the fighters, their arms, the crowd) and marks animated surfaces and effects so they
don't smear. It works for every player in split screen (each view keeps its own history) and with every internal
resolution, Dynamic included. AMD's FSR 3 library ships with the game (its license: `AMD-FidelityFX-LICENSE.txt`).

**2 to 4 players.** Choose 2P, 3P or 4P in the game (Versus, Grand Prix, the tutorial) and each player gets a
controller of their own; player 1 also plays with the keyboard. One controller short, the keyboard is player 1 and
the controllers are players 2 on. Controllers that show a player number light it. The in-game menu's Controls tab
has a row per player under **Players**: left / right gives that player another controller (it swaps with whoever had
it). Arrange them there before choosing 2P to 4P and the game keeps that order. **Identify controllers** makes each
one vibrate, and **Controller names** lets you name each controller ("Sam", "Blue Pro Controller"), shown in the
Players rows and on screen.

## Local play between PCs (LAN)

The game's own **Local** mode (on the Switch: local wireless between consoles) works between PCs on the same
network. Each PC runs its own copy of ARMS Rearmed, and each player fights full-screen on their own PC. Up to 8 PCs
can join one lobby, each with one or two players, as on the console.

**Before the first game (on every PC)**

1. Install ARMS Rearmed with the **same ARMS update** on every PC (all 5.5.1 or all 5.4.0). A PC with a different
   version can't see or join the lobby.
2. Connect the PCs to the same network (the same router, by cable or Wi-Fi).
3. Make that network **Private** in Windows: Settings → Network & internet → your Wi-Fi or Ethernet → Network
   profile type → **Private**. On a Public network, Windows blocks other PCs.
4. Let the game through Windows Firewall. In the launcher (`armslauncher.exe`), open the **LAN PLAY** page and click
   **Allow ARMS Rearmed through Windows Firewall**, then say Yes when Windows asks for administrator rights. (Without
   this, Windows asks the first time a lobby opens, and in fullscreen that question can hide behind the game.)
   With RecompLauncher, run `armslauncher.exe` from the game's folder once to use the button, or answer Windows'
   question when it appears.

**Playing**

1. **Host:** start the game, choose **Local** in the main menu, then **Create Lobby** and set up the lobby as on
   the console.
2. **Everyone else:** start the game and choose **Local**. The host's lobby appears in the list after a moment: pick
   it to join.
3. Fight. The host chooses the modes, as on the console. To leave, back out of the lobby. If the host leaves or its
   game closes, the others are told and return to the menu.

**If the lobby doesn't show up**

Some networks don't let PCs find each other by themselves: Wi-Fi with "client isolation" or a guest network, two PCs
on different networks, or a VPN such as [Tailscale](https://tailscale.com) or [ZeroTier](https://www.zerotier.com)
(for friends who aren't at the same place). Then the joining PC connects by the host's address instead:

1. On the **host's** PC, find its address: the launcher's **LAN PLAY** page shows "This PC is 192.168.1.20 on the
   network", and the in-game menu (Esc or F1) shows it on the **LAN Play** tab as **This PC on the network**.
2. On the **joining** PC, set **Find lobbies** to **At the other PC's address** (in game: **At an address**), and
   enter the host's address as **The other PC's address**. Several hosts: separate their addresses with spaces.
3. Choose **Local** again: the host's lobby is in the list.

**The settings.** The same three settings are in the launcher's **LAN PLAY** page and on the in-game menu's
**LAN Play** tab. Changes in game take effect the next time you open Local.

| Setting | What it does |
|---|---|
| **Find lobbies** | **Automatic** (the default): lobbies on this network show up by themselves. **At the other PC's address**: only the host at the address you enter. **Off**: no local play (as a Switch in airplane mode). RecompLauncher's game page has this choice too (**LAN play**). |
| **The other PC's address** | The host's address, like `192.168.1.20`. Needed with "At the other PC's address". With Automatic it's optional: that PC is also asked for its lobbies. |
| **This PC's address** | Leave it empty (automatic). Set it only if this PC has several networks (a VPN and Wi-Fi, two adapters): then enter this PC's address on the network the other PCs share, such as its Tailscale address. |

**Still not working?**

- Check that both PCs have the **same ARMS version** and that the firewall rule is there (click the launcher's
  button again: it replaces the rule).
- Check that the network is **Private** on both PCs.
- Third-party antivirus firewalls (Norton, Bitdefender, and others) need ARMS Rearmed (`armsrecomp.exe`) allowed
  as well.
- For routers, VPN access lists or other firewalls, the ports are **41452 (UDP and TCP)** for finding and joining
  lobbies and **12345 (UDP)** for the fights.
- The log (`armsrecomp.log` next to the game) has a `[lan]` line for each PC that joins or leaves.

Online play (Nintendo's servers) isn't available: this is Local only, between PCs that can reach each other.

## Making a release

From the MSYS2 UCRT64 shell (with `nasm` and `zip` installed as well): `make deps-windows` (an LGPL-only FFmpeg),
`make gen-helper` (the extractor and recompiler frozen with PyInstaller), `tools/fetch_zig.sh` (the pinned compiler),
then `make dist`: `build/dist/ARMS-Rearmed-v<VERSION>-Windows-x64.zip`. It checks that no game code, game files, GPL
codec libraries or paths of the build machine are inside. Attach it to a GitHub release whose tag is `v<VERSION>`;
`recomplauncher.json` inside tells RecompLauncher how to set the game up.

## Credits

- **LAS Recomp** by Peiikai and contributors (MIT License, `LICENSE.LASRecomp`): the recompiler and the runtime.
- Third-party components keep their own licenses (`third_party/`): SDL 3, Dear ImGui, FFmpeg, AMD FSR, SMAA, and the
  Baloo 2 font (SIL Open Font License) the launcher uses. The release's bundled components, their licenses and
  their sources: [docs/THIRD_PARTY.md](docs/THIRD_PARTY.md).
- [Switchbrew](https://switchbrew.org) documentation.

*ARMS* is a trademark of Nintendo. This project is not affiliated with or endorsed by Nintendo. The launcher's look is
original: no game art, fonts or logos.
