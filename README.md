# PS2-EmotionStream

Play your PC's games on a PlayStation 2. The PC captures its screen and sound
and sends them over the network; the PS2 decodes the video with its MPEG-2
hardware and sends the controllers back.

![The list of PCs on the PS2](docs/images/menu.png)

- Up to 960x544 at 60 pictures a second, with sound
- Finds PCs on the network, and finds out by itself which resolution runs smoothly
- Two controllers, which games see as Xbox 360 controllers, with rumble; or a mouse
- 480i, 576i or 1080i, fitted to 4:3 and 16:9 TVs
- Hosts for Windows and Linux; nothing to install on Windows but a driver for the
  controllers

It works like [Moonlight](https://moonlight-stream.org), but it is a separate
project and **does not talk to Sunshine or GeForce Experience**: those only
send H.264, HEVC and AV1, and the PS2 can only decode MPEG-2 in hardware. This
repository therefore contains both halves: `client/` for the PS2, and for the
PC `host-windows/` (Windows 10 and 11) and `host/` (Linux).

**Status:** tested on a real PlayStation 2, with both Windows 11 and Linux as
the PC. See [docs/TESTING.md](docs/TESTING.md) for what has not been tried yet.

| | |
|---|---|
| ![Pairing](docs/images/pairing.png) | ![Settings](docs/images/settings.png) |
| ![Result of the speed test](docs/images/best-picture.png) | ![Controller test](docs/images/controllers.png) |

These pictures are from an emulator, with made-up names and addresses. The times in the
speed test are those of a real console.

## How fast it is

Measured by the program during three minutes and a half of a game at 960x544, on a real
PlayStation 2 with a Windows 11 PC and version 1.3.11:

| | |
|---|---|
| From the last packet of a picture to the screen | 14.0 ms on average |
| From the controller to the screen, without what the TV adds | 45 ms on average |
| Pictures shown | 12026 of 12034 |
| Packets that had to be sent again | 274 of 226946; no picture was lost |

To get there, the PS2 decodes each row of a picture while the next ones are still
arriving, copies finished rows to the graphics chip meanwhile, and shows the picture as
soon as its upper part is drawn.

## What you need

- A PS2 that can run homebrew, with an Ethernet port (slim) or network adapter
  (fat), connected by cable.
- A PC on the same network, by cable if possible: 64-bit Windows 10 or 11
  (tested on 11), or Linux (tested on Pop!_OS 26.04).

## Set up the PC: Windows

1. Get `PS2-EmotionStream-Host.exe` from the
   [releases](https://github.com/GabrielNeugebauer/PS2-EmotionStream/releases)
   and start it. Nothing needs to be installed. It is not signed, so Windows
   SmartScreen warns about it: "More info", then "Run anyway".
2. Allow it on private networks when Windows Firewall asks.
3. For controllers in games, install the free
   [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases/latest) driver. The
   window has a button for that while the driver is missing. Without it, only
   mouse mode works.

The window shows the PIN field when a PS2 wants to pair, which buttons arrive
from each controller, and a log. "Edit list of games..." opens the file with the
PS2's list; add lines such as `My Game=C:\Games\MyGame\game.exe` under `[apps]`.
If Steam is installed, it is in the list from the start.

Programs that run as administrator ignore mouse mode unless the host runs as
administrator too.

## Set up the PC: Linux

    sudo apt install python3-gi gir1.2-gstreamer-1.0 gstreamer1.0-libav \
        gstreamer1.0-plugins-good gstreamer1.0-pipewire gstreamer1.0-pulseaudio
    ./host/emotionstream-host

On Wayland the desktop asks which screen to share the first time you stream.
If a firewall is on, allow UDP port 48100: `sudo ufw allow 48100/udp`.

## Set up the PS2

Get `emotionstream.elf` from the
[releases](https://github.com/GabrielNeugebauer/PS2-EmotionStream/releases) or
[build it](docs/BUILDING.md), copy it to a USB stick and start it with wLaunchELF or any other launcher. Pick your PC, then type the PIN
from the TV into the host's window (Windows) or terminal (Linux). That is only needed once;
settings are kept on the memory card.

## Controls

| Buttons | Action |
|---|---|
| Select + L1 + R1 + Start | Leave the stream |
| Select + L1 + R1 + Triangle | Adjust the picture to the TV |
| Select + L1 + R1 + Square | Show statistics and check the controllers |
| Select + L1 + R1 + Circle | Switch the D-pad between controller and arrow keys |
| Hold Start for a second | Switch the controller between gamepad and mouse |

In mouse mode the left stick moves, the right stick scrolls, and Cross, Circle
and Square are left, right and middle click. Games see an Xbox 360 controller,
with analog triggers and rumble. Both controller ports work.

**If the D-pad counts twice:** Steam and similar programs turn controllers into
arrow keys, and games may take both. The Windows host notices that, blocks those
arrow keys while streaming, and the TV shows a message. If you would rather have
arrow keys, press Select + L1 + R1 + Circle or choose them under "D-pad" in
Settings. Then the D-pad is not part of the controller any more. The Linux host
cannot block the keys of other programs, but has the same choice.

## Picture

**1080i.** The program sends 1080i to the TV, as OPL can. That needs component
cables or an HDMI adapter that accepts 1080i; composite, S-Video and RF cannot
carry it. The first time, it asks whether you can see the picture and goes back
to the standard signal (480i or 576i) if nobody answers within 15 seconds. You
can change this in Settings. If the picture is ever invisible, hold Triangle and
Cross while the program starts.

1080i is always 60 Hz, also on PAL consoles. The menus and the video are drawn
at 960x540 and enlarged by the console.

**Automatic quality.** Before the first stream the PS2 tries several resolutions
for about half a minute, and then uses the largest one that it can decode
smoothly: one for 60 fps and one for 30 fps. "Frame rate" in Settings switches
between the two. 60 is the most any setting gives, because the TV signal has no
more. Run "Find the best picture" in the list of games again after changing the
network or the signal. Resolution and bit rate can also be set by hand, up to
960x544. With the standard signal, 848x480 is the largest that is chosen
automatically, as the TV does not show more than that.

**Fitting the TV.** During a stream, press Select + L1 + R1 + Triangle. The
D-pad changes the size, R1 or R2 with the D-pad moves the picture, Square
switches between a 16:9 and a 4:3 TV, and Triangle between filling the screen
and keeping the proportions. Cross finishes. This is saved on the memory card
when the stream ends. The TV itself should be set to show the PS2 full screen.

On Linux, games and programs can be added to the PS2's list in
`~/.config/ps2moon/config.json`:

    "apps": [{"name": "Steam", "cmd": "steam steam://open/bigpicture"}]

## Is the controller working?

- "Test controllers" in the PS2's menu shows what the console reads.
- Select + L1 + R1 + Square during a stream shows what the PS2 reads next to
  what the PC says it received.
- On the PC, the Windows window shows the buttons live. On Linux, start
  `emotionstream-host --show-input`.

## Input on Linux

The host creates virtual controllers through `/dev/uinput`. If it reports that
input is off, your user may not open that file. Most desktops allow it; if
yours does not:

    echo 'KERNEL=="uinput", TAG+="uaccess", OPTIONS+="static_node=uinput"' |
        sudo tee /etc/udev/rules.d/60-emotionstream.rules
    sudo udevadm control --reload && sudo udevadm trigger /dev/uinput

## Security

Only paired consoles can start a stream or send input, and every input message
is signed. Video and sound are **not encrypted**, and neither is the key sent
while pairing. Use it on a network you trust, and do not forward the port to
the internet.

## Credits

Developed by [@GabrielNeugebauer](https://github.com/GabrielNeugebauer).

## Licence

MIT, except `client/vendor` (AFL 2.0, from ps2sdk) and the letters in
`client/src/font.c` (SIL OFL 1.1, from Fira Sans). The Windows program
also contains ViGEmClient (MIT) and FFmpeg (LGPL 2.1, see
[`host-windows/COPYING.LGPLv2.1`](host-windows/COPYING.LGPLv2.1)); `docs/BUILDING.md`
tells how to rebuild it with another version of FFmpeg.
