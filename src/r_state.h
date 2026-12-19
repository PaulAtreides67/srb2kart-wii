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
/// \file  r_state.h
/// \brief Refresh/render internal state variables (global)

#ifndef __R_STATE__
#define __R_STATE__

// Need data structure definitions.
#include "d_player.h"
#include "r_data.h"
#include "doomstat.h" // MAXSPLITSCREENPLAYERS

#ifdef __GNUG__
#pragma interface
#endif

//
// Refresh internal data structures, for rendering.
//

// needed for pre rendering (fracs)
typedef struct
{
	fixed_t width;
	fixed_t offset;
	fixed_t topoffset;
	fixed_t height;
} sprcache_t;

extern sprcache_t *spritecachedinfo;

extern lighttable_t *colormaps;
extern UINT8 *encoremap;
#ifdef HASINVERT
extern UINT8 invertmap[256];
#endif

// Boom colormaps.
// Had to put a limit on colormaps :(
#define MAXCOLORMAPS 60

extern size_t num_extra_colormaps;
extern extracolormap_t extra_colormaps[MAXCOLORMAPS];

// for global animation
extern INT32 *texturetranslation;

// Sprites
extern size_t numspritelumps, max_spritelumps;

//
// Lookup tables for map data.
//
extern size_t numsprites;
extern spritedef_t *sprites;

extern size_t numvertexes;
extern vertex_t *vertexes;

extern size_t numsegs;
extern seg_t *segs;

extern size_t numsectors;
extern sector_t *sectors;

extern size_t numsubsectors;
extern subsector_t *subsectors;

extern size_t numnodes;
extern node_t *nodes;

extern size_t numlines;
extern line_t *lines;

extern size_t numsides;
extern side_t *sides;

#ifdef _WII
// When the walls' data last changed, for the hardware renderer's kept walls
// and floors (hw_main.c, "What was drawn, kept"): wiiworldepoch goes up at
// every view drawn, and each change is stamped with it
extern UINT32 wiiworldepoch;
extern UINT32 *wiisidestamp, *wiilinestamp; // per side and line, NULL between levels
extern UINT32 wiisidestampmax, wiilinestampmax; // the last of those, any side's and any line's
extern UINT32 wiitexanimstamp; // a texture animation's frame
extern UINT32 wiiflatanimstamp; // an animated floor's frame
extern UINT32 wiiallstamp; // anything not followed one by one (a net game's state loaded, textures read again)
#define P_WiiSideChanged(sd) do { if (wiisidestamp) wiisidestamp[(sd) - sides] = wiisidestampmax = wiiworldepoch; } while (0)
#define P_WiiLineChanged(ld) do { if (wiilinestamp) wiilinestamp[(ld) - lines] = wiilinestampmax = wiiworldepoch; } while (0)
#define P_WiiAllChanged() (wiiallstamp = wiiworldepoch)

// Compact per-line data for the blockmap walk (P_BlockLinesIterator,
// p_maputl.c), one entry per line, index = ld - lines. Made with the level's
// lines (P_LoadRawLineDefs), NULL between levels. validcount replaces the
// line_t field on Wii (which stays unused); bbox is a copy of line_t's bbox;
// moving is set by Polyobj_addLine for polyobject lines, whose bboxes change
// at run time, so their copy is never used.
typedef struct
{
	size_t validcount; // if == validcount, already checked
	fixed_t bbox[4];
	UINT8 moving; // a polyobject line: always call the function
} wiilinehot_t;
extern wiilinehot_t *wiilinehot;
#define P_WiiLineValid(ld) (wiilinehot[(ld) - lines].validcount)
#endif

//
// POV data.
//
extern fixed_t viewx, viewy, viewz;
extern angle_t viewangle, aimingangle;
extern UINT8 viewssnum; // splitscreen view number
extern boolean viewsky, skyVisible;
extern boolean skyVisiblePerPlayer[MAXSPLITSCREENPLAYERS]; // saved values of skyVisible of each splitscreen player
extern sector_t *viewsector;
extern player_t *viewplayer;
extern UINT8 portalrender;
extern sector_t *portalcullsector;
extern line_t *portalclipline;
extern INT32 portalclipstart, portalclipend;

extern consvar_t cv_allowmlook;
extern consvar_t cv_maxportals;

extern angle_t clipangle;
extern angle_t doubleclipangle;

extern INT32 viewangletox[FINEANGLES/2];
extern angle_t xtoviewangle[MAXVIDWIDTH+1];

extern fixed_t rw_distance;
extern angle_t rw_normalangle;

// angle to line origin
extern angle_t rw_angle1;

#endif
