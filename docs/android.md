# 3DNewWorld on Android (experimental)

**Status:** experimental (arm64-v8a; Android 13+; a graphics driver with Vulkan 1.3 is best, and one with 1.1 or 1.2
is drawn a slower way that no such phone has tried yet). Players have the game running on phones with a Mali-G715 and an Adreno 830; others still stop while starting
or show a black screen, and none of it has been tested on a phone here. If yours does, the log says why.

A phone or tablet with 8 GB of RAM is recommended: the game takes over 3 GB of it, and with 4 GB Android closes it while
it loads.

The start screen (Play, Settings, a notice when a new version is out) comes first, as on a computer; **Settings >
Prelaunch > Skip this start screen** goes straight into the game. (v1.4.0 and older always do.)

What's there: the runtime as `libmain.so` in an APK (SDL3's Java activity around it), with SDL3, FFmpeg and shaderc
built for Android. What isn't: setup on the phone (it builds the game code with a compiler, which a phone can't run:
the computer version's **Build for Android** does it, below) and touch controls (a controller or, in an emulator, the
keyboard).

## Setting it up

You need 3DNewWorld on a computer (Windows, macOS or Linux) with your game set up, the APK from the **same
release**, and a USB cable. No developer tools.

1. On the computer, open 3DNewWorld and choose **Settings > Prelaunch > Build for Android**. It builds the game code
   for the phone from your game files (about as long as the setup took) and puts it with the game files in a folder
   named `extracted`, in `for-android` in 3DNewWorld's data folder: next to `3dnewworld.exe` on Windows,
   `~/.local/share/3dnewworld` on Linux, `~/Library/Application Support/io.github.sm3dwrecomp` on macOS. **Show in
   Explorer** (Finder, Open folder) opens it. The game files are links to the ones already set up, so this takes no
   extra disk space where the file system allows it.
2. Install `3DNewWorld-<version>-android.apk` on the phone and open it once. It says the game isn't on the phone yet:
   opening it made its folder.
3. Connect the phone with the USB cable and choose **File transfer** on it. On the computer, copy the `extracted`
   folder into `Android/data/io.github.sm3dwrecomp/files` on the phone (about 3 GB). The phone's own file manager
   hides `Android/data` on Android 11 and newer; a computer sees it.
4. Open 3DNewWorld on the phone.

The start screen says when a new version is out (**Update to ...** at the top; not yet in v1.4.0): its **Download**
gets the new APK through the phone's browser, to install over the old one. After updating to a new version, the app
says when the game code on the phone is from another version: build for Android again with the new version and copy
`3dwgame.so` and `3dwgame.so.id` over the old ones (the game files stay).

## Another graphics driver

For phones with an Adreno graphics chip (Snapdragon), after v1.4.0. The phone's own driver is often years old, and wrong
colors, missing things, a black screen or no Vulkan 1.3 can be its fault. **Settings > Prelaunch > Graphics driver > Add
a driver** takes another one: a `.zip` with `meta.json` and the driver's library, as Eden, Azahar and other emulators
use them (Mesa's Turnip, for one). None comes with 3DNewWorld: download one in the phone's browser first. It's used from
the next start on (**Restart now**).

3DNewWorld goes back to the phone's own driver, and says so, when the new one can't be loaded or has no Vulkan 1.1, when
it crashed or hung before the game had run for 300 frames, or when it was closed before any button was pressed on the
start screen (what a black screen looks like from here). When the phone's own driver can't run 3DNewWorld at all, a
message box offers the choice instead of the start screen.

The code: `runtime/nvn/vulkan/gpu_driver.c`, `GpuDrivers.java`, and libadrenotools (`third_party/libadrenotools`), which
loads the driver. The log's `[driver]` lines say which one runs and why one was left.

## How the game code is built

The computer's game code generator for Android's guest window (`tools/gen_window.py`, frozen into
`3dwgen`) and the bundled zig, compiling for arm64 against musl's headers (zig has no Android ones; the game code
uses no C library structures) and linking with zig's lld against stand-ins for `libmain.so` and `libc.so`
(`runtime/gamebuild.c gamebuild_run_android`). It has the same id as the one `make PLATFORM=android` builds
(`make PLATFORM=android check-android-id`).

## Building (Windows: MSYS2 UCRT64 shell; macOS / Linux: a terminal)

With **Android Studio** (2026.2 or newer): in its SDK Manager, install Android SDK Platform 35 and, under SDK Tools,
NDK (Side by side) 30. The scripts use its SDK, NDK and JDK (`tools/android/env.sh`; `ANDROID_HOME` / `JAVA_HOME`
pick others):

    tools/android/build_deps.sh          # SDL3, shaderc, FFmpeg for arm64-v8a  (build/android/deps)
    tools/android/apk.sh                 # -> build/android/3DNewWorld-<version>-android.apk  (no game code)

`apk.sh` builds the runtime (`libmain.so`), stages it with the libraries and assets in `build/android`, and runs
Gradle (`android/gradlew`). After it has run once, `android/` also opens as a project in Android Studio: Build >
Generate App Bundles or APKs > Build APK(s) packages the staged libraries again, and Run installs it on a device or
emulator. Rebuild the native code with `apk.sh` (Android Studio doesn't compile it). The version comes from the PC
builds' (`runtime/ui/launcher.mm`).

Without Android Studio, everything can go under `build/android` instead (nothing system-wide, about 5 GB): run
`tools/android/setup_sdk.sh` first (JDK 21, the SDK command-line tools, platform 35, NDK 30; `--emulator`: also the
emulator, below), then the two commands above.

The game code, from your own game files' `exefs` (the AArch64 generator mode, as on Linux aarch64 and macOS, but for
Android's guest window at `0x10_0000_0000` - below):

    cd tools
    ./venv/bin/python gen_window.py sdk  <exefs>/sdk  0x1006000000 ../generated-android/sdk --hle ../runtime/hle/hle_symbols.txt --simd asm
    ./venv/bin/python gen_window.py main <exefs>/main 0x1000000000 ../generated-android/main --simd asm
    cd .. && make PLATFORM=android build/android/build/3dwgame.so   # (+ .id)

(Windows: `./venv/Scripts/python`. On a Mac set up for the macOS version, `<exefs>` is
`~/Library/Application Support/io.github.sm3dwrecomp/extracted/exefs`.)

## Running

On a device with USB debugging on, or in the emulator:

    tools/android/deploy.sh [game folder] --log

installs the APK, copies the game code library and the game files (`exefs`, `romfs`: about 7 GB the first time) into
the app's folder on the shared storage (`/sdcard/Android/data/io.github.sm3dwrecomp/files`, the data root: saves,
settings and the logs in `logs/` live there too), starts the game, and after a minute saves the session's log as
`3dnewworld.log` and `logcat.txt` next to the script. The game folder defaults to this checkout's `private/game`, else the macOS / Linux
version's own `extracted/`.

## The emulator on an Apple Silicon Mac

The arm64 system image runs natively there, so this is the real APK as on a phone - except the GPU: Vulkan goes
through the emulator to the Mac's MoltenVK, with whatever features that passes on (the renderer is best on Vulkan 1.3).

    tools/android/setup_sdk.sh --emulator   # + emulator, Android 15 arm64 image, virtual device "3DWorldRecomp"
                                            #   (8 GB RAM, 32 GB storage, host GPU)
    tools/android/emulator.sh               # starts it, waits for the boot
    tools/android/deploy.sh --log           # (the first copy of the game files takes a few minutes)

Or with Android Studio: Device Manager -> a Pixel 8, Android 15 (API 35) **arm64-v8a** image, Show Advanced Settings:
RAM 8192 MB, internal storage 32 GB, graphics Hardware; start it, then `deploy.sh --log` (it finds Android Studio's
adb in `~/Library/Android/sdk`).

The keyboard works as on the PC (the emulator passes it through); a controller usually doesn't reach the emulator.

## The emulator on a Windows or Linux PC

Android Studio's x86_64 images (tried: Android 17 with Google Play, on Windows) run the arm64 APK through Android's own
translation, and the game with it: give the virtual device 8 GB of RAM, 24 GB of storage and hardware graphics, then
`deploy.sh --log`. Building the shaders takes about three minutes the first time. Its Vulkan is the PC's, so it says
nothing about a phone's driver.

Switches for tests, set with adb before the app starts: `adb shell setprop debug.sm3dw.env "LARECOMP_A=1 LARECOMP_B=2"` (the
program's `LARECOMP_*` switches), `adb shell setprop debug.sm3dw.adreno 1` (offers the graphics driver choice on any GPU;
2 and 3: `runtime/nvn/vulkan/gpu_driver.c`).

## What the first runs will tell

- **The guest address range**: the game's memory is a fixed 12.5 GB window, at `0x10_0000_0000` on Android
  (`0x70_0000_0000` on a computer). A phone with a 39-bit address space (512 GB) has its system libraries all through
  `0x70_0000_0000` before the app starts (PrimeRecomp's first Android version stopped there). On a PC the program
  re-executes itself until it gets its window; an Android app can't, so if something already sits there the log says
  `FATAL: guest address range ... is not free` with what holds it (`[guest] taken:` lines).
- **Vulkan**: `[vk]` lines name the device and what it lacks (the emulator's, then each phone's driver).
- **Crashes**: `logcat.txt` has the native backtrace; `build/android/build/libmain.so` and `3dwgame.so` keep their
  symbols for `ndk-stack` / `llvm-addr2line`.
