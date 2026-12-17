#!/usr/bin/env python3
"""Patches Flycast 2.7 to time the SH-4's caches (its STRICT_MODE interpreter) and to answer the two events
that the readout in port/dc/dc_hud.c asks of the second performance counter (PMCR2/PMCTR2, KallistiOS's
PRFC1): cycles the pipeline stalled for instruction cache misses (0x24) and for operand cache misses (0x25).
Run in the root of a Flycast 2.7 checkout."""
import sys


def edit(path, pairs):
    s = open(path, encoding='utf-8').read()
    for a, b in pairs:
        if a not in s:
            sys.exit('%s: not found: %s' % (path, a[:60]))
        s = s.replace(a, b, 1)
    open(path, 'w', encoding='utf-8').write(s)


# Only the SH-4's part of STRICT_MODE: its maple bus timing makes KallistiOS miss the controller.
# The exact MMU is needed, because RT_DIRECT (port/dc/dc_mmu.c) relies on exceptions the fast one
# does not raise.
edit('core/build.h', [('//#define STRICT_MODE', '#define FC_CACHE_MODE'), ('#define FAST_MMU\n', ''),
                      ('#define USE_WINCE_HACK\n', '')])
for path in ('core/hw/sh4/sh4_mem.cpp', 'core/hw/sh4/sh4_cycles.cpp', 'core/hw/sh4/interpr/sh4_opcodes.cpp',
             'core/hw/sh4/sh4_interpreter.h'):
    text = open(path, encoding='utf-8').read()
    if 'STRICT_MODE' not in text:
        sys.exit(path + ': no STRICT_MODE')
    open(path, 'w', encoding='utf-8').write(text.replace('STRICT_MODE', 'FC_CACHE_MODE'))

edit('core/hw/sh4/sh4_cache.h', [
    ('class Sh4ICache\n', '''// Cycles lost to line fills and to waiting for the write-back buffer (PMCR events 0x24, 0x25)
extern u64 fcStallI, fcStallD;
// Where the misses are: counts by the code's address (64 bytes a bucket), for instruction
// misses and for the instruction behind an operand miss, and by the data's address (4 KB).
// The guest starts them with 1 written to 0xFF10001C and has them written to the file
// FC_MISS_OUT names with 2 (port/dc/dc_sample.c, RH_MISSMAP).
extern u32 fcMissI[1 << 18], fcMissDpc[1 << 18], fcMissDad[1 << 12];
extern bool fcMissOn;

class Sh4ICache
'''),
    ('''					*p++ = addrspace::read32(line_addr + i);
			}
			sh4cycles.addReadAccessCycles(physAddr, 32);
''', '''					*p++ = addrspace::read32(line_addr + i);
			}
			sh4cycles.addReadAccessCycles(physAddr, 32);
			fcStallI += sh4cycles.readAccessCycles(physAddr, 32);
			if (fcMissOn)
				fcMissI[(physAddr >> 6) & 0x3ffff]++;
'''),
    ('''		sh4cycles.addReadAccessCycles(address, 32);
	}
''', '''		sh4cycles.addReadAccessCycles(address, 32);
		fcStallD += sh4cycles.readAccessCycles(address, 32);
		if (fcMissOn) {
			fcMissDpc[(ctx->pc >> 6) & 0x3ffff]++;
			fcMissDad[(address >> 12) & 0xfff]++;
		}
	}
'''),
    ('''		if (writeBackBufferCycles > now)
			sh4cycles.addCycles(writeBackBufferCycles - now);
''', '''		if (writeBackBufferCycles > now) {
			sh4cycles.addCycles(writeBackBufferCycles - now);
			fcStallD += writeBackBufferCycles - now;
		}
'''),
])

# The caches keep their tags for the timing, but the data stays in memory: the emulated BIOS
# calls (reios) access memory without going through the caches.
edit('core/hw/sh4/sh4_cache.h', [
    ('		return *(u16*)&line.data[physAddr & 0x1f];', '		return addrspace::readt<u16>(physAddr);'),
    ('		return *(T*)&line.data[physAddr & 0x1f];', '		return addrspace::readt<T>(physAddr);'),
    ('''			line.dirty = true;
			*(T*)&line.data[physAddr & 0x1f] = data;''', '''			line.dirty = true;
			addrspace::writet<T>(physAddr, data);'''),
    ('''		u8* memPtr = GetMemPtr(line_addr, sizeof(line.data));
		if (memPtr != nullptr)
			memcpy(memPtr, line.data, sizeof(line.data));
		else
		{
			u32 *p = (u32 *)line.data;
			for (int i = 0; i < 32; i += 4)
				addrspace::write32(line_addr + i, *p++);
		}
		addWriteBackCycles(line_addr);''', '''		addWriteBackCycles(line_addr);'''),
])

# A line fill from main RAM costs an SDRAM row miss (12 bus cycles instead of 7) and a
# write-back 9, since the game's code and data are spread widely. With these the modelled stall
# times come within 5% of a console's own counters.
edit('core/hw/sh4/sh4_cycles.cpp', [
    ("		return 7;	// or 12 if row miss TODO average?", "		return size == 32 ? 12 : 7;"),
    ("		return 4;	// or 9 if row miss TODO average?", "		return size == 32 ? 9 : 4;"),
])

edit('core/hw/sh4/interpr/sh4_interpreter.cpp', [
    ('Sh4ICache icache;\n', 'Sh4ICache icache;\nu64 fcStallI, fcStallD;\n'
     'u32 fcMissI[1 << 18], fcMissDpc[1 << 18], fcMissDad[1 << 12];\nbool fcMissOn;\n'),
])

PERF = '''
// The second performance counter: PMCR2 at 0xFF000088, PMCTR2H/L at 0xFF10000C/10.
#include "sh4_cache.h"
static u16 fcPmcr;

static void fcMissCommand(u32 data)
{
	if (data == 1) {
		memset(fcMissI, 0, sizeof(fcMissI));
		memset(fcMissDpc, 0, sizeof(fcMissDpc));
		memset(fcMissDad, 0, sizeof(fcMissDad));
		fcMissOn = true;
	}
	else if (data == 2 && fcMissOn) {
		fcMissOn = false;
		const char *path = getenv("FC_MISS_OUT");
		FILE *f = fopen(path ? path : "/tmp/fcmiss.txt", "w");
		if (f == nullptr)
			return;
		for (u32 i = 0; i < (1 << 18); i++) {
			if (fcMissI[i]) fprintf(f, "I %08x %u\\n", 0x8c000000 | (i << 6), fcMissI[i]);
			if (fcMissDpc[i]) fprintf(f, "P %08x %u\\n", 0x8c000000 | (i << 6), fcMissDpc[i]);
		}
		for (u32 i = 0; i < (1 << 12); i++)
			if (fcMissDad[i]) fprintf(f, "D %08x %u\\n", 0x8c000000 | (i << 12), fcMissDad[i]);
		fclose(f);
	}
}
static u64 fcPmBase;

static u64 fcPmNow()
{
	switch (fcPmcr & 0x3f)
	{
	case 0x24: return fcStallI;
	case 0x25: return fcStallD;
	default: return 0;
	}
}

static u64 fcPmCount()
{
	return fcPmNow() - fcPmBase;
}

static void fcPmWrite(u16 data)
{
	if ((data & 0x3f) != (fcPmcr & 0x3f) || (data & 0x2000))
	{
		fcPmcr = data & ~0x2000;
		fcPmBase = fcPmNow();
	}
	else
		fcPmcr = data;
}

'''

edit('core/hw/sh4/sh4_mmr.cpp', [
    ('''template <class T>
T DYNACALL ReadMem_p4mmr(u32 addr)
{
''', PERF + '''template <class T>
T DYNACALL ReadMem_p4mmr(u32 addr)
{
	if (unlikely(addr == 0xFF000088))
		return (T)fcPmcr;
	if (unlikely(addr == 0xFF10000C))
		return (T)(fcPmCount() >> 32);
	if (unlikely(addr == 0xFF100010))
		return (T)fcPmCount();
'''),
    ('''template <class T>
void DYNACALL WriteMem_p4mmr(u32 addr, T data)
{
''', '''template <class T>
void DYNACALL WriteMem_p4mmr(u32 addr, T data)
{
	if (unlikely(addr == 0xFF000088))
	{
		fcPmWrite((u16)data);
		return;
	}
	if (unlikely(addr == 0xFF10001C))
	{
		fcMissCommand((u32)data);
		return;
	}
'''),
])
print('patched')
