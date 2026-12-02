/* Copyright (c) 2026 gsf2wav contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "psgecho.h"

#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/memory.h>

#include <stdlib.h>
#include <string.h>

#define SOUND_INFO_PTR 0x03007FF0
#define ID_NUMBER 0x68736D53
#define CHANNEL_SIZE 0x40
#define TRACK_SIZE 0x50
#define CHANNEL_TRACK 0x2C
#define INFO_CGB_CHANS 0x1C
#define INFO_PLAYER_HEAD 0x24
#define PLAYER_TRACK_COUNT 0x08
#define PLAYER_TRACKS 0x2C
#define PLAYER_ID 0x34
#define PLAYER_NEXT 0x3C

#define MAX_TRACKS 16
#define MAX_NOTES 8192
#define MAX_STEPS 400000
#define MAX_DELAY 96
#define MIN_NOTES 8

static const uint8_t _lengths[49] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
	28, 30, 32, 36, 40, 42, 44, 48, 52, 54, 56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92, 96,
};
static const int _intervals[] = { 0, 12, -12, 24, -24 };

struct EchoNote {
	int32_t tick;
	int16_t key;
	bool psg;
	uint16_t level; // velocity * track volume
};

struct EchoTrack {
	struct EchoNote* notes;
	size_t count;
};

static uint8_t _u8(struct ARMCore* cpu, uint32_t a) {
	return GBAView8(cpu, a);
}

// GBAView32 aligns the address like the hardware does, but pointers inside
// sequence data sit at any byte offset
static uint32_t _u32(struct ARMCore* cpu, uint32_t a) {
	return _u8(cpu, a) | (_u8(cpu, a + 1) << 8) | (_u8(cpu, a + 2) << 16) | ((uint32_t) _u8(cpu, a + 3) << 24);
}

// The driver marks its structures busy (ID + 1) while it runs, and the PSG
// registers are written from inside it
static bool _isId(uint32_t v) {
	return v == ID_NUMBER || v == ID_NUMBER + 1;
}

static bool _inRom(uint32_t a) {
	return a >= 0x08000000 && a < 0x0A000000;
}

// Whether a voice (and key, for drum kits and keysplits) plays on the PSG
static bool _isPsg(struct ARMCore* cpu, uint32_t voicegroup, uint8_t voice, uint8_t key) {
	uint32_t o = voicegroup + 12 * voice;
	uint8_t type = _u8(cpu, o);
	if (type == 0x80) {
		o = _u32(cpu, o + 4) + 12 * (key & 0x7F);
		type = _u8(cpu, o);
	} else if (type == 0x40) {
		uint32_t map = _u32(cpu, o + 8);
		o = _u32(cpu, o + 4) + 12 * _u8(cpu, map + (key & 0x7F));
		type = _u8(cpu, o);
	}
	return (type & 7) != 0;
}

// Plays one track through its first loop, recording each note. Approximate
// on purpose: only what's needed to compare tracks (tick, key, level, voice
// kind).
static void _parseTrack(struct ARMCore* cpu, uint32_t p, uint32_t voicegroup, struct EchoTrack* out) {
	int32_t tick = 0;
	uint8_t voice = 0, vol = 100, vel = 127, key = 60, last = 0;
	int8_t keyShift = 0;
	uint32_t stack[3];
	int depth = 0;
	int loops = 0;
	uint8_t repeat[8] = { 0 };
	uint32_t repeatAt[8] = { 0 };
	int steps;
	for (steps = 0; steps < MAX_STEPS && _inRom(p); ++steps) {
		uint8_t c = _u8(cpu, p);
		uint8_t cmd;
		if (c < 0x80) {
			if (!last) {
				++p;
				continue;
			}
			cmd = last;
		} else {
			cmd = c;
			++p;
			if (cmd >= 0xBD) {
				last = cmd;
			}
		}
		if (cmd <= 0xB0) {
			tick += _lengths[cmd - 0x80];
		} else if (cmd == 0xB1) {
			break;
		} else if (cmd == 0xB2) {
			if (++loops > 1) {
				break;
			}
			p = _u32(cpu, p);
		} else if (cmd == 0xB3) {
			if (depth < 3) {
				stack[depth++] = p + 4;
			}
			p = _u32(cpu, p);
		} else if (cmd == 0xB4) {
			if (depth) {
				p = stack[--depth];
			}
		} else if (cmd == 0xB5) {
			uint8_t n = _u8(cpu, p);
			uint32_t target = _u32(cpu, p + 1);
			int slot = (p >> 2) & 7;
			if (repeatAt[slot] != p) {
				repeatAt[slot] = p;
				repeat[slot] = 0;
			}
			if (repeat[slot] < n && depth < 3) {
				++repeat[slot];
				stack[depth++] = p + 5;
				p = target;
			} else {
				repeat[slot] = 0;
				p += 5;
			}
		} else if (cmd == 0xB9) {
			p += 3;
		} else if (cmd == 0xBC) {
			keyShift = (int8_t) _u8(cpu, p++);
		} else if (cmd == 0xBD) {
			voice = _u8(cpu, p++);
		} else if (cmd == 0xBE) {
			vol = _u8(cpu, p++);
		} else if (cmd >= 0xBA && cmd <= 0xCC) {
			++p;
		} else if (cmd == 0xCD) {
			p += 2;
		} else if (cmd == 0xCE) {
			if (_u8(cpu, p) < 0x80) {
				++p;
			}
		} else {
			if (_u8(cpu, p) < 0x80) {
				key = _u8(cpu, p++);
				if (_u8(cpu, p) < 0x80) {
					vel = _u8(cpu, p++);
					if (_u8(cpu, p) < 0x80) {
						++p;
					}
				}
			}
			if (out->count < MAX_NOTES) {
				struct EchoNote* n = &out->notes[out->count++];
				n->tick = tick;
				n->key = key + keyShift;
				n->psg = _isPsg(cpu, voicegroup, voice, key);
				n->level = vel * vol;
			}
		}
	}
}

static bool _keysMatch(int a, int b) {
	size_t i;
	for (i = 0; i < sizeof(_intervals) / sizeof(*_intervals); ++i) {
		if (a - _intervals[i] == b) {
			return true;
		}
	}
	return false;
}

// For each delay 0..MAX_DELAY, how many of t's PSG notes have a matching note
// in o that many ticks earlier, give or take a tick
static void _delayMatches(const struct EchoTrack* t, const struct EchoTrack* o, unsigned* counts) {
	memset(counts, 0, sizeof(unsigned) * (MAX_DELAY + 1));
	size_t i, j, lo = 0;
	for (i = 0; i < t->count; ++i) {
		const struct EchoNote* n = &t->notes[i];
		if (!n->psg) {
			continue;
		}
		bool hit[MAX_DELAY + 1] = { false };
		while (lo < o->count && o->notes[lo].tick < n->tick - MAX_DELAY - 1) {
			++lo;
		}
		for (j = lo; j < o->count && o->notes[j].tick <= n->tick + 1; ++j) {
			if (!_keysMatch(n->key, o->notes[j].key)) {
				continue;
			}
			int d = n->tick - o->notes[j].tick;
			int k;
			for (k = d - 1; k <= d + 1; ++k) {
				if (k >= 0 && k <= MAX_DELAY) {
					hit[k] = true;
				}
			}
		}
		int k;
		for (k = 0; k <= MAX_DELAY; ++k) {
			counts[k] += hit[k];
		}
	}
}

static int _cmpTick(const void* a, const void* b) {
	const struct EchoNote* x = a;
	const struct EchoNote* y = b;
	return (x->tick > y->tick) - (x->tick < y->tick);
}

static double _meanLevel(const struct EchoTrack* t, bool psgOnly) {
	double sum = 0;
	size_t n = 0, i;
	for (i = 0; i < t->count; ++i) {
		if (!psgOnly || t->notes[i].psg) {
			sum += t->notes[i].level;
			++n;
		}
	}
	return n ? sum / n : 0;
}

uint16_t PSGEchoAnalyse(struct ARMCore* cpu, uint32_t header) {
	if (!_inRom(header)) {
		return 0;
	}
	unsigned trackCount = _u8(cpu, header);
	uint32_t voicegroup = _u32(cpu, header + 4);
	if (trackCount > MAX_TRACKS || !_inRom(voicegroup)) {
		return 0;
	}
	struct EchoTrack tracks[MAX_TRACKS] = { { 0 } };
	size_t psgNotes[MAX_TRACKS] = { 0 };
	unsigned t, o;
	for (t = 0; t < trackCount; ++t) {
		tracks[t].notes = calloc(MAX_NOTES, sizeof(struct EchoNote));
		if (!tracks[t].notes) {
			break;
		}
		_parseTrack(cpu, _u32(cpu, header + 8 + 4 * t), voicegroup, &tracks[t]);
		qsort(tracks[t].notes, tracks[t].count, sizeof(struct EchoNote), _cmpTick);
		size_t i;
		for (i = 0; i < tracks[t].count; ++i) {
			psgNotes[t] += tracks[t].notes[i].psg;
		}
	}

	// First pass: what each PSG track copies, and at which delay
	enum { OWN, LAYER, ECHO } kind[MAX_TRACKS];
	unsigned source[MAX_TRACKS];
	for (t = 0; t < trackCount; ++t) {
		kind[t] = OWN;
		source[t] = t;
		if (!tracks[t].notes || psgNotes[t] < MIN_NOTES) {
			continue;
		}
		unsigned best = 0, bestLayer = 0, bestSource = t, bestLayerSource = t;
		int bestDelay = 0;
		for (o = 0; o < trackCount; ++o) {
			if (o == t || !tracks[o].notes) {
				continue;
			}
			unsigned counts[MAX_DELAY + 1];
			_delayMatches(&tracks[t], &tracks[o], counts);
			int d;
			for (d = 0; d <= MAX_DELAY; ++d) {
				if (counts[d] > best) {
					best = counts[d];
					bestDelay = d;
					bestSource = o;
				}
				if (d <= 1 && counts[d] > bestLayer) {
					bestLayer = counts[d];
					bestLayerSource = o;
				}
			}
		}
		if (bestLayer * 10 >= psgNotes[t] * 6) {
			kind[t] = LAYER;
			source[t] = bestLayerSource;
		} else if (best * 10 >= psgNotes[t] * 6 && bestDelay >= 2) {
			kind[t] = ECHO;
			source[t] = bestSource;
		}
	}

	// Second pass: trace echoes of echoes to the original part, and reject
	// PSG copies that aren't quieter than it
	uint16_t echoes = 0;
	for (t = 0; t < trackCount; ++t) {
		if (kind[t] != ECHO) {
			continue;
		}
		unsigned root = source[t];
		unsigned hops;
		for (hops = 0; hops < MAX_TRACKS && kind[root] == ECHO && root != t; ++hops) {
			root = source[root];
		}
		size_t i;
		bool rootAllPsg = tracks[root].count > 0;
		for (i = 0; i < tracks[root].count; ++i) {
			rootAllPsg = rootAllPsg && tracks[root].notes[i].psg;
		}
		double ratio = _meanLevel(&tracks[t], true) / (_meanLevel(&tracks[root], false) + 1);
		if (root == t || (rootAllPsg && ratio >= 0.9)) {
			continue;
		}
		echoes |= 1u << t;
	}
	for (t = 0; t < trackCount; ++t) {
		free(tracks[t].notes);
	}
	return echoes;
}

void PSGEchoInit(struct PSGEcho* echo, struct ARMCore* cpu) {
	memset(echo, 0, sizeof(*echo));
	echo->cpu = cpu;
}

static uint16_t _songEchoes(struct PSGEcho* echo, uint32_t header) {
	size_t i;
	for (i = 0; i < echo->songCount; ++i) {
		if (echo->songs[i].header == header) {
			return echo->songs[i].echoTracks;
		}
	}
	uint16_t tracks = PSGEchoAnalyse(echo->cpu, header);
	if (echo->songCount == PSG_ECHO_MAX_SONGS) {
		// Forget the oldest; a GSF plays very few songs
		memmove(&echo->songs[0], &echo->songs[1], sizeof(echo->songs[0]) * (PSG_ECHO_MAX_SONGS - 1));
		--echo->songCount;
	}
	echo->songs[echo->songCount].header = header;
	echo->songs[echo->songCount].echoTracks = tracks;
	++echo->songCount;
	if (tracks && echo->report) {
		echo->report(echo->user, header, tracks);
	}
	return tracks;
}

static void _refresh(struct PSGEcho* echo) {
	struct ARMCore* cpu = echo->cpu;
	echo->cgb = 0;
	echo->players = 0;
	uint32_t info = _u32(cpu, SOUND_INFO_PTR);
	if ((info >> 24) != 0x03 || !_isId(_u32(cpu, info))) {
		return;
	}
	uint32_t cgb = _u32(cpu, info + INFO_CGB_CHANS);
	if ((cgb >> 24) != 0x03) {
		return;
	}
	echo->cgb = cgb;
	uint32_t player = _u32(cpu, info + INFO_PLAYER_HEAD);
	while (echo->players < PSG_ECHO_MAX_PLAYERS && (player >> 24) == 0x03 && _isId(_u32(cpu, player + PLAYER_ID))) {
		unsigned p = echo->players++;
		echo->base[p] = _u32(cpu, player + PLAYER_TRACKS);
		echo->count[p] = _u8(cpu, player + PLAYER_TRACK_COUNT);
		echo->echoes[p] = _songEchoes(echo, _u32(cpu, player));
		uint32_t next = _u32(cpu, player + PLAYER_NEXT);
		if (next == player) {
			break;
		}
		player = next;
	}
}

unsigned PSGEchoMutedChannels(struct PSGEcho* echo, uint64_t now) {
	struct ARMCore* cpu = echo->cpu;
	if (now >= echo->refreshAt) {
		_refresh(echo);
		echo->refreshAt = now + PSG_ECHO_REFRESH;
	}
	if (!echo->cgb) {
		return 0;
	}
	unsigned muted = 0;
	unsigned ch, p;
	for (ch = 0; ch < 4; ++ch) {
		uint32_t c = echo->cgb + CHANNEL_SIZE * ch;
		// A released note is unlinked from its track (track pointer 0) but
		// keeps sounding, and a freed channel may still be being silenced, so
		// both keep their last decision until a track claims the channel
		bool owned = false;
		uint32_t track = _u8(cpu, c) ? _u32(cpu, c + CHANNEL_TRACK) : 0;
		for (p = 0; p < echo->players && track; ++p) {
			uint32_t base = echo->base[p];
			if (track < base || track >= base + echo->count[p] * TRACK_SIZE || (track - base) % TRACK_SIZE) {
				continue;
			}
			owned = true;
			unsigned index = (track - base) / TRACK_SIZE;
			if (index < MAX_TRACKS && (echo->echoes[p] & (1u << index))) {
				muted |= 1u << ch;
			}
		}
		if (!owned) {
			muted |= echo->muted & (1u << ch);
		}
	}
	echo->muted = muted;
	return muted;
}
