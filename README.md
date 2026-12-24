![PukeyVita](docs/banner.png)

# PukeyVita

A compatibility engine for one game, [PUKEY GODDESS SHOT TRICK](https://store.steampowered.com/app/4150720) (titled Drunken Goddess Reflux, Unreal Engine 5), for PS Vita and Windows. It reads the files of your purchased copy, runs its Blueprints, draws the interface and bar, and plays video and sound.

It runs your own copy of PUKEY GODDESS SHOT TRICK (Steam, version 1.0.2) on PS Vita and Windows. No game files are included.

**No game is included.** Neither the repository nor the VPK contains the game's assets or code. You need your own Steam copy. This project is not affiliated with the game's authors.

## Requirements

- The game from Steam, version 1.0.2 (build 27430232). Other versions are not supported: files are checked against hashes.
- A Windows 10 or 11 PC, x64.
- [Visual Studio](https://visualstudio.microsoft.com/downloads/) with the "Desktop development with C++" workload. CMake and Ninja come with it.
- [Python](https://www.python.org/downloads/) 3.10 or newer.
- [ffmpeg](https://www.gyan.dev/ffmpeg/builds/). The easiest way is `winget install Gyan.FFmpeg`.
- For the console: a PS Vita prepared for homebrew, about 1.5 GB on the memory card, and [VitaSDK](https://vitasdk.org/). Place it in `.sdk\vitasdk` or point to it with the `VITASDK` environment variable.

## Windows

From the repository root, in PowerShell:

~~~powershell
.\tools\build.cmd pc
powershell -ExecutionPolicy Bypass -File tools\prepare.ps1 -Target pc
.\build\pc\PukeyVita.exe
~~~

The first command builds the program and runs the tests. The second finds the game in your Steam libraries and prepares the type description and sounds. The Steam directory is read-only.

If the game is not found, point to its folder: `-Game "D:\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK"`. The program then needs the path to Paks as its first argument:

~~~powershell
.\build\pc\PukeyVita.exe "D:\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK\PUKEY_GODDESS_SHOT_TRICK\Content\Paks"
~~~

| Key | Action |
|---|---|
| Arrow keys or WASD | select; walk in search |
| Mouse | select and click; look in search |
| Enter or Space | accept |
| Tab or Backspace | back |
| Esc | back or pause menu |
| Q, E | tabs; E interacts in search |
| V, H | View Status, View Hand |
| F | skip |
| F11 or Alt + Enter | fullscreen |

An XInput gamepad also works, with the same buttons as on Vita. The save `save.bin` is stored next to the program.

## PS Vita

1. Build both targets. The PC build is needed to prepare the data.

   ~~~powershell
   .\tools\build.cmd pc
   .\tools\build.cmd vita
   ~~~

2. Prepare the data. Video is transcoded for the console's decoder, so this takes several minutes.

   ~~~powershell
   powershell -ExecutionPolicy Bypass -File tools\prepare.ps1 -Target vita
   ~~~

3. Install `build\vita\PukeyVita.vpk` via VitaShell. The title ID is PKVT00001.
4. Copy the contents of `build\vita_deploy\ux0` to `ux0:` on the memory card. It should look like this:

   ~~~text
   ux0:data/PukeyVita/
     Paks/        five game files
     audio/       sounds
     video/       movies
     cache/       pre-rendered images that speed up loading
     schema.txt   type description
   ~~~

5. Launch. The first file check takes a while; after that it is skipped.

When updating, simply install the new VPK over the old one: data and saves remain.

| Button | Action |
|---|---|
| D-pad | select |
| Cross, Circle | accept, back |
| Left and right stick | walk and look in search |
| Square, Triangle | View Status, View Hand |
| L, R | tabs |
| START | pause menu |
| SELECT | skip |
| Touch | press; dragging in search turns the view |
| L + R + SELECT | frame counter |
| START + SELECT | exit |

The save is stored in `ux0:data/PukeyVita/save.bin`, with settings next to it in `settings.bin`.

## Troubleshooting

| What you see | What to do |
|---|---|
| `prepare.ps1`: game is not found | Pass the game folder via `-Game` |
| `prepare.ps1`: ffmpeg is not found | Install ffmpeg and open a new PowerShell window |
| "SCHEMA.TXT NOT FOUND" | Run `prepare.ps1`. On the console, check `ux0:data/PukeyVita/schema.txt` |
| "WRONG GAME VERSION", "READ ERROR" | Update the game to 1.0.2 or verify file integrity in Steam, then copy Paks again |
| "GAME FILES NOT FOUND" | On PC, pass the Paks path as the first argument; on the console, check `ux0:data/PukeyVita/Paks` |
| No sound | On PC, the `build\vita_audio` folder is needed; on the console, `audio` |
| No videos on the console | Check the `video` folder |
| Slow loading on the console | Check the `cache` folder |
| Freeze or crash on the console | Attach `*.log` files from `ux0:data/PukeyVita` to your bug report |

Files `cpu.txt`, `gxmsafe.txt` and `trace.txt` in the data folder enable diagnostics and slow the game down a lot. They should not be present for normal play.

## What works

Rounds, cards, souls, search, saves, shop, settings, credits and the trial mode. Automated runs on PC reach the finale; wins in those runs are enabled by a key.

Known differences from the original:

- no Steam achievements or stats;
- room lighting is matched from screenshots rather than computed by UE's renderer;
- some small graphics (the board's liquid and bubbles, the skull's eyes) are recreated by eye: their colour is set by UE shaders.

Console speed is 55–60 frames per second outside loading. The first entry into the bar took about 30 seconds; loading has been sped up since then, but there are no new measurements on the console yet.

## For developers

The engine design, tests and tools are described in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), format analysis in [docs/RESEARCH.md](docs/RESEARCH.md), and decisions with reasons in [docs/DECISIONS.md](docs/DECISIONS.md).

The icon, LiveArea images and banner are drawn by `tools/art.py`. It needs Microsoft Edge or Chrome and ffmpeg.

Please do not submit game files, screenshots containing its art, Sony's SDK or the shader compiler to the repository.

## License

[GPL-3.0 or later](LICENSE): required by the Kraken unpacker from gooz. Third-party code is listed in [THIRD_PARTY.md](THIRD_PARTY.md). All rights to the game belong to its authors.
