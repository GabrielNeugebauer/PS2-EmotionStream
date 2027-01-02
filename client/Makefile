# Builds with ps2dev (https://github.com/ps2dev/ps2dev). See docs/BUILDING.md.
ifeq ($(PS2SDK),)
$(error PS2SDK is not set. Run "source ../env.sh" first, or see docs/BUILDING.md)
endif

EE_BIN = emotionstream.elf
IRX = ps2dev9 netman smap freesd audsrv
OBJ = main ui font save net session rx sha256 audio pad video

EE_OBJS = $(OBJ:%=build/%.o) $(IRX:%=build/%_irx.o) build/rpc_server.o $(MPEG_OBJS)
MPEG_OBJS = build/libmpeg.o build/libmpeg_mc.o
TEST_OBJS = build/selftest.o build/clip.o build/video.o build/ui.o build/font.o build/rx.o $(MPEG_OBJS)

EE_CFLAGS = -std=gnu11 -Wextra -Ivendor/libmpeg -Isrc -MMD -MP
EE_LIBS = -lm -laudsrv -lpad -lmc -lnetman -lps2ip -lpatches -ldraw -lgraph -ldma -lpacket

all: $(EE_BIN)
	$(EE_STRIP) $(EE_BIN)

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.eeglobal

build/%.o: src/%.c
	$(DIR_GUARD)
	$(EE_C_COMPILE) -c $< -o $@

build/%.o: vendor/libmpeg/%.c
	$(DIR_GUARD)
	$(EE_C_COMPILE) -w -c $< -o $@

build/%.o: vendor/netman/%.c
	$(DIR_GUARD)
	$(EE_C_COMPILE) -c $< -o $@

build/%.o: vendor/libmpeg/%.S
	$(DIR_GUARD)
	$(EE_CC) -c $< -o $@

build/%.o: tests/%.c
	$(DIR_GUARD)
	$(EE_C_COMPILE) -c $< -o $@

build/%_irx.c: $(PS2SDK)/iop/irx/%.irx
	$(DIR_GUARD)
	$(PS2SDK)/bin/bin2c $< $@ $*_irx

build/%_irx.o: build/%_irx.c
	$(EE_C_COMPILE) -c $< -o $@

# Decoder self-test: make selftest.elf CLIP=clip.bin (made by tests/make_clip.py)
build/clip.c: $(CLIP)
	$(DIR_GUARD)
	$(PS2SDK)/bin/bin2c $< $@ clip

build/clip.o: build/clip.c
	$(EE_C_COMPILE) -c $< -o $@

# Compares the motion compensation with a simple version of it
mctest.elf: build/mctest.o build/libmpeg_mc.o
	$(EE_CC) -T$(EE_LINKFILE) -O2 -o $@ $^ $(EE_LDFLAGS) -ldebug

selftest.elf: $(TEST_OBJS)
	$(EE_CC) -T$(EE_LINKFILE) -O2 -o $@ $^ -Wl,--wrap=MPEG_DecodeAccessUnit $(EE_LDFLAGS) $(EE_LIBS)

# The whole application with two fake hosts inside, for emulators without network:
# make replay.elf CLIP=pack.bin (made by tests/make_pack.py)
WRAP = recvfrom sendto select net_init net_configure net_link_up net_address net_mac session_socket bind getsockname pad_pressed pad_read ui_menu \
	MPEG_DecodeAccessUnit

replay.elf: $(EE_OBJS) build/replay.o build/clip.o
	$(EE_CC) -T$(EE_LINKFILE) -O2 -o $@ $^ $(WRAP:%=-Wl,--wrap=%) $(EE_LDFLAGS) $(EE_LIBS)

clean:
	rm -rf build $(EE_BIN) selftest.elf mctest.elf replay.elf

.PHONY: all clean
.PRECIOUS: build/%_irx.c
-include $(wildcard build/*.d)
