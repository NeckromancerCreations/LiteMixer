# LiteMixer

A small, portable Windows audio control panel with built in AI noise reduction.
One small exe, no installer, no admin rights, no background services.

## Download

Get **LiteMixer.exe** from the [latest release](https://github.com/NeckromancerCreations/LiteMixer/releases/latest),
put it in any folder and run it. Requires Windows 10 or 11 (64 bit).

## Features

**Speakers / Headset tab**
* Pick any playback device, set it as the Windows default (or the default for calls)
* Volume, mute and left/right balance per device
* Every app currently making sound on that device, with its own volume and mute
* Send any single app to a different output (for example, calls on the headset and everything else on the speakers).
  Uses the same Windows feature as Settings > Sound > Volume mixer, so it sticks after restarts.
  "Reset all apps" puts everything back on the Windows default.

**Microphone tab**
* Pick any recording device, set default or default for calls, volume, mute

**AI Noise Reduction tab**
* Cleans your mic in real time with RNNoise, a small neural network built for speech (keyboard, fans, hum, hiss)
* Strength slider blends clean and original audio
* Voice gate fully silences the gaps between words (0 = off)
* Live input and output meters

**Hotkeys (work from anywhere, with an on screen popup)**

| Keys | Action |
|---|---|
| Ctrl+Alt+M | Mute / unmute microphone |
| Ctrl+Alt+S | Mute / unmute speakers or headset |
| Ctrl+Alt+D | Switch to next output device |
| Ctrl+Alt+Up / Down | Volume up / down |
| Ctrl+Alt+N | AI noise reduction on / off |

**Tray icon**: left click opens or hides the window; right click gives you device switching, mutes and noise reduction.

**Options**: start with Windows, start minimized, close to tray, auto start noise reduction.

## Using noise reduction in Teams, Zoom, Webex and other apps

Windows does not let a normal program create a new microphone, so LiteMixer sends the cleaned audio
into a virtual audio cable that your chat app then listens to:

1. Install the free VB CABLE driver once from https://vb-audio.com/Cable/
   (run `VBCABLE_Setup_x64.exe` as administrator, then reboot). The app has a Download VB CABLE button and a full Setup guide on the AI Noise Reduction tab. This is the only step that needs admin,
   and VB CABLE is not in the winget repository, so it has to come from that page.
2. In LiteMixer, AI Noise Reduction tab: choose your real mic on top, and **CABLE Input** as the output
   (LiteMixer selects it automatically when it finds it).
3. In Teams, Zoom, Webex or Google Meet, set the microphone to **CABLE Output**, and turn off the app's own noise suppression so audio is not cleaned twice.

To just hear what it does, send the cleaned audio to your headset instead.

## Notes

* Settings live in `%APPDATA%\LiteMixer\LiteMixer.ini`. Start with Windows uses your user Run key (no admin).
* Apps running as administrator may show as "PID 1234" because a normal user process cannot read their name.
* Some Intel graphics drivers use Ctrl+Alt+Arrow for screen rotation. If volume hotkeys do nothing, turn that off in the Intel control panel.
* Per app output routing needs Windows 10 version 1803 or newer.

## Building from source

The exe is cross compiled with Zig (no Visual Studio needed):

```
pip install ziglang
./build.sh
```

Or on Windows with Zig installed (`winget install zig.zig`):

```
zig cc -target x86_64-windows-gnu -O2 -c rnnoise/src/*.c -Irnnoise/include
zig c++ -target x86_64-windows-gnu -O2 -std=c++17 -municode -Wl,--subsystem,windows -Irnnoise/include src/main.cpp src/app.rc *.o -o LiteMixer.exe -lole32 -luuid -lcomctl32 -lshell32 -luser32 -lgdi32 -ladvapi32 -s
```

## Credits

Noise reduction: [RNNoise](https://github.com/xiph/rnnoise) v0.1.1 by Jean Marc Valin / Xiph.Org, BSD license (see `rnnoise/COPYING`).

LiteMixer itself is released under the MIT License (see `LICENSE`).
