# Bladeslinger Vita

This is a wrapper/loader port of *Bladeslinger* (Android) for the **PS Vita**.

The port works by loading the official Android ARMv7 ELF shared libraries (`libmono.so`
and `libunity.so`) into memory via `kubridge`, bridging Android Bionic/JNI/FMOD/GLES 2.0
imports with native PS Vita reimplementations (`vitaGL`, `vitaShaRK`, `sceAudioOut`,
`FalsoJNI`), and applying minimal preimage-verified runtime patches so the game runs
natively without modifying any copyrighted game scripts or assets.

**This software does not contain the original code, executables, assets, or other
non-redistributable parts of the game. The authors do not promote or condone piracy
in any way. To launch and play the game on their PS Vita device, users must provide
their own legally obtained copy of the game in the form of an Android `.apk` and
`.obb` expansion file.**

Tested with *Bladeslinger* Android v1.5.2 (`com.kerosenegames.bsep1free`, Unity `3.5.7f6`
+ Mono `2.6.5`) whose official ARMv7 libraries are:
- `lib/armeabi-v7a/libunity.so` (`6,880,024` bytes, SHA-256 `06e0e5ae528fdb1f18bbfe6f5eea9fb8724cef1d3b6fc91a739d9ba7db01006f`)
- `lib/armeabi-v7a/libmono.so` (`3,815,628` bytes, SHA-256 `4f4dfc34dcb1d231243a6cc20c7ecc84624d600e8cd26faae7cc9a9377b0b404`)

> **Early Alpha / Testing Status Notice:** This is an early **Alpha** release shared for
> community testing. All **25/25 Unity scenes** (System/Menu, Chapters 1–6, Bosses
> *The Barman* & *The Sheriff*, live 3D *Horde Mode* Wave 1, and all 11 building
> interiors `Interior_01`–`Interior_11`), FMOD audio, twin-stick + button combat, and
> encrypted save persistence have been verified on **Vita3K** (`0 [invalid_access]`,
> `0` crashes/freezes). **Real PS Vita hardware verification (PCH-1000/2000) is pending** —
> passing Vita3K does not guarantee identical behavior on real SGX543MP4+ hardware, so
> visual quirks, shader compile hitches, or device-specific issues may still occur.

## Screenshots (Captured on Vita3K — Low Graphics Preset)

| Main Menu | Chapter 1 Canyon Combat |
| :---: | :---: |
| ![Main Menu](screenshots/01_main_menu.png) | ![Chapter 1 Canyon Combat](screenshots/02_chapter1_combat.png) |
| **Chapter 2 Cavern (2v1 Hulking Bruiser)** | **Chapter 3 Jailhouse** |
| ![Chapter 2 Cavern](screenshots/03_chapter2_cavern.png) | ![Chapter 3 Jailhouse](screenshots/07_chapter3_jailhouse.png) |
| **Chapter 5 Boss: The Barman** | **Chapter 6 Final Boss: The Sheriff** |
| ![Chapter 5 Boss: The Barman](screenshots/04_chapter5_boss_barman.png) | ![Chapter 6 Final Boss: The Sheriff](screenshots/05_chapter6_boss_sheriff.png) |
| **Horde Mode Arena (Wave 1)** | **Building Interior Combat (`Interior_09`)** |
| ![Horde Mode Arena](screenshots/06_horde_arena.png) | ![Building Interior Combat](screenshots/08_interior_combat.png) |

## What you need before starting

- A PS Vita or PSTV running custom firmware (HENkaku / Ensō) with **VitaShell**.
- Around **1.2 GB** of free space on `ux0:`.
- Your own legally obtained Android v1.5.2 copy of *Bladeslinger* (`.apk` +
  `main.29.com.kerosenegames.bsep1free.obb` or `.zip` containing the `.obb`).
- **Python 3** on your PC to verify and stage the game files.

## Setup Instructions (For End Users)

### 1. Required Plugins

Install [kubridge](https://github.com/bythos14/kubridge/releases) (**v0.3.1_hotfix**
by `bythos14` — older v0.1 releases lack `kuKernelMemProtect` and ARM `SWP` support) and
[FdFix](https://github.com/TheOfficialFloW/FdFix/releases): copy `kubridge.skprx`
and `fd_fix.skprx` to `ur0:tai/`, then add them to `ur0:tai/config.txt` under `*KERNEL`:

```ini
*KERNEL
ur0:tai/kubridge.skprx
ur0:tai/fd_fix.skprx
```

**Firmware & Plugin Notes:**
- `kuKernelMemProtect` in `kubridge v0.3.1_hotfix` uses SceSysmem offsets for PS Vita
  firmware **3.60 and 3.65** (recommended). Other firmwares are unverified and may fail
  RWX protection at boot; the loader checks weak `kubridge` imports on startup and
  displays an on-screen error instead of crashing silently if `kubridge` is missing or
  outdated.
- Do **not** install `fd_fix.skprx` if you are already using `rePatch` (rePatch already
  includes the fd fix).

Reboot your PS Vita after editing `ur0:tai/config.txt` so the plugins take effect.

### 2. Shader Compiler (`libshacccg.suprx`)

Install `libshacccg.suprx` if you do not have it already by following
[this guide](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx).
It must be extracted from your own console; without it, `vitaGL` / `vitaShaRK` cannot
compile the game's GLSL ES 1.00 shaders at runtime.

### 3. Prepare the game files from your Android `.apk` & `.obb`

Run the included data preparation script on your PC against your legally obtained files:

```sh
python3 tools/prepare_data.py \
  --apk /path/to/bladeslinger_1.5.2.apk \
  --obb /path/to/main.29.com.kerosenegames.bsep1free.obb \
  --out bladeslinger_data
```

*(You may also pass a `.zip` archive containing the `.obb` to `--obb`.)*

What this script does automatically:
- Verifies the exact byte sizes and SHA-256 checksums of `libunity.so` and `libmono.so`,
  copying only the required ARMv7 libraries and `settings.xml`.
- Repacks `main.29.com.kerosenegames.bsep1free.obb` into a **100% STORED ZIP32** archive
  (`~1.08 GB`) with full CRC-32 verification of every entry so Unity does not bottleneck
  on CPU Deflate decompression during scene loads.
- Extracts `assets/bin/Data/Managed/*.dll` for fast Mono assembly startup.

### 4. Copy the prepared files to your PS Vita

Copy the **contents** of `bladeslinger_data/` into `ux0:data/bladeslinger/` on your PS Vita
so you end up with paths like:

```text
ux0:data/bladeslinger/libmono.so
ux0:data/bladeslinger/libunity.so
ux0:data/bladeslinger/main.29.com.kerosenegames.bsep1free.obb
ux0:data/bladeslinger/assets/bin/Data/settings.xml
ux0:data/bladeslinger/assets/bin/Data/Managed/Assembly-CSharp.dll
ux0:data/bladeslinger/files/
ux0:data/bladeslinger/shader_cache/
```

Transfer options (fastest first):
- **SD2Vita / microSD:** Put the card directly into your PC and copy `bladeslinger_data/*`
  into `ux0:data/bladeslinger/`.
- **USB:** Open VitaShell, press `Select` (set to USB mode), and copy via PC.
- **FTP:** Open VitaShell, press `Select` (FTP mode), and transfer via FileZilla.

### 5. Install the VPK

Download `bladeslinger_vita.vpk` from the [Releases](../../releases) page (or build it
from source below), copy it to `ux0:`, and install it with VitaShell (`X` → confirm).
Launch **Bladeslinger** from the LiveArea.

### 6. Recommended (Optional)

- [PSVshell](https://github.com/Electry/PSVshell/releases) overclocked to **500 MHz CPU /
  222 MHz GPU** is recommended for smoother frame pacing in heavy multi-enemy arenas such
  as *Chapter 2 Cavern*.

## Controls

The loader provides a hybrid **Dual-Analog + Physical Buttons + 4-Finger Front Touchscreen**
control scheme calibrated for `960x544` 2-Hand Traditional Mode (zero modifications to
`Assembly-CSharp.dll`):

| PS Vita | Action |
| --- | --- |
| Left Stick / D-Pad | Move William Black |
| Right Stick | Camera look (yaw & pitch) |
| Square (`[]`) | Horizontal blade slash (alternates L/R combo swipes) |
| Triangle (`/\`) | Vertical heavy slash |
| Circle (`O`) | Fire gunblade (`Shoot`) |
| Cross (`X`) | Evade (`Dodge`) |
| L Trigger | Spirit Haymaker (`Punch`) |
| R Trigger (Hold) | Guard (`Block`) |
| Start | Pause / Back |
| Select | Inventory / Spirit Cards |
| Front Touchscreen | Full 4-finger touch UI (menus, Spirit Cards, QTE sigils) |
| L + R + Select | Open / Close **In-Game Trainer** (Combat, Gear, World Warp, QoL & Perf HUD) |
| Select + Start | Clean exit (flushes `PlayerPrefs` and closes audio) |

### In-Game Trainer (`L + R + Select`)

Press **`L + R + Select`** at any time to open the 4-tab overlay menu (`L`/`R` switch tabs,
`D-Pad Up/Down` select, `X` or `D-Pad Left/Right` toggle/cycle, `O` or `L+R+Select` close):

- **Combat:** God Mode, Infinite Spirit, One-Hit Kill, Max Combo Streak, Full Heal Now, Kill All Enemies
- **Gear:** +100,000 Gold, +50 Spirit Stones, Unlock All Upgrades, Unlock All Spirit Cards, Unlock All Store Items
- **World:** Unlock All 6 Chapters & Difficulties, Unlock Horde Arena, Scene/Boss Warp (Ch.1–6, Barman, Sheriff, Horde, Main Menu)
- **QoL / HUD:** Auto-Pass Demon Barrier QTE (`alwaysPassGestures`), Move Speed (`1.0x`/`1.5x`/`2.0x`), Game Speed (`0.5x`–`2.0x`), Show FPS/RAM/VRAM/Mono HUD, **FPS Cap (`60 FPS` vsync / `30 FPS` 2-VBlank lock)**
- *Optional boot override:* Create `ux0:data/bladeslinger/fps_cap.txt` containing `30` to boot directly into the 2-VBlank **30 FPS** lock for steadier frame pacing on real PS Vita hardware.

## Technical Highlights & Optimizations

- **PS Vita Low Graphics Preset & GPU Pipeline Optimization:** Reports Bladeslinger's
  official **Low** tier (`Adreno 205` profile) by default so `PlatformQualitySettings`
  cleanly disables redundant offscreen passes (realtime `CharacterShadowCam` FBOs,
  `128×128` planar reflection cameras, `ScreenFX`, `Lukemaps`, `Bling`, anisotropic
  filtering) and switches to `ShaderLOD=100`, `SAVE_FILLRATE`, `MaximumMeshLOD=1`, and
  1-bone skinning — cutting per-frame FBO switches from `2–4 → 0` and lifting heavy-scene
  FPS by `+45%` to `+322%` on Vita3K while preserving native `960×544` resolution, fog,
  weapon trails, light probes, and gameplay clarity. Paired with **FP16 USSE2** shader
  precision (`use_fastmath`/`use_fastprecision`/`use_fastint`), an **expanded GLES 2.0
  state filter** (`glUseProgram`, `glActiveTexture`, `glBindTexture` across 16 units,
  `glEnable`/`glDisable`, `glDepthMask`/`glDepthFunc`, `glBlendFunc[Separate]`,
  `glColorMask`, `glCullFace`/`glFrontFace`, `glViewport`/`glScissor`, `glBindBuffer`,
  `glBindFramebuffer`, vertex attribs — eliminating `14%–18%` of redundant GL calls per
  frame in 3D scenes), a `glDrawArrays` > `49,152`-vertex chunking guard, an optional
  **2-VBlank 30 FPS lock** (`sceDisplayGetVcount` + `sceDisplayWaitVblankStart`), and
  right-sized memory pools (`192 MB` Newlib heap / `4 MB` SceLibc heap / `48 MB` Mono RWX
  / `28 MB` vitaGL RAM / `64 MB` CDRAM / `12 MB` PHYCONT).
- **Mono 2.6.5 JIT & Cooperative Boehm GC Runtime:** Dedicated **48 MB contiguous RWX
  arena** (`kuKernelMemProtect`, observed peak `13–15 MB`) with `MAP_FIXED` support,
  `kuKernelFlushCaches` I-cache flush hook, `MONO_DEBUG=explicit-null-checks` (avoiding
  unhandled POSIX `SIGSEGV` null traps), ARMv7 `dmb ish` replacements for deprecated ARMv6
  CP15 barriers, and conservative kernel stack-range scanning (`sceKernelGetThreadInfo`).
- **Hardware ATC → DXT1/DXT5 Transcoder & GLES 2.0 Pipeline:** Transcodes Adreno ATC
  compressed textures to native SGX543MP4+ **DXT1/DXT5 (`UBC1`/`UBC3`)** on upload for
  4×–8× CDRAM savings, paired with a GLSL ES 1.00 sanitizer, dead vertex-shader varying
  stripper (`SHARK_OPT_SAFE`), persistent `.gxp` disk cache (`ux0:data/bladeslinger/shader_cache/v5/`),
  and virtual FBO handle remapping.
- **Static-Batch EBO & CPU-Index Rebaser:** Rebases Unity 3.5.7 high-index static batches
  (up to 65K vertices) down to 0-based vertex offsets with an LRU rebased-EBO cache to
  prevent GXM vertex ring overflow and preserve full level geometry.
- **Single-`SceUID` `sceIoPread` OBB VFS & Save Integrity:** Shares one `SceUID` file
  handle across up to 512 virtual cursors backed by a **24×64 KB (1.5 MB) LRU cache**
  using single-syscall `sceIoPread` (halving SD-card seek+read syscalls and staying well
  within PS Vita's open-FD limit even when Unity opens 192 concurrent OBB streams), plus
  negative `dlopen` caching, atomic `O_TRUNC` file replacement, unified Unix-epoch timed
  waits, and an infinite thread-safe `xorshift64*` virtual `/dev/urandom` device so
  encrypted AES-CBC saves never hit EOF.
- **Double-Buffered Native FMOD Audio & Real-Hardware Hardening:** Dedicated `USER_2`
  thread at raised priority (`0x100000F0`) streaming 24 kHz stereo S16LE PCM through
  **2×64-byte-aligned ping-pong buffers** to `sceAudioOutOutput`; boot-time preflight
  checking `kubridge v0.2+` weak stubs and required data files with a readable on-screen
  error screen; `SCE_CTRL_INTERCEPTED` PS-overlay input guard, `sceTouchGetPanelInfo`
  active touch calibration, and periodic `sceKernelPowerTick` auto-suspend inhibit.

## Known Issues & Limitations (Alpha)

- **Real PS Vita hardware testing pending:** All 25 scenes have been verified on Vita3K,
  but real PCH-1000/2000 hardware validation has not yet been completed. Community testers
  on real PS Vita hardware should verify: (1) cold launch & `.gxp` shader compilation via
  `libshacccg.suprx`, (2) audio crackle-free playback & sleep/resume (`ScePower` suspend),
  (3) 60 FPS vs 30 FPS (`L+R+Select` → `QOL/HUD` → `FPS CAP`) stability in `Chapter2_Cavern`
  & `HordeMode_Arena`, (4) encrypted save persistence after reboot, and (5) PS-button
  LiveArea overlay suspend/resume.
- **First-load shader compilation hitches:** Entering a scene for the first time compiles
  its shaders via `libshacccg.suprx` and caches `.gxp` binaries to
  `ux0:data/bladeslinger/shader_cache/v5/`; subsequent visits load directly from cache.
- **Graphics quality preset:** Defaults to Bladeslinger's official **Low** graphics tier
  for optimal PS Vita frame pacing and memory headroom (native `960×544` resolution, fog,
  and weapon trails remain enabled; realtime reflection/shadow FBOs and `ScreenFX` are
  disabled). Real-device profiling on PCH-1000/2000 is still pending.
- **Intro/Logo video clips:** Startup `.mov` logo clips are cleanly skipped so boot
  advances straight to the Main Menu without stalling.
- **Online/Android services:** Third-party monetization and analytics SDKs (`GoogleIAB`,
  `AmazonIAP`, `Tapjoy`, `Kontagent`) are stubbed offline; local encrypted saves work
  normally under `ux0:data/bladeslinger/files/Saves/`.

## Build Instructions (For Developers)

Requires [VitaSDK](https://vitasdk.org/) with `vitaGL`, `vitaShaRK`, `SceShaccCgExt`, and
`mathneon` installed in your `$VITASDK` sysroot.

```sh
git clone https://github.com/dtwnkhung/bladeslinger-vita-port.git
cd bladeslinger-vita-port
cmake -B build_vita .
cmake --build build_vita -j
python3 tools/verify_build.py --build-dir build_vita
```

Output artifacts:
- `build_vita/bladeslinger_vita.self`
- `build_vita/bladeslinger_vita.vpk`

## ❤️ Support the Project

If you enjoy my work and would like to support future game ports,
consider buying me a coffee. Donations are completely optional
and greatly appreciated!

[![Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/quangnhat99905)

## Credits

- **Kerosene Games / Luma Arcade** for creating *Bladeslinger*.
- [TheFloW](https://github.com/TheOfficialFloW) for `kubridge`, `FdFix`, `so_util`, and
  pioneering Android ARMv7 `.so` loader techniques on PS Vita.
- [Rinnegatamante](https://github.com/Rinnegatamante) for `vitaGL`, `vitaShaRK`, and
  `so_util` improvements.
- [Volodymyr Atamanenko](https://github.com/v-atamanenko) for `FalsoJNI` and
  `soloader-boilerplate`.
- [bythos14](https://github.com/bythos14) for maintaining `kubridge`.
- The PS Vita homebrew community for documentation, tooling, and inspiration.

## License

MIT License — see [LICENSE](LICENSE).  
`third_party/kubridge` is MIT-licensed by Andy Nguyen — see
[third_party/kubridge/LICENSE](third_party/kubridge/LICENSE).  
`third_party/falso_jni` is MIT-licensed by Volodymyr Atamanenko — see
[third_party/falso_jni/LICENSE](third_party/falso_jni/LICENSE).

> **Note on compiled VPK binaries:** Prebuilt `.self`/`.vpk` binaries statically linked
> against `vitaGL` must comply with `vitaGL`'s LGPLv3 / GPLv3 license terms.

## Disclaimer

*Bladeslinger* is a trademark of Kerosene Games / Luma Arcade. All rights reserved.

The work presented in this repository is not "official" and is not produced, endorsed, or
sanctioned by Kerosene Games, Luma Arcade, or any owner(s) of the aforementioned
trademark(s).
