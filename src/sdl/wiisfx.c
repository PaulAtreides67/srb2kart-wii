// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief The game's sounds, mixed into what the music mixer has made
///
/// The music mixer (SDL_mixer) only plays a sound that is kept as what it
/// puts out: two samples a frame, 128 KB a second here. In 547 of the
/// game's 673 sounds the two are the same all the way through, half of
/// that memory a copy of the other half, and the sounds that stay from one
/// level to the next had outgrown the 12 MB kept for them. So the sounds
/// are mixed here instead, each kept with one sample a frame or two, and
/// the music mixer is left the music. This runs where it called its own
/// voices, at the end of each buffer (Mix_SetPostMix).
///
/// A voice plays a sound with a volume and how much of it goes to each
/// side, as the music mixer did with Mix_Volume and Mix_SetPanning: each
/// sample times volume/128 and side/255. Unlike there, the voices are added
/// up first and what is too loud is cut once, at the end.
/// Nothing in here knows about the game or the console.

#include <string.h>
#include "wiisfx.h"

typedef struct
{
	const wiisfx_t *volatile sound; // NULL when it plays nothing
	uint32_t pos; // frames of it played
	int32_t left, right; // 65536: the whole of the sample
} voice_t;

static voice_t voices[WIISFX_VOICES];

// The voices are added up in here a piece of the buffer at a time
#define MIXPIECE 512

static int32_t mixsum[MIXPIECE*2];

static int32_t WiiSfx_Gain(int volume, int side)
{
	if (volume < 0)
		volume = 0;
	else if (volume > WIISFX_MAXVOLUME)
		volume = WIISFX_MAXVOLUME;
	if (side < 0)
		side = 0;
	else if (side > 255)
		side = 255;
	return (int32_t)(((uint32_t)volume*(uint32_t)side*65536u)/(WIISFX_MAXVOLUME*255u));
}

int WiiSfx_Play(int voice, const wiisfx_t *sound, int volume, int left, int right)
{
	voice_t *v;

	if (voice < 0 || voice >= WIISFX_VOICES || !sound || !sound->pcm || !sound->frames
		|| (sound->channels != 1 && sound->channels != 2))
		return -1;

	v = &voices[voice];
	v->pos = 0;
	v->left = WiiSfx_Gain(volume, left);
	v->right = WiiSfx_Gain(volume, right);
	v->sound = sound;
	return voice;
}

void WiiSfx_Set(int voice, int volume, int left, int right)
{
	if (voice < 0 || voice >= WIISFX_VOICES)
		return;
	voices[voice].left = WiiSfx_Gain(volume, left);
	voices[voice].right = WiiSfx_Gain(volume, right);
}

void WiiSfx_Stop(int voice)
{
	if (voice >= 0 && voice < WIISFX_VOICES)
		voices[voice].sound = NULL;
}

int WiiSfx_Playing(int voice)
{
	return voice >= 0 && voice < WIISFX_VOICES && voices[voice].sound != NULL;
}

int WiiSfx_Heard(const wiisfx_t *sound)
{
	int i;

	if (!sound)
		return 0;
	for (i = 0; i < WIISFX_VOICES; i++)
		if (voices[i].sound == sound)
			return 1;
	return 0;
}

void WiiSfx_StopSound(const wiisfx_t *sound)
{
	int i;

	if (!sound)
		return;
	for (i = 0; i < WIISFX_VOICES; i++)
		if (voices[i].sound == sound)
			voices[i].sound = NULL;
}

void WiiSfx_StopAll(void)
{
	int i;

	for (i = 0; i < WIISFX_VOICES; i++)
		voices[i].sound = NULL;
}

// Adds n frames of what a voice plays next to mixsum, as far as it goes.
// Each sample is rounded to the nearest: cut down, a few dozen voices came
// out a dozen steps low together.
static void WiiSfx_Voice(voice_t *v, const wiisfx_t *s, size_t n)
{
	const size_t rest = s->frames - v->pos;
	const int32_t gl = v->left, gr = v->right;
	size_t i;

	if (n > rest)
		n = rest;

	if (gl || gr)
	{
		int32_t *sum = mixsum;

		if (s->channels == 1)
		{
			const int16_t *p = s->pcm + v->pos;

			for (i = 0; i < n; i++, sum += 2)
			{
				const int32_t x = p[i];

				sum[0] += (x*gl + 32768) >> 16;
				sum[1] += (x*gr + 32768) >> 16;
			}
		}
		else
		{
			const int16_t *p = s->pcm + (size_t)v->pos*2;

			for (i = 0; i < n; i++, p += 2, sum += 2)
			{
				sum[0] += ((int32_t)p[0]*gl + 32768) >> 16;
				sum[1] += ((int32_t)p[1]*gr + 32768) >> 16;
			}
		}
	}

	v->pos += (uint32_t)n;
	if (v->pos >= s->frames)
		v->sound = NULL;
}

void WiiSfx_Mix(int16_t *stream, size_t frames)
{
	while (frames)
	{
		const size_t n = frames < MIXPIECE ? frames : MIXPIECE;
		int any = 0, i;

		for (i = 0; i < WIISFX_VOICES; i++)
		{
			const wiisfx_t *s = voices[i].sound;

			if (!s)
				continue;
			if (!any)
			{
				memset(mixsum, 0, n*2*sizeof (mixsum[0]));
				any = 1;
			}
			WiiSfx_Voice(&voices[i], s, n);
		}

		if (any)
		{
			size_t j;

			for (j = 0; j < n*2; j++)
			{
				const int32_t y = stream[j] + mixsum[j];

				stream[j] = (int16_t)(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
			}
		}

		stream += n*2;
		frames -= n;
	}
}
