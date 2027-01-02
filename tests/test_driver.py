#!/usr/bin/env python3
"""The client's receive path for Ethernet frames, its checksums, and what it makes of
the controllers' buttons; and which arrow keys the Windows host blocks. Needs gcc."""
import os
import subprocess
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STUBS = {
    "kernel.h": """#pragma once
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int32_t s32;
#define ALIGNED(x) __attribute__((aligned(x)))
#define UNCACHED_SEG(x) ((void *)(x))
#define DMAC_SIF0 5
typedef struct { void *func, *stack; int stack_size; void *gp_reg; int initial_priority; u32 attr, option; } ee_thread_t;
int CreateThread(ee_thread_t *); int StartThread(int, void *); int TerminateThread(int); int DeleteThread(int);
int AddDmacHandler(int, s32 (*)(s32), int); int RemoveDmacHandler(int, int); int EnableDmac(int);
void SleepThread(void); s32 iWakeupThread(s32); int DIntr(void); int EIntr(void);
#define DI DIntr
#define EI EIntr
#define ExitHandler()
""",
    "tamtypes.h": '#include "kernel.h"\n',
    "sifcmd.h": """#pragma once
#include "kernel.h"
typedef struct { void *src, *dest; int size, attr; } SifDmaTransfer_t;
u32 sceSifSetDma(SifDmaTransfer_t *, s32); void isceSifSetDChain(void); void sceSifWriteBackDCache(void *, int);
""",
    "sifrpc.h": """#pragma once
struct t_SifRpcDataQueue { int x; }; struct t_SifRpcServerData { int x; };
void sceSifSetRpcQueue(void *, int); void sceSifRegisterRpc(); void sceSifRpcLoop(void *);
void sceSifRemoveRpc(void *, void *); void sceSifRemoveRpcQueue(void *);
""",
}

CHECKSUM = """
#include "rx.c"
#include <stdio.h>
#include <zlib.h>
uint32_t plat_ticks(void) { return 0; }
int main(void)
{
	static uint8_t from[2000], to[2000] __attribute__((aligned(16)));
	int i, k;
	for (i = 0; i < 40000; i++) {
		uint32_t len = rand() % 1409, skip = rand() % 16, start = rand() % 65521 | (uint32_t)(rand() % 65521) << 16;
		for (k = 0; k < 2000; k++)
			from[k] = i % 3 ? rand() : 255, to[k] = 7;
		if (copy_sum(start, to, from + skip, len) != adler32_z(start, from + skip, len) || memcmp(to, from + skip, len) || to[len] != 7)
			return printf("copy_sum: %u bytes from %u\\n", len, skip), 1;
		if (adler32(start, from + skip, len) != adler32_z(start, from + skip, len))
			return printf("adler32: %u bytes from %u\\n", len, skip), 1;
	}
	puts("checksums agree with zlib");
	return 0;
}
"""


def build_and_run(tmp, source, name, *flags):
    exe = os.path.join(tmp, name)
    subprocess.check_call(["gcc", "-std=gnu11", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover", "-w", *flags, source, "-o", exe, "-lz"])
    subprocess.check_call([exe])


with tempfile.TemporaryDirectory() as tmp:
    for name, text in STUBS.items():
        open(os.path.join(tmp, name), "w").write(text)
    sdk = os.environ.get("PS2SDK", f"{ROOT}/.toolchain/ps2dev/ps2sdk")
    for name in ("netman.h", "netman_rpc.h"):
        open(os.path.join(tmp, name), "w").write(open(f"{sdk}/common/include/{name}").read())
    # what the thread does not reach is left out by the linker
    build_and_run(tmp, f"{ROOT}/tests/testdriver.c", "driver", f"-I{tmp}", f"-I{ROOT}/client/vendor/netman",
                  "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-Wl,--unresolved-symbols=ignore-all")
    source = os.path.join(tmp, "checksum.c")
    open(source, "w").write("#include <stdlib.h>\n#define adler32 zlib_adler32\n#include <zlib.h>\n#undef adler32\n" + CHECKSUM.replace("#include <zlib.h>\n", ""))
    build_and_run(tmp, source, "checksum", f"-I{ROOT}/client/src")
    build_and_run(tmp, f"{ROOT}/tests/teststeady.c", "steady", f"-I{ROOT}/client/src")
    build_and_run(tmp, f"{ROOT}/tests/testarrows.c", "arrows", f"-I{ROOT}/host-windows/src")
    build_and_run(tmp, f"{ROOT}/tests/testnack.c", "nack", f"-I{ROOT}/client/src")
    build_and_run(tmp, f"{ROOT}/tests/testearly.c", "early", f"-I{ROOT}/client/src")
print("OK")
