# Testing

| Test | What it covers | How to run |
|---|---|---|
| `tests/test_stream.py` | Host and the client's network code: pairing, frame rate, sound, recovery from 1, 5 and 40 % packet loss | `python3 tests/test_stream.py` (needs gcc) |
| `tests/test_input.py` | Virtual controller and rumble, through the kernel | `python3 tests/test_input.py` |
| `tests/test_version.py` | That all programs say the same version | `python3 tests/test_version.py` |
| `tests/test_driver.py` | Parts of the client on their own: taking packets from the network adapter, checksums, when packets are asked for again, pictures that are decoded while they arrive, the D-pad | `python3 tests/test_driver.py` (needs gcc) |
| `mctest.elf` | Motion compensation on the PS2, against a simple version of it, and how many cycles it takes | `make -C client mctest.elf` |
| `selftest.elf` | IPU decoding and display on the PS2 | `make -C client selftest.elf CLIP=clip.bin` |
| `replay.elf` | The whole application against two fake PCs inside the ELF, which take turns for ever: pairing, speed test, streaming, changing the PC, and one that only gets its sound across. The menu titles show how many packets were left unread at worst; over 64 would freeze a real console | `make -C client replay.elf CLIP=pack.bin` |

`tests/make_clip.py video.m2v clip.bin` makes the clip. The video must be
MPEG-2, 640x448 or smaller, with sides divisible by 16 and no B-frames:

    ffmpeg -i in.mp4 -vf scale=640:448 -t 2 -pix_fmt yuv420p -c:v mpeg2video -bf 0 -b:v 6M video.m2v

`tests/make_pack.py pack.bin` makes the clips for `replay.elf` (needs ffmpeg).

All three ELFs run in [Play!](https://purei.org), which needs no BIOS:
`Play --elf client/replay.elf`. Its colour conversion is simplified, so black
looks dark grey there.

## On real hardware

A PlayStation 2 on a flat TV, in 480i over composite video, has been used with:

- Windows 11: pairing, games at up to 960x544 and 60 pictures a second, the
  speed test that chooses the resolution, mouse mode, and the controller in
  games, also with Steam running.
- Linux (Pop!_OS 26.04): streaming.

## Windows host

Also checked by hand in a virtual machine with Windows Server 2022, with
`tests/testclient.c` as the console: pairing key, video at 640x448 and 1280x720,
5 % packet loss, screen capture through Desktop Duplication, sound, and that
ViGEmBus creates the virtual controller. `PS2-EmotionStream-Host.exe --headless`
runs without a window, with the log on standard output and PINs from standard
input; `--source test` replaces the screen with a test picture.

## Not tested yet

- Windows 10.
- The menus of version 1.4.0 on a real console; they ran in the emulator.
- On Windows: rumble, the GDI fallback, starting games from the
  PS2, and changes of resolution during a stream.
- The picture adjustment on a real console.
- 1080i output on a real console. It ran in the emulator, which says nothing
  about speed and only shows the upper half of a 1080i picture drawn this way.
- Sound latency.
