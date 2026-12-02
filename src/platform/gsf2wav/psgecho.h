/* Copyright (c) 2026 gsf2wav contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GSF2WAV_PSGECHO_H
#define GSF2WAV_PSGECHO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Finds MP2K tracks that only echo another track on the PSG (a delayed,
// quieter copy used as fake reverb) and tells the capture which PSG channels
// they own, so they can be left out of the mix.
//
// Detection reads the song's sequence data, not the audio. A track counts as
// an echo when at least 60% of its PSG notes repeat another track's notes
// (same key, or an octave or two away) a fixed 2 to 96 ticks later, within a
// tick. Copies within a tick are layers, which add to the part they double,
// and are kept. When the copied part is itself PSG, the volumes are
// comparable and the copy must be quieter, otherwise it's a canon or a
// doubled line. Echoes of echoes are traced back to the original part.

struct ARMCore;

#define PSG_ECHO_MAX_SONGS 16
#define PSG_ECHO_MAX_PLAYERS 16 // Mother 3 links 10
#define PSG_ECHO_REFRESH 65536 // cycles, about 4 ms

struct PSGEchoSong {
	uint32_t header;
	uint16_t echoTracks; // bit n: track n is an echo
};

struct PSGEcho {
	struct ARMCore* cpu;
	struct PSGEchoSong songs[PSG_ECHO_MAX_SONGS];
	size_t songCount;
	// The driver's players, re-read every PSG_ECHO_REFRESH cycles (they only
	// change when a song starts); the CGB channels are read on every call
	uint64_t refreshAt;
	uint32_t cgb;
	unsigned players;
	uint32_t base[PSG_ECHO_MAX_PLAYERS];
	unsigned count[PSG_ECHO_MAX_PLAYERS];
	uint16_t echoes[PSG_ECHO_MAX_PLAYERS];
	// A channel stays muted until a non-echo track claims it: released notes
	// are unlinked from their track while they still sound
	unsigned muted;
	// Called once per newly analysed song that has echoes
	void (*report)(void* user, uint32_t header, uint16_t echoTracks);
	void* user;
};

void PSGEchoInit(struct PSGEcho* echo, struct ARMCore* cpu);

// Analyses one song (by its header address) and returns its echo tracks
uint16_t PSGEchoAnalyse(struct ARMCore* cpu, uint32_t header);

// Bit n set: PSG channel n+1 is currently playing an echo track's note.
// now: the emulator's global cycle count.
unsigned PSGEchoMutedChannels(struct PSGEcho* echo, uint64_t now);

#endif
