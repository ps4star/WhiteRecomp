Download the launcher for your system: **WhiteRecompLauncher_windows.exe** (Windows, also Windows on ARM), **WhiteRecompLauncher_linux** (Linux x86-64), **WhiteRecompLauncher_linux_arm64** (Linux ARM64; `chmod +x` either) or **WhiteRecompLauncher_macos.zip** (macOS, Apple silicon or Intel; experimental, not signed: right-click the app and choose Open the first time). Put it in a folder of its own: Build makes the game beside it. For [RecompLauncher](https://recomplauncher.com): `WhiteRecomp-v0.0.45-windows-x64.zip`, `WhiteRecomp-v0.0.45-linux-x64.tar.gz` or `WhiteRecomp-v0.0.45-linux-arm64.tar.gz`. See README.md.

**Updating:** replace your old launcher with the new one and **Clear Cache and Build** when it asks. Your saves, your game folder and your mods are kept. Android / iOS: Cross-Compile the app again and install it over the old one.

Changes since v0.0.44:

## The launcher no longer contains the translated game
- **Your own copy of the game is translated on your computer.** Until now the launcher carried the translated code. It carries none now: **Build** first translates your game's program (about half a minute on our test PC), then compiles it as before. For FINAL FANTASY XIII the Build also needs **Steamless** (and **Mono** on Linux and macOS): the launcher offers to download it on the Home tab.
- **Everything is open.** The whole source is in this repository, and every file below was built from it by GitHub Actions, not on anybody's own computer. `SHA256SUMS.txt` lists their checksums.
- **Nothing in the launcher is compressed any more.** Some antivirus programs took the packed data inside it for a trojan. The download is larger because of that.
- **The Cross-Compile files are downloaded when they are needed.** The first Build for Android, iOS, Linux ARM64 or Windows ARM64 fetches them from this release, once, and checks them. (Without internet: put `WhiteRecomp-cross-<system>.zip` from the files below beside the launcher.)
- **Convert Movies no longer needs Wine on Linux and macOS.** The movie converter is now made on your computer too, from the game's own movie library: once, with the first **Build**, and again only after **Clear Cache**. It is a program for your own system, where it used to be a 32-bit Windows one. (Wine is still used for mods whose tools are Windows programs.)
- **The FFmpeg program it encodes with comes with the launcher on every system**, built from source and much smaller than before.

## Faster graphics
- **About 20 to 40 % less work for the graphics chip** in the scenes we measured (1080p, an AMD laptop chip: two battles and a field), with the same picture. It helps most where the graphics chip is the limit: laptops, handhelds, high resolutions. How much you gain depends on your computer.

## New
- **Distant voices (#96).** The game lowers party members' voices with distance. **F1 > DISTANT VOICES: LOUDER** raises the quiet ones. The original mix stays the default.
- **HD menus and textures at 720p and other small resolutions (#103)** no longer look jagged: smaller versions of the pictures are made while you play.
- **F1 menu lists (#99):** options with more than two choices open a list.

## Fixed
- **Ultrawide menus (#101):** the background no longer zooms, and the rows are in place from the first frame.
- **Button prompts (#100)** that went blank or were cut into pieces after changing the controller while playing.
- **Picture in picture and the pause background (#98)** after changing the resolution in the F1 menu.
- **A stretched picture (#92)** in the field after changing the aspect ratio in the F1 menu.
- **The frame rate choice "V-Sync" is now called "Match display" (#89).** V-Sync itself has its own switch.
- **Android, Adreno 640 (for example Xiaomi Mi 9, #94):** a watcher for the slow-down after menus and movies is on. We have no such phone: please tell us whether it helps.
- **Macs (#102):** the README names a Mac a player has tested, and how to get the Windows version of your game with SteamCMD.
