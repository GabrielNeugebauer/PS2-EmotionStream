# Cross-compiles the Windows host on Linux. See docs/BUILDING.md; "make deps"
# downloads and builds what is needed into .toolchain/.
T = ../.toolchain
MINGW_VERSION = 20261215
FFMPEG_VERSION = 8.1.4
MINGW = $(abspath $(T))/llvm-mingw
FFMPEG = $(abspath $(T))/ffmpeg-win
PREFIX = $(MINGW)/bin/x86_64-w64-mingw32-

EXE = PS2-EmotionStream-Host.exe
OBJS = $(addprefix build/,main.o server.o video.o capture.o audio.o input.o config.o sha256.o ViGEmClient.o app.o)
CFLAGS = -O2 -g0 -std=gnu11 -Wall -Wextra -D_WIN32_WINNT=0x0A00 -Isrc -I../client/src -Ivendor/ViGEmClient/include -I$(FFMPEG)/include -MMD -MP
LIBS = -L$(FFMPEG)/lib -lavcodec -lswscale -lavutil -lws2_32 -liphlpapi -lbcrypt -lole32 -luuid -ld3d11 -ldxgi -ldxguid \
	-lgdi32 -luser32 -lshell32 -ladvapi32 -lcomctl32 -lsetupapi -lwinmm

$(EXE): $(OBJS)
	$(PREFIX)clang++ -municode -mwindows -static -s -o $@ $^ $(LIBS)

build/%.o: src/%.c | build
	$(PREFIX)clang $(CFLAGS) -c $< -o $@
build/%.o: ../client/src/%.c | build
	$(PREFIX)clang $(CFLAGS) -c $< -o $@
build/%.o: vendor/ViGEmClient/%.cpp | build
	$(PREFIX)clang++ -O2 -w -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -Ivendor/ViGEmClient/include -c $< -o $@
build/app.o: ../client/src/version.h src/app.rc src/app.manifest src/app.ico | build
	cd src && $(PREFIX)windres -I../../client/src app.rc ../build/app.o
build:
	mkdir -p build

deps:
	mkdir -p $(T)/ffbuild
	cd $(T) && curl -fL https://github.com/mstorsjo/llvm-mingw/releases/download/$(MINGW_VERSION)/llvm-mingw-$(MINGW_VERSION)-ucrt-ubuntu-22.04-x86_64.tar.xz | tar xJ
	rm -rf $(MINGW) && mv $(T)/llvm-mingw-$(MINGW_VERSION)-ucrt-ubuntu-22.04-x86_64 $(MINGW)
	cd $(T)/ffbuild && curl -fL https://ffmpeg.org/releases/ffmpeg-$(FFMPEG_VERSION).tar.xz | tar xJ
	cd $(T)/ffbuild/ffmpeg-$(FFMPEG_VERSION) && ./configure --prefix=$(FFMPEG) --arch=x86_64 --target-os=mingw32 \
		--enable-cross-compile --cross-prefix=$(PREFIX) --cc=$(PREFIX)clang --disable-everything --disable-autodetect \
		--disable-programs --disable-doc --disable-avformat --disable-avfilter --disable-avdevice --disable-swresample \
		--disable-network --enable-encoder=mpeg2video --enable-static --disable-shared --enable-w32threads --disable-debug
	$(MAKE) -C $(T)/ffbuild/ffmpeg-$(FFMPEG_VERSION) install

clean:
	rm -rf build $(EXE)

.PHONY: deps clean
-include $(wildcard build/*.d)
