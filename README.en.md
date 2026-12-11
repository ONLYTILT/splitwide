# Splitwide

[Русская версия](README.md)

Splits a monitor into two virtual ones that Windows treats as real: separate fullscreen windows, a
taskbar of their own, Win+arrow snapping, fullscreen games on one half.

It is made for ultrawides, e.g. 3440×1440 becomes **2560 + 880**, but any monitor can be split:
a landscape one into left + right, a portrait one into top + bottom. The refresh rate is kept
(144 Hz and up).

> The tray menu and messages are in Russian. Menu items below are given as shown, with a
> translation.

## Install

1. Download and unpack `Splitwide.zip` from [Releases](https://github.com/ONLYTILT/splitwide/releases).
2. Double-click **`Install.cmd`** and allow it to run as administrator.

The installer:
- installs [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) via winget;
- picks a monitor (an ultrawide if there is one, otherwise the primary monitor) and reads its
  resolution, refresh rate and GPU; another monitor can be picked later from the tray menu;
- creates two virtual monitors and the driver settings;
- copies the program to `C:\Program Files\Splitwide`, signs it (see below) and starts it at logon.
  Settings and the log live in `%LOCALAPPDATA%\Splitwide`.

Windows may ask once whether to trust the driver: answer "Install".
Running the installer again is safe (e.g. to update); settings are kept.

**Why it is signed.** The picture on the physical monitor is a window on top of everything else.
A regular program cannot be above Task View (Win+Tab) or the Start menu; only programs with the
uiAccess flag can, like the Magnifier. Windows starts such a program only from Program Files and
only when it is signed by a trusted certificate. The installer creates a self-signed certificate
`CN=Splitwide local code signing`, trusts it, signs the exe and **deletes the private key right
away**, so nothing else can ever be signed with it. Reinstalling replaces the certificate.

**Uninstall:** `Uninstall.cmd`. It restores the normal monitor layout and removes the autostart,
the program, the certificate and (if you confirm) the virtual monitors.

## Usage

| Action | How |
|---|---|
| Toggle split mode | click the tray icon or **Ctrl+Alt+Shift+S** |
| Change proportions | right-click the icon → «Пресет» (Preset) |
| Split another monitor | right-click → «Монитор» (Monitor) |
| Edit settings | right-click → «Открыть config.ini» (Open), then «Перечитать config.ini» (Reload) |
| Quit | **Ctrl+Alt+Shift+Q** or right-click → «Выход» (Exit) |
| See UAC prompts in split mode | right-click → «Показывать окна UAC в разделённом режиме» (Show UAC prompts in split mode) |

**UAC prompts.** UAC normally runs on the secure desktop, which Splitwide cannot show, so in split
mode the prompt opens on the invisible primary (virtual) monitor. The menu option moves UAC to the
normal desktop (`PromptOnSecureDesktop=0`). The prompt becomes visible, but security is slightly
weaker: regular programs can see the prompt and, in theory, click its buttons. `Uninstall.cmd`
turns the secure desktop back on if Splitwide turned it off.

Without that option, turn split mode off before running anything that asks for admin rights
(the installer reminds you).

## Settings

`config.ini` is created on first run for the detected monitor. Example for 3440×1440:

```ini
[general]
source_hwid=MTT1337          ; part of the Hardware ID of the virtual monitors
target_hwid=XMI3446          ; part of the Hardware ID of the physical monitor
target_width=3440
height=1440
refresh=144                  ; refresh rate of the virtual monitors
vdd_settings=C:\VirtualDisplayDriver\vdd_settings.xml
preset=2560 + 880

[presets]
; name = size of the FIRST (left/top) monitor; the second gets the rest. The first is primary.
; Sizes must be multiples of 8 and at least 320.
2560 + 880=2560
2288 + 1152=2288
1720 + 1720=1720
880 + 2560=880
```

If the height is greater than the width (a rotated monitor), it is split into top + bottom and
presets give the height of the top part, e.g. for 1080×1920: `960 + 960`, `1280 + 640`.

After editing presets, Splitwide adds the needed resolutions to the driver and restarts it.
Picking another monitor in the tray menu recreates `config.ini` with presets for its size.

Log: `%LOCALAPPDATA%\Splitwide\log.txt`.

## How it works

```
 [VDD left] [VDD right] [physical monitor]
  \_____ capture ____/          ^
            \______ fullscreen render
```

The virtual monitors take the exact place of the physical one, which is moved to the right of
everything else. Other monitors are not touched.

1. **Virtual Display Driver** creates two virtual monitors; Windows puts windows on them like on
   any other monitor.
2. **splitwide.exe** captures them (Windows.Graphics.Capture) and draws them side by side in a
   topmost fullscreen window on the physical monitor. Rendering runs on its own thread at the
   monitor's full refresh rate.
3. The physical monitor stays part of the desktop (Win11 Pro cannot remove it), so the cursor is
   kept off it (ClipCursor) and windows that land there are moved back.

The layout is changed with one SetDisplayConfig call, the API the Display settings page uses: it
sets all monitors at once and saves the result to the database Windows uses at boot. The layout
of the other monitors is remembered while split mode is off; on every layout change they get
their remembered position and rotation, and if Windows changed something at boot, Splitwide puts
it back at startup. So rearrange or rotate other monitors while split mode is **off**, otherwise
Splitwide restores the remembered layout.

### Command line

```
splitwide.exe            tray app (default)
splitwide.exe --stats    same + FPS stats in the log
splitwide.exe --layout   only apply the split layout
splitwide.exe --restore  only restore the normal layout
splitwide.exe --list     list monitors
splitwide.exe --setup    installer step (admin): config.ini, vdd_settings.xml, driver restart
splitwide.exe --mode \\.\DISPLAYn WxH rotDeg X,Y [--now | --reg]
                         set a monitor mode; --now applies at once without the registry,
                         --reg applies at once and saves to the registry
splitwide.exe --persist  save the current layout to the Windows display database
splitwide.exe --diag     current monitor settings vs the registry and the Windows display database
```

If the monitor layout gets messed up, put each monitor back with `--mode ... --now` and save the
result with `--persist`.

## Build

Requires Visual Studio 2022 Build Tools (C++) and CMake.

```cmd
splitwide\build.cmd                                   :: -> splitwide\build\splitwide.exe
powershell -ExecutionPolicy Bypass setup\package.ps1  :: -> dist\Splitwide.zip
```

The built exe **cannot be run straight from `build\`**: because of uiAccess, Windows refuses to
start it unsigned and outside Program Files. Install it with `Install.cmd` from the repository: it
uses `splitwide\build\splitwide.exe` and builds it if it is missing. Run the commands above from
the installed copy: `"C:\Program Files\Splitwide\splitwide.exe" --list`.

For debugging, `splitwide\build-dev.cmd` builds `splitwide\build-dev\splitwide.exe` without
uiAccess. It runs from anywhere (e.g. `--list`, `--diag`, `--layout`), but its picture stays below
Task View.

## Gotchas

- **One monitor per VDD instance.** One instance with two monitors freezes (VDD bugs #140/#319),
  hence two `Root\MttVDD` devices.
- **Reloading vdd_settings.xml.** Both instances run in one WUDFHost process, so the file is only
  re-read after *all* instances are disabled and enabled again.
- **One refresh rate.** Several `<g_refresh_rate>` values overflow VDD's mode buffer and some modes
  silently disappear.
- **Capture.** Windows.Graphics.Capture is capped at ~60 fps unless `MinUpdateInterval` is set to 1 ms.

## What did not work

- **"Remove display from desktop"** (DisplayCore) is not available on Win11 Pro.
- **EDID override** with Microsoft VSDB v3 (specialized display) and v2 (HMD) is ignored by Windows.
  The scripts are kept in [edid/](edid/); to undo the override run `edid\remove-specialized.ps1`
  and reboot.
- **A custom IDD driver** is postponed: unsigned drivers need test-signing, which breaks game
  anti-cheats.

## Layout

```
Install.cmd / Uninstall.cmd   one-click install and uninstall
setup/                        install, uninstall and packaging scripts
splitwide/                    source (main.cpp), CMake, build.cmd
edid/                         EDID override experiments (unused)
```
