# WhiteRecomp

<a href="https://recomplauncher.com/game/whiterecomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a> <a href="https://discord.gg/akt9j2qSM9"><img alt="Join the Discord" src="https://img.shields.io/badge/Discord-Join%20the%20server-5865F2?style=for-the-badge&logo=discord&logoColor=white" height="48"></a>

Extremely optimized re-compilation of FF13 currently targeting x64 Windows, x64/ARM64 Linux, macOS, and Android.

WhiteRecomp builds a native port of **FINAL FANTASY XIII** on your own computer. It uses your own Steam version of the game to do this.

The core translation component (XRC; x86 -> C translator+re-compiler) is now open source! It lives at https://github.com/ps4star/XRC

Official Discord server: https://discord.gg/FHpmpnBJC

> [!IMPORTANT]
> WhiteRecomp does **not** contain the game or any copyrighted game data or assets. You need a legitimate copy of FINAL FANTASY XIII installed from Steam (the current Steam version).

## Download

Get the launcher for your system from the [Releases page](https://github.com/ps4star/WhiteRecomp/releases):

| System | File |
| --- | --- |
| Windows (64-bit) | `WhiteRecompLauncher_windows.exe` |
| Linux (x86-64) | `WhiteRecompLauncher_linux` (run `chmod +x` on it first; less tested than Windows; needs glibc 2.35 or newer: Ubuntu 22.04, Debian 12, Fedora 36, SteamOS 3 and later) |
| Linux (ARM64) | `WhiteRecompLauncher_linux_arm64` (run `chmod +x` on it first; glibc 2.35 or newer, as above; new and least tested: it builds and runs the game on the ARM64 computer itself, which needs Clang, Vulkan drivers and SDL2) |
| macOS 10.15 Catalina or newer on Intel, macOS 11 or newer on Apple silicon | `WhiteRecompLauncher_macos.zip`: unzip it and open `WhiteRecomp.app`. It isn't signed, so the first time right-click it and choose **Open** (or run `xattr -dr com.apple.quarantine WhiteRecomp.app`). **Experimental and untested so far**: see [macOS](#macos). |

Put the launcher in a folder of its own. **Build** creates the game beside it.

The `WhiteRecomp-vN-windows-x64.zip`, `-linux-x64.tar.gz` and `-linux-arm64.tar.gz` files on the same page are these launchers packed for [RecompLauncher](https://recomplauncher.com), with its `recomplauncher.json`: there you pick your FINAL FANTASY XIII folder, RecompLauncher has WhiteRecomp build the game, and Play starts it. The game also tells RecompLauncher when you earn one of the game's achievements (the same 35 as on Steam, with the same conditions), for RecompLauncher's own achievements; with Boosters on, a game counts as casual there. What you set up in this launcher outside RecompLauncher (mods, HD textures, button icons, a translation) is used there too: the page's **Open WhiteRecomp Folder** opens the folder with the launcher, start it once, set them up, and the next Play has them.

## Quick start

1. **Start the launcher.** It finds the game through Steam. If it doesn't, press **Browse…** and pick the `FINAL FANTASY XIII` folder (the one containing `white_data`).
2. **Install what it says is missing.** Usually that's just a C compiler. The launcher offers to install one, and asks for administrator permission only for an install that needs it. It also offers to download [Steamless](https://github.com/atom0s/Steamless): the Steam version's program is wrapped, and the translator needs it unwrapped. That is done on a temporary copy, which is deleted afterwards. On Linux and macOS, Steamless runs with [Mono](https://www.mono-project.com): the same button installs that first (Linux: your package manager; macOS: Homebrew).
3. **Options** (optional). See [Options](#options) below.
4. **Build.** This first translates your copy of the game to C (your game folder is only read, never changed), then compiles it, which takes a few minutes. The result is `WhiteRecomp.exe` (Linux: `WhiteRecomp`) beside the launcher, with `WhiteRecomp.cfg` next to it, which records where your game and saves are.
5. **Run** starts the game. You can also start `WhiteRecomp.exe` directly.
6. **Cutscenes** play straight from the game's own movie files when **Cutscene Files** is set to **Bink2** ([Options > Cutscenes](#cutscenes)); nothing to convert. Or, for MP4: **Convert Movies** converts the game's cutscenes to MP4, once. There are about 7 hours of them (English and Japanese), so it takes a while, but it can be stopped and resumed.
7. **Discard Movies** (optional, MP4 only). Once the MP4s exist, this frees about 40 GB by cutting the original movie files down. Bink2 then can't be used any more.

**The launcher's language:** the drop-down at the top right of its window (English, 日本語, 繁體中文, 简体中文, 한국어, Русский, Deutsch, Français, Español, Português (Brasil), Italiano, Polski). It changes only the launcher's own text; the game's language is under [Features & Mods > Language](#language).

**As AppImage** (Linux launchers: the switch above **Build**). When it's on, Build makes one file, `WhiteRecomp-x86_64.AppImage` (or `-aarch64` on ARM64), instead of `WhiteRecomp` and its `WhiteRecomp.cfg`: the game, its settings and an icon packed into a single program you can keep anywhere. **Run** starts it. AppImages open through FUSE (`libfuse2` / `libfuse2t64`); without it, Run has the AppImage unpack itself to a temporary folder first. With `mksquashfs` installed (`squashfs-tools`) the AppImage is compressed (about a third of the size); without it, it's packed uncompressed.

A **Build** compiles only what changed since the last one, so a second Build is much quicker than the first. Files an older launcher unpacked that this one no longer has are deleted. **Clear Cache** (left of Build) deletes everything the launcher and the game have stored: the whole data folder (`WhiteRecomp_data` beside the launcher, or the folder shown under [Options > Launcher > Data Folder](#data-folder)) -- the unpacked sources, the compiled objects, the tools, imported HD textures and an FFmpeg you put in `ffmpeg/` yourself -- and, beside the launcher, the built game with its `.cfg`, logs, crash reports and the Vulkan pipeline cache (nothing else in that folder; the list of the pipelines your game has needed, `vk_pipelist.bin`, stays, so the next game builds them ahead again from its start), so the next Build starts over and compiles everything. Use it if a Build behaves strangely. After you update the launcher (a new version, or new downloads of the same version), it notices that your game was built by the older one and asks you to **Clear Cache and Build** -- do that, or the game keeps the old code and its bugs (Run reads **Rebuild to Run** until then). Kept: your saves (`cdrive`), the Android signing key, the mods you imported (Better Button Icons, Body Sculpting and HD Models+: no need to import their ZIPs again; Body Sculpting's and HD Models+'s models are made again with their Apply button), and the launcher's settings (`settings.txt`, the language) only if every one of them is a setting this version has -- a file from an older version with an option that is gone or a value it no longer takes is deleted, and every setting goes back to its default (the game's folder is kept). While a task runs, **Cancel** appears left of the buttons.

## Requirements

- **FINAL FANTASY XIII from Steam.** WhiteRecomp reads the game program (`ffxiiiimg.exe`, which must be the current Steam version, unmodified) and all the game's files from your install. It uses the game's own movie decoder (`bink2w32.dll`) to play cutscenes (Bink2) or to convert them (MP4). Both Steam editions work: the North America / Europe one and the region-locked **Asian** one. The Home tab shows which one it found, **EN** or **JP**, after "Game folder". In the Asian edition, **Space** confirms in menus (Enter does not) and the voices are Japanese only; that is how that edition behaves. A patched `ffxiiiimg.exe` (a 4GB patch, for instance) is refused: have Steam restore it (Properties > Installed Files > Verify integrity of game files). WhiteRecomp doesn't need such patches ([Memory](#memory) is 4 GB by default).
- **Clang** (the C compiler the game is built with).
  - On Windows: LLVM-MinGW, or MSYS2's Clang. Visual C++ can't build the game.
  - On Linux: `clang`, or GCC (`gcc`) if you prefer it.
  - On macOS: Apple's command line tools (`xcode-select --install`; the launcher offers to start that).
  - The launcher lists every compiler it can use and offers to install Clang if there is none. On Windows, **Install it for me** downloads LLVM-MinGW (release 20261117, from its GitHub page; checked) into the launcher's own folder in AppData and uses its `clang.exe`: nothing to set up.
  - If you installed Clang and the launcher still doesn't find it, use **Choose clang.exe…** (Windows) or **Choose clang…** (macOS) in its "A C compiler is needed" dialog and pick the compiler yourself. The dialog also lists every compiler it tried and why it couldn't use it. LLVM's own Windows download targets Visual C++ and can't build the game: use LLVM-MinGW. On Windows the launcher also finds a compiler whose folder you added to PATH after the launcher was started.
  - **Steam Deck (SteamOS):** SteamOS removes the C headers from its system, so Clang alone can't build anything. The launcher's **Install it for me** unlocks SteamOS's read-only system, installs Clang and puts the headers back (it asks for your password: set one first with `passwd` in Konsole if you haven't). A SteamOS update undoes this; press Install it for me again afterwards.
- **A GPU with Vulkan** (1.0 or newer; 1.3 is best). On Vulkan 1.3, or 1.1 and 1.2 with dynamic rendering, the game draws as it always has. An older driver (every Vulkan 1.0 one, and many older Android phones) gets the same picture through classic render passes.
- **SDL2 (Linux):** the launcher's window and the game both use it, on Wayland or X11. Most desktops already have it, but not all (a fresh Xubuntu does not). When it is missing, the launcher says so in a dialog when it starts and offers to install it (it asks for your password); or install `libsdl2-2.0-0` (Ubuntu, Debian), `SDL2` (Fedora) or `sdl2` (Arch) yourself. The macOS app carries its own.
- **Steamless** (all systems), and on Linux and macOS **Mono** to run it: both are offered by the launcher, on the Home tab. Without them the game's program cannot be translated. By hand on Ubuntu and Debian: `sudo apt install mono-runtime libmono-microsoft-csharp4.0-cil curl`.
- **Movies:** nothing to install. The first **Build** also makes the movie converter, a program for your system, from the game's own `bink2w32.dll`; the FFmpeg program it encodes with comes with the launcher.
- **Wine** (Linux and macOS, optional): only for mods whose tools are Windows programs (HD Textures, HD Models+, Body Sculpting). **On macOS, Wine comes inside WhiteRecomp.app** (on Apple silicon Macs it needs Rosetta 2, which the Requirements list offers to install). On Linux the Requirements list finds Wine and can install it. With no Wine installed, it uses the Wine inside one of Steam's **Proton** versions (from any Steam library, including a microSD card, and custom ones such as GE-Proton). On a **Steam Deck** that is the way: SteamOS's system partition is read-only and too small for Wine's packages. If no Proton is installed, install one in Steam (Library, search "Proton"). The launcher gives Wine a folder of its own, so your own Wine setup isn't touched.
- **Steam achievements and overlay (Windows, Linux):** have Steam running and signed in when you start the game. See [Steam Integration](#steam-integration).

## macOS

macOS support is new and has not been run on a Mac yet. Reports of what works and what doesn't are very welcome.

- **The game files:** FINAL FANTASY XIII on Steam is a Windows game, so Steam for macOS won't install it. Copy the `FINAL FANTASY XIII` folder from a Windows PC (or from a CrossOver or Whisky install of Steam), then pick it with **Browse…**.
- **What Build makes:** a native game for your Mac (ARM64 on Apple silicon, x86-64 on Intel Macs) in the `game` folder of the launcher's data folder (`WhiteRecomp_data` beside the app; an older install keeps `~/Library/Application Support/ff13-launcher`), not beside the launcher (nothing may be added inside a signed app). **Run** starts it.
- **A Mac app for the game:** each Build also puts **FINAL FANTASY XIII (WhiteRecomp).app** in `~/Applications`, with the game's icon. Start the game from there, Launchpad or Spotlight without opening the launcher (with no game built, it opens the launcher instead).
- **Saves:** the game keeps its own (see [Saves](#saves)). **Import Saves** brings in the original game's from Steam's folders (`~/Library/Application Support/Steam/userdata/<account>/292120/remote`); saves from a CrossOver or Whisky bottle can be added as a [Save Folder](#save-folders).
- **Graphics, sound and controllers:** the app carries MoltenVK (Vulkan on Apple's Metal) and SDL2, so there is nothing to install. Each Build copies both next to the built game, so the game keeps working if you move, update or delete the launcher's app.
- **Not on macOS:** the Steam overlay, and the Debug & Profile Tools' profiler. Steam achievements work with Steam for Mac running.

## Options

The options are saved between sessions, on two tabs:

- **Game Options:** almost everything. These are passed to the game when it starts, so they take effect the next time you start the game, with no rebuild. Most of them can also be changed while you play, in the in-game options menu (see below).
- **Build Options:** only what changes how the game is compiled: **Compiler**, **Optimization Level**, **Profile-Guided Optimization**, **Link-Time Optimization**, **Experimental Optimizations**, **Debug & Profile Tools** and **Graphics Driver**. After changing one, the Home tab's button reads **Build to Run**: it builds the game again, then starts it.

### In-game options menu

Press **F1** in the game (or **Start and Select together** on a controller; **LB and RB** instead with Input Map > Options Menu) to open a page of the game options and change them while you play. It is drawn in the game's own menu style, with its font and button icons built in: no HD mod is needed (with HD Fonts & GUI installed, its sharper pictures are used). `XRC_MENU_STYLE=plain` in `WhiteRecomp.cfg` brings back the older plain box. (For the first 5 seconds the game is on screen, a note at the top left reminds you: **F1** opens the menu and **F11** switches fullscreen. On Android it names the **OPTIONS** button and **LB + RB**.) **Up** and **Down** choose a row, **Left** and **Right** (or **Enter** and **Space**) change it, and **Escape** or **Backspace** close the menu. On a controller, the d-pad or left stick moves and changes, **A** changes, and **B** or LB and RB again close it. The mouse works too: click a row to change it, or click or drag a slider. While it is open the game gets no keys. Changes apply at once, except the few marked with **\***, which apply the next time you start the game: turning **HDR** on or off, and switching **Anti-Aliasing** to or from FSR 3.1, FSR 4, DLSS or MSAA. Each change is saved to the game's settings, and the launcher picks it up the next time it starts or when the game exits.

The menu has Display (aspect ratio, resolution, fullscreen, stretch, window size, display, keep mouse in window, minimap shape, HDR brightness), Graphics (frame rate, field of view, the game's brightness, contrast and saturation, anti-aliasing, anisotropic filtering, effects resolution, shadows, GUI scale), Audio (sound on or off, music, sound effect and voice volumes), Controls (mouse sensitivity, vibration, better camera, camera damping, button prompts, gamepad scanning), Gameplay (quick paradigm shift, accessorize, airship), Quick Save (slots, save, load), Photo Mode (free camera, cinematography) and Cutscenes (skipping, blur, colours, brightness, contrast, saturation). With **Boosters** on, their rows are in it too. (No F key switches a booster: F2 to F4 and F8 to F10 are the game's.)

The last row, **QUIT GAME**, closes the game. To make sure you meant it, the first press only asks (**QUIT GAME? PRESS AGAIN TO QUIT**) and a second press quits. Moving to another row or closing the menu cancels it. Quitting this way is the same as closing the window: save first, as the game itself does not save when it is closed.

On Android, tap the **options** button (three bars) at the top centre of the screen (shown with the touch controls), or press **LB and RB together**, on the touch controls or a controller. Tap a row to change it (tap its left third to step back), drag to scroll, and tap outside the menu to close it. On a controller, the d-pad or left stick moves and changes, **A** changes, and **B**, Back, Start or LB and RB again close it.

The options are grouped as on the tabs: Saves, Display, Graphics, Audio & Controls, Cutscenes, Steam (Windows, Linux), Performance and Launcher on Game Options; Build on Build Options.

### Saves

The game reads and writes only its own save folder, in the launcher's data folder (`cdrive\Users\Player\AppData\Local\SquareEnix\FinalFantasyXIII\save`; **Open Save Folder** opens it, and its note says how many saves it holds). It doesn't look in Steam Cloud or the original game's save folder when it starts, and never writes there. To play on from saves made with the original game, bring them in once:

- **Scan Saves** looks for them and counts them: Steam Cloud's copies in every Steam library and account (`Steam\userdata\<account>\<app>\remote`, and the `<app>` folder itself, where FINAL FANTASY XIII keeps them), and the original game's own save folder (`%LOCALAPPDATA%\SquareEnix\FinalFantasyXIII\save` on Windows, Proton's copy of it on Linux). Its log lists every save and where it is.
- **Import Saves** copies them into the game's save folder, the newest copy of each first. A save of the same name and the same contents is skipped. A save of the same name with other contents replaces yours only if it is newer, and yours is kept first in `save_import_backup` beside the save folder. The originals are only read, and their dates are kept.
- The first time the launcher starts with no saves in the game's folder and finds some of the original game's, it asks whether to import them.

The game can't run while saves are imported (it uses that folder). To copy in saves from another folder each time the game starts, add it under [Features & Mods > Save Folders](#save-folders).

#### Save Backups

Each time the game saves over a save (a slot that already held one), the save it replaces is kept first in `save\xrc_backups`, with the time it was replaced. A new save in an empty slot keeps nothing, and a save with the same contents as before is not kept again. The newest 20 of each slot are kept; older ones are deleted.

**View Save Backups** (beside **Open Save Folder**) lists them, newest first, with when each was saved and when it was replaced. Pick one, then:

- **Restore** puts it back. **Restore to:** is its own slot by default, or **A new save**: the lowest free slot, as if you had made a new save in-game. If the slot holds a different save, that one is kept in the backups first, so a restore loses nothing.
- **Delete** (click it twice: **Delete for Good?**) removes that backup for good.

The game can't run while you restore (it uses the save folder). With **Saves per Steam Account** on, each account has its own backups. To turn the backups off, start the game with `XRC_SAVE_BACKUPS=0`; `XRC_SAVE_BACKUPS_MAX=N` keeps N per slot.

#### Quick Save

Save anywhere in the field, in the main menu or in a battle, without a save station: **Alt + 0** to **Alt + 9** (the number row) saves into that quick save slot, and **Alt + Shift + 0** to **9** loads it. The in-game options menu (**F1**, **Quick Save**) does the same with a controller or on a phone: **Save Slot** chooses the slot, **Save Now** and **Load** use it.

- A load puts you back where you stood. The area is loaded afresh, as with a normal save, so its enemies are back too.
- In a battle, a quick save is the moment just before that battle, so loading it lets you fight it again. You can load during a battle and on the Game Over screen.
- During a cutscene or a conversation nothing is saved: the game says so.
- Each slot keeps its last four quick saves. A load takes the newest; **Rotation Index** goes back to one of the three before it.

Quick saves are in a file of their own, `xrc_quicksave.bin` in the save folder. They never touch your normal saves, they don't show in the game's Load screen and they aren't in Steam Cloud, so keep saving at save stations too. `XRC_QSAVE=0` in the .cfg turns the feature off.

#### Saves per Steam Account

For a computer shared by more than one Steam account. With **On**, each Steam account keeps its own saves, in its own folder inside the save folder (`save\steam_<account number>`). The note beside the option shows which account that is now.

- **Which account:** the one signed in to Steam when the game starts. With Steam not running, the last account that signed in on this computer is used. If no Steam account is found, the game uses the shared save folder as with **Off**, and its log says so.
- **The first account's folder** starts with a copy of the saves already in the save folder, so turning this on loses nothing. The saves in the shared folder are kept as they are. Every account after that starts with no saves.
- **Import Saves** puts each account's Steam Cloud saves into that account's own folder. **Open Save Folder** opens the current account's folder.
- **Off** (default): every account shares the one save folder, as before. The account folders stay where they are, unused, until it is turned on again.

It can't be changed while the game is running. Takes effect the next time the game starts, with no Build needed.

### Display

#### Aspect Ratio

The picture's shape, which chooses the resolutions **Resolution** offers: **16:9** (default), **16:10**, **Ultrawide** (21:9, 32:9 and 48:9, for three screens side by side), **4:3** or **Handheld** (the 3:2, 1:1, 8:7 and iPad screens of handhelds and tablets). It is not a setting of its own: it follows the resolution chosen. **Auto** (2026-12-21) has no list: the game draws at the size of the window's inside, measured as it starts -- the window opens maximized, or with **Start Fullscreen** the whole screen -- at whatever shape that is (from square to 48:9). The resolution chosen before stays as the fallback, used only where nothing could be measured. With Auto, resizing the window later changes the resolution too: about a second after the window stops changing size, the game draws again at its new inside size (not while a movie plays). `XRC_LIVE_RES=0` in the .cfg keeps the start's size instead (the picture is then scaled to the window, as with any other resolution).

- **16:10** fills a 16:10 screen at its own resolution (sharp, no scaling, nothing stretched): the view keeps 16:9's width and shows more above and below, and the menus and HUD keep their 16:9 layout in the middle. Only the prerendered movies, made for 16:9, have thin black bars above and below.
- **Ultrawide** widens the view with the Ultrawide Fix's patches (see Thanks): the menus stay 16:9 in the middle. In battle the HUD's panels move out toward the screen's left and right edges, and the field minimap moves to the right edge, so they sit where they do at 16:9. The prerendered movies get black bars at the sides instead of stretching into them (the real-time cutscenes still fill the screen).

#### Resolution

The resolution the game renders at, passed to the game as `-Width=W -Height=H`, from the list for the chosen **Aspect Ratio**:

- **16:9:** 640 x 360, 854 x 480, 960 x 540, 960 x 544 (Anbernic RG505), **1280 x 720** (default), 1334 x 750 (Retroid Pocket 4 / 4 Pro), 1600 x 900, 1920 x 1080, 2560 x 1440, 3200 x 1800, 3840 x 2160 (4K), 5760 x 3240 (6K) or 7680 x 4320 (8K). 360, 480 and 540 are for slow GPUs.
- **16:10:** 608 x 380, 768 x 480, 960 x 600, 1024 x 640, 1152 x 720, 1200 x 750 (about as many pixels as 1280 x 720), 1280 x 800 (Steam Deck), 1440 x 900, 1680 x 1050, 1920 x 1200, 2400 x 1504 (AYANEO NEXT II), 2560 x 1600, 2880 x 1800, 3840 x 2400, 5760 x 3600 (6K) or 7680 x 4800 (8K).
- **Ultrawide:** phones' 1560 x 720, 2340 x 1080, 2532 x 1170, 2556 x 1179, 2622 x 1206, 2796 x 1290, 2868 x 1320 (iPhones) or 3120 x 1440 (19.5:9), 2400 x 1080 or 3200 x 1440 (20:9); 740 x 312, 854 x 360, 1024 x 432, 1280 x 540, 2560 x 1080, 3440 x 1440, 3840 x 1600, 5120 x 2160, 5760 x 2400 (6K) or 7680 x 3200 (8K) (21:9); 904 x 254, 1280 x 360, 1920 x 540, 2560 x 720, 3840 x 1080, 5120 x 1440, 5760 x 1620 (6K) or 7680 x 2160 (8K) (32:9); 1108 x 208, 1920 x 360, 2880 x 540, 3840 x 720, 5760 x 1080 or 7680 x 1440 (48:9).
- **4:3:** 554 x 416, 640 x 480, 750 x 560 (Miyoo Mini v4), 800 x 600, 960 x 720, 1024 x 768, 1280 x 960 (Anbernic RG477M / RG Slide), 1440 x 1080, 1600 x 1200, 1920 x 1440, 2048 x 1536, 2732 x 2048 and 2752 x 2064 (iPads), 2880 x 2160, 4320 x 3240 (6K) or 5760 x 4320 (8K).
- **Handheld:** 720 x 480 (3:2, Anbernic RG34XX), 960 x 640 (3:2, AYANEO Pocket Micro), 720 x 720 (1:1, Anbernic RG Cube, Powkiddy RGB30), 1240 x 1080 (8:7, Retroid Pocket Mini V2 / Classic, AYANEO Pocket DMG), 2266 x 1488 (iPad mini), 2360 x 1640, 2388 x 1668 or 2420 x 1668 (iPads). Like 4:3, the view is taller than at 16:9 and the HUD keeps its 16:9 shape.

Higher is sharper and costs more GPU time. Takes effect the next time the game starts, with no Build needed.

In the game, the options menu (**F1**) has **Aspect Ratio** and **Resolution** too, with the same list and Auto. The game changes to the new size about a second after your last step, without a restart, and the launcher shows it afterwards. With FSR or DLSS on, the change waits for the next start (the row is marked). A size your graphics card has no memory for is refused, with a message.

**Internal Resolution** (shown when the Anti-alias Method is FSR or DLSS): the height the game draws at before FSR or DLSS upscales the picture to the resolution above (the **Output Resolution**). **Native** (default) draws at the output resolution, so FSR or DLSS only anti-aliases; a lower one (360p up to 4320p, with its share of the output shown) is faster on the GPU and a little softer. No Build needed.

The game always renders at this resolution, on any display, including TVs and displays with Windows scaling (125%–300%). Its window opens at this size, or smaller if the resolution is larger than your screen. You can resize or maximize it, and **F11** switches fullscreen on and off. The picture is scaled to fit the window with its shape kept, so a window of another shape gets black bars (a maximized window too: the title bar and taskbar take some of its height).

#### Field of View

The 3D view's field of view as a share of the game's own, from **80%** to **150%** in steps of 5%: **100%** (default) is exactly the game's, higher shows more, lower zooms in. The field, battles and the 3D of cutscenes all follow it, each keeping the framing it was given; the HUD, the menus and the prerendered movies are untouched. It works at every aspect ratio, on top of 16:10's and ultrawide's own widening. **F5** and **F6** in the game step it by 5% and **F7** puts it back to 100%. No Build needed; also in the in-game menu (Graphics).


#### Picture, Display and Mouse

- **Brightness**, **Contrast**, **Saturation:** the game's own picture, in percent: **100%** (default) leaves it exactly as the game draws it. Brightness (50 to 150%) is a gain, so black stays black; Contrast (50 to 150%) works about mid-grey; Saturation (0 to 200%) is the colour strength, above 100% for richer colours and 0% for black and white. They cover everything the game draws, the HUD and menus included, but not the cutscene movies, which keep their own sliders; the in-game F1 menu is not affected either. No Build needed, and they apply at once: also in the in-game menu (Graphics: **GAME BRIGHTNESS**, **GAME CONTRAST**, **GAME SATURATION**).
- **Display:** the display the game opens on, for a computer with more than one: **Primary** (default) is the system's main display; **Display 1** to **Display 4** open on that display (on the primary one if it isn't connected), fullscreen there too; **Last Used** opens where the window was when the game last closed. In the game, the in-game menu's **DISPLAY** row (shown with two or more displays) moves it to another display at once. No Build needed.
- **Keep Mouse in Window** (Windows and Linux): **On** keeps the pointer inside the game's window while it has the focus (Alt+Tab still works); **Off** (default) lets it move to other displays. No Build needed; also in the in-game menu.

#### Window Scaling

**Fit** (default) keeps the picture's shape (its Aspect Ratio), with black bars in a window of another shape. **Stretch** fills the whole window, squeezing the picture to the window's shape. Takes effect the next time the game starts, with no Build needed.

#### Start Fullscreen

**On** opens the game in borderless fullscreen (the desktop's own display mode, so there is no mode switch). **F11** still switches between fullscreen and a window. **Off** (default) opens a window. Takes effect the next time the game starts, with no Build needed.

#### HDR

**On** sends an HDR10 picture when your display is in HDR mode. On Windows, that means turning on **Settings > Display > Use HDR**. Without HDR mode the game shows its usual SDR picture, and the log says why.

The game still renders its normal SDR image; the port expands it for HDR:

- Everything up to mid-brightness stays exactly as in SDR. The game's white and the HUD sit at **Paper White** (default 200 nits).
- Only the 3D image's highlights are spread above that, up to **Peak Brightness** (default 1000 nits). That covers skies, lights, sparks and magic.
- The HUD, menus and cutscenes are never expanded.

Set **Peak Brightness** to your display's peak, and raise or lower **Paper White** to make the whole picture brighter or darker. Takes effect the next time the game starts, with no Build needed.

#### FPS

The frame rate cap: **30**, **60** (default), **90**, **120**, **144**, **165**, **240**, or **Uncapped (VSync)**, which runs at your display's refresh rate. Above 60 the game's logic itself runs at that rate in shorter steps (there are no in-between frames made up), so the game plays at its usual speed and the play time on your save stays real time, also when your computer doesn't reach the rate you chose. Faces in scenes keep their lip sync at any rate. With VSync on, above 60 needs a display at least that fast: on a 60 Hz display a 120 setting still shows 60. Rates above 60 are new: if something in the game seems to run too fast or too slow, go back to 60 and report it.

#### VSync

**On** (default): each finished frame waits for the display's next refresh, so the picture never tears. **Off**: the game doesn't wait for the display at all, and the **FPS** setting alone paces it, on its own clock. Try **Off** when you stream the game from one computer to another (Moonlight, Sunshine, Steam Link and the like) or when the lag matters more to you than a torn line now and then. The two settings are independent: with VSync off, FPS 60 is still 60, and a setting above your display's refresh rate really runs at that rate. No Build needed; the in-game menu (Graphics: **VSYNC**) switches it while you play. Where a device offers nothing but VSync, it stays on, and the menu says so.

#### Graphics Driver

- **Vulkan**, the only choice: the port's own renderer. (Windows' own Direct3D 9 was removed.)

### Graphics

#### GPU

**GPU** picks the graphics card the game draws with. **Auto** (the default) takes the best one, and shows its name: a dedicated graphics card always comes before a GPU built into the processor, and among GPUs of the same kind the one with the newest Vulkan version, the most features and extensions and the most video memory wins. So on a laptop with both, the game uses the dedicated card. Every GPU the computer has is listed by name; choose one to make the game use it whatever the others are. If the chosen GPU is gone later (an external GPU unplugged, a new card), the game takes the best one instead, and the row says so. The game's log lists every GPU with its score and says which one it took. No Build needed.

#### Graphics

A preset for shadows and anti-aliasing. Takes effect the next time the game starts.

| Choice | Shadows | Anti-aliasing |
| --- | --- | --- |
| Ultrafast (Worst Quality) | Off | Off |
| Fast | 512 x 512 | 2x FXAA |
| **Fancy (Default)** | 1024 x 1024, the game's default | 4x FXAA |
| Ultrafancy | 8192 x 8192 | 8x FXAA |
| Custom | As set below | As set below |

**Custom** shows three more options under Graphics:

- **Shadow Resolution:** the size of the shadow maps, passed to the game as `-Shadow=N` exactly as the original launcher does. **Off** draws no shadow maps at all (the fastest); 512 is blurrier and cheaper; 1024 is the game's default; 2048, 4096 and 8192 (the original launcher's maximum) are sharper and costlier.
- **Anti-alias Method:**
  - **FXAA** (default): a cheap smoothing filter on the 3D image, applied before the HUD is drawn so the HUD stays sharp.
  - **MSAA:** the game's own multisampling, passed as `-MSAA=N` like the original launcher. Sharper on fine detail, but costly, especially on integrated GPUs.
  - **TAA:** temporal anti-aliasing. It blends each frame with the ones before it, which smooths edges and shimmer better than FXAA at a small cost. Not on Android.
  - **FSR 3.1:** AMD's FidelityFX Super Resolution 3.1 as native-resolution anti-aliasing (no upscaling). Windows and Linux (x86-64 and ARM64); on other systems TAA is used instead.
  - **FSR 4.1 (AMD):** AMD's FSR 4.1 as native-resolution anti-aliasing, on Windows. Nothing of AMD's FSR 4.1 comes with the launcher: with this option on, **Build** downloads AMD's FidelityFX SDK 2.4 Vulkan files (about 36 MB, from AMD's own GitHub repository, under AMD's license; checked, and kept for later Builds). FSR 4.1 picks its model by GPU: the full one on Radeon RX 9000, the INT8 one on Radeon RX 6000 and 7000, and **FSR 4.1 Lite** on Ryzen AI APUs and handhelds (Ryzen Z2 / Z2 Extreme); AMD's files choose, not the launcher. On any other GPU the game uses FSR 3.1 from the same files instead, and its log says which one it uses (`FSR: running upscaler ...`). If the download fails, the game gets FSR 3.1.
  - **DLSS 4 (J)**, **DLSS 4 (K)**, **DLSS 4.5 (L)** and **DLSS 4.5 (M)** (NVIDIA): NVIDIA's DLSS on NVIDIA RTX GPUs, at native resolution (DLAA) or upscaling from the **Internal Resolution**. The letter is NVIDIA's model preset: J and K are DLSS 4's transformer models (lighter on RTX 20 and 30 GPUs), L and M DLSS 4.5's (M the newest). They all use the same files, so switching between them needs no new Build. They work on Windows and Linux x86-64, for the game built on this computer. Nothing of NVIDIA's comes with the launcher: with this option on, **Build** downloads NVIDIA's DLSS files (release 310.9.16, from NVIDIA's own GitHub repository, under NVIDIA's license; checked, and kept for later Builds) and builds the game with DLSS. On a GPU or driver that can't run DLSS, the game uses TAA instead, and its log says why.
- **Anti-alias Quality:** **1x** (off), **2x**, **4x** (default) or **8x**. For FXAA, higher smooths longer edges; for MSAA it's the samples per pixel, and if your GPU can't do the count you pick, the game uses the most it supports.

#### Effects Resolution

How the game's glowing effects (fire, sparks, magic, most of a battle's spell effects) are drawn. Vulkan only; takes effect the next time the game starts, with no Build needed.

- **Full (Default):** every effect at full resolution, as the original game draws them.
- **Half:** the effects that add light are drawn at half the resolution and then added to the picture. They cost about a quarter of the GPU time, which matters in effect-heavy battles on integrated GPUs. They look a little softer, and an effect just behind the edge of a character can show slightly past it.
- **Quarter:** the same at a quarter of the resolution: about a sixteenth of the GPU time, for the weakest GPUs. The effects look visibly softer, and spill a little further past edges.

#### GUI Scale

How big the game's HUD and menus are, from **0.50x** to **2.00x** in steps of 0.05x (**1.00x**, the default, is the game's own size). In battle every HUD panel and battle menu grows or shrinks toward its own corner or edge: the command menu and ATB gauge toward the bottom left, the party toward the bottom right, the target's name and HP toward the top left. In the field it scales the menus and button prompts in the middle of the screen (such as **[A] Examine**) about the screen's centre. The main menu (**E**), the minimap, the title screen, the movies and the cutscenes' subtitles keep their own size. No Build needed; also in the in-game menu (Graphics), where it changes at once.

### Audio & Controls

#### Audio

- **On** (default): music, sound effects and voices.
- **Off:** no sound output and no audio processing at all, for example if you want to play your own music. The game's audio engine is replaced by a silent stand-in that only keeps time.

#### Music, Sound Effects, Voices

The volume of each kind of sound, from **0%** (silent) to **200%** in steps of 5% (**100%**, the default, is the game's own volume). Above 100% the sound is louder than the game makes it, up to 4 times at 200%; a limiter then keeps the loudest moments from clipping (crackling), so very loud scenes get a little compressed. MP4 cutscenes follow the higher of Music and Voices. Also in the in-game menu (Audio), where a change applies at once.

#### Mouse Sensitivity

How fast the camera turns with the mouse, from **20%** to **400%** (**100%**, the default, is the game's own speed). The pointer in menus is not affected. On Android it sets how fast the camera turns when you drag on the right side of the touch screen. Also in the in-game menu (Controls).

#### Vibration

The PC version never vibrates a controller. With **On** (default) the game does, as the console versions did: a pulse when a party member is hit (stronger and longer the more of their HP it takes) and a light tick when the party's attacks land. It works with any controller that has motors and that SDL2 knows (Xbox, PlayStation, Switch and most others); on Android, with each connected controller's own vibration (the phone itself does not vibrate). **Off:** no vibration. No Build needed; also in the in-game menu (Controls).

#### Better Camera

While exploring, the game keeps its camera turned a little to the side, so the party leader stands left of centre. **On** centres the camera on the leader. It works in every area with no mod needed, and the game's files are not changed. **Off** (default) keeps the game's own camera. No Build needed; also in the in-game menu (Controls), where the camera moves to the new angle at once.

#### Camera Damping

While exploring, the game's camera eases into place: it keeps drifting for a moment after you let go of the camera stick, trails behind a running leader, and slowly zooms in once the leader stops. **On** (default) keeps that. **Off:** the camera follows at once. It stops when you let go of the stick, keeps up with the leader, and stays at its distance when the leader stops instead of zooming in. Turning speed and the pull-in at walls are unchanged. No Build needed; also in the in-game menu (Controls).

#### Gamepad Scanning

How the game finds controllers. FINAL FANTASY XIII only reads DirectInput controllers and only has button layouts for a few of them. On every system (on Windows SDL2 is built into the game, which uses it for its window, keyboard and mouse too), any controller SDL2 knows (Xbox, PlayStation 3/4/5, Switch and most others) is presented to the game as an Xbox 360 controller, so the buttons are always where the game expects them: a PlayStation controller's Cross is A, Circle is B, Square is X and Triangle is Y. Rebuild after updating the launcher for this to apply.

Controllers SDL2 has no layout for of its own are taken too: the game knows about 2000 more from the community's SDL_GameControllerDB (among them PlayStation 3 controllers connected through DsHidMini, ScpToolkit or MotioninJoy, third-party pads, arcade sticks and adapters), and any other controller with at least 4 buttons and 2 sticks gets a standard layout, which the **Input Map** tab can change. The game's log names every controller it sees and how it took it.

- **Every 2 seconds (Default):** a controller plugged in while you play is found within 2 seconds.
- **Once:** only the controllers connected when the game starts are used. Plug a new one in later and you need to restart the game.

With either setting, a controller that drops out (unplugged, Bluetooth asleep) works again as soon as it's back. While it's gone, another connected controller takes over. When the game starts, controllers SDL2 or the database know are picked before generically mapped ones, so a wheel or a stick doesn't take the place of your gamepad.

### Cutscenes

#### Cutscene Files

Which files the game plays its cutscenes from. FINAL FANTASY XIII's cutscenes are Bink 2 videos (the `.wmp` files in `white_data/movie`). Only the kinds your game folder has are offered:

- **Bink2:** the game's own videos, played by its own Bink library (`bink2w32.dll`, translated like the rest of the game). Nothing to convert. Offered while the `.wmp` files are complete (not cut down by Discard Movies).
- **MP4:** the MP4s **Convert Movies** made from them, played with FFmpeg's libraries (Windows, Linux, macOS) or the system's decoder (Android). Offered once some exist.

Above 720p the original game leaves a thin line of wrong pixels along the right and bottom edges of the movies (the picture is placed for 1280 x 720 and its edge pixels read past the picture). WhiteRecomp fits the movie to whole pixels at your resolution and keeps those edge pixels inside the picture, with either kind.

If neither is there (the `.wmp` files discarded or missing, and no MP4s), the option is grayed out, every cutscene is skipped, and the launcher says to re-install the game from Steam (or verify its files) to get them back. Switching needs no new Build. A Build's `WhiteRecomp.cfg` follows what is there: after Discard Movies, the game uses the MP4s.

The setting chooses which kind is tried **first**. If a cutscene doesn't open that way (its MP4 not converted yet or damaged, or its `.wmp` file cut down by Discard Movies), the game plays it the other way, and only skips it if neither works. So with MP4 chosen, a cutscene you haven't converted yet still plays from its `.wmp` file, and with Bink2 chosen, a discarded one still plays from its MP4.

#### Cutscenes

With **MP4**, each cutscene is converted to an MP4 once. **Convert Movies** on the Home tab does them all, using every CPU thread but one. The game itself no longer converts anything while you play.

Many movie files hold several cutscenes one after another (`z016_us.win32.wmp` holds 8). Each cutscene gets its own MP4: the first one `<name>.mp4`, the others `<name>_<offset>.mp4`. Older launchers converted only the first cutscene of each file, so later scenes played the wrong video under their subtitles, or were skipped (and `z004` never finished converting). The launcher never deletes converted MP4s by itself: if your cutscenes were converted by a launcher older than v0.0.10 and play the wrong video, delete the MP4s in `white_data/movie` and press **Convert Movies**. If you used **Discard Movies** with such an old launcher, those cutscenes were cut out of the files: have Steam restore them first (Properties > Installed Files > Verify integrity of game files), then Convert Movies.

Every cutscene plays: with MP4, from its MP4 once that exists, and until then from its `.wmp` file if that is complete (see [Cutscene Files](#cutscene-files)); it is skipped only when it has neither. To skip one, pause during it and choose to skip, as in the original game.
- **Cutscene Blur:** **On** (default) keeps the depth of field and blur that the real-time cutscenes (the ones drawn by the game, not the movies) use to soften the background. **Off** draws them sharp, which helps if cutscenes look blurry to you even with anti-aliasing. Battles and the field keep their own effects. No Build needed; also in the in-game menu (Cutscenes), where it changes at once.

### Steam

#### Steam Integration

Windows, Linux (x86-64, and ARM64 with Steam running under FEX or Box64) and macOS (Steam for Mac).

- **On** (default): with Steam running and signed in when the game starts, achievements unlock on your Steam account with Steam's pop-up in the game window, the Steam overlay works (**Shift+Tab**; Vulkan graphics driver), and Steam shows you as playing FINAL FANTASY XIII. Discord shows it too ("Playing FINAL FANTASY XIII") when Discord is running; `XRC_DISCORD=0` turns that off. On Linux the game uses your Steam installation's own `steamclient.so` (regular or Flatpak Steam); the overlay is less certain there than on Windows, but achievements don't depend on it. Without Steam running, the game plays normally without them; start Steam before the game, since a Steam started later isn't noticed.
- **Off:** none of that. The game doesn't touch Steam at all, Steam Cloud included.

Takes effect the next time the game starts, with no Build needed.

#### Steam Cloud saves

The game no longer syncs with Steam Cloud: its saves stay in its own save folder (see [Saves](#saves)), and Steam Cloud's copies come in only with **Import Saves**. Starting the game with the environment variable `XRC_STEAM_CLOUD=sync` brings back the earlier behaviour: at each start, newer saves from Steam Cloud, Steam's folders and the original game's save folder are copied in, and each save you make is sent to Steam Cloud (`XRC_STEAM_CLOUD=pull`: copied in, nothing sent).

### Performance

#### Pipeline Build Threads

How the renderer prepares its graphics pipelines. A new effect or area needs new pipelines the first time it appears. **Best (Default):** half your CPU threads (1 to 8) prepare pipelines in the background. **1** up to your CPU threads minus one (at most 16): that many threads. Until a pipeline is ready the objects using it are skipped for a frame or two (pipelines seen before load from the disk cache and are quick). Takes effect the next time the game starts, with no Build needed.

#### Memory

How much memory the game can address.

- **4GB (Recommended)** (default): the address space a 4 GB-patched exe gets.
- **2GB:** what the original, unpatched exe gets.

### Launcher

#### Data Folder

Where the launcher keeps its own files: the unpacked sources and compiled objects, its tools, the mods you imported, and the game's saves and settings (`cdrive`). A new install puts it in `WhiteRecomp_data` beside the launcher (where it can write; else in the system's folder for app data). A launcher that already had a data folder from an older version (`%LOCALAPPDATA%\ff13-launcher` on Windows, `~/Library/Application Support/ff13-launcher` on macOS, `~/.local/share/ff13-launcher` on Linux) keeps using it, saves included, until you move it.

- **Change…** moves the whole data folder to another folder: into the folder you pick if it's empty, else into a new folder inside it. The launcher remembers the place in `WhiteRecomp_data_folder.txt` beside itself. If the move fails, nothing is lost: the dialog says why, and the old folder stays in use.
- **Open** shows it in your file manager.

Not while the game runs (it uses the saves there), and not under RecompLauncher, which chooses the folder itself.

### Build

#### Compiler

The C compiler that builds the game. The launcher lists every Clang it finds on the system, and Clang is the default: it produces a noticeably faster game.

On Linux, GCC is offered too (listed after Clang). Profile-Guided Optimization needs Clang, so it's off with GCC; Link-Time Optimization works with both. On Windows and macOS, only Clang is used.

#### Optimization Level

How hard the compiler optimizes the game. The default is **1**.

| Level | Build time | Game speed |
| --- | --- | --- |
| 0 | Fastest build | Slowest game. Only useful for debugging. |
| **1 (Recommended)** | A few minutes | Fast |
| 2 | Slower build | About the same as 1 |
| 3 | Slowest build | About the same as 1 |

Levels above 1 haven't measured faster than 1.

#### Profile-Guided Optimization

- **On** (default): the game is compiled with a profile recorded while playing it, so the compiler optimizes for how the game actually runs: about 6% less CPU time per frame on the game's main thread.
- **Off:** built without the profile.

On Windows it also needs LLVM's linker (`ld.lld.exe`) next to `clang.exe` (MSYS2: the `mingw-w64-ucrt-x86_64-lld` package); the launcher says so if it's missing. If your Clang is too old to read the profile, the Build says so and goes on without it.

#### Link-Time Optimization

- **Off** (default): each source file is optimized on its own. This is the faster Build.
- **On:** the compiler also optimizes across files when it links the game (`-flto`), which can make the game a little faster. The Build takes noticeably longer.

With Clang on Windows, this needs LLVM's linker (`ld.lld.exe`) next to `clang.exe`. In MSYS2 that's the `mingw-w64-ucrt-x86_64-lld` package. If it's missing, the launcher says so and builds without LTO. GCC, and Clang on Linux, need nothing extra.

#### Experimental Optimizations

- **Off** (default): only tested optimizations.
- **On:** also enables newer optimizations that are less tested and **may break things**, such as visual glitches, crashes or a softlock.

Turn it off again (and Build) if anything goes wrong. Bug reports from playing with it on are welcome; please say it was on.

#### Debug & Profile Tools

- **Off** (default): the game prints nothing and, on Windows, opens no console window. No Vulkan debugging, validation, capture or profiling layer is loaded either, even if your environment or an installed tool (RenderDoc, Nsight, the Vulkan SDK's layers) asks for one. Steam's overlay is still loaded when [Steam Integration](#steam-integration) is on, and other overlays and OBS game capture keep working.
- **On:** a console window with logs, plus:
  - an **FPS counter** in the top right corner of the game window
  - stack traces if the game crashes or hangs
  - the profiler and tracing switches (environment variables starting with `XRC_`) for diagnosing problems

  These cost almost nothing while unused.

#### Profiler

Only with Debug & Profile Tools on, Windows only. **On:** F12 in the game starts a capture and F12 again stops it; the report (where the game's time went, by function and by thread) is saved beside the game as `WhiteRecomp-profile-<date>-<time>.txt`. **Off** (default): F12 does nothing. Changing it needs no Build.

#### Always on

Every Build also uses these, with no option to turn them off:

- **`-march=native`:** the game is compiled for your own CPU's instruction set, since the computer that builds it is the one that plays it. A game built on one computer may not run on an older CPU.
- **Fast math (`-ffast-math`), minus the parts that change results:** faster floating-point code. The parts of the translated code that must behave exactly like an x86 CPU (NaN checks, float compares, float-to-integer conversions) are written so fast math can't change them. Kept off: reassociation (`-fno-associative-math`: regrouping sums breaks the game's own rounding tricks, and the title menu disappears), dividing by multiplying with the reciprocal (`-fno-reciprocal-math`), dropping the sign of zero or assuming there are no NaNs (`-fsigned-zeros -fno-finite-math-only`), fused multiply-adds (`-ffp-contract=off`) and, on x86, the CPU's reciprocal estimates (`-mrecip=none`). Each of these made some results differ from an x86 CPU's in the last bits, so they stay off; together they measured no slower.
- **On Linux:** the distributions' hardening defaults (position-independent executables, control-flow protection, stack protector) are turned off. They cost speed and protect nothing here.

## Cross-Compile

The **Cross-Compile** tab builds the game for another kind of computer than the one the launcher runs on, with the Options tab's options: **Linux ARM64** (a Raspberry Pi 4 or 5, an ARM laptop, Asahi Linux on an Apple-silicon Mac), **Android ARM64** (phones, tablets, Android handhelds) or **iOS / iPadOS** (iPhone, iPad; new and not yet tried on a device), or **Windows ARM64** (Windows 11 on ARM PCs: Snapdragon X Elite / Plus, 8cx Gen 3; new and not yet tried on such a PC). It works from the Windows and the Linux launcher.

- **Target:** Linux ARM64 (64-bit ARM, glibc 2.35 or newer: Debian 12, Ubuntu 22.04, Raspberry Pi OS 12 and later), Android ARM64 (Android 10 or newer, 64-bit ARM, Vulkan graphics), iOS / iPadOS (15 or newer), or Windows ARM64 (Windows 11 on ARM with Vulkan drivers).
- **CPU:** **Any ARM64 CPU** (default) runs everywhere; choosing the device's CPU (Raspberry Pi 4, Raspberry Pi 5, Apple M1/M2, ...) is faster there, but that build needs that CPU or a newer one. For Android, **Any ARM64 phone** (default) runs everywhere; Cortex-A76 and Cortex-X1 suit 2019 and 2021 or later flagships.
- **Game Data in App** (Android and iOS; default **Off**): your game folder's files go into the app itself, so there is nothing to copy to the device. On Android they go into **data APKs** beside `WhiteRecomp.apk` (`WhiteRecomp-data1.apk`, `-data2.apk` ...: an APK holds at most 4 GB), installed together with it as one app; on iOS, into the `.ipa`. The PC's files are only read. A Build where only the program changed keeps the data APKs as they are. **Off:** only the program, and you copy the game folder to the device as before.
  - **Cutscenes in the App** (default **On**): Android takes the cutscenes Convert Movies made (the `.mp4` files, about 15 GB), and the game's own movie file whole for any cutscene not converted (none converted: about 54 GB), which it plays with Bink2; iOS takes the game's own movie files whole (about 54 GB), and the `.mp4` of any cutscene whose movie file isn't whole (Discard Movies, a PS3 import). **Off:** no cutscenes, a much smaller app.
  - **Asset Reducer** (default **Off**): textures larger than 512 pixels (effects' larger than 256) are made smaller for the app only, as on a console with less memory: a smaller app and less graphics memory, a little less sharp. It writes smaller copies of the game's archives in the data folder (`reduced`) and puts those in the app; your game folder is not changed. The first Build with it on takes some minutes longer; later ones reuse the copies while the game files are the same.
- **Turnip Driver** (Android; default **Off**): the APK carries Mesa's open **Turnip** Vulkan driver (Mesa 26.3.2) and uses it in place of the phone's own driver on **Qualcomm Adreno 6xx, 7xx and 8xx** GPUs (Snapdragon phones and handhelds). A newer driver can fix rendering faults or slow shader building that an old phone driver has. Other phones (Mali, Xclipse, Adreno 5xx and older) keep their own driver automatically, and the log says why. To go back without rebuilding, put `XRC_VK_DRIVER=system` in the app's own `.cfg`. iOS always uses Apple's Metal through MoltenVK, so this option does not apply there.
- **CPU Core Layout** (Android; default **Auto**): which CPU cores the game's threads run on. **Auto** picks per device: **Shared** on phones, **Spread** on gaming handhelds (AYN, Retroid, AYANEO, Anbernic and other makers' devices). **Shared** runs the game's threads on the fastest core, taking turns with the main thread (best where the other cores stay at low clocks, as on most phones). **Spread** runs them on the other fast cores beside the main thread (handhelds with a fan or a performance mode). **Pair** runs them on the core that shares the fastest core's clock, as the Snapdragon 8 Elite's second prime core (other phones: Shared). **System** sets no cores at all and leaves every thread to Android. In Auto, Shared and Pair, the main core's partner cores (the 8 Elite's second prime core) are kept free of the helper threads (shader building, file reading). The choice goes into the APK's settings as `XRC_CPU_LAYOUT` (`shared`, `spread`, `pair` or `system`; Auto writes none); to try another without rebuilding, put that line in the app's own `.cfg`. The log's `cores:` lines show the cores found and the layout used.
- **Classic Touch Controls** (Android and iOS; default **Off**): the touch buttons as they were before the current layout: **A** and **B** at the bottom right, **1** and **0** at the top, **LB** and **RB** in the top corners with **E** (the Y button) and **M** (the X button) under LB, and an **OPTIONS** bar at the bottom centre. **Off** is the current layout: the A B X Y diamond at the bottom right, LB LT and RB RT down the top corners, and L3, 1, the options button, 0 and R3 across the top. The sticks work the same either way. It goes into the app when you Build; an `XRC_TOUCH_LAYOUT=classic` line in the game's .cfg in the app's own folder on the device does the same.
- **Frame Generation** (Android; default **Off**): [Lossless Scaling](https://store.steampowered.com/app/993090/Lossless_Scaling/)'s frame generation (LSFG) inside the app: between every two frames of the game a third one is computed, so the screen shows twice as many. It needs **your own copy of Lossless Scaling**, a paid Steam app: nothing of it comes with the launcher. When it is installed on this computer, the build puts its `Lossless.dll` into your APK (keep that APK to yourself); otherwise copy `Lossless.dll` into the app's folder on the device, `Android/data/com.whiterecomp.ff13/files`. The screen needs room for the extra frames: **120 Hz** for the game's 60 FPS, or an FPS limit of **30** on a 60 Hz screen; with no room, no frames are made. The game's frames are shown half a frame later than without it, and it costs GPU time and battery. Switch it live with **Frame Generation** in the in-game options menu. The app uses the free [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk) code to run Lossless Scaling's shaders. iOS does not have it.
- **Console Buttons** (Android and iOS; default **Generic Buttons**): the controller buttons the game's prompts show on the phone. **Generic Buttons** are the game's own, with or without a controller connected; **Auto** goes by the controller connected (none: the game's own); **PS Buttons** and **XB Buttons** are the icons imported with Better Button Icons, which the build puts into the app. There are no keyboard prompts on phones. Also in the in-game options menu on the device (**BUTTON PROMPTS**).
- **Touch Opacity** (Android and iOS; **0.00x** to **1.00x**, default 1.00x): how solid all the touch controls are, the buttons and the sticks, on top of each button's own opacity in the layout editor. It goes into the app when you Build, and the in-game menu's **TOUCH OPACITY** (Controls) changes it on the device. At 0.00x nothing is drawn, but every button still works where it is. So that you can always find them: when they are nearly or fully unseen, the controls show for 4 seconds when the game starts, when you touch the screen after using a controller, and whenever you hold a finger still on the screen for a second.
- **Touch layout editor** (Android and iOS, in the game): the in-game menu's **EDIT TOUCH LAYOUT** (Controls) lets you place every touch button yourself. Buttons move in groups by default (**MOVE: GROUP**): tap one and drag, and its whole group comes along in the same shape (the face buttons A B X Y, LB with LT, RB with RT, the top row; the Classic layout's own groups); pinching, **SIZE**, **OPACITY** and **RESET** then act on the whole group. Tap **MOVE: GROUP** to switch to **MOVE: BUTTON** and place buttons one at a time (the choice is remembered). Tap a button to choose it and drag it anywhere; put a second finger down and pinch to resize it, or use **SIZE -** / **SIZE +** (50% to 250%); **OPACITY -** / **OPACITY +** fade it (10% to 100%), or, with no button chosen (tap an empty place), all of them at once (the **TOUCH OPACITY** above). If the panel covers a button, drag the panel away by its text. **RESET** puts the chosen button back, **RESET ALL** all of them; **DONE** saves. The game gets no input while the editor is open. The layout is kept on the device (a `.touch` file beside the game's .cfg), separately for the new and the Classic layout, and stays through updates of the app.
- **Haptics and vibration** (Android): each touch button pressed gives a short click from the phone (**TOUCH HAPTICS** in the in-game menu, on by default). While you play with the touch buttons, the game's vibration (hits in battle; **VIBRATION** in the in-game menu) now buzzes the phone itself too; with a controller in use it rumbles the controller, as before. A phone without a vibrator simply stays still.
- **Achievements on Android and iOS:** there's no Steam on a phone, so the game keeps your achievements itself. Each one it unlocks (at the same moments as on Steam) shows an in-game pop-up at the top of the screen, with its title and description, once, and is recorded in `xrc_achievements.txt` beside the saves (`cdrive/Users/Player/AppData/Local/SquareEnix/FinalFantasyXIII` in the app's folder). They don't reach your Steam account.
- **Needs:** Clang and LLVM's linker (lld). LLVM-MinGW and MSYS2's Clang on Windows come with lld; on Linux install it, e.g. `sudo apt install lld`. Everything for the target (its system headers and libraries, its FFmpeg) is packed in the launcher.
- **Build for Linux ARM64** builds into the folder `WhiteRecomp-linux-arm64` beside the launcher. Copy that folder to the ARM64 computer, put (or link) your `FINAL FANTASY XIII` folder inside it, and run `./WhiteRecomp` there. Its `README.txt` has the steps. That computer needs Vulkan drivers and SDL2 (e.g. `sudo apt install libsdl2-2.0-0 mesa-vulkan-drivers`). Convert the cutscenes on a Windows PC first: they travel with the game folder.
- **As AppImage** (Linux targets: the switch above the Build button). When it's on, the Linux build is one file, `WhiteRecomp-aarch64.AppImage`, in that folder (with a `README.txt`) instead of the program, its `.cfg` and `cdrive`. Copy the AppImage to the other computer, put (or link) your `FINAL FANTASY XIII` folder next to it, `chmod +x` it and run it. Saves go in `cdrive/` next to the AppImage. It needs FUSE there to open (`sudo apt install libfuse2`, or `libfuse2t64`), or start it with `--appimage-extract-and-run`. It's compressed when this computer has `mksquashfs` (squashfs-tools; Linux and macOS), else packed uncompressed (the Windows launcher always does that).
- **Build for Android ARM64** makes `WhiteRecomp.apk` in the folder `WhiteRecomp-android-arm64` beside the launcher. No Android SDK or Java is needed: the launcher writes and signs the APK itself, with a key it makes the first time (`android_key.bin` and `android_cert.der` in its data folder; keep them, since Android installs an update over the app only when it's signed by the same key). With **Game Data in App** on, install `WhiteRecomp.apk` and its data APKs together: from a PC with `adb install-multiple -r WhiteRecomp.apk WhiteRecomp-data1.apk ...` (the `README.txt` has the whole line), or on the phone with a split-APK installer such as SAI (pick them all at once), then start the app. With it off: install the APK on the device, copy your `FINAL FANTASY XIII` folder to the device's internal storage or to the top of a microSD card (the game looks on every card and USB drive; anywhere else, put the folder's full path, e.g. `/storage/1234-ABCD/Games/FINAL FANTASY XIII`, in `Android/data/com.whiterecomp.ff13/files/game_dir.txt`), start the app and allow access to your files. Until the game folder is found, the app shows a screen that says where the folder must go, whether it has access to your files (tap the screen to open that setting), and if a folder of that name is in the wrong place (for example one level too deep); it checks again every second and starts the game as soon as the folder is there. The folder's `README.txt` has the steps. Cutscenes play through Android's own video decoder (convert the movies on a PC first, with Convert Movies: the `.mp4` files go with the game folder). Copying the `.mp4` files without the large `.wmp` movie files works too, and so does a folder with its `.wmp` files whole and no `.mp4` files (the game then plays the `.wmp` files itself). It has **on-screen touch controls**, round see-through buttons: **LB** with **LT** under it at the top left, **RB** with **RT** at the top right (LT and RT pressed fully), a top-centre row of **L3**, **1** (select / skip: Back), the **options** button (three bars: the in-game options menu), **0** (pause: Start) and **R3**, and the **Y / X / B / A** diamond at the bottom right. Put a finger down anywhere else on the left half of the screen and a stick appears there, a ring with a knob that follows your finger: that's the left stick (moving). Do the same on the right half for the right stick (the camera). They keep clear of the screen's camera cut-out and rounded corners. The controls hide as soon as you use a game controller and come back when you touch the screen. `XRC_TOUCH=0` in the device's `ff13.cfg` turns them off (a touch is then the mouse). A game controller, or a keyboard and mouse, work too. The APK is built with the Options tab's options as they are, packed in it; for a phone, lower settings suit (for example 960x540, 512 shadows, anti-aliasing off, effects at half resolution, 2 Pipeline Build Threads). An **FPS** above 60 asks a phone with a faster display for that refresh rate. An `ff13.cfg` in `Android/data/com.whiterecomp.ff13/files` on the device overrides the options.

- **Build for iOS / iPadOS** (new: **not tested on an iPhone or iPad yet**; reports welcome) makes `WhiteRecomp.ipa` in the folder `WhiteRecomp-ios-arm64` beside the launcher, for iOS / iPadOS 15 or newer on a device with 4 GB of memory or more (iPhone XS / XR, iPad 8th generation and later). It needs **Apple's iPhoneOS SDK**, which may not be passed around, so the launcher doesn't carry it: put an `iPhoneOS*.sdk` folder in the data folder's `ios_sdk` folder or beside the launcher (on a Mac, Xcode's is found by itself). MoltenVK (Vulkan on Metal) comes with the launcher, and the app is signed by the launcher itself, ad hoc. Install it with a sideloading tool (AltStore, SideStore, Sideloadly, or TrollStore where it works), which signs it again with your Apple ID; keep the two entitlements it asks for (more memory, a larger address space). With **Game Data in App** on, the game is in the `.ipa` and the app starts it right away. With it off, open the app once, then copy your `FINAL FANTASY XIII` folder into its folder (Files app > On My iPhone / iPad > WhiteRecomp, or from a computer); the game starts by itself once it's there. Cutscenes play from the game's own movie files (Bink2) when they're whole, and otherwise from the `.mp4` files Convert Movies made, through iOS's own video decoder (copy them with the folder). A sideloading tool may refuse an `.ipa` that large (tens of GB): then build with Cutscenes in the App off, or Game Data in App off and copy the folder. Touch controls as on Android, and Xbox, PlayStation and MFi controllers work. The folder's `README.txt` has the steps.
- **Build for Windows ARM64** (new: **not tested on an ARM PC yet**; reports welcome) builds into the folder `WhiteRecomp-windows-arm64` beside the launcher: `WhiteRecomp.exe` for Windows 11 on ARM, with its `.cfg`, `cdrive` and a `README.txt`. It needs **LLVM-MinGW**'s Clang (it has Windows on ARM's files): on Windows the launcher downloads and installs it at the first Build, as Requirements' "Install it for me" does. Copy the folder to the ARM PC, put your `FINAL FANTASY XIII` folder inside it (the folder itself or a folder link: a Windows shortcut doesn't work), and run `WhiteRecomp.exe`. If the game is installed with Steam on the ARM PC, there is nothing to copy: without the folder there, the game uses Steam's. When something it needs is missing (the game's files, Vulkan), it says so in a message instead of closing without a word. That PC needs Vulkan drivers (Snapdragon X Elite / Plus PCs have them; older ones may need Microsoft's "OpenCL, OpenGL, and Vulkan Compatibility Pack"). Cutscenes play from the game's own movie files (Bink2): keep them whole.

## Features & Mods

Options that change what the game plays. They go into the built game's settings, so they apply the next time you start the game, with no rebuild.

### Language

- **Voice:** **English** (the default) or **Japanese**, cutscenes included. Both voice sets come with the game. Convert Movies converts both cutscene sets, so either plays.
- **Subtitles & UI:** **English** (the default), **Japanese**, **French**, **German**, **Italian**, **Spanish** or **Traditional Chinese**: subtitles, menus and all other text. Every one of them is in the game's files; the PC release only lets you pick some of them (Japanese text is not offered at all), the port lets you pick any. Any voice works with any text language. With the Asian (JP) edition of the game, **Korean** is offered too (only that edition has its full text).

These replace the language you chose for the game in Steam.

### Cutscenes

- **Cutscene Colors:** **Corrected** (the default) or **Original**. FINAL FANTASY XIII's cutscenes are encoded in full color range, but the PC release shows them as if they were limited range, which crushes dark scenes to black and blows out bright ones. **Corrected** shows them as encoded, keeping the detail in shadows and highlights. **Original** gives the PC release's look. With **Cutscene Files** set to MP4 the cutscenes already had the corrected colors; with Bink2 they had the PC release's look until now.
- **Brightness**, **Contrast** and **Saturation:** sliders for the cutscenes' picture, in percent; 100% leaves it as it is (**Reset** puts a slider back). Brightness goes from 50% to 150% (black stays black), Contrast from 50% to 150% (around mid-gray), and Saturation from 0% (black and white) to 200%. They apply to both MP4 and Bink2 cutscenes, and need no rebuild.

The idea comes from the L'Cienema mod by cyanea-bt. The port does it its own way (in the game's movie shader) and uses none of the mod's files.

### PS3 Cutscenes

The PlayStation 3 release's cutscenes are sharper than the PC's: the PC's were made from them at a lower bit rate. If you have the PS3 game, **Import from PS3 Disc…** puts its cutscenes in place of the PC's, from your own disc image.

- **What it needs:** a **decrypted** disc image of FINAL FANTASY XIII for PS3 (`.iso`), or a folder with the disc's files. An image that is still encrypted is refused. The North American disc has the English voices only, so the cutscenes for the **Japanese** voice stay the PC's.
- **What it does:** it takes each cutscene off the disc (the picture as it is, the 5.1 sound turned into AAC) and saves it as the MP4 the game plays (with either **Cutscene Files** setting: with the PC's `.wmp` files set aside, Bink2 falls back to the MP4s). The PC's MP4s and `.wmp` files are not deleted but renamed to `.bak`. The import can be cancelled and started again: the cutscenes already done are kept. The PS3's video uses a different colour standard (BT.709) from the PC's; the game converts it as it plays.
- **Matching:** the disc keeps each file's cutscenes in a different order from the PC's, and has a few in other files. Each PC cutscene is matched to the disc's by its exact length in frames, so every one lands in its own place. A cutscene the disc doesn't have, or that can't be told apart from another of the same length, stays the PC's, and the log says why. Imports made before v0.0.30 put many cutscenes in the wrong places: run **Import from PS3 Disc…** again and those are redone.
- **Restore PC Cutscenes** puts the PC's files back. **Discard PC Cutscenes** deletes the `.bak` files to free about 25 GB (click twice; Steam's Verify integrity of game files brings them back).
- When copying the game folder to another device (Android, Linux ARM64), leave out the `.bak` files in `white_data/movie`.

### Save Folders

More folders to look for saves in, each time the game starts: the `.dat` save files directly in each folder (not its subfolders) are copied in when they are newer than yours (the one replaced is kept first in `save_cloud_backup`). **Add Folder…** adds one; each has a remove button.

If the game's own save folder can't be used (it can't be opened or written, or a save can't be copied into it), the game reads each save where it was found instead: the newest copy of each, from these folders (any that don't exist are skipped). New saves then go into the first of these folders that can be written and isn't one of Steam's. The game's log says when this happens.

**On Android** the app's own folder (`Android/data/com.whiterecomp.ff13`) can't be written, and on newer Androids not even read, by the phone's file manager or a PC over USB. So the game also keeps a copy of every save in **`WhiteRecomp Saves`** at the top of the internal storage, updated each time you save, for copying saves off the phone. To bring saves to the phone (`ff13-00.dat`, `ff13-01.dat` ... from a PC), put them in that folder, at the top of the internal storage or in `Download`. The next time the game starts, it takes in each one that is newer than its own copy (the one it replaces is kept in `save_cloud_backup`). This needs access to your files, which the app asks for at its first start when it has to look for the game folder; with the game in the app it doesn't ask, so allow it in Android's Settings > Apps > WhiteRecomp > Permissions > Files.

### HD Textures

Two HD mods can be imported, and one switch turns them on or off together: with **HD Textures** on, the game uses every HD pack that is installed (one or both); with it off, the game's own textures. Both go in `white_data_hd`, next to the game's `white_data` (or in the launcher's data folder when the game's folder can't be written). Your game files are not changed.

**FF XIII HD Project:** the [FF XIII HD Project](https://www.nexusmods.com/finalfantasy13/mods/17) mod's textures, imported from its ZIP file:

- **Get** opens the mod's page on Nexus Mods to download the ZIP.
- **Import ZIP…** picks the ZIP. The launcher checks it, then runs the mod's own installer steps on copies of the game's archives (the mod's Windows tools; through Wine on Linux and macOS) and puts the results in `white_data_hd`. It takes a while (about half an hour or more), needs about 25 GB free while it runs (the launcher checks before it starts), and keeps about 12 GB. If it stops (an error, Cancel, a crash, a full disk), the next **Import ZIP…** goes on from the files already unpacked: each one is checked against the ZIP and only missing or damaged ones are unpacked again. It is made for the voice language set at the time (English or Japanese voices use different archives).
- **HD Textures On/Off:** off until an HD mod has been imported, on by itself after an import. No rebuild needed.
- **Discard Old Assets** (after a finished import): deletes the mod's ZIP and the game's original archives that the HD copies replace, to free space. HD Textures then stays on, and the original game can't start without those archives: Steam's **Verify integrity of game files** brings them back.

**HD Fonts & GUI:** the [HD Font & GUI](https://www.nexusmods.com/finalfantasy13/mods/67) mod's sharper fonts, menus, cursor and map tiles, imported from its archive (the standalone version's `.rar`, or a `.zip` of its `hd_textures` folder):

- **Get** opens the mod's page on Nexus Mods.
- **Import Archive…** picks the archive and unpacks its `hd_textures` folder (about 3.5 GB) into `white_data_hd`. It takes under a minute. The mod's own `version.dll` isn't used or needed: the port swaps the textures itself, the same way the DLL does (by their contents, as the game loads them). HD Textures turns on by itself after an import.
- Importing the HD Project again keeps this pack.

### Better Button Icons

The [Console Button Prompts](https://www.nexusmods.com/finalfantasy13/mods/60) mod's console-style button icons, picked by what you play with. On the Features & Mods tab, under **Button Icons**:

- **Get** opens the mod's page on Nexus Mods (download its ZIP, v2.0).
- **Import ZIP…** picks the ZIP and takes the two sets of button icons out of it (a few seconds; the game's own files are not changed, and the mod's installer is not run). **Button Icons** turns on by itself.
- In the game, with no controller plugged in, the on-screen prompts show your keyboard's keys. With a PlayStation controller (DualShock, DualSense) they show Cross, Circle, Square and Triangle; with any other controller, the Xbox 360 buttons. Plugging a controller in or out switches them within a couple of seconds, and the game's **On-Screen Button Explanations** setting follows by itself.
- **Force Console Buttons** picks one kind of prompt whatever is plugged in: **Keyboard** (always the keys), **Generic Buttons** (the game's own controller pictures), **PS Buttons** or **XB Buttons** (the imported icons: import the mod first, or these show the game's own). **Auto** (default) goes by the controllers, as above. You can switch it while you play, too: **BUTTON PROMPTS** in the in-game options menu (Controls) has the same choices and changes the prompts at once (PS and XB appear there once the icons are imported). Android and iOS apps have their own setting, **Console Buttons** on the Cross-Compile tab.

### Hard Mode

Harder battles, built in: nothing to download or import. Start a **NEW GAME** and pick **HARD MODE** on the title screen, below NORMAL and EASY. A HARD game stays HARD: its saves are marked, and loading one makes battles hard again; other saves play as the game ships.

What HARD changes is set on the Features & Mods tab, under **Hard Mode**. The options follow the [Gameplay Tweaks](https://www.nexusmods.com/finalfantasy13/mods/5) mod's Hard Mode (version 1.16); none of its files are needed. **Preset** sets them all at once to one of that mod's ReadMe suggestions: **Harder Normal** (Faster Enemy ATB +30%, Chain Bonus Limit 600%, Enemy HP +50%), **Easy Hard** (that plus Enemy Strength & Magic +20%), **Hard** (the default: Faster Enemy ATB +50%, Chain Bonus Limit, Enemy HP +75%, Enemy Strength & Magic +20%, Stagger Time -25%) or **Everything** (every option at its hardest).

- **Faster Enemy ATB:** +30% or +50%. Enemies' ATB gauges fill faster, so they act more often.
- **Chain Bonus Limit:** 600%. The chain gauge stops at 600% instead of 999.9%, and a stagger adds 60% instead of 100%; enemies whose stagger point is above 600% stagger at 550%.
- **Enemy HP:** +50% (option 1) or +75% (option 2), mostly for enemies under 100,000 HP. Option 2 also gives +25% at 100,000 HP, down to +10% from 1,000,000.
- **Enemy Strength & Magic:** +20% (option 1) or +35% (option 2) to each enemy's favored stat. Enemies with balanced stats get +15% or +25% to both.
- **Enemy Stagger Gauge:** each attack fills it half as much, so staggers take longer.
- **Stagger Time:** a stagger lasts at most 33.75 seconds instead of 45.
- **Vercingetorix Poison:** Mission 64's Vercingetorix resists Poison more (it is not immune).

The changes are made in memory while a HARD game is loaded, and undone exactly when you load a normal one; your game files are not changed. They take effect the next time the game starts. The mod's "Fewer Character HP" option is not offered. Hard Mode used to be imported from the mod's ZIP: that's no longer needed (importing it now just says it's built in).

### Hardcore

**Hardcore Mode** on the Features & Mods tab, for any game (NORMAL, EASY or HARD):

- **Off** (default): a Game Over offers Restart, as in the game.
- **Leader Dies -> Reset:** a Game Over goes straight to the title screen: no Restart. Your progress since your last save is lost.
- **Any Character Dies -> Reset:** the same as soon as any party member is KO'd, even in the middle of a battle that could still be won.

With either one on, the pause menu's **Retry** (restart the battle) is blocked too. Your saves are never deleted or changed: Hardcore only takes away the second chances inside a play session. It applies the next time the game starts.

### Randomizer

Shuffles the game's progression, battles and economy from a **seed**, for a new playthrough every time. Nothing from outside the game is needed, and the game's files are never changed: the launcher writes changed copies of the game's tables next to its other mods each time the game's settings are saved, and the game reads those instead. Turning the Randomizer off (or every feature off) removes those copies, so the game is exactly as it ships again. On the Features & Mods tab, under **Randomizer**:

- **Randomizer** turns it on (it's off by default). Its options appear below it while it's on. Start a **New Game** with it: a save made earlier still loads, but what it already has (nodes bought, treasures opened) came from the original game.
- **Seed:** the same seed with the same options always makes the same game, so you can share both (or race). **New** makes a new seed, **Copy** puts it on the clipboard, **Paste** takes one from it (1 to 8 hexadecimal digits).
- **Preset** sets every feature at once: **Light** (small changes), **Standard** (most things) or **Chaos** (everything at its widest). Change any feature afterwards and the preset shows **Custom**.
- Every feature has its own switch, and some a choice beside it:
  - **Crystarium Stats:** the HP, Strength and Magic nodes trade places within each Crystarium stage.
  - **Crystarium Abilities:** each role's abilities move to other nodes of that role, so they can come earlier or later.
  - **ATB & Accessory Nodes:** the ATB segment and accessory slot nodes move to a stat node of the same role, at most a stage earlier or later.
  - **CP Costs:** each node's CP cost changes by up to ±25% or ±50%.
  - **Enemy Stats:** each enemy's HP, Strength and Magic change by up to ±10%, ±25% or ±50%.
  - **Stagger & Chain:** how far each enemy's chain gauge must go to stagger, and how much its chain resists, change by up to ±10%, ±25% or ±50%.
  - **Elemental Resistances:** **Shuffle** moves an enemy's own weaknesses and resistances (fire, ice, lightning, water, wind, earth) to other elements; **Random** draws them anew, with at least one element that still hurts. Enemies immune to every element (scripted ones) stay as they are.
  - **Physical & Magic Resistance:** **Shuffle** swaps an enemy's physical and magic resistance; **Random** draws them anew. An enemy is never made immune to both.
  - **Debuff Resistances:** each enemy's resistances to Deprotect, Deshell, Poison, Slow, Imperil, Curse, Pain, Daze, Defaith, Debrave, Dispel and Death, shuffled among them or drawn anew. No enemy is made immune to Death, and an enemy that was immune (bosses) stays immune.
  - **Enemy Drops:** the common and rare items enemies drop, traded among the enemies. Key items (such as the one that ends a Cie'th Stone mission) stay.
  - **Battle Shrouds:** the shroud a battle can leave behind, traded among the battles. Story rewards (Eidoliths, key items, weapons) stay.
  - **Encounters:** a battle may come with another formation of its area, made of the same kinds of enemies. Bosses, scripted battles, Cie'th Stone missions and chapters 1 and 2 stay as they are.
  - **Treasures:** what the treasure spheres and Cie'th Stone missions give (items, gear, gil), traded among them; **Contents & Amounts** changes how many too. Key items and shop passes stay.
  - **Shop Items:** every item a shop sells becomes another shop item (each shop still gets more items as the story goes on).
  - **Shop Passes:** which pass opens which shop.
  - **Prices:** buying and selling prices change by up to ±25% or ±50%.
  - **Equipment Stats:** weapons' Strength and Magic, accessories' bonuses, and how much each grows per level, change by up to ±10%, ±25% or ±50%.
  - **Upgrade EXP:** the experience weapons and accessories need to level up changes by up to ±25% or ±50%.
  - **Weapon Passives:** the weapons' special abilities, traded among each character's weapons.
  - **Accessory Effects:** what each accessory does, traded between accessory families. Each upgrade of an accessory keeps the same new effect.
  - **Synthesis Groups:** which synthesis group each accessory belongs to (which synthesized abilities it adds to).
  - **Music:** the game's music tracks traded among the scenes. The victory fanfare, the results jingle and the Game Over music stay.
- **Spoiler Log: Open Folder** opens the launcher's `mods` folder, where `randomizer_spoiler.txt` lists the seed, the features on and what moved where, by the game's internal names.

The options can't change while the game runs: the game reads the changed tables, so they wait until it closes. In a HARD game, Hard Mode changes only the battle values the Randomizer left as they were. Not randomized: the order of roles and Crystarium stages (the story's scripts unlock them) and how long a stagger lasts.

### HD Models+

The [FF XIII HD Models Plus](https://www.nexusmods.com/finalfantasy13/mods/11) mod (version 4.1.7) gives the six main characters the higher-polygon models the game itself uses in some in-engine cutscenes, or other characters' models (costumes). On the Features & Mods tab, under **HD Models+**:

- **Get** opens the mod's page on Nexus Mods; **Import ZIP…** picks its ZIP and keeps its files (about 80 MB; its batch files are not run).
- Each character gets a setting with the mod's own choices. **Original** keeps the game's model.
  - **High Quality:** the cutscene model in place of the normal one. **Ultimate** (Lightning, Sazh, Hope, Vanille, Fang): that model with more polygons where it shows (rounder arms, legs and fingers, smoother shadows on them). Lightning also has both with her **Normal Hair** (her high-quality hair isn't animated in some in-engine cutscenes that expect the normal model; the normal hair always is, at a little less detail).
  - Costumes: Lightning as **Serah Farron**, **Lebreau**, **Rygdea** or **Jihl Nabaat**; Snow **Bandaged** (from the Estheim residence), with a **Bare Chest**, or as **Fang's Ragnarok**, **Cid Raines** or **Yaag Rosch**; Sazh as **Gadot**; Hope in the **Deportee Robe** or as **Maqui**; Vanille in the **Deportee Robe** or as **Nora Estheim**; Fang as **Amodar**, **Bartholomew Estheim**, **Jihl Nabaat** or **Yuj**.
- **Costume Weapons:** On shows Lightning's gunblade and Fang's spear on their costume models, Off hides them (the mod's own question).
- **Apply HD Models** makes the models: it runs the mod's models tool (through Wine on Linux and macOS) for the characters you set, as the mod's scripts do. It first copies the game's original character models out of the game's archives (about 100 MB in the launcher's data folder, as the mod's own setup keeps), so a game whose models another mod already changed in its files is refused: restore them first (Steam: Verify integrity of game files). After you change a choice, the note under the button says to Apply again.
- **HD Models+ On/Off** switches between those models and the game's. It turns on by itself after an Apply. No Build needed; it takes effect the next time the game starts.
- Your game files are not changed: the models are kept in the launcher's data folder and the game reads them from there. With Body Sculpting on, a character it sculpted uses its sculpted models.

### Body Sculpting

The [FF XIII Body Sculpting](https://www.nexusmods.com/finalfantasy13/mods/19) mod (version 4.0.5) is an add-on of [HD Models+](#hd-models): it reshapes that mod's "Ultimate" models of Lightning, Vanille and Fang. Import HD Models+ first (you don't need to Apply it for this). On the Features & Mods tab, under **Body Sculpting**:

- **Get** opens the mod's page on Nexus Mods; **Import ZIP…** picks its ZIP and keeps its files (a second).
- **Character** picks Lightning, Vanille or Fang, and each of that character's body parts gets a setting from **1** (smaller) to **9** (larger), as the mod's own questions do. **5** leaves a part as it is. Lightning has Hips, Legs, Waist, Butt, Bust, Biceps, Arms and Neck; Vanille has Hips, Legs, Waist, Skirt (1 shorter, 9 longer), Bust, Arms and Neck; Fang has Hips, Legs, Waist, Bust, Arms and Neck.
- Fang's outfit colours, from the mod too: **Sari Color** (Red, Violet, Green, Pink, Blue as is, Cyan, Purple, Grey or Silver) and **Fur Color** (Cyan, White, Light Natural, Lighter Natural, Natural as is, Darker Natural, Dark Natural, Black or Pink). They are made by Apply Sculpting with her shapes, so a colour alone is enough for her to get a new model.
- The mod's other choice, Lightning's HQ or normal hair, follows her HD Models+ setting: **Ultimate, Normal Hair** (or **High Quality, Normal Hair**) gives the normal hair, anything else the HQ hair.
- **Apply Sculpting** makes the models: it runs HD Models+'s models tool (through Wine on Linux and macOS) on the shapes you picked, the same way the mod's own scripts do, and makes each sculpted character's whole Ultimate model set, as HD Models+'s Ultimate does. A character takes about a minute. A character left as is everywhere keeps its HD Models+ choice. After you change a choice (or Lightning's HD Models+ hair), the note under the button says to Apply again.
- **Body Sculpting On/Off** switches between the sculpted models and the game's (or HD Models+'s). It turns on by itself after an Apply. No Build needed; it takes effect the next time the game starts. A sculpted character uses its sculpted models whatever its HD Models+ setting is.
- Your game files are not changed: the sculpted models are kept in the launcher's data folder and the game reads them from there.

### Boosters

For a quicker or easier playthrough. Turn on **Boosters** on the Features & Mods tab, and in the game the **Boosters** rows of the in-game options menu (**F1**) switch each booster on and off: Speed (a slider, 1x to 8x), Max Stats, Max Gil, One-Hit Kills, Max CP, CP Multiplier and Item Drops. Each one starts off, and any of them can be switched back off at any time. Max Stats acts in battle (99,999 HP, 9,999 Strength and Magic): the menus keep showing your real stats. No F key switches a booster: F2 to F4 and F8 to F10 stay the game's.

The boosters' rows are at the bottom of the in-game options menu (**F1** opens it). On Android, the **options** button and **LB and RB together** open that menu: tap a booster's row, or choose it and press **A**, to switch it. See [In-game options menu](#in-game-options-menu).

- **F1, Game Speed:** a slider from **1x** to **8x** in steps of 0.25x: in the in-game menu (F1, then F1 again), **Left** and **Right** change it. The game runs that many times as fast: battles, the field and scenes the engine plays. Movies and voices play at their usual speed, and the play time on your save counts real time.
- **F2, Max Stats:** in battle the party has 99,999 HP and 9,999 Strength and Magic. Only the battle's copy changes: the Crystarium and the Status menu show your real stats. Switched off during a battle, the party's real stats come back at once, and their HP keep the same share of the max HP.
- **F3, Max Gil:** 999,999,999 gil to spend. Your own gil is kept meanwhile, along with any gil you earn. Spending is free, and when you switch Max Gil off your own gil comes back. If you save while it is on, the save holds 999,999,999 gil.
- **F4, One-Hit Kills:** any hit defeats the enemy it lands on. An enemy that a scene needs alive still survives with the HP it must keep.
- **F8, Max CP:** every character's CP stays at 999,999, so the Crystarium is free, as far as the story has opened it. Each character's own CP is kept meanwhile, and CP you earn still goes to it. When you switch Max CP off, everyone's own CP comes back. What you bought in the Crystarium stays bought. If you save while it is on, the save holds 999,999 CP.
- **F9, CP Multiplier:** 1x, 2x, 4x, 8x, then back to 1x. The CP a battle gives is multiplied, and the results screen shows the multiplied CP. CP already earned stays as it is.
- **F10, Item Drops:** Default, 100% Common, 100% Rare, then back to Default. In the game each defeated enemy drops at most one item: its rare one if that roll succeeds, else its common one. **100% Common:** every enemy drops its common item, never its rare one. **100% Rare:** every enemy drops its rare item; one that has no rare item drops its common one. The extra item some battles give on their own, and items from treasure spheres and scenes, are not changed.

### Quick Paradigm Shift

A battle's first paradigm shift normally plays a long cinematic, one character at a time; the later shifts are short, all three at once. Turn on **Quick Paradigm Shift** on the Features & Mods tab (off by default) and every shift is the short one, the first of a battle too. No rebuild needed; also in the in-game menu (F1 > Gameplay), where it takes effect at once.

### Airship (experimental)

**Experimental: may crash.** Keep a save from before you use it. Turn on **Airship** on the Features & Mods tab (off by default; no rebuild needed).

- After the story, once the Crystarium is at **stage 10**, the portals in **Orphan's Cradle** list places to revisit. The Narthex portal offers The Narthex, The Seventh Ark and **chapter visits** to chapters 1 to 10, the Gran Pulse portal the chapter 11 areas, and the Edenhall portal Edenhall and chapter 12's parts. Your party, stats and items are kept on a visit, and you can change the Battle Team at any time. A save made during a chapter visit holds your real post-game save.
- **F1 > Return to Orphan's Cradle** takes you back (shown once the portals are unlocked, away from Orphan's Cradle).
- Your save is a normal save; turning Airship off later changes nothing in it.

### Photo Mode

The in-game menu (**F1**) has a **Photo Mode** section with two switches. Both are off each time the game starts.

- **Free Camera:** the view leaves the game's camera and you fly it. Keyboard: **W A S D** move, **Q** / **E** (or **Ctrl** / **Space**) down and up, **Shift** faster, **Alt** slower, the mouse or the arrow keys look, **R** back to the game's camera. Controller: left stick move, right stick look, **LT** / **RT** down and up, **LS** (click) faster, **Y** back to the game's camera. Meanwhile the game gets no input, so the party stands still.
- **Cinematography:** the world holds still: the party, enemies, effects and the game's camera keep their pose and animation frame. **Period** (D-pad right) steps one frame on, **Slash** held (D-pad up) plays at a quarter speed and **Comma** held (D-pad down) at full speed.
- **Per character**, with Cinematography on: **Semicolon** (D-pad left) picks the next party member (named at the top left), **Apostrophe** (X) holds that character's pose or lets it go. A held character keeps its frame while the rest of the world plays. **[** and **]** (LB / RB) held move a held character's animation back or forward one frame at a time (with **Shift**, five), so you can pick the exact moment of the move it is in. **Backslash** lets everyone go. Turning Cinematography off lets everyone go too.

Use both together to hold a moment and frame it from anywhere. Photo Mode changes nothing in your save.

## Input Map

The **Input Map** tab changes which controller button or key presses each of the game's inputs. It is read when the game starts, so no Build is needed.

- **Controller:** one row for each of the game's controller inputs (A/Cross through RT/R2), each showing the button on your controller that presses it. Pick another button to change it. Two inputs never share a button: picking one that's taken swaps the two. **Reset Controller** puts every button back.
- **Keyboard:** **Remap a Key…**, then press the key you want to use, then the game's key it should act as. Each remapped key gets a row with **Undo**; **Reset Keyboard** puts every key back. F1 (the options menu), F5 to F7 (field of view), F11 (fullscreen) and F12 can't be remapped.
- **Options Menu:** the controller buttons that open the in-game options menu (the F1 page): **Start + Select** (default: Start and Back together) or **LB + RB**. F1 on the keyboard always opens it. Cross-Compile builds (Android, iOS, Windows ARM64) take this setting too, and so does the touch controls' options button.
- The game's on-screen prompts keep showing its own buttons and keys.

## What the download contains

- **The launcher program.** Packed inside it are:
  - **The translator (XRC):** it turns the program of your own copy of the game into C source files on your computer, as the first step of **Build**. No code of the game is in the download.
  - **The runtime the translated sources run on:** C sources for memory, threads, files, graphics (Vulkan), sound and movies.
  - **FFmpeg's libraries** (libavformat, libavcodec, libswresample, libavutil; LGPL 2.1 or later), which the game is linked with to play the movies.
  - **For the Cross-Compile tab:** Linux ARM64's system headers and libraries (from Ubuntu's packages) and FFmpeg's libraries for Linux ARM64; Android's system headers and link libraries for API 29, Clang's runtime for ARM64 Android and the NativeActivity glue (from the Android NDK: Apache 2.0, BSD, the Linux headers' GPL-2.0 with the syscall exception; their `NOTICE` is extracted with them), and the APK's compiled manifest.
  - **The movie converter's sources:** on the first **Build** the launcher turns your game's own `bink2w32.dll` into a small converter program for your system. **Clear Cache** deletes it, and the next Build makes it again.
  - **On Windows, the Steam achievements helper:** a small 32-bit Windows program that loads your install's own Steam files (`sgw.dll` and `steam_api.dll`), since the 64-bit game can't. Nothing of Valve's is included.
  - **An FFmpeg program** (GPL 2 or later, with x264) for **Convert Movies**. It's a separate program; see `THIRD_PARTY_LICENSES.txt`.
- **`THIRD_PARTY_LICENSES.txt`:** the licenses of the libraries and fonts in the launcher, and of FFmpeg, with where to get its source and how to use your own build of it.

## Building the launcher

Everything the launcher is made from is in this repository; no file of the game is needed to build it. It's written in [Odin](https://odin-lang.org/).

| Folder | What it holds |
| --- | --- |
| `launcher_src/` | the launcher, with the translator (XRC) |
| `runtime/`, `include/` | the C sources the translated game runs on |
| `overrides/` | functions written by hand in place of translated ones |
| `gen_edits/`, `translate/` | corrections made to the translated code, and the check of the game's program |
| `pgo/` | the profile for Profile-Guided Optimization, recorded while playing: function addresses and counts |
| `tools/` | the scripts below, the movie converter and the Steam achievements helper |

On Linux it needs:

- `git`, `curl`, `unzip`, `xz`, `clang`, `lld`, `llvm`, `make` and `nasm` (Ubuntu, Debian: `sudo apt install git curl unzip xz-utils clang lld llvm make nasm`)
- [Odin](https://github.com/odin-lang/Odin/releases), with its `odin` in PATH
- [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw/releases) (the `ucrt-ubuntu-22.04-x86_64` archive), with its `bin` folder in PATH: it builds the Steam achievements helper and the Windows launcher's FFmpeg

The versions used are at the top of `.github/workflows/launchers.yml`. Then, in the repository's folder:

```sh
sh tools/fetch_deps.sh linux_amd64   # third-party files, at fixed versions, checked
sh tools/ffmpeg_tool.sh linux        # the FFmpeg program for Convert Movies, from its sources
sh tools/make_bundle.sh linux        # what the launcher carries
sh tools/build_launcher.sh linux     # dist/
```

For the Windows launcher, run the first three on Linux too (WSL will do), with `windows_amd64`, `windows` and `windows`. Then copy the folder, with what they made in `launcher_src/`, to Windows, where these are needed: [Git for Windows](https://git-scm.com) (its Git Bash runs the script), [Odin](https://github.com/odin-lang/Odin/releases) with `odin.exe` in PATH, and Visual Studio or its Build Tools with "Desktop development with C++" (Odin links with Microsoft's linker). In Git Bash, in that folder:

```sh
sh tools/build_launcher.sh windows   # dist/
```

Optional, on Linux before `make_bundle.sh`: the files for the launcher's **Cross-Compile** tab (Android, Linux ARM64, Windows ARM64, iOS) and AMD's FSR library for Windows. They need `make` and `dpkg-deb` too:

```sh
sh tools/fetch_deps.sh linux_arm64
sh tools/cross_deps.sh               # about 900 MB of downloads
```

`sh tools/cross_build.sh` compiles the rest of our releases' libraries: `turnip` (Mesa's driver for Qualcomm GPUs, a big build), `lsfg` (frame generation on Android), `fsr_linux` (FSR on Linux). What each needs is at the top of the script.

Without them the launcher works the same otherwise, and the tab says that it carries no files for the system you chose. The Android part comes from Google's NDK and build tools: downloading them means accepting Google's licence for them.

The Linux ARM64 launcher is built on x86-64 Linux as well, with `lld` installed and after the two commands above: `sh tools/ffmpeg_tool.sh linux_arm64`, `sh tools/make_bundle.sh linux_arm64`, then `sh tools/build_launcher.sh linux_arm64`.

GitHub Actions does all of this in `.github/workflows/launchers.yml`, and every release is made there: no program in it was built on, or uploaded from, anybody's own computer. Nothing in the launchers is compressed or packed, so antivirus programs can look into them. Each release lists its files' SHA-256.

## License

The code written for this project (the launcher, the translator, the runtime, the hand-written overrides, the tools and the scripts) is in the public domain under the [Unlicense](LICENSE). Third-party parts keep their own licenses: see [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt).

No rights in the games are given: FINAL FANTASY XIII, its program, data, names and trademarks belong to Square Enix.

## Thanks

- **[Steamless](https://github.com/atom0s/Steamless)** by atom0s
- **killer-m** (on Nexus Mods), the creator of the FINAL FANTASY XIII Ultrawide Fix. The ultrawide support (21:9, 32:9 and wider) re-implements that mod's patches.
- **Dendonflo** (on Nexus Mods), the creator of the HD Font & GUI mod (with **MorningSpice**), whose textures **HD Fonts & GUI** imports.
- **Krisan Thyme** (on Nexus Mods), the creator of the Console Button Prompts mod (with **Echelo** and **Scarlet Crusade**), whose icons **Better Button Icons** imports.
- The creator of the Gameplay Tweaks mod on Nexus Mods, whose Hard Mode settings **Hard Mode**'s options follow.
- The creator of the FF XIII Body Sculpting mod on Nexus Mods, whose sculpting **Body Sculpting** applies to HD Models+'s models with its models tool.
