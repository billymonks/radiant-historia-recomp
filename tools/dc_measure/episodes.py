"""Reads an RH_EPISODES file: instructions a frame by what woke each CPU and what it touched."""
import collections
import sys

IRQ = {0: 'vblank', 1: 'hblank', 2: 'vcount', 3: 'timer0', 4: 'timer1', 5: 'timer2', 6: 'timer3', 7: 'rtc',
       8: 'dma0', 9: 'dma1', 10: 'dma2', 11: 'dma3', 12: 'keypad', 16: 'ipc sync', 17: 'fifo empty',
       18: 'fifo recv', 19: 'card', 21: 'gxfifo', 22: 'lid', 23: 'spi', 24: 'wifi'}
DEV = {1: 'sound regs', 2: 'SPI', 4: 'RTC', 8: 'IPC fifo', 0x20: 'GX', 0x40: 'card', 0x80: 'DMA', 0x100: 'wifi'}


def bits(v, table):
    return '+'.join(table.get(b, 'bit%d' % b) for b in range(32) if v >> b & 1) or '-'


def devs(v):
    return '+'.join(n for b, n in DEV.items() if v & b) or '-'


rows = []
for line in open(sys.argv[1]):
    p = line.split()
    if p[0] == 'frames':
        frames = int(p[1])
    else:
        rows.append((int(p[1]), int(p[2]), int(p[3], 16), int(p[4], 16), int(p[5]), int(p[6])))
F = float(frames)
for cpu in (1, 0):
    tot = sum(r[5] for r in rows if r[0] == cpu)
    print('\narm%d: %.0f instructions a frame over %d frames' % (7 if cpu else 9, tot / F, frames))
    for par in (0, 1):
        sub = [r for r in rows if r[0] == cpu and r[1] == par]
        st = sum(r[5] for r in sub)
        print('  %s frames: %.0f instructions a frame of that kind' % ('even' if par == 0 else 'odd', st / (F / 2)))
        agg = collections.defaultdict(lambda: [0, 0])
        for _, _, cause, dev, n, ins in sub:
            k = (bits(cause, IRQ), devs(dev))
            agg[k][0] += n
            agg[k][1] += ins
        for (c, d), (n, ins) in sorted(agg.items(), key=lambda kv: -kv[1][1])[:12]:
            print('    %8.0f  %5.1f%%  %5.2f episodes  %6.0f each  woken by %-22s touched %s' % (
                ins / (F / 2), 100.0 * ins / st, n / (F / 2), ins / n, c, d))
