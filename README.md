# 3DNewWorld

[![release](https://img.shields.io/github/v/release/gminustwo/3dnew-world?filter=v%2A&sort=semver&display_name=tag&label=release&color=orange)](https://github.com/gminustwo/3dnew-world/releases/latest)
[![downloads](https://img.shields.io/github/downloads/gminustwo/3dnew-world/total?label=downloads&color=brightgreen)](https://github.com/gminustwo/3dnew-world/releases)
[![Discord](https://img.shields.io/discord/1576869915988598784?label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/WaQCam2WfB)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/rengar)

**3DNewWorld** runs *Super Mario 3D World + Bowser's Fury* (Nintendo Switch, 2021) natively on Windows, macOS
(Apple Silicon) and Linux, including the Steam Deck, with an experimental Android version. The game's code is
statically recompiled; its graphics run on Vulkan. It was called **3DWorldRecomp** until v1.3.1: a copy set up before
then keeps its files, settings and shortcuts and updates in place.

Bug reports go on [Issues](https://github.com/gminustwo/3dnew-world/issues), feature requests on
[Discussions](https://github.com/gminustwo/3dnew-world/discussions/categories/feature-requests).

> [!NOTE]
> **No game files are included.** You need your own copy of Super Mario 3D World + Bowser's Fury for Nintendo Switch,
> version **1.0.0** (the cartridge's) or **1.2.2** (updated), dumped from your own console. Nothing from the game is in
> this repository or in the release downloads; the game is recompiled on your PC from your files the first time you
> set it up.

> [!IMPORTANT]
> **Bug reports:**
>
> Use the **Bug report** form on [Issues](https://github.com/gminustwo/3dnew-world/issues/new/choose) and attach the
> log of the run where the problem happened: each start writes a new one in the `logs` folder, named by its date and
> time (`3dnewworld_2026-12-10_19-30-05.log`). [Reporting a problem](#reporting-a-problem) says where it is on each
> platform.

## Features

- Super Mario 3D World and Bowser's Fury, game versions 1.0.0 and 1.2.2
- 60, 90, 120 or 144 frames per second (F1 menu, Video tab: Frame rate). The game itself still runs at its own 60
  steps a second, so its speed, physics and timing stay the Switch's: the frames in between show the camera and the
  characters partway to the next step
- Any resolution up to 8K, with Eden's scaling filters (bilinear, nearest neighbor, bicubic, Gaussian, Lanczos, area)
  and AMD FSR 1 with a sharpness setting; SMAA or FXAA anti-aliasing; anisotropic texture filtering; V-Sync off,
  mailbox, FIFO or FIFO relaxed; an option to keep the GPU at its full clock speed
- Any aspect ratio, wider or taller than 16:9 (21:9, 32:9, the Steam Deck's 16:10, 4:3): the world fills the
  screen, and the HUD, menus and speech bubbles are placed for it, not stretched (Original 16:9 is an option)
- Field of view (F1 menu, Gameplay tab)
- Local co-op for up to four players: each controller after the first is the next player. The controller you play
  with is player 1, even when another one is connected
- Online co-op: the game's Local Wireless Play carried over the internet. One player makes a room and gets a code,
  friends join with it (or from the list of public rooms); the copies talk directly when they can and through a
  relay when they can't, on any home network (or always through the relay, so no one sees another player's internet
  address). A panel shows each player's frame rate and distance when there's lag. Hosting on your own port, with no
  server at all, is still there (F1 menu, Online tab; see [Online co-op](#online-co-op))
- Online Play through Nextendo Network: the game's own Online Play - join a friend's game or make a room - with a free
  Nextendo account, a community-run service in place of Nintendo's retired servers (F1 menu, Online tab; see
  [Online Play through Nextendo Network](#online-play-through-nextendo-network))
- Cheats tab: Wii U movement and physics (the game's own switch: Mario and friends move as in the Wii U original),
  360-degree movement (the stick isn't snapped toward the eight directions), and amiibo: put any of the game's amiibo
  on player 1's controller, no figure needed
- Motion controls: your controller's gyro is the game's motion sensor (the touch cursor follows where you point, R
  touches), also through Steam Input; or hold R and the left stick moves the cursor, touching only where you stop it
- Rumble with a strength setting, and HD rumble: the game's own two-tone vibration on a Switch Pro Controller,
  a single Joy-Con or a DualSense over USB (F1 menu, Controls tab)
- Mouse camera (Controls tab): while a course or the world map is on, the mouse turns the camera, with its own speed
  and direction each way; its buttons and wheel can be bound like keys; a middle click lets the mouse go
- The game's button prompts drawn for your controller - Xbox, PlayStation, Switch or keyboard - in the game's style
- 5.1 and 7.1 surround sound: the game's own 5.1 mix on as many speakers as your output has
- Emulator mods (F1 menu, Mods tab): game file (RomFS) mods made for Ryujinx / yuzu or a modded Switch, and
  Atmosphere cheat files; texture mods (PNG or DDS) and a texture dump to make them from
- Save import: the start screen lists the saves Ryujinx, yuzu, suyu, Sudachi, Citron, Eden and torzu keep on this
  computer
- Shaders built on the start screen before the game starts, so nothing hitches the first time it's drawn: the first
  start builds the whole game's (about 1,800 shader programs, read from your own game files): a few seconds on a fast
  PC, longer on a Steam Deck or a phone (up to a few minutes, once); later starts are quicker
- Discord status (Rich Presence): your Discord profile shows that you're playing, where (the course, the world map,
  Lake Lapcat, an online co-op room) and for how long. Only the Discord app on your computer is told; F1 menu,
  Gameplay tab turns it off. Windows, macOS and Linux
- The start screen shows the game's own title pictures (from your files) and checks for updates
- Report a bug from inside 3DNewWorld (F1 menu: Report a bug): your answers and the log go to
  [Issues](https://github.com/gminustwo/3dnew-world/issues) under your own GitHub account

## Requirements

- **Windows:** Windows 10 or 11, 64-bit
- **macOS:** a Mac with Apple Silicon (M1 or newer) and macOS 15 or newer
- **Linux:** a 64-bit x86 distribution with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36, Arch, SteamOS on
  the Steam Deck, ...)
- A graphics card with a Vulkan 1.3 driver (any current NVIDIA, AMD or Intel driver; on Linux, Mesa's RADV / ANV or
  NVIDIA's). A 64-bit x86 CPU with SSE4.2; AVX2 (2013 or newer) runs the game code faster
- 8 GB of RAM (16 GB recommended), and about 4 GB of disk once set up (the game files and the recompiled game),
  plus about 1 GB while the setup builds the game's code
- Your own Super Mario 3D World + Bowser's Fury game files, version 1.0.0 or 1.2.2, **extracted**: a folder holding
  `exefs` and `romfs` (extract both from your own dump with your usual Switch tools; for 1.2.2, with the update
  applied), or a [`.nup`](https://github.com/a55uka/nup) file of your dump (the base game and its updates in one
  file: 3DNewWorld unpacks the newest version in it that it runs). 3DNewWorld never asks for keys.

## Getting started

### Windows

1. Download `3DNewWorld-<version>-windows.zip` from [Releases](https://github.com/gminustwo/3dnew-world/releases)
   and extract it somewhere you can write to (e.g. Documents or a games folder - not Program Files).
2. Run `3dnewworld.exe`. The start screen asks for your game files: choose the folder that holds `exefs` and
   `romfs` (or your `.nup` file: **Game file (.nup)**), then **Set up**. It copies what it needs and recompiles the game on your PC. This happens once and takes
   a few minutes. **Use all processor cores**, above **Set up** (on by default), recompiles on every core of your
   CPU. If setup fails, or your PC freezes or restarts during it, turn it off: setup then uses half of the cores,
   which takes longer but is easier on the processor. It's also in Settings > Prelaunch.
3. Press **Play**.

Everything 3DNewWorld writes - game files, saves, settings (`3dnewworld.ini`), logs - stays in its own folder,
apart from a short note of where that folder is (`%LOCALAPPDATA%\3DWorldRecomp\copies.txt`) so that newer versions
find it.

### macOS (Apple Silicon)

1. Download `3DNewWorld-v1.0.0-macOS.dmg` from [Releases](https://github.com/gminustwo/3dnew-world/releases),
   open it and drag **3DNewWorld** onto **Applications**.
2. 3DNewWorld isn't notarized by Apple, so macOS won't open it as downloaded. Open Terminal once and run:

   ```
   xattr -dr com.apple.quarantine /Applications/3DNewWorld.app
   ```

   This clears the "downloaded from the internet" mark from the app and from the tools inside it that recompile
   the game: without this, macOS stops them. Do it again after each update.
3. Open 3DNewWorld. The start screen works as on Windows: choose the folder that holds `exefs` and `romfs`,
   **Set up**, then **Play**.

Everything it writes goes to `~/Library/Application Support/io.github.sm3dwrecomp`. The first time each effect
appears, MoltenVK compiles its shader for Metal, which can show as a brief hitch. More in
[docs/macos.md](docs/macos.md).

### Linux

1. Download `3DNewWorld-v1.0.0-linux-x86_64.AppImage` from
   [Releases](https://github.com/gminustwo/3dnew-world/releases) and make it executable (`chmod +x`, or in your file
   manager: Properties -> Permissions -> executable).
2. Run it. The start screen works as on Windows: choose the folder that holds `exefs` and `romfs`, **Set up**, then
   **Play**.

Everything it writes goes to `~/.local/share/3dnewworld`. If the AppImage won't start with a FUSE error, install
your distribution's `fuse3` package. More in [docs/linux.md](docs/linux.md).

### Steam Deck

1. In Desktop Mode, put the AppImage in your home folder (e.g. `~/Games/3DNewWorld/`), right-click it ->
   Properties -> Permissions -> "Is executable", and copy your game files (the folder with `exefs` and `romfs`) onto
   the Deck or its SD card.
2. Run the AppImage, choose the game folder and **Set up** (once; it takes a while on the Deck). Do this in Desktop
   Mode: the file picker is a desktop file dialog.
3. Add it to Steam: Games -> Add a Non-Steam Game to My Library -> Browse (set the file type to "All Files") -> the
   AppImage. It then starts from Game Mode.

### Android (experimental)

The Android app can't set the game up on the phone: 3DNewWorld on your computer builds it for the phone. The whole
setup in 90 seconds:

https://github.com/user-attachments/assets/d7bfbf40-c021-4fb0-8e23-9b0ddbacaecb

1. On your computer, with the game set up: **Settings > Prelaunch > Build for Android** (it takes about as long as
   the setup did). On a Mac it needs 3DNewWorld 1.3.2 or later: the macOS app before it couldn't build for Android.
2. Install `3DNewWorld-<version>-android.apk` from the same release on the phone, and open it once.
3. Connect the phone with USB (File transfer) and copy the `extracted` folder that **Build for Android** made into
   `Android/data/io.github.sm3dwrecomp/files` on the phone (about 3 GB).
4. Open 3DNewWorld on the phone. It needs Vulkan 1.3 (Android 13 or newer in practice) and a controller.

It's new on phones: one player's Mali-G715 phone got into the game (issue #12), with problems v1.3.0 addresses. The
first start builds all the game's shaders, which takes a few minutes on a phone (once). If it doesn't start or
something looks wrong, please report it on the [Issues page](https://github.com/gminustwo/3dnew-world/issues) with
its log: the newest file in `logs`, in the same folder as `extracted`, `Android/data/io.github.sm3dwrecomp/files`,
which the phone's own file manager usually hides: connect the phone to the computer with USB (File transfer) as in
step 3 and copy it from there (or `adb pull /sdcard/Android/data/io.github.sm3dwrecomp/files/logs`). Each start writes
a new log named by its date and time and keeps the newest 10, so the one of the problem is still there after you open
the app again. More in
[docs/android.md](docs/android.md).

### Updating

The start screen checks for a new version and offers it: **UPDATE TO ...** under PLAY. On Windows and with the
AppImage (Linux, Steam Deck), **Update now** downloads and installs it in place - your shortcuts (Steam, Playnite)
keep working, including ones to `3dworldrecomp.exe` from before the rename - and 3DNewWorld restarts by itself; on macOS it opens the download page. Your game files, saves and settings stay; if the new version
needs the game code built again, the start screen does that from the game files already there. The check only asks
GitHub for the newest release; turn it off in Settings > Prelaunch (Check for updates).

### RecompLauncher

Releases include a setup, settings and save profile for RecompLauncher: [`recomplauncher.json`](recomplauncher.json), a
plain file at the root of this repository. RecompLauncher then sets the game up from your own copy, shows 3DNewWorld's
settings on the game's page and backs up the `save` folder. See [docs/recomplauncher.md](docs/recomplauncher.md) for
what it needs and the setup command. Linux keeps its standalone AppImage.

### Starting from a launcher (Playnite, Steam, ...)

Two arguments start 3DNewWorld without its start screen, for a game launcher's shortcut (Playnite: the game's
Actions; Steam: Properties -> Launch Options; the AppImage takes them too): `--play` builds the shaders and goes
straight into the game; `--preload-shaders` does the same. Until the game files are set up, both open the start
screen as usual.

**3DNewWorld's own menu** (graphics, controls, audio, cheats, quitting): **F1**, or on a controller both sticks
pressed in, or Back + Start. Fullscreen: F11 or Alt+Enter. Screenshot: F12, or a controller's Capture / Share
button; they go in the `screenshots` folder (next to the program on Windows and Linux, in 3DNewWorld's data folder on
macOS and Android).

## Online co-op

The game's Local Wireless Play, over the internet: each player runs their own copy, and the game keeps everyone in
step as it does with Switches side by side. Settings are in the F1 menu, Online tab. Every way to get online - a room
code, your own port, and Online Play through Nextendo Network - in two minutes:

https://github.com/user-attachments/assets/f8ce242b-5608-4550-9b67-5ae4ec836d0c

- **Host:** in the game, Local/Online > Local Wireless Play > Create Room. The menu's **Your room code** (hidden until
  you ask, so it stays out of screenshots and streams) or **Copy my room code** gives you the code for your friends.
  **Show my room to everyone** also lists the room for players who join without a code.
- **Join:** enter the friend's code as **Room code**, then Local/Online > Local Wireless Play > Join Game. With no code,
  the game's room list shows the public rooms.
- **Join any public room** (Settings > Online): with no code, the room list holds only the fullest public room that
  still has space, so one press joins it.

**Connection** picks how the copies reach each other:

- **Direct first** (the default): the copies talk directly when they can - the least lag, most of all between players
  near each other - and through Cloudflare's relay when they can't. The players your copy talks to directly can find
  out your internet address (the game never shows it).
- **Private relay**: play always goes through Cloudflare's relay, so no player can find out another's address. Works on
  any home network, including mobile and carrier-shared connections; a little more lag (in a test on one PC, about
  30 ms more there and back than a direct link).
- **Host on my own port**: no room service. The host's router must let the others in (the port is opened by UPnP when
  the router allows it, or by hand); the others type the host's address. Copies from before room codes (v1.0.x) play
  only this way.

Private relay and Direct first meet in one room: between a player on Private relay and any other, play goes through
the relay. Copies from v1.1.0 had Private relay as the default and keep the setting they have; switch to Direct first
for less lag. In a room of three or four, the players link to each other too, not only to the host, so one player's
moves reach another without a detour through the host's connection (with copies of v1.1.0 in the room, those go
through the host as before).

**Less lag.** Every player's copy has to run at full speed (60 fps). A copy that can't falls behind the others, and
the game then says "Your network connection is unstable" even when the connection is fine: lower that copy's graphics
settings (the Video tab: resolution, anti-aliasing). Distance alone doesn't slow the game (in a test with 220 ms
between two copies, both ran at full speed), but the farther a player is, the later their moves reach the others.
Every player's play passes through the host's copy, so the player with the steadiest connection (cable rather than
Wi-Fi), a fast PC and the shortest distance to the others should host. **Players' connection** (same menu) shows a
small panel with each player's frame rate and distance from you in milliseconds, there and back: by default it comes
up when there's lag - a game below full speed, a copy at its limit (its frame rate in red), or a player more than
150 ms away - and says which it is.

Private relay and Direct first use this port's room service, a small Cloudflare Worker (its code: `service/relay/`).
It sees the room code, the game's room details (the player count, and the host's name for a public room) and each
connection's address while it puts players in touch; it keeps no addresses. Play itself is encrypted between the
copies (WebRTC), so the relay passes it on without being able to read it. The relay has a monthly allowance; if it's
used up, Private relay rooms can't start until the next month, and Direct first or your own port still work.

### Online Play through Nextendo Network

The game's own Online Play (Local/Online > Online Play) works through [Nextendo Network](https://nextendo.network), a
community-run service that stands in for Nintendo's retired servers. Nintendo's servers are never contacted.

1. Make a free account at nextendo.network, confirm its e-mail and link your Discord account (Nextendo refuses the
   login otherwise).
2. F1 menu (or the start screen's Settings), Online tab: **Nextendo Network > Account: Sign in**. Nextendo's page opens
   in your browser: sign in there and allow the port. Your password goes only to Nextendo.
   No browser handy (a Steam Deck)? **Sign in with your phone** shows a QR code instead: scan it, sign in on Nextendo's
   page on the phone and allow "3DNewWorld (phone sign-in)", and the game finishes signing in by itself.
3. In the game: Local/Online > Online Play. Without a sign-in the game goes back to its menu, and a note over the game
   says where to sign in.

The sign-in stays on this computer in `nextendo_account.json`, next to your settings (`3dnewworld.ini`): don't
share that file. **Sign out** deletes it; turning **Online Play** off keeps you signed in but gives the game no
internet. The friends you play with are your Nextendo friends (add them at nextendo.network).

One Nextendo account is online on one device at a time: to play together on two devices (a PC and a Steam Deck),
use two accounts that are friends.

Every player's game has to play exactly the same, or the game ends the session ("An error has occurred") as soon as
someone moves. So while you're in Online Play - as in an online co-op room - the options that change how the game plays
are the game's own: a 16:9 view, 60 fps, the game's field of view, 360-degree and Wii U movement off, maximum GPU clocks
off. A note over the game says which of yours were set aside, the menu shows those rows grayed out, and your choices
come back when you leave. Play with others on 3DNewWorld 1.3.1 or later: older versions don't do this.

When something goes wrong, the game's error code shows over the game for a few seconds and goes into the log:
2306-0802 means Nextendo refused the login (an e-mail not confirmed, Discord not linked, or the account online
somewhere else); 2618-0201 means the game's NAT check failed (a VPN, a strict router or firewall); other 2618-xxxx
codes mean no connection to the other player, from either side's network or firewall. When Nextendo's NAT-check server
answers on only one of its two ports (it did on 2026-12-05), the port sends the game's NAT check to the one that
answers - the log says so.

The port sends your Nextendo sign-in only to nextendo.network. The phone sign-in's one-time code comes back through
the port's small sign-in helper (`service/nxauth`, a Cloudflare Worker), which keeps it at most three minutes for the
game to pick up; the code is useless without a secret that never leaves your computer, and the helper keeps no logs.
The game's own traffic goes to Nextendo's servers, over TLS checked against Nextendo's server key. Local Wireless Play
(above) is separate and needs no account.

## Reporting a problem

The quickest way is from 3DNewWorld itself: **Report a bug** in the F1 menu (or in Settings on the start screen)
asks the form's questions, fills in your setup, and sends the report to
[Issues](https://github.com/gminustwo/3dnew-world/issues) with the log of the run you pick - this run's, or the run
before's after a crash. You sign in with your GitHub account (a code to enter at github.com/login/device), so the
report is yours: GitHub tells you of replies, and you can add screenshots there. In the log it sends, your home folder
is written as `~` (`%USERPROFILE%` on Windows).

Or open an issue on the [Issues](https://github.com/gminustwo/3dnew-world/issues/new/choose) page and pick **Bug
report**: the form asks for what helps. Please check the open issues first, and report one problem per issue. What to
have at hand:

- **The version**: in the lower right corner of the start screen, e.g. "Version 1.0.0", and your game's version (1.0.0
  or 1.2.2, under the start screen's status). A newer version may already fix it: the start screen offers it.
- **What happened and where**: the world and course (or the menu, map, cutscene or start screen), the moment, whether
  it happens every time, and how to get there.
- **The log (required)**: a bug report needs the log of the run where the problem happened. Each start of
  3DNewWorld writes a new log in the `logs` folder, named by the date and time it started
  (`3dnewworld_2026-12-10_19-30-05.log`), and keeps the newest 10, so starting it again doesn't overwrite the one you
  need: attach the one from the run with the problem. Drag it into the issue. The `logs` folder is in 3DNewWorld's
  folder (on the start screen, **Settings > Prelaunch > Game files**: Show in Explorer / Open folder / Show in
  Finder):
  - Windows: `logs` next to `3dnewworld.exe`
  - Linux and Steam Deck: `~/.local/share/3dnewworld/logs`

  - macOS: `~/Library/Application Support/io.github.sm3dwrecomp/logs`
  - Android: `Android/data/io.github.sm3dwrecomp/files/logs`

  Before v1.3.4 there was one log, `3dnewworld.log` (`3dnewworld.previous.log` for the run before; `3dworldrecomp.log`
  before v1.3.1), in that folder itself: v1.3.4 moves those into `logs` the first time it starts.

  It notes your build, your PC and graphics card, your settings and what you change, each course you load, the frame
  rate, and how the run ended, each line with the time. Nothing leaves your PC unless you attach it, and your home
  folder is written as `~` (`%USERPROFILE%` on Windows), so your user name isn't in it.
- **Your setup**: the controller (and whether you start 3DNewWorld through Steam or another launcher), your display,
  aspect ratio and frame rate, mods or a texture pack, your CPU and graphics card.
- **A screenshot or a short video** for anything you can see. For a graphics problem, press **F9** at the spot: it
  saves a capture of that frame in `build/f9_<frame>/` in 3DNewWorld's folder (zip it up).
- **Your save** can help too: zip up the `save` folder, in the same folder.

Ideas and feature requests go on
[Discussions > Feature Requests](https://github.com/gminustwo/3dnew-world/discussions/categories/feature-requests)
instead, where others can upvote them; if someone asked already, upvote theirs.

## Credits

- 3DNewWorld is built on [PrimeRecomp](https://github.com/gminustwo/primerecomp) (MIT), itself a fork of
  [LAS Recomp](https://github.com/peiikai/LASRecomp) (MIT).
- The high frame rates and the Wii U movement and 360-degree movement options follow
  [Super3D](https://github.com/vfjoo888/Super3D) (MIT, copyright vfjoo888: `third_party/super3d/LICENSE`), whose hooks
  and the game's structure layouts they use.
- The scaling filters follow the [Eden](https://git.eden-emu.dev/eden-emu/eden) emulator's.

## Legal

3DNewWorld is a fan project. It is not affiliated with, endorsed by or sponsored by Nintendo. *Super Mario 3D World*,
*Bowser's Fury* and *Mario* are trademarks of Nintendo. No game files, game code, assets or fonts are included - not
in this repository and not in release builds. You must provide your own legally obtained copy of the game.

## License

3DNewWorld's code - LAS Recomp's, PrimeRecomp's and the changes made for Super Mario 3D World + Bowser's Fury - is
open source under the [MIT License](LICENSE). Third-party components keep their own licenses: Dear ImGui (MIT), Vulkan
Memory Allocator (MIT), SMAA (MIT), AMD FSR 1 (MIT), AMD's FSR API headers (MIT), AMD's FSR 3 / 4 runtime in the
Windows release (AMD's license, binary form only: `AMD-FSR-LICENSE.md` next to the executable), bcdec (MIT), miniz
(MIT), Project Nayuki's QR Code generator (MIT), code ported from Ryujinx (MIT), Super3D's hooks (MIT), the Baloo 2 font (SIL OFL 1.1), SDL 3 (zlib), FFmpeg
(LGPL 2.1+, linked dynamically), shaderc (Apache 2.0), online co-op's libdatachannel and libjuice (MPL 2.0),
usrsctp (BSD 3-clause), plog (MIT) and Mbed TLS (Apache 2.0), the Zig compiler (MIT; its LLVM / Clang / LLD: Apache 2.0 with
LLVM exceptions; its C library headers keep their own licenses) and the game code generator helper's bundled libraries
listed below (Unicorn is under the GPL: the helper is a separate program the setup runs, and its sources are this
repository plus Unicorn's published sources). The license covers 3DNewWorld's code only - it grants nothing for
Nintendo's game, which you must supply yourself.

### Source code of bundled third-party components

The Windows release includes these components; their source code for the exact versions shipped is available here:

| Component | Version | License | Source |
|---|---|---|---|
| FFmpeg (LGPL configuration: only the codecs the game's movies use) | 9.0.2 | LGPL 2.1+ | https://ffmpeg.org/releases/ |
| SDL 3 | 3.4.18 | zlib | https://github.com/libsdl-org/SDL/releases/tag/release-3.4.18 |
| shaderc (GLSL to SPIR-V) | 2026.4 | Apache 2.0 | https://github.com/google/shaderc |
| libdatachannel (online co-op: WebRTC; one change, `tools/build_netdeps.sh`) | 0.24.9 | MPL 2.0 | https://github.com/paullouisageneau/libdatachannel/archive/refs/tags/v0.24.9.tar.gz |
| libjuice (online co-op: ICE) | 9924b45 | MPL 2.0 | https://github.com/paullouisageneau/libjuice/archive/9924b454794e00237192c799b7d07d9c7b00af2e.tar.gz |
| usrsctp (online co-op: SCTP) | 6a768c4 | BSD 3-clause | https://github.com/paullouisageneau/usrsctp/archive/6a768c4618ca2442cfda21064075f84ff94c1863.tar.gz |
| plog (online co-op: logging) | 94899e0 | MIT | https://github.com/SergiusTheBest/plog/archive/94899e0b926ac1b0f4750bfbd495167b4a6ae9ef.tar.gz |
| Mbed TLS (online co-op: DTLS, TLS) | 3.6.8 | Apache 2.0 | https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-3.6.8 |
| libiconv (used by SDL 3) | 1.19 | LGPL 2.1+ | https://ftp.gnu.org/pub/gnu/libiconv/ |
| GCC runtime: libgcc, libstdc++ | 16.2.0 | GPL 3.0 with the GCC Runtime Library Exception | https://gcc.gnu.org/ |
| winpthreads (mingw-w64) | 14.0.0 | MIT / BSD | https://www.mingw-w64.org/ |
| Zig (builds the game code during setup; includes LLVM, Clang, LLD) | 0.17.0 | MIT; LLVM: Apache 2.0 with LLVM exceptions | https://ziglang.org/download/0.17.0/zig-0.17.0.tar.xz |
| PyInstaller (packs the game code generator) | 6.22.3 | GPL 2.0+ with bootloader exception | https://github.com/pyinstaller/pyinstaller/releases/tag/v6.22.3 |
| CPython (game code generator) | 3.12.10 | PSF | https://github.com/python/cpython |
| Capstone (game code generator) | 5.0.9 | BSD 3-clause | https://pypi.org/project/capstone/5.0.9/ |
| Unicorn (game code generator) | 2.1.4 | GPL 2.0 (Python bindings: BSD) | https://pypi.org/project/unicorn/2.1.4/, https://github.com/unicorn-engine/unicorn |
| python-lz4 (game code generator; includes LZ4) | 4.4.5 | BSD 3-clause; LZ4: BSD 2-clause | https://pypi.org/project/lz4/4.4.5/ |
| Baloo 2 font (SemiBold) | 1.640 | SIL OFL 1.1 | https://github.com/EkType/Baloo2 |
| SMAA (shader and lookup textures, built in) | 2013 (repository master) | MIT | https://github.com/iryoku/smaa |
| miniz (its inflater, built in) | 3.1.2 | MIT | https://github.com/richgel999/miniz |
| QR Code generator (C, built in: the Nextendo phone sign-in) | 1.8.0 | MIT | https://github.com/nayuki/QR-Code-generator/tree/v1.8.0/c |
| AMD FSR SDK runtime: `amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll` (AMD's signed binaries; FSR 3 / 4) | 2.4.0 | AMD's license (binary redistribution; `AMD-FSR-LICENSE.md`) | https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0 (`tools/fetch_ffx.sh`) |

The build scripts that fetch and build these (with checksums) are in this repository: `tools/build_deps_windows.sh`
and `tools/3dwgen.spec`. The Windows build takes SDL 3, shaderc, libiconv and the compiler runtime from MSYS2's
UCRT64 packages (https://packages.msys2.org, which links each package's source).

The Linux AppImage bundles the same kinds of components (SDL 3, the same LGPL FFmpeg configuration, shaderc, Zig and
the game code generator helper with CPython, PyInstaller, Capstone, Unicorn and python-lz4, and the Baloo 2 font),
built by `tools/linux/build_deps.sh` and `tools/linux/gen_helper.sh`. The C / C++ runtime (glibc, libstdc++), the
Vulkan loader and the GPU drivers are the system's and are not bundled.
