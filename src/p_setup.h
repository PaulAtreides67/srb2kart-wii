// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// Copyright (C) 1993-1996 by id Software, Inc.
// Copyright (C) 1998-2000 by DooM Legacy Team.
// Copyright (C) 1999-2018 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  p_setup.h
/// \brief Setup a game, startup stuff

#ifndef __P_SETUP__
#define __P_SETUP__

#include "doomdata.h"
#include "doomstat.h"
#include "r_defs.h"

// map md5, sent to players via PT_SERVERINFO
extern unsigned char mapmd5[16];

// Player spawn spots for deathmatch.
#define MAX_DM_STARTS 64
extern mapthing_t *deathmatchstarts[MAX_DM_STARTS];
extern INT32 numdmstarts, numcoopstarts, numredctfstarts, numbluectfstarts;

extern boolean levelloading;
extern UINT8 levelfadecol;

extern lumpnum_t lastloadedmaplumpnum; // for comparative savegame
//
// MAP used flats lookup table
//
typedef struct
{
	char name[9]; // resource name from wad
	lumpnum_t lumpnum; // lump number of the flat

	// for flat animation
	lumpnum_t baselumpnum;
	INT32 animseq; // start pos. in the anim sequence
	INT32 numpics;
	INT32 speed;
} levelflat_t;

extern size_t numlevelflats;
extern levelflat_t *levelflats;
INT32 P_AddLevelFlat(const char *flatname, levelflat_t *levelflat);
INT32 P_AddLevelFlatRuntime(const char *flatname);
INT32 P_CheckLevelFlat(const char *flatname);

extern size_t nummapthings;
extern mapthing_t *mapthings;

void P_SetupLevelSky(INT32 skynum, boolean global);
#ifdef SCANTHINGS
void P_ScanThings(INT16 mapnum, INT16 wadnum, INT16 lumpnum);
#endif
void P_LoadThingsOnly(void);
boolean P_SetupLevel(boolean skipprecip);
#ifdef _WII
// What reading ahead is made of, as far as time goes
typedef enum
{
	AHEADSTEP_WHOLE, // a texture, or something else that is made in one go
	AHEADSTEP_READ,  // a sound's lump from the card
	AHEADSTEP_OPEN,  // setting up its decoder
	AHEADSTEP_PIECE, // a piece of decoding it
	AHEADSTEP_PATCH, // a picture a texture is made from, from the card
	AHEADSTEP_LUMPPIECE, // a piece of a big picture or floor, from the card
	AHEADSTEP_BAND,  // a band of a big texture's columns put together
	AHEADSTEP_UPLOAD, // a big texture or floor handed to GX
	AHEADSTEP_MUSIC, // a piece of music from the card
	NUMAHEADSTEPS
} aheadstep_t;

boolean P_LoadAheadStep(aheadstep_t step); // is there time for one?
boolean P_LoadAheadInTime(void); // the same for AHEADSTEP_WHOLE
boolean P_LoadAheadInTimeOwn(void); // the same for one of the level's own textures
boolean P_LoadAheadWholeLoad(void); // is this the load itself, not a frame of the level?
UINT32 P_LoadAheadKeepFree(void); // bytes of the heap that reading ahead leaves alone
// once in every frame, with the time the frame is due to end if it has one
boolean P_WiiLoadAheadSlice(precise_t due, boolean hasdue, boolean anyway);
boolean P_WiiLoadsLater(void); // it is being called, and does what P_WiiLoadWanted asks for
void P_WiiLoadWanted(void); // s_sound.c has sounds for it to make
void P_WiiLoadIntoLevelTime(tic_t time);
void P_WiiLoadStage(const char *stage); // a step of loading a level begins: for the log, and for whoever watches
// the REJECT table when parts of it are still on the card (p_sight.c asks)
extern boolean wiirejectlate;
UINT8 P_WiiRejectByte(size_t i);
// a little of what the level's first picture needs, while the tics a load missed are run (d_main.c)
void P_WiiLoadAheadForPicture(UINT32 ms);
boolean P_WiiAtMenus(void); // the intro, the title screen or the menus over it: what they read ahead (p_setup.c)
UINT32 P_WiiMsSince(precise_t since); // milliseconds since then, for the log
#endif
boolean P_AddWadFile(const char *wadfilename);
#ifdef DELFILE
boolean P_DelWadFile(void);
#endif

// WARNING: The following functions should be grouped as follows:
// any amount of PartialAdds followed by MultiSetups until returned true,
// as soon as possible.
UINT16 P_PartialAddWadFile(const char *wadfilename);
// Run a single stage of multisetup, or all of them if fullsetup set.
//   fullsetup true: run everything
//   otherwise
//   stage 0: reload UI graphics (enough for unimportant WADs)
//   stage 1: reload textures
//   stage 2: reload animdefs and run post-setup actions
// returns true if setup finished on this call, false otherwise (always true on fullsetup)
// throws I_Error if called without any partial adds started as a safeguard
boolean P_MultiSetupWadFiles(boolean fullsetup);
// Get the current setup stage.
//   if negative, no PartialAdds done since last MultiSetup
//   if 0, partial adds done but MultiSetup not called yet
//   if positive, setup's partway done
SINT8 P_PartialAddGetStage(void);

boolean P_RunSOC(const char *socfilename);
void P_WriteThings(lumpnum_t lump);
size_t P_PrecacheLevelFlats(void);
void P_AllocMapHeader(INT16 i);

// Needed for NiGHTS
void P_ReloadRings(void);
void P_DeleteGrades(INT16 i);
void P_AddGradesForMare(INT16 i, UINT8 mare, char *gtext);
UINT8 P_GetGrade(UINT32 pscore, INT16 map, UINT8 mare);
UINT8 P_HasGrades(INT16 map, UINT8 mare);
UINT32 P_GetScoreForGrade(INT16 map, UINT8 mare, UINT8 grade);

#endif
