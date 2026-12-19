// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Wii GX driver for the hardware renderer

#ifndef __R_GX_H__
#define __R_GX_H__

#include "hw_drv.h"

// Hardware test build: while a view is drawn the driver reads the EFB back
// into the log once a second, and takes turns at drawing the view in ways
// that tell the causes of a missing world apart.
// Leave this out for a normal build.
//#define GXDIAG

// Keep count of where the time of each frame with a view in it goes, and of
// what the graphics chip says about its own. The sums go into the log when
// a level is left, nothing is written while one is played.
#define GXPROF

// what sdl/i_video.c calls itself
void GXDrv_Surface(INT32 w, INT32 h);
void GXDrv_FinishUpdate(INT32 waitvbl);
void GXDrv_HidePicture(boolean hide); // what is drawn from here on is not put on the TV
// The TV's fields, for a main loop that makes a picture for each (r_gx.c, at vi_fields)
INT32 GXDrv_RefreshRate(void);
boolean GXDrv_FieldSpare(UINT32 *left);
void GXDrv_FieldWait(boolean wait);
boolean GXDrv_SinceField(UINT32 *us);
boolean GXDrv_PicturesPerSecond(double *fps);
// A level's textures are being made before it starts (hw_cache.c),
// not in the middle of a frame
void GXDrv_Precaching(boolean on);
void GXDrv_PrecachingOwn(boolean on);
void GXDrv_TexturesMade(UINT32 *count, UINT32 *bytes); // all of them since the game started
// A level is over: its textures go, the ones marked TF_KEEP stay
INT32 GXDrv_ClearLevelTextures(void);
// The memory the textures have to themselves, see r_gx.c
boolean GXDrv_TexturePool(UINT32 *size, UINT32 *used, UINT32 *outside);
UINT32 GXDrv_TextureRoom(void);
UINT32 GXDrv_LevelBytes(void);
UINT32 GXDrv_TextureBytes(INT32 width, INT32 height, boolean wrapped, boolean half, boolean compressed);
UINT32 GXDrv_MakeTextureRoom(UINT32 bytes, UINT32 minage, boolean kept);
void GXDrv_TexturePoolKept(UINT32 *size, UINT32 *used);
UINT32 GXDrv_TexturesDropped(UINT32 *bytes);
size_t GXDrv_DropOldTextures(void);
// A polygon kept in a display list of its own, drawn from it (hw_main.c,
// "What was drawn, kept"), and the frames GX is done with
UINT32 GXDrv_KeptBytes(FUINT n);
void GXDrv_KeptMake(void *dl, const FOutVector *v, FUINT n);
void GXDrv_DrawKept(FSurfaceInfo *pSurf, const void *dl, FUINT iNumPts, FBITFIELD PolyFlags);
UINT32 GXDrv_FramesDone(void);
void GXDrv_Sync(void);
UINT32 GXDrv_Ticks(void);
UINT32 GXDrv_TicksToNs(UINT64 ticks);
void GXDrv_KeptMoved(void *at, UINT32 bytes);
// Room in it for what a level allocates beyond the memory kept for that (z_zone.c)
void *GXDrv_LevelAlloc(size_t size);
boolean GXDrv_LevelFree(void *p);
boolean GXDrv_LevelHas(const void *p);
#ifdef GXDIAG
const char *GXDrv_DiagLabel(void);
#endif

#ifdef GXPROF
// what the main loop is busy with
enum
{
	GXPROF_OTHER,
	GXPROF_GAME,   // running the game's tics
	GXPROF_DRAW,   // working out and sending what to draw
	GXPROF_GXWAIT, // waiting for the graphics chip to finish the frame
	GXPROF_IDLE,   // waiting for the next tic
	GXPROF_SECTIONS
};

void GXDrv_ProfSection(INT32 section); // from here on the time is this one's
// what a frame that took too long may have been waiting for
void GXDrv_ProfCardRead(size_t size); // a lump was read from the card
void GXDrv_ProfCardSeek(UINT32 us); // and finding where it was took this long
void GXDrv_ProfSoundLoaded(const char *name); // a sound had to be loaded to be played
void GXDrv_ProfViewInWall(void); // a view is drawn from inside a sector with no room in it
const void *GXDrv_ProfBoundTexture(void); // the memory of the texture GX draws with now
void HWR_WiiWallReport(void); // (hw_main.c) the walls that flickered, the views from inside walls
void HWR_WiiWallReset(void); // and forget them, for the next level
void GXDrv_ProfSetBack(UINT32 us); // a pass took the begin of its field for the time, this long ago
void GXDrv_ProfReport(void); // put the sums in the log
void GXDrv_ProfReset(INT32 map); // start again, for this map

// what the drawing (GXPROF_DRAW) is busy with (hw_main.c says)
enum
{
	GXPART_REST,        // the HUD, 2D, and whatever else
	GXPART_SKY,         // the sky behind the view
	GXPART_SKYBOX,      // a skybox's view, all of it
	GXPART_BSP,         // the walk: walls, floors and ceilings, sprites looked at
	GXPART_SPRITES,     // sprites sorted and drawn
	GXPART_TRANSLUCENT, // see-through walls and floors, 3D floors' sides
	GXPARTS
};
void GXDrv_ProfPart(INT32 part); // from here on the drawing's time is this part's

// what the walk did in a frame (hw_main.c counts)
enum
{
	GXCOUNT_NODES,    // BSP nodes gone through
	GXCOUNT_SUBS,     // subsectors gone into
	GXCOUNT_SEGS,     // segs looked at
	GXCOUNT_WALLSEGS, // segs that got to be drawn (HWR_ProcessSeg)
	GXCOUNT_PLANES,   // floors and ceilings drawn
	GXCOUNT_SPRITES,  // sprites drawn
	GXCOUNTS
};
extern UINT32 gxprof_count[GXCOUNTS];
#endif

// the hwdriver_s functions
boolean GXDrv_Init(void);
void GXDrv_SetPalette(RGBA_t *ppal, RGBA_t *pgamma);
void GXDrv_Draw2DLine(F2DCoord *v1, F2DCoord *v2, RGBA_t Color);
void GXDrv_DrawPolygon(FSurfaceInfo *pSurf, FOutVector *pOutVerts, FUINT iNumPts, FBITFIELD PolyFlags);
void GXDrv_SetBlend(FBITFIELD PolyFlags);
void GXDrv_ClearBuffer(FBOOLEAN ColorMask, FBOOLEAN DepthMask, FRGBAFloat *ClearColor);
void GXDrv_SetTexture(FTextureInfo *TexInfo);
void GXDrv_ReadRect(INT32 x, INT32 y, INT32 width, INT32 height, INT32 dst_stride, UINT16 *dst_data);
void GXDrv_GClipRect(INT32 minx, INT32 miny, INT32 maxx, INT32 maxy, float nearclip);
void GXDrv_ClearMipMapCache(void);
void GXDrv_SetSpecialState(hwdspecialstate_t IdState, INT32 Value);
void GXDrv_DrawModel(model_t *model, INT32 frameIndex, float duration, float tics, INT32 nextFrameIndex, FTransform *pos, float scale, UINT8 flipped, FSurfaceInfo *Surface);
void GXDrv_CreateModelVBOs(model_t *model);
void GXDrv_SetTransform(FTransform *stransform);
INT32 GXDrv_GetTextureUsed(void);
void GXDrv_RenderSkyDome(INT32 tex, INT32 texture_width, INT32 texture_height, FTransform transform);
void GXDrv_FlushScreenTextures(void);
void GXDrv_StartScreenWipe(void);
void GXDrv_EndScreenWipe(void);
void GXDrv_DoScreenWipe(void);
void GXDrv_DrawIntermissionBG(void);
void GXDrv_MakeScreenTexture(void);
void GXDrv_MakeScreenFinalTexture(void);
void GXDrv_DrawScreenFinalTexture(int width, int height);
void GXDrv_PostImgRedraw(float points[SCREENVERTS][SCREENVERTS][2]);
boolean GXDrv_LoadShaders(void);
void GXDrv_KillShaders(void);
void GXDrv_SetShader(int shader);
void GXDrv_UnSetShader(void);
void GXDrv_LoadCustomShader(int number, char *shader, size_t size, boolean fragment);
void GXDrv_InitCustomShaders(void);
void GXDrv_StartBatching(void);
void GXDrv_RenderBatches(int *sNumPolys, int *sNumVerts, int *sNumCalls, int *sNumShaders, int *sNumTextures, int *sNumPolyFlags, int *sNumColors);

#endif
