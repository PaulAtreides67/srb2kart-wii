// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief The game's sounds, mixed into what the music mixer has made

#ifndef __WIISFX_H__
#define __WIISFX_H__

#include <stddef.h>
#include <stdint.h>

// A sound as it is kept, in front of its samples: frames of one or two
// samples each, at the mixer's rate
typedef struct
{
	const int16_t *pcm;
	uint32_t frames;
	uint32_t channels; // 1 or 2
} wiisfx_t;

// Voices there are, numbered from 0
#define WIISFX_VOICES 256

// Loudest volume, as the music mixer's (MIX_MAX_VOLUME)
#define WIISFX_MAXVOLUME 128

// Everything but WiiSfx_Mix is called by the game, WiiSfx_Mix by the
// thread that mixes. Whoever calls WiiSfx_Play, _Set, _Stop, _StopSound or
// _StopAll holds the lock that thread mixes under; _Playing and _Heard only
// look, and may say true for a sound that ends that moment.

/**	\brief	Plays a sound from its start in a voice, instead of what that voice was playing

	\param	voice	which, 0 to WIISFX_VOICES-1
	\param	sound	the sound, which stays where it is until it is stopped or done
	\param	volume	0 to WIISFX_MAXVOLUME
	\param	left	0 to 255, how much of it goes to the left
	\param	right	0 to 255, to the right

	\return	voice, -1 when there is no such voice or no sound
*/
int WiiSfx_Play(int voice, const wiisfx_t *sound, int volume, int left, int right);

/**	\brief	The volume and the sides of what a voice plays
*/
void WiiSfx_Set(int voice, int volume, int left, int right);

void WiiSfx_Stop(int voice);
int WiiSfx_Playing(int voice);

/**	\brief	Is a voice playing that sound?
*/
int WiiSfx_Heard(const wiisfx_t *sound);

/**	\brief	Every voice that plays that sound stops
*/
void WiiSfx_StopSound(const wiisfx_t *sound);

void WiiSfx_StopAll(void);

/**	\brief	Adds what the voices play next to stream

	\param	stream	frames of a left and a right sample, in the machine's byte order
	\param	frames	how many
*/
void WiiSfx_Mix(int16_t *stream, size_t frames);

#endif
