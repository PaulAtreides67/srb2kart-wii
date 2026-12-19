// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// Copyright (C) 2014-2018 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief SDL Mixer interface for sound

#include "../doomdef.h"

#if defined(HAVE_SDL) && defined(HAVE_MIXER) && SOUND==SOUND_MIXER

#include "../sounds.h"
#include "../s_sound.h"
#include "../i_sound.h"
#include "../w_wad.h"
#include "../z_zone.h"
#include "../byteptr.h"
#ifdef _WII
#include "../i_system.h" // for the log of late buffers
#include "../p_local.h" // leveltime
#include "../p_setup.h" // P_LoadAheadStep
#include "wiipool.h"
#include "wiisfx.h"
#endif

#ifdef _MSC_VER
#pragma warning(disable : 4214 4244)
#endif
#include "SDL.h"
#ifdef _MSC_VER
#pragma warning(default : 4214 4244)
#endif

#include "SDL_mixer.h"

/* This is the version number macro for the current SDL_mixer version: */
#ifndef SDL_MIXER_COMPILEDVERSION
#define SDL_MIXER_COMPILEDVERSION \
	SDL_VERSIONNUM(MIX_MAJOR_VERSION, MIX_MINOR_VERSION, MIX_PATCHLEVEL)
#endif

/* This macro will evaluate to true if compiled with SDL_mixer at least X.Y.Z */
#ifndef SDL_MIXER_VERSION_ATLEAST
#define SDL_MIXER_VERSION_ATLEAST(X, Y, Z) \
	(SDL_MIXER_COMPILEDVERSION >= SDL_VERSIONNUM(X, Y, Z))
#endif

// thanks alam for making the buildbots happy!
#if SDL_MIXER_VERSION_ATLEAST(2,0,2)
#define MUS_MP3_MAD MUS_MP3_MAD_UNUSED
#define MUS_MODPLUG MUS_MODPLUG_UNUSED
#endif

#ifdef HAVE_LIBGME
#include "gme/gme.h"
#define GME_TREBLE 5.0f
#define GME_BASS 1.0f

#ifdef HAVE_ZLIB
#ifndef _MSC_VER
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE
#endif
#endif

#ifndef _LFS64_LARGEFILE
#define _LFS64_LARGEFILE
#endif

#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 0
#endif

#include "zlib.h"
#endif // HAVE_ZLIB
#endif // HAVE_LIBGME

UINT8 sound_started = false;

static Mix_Music *music;
static UINT8 music_volume, sfx_volume, internal_volume;
// rate the mixer actually runs at, the device may not give us what we ask for
#ifdef _WII
#define MIXRATE_WANTED 32000 // less to mix and to keep in memory
#else
#define MIXRATE_WANTED 44100
#endif
static int mixrate = MIXRATE_WANTED;

#if defined (_WII) && defined (GEKKO)
void *__wrap_SDL_LoadFile_RW(SDL_RWops *src, size_t *datasize, int freesrc);

/**	\brief	SDL_LoadFile_RW as it should be (the makefile has the linker
	send the mixer's calls here, -Wl,--wrap)

	SDL 2.28.5's (the Wii's, read in the shipped binary) does not look at
	what its first SDL_malloc returned, and reads into it all the same: the
	fifty-sixth build crashed there, writing MAP36's music (a tracker
	module, the mixer's module player loads it with this) to address 4.
	It also grows the block by 1 KB near the end whatever the stream's size,
	which can move all of it once more. This is SDL 2.30's: NULL when there
	is no memory, and one block for a stream that knows its size.
*/
void *__wrap_SDL_LoadFile_RW(SDL_RWops *src, size_t *datasize, int freesrc)
{
	const Sint64 chunk = 1024;
	Sint64 size;
	size_t got, total = 0;
	char *data = NULL, *grown;
	SDL_bool inchunks = SDL_FALSE;

	if (!src)
	{
		SDL_InvalidParamError("src");
		return NULL;
	}

	size = SDL_RWsize(src);
	if (size < 0)
	{
		size = chunk;
		inchunks = SDL_TRUE;
	}
	if ((Uint64)size >= SDL_SIZE_MAX)
	{
		SDL_OutOfMemory();
		goto done;
	}
	data = SDL_malloc((size_t)(size + 1));
	if (!data)
	{
		SDL_OutOfMemory();
		goto done;
	}

	for (;;)
	{
		if (inchunks && (Sint64)total + chunk > size)
		{
			size = (Sint64)total + chunk;
			if ((Uint64)size >= SDL_SIZE_MAX
				|| (grown = SDL_realloc(data, (size_t)(size + 1))) == NULL)
			{
				SDL_free(data);
				data = NULL;
				SDL_OutOfMemory();
				goto done;
			}
			data = grown;
		}
		if ((Sint64)total >= size)
			break;
		got = SDL_RWread(src, data + total, 1, (size_t)(size - (Sint64)total));
		if (got == 0)
			break;
		total += got;
	}

	if (datasize)
		*datasize = total;
	data[total] = '\0';

done:
	if (freesrc && src)
		SDL_RWclose(src);
	return data;
}
#endif

static float loop_point;
static float song_length; // length in seconds
static boolean songpaused;
static UINT32 music_bytes;
static boolean is_looping;

// fading
static boolean is_fading;
static UINT8 fading_source;
static UINT8 fading_target;
static UINT32 fading_timer;
static UINT32 fading_duration;
static INT32 fading_id;
static void (*fading_callback)(void);
static boolean fading_do_callback;

#ifdef HAVE_LIBGME
static Music_Emu *gme;
static INT32 current_track;
#endif

static void var_cleanup(void)
{
	loop_point = song_length =\
	 music_bytes = fading_source = fading_target =\
	 fading_timer = fading_duration = 0;

	songpaused = is_looping =\
	 is_fading = false;

	fading_callback = NULL;
	fading_do_callback = false;

	internal_volume = 100;
}

#if defined (HAVE_LIBGME) && defined (HAVE_ZLIB)
static const char* get_zlib_error(int zErr)
{
	switch (zErr)
	{
		case Z_ERRNO:
			return "Z_ERRNO";
		case Z_STREAM_ERROR:
			return "Z_STREAM_ERROR";
		case Z_DATA_ERROR:
			return "Z_DATA_ERROR";
		case Z_MEM_ERROR:
			return "Z_MEM_ERROR";
		case Z_BUF_ERROR:
			return "Z_BUF_ERROR";
		case Z_VERSION_ERROR:
			return "Z_VERSION_ERROR";
		default:
			return "unknown error";
	}
}
#endif

#ifdef _WII
static void I_WiiPostMix(void *udata, Uint8 *stream, int len);

// The priority of the thread that mixes, as it was and as it is since the
// thread put itself ahead of the game (I_WiiThreadAhead); -1 until then.
static INT32 mixprio_was = -1, mixprio = -1;

// The mixer puts out frames of two 16-bit samples, which is all wiisfx.c
// mixes into
static boolean mixs16 = false;
#endif

/// ------------------------
/// Audio System
/// ------------------------

void I_StartupSound(void)
{
	I_Assert(!sound_started);

#ifdef _WIN32
	// Force DirectSound instead of WASAPI
	// SDL 2.0.6+ defaults to the latter and it screws up our sound effects
	SDL_setenv("SDL_AUDIODRIVER", "directsound", 1);
#endif

	// EE inits audio first so we're following along.
	if (SDL_WasInit(SDL_INIT_AUDIO) == SDL_INIT_AUDIO)
	{
		CONS_Debug(DBG_DETAILED, "SDL Audio already started\n");
		return;
	}
	else if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
	{
		CONS_Alert(CONS_ERROR, "Error initializing SDL Audio: %s\n", SDL_GetError());
		// call to start audio failed -- we do not have it
		return;
	}

	var_cleanup();

	music = NULL;
	music_volume = sfx_volume = 0;

#if SDL_MIXER_VERSION_ATLEAST(1,2,11)
	Mix_Init(MIX_INIT_FLAC|MIX_INIT_MOD|MIX_INIT_MP3|MIX_INIT_OGG);
#endif

	if (Mix_OpenAudio(MIXRATE_WANTED, AUDIO_S16SYS, 2, 2048) < 0)
	{
		CONS_Alert(CONS_ERROR, "Error starting SDL_Mixer: %s\n", Mix_GetError());
		// call to start audio failed -- we do not have it
		return;
	}

	Mix_QuerySpec(&mixrate, NULL, NULL);

	sound_started = true;
	songpaused = false;
	Mix_AllocateChannels(256);
#ifdef _WII
	mixprio_was = mixprio = -1; // a new mixing thread
	WiiSfx_StopAll();
	{
		Uint16 format = 0;
		int channels = 0;

		Mix_QuerySpec(NULL, &format, &channels);
		mixs16 = (format == AUDIO_S16SYS && channels == 2);
	}
	Mix_SetPostMix(I_WiiPostMix, NULL);
#endif
}

void I_ShutdownSound(void)
{
	if (!sound_started)
		return; // not an error condition
	sound_started = false;

	Mix_CloseAudio();
#if SDL_MIXER_VERSION_ATLEAST(1,2,11)
	Mix_Quit();
#endif

	SDL_QuitSubSystem(SDL_INIT_AUDIO);

#ifdef HAVE_LIBGME
	if (gme)
		gme_delete(gme);
#endif
}

void I_UpdateSound(void)
{
	if (fading_do_callback)
	{
		if (fading_callback)
			(*fading_callback)();
		fading_callback = NULL;
		fading_do_callback = false;
	}
}

/// ------------------------
/// SFX
/// ------------------------

#ifdef _WII
// A sound that is ready to be played stays in memory from one level to the
// next, decoding the hundred or so that a race needs took seconds of every
// load. They were the zone's until the twenty-first build, each wherever
// there was room for it at the moment, and most are loaded one by one while
// a race is on, in between the textures of that level: when the level was
// let go of, the memory it gave back was in the pieces between them. The
// third level of an evening could not find 2.1 MB in one piece for the title
// music with 17 MB free. So they have a piece of memory to themselves (the
// pool, wiipool.c, set up in i_wii.c), the mixer's own few bytes for each
// with them. One that does not fit there any more is the zone's as before,
// and is let go of with the level (I_FreeLooseSfx).
// Since the forty-seventh build a sound is not the mixer's Mix_Chunk but a
// wiisfx_t, played by wiisfx.c, and kept with one sample a frame when its
// two sides are the same: the 12 MB were full, and that is most sounds.
#define SFXPOOL_HEAD WIIPOOL_ALIGN // the wiisfx_t, in front of what it plays

typedef char sfxpool_head_holds_a_sound[(sizeof (wiisfx_t) <= SFXPOOL_HEAD) ? 1 : -1];

// The music mixer's lock on the thread that mixes, which wiisfx.c's voices
// are changed under (in the library, not in its header)
void Mix_LockAudio(void);
void Mix_UnlockAudio(void);

static size_t loosebytes = 0; // what the ones in the zone come to

// the sound I_GetSfxInPieces is in the middle of, and whether as much as
// its decoder has been set up yet
static sfxinfo_t *piecesfx = NULL;
static boolean pieceopen = false;

// The list of sounds the card keeps only grows, and by the thirtieth build
// it held some 160 of them, 16 MB, for a pool of 12. Every level loaded the
// 25 that did not fit into the zone again, 4 MB of decoding in the first
// ten seconds of each race, in the time its frames had left and beyond it.
// So the pool holds what the races are heard to need instead: a sound that
// is asked for and not there takes the place of the ones not heard for
// longest, and the list only brings in what there is room for, or what was
// heard later than something that is there.
static UINT32 sfx_level = 1; // counts the levels
static UINT32 sfx_used[NUMSFX]; // the level each was last heard in, 0: not since the game started
static UINT32 sfx_takes[NUMSFX]; // bytes each one came to when it was last made, 0: not known
static const sfxinfo_t *sfx_ahead = NULL; // the one I_SfxAhead said yes to
static boolean sfx_listmade = false; // what is being made is that one, nobody has asked for it
static UINT32 sfx_ousted = 0; // sounds that went to make room, in this level

// Lets go of the pool's sound that was not heard for longest, if that was
// before this level (of the count). False when there is none.
static boolean sfx_oust(UINT32 before)
{
	size_t i, oldest = 0;

	for (i = 1; i < NUMSFX; i++)
	{
		const wiisfx_t *sound = S_sfx[i].data;

		if (!sound || !WiiPool_Has(sound) || sfx_used[i] >= before)
			continue;
		if (oldest && sfx_used[i] >= sfx_used[oldest])
			continue;
		if (&S_sfx[i] == piecesfx || WiiSfx_Heard(sound))
			continue;
		oldest = i;
	}

	if (!oldest)
		return false;
	I_FreeSfx(&S_sfx[oldest]);
	sfx_ousted++;
	return true;
}

#define SFXOUSTMOST 12 // at most, for one sound

// Room for a sound of that many bytes
static UINT8 *sfx_room(size_t bytes)
{
	UINT8 *block = WiiPool_Alloc(SFXPOOL_HEAD + bytes);

	// One that was asked for: what this level has not heard makes room
	if (!block && !sfx_listmade && WiiPool_Size())
	{
		INT32 tries;

		for (tries = 0; !block && tries < SFXOUSTMOST && sfx_oust(sfx_level); tries++)
			block = WiiPool_Alloc(SFXPOOL_HEAD + bytes);
	}

	if (!block)
		block = Z_Malloc(SFXPOOL_HEAD + bytes, PU_SOUND, NULL);
	return block + SFXPOOL_HEAD;
}

// The bytes a sound takes, with its head
static size_t sfx_bytes(const wiisfx_t *sound)
{
	return SFXPOOL_HEAD + (size_t)sound->frames*sound->channels*sizeof (INT16);
}

// A sound has been made
static void sfx_made(const sfxinfo_t *sfx, const wiisfx_t *sound)
{
	const size_t id = (size_t)(sfx - S_sfx);

	if (!sound || id >= NUMSFX)
		return;
	sfx_takes[id] = (UINT32)sfx_bytes(sound);
	if (!sfx_listmade)
		sfx_used[id] = sfx_level; // it was asked for
	if (sfx == sfx_ahead)
		sfx_ahead = NULL; // (the next time it is made, it is because it was asked for)
}

// Nothing came of it, or it is let go of: what sfx_room gave
static void sfx_unroom(UINT8 *sound)
{
	if (WiiPool_Has(sound))
		WiiPool_Free(sound - SFXPOOL_HEAD);
	else
		Z_Free(sound - SFXPOOL_HEAD);
}

// The head of what sfx_room gave, filled in: frames of channels samples
static wiisfx_t *sfx_sound(UINT8 *sound, size_t frames, UINT32 channels)
{
	wiisfx_t *head = (wiisfx_t *)(void *)(sound - SFXPOOL_HEAD);

	head->pcm = (const INT16 *)(void *)sound;
	head->frames = (UINT32)frames;
	head->channels = channels;
	if (!WiiPool_Has(head))
		loosebytes += sfx_bytes(head);
	return head;
}

// A sound's file is only needed until the sound is made of it
static void sfx_droplump(lumpnum_t lumpnum)
{
	if (lumpnum != LUMPERROR && W_IsLumpCached(lumpnum, NULL))
		Z_Free(W_CacheLumpNum(lumpnum, PU_SOUND));
}

typedef wiisfx_t sfxdata_t; // what a sound is kept as
#define DS_FIXEDSTEPS 0 // (a Doom sound stays one sample a frame here, the last of the paths below does that)
#else
typedef Mix_Chunk sfxdata_t;
#define DS_FIXEDSTEPS (mixrate == 44100)
#endif

// this is as fast as I can possibly make it.
// sorry. more asm needed.
static sfxdata_t *ds2chunk(void *stream)
{
	UINT16 ver,freq;
	UINT32 samples, i, newsamples;
	UINT8 *sound;

	SINT8 *s;
	INT16 *d;
	INT16 o;
	fixed_t step, frac;

	// lump header
	ver = READUINT16(stream); // sound version format?
	if (ver != 3) // It should be 3 if it's a doomsound...
		return NULL; // onos! it's not a doomsound!
	freq = READUINT16(stream);
	samples = READUINT32(stream);

	// convert from signed 8bit ???hz to signed 16bit at the mixer rate.
	// the fixed 2x/4x paths only hold for a 44100hz mixer
	switch(DS_FIXEDSTEPS ? freq : 0)
	{
	case 44100:
		if (samples >= UINT32_MAX>>2)
			return NULL; // would wrap, can't store.
		newsamples = samples;
		break;
	case 22050:
		if (samples >= UINT32_MAX>>3)
			return NULL; // would wrap, can't store.
		newsamples = samples<<1;
		break;
	case 11025:
		if (samples >= UINT32_MAX>>4)
			return NULL; // would wrap, can't store.
		newsamples = samples<<2;
		break;
	default:
		frac = ((UINT32)mixrate << FRACBITS) / (UINT32)freq;
		if (!(frac & 0xFFFF)) // other solid multiples (change if FRACBITS != 16)
			newsamples = samples * (frac >> FRACBITS);
		else // strange and unusual fractional frequency steps, plus anything higher than the mixer rate.
			newsamples = (UINT32)(((UINT64)samples * (UINT32)mixrate) / freq) + 1; // add 1 to counter truncation.
		if (newsamples >= UINT32_MAX>>2)
			return NULL; // would and/or did wrap, can't store.
		break;
	}
#ifdef _WII
	sound = sfx_room(newsamples<<1); // samples * frequency shift * bytes per sample
#else
	sound = Z_Malloc(newsamples<<2, PU_SOUND, NULL); // samples * frequency shift * bytes per sample * channels
#endif

	s = (SINT8 *)stream;
	d = (INT16 *)sound;

	i = 0;
	switch(DS_FIXEDSTEPS ? freq : 0)
	{
	case 44100: // already at the same rate? well that makes it simple.
		while(i++ < samples)
		{
			o = ((INT16)(*s++)+0x80)<<8; // changed signedness and shift up to 16 bits
			*d++ = o; // left channel
			*d++ = o; // right channel
		}
		break;
	case 22050: // unwrap 2x
		while(i++ < samples)
		{
			o = ((INT16)(*s++)+0x80)<<8; // changed signedness and shift up to 16 bits
			*d++ = o; // left channel
			*d++ = o; // right channel
			*d++ = o; // left channel
			*d++ = o; // right channel
		}
		break;
	case 11025: // unwrap 4x
		while(i++ < samples)
		{
			o = ((INT16)(*s++)+0x80)<<8; // changed signedness and shift up to 16 bits
			*d++ = o; // left channel
			*d++ = o; // right channel
			*d++ = o; // left channel
			*d++ = o; // right channel
			*d++ = o; // left channel
			*d++ = o; // right channel
			*d++ = o; // left channel
			*d++ = o; // right channel
		}
		break;
	default: // convert arbitrary hz to the mixer rate.
		step = 0;
		frac = ((UINT32)freq << FRACBITS) / (UINT32)mixrate + 1; //Add 1 to counter truncation.
		while (i < samples)
		{
			o = (INT16)(*s+0x80)<<8; // changed signedness and shift up to 16 bits
			while (step < FRACUNIT) // this is as fast as I can make it.
			{
				*d++ = o; // left channel
#ifndef _WII
				*d++ = o; // right channel
#endif
				step += frac;
			}
			do {
				i++; s++;
				step -= FRACUNIT;
			} while (step >= FRACUNIT);
		}
		break;
	}

	// return Mixer Chunk.
#ifdef _WII
	return sfx_sound(sound, (size_t)(d-(INT16*)sound), 1);
#else
	return Mix_QuickLoad_RAW(sound, (Uint32)((UINT8*)d-sound));
#endif
}

#ifdef _WII
// Nearly every sound of the game is an Ogg Vorbis file. The mixer can load
// those itself, but it keeps the sound device locked for as long as the
// decoding takes (Mix_LoadWAV_RW, seen in its disassembly), and nothing is
// mixed meanwhile: a sound that is first heard in the middle of a race held
// the music up with it. So they are decoded here, with the decoder the
// mixer library brings along. It is not in the library's headers, these
// are from stb_vorbis.h of SDL2_mixer 2.6.3. The library's build of it reads
// through an SDL_RWops only: its stb_vorbis_open_memory and
// stb_vorbis_decode_memory are there but crash on a null one.
typedef struct stb_vorbis stb_vorbis;
typedef struct
{
	unsigned int sample_rate;
	int channels;
	unsigned int setup_memory_required;
	unsigned int setup_temp_memory_required;
	unsigned int temp_memory_required;
	int max_frame_size;
} stb_vorbis_info;
stb_vorbis *stb_vorbis_open_rwops(SDL_RWops *rwops, int close_on_free, int *error, const void *alloc);
stb_vorbis_info stb_vorbis_get_info(stb_vorbis *f);
int stb_vorbis_get_samples_short_interleaved(stb_vorbis *f, int channels, short *buffer, int num_shorts);
void stb_vorbis_close(stb_vorbis *f);

// A decoded sound is at its file's rate, 44100 Hz for nearly all of them,
// and has to be at the mixer's. SDL can do that (SDL_ConvertAudio), but for
// the one sound it was timed on, its resampler took about three times as
// long as the decoding: first heard in the middle of a race, that sound
// stopped the game for 0.46 s. This one puts a cubic through the four
// samples around each new one (Catmull-Rom). Neither filters first: what a
// 44100 Hz sound has above 16000 Hz comes out below it with both (tried on
// a PC with SDL 2.26.5: an 18000 Hz tone came out as 14000 Hz at -1.4 dB
// with SDL's and at -3.1 dB with this one, a 14000 Hz tone at -0.1 dB and
// at -1.3 dB).
// in: frames of channels (1 or 2) samples each. out: outchannels (1, or 2
// for a sound of two) samples a frame, the first ones of in's, with room
// for OGG_MIXFRAMES frames, of which those from from up to to are written.
#define OGG_MIXFRAMES(frames, rate, outrate) (size_t)(((UINT64)(frames)*(outrate))/(rate))

static void ogg_resample(const short *in, size_t frames, int channels, UINT32 rate, UINT32 outrate, short *out,
	int outchannels, size_t from, size_t to)
{
	const size_t last = frames - 1;
	const UINT64 step = ((UINT64)rate << 32)/outrate; // 32 bits of fraction
	UINT64 pos = from*step;
	size_t n;
	int c;

	for (n = from; n < to; n++, pos += step)
	{
		// (the first and the last sample stand in for what is not there)
		const size_t i1 = (size_t)(pos >> 32);
		const size_t i0 = i1 ? i1 - 1 : 0;
		const size_t i2 = i1 < last ? i1 + 1 : last;
		const size_t i3 = i2 < last ? i2 + 1 : last;
		const INT32 t = (INT32)((UINT32)pos >> 17); // 15 bits of fraction

		for (c = 0; c < outchannels; c++)
		{
			const INT32 p0 = in[i0*channels + c], p1 = in[i1*channels + c];
			const INT32 p2 = in[i2*channels + c], p3 = in[i3*channels + c];
			INT64 y = 3*(p1 - p2) + p3 - p0;

			y = 2*p0 - 5*p1 + 4*p2 - p3 + ((y*t) >> 15);
			y = p2 - p0 + ((y*t) >> 15);
			y = p1 + ((y*t) >> 16);
			out[n*outchannels + c] = (short)(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
		}
	}
}

// Are the two sides of frames of two samples each the same?
static boolean ogg_sidesame(const short *in, size_t frames)
{
	size_t i;

	for (i = 0; i < frames; i++, in += 2)
		if (in[0] != in[1])
			return false;
	return true;
}

// A decoder for the Ogg Vorbis file in lump, NULL if there is none to be had
static stb_vorbis *ogg_open(const void *lump, size_t length, int *channels, int *rate)
{
	int error = 0;
	stb_vorbis *v;
	stb_vorbis_info info;
	SDL_RWops *rw;

	rw = SDL_RWFromConstMem(lump, (int)length);
	if (!rw)
		return NULL;

	// (the decoder closes rw from here on, also when it cannot open it)
	v = stb_vorbis_open_rwops(rw, 1, &error, NULL);
	if (!v)
		return NULL;

	info = stb_vorbis_get_info(v);
	*channels = info.channels;
	*rate = (int)info.sample_rate;
	if (*channels < 1 || *channels > 8 || *rate < 1)
	{
		stb_vorbis_close(v);
		return NULL;
	}
	return v;
}

// Is a sound of that many channels brought to what the mixer plays here?
// (Anything else is left to its own loader.)
static boolean ogg_mixable(int channels)
{
	int mixchannels = 2;
	Uint16 mixformat = AUDIO_S16SYS;

	Mix_QuerySpec(NULL, &mixformat, &mixchannels);
	return (mixformat == AUDIO_S16SYS && mixchannels == 2 && channels <= 2);
}

static wiisfx_t *ogg2chunk(const void *lump, size_t length)
{
	int channels, rate, frames = 0, room = 16384, got, outchannels;
	stb_vorbis *v;
	short *pcm, *more;
	UINT8 *sound;
	size_t mixframes;

	v = ogg_open(lump, length, &channels, &rate);
	if (!v)
		return NULL;

	pcm = SDL_malloc((size_t)room*channels*sizeof (short));
	if (!pcm)
	{
		stb_vorbis_close(v);
		return NULL;
	}
	for (;;)
	{
		got = stb_vorbis_get_samples_short_interleaved(v, channels, pcm + frames*channels, (room - frames)*channels);
		if (got <= 0)
			break;
		frames += got;
		if (frames < room)
			continue;
		room *= 2;
		more = SDL_realloc(pcm, (size_t)room*channels*sizeof (short));
		if (!more)
		{
			SDL_free(pcm);
			stb_vorbis_close(v);
			return NULL;
		}
		pcm = more;
	}
	stb_vorbis_close(v);
	if (!frames)
	{
		SDL_free(pcm);
		return NULL;
	}

	// to what the mixer plays
	mixframes = OGG_MIXFRAMES(frames, rate, mixrate);
	if (!ogg_mixable(channels) || !mixframes)
	{
		SDL_free(pcm);
		return NULL;
	}

	outchannels = (channels == 1 || ogg_sidesame(pcm, (size_t)frames)) ? 1 : 2;
	sound = sfx_room(mixframes*outchannels*sizeof (short));
	ogg_resample(pcm, (size_t)frames, channels, (UINT32)rate, (UINT32)mixrate, (short *)sound, outchannels, 0, mixframes);
	SDL_free(pcm);

	return sfx_sound(sound, mixframes, (UINT32)outchannels);
}

// A sound the music mixer loaded itself (a WAVE file), made one of these
static wiisfx_t *sfx_fromchunk(Mix_Chunk *chunk)
{
	wiisfx_t *sound = NULL;

	if (chunk && mixs16 && chunk->alen >= 4)
	{
		const short *in = (const short *)(void *)chunk->abuf;
		const size_t frames = chunk->alen/4;
		const int outchannels = ogg_sidesame(in, frames) ? 1 : 2;
		short *out = (short *)(void *)sfx_room(frames*outchannels*sizeof (short));
		size_t i;

		if (outchannels == 2)
			memcpy(out, in, frames*2*sizeof (short));
		else
			for (i = 0; i < frames; i++)
				out[i] = in[i*2];
		sound = sfx_sound((UINT8 *)out, frames, (UINT32)outchannels);
	}
	if (chunk)
		Mix_FreeChunk(chunk);
	return sound;
}

// The same a piece at a time, for a sound that is loaded while the game
// runs: a net game goes on reading ahead through the countdown (p_setup.c),
// and a whole sound takes longer than a frame has to spare there, 40 to
// 125 ms where a frame is 29. One sound at a time is under way. What comes
// out is what ogg2chunk makes of the same lump.
#define OGGJOB_DECODE 2048 // frames that are decoded in one piece
#define OGGJOB_RESAMPLE 4096 // frames of the mixer's that are made in one piece

static struct
{
	stb_vorbis *v; // there for as long as it is being decoded
	int channels, rate;
	short *pcm; // what has been decoded
	int frames, room;
	boolean sidesame; // a sound of two whose sides were the same so far
	UINT8 *sound; // what the mixer is going to play, once pcm is all there
	int outchannels; // samples a frame of it
	size_t mixframes, mixdone;
} oggjob;

// Why the last one ended without a sound, and how many bytes it wanted then
static const char *oggjob_why = "";
static size_t oggjob_whybytes = 0;

static void oggjob_drop(void)
{
	if (oggjob.v)
		stb_vorbis_close(oggjob.v);
	SDL_free(oggjob.pcm);
	if (oggjob.sound)
		sfx_unroom(oggjob.sound);
	memset(&oggjob, 0, sizeof (oggjob));
}

// Starts on the sound in lump, which has to stay where it is until the
// sound is done or dropped. This is the one part of it that cannot be cut
// up, setting up the decoder for what the file's header says. False if the
// sound is not one for here.
static boolean oggjob_begin(const void *lump, size_t length)
{
	oggjob_drop();

	oggjob.v = ogg_open(lump, length, &oggjob.channels, &oggjob.rate);
	if (!oggjob.v)
		return false;

	oggjob.room = 16384;
	oggjob.pcm = SDL_malloc((size_t)oggjob.room*oggjob.channels*sizeof (short));
	if (!oggjob.pcm || !ogg_mixable(oggjob.channels))
	{
		oggjob_drop();
		return false;
	}
	oggjob.sidesame = (oggjob.channels == 2);
	return true;
}

// The next piece of it. Returns 0 while there is more to do, 1 with the
// sound in *sound, -1 when nothing came of it; the last two end the job.
static INT32 oggjob_step(wiisfx_t **sound)
{
	if (oggjob.v)
	{
		const int want = min(oggjob.room - oggjob.frames, OGGJOB_DECODE);
		const int got = stb_vorbis_get_samples_short_interleaved(oggjob.v, oggjob.channels,
			oggjob.pcm + oggjob.frames*oggjob.channels, want*oggjob.channels);

		if (got > 0)
		{
			if (oggjob.sidesame)
				oggjob.sidesame = ogg_sidesame(oggjob.pcm + oggjob.frames*2, (size_t)got);
			oggjob.frames += got;
			if (oggjob.frames >= oggjob.room)
			{
				short *more = SDL_realloc(oggjob.pcm, (size_t)oggjob.room*2*oggjob.channels*sizeof (short));

				if (!more)
				{
					oggjob_why = "no room to decode it into";
					oggjob_whybytes = (size_t)oggjob.room*2*oggjob.channels*sizeof (short);
					oggjob_drop();
					return -1;
				}
				oggjob.pcm = more;
				oggjob.room *= 2;
			}
			return 0;
		}

		// that was the last of it
		stb_vorbis_close(oggjob.v);
		oggjob.v = NULL;

		oggjob.mixframes = OGG_MIXFRAMES(oggjob.frames, oggjob.rate, mixrate);
		if (!oggjob.frames || !oggjob.mixframes)
		{
			oggjob_why = "nothing in it";
			oggjob_whybytes = 0;
			oggjob_drop();
			return -1;
		}
		oggjob.outchannels = (oggjob.channels == 1 || oggjob.sidesame) ? 1 : 2;
		oggjob.sound = sfx_room(oggjob.mixframes*oggjob.outchannels*sizeof (short));
		return 0;
	}

	if (!oggjob.sound)
	{
		oggjob_why = "not begun";
		oggjob_whybytes = 0;
		return -1;
	}

	if (oggjob.mixdone < oggjob.mixframes)
	{
		const size_t to = min(oggjob.mixdone + OGGJOB_RESAMPLE, oggjob.mixframes);

		ogg_resample(oggjob.pcm, (size_t)oggjob.frames, oggjob.channels, (UINT32)oggjob.rate, (UINT32)mixrate,
			(short *)oggjob.sound, oggjob.outchannels, oggjob.mixdone, to);
		oggjob.mixdone = to;
		if (to < oggjob.mixframes)
			return 0;
	}

	*sound = sfx_sound(oggjob.sound, oggjob.mixframes, (UINT32)oggjob.outchannels);
	oggjob.sound = NULL; // the sound's from here on
	oggjob_drop();
	return 1;
}

// The mixer is asked for one buffer after the other, each as the one before
// has been played. One that is asked for late means there was nothing to
// play for a moment: that is what a stutter in the music is. They are
// counted, for the log.
#define LATE_KEPT 8

static struct
{
	UINT32 buffers, late;
	UINT32 worst; // microseconds
	tic_t tic[LATE_KEPT];
	UINT32 by[LATE_KEPT];
} mixlate;
static precise_t mixlast = 0;

static void I_WiiPostMix(void *udata, Uint8 *stream, int len)
{
	const precise_t now = I_GetPreciseTime();

	(void)udata;

	// (this is the mixing thread, and the first thing it mixes)
	if (mixprio < 0)
	{
		mixprio_was = (INT32)I_WiiThreadAhead();
		mixprio = (INT32)I_WiiThreadPriority();
	}

	if (mixlast && len > 0)
	{
		const UINT32 gap = (UINT32)(((UINT64)(now - mixlast)*1000000)/I_GetPrecisePrecision());
		const UINT32 due = (UINT32)(((UINT64)(len/4)*1000000)/(UINT32)mixrate);

		mixlate.buffers++;
		if (gap > due + due/2)
		{
			const UINT32 by = gap - due;

			if (mixlate.late < LATE_KEPT)
			{
				mixlate.tic[mixlate.late] = leveltime;
				mixlate.by[mixlate.late] = by;
			}
			mixlate.late++;
			if (by > mixlate.worst)
				mixlate.worst = by;
		}
	}
	mixlast = now;

	// the game's sounds, on top of what the music mixer made
	if (mixs16 && len > 0)
		WiiSfx_Mix((INT16 *)(void *)stream, (size_t)len/4);
}

void I_SoundLateReport(boolean tolog)
{
	UINT32 i;

	if (tolog && mixlate.buffers)
	{
		I_OutputMsg("Sound: mixing thread priority %d, was %d, the game's is %u (less goes first)\n",
			(int)mixprio, (int)mixprio_was, I_WiiThreadPriority());
		I_OutputMsg("Sound: %u buffers mixed, %u of them late, the worst by %u ms\n",
			(unsigned)mixlate.buffers, (unsigned)mixlate.late, (unsigned)(mixlate.worst/1000));
		for (i = 0; i < min(mixlate.late, LATE_KEPT); i++)
			I_OutputMsg("Sound: late buffer %u.%u s in, by %u ms\n",
				(unsigned)(mixlate.tic[i]/TICRATE), (unsigned)((mixlate.tic[i]%TICRATE)*10/TICRATE),
				(unsigned)(mixlate.by[i]/1000));
	}

	memset(&mixlate, 0, sizeof (mixlate));
}
#endif

#if defined (_WII) && defined (HAVE_LIBGME)
#error The sounds GME makes are the music mixer's, not wiisfx.c's
#endif

void *I_GetSfx(sfxinfo_t *sfx)
{
	void *lump;
	sfxdata_t *chunk;
	SDL_RWops *rw;
#ifdef HAVE_LIBGME
	Music_Emu *emu;
	gme_info_t *info;
#endif

	if (sfx->lumpnum == LUMPERROR)
		sfx->lumpnum = S_GetSfxLumpNum(sfx);
	sfx->length = W_LumpLength(sfx->lumpnum);

#ifdef _WII
	if (sfx != sfx_ahead)
		sfx_listmade = false; // (asked for, see sfx_room)

	// One that is half made out of the same file ends here: this makes all
	// of it, and the file is let go of below, under the other's decoder.
	if (piecesfx && (piecesfx == sfx || piecesfx->lumpnum == sfx->lumpnum))
	{
		oggjob_drop();
		piecesfx = NULL;
		pieceopen = false;
	}
#endif

	lump = W_CacheLumpNum(sfx->lumpnum, PU_SOUND);

	// convert from standard DoomSound format.
	chunk = ds2chunk(lump);
	if (chunk)
	{
		Z_Free(lump);
#ifdef _WII
		sfx_made(sfx, chunk);
#endif
		return chunk;
	}

#ifdef _WII
	// (The file went on being kept until the twenty-first build, for the next
	// level to make the sound of again without going to the card. The sound
	// itself stays now, and the file was a quarter as much memory again.)
	if (sfx->length > 4 && !memcmp(lump, "OggS", 4))
	{
		chunk = ogg2chunk(lump, sfx->length);
		if (chunk)
		{
			Z_Free(lump);
			sfx_made(sfx, chunk);
			return chunk;
		}
	}
#endif

	// Not a doom sound? Try something else.
#ifdef HAVE_LIBGME
	// VGZ format
	if (((UINT8 *)lump)[0] == 0x1F
		&& ((UINT8 *)lump)[1] == 0x8B)
	{
#ifdef HAVE_ZLIB
		UINT8 *inflatedData;
		size_t inflatedLen;
		z_stream stream;
		int zErr; // Somewhere to handle any error messages zlib tosses out

		memset(&stream, 0x00, sizeof (z_stream)); // Init zlib stream
		// Begin the inflation process
		inflatedLen = *(UINT32 *)lump + (sfx->length-4); // Last 4 bytes are the decompressed size, typically
		inflatedData = (UINT8 *)Z_Malloc(inflatedLen, PU_SOUND, NULL); // Make room for the decompressed data
		stream.total_in = stream.avail_in = sfx->length;
		stream.total_out = stream.avail_out = inflatedLen;
		stream.next_in = (UINT8 *)lump;
		stream.next_out = inflatedData;

		zErr = inflateInit2(&stream, 32 + MAX_WBITS);
		if (zErr == Z_OK) // We're good to go
		{
			zErr = inflate(&stream, Z_FINISH);
			if (zErr == Z_STREAM_END) {
				// Run GME on new data
				if (!gme_open_data(inflatedData, inflatedLen, &emu, 44100))
				{
					short *mem;
					UINT32 len;
					gme_equalizer_t eq = {GME_TREBLE, GME_BASS, 0,0,0,0,0,0,0,0};

					Z_Free(inflatedData); // GME supposedly makes a copy for itself, so we don't need this lying around
					Z_Free(lump); // We're done with the uninflated lump now, too.

					gme_start_track(emu, 0);
					gme_set_equalizer(emu, &eq);
					gme_track_info(emu, &info, 0);

					len = (info->play_length * 441 / 10) << 2;
					mem = malloc(len);
					gme_play(emu, len >> 1, mem);
					gme_free_info(info);
					gme_delete(emu);

					return Mix_QuickLoad_RAW((Uint8 *)mem, len);
				}
			}
			else
				CONS_Alert(CONS_ERROR,"Encountered %s when running inflate: %s\n", get_zlib_error(zErr), stream.msg);
			(void)inflateEnd(&stream);
		}
		else // Hold up, zlib's got a problem
			CONS_Alert(CONS_ERROR,"Encountered %s when running inflateInit: %s\n", get_zlib_error(zErr), stream.msg);
		Z_Free(inflatedData); // GME didn't open jack, but don't let that stop us from freeing this up
#else
		return NULL; // No zlib support
#endif
	}
	// Try to read it as a GME sound
	else if (!gme_open_data(lump, sfx->length, &emu, 44100))
	{
		short *mem;
		UINT32 len;
		gme_equalizer_t eq = {GME_TREBLE, GME_BASS, 0,0,0,0,0,0,0,0};

		Z_Free(lump);

		gme_start_track(emu, 0);
		gme_set_equalizer(emu, &eq);
		gme_track_info(emu, &info, 0);

		len = (info->play_length * 441 / 10) << 2;
		mem = malloc(len);
		gme_play(emu, len >> 1, mem);
		gme_free_info(info);
		gme_delete(emu);

		return Mix_QuickLoad_RAW((Uint8 *)mem, len);
	}
#endif

	// Try to load it as a WAVE or OGG using Mixer.
	rw = SDL_RWFromMem(lump, sfx->length);
	if (rw != NULL)
	{
#ifdef _WII
		chunk = sfx_fromchunk(Mix_LoadWAV_RW(rw, 1));
		sfx_made(sfx, chunk);
#else
		chunk = Mix_LoadWAV_RW(rw, 1);
#endif
		return chunk;
	}

	return NULL; // haven't been able to get anything
}

#ifdef _WII
void I_DropSfxInPieces(void)
{
	oggjob_drop();
	if (piecesfx)
		sfx_droplump(piecesfx->lumpnum); // (read for this, and of no use to anything else)
	piecesfx = NULL;
	pieceopen = false;
}

// I_GetSfx for a sound that is not needed this moment. Before each step of
// the work it asks P_LoadAheadStep whether there is time for that; when
// there is not, it returns false, and goes on from where it was the next
// time it is called for the same sound. True: sfx->data is what I_GetSfx
// makes of it.
boolean I_GetSfxInPieces(sfxinfo_t *sfx)
{
	wiisfx_t *chunk = NULL;
	INT32 state;

	sfx_listmade = (sfx == sfx_ahead);

	if (piecesfx != sfx)
	{
		I_DropSfxInPieces();
		if (sfx->data)
			return true;

		// from the card
		if (sfx->lumpnum == LUMPERROR)
			sfx->lumpnum = S_GetSfxLumpNum(sfx);
		if (!W_IsLumpCached(sfx->lumpnum, NULL) && !P_LoadAheadStep(AHEADSTEP_READ))
			return false;
		sfx->length = W_LumpLength(sfx->lumpnum);
		W_CacheLumpNum(sfx->lumpnum, PU_SOUND);

		// (its file is in memory from here on, I_DropSfxInPieces lets go of it)
		piecesfx = sfx;
		pieceopen = false;
	}
	else if (sfx->data)
	{
		// it was needed before it was done, and loaded in one go
		I_DropSfxInPieces();
		return true;
	}

	if (!pieceopen)
	{
		void *lump = W_CacheLumpNum(sfx->lumpnum, PU_SOUND); // (still there, not read again)

		if (!lump || sfx->length <= 4 || memcmp(lump, "OggS", 4))
		{
			// one of the few of another kind, those are quick
			if (!P_LoadAheadStep(AHEADSTEP_WHOLE))
				return false;
			piecesfx = NULL;
			sfx->data = I_GetSfx(sfx);
			return true;
		}

		if (!P_LoadAheadStep(AHEADSTEP_OPEN))
			return false;
		if (!oggjob_begin(lump, sfx->length))
		{
			piecesfx = NULL;
			sfx->data = I_GetSfx(sfx);
			return true;
		}
		pieceopen = true;
	}

	do
	{
		if (!P_LoadAheadStep(AHEADSTEP_PIECE))
			return false;
		state = oggjob_step(&chunk);
	} while (!state);

	piecesfx = NULL;
	pieceopen = false;
	if (state > 0)
	{
		sfx->data = chunk;
		sfx_made(sfx, chunk);
		sfx_droplump(sfx->lumpnum);
	}
	else
	{
		// The twenty-fifth build's log had three of these at the start of
		// every race from the third on, 150 to 190 ms each, and nothing to
		// say which sound it was or what had gone wrong.
		static UINT32 told = 0;

		if (told < 24)
		{
			told++;
			I_OutputMsg("Sound: %s could not be made a piece at a time (%s, %u KB), it is made in one go\n",
				sfx->name ? sfx->name : "?", oggjob_why, (unsigned)(oggjob_whybytes>>10));
		}
		sfx->data = I_GetSfx(sfx);
	}
	return true;
}

// The sounds that did not fit in with the ones that stay (see sfx_room) are
// the zone's. A level that is over lets go of them, and so does the zone
// itself before it gives up on finding memory. Not of one that is being
// heard. Returns how many went.
size_t I_FreeLooseSfx(void)
{
	size_t i, freed = 0;

	if (!sound_started || !loosebytes) // (none of them in the zone)
		return 0;

	for (i = 1; i < NUMSFX; i++)
	{
		const wiisfx_t *sound = S_sfx[i].data;

		if (!sound || WiiPool_Has(sound) || WiiSfx_Heard(sound))
			continue;
		I_FreeSfx(&S_sfx[i]);
		freed++;
	}
	return freed;
}

// A level is over, as far as the sounds go (see sfx_used). Returns how many
// of them made room for others in it.
UINT32 I_SfxLevel(void)
{
	const UINT32 ousted = sfx_ousted;

	sfx_level++;
	sfx_ahead = NULL;
	sfx_listmade = false;
	sfx_ousted = 0;
	return ousted;
}

// The list has this sound and it is not in memory: is it to be made now,
// before anything asks for it? Yes when the pool has room for it, or gets
// it by letting go of sounds that were heard longer ago than this one. No
// for one that would only fit by pushing out what is as likely to be
// needed, or into the zone: it is made when it is first heard
// (S_WantSfxLater in s_sound.c), a few frames late that once.
boolean I_SfxAhead(sfxinfo_t *sfx)
{
	const size_t id = (size_t)(sfx - S_sfx);
	size_t need;
	INT32 tries;

	if (!WiiPool_Size())
		return true; // no pool: as it was
	if (sfx == piecesfx)
		return true; // it is under way

	sfx_ahead = NULL;
	if (id >= NUMSFX)
		return false;

	need = sfx_takes[id];
	if (!need)
	{
		// never made yet: from its file's size, on the high side (a
		// second of it is 64 KB here, 128 when its two sides are not the
		// same, and some 12 KB in the file)
		if (sfx->lumpnum == LUMPERROR)
			sfx->lumpnum = S_GetSfxLumpNum(sfx);
		need = SFXPOOL_HEAD + W_LumpLength(sfx->lumpnum)*12;
	}

	for (tries = 0; WiiPool_Largest() < need + WIIPOOL_ALIGN; tries++)
		if (tries >= SFXOUSTMOST || !sfx_used[id] || !sfx_oust(sfx_used[id]))
			return false;

	sfx_ahead = sfx;
	return true;
}

// How much memory the sounds that are loaded take: all of it, what is in
// the pool, and how long the pool is
UINT32 I_SfxMemory(UINT32 *pooled, UINT32 *poolsize)
{
	if (pooled)
		*pooled = (UINT32)WiiPool_Used();
	if (poolsize)
		*poolsize = (UINT32)WiiPool_Size();
	return (UINT32)(WiiPool_Used() + loosebytes);
}
#endif

void I_FreeSfx(sfxinfo_t *sfx)
{
#ifdef _WII
	if (sfx == piecesfx)
		I_DropSfxInPieces();
	if (sfx->data)
	{
		wiisfx_t *sound = sfx->data;

		// no voice goes on playing it
		Mix_LockAudio();
		WiiSfx_StopSound(sound);
		Mix_UnlockAudio();

		if (!WiiPool_Has(sound))
			loosebytes -= min(loosebytes, sfx_bytes(sound));
		sfx_unroom((UINT8 *)sound + SFXPOOL_HEAD);
	}
#else
	if (sfx->data)
	{
		Mix_Chunk *chunk = (Mix_Chunk*)sfx->data;
		UINT8 *abufdata = NULL;
		if (chunk->allocated == 0)
		{
			// We allocated the data in this chunk, so get the abuf from mixer, then let it free the chunk, THEN we free the data
			// I believe this should ensure the sound is not playing when we free it
			abufdata = chunk->abuf;
		}
		Mix_FreeChunk(sfx->data);
		if (abufdata)
		{
			// I'm going to assume we used Z_Malloc to allocate this data.
			Z_Free(abufdata);
		}
	}
#endif
	sfx->data = NULL;
	sfx->lumpnum = LUMPERROR;
}

#ifdef _WII
// The sounds are wiisfx.c's to play, the voices are the game's channels
INT32 I_StartSound(sfxenum_t id, UINT8 vol, UINT8 sep, UINT8 pitch, UINT8 priority, INT32 channel)
{
	const UINT8 volume = (((UINT16)vol + 1) * (UINT16)sfx_volume) / 62; // (256 * 31) / 62 == 127
	INT32 handle;

	if (id < NUMSFX)
		sfx_used[id] = sfx_level;
	Mix_LockAudio();
	handle = WiiSfx_Play(channel, S_sfx[id].data, volume,
		min((UINT16)(0xff-sep)<<1, 0xff), min((UINT16)(sep)<<1, 0xff));
	Mix_UnlockAudio();
	(void)pitch; // as with the mixer's channels
	(void)priority; // priority and channel management is handled by SRB2...
	return handle;
}

void I_StopSound(INT32 handle)
{
	Mix_LockAudio();
	WiiSfx_Stop(handle);
	Mix_UnlockAudio();
}

boolean I_SoundIsPlaying(INT32 handle)
{
	return WiiSfx_Playing(handle);
}

void I_UpdateSoundParams(INT32 handle, UINT8 vol, UINT8 sep, UINT8 pitch)
{
	const UINT8 volume = (((UINT16)vol + 1) * (UINT16)sfx_volume) / 62; // (256 * 31) / 62 == 127

	Mix_LockAudio();
	WiiSfx_Set(handle, volume, min((UINT16)(0xff-sep)<<1, 0xff), min((UINT16)(sep)<<1, 0xff));
	Mix_UnlockAudio();
	(void)pitch;
}
#else
INT32 I_StartSound(sfxenum_t id, UINT8 vol, UINT8 sep, UINT8 pitch, UINT8 priority, INT32 channel)
{
	UINT8 volume = (((UINT16)vol + 1) * (UINT16)sfx_volume) / 62; // (256 * 31) / 62 == 127
	INT32 handle = Mix_PlayChannel(channel, S_sfx[id].data, 0);
	Mix_Volume(handle, volume);
	Mix_SetPanning(handle, min((UINT16)(0xff-sep)<<1, 0xff), min((UINT16)(sep)<<1, 0xff));
	(void)pitch; // Mixer can't handle pitch
	(void)priority; // priority and channel management is handled by SRB2...
	return handle;
}

void I_StopSound(INT32 handle)
{
	Mix_HaltChannel(handle);
}

boolean I_SoundIsPlaying(INT32 handle)
{
	return Mix_Playing(handle);
}

void I_UpdateSoundParams(INT32 handle, UINT8 vol, UINT8 sep, UINT8 pitch)
{
	UINT8 volume = (((UINT16)vol + 1) * (UINT16)sfx_volume) / 62; // (256 * 31) / 62 == 127
	Mix_Volume(handle, volume);
	Mix_SetPanning(handle, min((UINT16)(0xff-sep)<<1, 0xff), min((UINT16)(sep)<<1, 0xff));
	(void)pitch;
}
#endif

void I_SetSfxVolume(UINT8 volume)
{
	sfx_volume = volume;
}

/// ------------------------
/// Music Utilities
/// ------------------------

static UINT32 get_real_volume(UINT8 volume)
{
#ifdef _WIN32
	if (I_SongType() == MU_MID)
		// HACK: Until we stop using native MIDI,
		// disable volume changes
		return ((UINT32)31*128/31); // volume = 31
	else
#endif
		// convert volume to mixer's 128 scale
		// then apply internal_volume as a percentage
		return ((UINT32)volume*128/31) * (UINT32)internal_volume / 100;
}

static UINT32 get_adjusted_position(UINT32 position)
{
	// all in milliseconds
	UINT32 length = I_GetSongLength();
	UINT32 looppoint = I_GetSongLoopPoint();
	if (length)
		return position >= length ? (position % (length-looppoint)) : position;
	else
		return position;
}

static void do_fading_callback(void)
{
	// TODO: Should I use a mutex here or something?
	fading_do_callback = true;
}

/// ------------------------
/// Music Hooks
/// ------------------------

static void count_music_bytes(int chan, void *stream, int len, void *udata)
{
	(void)chan;
	(void)stream;
	(void)udata;

	if (!music || I_SongType() == MU_GME || I_SongType() == MU_MOD || I_SongType() == MU_MID)
		return;
	music_bytes += len;
}

static void music_loop(void)
{
	if (is_looping)
	{
		Mix_PlayMusic(music, 0);
		Mix_SetMusicPosition(loop_point);
		music_bytes = loop_point*mixrate*4.0L; // 4-byte length (see I_GetSongPosition)
	}
	else
		I_StopSong();
}

static UINT32 music_fade(UINT32 interval, void *param)
{
	(void)param;

	if (!is_fading ||
		internal_volume == fading_target ||
		fading_duration == 0)
	{
		I_StopFadingSong();
		do_fading_callback();
		return 0;
	}
	else if (songpaused) // don't decrement timer
		return interval;
	else if ((fading_timer -= 10) <= 0)
	{
		internal_volume = fading_target;
		Mix_VolumeMusic(get_real_volume(music_volume));
		I_StopFadingSong();
		do_fading_callback();
		return 0;
	}
	else
	{
		UINT8 delta = abs(fading_target - fading_source);
		fixed_t factor = FixedDiv(fading_duration - fading_timer, fading_duration);
		if (fading_target < fading_source)
			internal_volume = max(min(internal_volume, fading_source - FixedMul(delta, factor)), fading_target);
		else if (fading_target > fading_source)
			internal_volume = min(max(internal_volume, fading_source + FixedMul(delta, factor)), fading_target);
		Mix_VolumeMusic(get_real_volume(music_volume));
		return interval;
	}
}

#ifdef HAVE_LIBGME
static void mix_gme(void *udata, Uint8 *stream, int len)
{
	int i;
	short *p;

	(void)udata;

	// no gme? no music.
	if (!gme || gme_track_ended(gme) || songpaused)
		return;

	// play gme into stream
	gme_play(gme, len/2, (short *)stream);

	// apply volume to stream
	for (i = 0, p = (short *)stream; i < len/2; i++, p++)
		*p = ((INT32)*p) * (music_volume*internal_volume/100)*2 / 42;
}
#endif

/// ------------------------
/// Music System
/// ------------------------

void I_InitMusic(void)
{
}

void I_ShutdownMusic(void)
{
	I_UnloadSong();
}

/// ------------------------
/// Music Properties
/// ------------------------

musictype_t I_SongType(void)
{
#ifdef HAVE_LIBGME
	if (gme)
		return MU_GME;
	else
#endif
	if (!music)
		return MU_NONE;
	else if (Mix_GetMusicType(music) == MUS_MID)
		return MU_MID;
	else if (Mix_GetMusicType(music) == MUS_MOD || Mix_GetMusicType(music) == MUS_MODPLUG)
		return MU_MOD;
	else if (Mix_GetMusicType(music) == MUS_MP3 || Mix_GetMusicType(music) == MUS_MP3_MAD)
		return MU_MP3;
	else
		return (musictype_t)Mix_GetMusicType(music);
}

boolean I_SongPlaying(void)
{
	return (
#ifdef HAVE_LIBGME
		(I_SongType() == MU_GME && gme) ||
#endif
		music != NULL
	);
}

boolean I_SongPaused(void)
{
	return songpaused;
}

/// ------------------------
/// Music Effects
/// ------------------------

boolean I_SetSongSpeed(float speed)
{
	if (speed > 250.0f)
		speed = 250.0f; //limit speed up to 250x
#ifdef HAVE_LIBGME
	if (gme)
	{
		SDL_LockAudio();
		gme_set_tempo(gme, speed);
		SDL_UnlockAudio();
		return true;
	}
#else
	(void)speed;
#endif
	return false;
}

/// ------------------------
///  MUSIC SEEKING
/// ------------------------

UINT32 I_GetSongLength(void)
{
	INT32 length;

#ifdef HAVE_LIBGME
	if (gme)
	{
		gme_info_t *info;
		gme_err_t gme_e = gme_track_info(gme, &info, current_track);

		if (gme_e != NULL)
		{
			CONS_Alert(CONS_ERROR, "GME error: %s\n", gme_e);
			length = 0;
		}
		else
		{
			// reconstruct info->play_length, from GME source
			// we only want intro + 1 loop, not 2
			length = info->length;
			if (length <= 0)
			{
				length = info->intro_length + info->loop_length; // intro + 1 loop
				if (length <= 0)
					length = 150 * 1000; // 2.5 minutes
			}
		}

		gme_free_info(info);
		return max(length, 0);
	}
	else
#endif
	if (!music || I_SongType() == MU_MOD || I_SongType() == MU_MID)
		return 0;
	else
	{
		// VERY IMPORTANT to set your LENGTHMS= in your song files, folks!
		// SDL mixer can't read music length itself.
		length = (UINT32)(song_length*1000);
		if (!length)
			CONS_Debug(DBG_DETAILED, "Getting music length: music is missing LENGTHMS= tag. Needed for seeking.\n");
		return length;
	}
}

boolean I_SetSongLoopPoint(UINT32 looppoint)
{
	if (!music || I_SongType() == MU_GME || I_SongType() == MU_MOD || I_SongType() == MU_MID || !is_looping)
		return false;
	else
	{
		UINT32 length = I_GetSongLength();

		if (length > 0)
			looppoint %= length;

		loop_point = max((float)(looppoint / 1000.0L), 0);
		return true;
	}
}

UINT32 I_GetSongLoopPoint(void)
{
#ifdef HAVE_LIBGME
	if (gme)
	{
		INT32 looppoint;
		gme_info_t *info;
		gme_err_t gme_e = gme_track_info(gme, &info, current_track);

		if (gme_e != NULL)
		{
			CONS_Alert(CONS_ERROR, "GME error: %s\n", gme_e);
			looppoint = 0;
		}
		else
			looppoint = info->intro_length > 0 ? info->intro_length : 0;

		gme_free_info(info);
		return max(looppoint, 0);
	}
	else
#endif
	if (!music || I_SongType() == MU_MOD || I_SongType() == MU_MID)
		return 0;
	else
		return (UINT32)(loop_point * 1000);
}

boolean I_SetSongPosition(UINT32 position)
{
	UINT32 length;
#ifdef HAVE_LIBGME
	if (gme)
	{
		// this is unstable, so fail silently
		return true;
		// this isn't required technically, but GME thread-locks for a second
		// if you seek too high from the counter
		// length = I_GetSongLength();
		// if (length)
		// 	position = get_adjusted_position(position);

		// SDL_LockAudio();
		// gme_err_t gme_e = gme_seek(gme, position);
		// SDL_UnlockAudio();

		// if (gme_e != NULL)
		// {
		// 	CONS_Alert(CONS_ERROR, "GME error: %s\n", gme_e);
		// 	return false;
		// }
		// else
		// 	return true;
	}
	else
#endif
	if (!music || I_SongType() == MU_MID)
		return false;
	else if (I_SongType() == MU_MOD)
		return Mix_SetMusicPosition(position); // Goes by channels
	else
	{
		// Because SDL mixer can't identify song length, if you have
		// a position input greater than the real length, then
		// music_bytes becomes inaccurate.

		length = I_GetSongLength(); // get it in MS
		if (length)
			position = get_adjusted_position(position);

		Mix_RewindMusic(); // needed for mp3
		if(Mix_SetMusicPosition((float)(position/1000.0L)) == 0)
			music_bytes = position/1000.0L*mixrate*4.0L; // 4-byte length (see I_GetSongPosition)
		else
			// NOTE: This block fires on incorrect song format,
			// NOT if position input is greater than song length.
			music_bytes = 0;

		return true;
	}
}

UINT32 I_GetSongPosition(void)
{
#ifdef HAVE_LIBGME
	if (gme)
	{
		INT32 position = gme_tell(gme);

		gme_info_t *info;
		gme_err_t gme_e = gme_track_info(gme, &info, current_track);

		if (gme_e != NULL)
		{
			CONS_Alert(CONS_ERROR, "GME error: %s\n", gme_e);
			return position;
		}
		else
		{
			// adjust position, since GME's counter keeps going past loop
			if (info->length > 0)
				position %= info->length;
			else if (info->intro_length + info->loop_length > 0)
				position = position >= (info->intro_length + info->loop_length) ? (position % info->loop_length) : position;
			else
				position %= 150 * 1000; // 2.5 minutes
		}

		gme_free_info(info);
		return max(position, 0);
	}
	else
#endif
	if (!music || I_SongType() == MU_MID)
		return 0;
	else
		return music_bytes/(long double)mixrate*1000.0L/4;
		// 4 = byte length for 16-bit samples (AUDIO_S16SYS), stereo (2-channel)
		// This is hardcoded in I_StartupSound. Other formats for factor:
		// 8M: 1 | 8S: 2 | 16M: 2 | 16S: 4
}

/// ------------------------
/// Music Playback
/// ------------------------

#ifdef _WII
// Where a song says it loops: the first LOOPPOINT= or LOOPMS= in its lump
// that gives something other than zero, zero if there is none. The game
// looks for that when it starts the song, one strncmp for every byte: a
// song that has no such tag is gone through to its end, three megabytes
// and 35 ms in the middle of the tic that starts a race's music, half a
// second after GO (the twenty-eighth build's log, every race). The same
// search, stopping only at the bytes that can begin it.
static float song_findloop(const char *data, size_t len)
{
	const char *key1 = "LOOP";
	const char *key2 = "POINT=";
	const char *key3 = "MS=";
	const size_t key1len = strlen(key1);
	const size_t key2len = strlen(key2);
	const size_t key3len = strlen(key3);
	const char *end = data + len;
	const char *p = data;
	float loop = 0.0f;

	while (p < end)
	{
		p = memchr(p, key1[0], (size_t)(end - p));
		if (!p)
			break;

		if (!strncmp(p, key1, key1len))
		{
			p += key1len; // skip LOOP
			if (!strncmp(p, key2, key2len)) // is it LOOPPOINT=?
			{
				p += key2len; // skip POINT=
				loop = (float)((44.1L+atoi(p)) / 44100.0L);
			}
			else if (!strncmp(p, key3, key3len)) // is it LOOPMS=?
			{
				p += key3len; // skip MS=
				loop = (float)(atoi(p) / 1000.0L);
			}
		}

		if (fpclassify(loop) != FP_ZERO) // Got what we needed
			break;
		p++;
	}
	return loop;
}

// And the answers for the songs a level is going to play, found while it
// was loaded (I_SongLoopAhead, from S_PrecacheLevelMusic). A lump is known
// again by where it is, how long it is and a few of its bytes: the zone may
// have put another one in the same place since.
#define LOOPSKNOWN 6

static struct
{
	const char *data;
	size_t len;
	UINT32 mark;
	float loop;
} loopsknown[LOOPSKNOWN];
static size_t loopsnext = 0;

static UINT32 song_mark(const char *data, size_t len)
{
	const size_t step = len/16;
	UINT32 mark = 0;
	size_t i;

	for (i = 0; i < 16 && step; i++)
		mark = mark*31 + (UINT8)data[i*step + step/2];
	return mark;
}

static boolean song_loopknown(const char *data, size_t len, float *loop)
{
	size_t i;

	for (i = 0; i < LOOPSKNOWN; i++)
		if (loopsknown[i].data == data && loopsknown[i].len == len && len
			&& loopsknown[i].mark == song_mark(data, len))
		{
			*loop = loopsknown[i].loop;
			return true;
		}
	return false;
}

void I_SongLoopAhead(const char *data, size_t len)
{
	float loop;

	if (!data || !len || song_loopknown(data, len, &loop))
		return;

	loopsknown[loopsnext].data = data;
	loopsknown[loopsnext].len = len;
	loopsknown[loopsnext].mark = song_mark(data, len);
	loopsknown[loopsnext].loop = song_findloop(data, len);
	loopsnext = (loopsnext + 1) % LOOPSKNOWN;
}
#endif

boolean I_LoadSong(char *data, size_t len)
{
#ifndef _WII
	const char *key1 = "LOOP";
	const char *key2 = "POINT=";
	const char *key3 = "MS=";
	const size_t key1len = strlen(key1);
	const size_t key2len = strlen(key2);
	const size_t key3len = strlen(key3);

	char *p = data;
#endif
	SDL_RWops *rw;

	if (music
#ifdef HAVE_LIBGME
		|| gme
#endif
	)
		I_UnloadSong();

	// always do this whether or not a music already exists
	var_cleanup();

#ifdef HAVE_LIBGME
	if ((UINT8)data[0] == 0x1F
		&& (UINT8)data[1] == 0x8B)
	{
#ifdef HAVE_ZLIB
		UINT8 *inflatedData;
		size_t inflatedLen;
		z_stream stream;
		int zErr; // Somewhere to handle any error messages zlib tosses out

		memset(&stream, 0x00, sizeof (z_stream)); // Init zlib stream
		// Begin the inflation process
		inflatedLen = *(UINT32 *)(data + (len-4)); // Last 4 bytes are the decompressed size, typically
		inflatedData = (UINT8 *)Z_Calloc(inflatedLen, PU_MUSIC, NULL); // Make room for the decompressed data
		stream.total_in = stream.avail_in = len;
		stream.total_out = stream.avail_out = inflatedLen;
		stream.next_in = (UINT8 *)data;
		stream.next_out = inflatedData;

		zErr = inflateInit2(&stream, 32 + MAX_WBITS);
		if (zErr == Z_OK) // We're good to go
		{
			zErr = inflate(&stream, Z_FINISH);
			if (zErr == Z_STREAM_END) {
				// Run GME on new data
				if (!gme_open_data(inflatedData, inflatedLen, &gme, 44100))
				{
					Z_Free(inflatedData); // GME supposedly makes a copy for itself, so we don't need this lying around
					return true;
				}
			}
			else
				CONS_Alert(CONS_ERROR, "Encountered %s when running inflate: %s\n", get_zlib_error(zErr), stream.msg);
			(void)inflateEnd(&stream);
		}
		else // Hold up, zlib's got a problem
			CONS_Alert(CONS_ERROR, "Encountered %s when running inflateInit: %s\n", get_zlib_error(zErr), stream.msg);
		Z_Free(inflatedData); // GME didn't open jack, but don't let that stop us from freeing this up
		return false;
#else
		CONS_Alert(CONS_ERROR,"Cannot decompress VGZ; no zlib support\n");
		return false;
#endif
	}
	else if (!gme_open_data(data, len, &gme, 44100))
		return true;
#endif

	rw = SDL_RWFromMem(data, len);
	if (rw != NULL)
	{
		music = Mix_LoadMUS_RW(rw, 1);
	}
	if (!music)
	{
		CONS_Alert(CONS_ERROR, "Mix_LoadMUS_RW: %s\n", Mix_GetError());
		return false;
	}

	// Find the OGG loop point.
	loop_point = 0.0f;
	song_length = 0.0f;

#ifdef _WII
	if (!song_loopknown(data, len, &loop_point))
		loop_point = song_findloop(data, len);
#else
	while ((UINT32)(p - data) < len)
	{
		if (fpclassify(loop_point) == FP_ZERO && !strncmp(p, key1, key1len))
		{
			p += key1len; // skip LOOP
			if (!strncmp(p, key2, key2len)) // is it LOOPPOINT=?
			{
				p += key2len; // skip POINT=
				loop_point = (float)((44.1L+atoi(p)) / 44100.0L); // LOOPPOINT works by sample count.
				// because SDL_Mixer is USELESS and can't even tell us
				// something simple like the frequency of the streaming music,
				// we are unfortunately forced to assume that ALL MUSIC is 44100hz.
				// This means a lot of tracks that are only 22050hz for a reasonable downloadable file size will loop VERY badly.
			}
			else if (!strncmp(p, key3, key3len)) // is it LOOPMS=?
			{
				p += key3len; // skip MS=
				loop_point = (float)(atoi(p) / 1000.0L); // LOOPMS works by real time, as miliseconds.
				// Everything that uses LOOPMS will work perfectly with SDL_Mixer.
			}
		}

		if (fpclassify(loop_point) != FP_ZERO) // Got what we needed
			break;
		else // continue searching
			p++;
	}
#endif
	return true;
}

void I_UnloadSong(void)
{
	I_StopSong();

#ifdef HAVE_LIBGME
	if (gme)
	{
		gme_delete(gme);
		gme = NULL;
	}
#endif
	if (music)
	{
		Mix_FreeMusic(music);
		music = NULL;
	}
}

boolean I_PlaySong(boolean looping)
{
#ifdef HAVE_LIBGME
	if (gme)
	{
		gme_equalizer_t eq = {GME_TREBLE, GME_BASS, 0,0,0,0,0,0,0,0};
		gme_set_equalizer(gme, &eq);
		gme_start_track(gme, 0);
		current_track = 0;
		Mix_HookMusic(mix_gme, gme);
		return true;
	}
	else
#endif
	if (!music)
		return false;

	if (fpclassify(song_length) == FP_ZERO && (I_SongType() == MU_OGG || I_SongType() == MU_MP3 || I_SongType() == MU_FLAC))
		CONS_Debug(DBG_DETAILED, "This song is missing a LENGTHMS= tag! Required to make seeking work properly.\n");

	if (I_SongType() != MU_MOD && I_SongType() != MU_MID && Mix_PlayMusic(music, 0) == -1)
	{
		CONS_Alert(CONS_ERROR, "Mix_PlayMusic: %s\n", Mix_GetError());
		return false;
	}
	else if ((I_SongType() == MU_MOD || I_SongType() == MU_MID) && Mix_PlayMusic(music, looping ? -1 : 0) == -1) // if MOD, loop forever
	{
		CONS_Alert(CONS_ERROR, "Mix_PlayMusic: %s\n", Mix_GetError());
		return false;
	}

	is_looping = looping;

	I_SetMusicVolume(music_volume);

	if (I_SongType() != MU_MOD && I_SongType() != MU_MID)
		Mix_HookMusicFinished(music_loop); // don't bother counting if MOD

	if(I_SongType() != MU_MOD && I_SongType() != MU_MID && !Mix_RegisterEffect(MIX_CHANNEL_POST, count_music_bytes, NULL, NULL))
		CONS_Alert(CONS_WARNING, "Error registering SDL music position counter: %s\n", Mix_GetError());

	return true;
}

void I_StopSong(void)
{
	I_StopFadingSong();

#ifdef HAVE_LIBGME
	if (gme)
	{
		Mix_HookMusic(NULL, NULL);
		current_track = -1;
	}
#endif
	if (music)
	{
		Mix_UnregisterEffect(MIX_CHANNEL_POST, count_music_bytes);
		Mix_HookMusicFinished(NULL);
		Mix_HaltMusic();
	}

	var_cleanup();
}

void I_PauseSong(void)
{
	if(I_SongType() == MU_MID) // really, SDL Mixer? why can't you pause MIDI???
		return;

	if(I_SongType() != MU_GME && I_SongType() != MU_MOD && I_SongType() != MU_MID)
		Mix_UnregisterEffect(MIX_CHANNEL_POST, count_music_bytes);

	Mix_PauseMusic();
	songpaused = true;
}

void I_ResumeSong(void)
{
	if (I_SongType() == MU_MID)
		return;

	if (I_SongType() != MU_GME && I_SongType() != MU_MOD && I_SongType() != MU_MID)
	{
		while(Mix_UnregisterEffect(MIX_CHANNEL_POST, count_music_bytes) != 0) { }
			// HACK: fixes issue of multiple effect callbacks being registered

		if(music && I_SongType() != MU_MOD && I_SongType() != MU_MID && !Mix_RegisterEffect(MIX_CHANNEL_POST, count_music_bytes, NULL, NULL))
			CONS_Alert(CONS_WARNING, "Error registering SDL music position counter: %s\n", Mix_GetError());
	}

	Mix_ResumeMusic();
	songpaused = false;
}

void I_SetMusicVolume(UINT8 volume)
{
	if (!I_SongPlaying())
		return;

#ifdef _WIN32
	if (I_SongType() == MU_MID)
		// HACK: Until we stop using native MIDI,
		// disable volume changes
		music_volume = 31;
	else
#endif
		music_volume = volume;

	Mix_VolumeMusic(get_real_volume(music_volume));
}

boolean I_SetSongTrack(int track)
{
#ifdef HAVE_LIBGME
	if (current_track == track)
		return false;

	// If the specified track is within the number of tracks playing, then change it
	if (gme)
	{
		SDL_LockAudio();
		if (track >= 0
			&& track < gme_track_count(gme))
		{
			gme_err_t gme_e = gme_start_track(gme, track);
			if (gme_e != NULL)
			{
				CONS_Alert(CONS_ERROR, "GME error: %s\n", gme_e);
				return false;
			}
			current_track = track;
			SDL_UnlockAudio();
			return true;
		}
		SDL_UnlockAudio();
		return false;
	}
	else
#endif
	if (I_SongType() == MU_MOD)
		return !Mix_SetMusicPosition(track);
	(void)track;
	return false;
}

/// ------------------------
/// MUSIC FADING
/// ------------------------

void I_SetInternalMusicVolume(UINT8 volume)
{
	internal_volume = volume;
	if (!I_SongPlaying())
		return;
	Mix_VolumeMusic(get_real_volume(music_volume));
}

void I_StopFadingSong(void)
{
	if (fading_id)
		SDL_RemoveTimer(fading_id);
	is_fading = false;
	fading_source = fading_target = fading_timer = fading_duration = fading_id = 0;
}

boolean I_FadeSongFromVolume(UINT8 target_volume, UINT8 source_volume, UINT32 ms, void (*callback)(void))
{
	INT16 volume_delta;

	source_volume = min(source_volume, 100);
	volume_delta = (INT16)(target_volume - source_volume);

	I_StopFadingSong();

	if (!ms && volume_delta)
	{
		I_SetInternalMusicVolume(target_volume);
		if (callback)
			(*callback)();
		return true;

	}
	else if (!volume_delta)
	{
		if (callback)
			(*callback)();
		return true;
	}

	// Round MS to nearest 10
	// If n - lower > higher - n, then round up
	ms = (ms - ((ms / 10) * 10) > (((ms / 10) * 10) + 10) - ms) ?
		(((ms / 10) * 10) + 10) // higher
		: ((ms / 10) * 10); // lower

	if (!ms)
		I_SetInternalMusicVolume(target_volume);
	else if (source_volume != target_volume)
	{
		fading_id = SDL_AddTimer(10, music_fade, NULL);
		if (fading_id)
		{
			is_fading = true;
			fading_timer = fading_duration = ms;
			fading_source = source_volume;
			fading_target = target_volume;
			fading_callback = callback;

			if (internal_volume != source_volume)
				I_SetInternalMusicVolume(source_volume);
		}
	}

	return is_fading;
}

boolean I_FadeSong(UINT8 target_volume, UINT32 ms, void (*callback)(void))
{
	return I_FadeSongFromVolume(target_volume, internal_volume, ms, callback);
}

boolean I_FadeOutStopSong(UINT32 ms)
{
	return I_FadeSongFromVolume(0, internal_volume, ms, &I_StopSong);
}

boolean I_FadeInPlaySong(UINT32 ms, boolean looping)
{
	if (I_PlaySong(looping))
		return I_FadeSongFromVolume(100, 0, ms, NULL);
	else
		return false;
}
#endif
