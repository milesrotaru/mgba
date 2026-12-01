#!/usr/bin/env python3
# Copyright (c) 2026 gsf2wav contributors
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

# How much of a ROM is MP2K sound data: song table, sequences, voicegroups and
# samples, with shared data counted once. Meant for full ROMs; on a rip it
# only sees what the ripper kept.
#
#   mp2k_audio_share.py INPUT...
#
# INPUT is anything mp2k_fingerprint.py takes (.gba, .gsf/.minigsf, .gsflib,
# or a folder).
#
# How it works: the song table is taken to be the longest run of 8-byte
# entries that point at plausible song headers (no SoundMain lookup, so it
# also works when the table isn't referenced near the driver). Every track is
# walked to its FINE, following PATT and REPT; bytes below 0x80 are treated
# as arguments, which is how the format's running status works. The voices a
# track selects lead to instruments, keysplit tables, whole drum kits (all
# 128 slots, so a slight overcount) and samples. Finally the ROM is scanned
# for sample headers nothing reached. In Mother 3 those are instruments sitting
# in voicegroups that no track's VOICE selects: unused, or chosen some way
# this walk doesn't see. They're reported separately, not added to the total.
# Audio outside MP2K isn't looked for.
import argparse, struct, sys
from mp2k_fingerprint import load

CATS = ['', 'song table', 'sequences', 'voicegroups', 'samples', 'samples (compressed)']
COMMON_RATES = {3942, 5256, 7884, 10512, 10524, 13379, 15768, 18157, 21024, 26758,
                31536, 36314, 40137, 42048, 8000, 11025, 16000, 22050, 32000, 44100}


class Walker:
    def __init__(self, rom):
        self.rom, self.n = rom, len(rom)
        self.cat = bytearray(self.n)
        self.waves = set()

    def u32(self, o):
        return struct.unpack_from('<I', self.rom, o)[0]

    def rp(self, p):
        return p - 0x08000000 if 0x08000000 <= p < 0x08000000 + self.n else None

    def mark(self, lo, hi, c):
        hi = min(hi, self.n)
        if lo >= hi:
            return
        seg = self.cat[lo:hi]
        # First writer wins, so shared data keeps one category
        self.cat[lo:hi] = bytes(c if b == 0 else b for b in seg) if any(seg) else bytes([c]) * (hi - lo)

    def header_ok(self, o):
        if o is None or o % 4 or o + 8 > self.n:
            return False
        tracks = self.rom[o]
        if tracks > 16 or o + 8 + 4 * tracks > self.n:
            return False
        if tracks and self.rp(self.u32(o + 4)) is None:
            return False
        return all(self.rp(self.u32(o + 8 + 4 * i)) is not None for i in range(tracks))

    def song_table(self):
        best, o = (0, 0), 0
        while o < self.n - 8:
            run = 0
            while o + 8 * run + 8 <= self.n and self.header_ok(self.rp(self.u32(o + 8 * run))):
                run += 1
            if run > best[1]:
                best = (o, run)
            o += 8 * run + 4 if run else 4
        return best

    def track(self, o, voices, seen):
        if o is None or o in seen:
            return
        seen.add(o)
        rom, start = self.rom, o
        while o < self.n:
            c = rom[o]
            o += 1
            if c == 0xB1:                        # FINE
                break
            if c in (0xB2, 0xB3):                # GOTO, PATT: 4-byte pointer
                if o + 4 > self.n:
                    break
                t = self.rp(self.u32(o))
                o += 4
                if c == 0xB3:
                    self.track(t, voices, seen)
                elif o < self.n and rom[o] == 0xB1:
                    o += 1
                    break
                continue
            if c == 0xB5:                        # REPT: count, pointer
                if o + 5 > self.n:
                    break
                self.track(self.rp(self.u32(o + 1)), voices, seen)
                o += 5
                continue
            if c == 0xBD and o < self.n and rom[o] < 0x80:
                voices.add(rom[o])
            while o < self.n and rom[o] < 0x80:
                o += 1
        self.mark(start, o, 2)

    def wave(self, p):
        o = self.rp(p)
        if o is None or o + 16 > self.n:
            return
        typ, size = struct.unpack_from('<H', self.rom, o)[0], self.u32(o + 12)
        if size > 0x400000:
            return
        self.waves.add(o)
        body = (size + 63) // 64 * 33 if typ == 1 else size + 1
        self.mark(o, o + 16 + body, 5 if typ == 1 else 4)

    def inst(self, o, depth=0):
        if o is None or o + 12 > self.n:
            return
        t = self.rom[o]
        self.mark(o, o + 12, 3)
        if t in (0x00, 0x08, 0x10, 0x18, 0x20, 0x28):
            self.wave(self.u32(o + 4))
        elif t & 7 == 3:                         # programmable wave: 16 bytes
            w = self.rp(self.u32(o + 4))
            if w is not None:
                self.mark(w, w + 16, 4)
        elif t == 0x40 and depth == 0:           # keysplit
            sub, km = self.rp(self.u32(o + 4)), self.rp(self.u32(o + 8))
            if sub is not None and km is not None:
                self.mark(km, km + 128, 3)
                for k in set(self.rom[km:km + 128]):
                    self.inst(sub + 12 * k, 1)
        elif t == 0x80 and depth == 0:           # drum kit
            sub = self.rp(self.u32(o + 4))
            if sub is not None:
                for k in range(128):
                    self.inst(sub + 12 * k, 1)

    def orphans(self):
        count = size = 0
        for o in range(0, self.n - 16, 4):
            if o in self.waves or self.cat[o]:
                continue
            t, f, r, loop, s = struct.unpack_from('<HHIII', self.rom, o)
            if (t == 0 and f in (0, 0x4000) and r % 1024 == 0 and r // 1024 in COMMON_RATES
                    and loop <= s and 64 < s < 0x400000 and o + 16 + s <= self.n):
                count += 1
                size += s + 17
        return count, size


def measure(path):
    w = Walker(load(path))
    tab, songs = w.song_table()
    if songs < 2:
        print(f'{path}: no MP2K song table found')
        return
    w.mark(tab, tab + 8 * songs, 1)
    used = 0
    for s in range(songs):
        h = w.rp(w.u32(tab + 8 * s))
        tracks = w.rom[h]
        w.mark(h, h + 8 + 4 * tracks, 2)
        if not tracks:
            continue
        used += 1
        voices, seen = set(), set()
        for i in range(tracks):
            w.track(w.rp(w.u32(h + 8 + 4 * i)), voices, seen)
        vg = w.rp(w.u32(h + 4))
        if vg is not None:
            for v in voices:
                w.inst(vg + 12 * v)
    MiB = 1048576
    print(f'{path}')
    print(f'  song table at {tab + 0x08000000:08X}: {songs} entries, {used} with tracks; '
          f'{len(w.waves)} distinct samples')
    total = 0
    for c in range(1, len(CATS)):
        b = w.cat.count(c)
        total += b
        if b:
            print(f'  {CATS[c]:22s} {b / MiB:7.2f} MiB  {100 * b / w.n:5.1f}%')
    print(f'  {"total":22s} {total / MiB:7.2f} MiB  {100 * total / w.n:5.1f}% of {w.n / MiB:.2f} MiB')
    end = w.n
    while end and w.rom[end - 1] in (0x00, 0xFF):
        end -= 1
    if end < w.n:
        print(f'  ({100 * total / end:.1f}% of the {end / MiB:.2f} MiB before trailing padding)')
    count, size = w.orphans()
    print(f'  sample headers no song reaches: {count}' + (f' ({size / MiB:.2f} MiB, {100 * size / w.n:.1f}%; '
          'not in the total)' if count else ''))


def main():
    p = argparse.ArgumentParser(description='How much of a ROM is MP2K sound data')
    p.add_argument('inputs', nargs='+')
    for path in p.parse_args().inputs:
        measure(path)


if __name__ == '__main__':
    main()
