# Building

## PS2 client

Get the toolchain, about 270 MB, from
[ps2dev releases](https://github.com/ps2dev/ps2dev/releases) (built with v2.0.0)
and unpack it into `.toolchain/`:

    mkdir -p .toolchain
    curl -L https://github.com/ps2dev/ps2dev/releases/download/v2.0.0/ps2dev-ubuntu-latest.tar.gz |
        tar xz -C .toolchain

Then:

    source env.sh
    make -C client        # client/emotionstream.elf

If you already have ps2dev, set `PS2DEV` before sourcing `env.sh`.

The IOP modules (network, sound) are built into the ELF, so it is the only file
the console needs.

The fonts are in `client/src/font.c`. `client/tools/make_font.py` makes that file, and
is only needed to change them.

## Windows host

It is cross-compiled on Linux (x86-64):

    make -C host-windows deps     # once; compiler and FFmpeg, into .toolchain/
    make -C host-windows          # host-windows/PS2-EmotionStream-Host.exe

The result is a single file without further dependencies. Only FFmpeg's MPEG-2
encoder and scaler are built in, unmodified. To use another FFmpeg, change
`FFMPEG_VERSION` in the Makefile, or point `FFMPEG` at your own build, and run
`make` again.
