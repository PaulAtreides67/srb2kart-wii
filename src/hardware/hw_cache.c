// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// Copyright (C) 1993-1996 by id Software, Inc.
// Copyright (C) 1998-2000 by DooM Legacy Team.
// Copyright (C) 1999-2019 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief load and convert graphics to the hardware format

#include "../doomdef.h"

#ifdef HWRENDER
#include "hw_main.h"
#include "hw_glob.h"
#include "hw_drv.h"

#include "../doomstat.h"    //gamemode
#include "../i_video.h"     //rendermode
#include "../r_data.h"
#include "../w_wad.h"
#include "../z_zone.h"
#include "../v_video.h"
#include "../r_draw.h"
#ifdef _WII
#include "../i_system.h"
#include "../p_local.h"
#include "../p_setup.h"
#include "../p_spec.h"
#include "../r_bsp.h"
#include "../r_sky.h"
#include "../r_state.h"
#include "../r_things.h"
#include "../d_netcmd.h" // cv_skin, cv_playercolor
#include "../g_game.h" // players
#include "r_gx.h"
#endif

// Values set after a call to HWR_ResizeBlock()
static INT32 blocksize, blockwidth, blockheight;

INT32 patchformat = GR_TEXFMT_AP_88; // use alpha for holes
INT32 textureformat = GR_TEXFMT_P_8; // use chromakey for hole

#ifdef _WII
// Which of a level's walls and floors are made half as wide and tall
// (TF_WIIHALF), see HWR_WiiLevelTextureBudget: the wall textures by number,
// NULL for none; floors of more texels than this, 0 for none.
static UINT8 *hwr_wiihalf = NULL;
static size_t hwr_wiihalfnum = 0; // (how many hwr_wiihalf has)
static UINT32 hwr_wiihalfabove = 0;
static UINT32 hwr_wiicmprabove = 0; // floors of more texels than this are made compressed (TF_WIICMPR), 0 for none
#define WIIHALF_HALF 1 // hwr_wiihalf[]: TF_WIIHALF
#define WIIHALF_CMPR 2 // TF_WIICMPR

// The thirty-second build crashed here three seconds into a race's title
// card (Boiling Bedrock), making ahead the sprite of the spinning flame
// jets' fire: DFLMB0 in srb2.srb is no picture, it is a piece of a texture
// list ("SKY1", "GFZFLR01F_"; DFLMA0 next to it is broken too). Its width
// read as 19283 and its columns as offsets of a gigabyte, far outside the
// console's memory. MAP37 is the only level with such a flame jet, and its
// flames are frame B for their first tic: the first one that came into view
// would have done the same; making ahead (every frame of a sprite) only got
// there first. So what a patch is made from is checked before anything walks
// its columns (the 11545 sprites, graphics and wall pieces in the game's
// files all pass but these two): every column and every post in it has to lie inside the lump.
// If one does not, the log says which lump it was and what was in it, and
// nothing is drawn for it.

// one pixel wide and nothing in it, as a WAD has it: width, height,
// offsets, where the column is, the end of the column
static UINT8 hwr_nopatch[13] = {1,0, 1,0, 0,0, 0,0, 12,0,0,0, 0xff};

static boolean HWR_WiiPatchFits(const patch_t *patch, size_t size)
{
	const UINT8 *bytes = (const UINT8 *)patch;
	INT32 width, height, x;
	size_t head;

	if (!patch || size < 8)
		return false;
	width = SHORT(patch->width);
	height = SHORT(patch->height);
	if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
		return false;
	head = 8 + 4*(size_t)width;
	if (head > size)
		return false;

	for (x = 0; x < width; x++)
	{
		size_t at = (size_t)(UINT32)LONG(patch->columnofs[x]);

		if (at < head || at >= size)
			return false;
		// a post: where it begins, how long, a byte, the pixels, a byte
		while (bytes[at] != 0xff)
		{
			if (at + 1 >= size)
				return false;
			at += (size_t)bytes[at + 1] + 4;
			if (at >= size)
				return false;
		}
	}
	return true;
}

// The patch, or an empty one in its place when it is not a picture.
// wascached: whether the lump was in the cache before it was asked for
// (said in the log: a lump that is fine on the card and broken in memory
// would be something else again)
patch_t *HWR_WiiCheckPatch(patch_t *patch, UINT16 wad, UINT16 lump, boolean wascached)
{
	static unsigned int tells = 0;
	const size_t size = W_LumpLengthPwad(wad, lump);
	char hex[3*24 + 1];
	size_t i, n;

	if (HWR_WiiPatchFits(patch, size))
		return patch;

	if (tells < 16)
	{
		tells++;
		hex[0] = '\0';
		n = patch ? min(size, 24) : 0;
		for (i = 0; i < n; i++)
			snprintf(hex + 3*i, 4, "%02x ", ((const UINT8 *)patch)[i]);
		W_WiiTellNow(va("Patch: lump %s (number %u) of %s, %s bytes, %s, is not a picture, nothing is drawn for it (%s)\n",
			W_CheckNameForNumPwad(wad, lump), (unsigned)lump, wadfiles[wad]->filename, sizeu1(size),
			wascached ? "it was in the cache already" : "just read from the card", hex));
	}
	return (patch_t *)hwr_nopatch;
}
#endif

// sprite, use alpha and chroma key for hole
static void HWR_DrawPatchInCache(GLMipmap_t *mipmap,
	INT32 pblockwidth, INT32 pblockheight, INT32 blockmodulo,
	INT32 ptexturewidth, INT32 ptextureheight,
	INT32 originx, INT32 originy, // where to draw patch in surface block
	const patch_t *realpatch, INT32 bpp)
{
	INT32 x, x1, x2;
	INT32 col, ncols;
	fixed_t xfrac, xfracstep;
	fixed_t yfrac, yfracstep, position, count;
	fixed_t scale_y;
	RGBA_t colortemp;
	UINT8 *dest;
	const UINT8 *source;
	const column_t *patchcol;
	UINT8 alpha;
	UINT8 *block = mipmap->grInfo.data;
	UINT8 texel;
	UINT16 texelu16;

	x1 = originx;
	x2 = x1 + SHORT(realpatch->width);

	if (x1 < 0)
		x = 0;
	else
		x = x1;

	if (x2 > ptexturewidth)
		x2 = ptexturewidth;

	if (!ptexturewidth)
		return;

	col = x * pblockwidth / ptexturewidth;
	ncols = ((x2 - x) * pblockwidth) / ptexturewidth;

/*
	CONS_Debug(DBG_RENDER, "patch %dx%d texture %dx%d block %dx%d\n", SHORT(realpatch->width),
															SHORT(realpatch->height),
															ptexturewidth,
															textureheight,
															pblockwidth,pblockheight);
	CONS_Debug(DBG_RENDER, "      col %d ncols %d x %d\n", col, ncols, x);
*/

	// source advance
	xfrac = 0;
	if (x1 < 0)
		xfrac = -x1<<FRACBITS;

	xfracstep = (ptexturewidth << FRACBITS) / pblockwidth;
	yfracstep = (ptextureheight<< FRACBITS) / pblockheight;
	if (bpp < 1 || bpp > 4)
		I_Error("HWR_DrawPatchInCache: no drawer defined for this bpp (%d)\n",bpp);

	for (block += col*bpp; ncols--; block += bpp, xfrac += xfracstep)
	{
		INT32 topdelta, prevdelta = -1;
		patchcol = (const column_t *)((const UINT8 *)realpatch
		 + LONG(realpatch->columnofs[xfrac>>FRACBITS]));

		scale_y = (pblockheight << FRACBITS) / ptextureheight;

		while (patchcol->topdelta != 0xff)
		{
			topdelta = patchcol->topdelta;
			if (topdelta <= prevdelta)
				topdelta += prevdelta;
			prevdelta = topdelta;
			source = (const UINT8 *)patchcol + 3;
			count  = ((patchcol->length * scale_y) + (FRACUNIT/2)) >> FRACBITS;
			position = originy + topdelta;

			yfrac = 0;
			//yfracstep = (patchcol->length << FRACBITS) / count;
			if (position < 0)
			{
				yfrac = -position<<FRACBITS;
				count += (((position * scale_y) + (FRACUNIT/2)) >> FRACBITS);
				position = 0;
			}

			position = ((position * scale_y) + (FRACUNIT/2)) >> FRACBITS;

			if (position < 0)
				position = 0;

			if (position + count >= pblockheight)
				count = pblockheight - position;

			dest = block + (position*blockmodulo);
			while (count > 0)
			{
				count--;

				texel = source[yfrac>>FRACBITS];
				alpha = 0xff;

				//Hurdler: not perfect, but better than holes
				if (texel == HWR_PATCHES_CHROMAKEY_COLORINDEX && (mipmap->flags & TF_CHROMAKEYED))
					alpha = 0x00;

					//texel = HWR_CHROMAKEY_EQUIVALENTCOLORINDEX;
				// Lat:  Don't do that, some weirdos still use CYAN on their WALLTEXTURES for translucency :V

				//Hurdler: 25/04/2000: now support colormap in hardware mode
				if (mipmap->colormap)
					texel = mipmap->colormap[texel];

				// hope compiler will get this switch out of the loops (dreams...)
				// gcc do it ! but vcc not ! (why don't use cygwin gcc for win32 ?)
				// Alam: SRB2 uses Mingw, HUGS
				switch (bpp)
				{
					case 2 : texelu16 = (UINT16)((alpha<<8) | texel);
					         memcpy(dest, &texelu16, sizeof(UINT16));
					         break;
					case 3 : colortemp = V_GetColor(texel);
					         memcpy(dest, &colortemp, sizeof(RGBA_t)-sizeof(UINT8));
					         break;
					case 4 : colortemp = V_GetColor(texel);
					         colortemp.s.alpha = alpha;
					         memcpy(dest, &colortemp, sizeof(RGBA_t));
					         break;
					// default is 1
#ifdef _WII
					// Everything is paletted there, a hole is the chromakey
					// colour and nothing else may use it.
					default: if (!alpha)
					             *dest = HWR_PATCHES_CHROMAKEY_COLORINDEX;
					         else if (texel == HWR_PATCHES_CHROMAKEY_COLORINDEX)
					             *dest = HWR_CHROMAKEY_EQUIVALENTCOLORINDEX;
					         else
					             *dest = texel;
					         break;
#else
					default: *dest = texel;
					         break;
#endif
				}

				dest += blockmodulo;
				yfrac += yfracstep;
			}
			patchcol = (const column_t *)((const UINT8 *)patchcol + patchcol->length + 4);
		}
	}
}


// resize the patch
// set : blocksize = blockwidth * blockheight  (no bpp used)
//       blockwidth
//       blockheight
//note :  8bit (1 byte per pixel) palettized format
static void HWR_ResizeBlock(INT32 originalwidth, INT32 originalheight,
	GLTexInfo *grInfo)
{
	//   Build the full textures from patches.
	static const GLlod_t gr_lods[9] =
	{
		GR_LOD_LOG2_256,
		GR_LOD_LOG2_128,
		GR_LOD_LOG2_64,
		GR_LOD_LOG2_32,
		GR_LOD_LOG2_16,
		GR_LOD_LOG2_8,
		GR_LOD_LOG2_4,
		GR_LOD_LOG2_2,
		GR_LOD_LOG2_1
	};

	typedef struct
	{
		GLAspectRatio_t aspect;
		float           max_s;
		float           max_t;
	} booring_aspect_t;

	static const booring_aspect_t gr_aspects[8] =
	{
		{GR_ASPECT_LOG2_1x1, 255, 255},
		{GR_ASPECT_LOG2_2x1, 255, 127},
		{GR_ASPECT_LOG2_4x1, 255,  63},
		{GR_ASPECT_LOG2_8x1, 255,  31},

		{GR_ASPECT_LOG2_1x1, 255, 255},
		{GR_ASPECT_LOG2_1x2, 127, 255},
		{GR_ASPECT_LOG2_1x4,  63, 255},
		{GR_ASPECT_LOG2_1x8,  31, 255}
	};

	INT32     j,k;
	INT32     max,min;

	// size up to nearest power of 2
	blockwidth = 1;
	while (blockwidth < originalwidth)
		blockwidth <<= 1;
	// scale down the original graphics to fit in 2048
	if (blockwidth > 2048)
		blockwidth = 2048;

	// size up to nearest power of 2
	blockheight = 1;
	while (blockheight < originalheight)
		blockheight <<= 1;
	// scale down the original graphics to fit in 2048
	if (blockheight > 2048)
		blockheight = 2048;

	// do the boring LOD stuff.. blech!
	if (blockwidth >= blockheight)
	{
		max = blockwidth;
		min = blockheight;
	}
	else
	{
		max = blockheight;
		min = blockwidth;
	}

	for (k = 2048, j = 0; k > max && j < 8; j++)
		k>>=1;
	grInfo->smallLodLog2 = gr_lods[j];
	grInfo->largeLodLog2 = gr_lods[j];

	for (k = max, j = 0; k > min && j < 4; j++)
		k>>=1;
	// aspect ratio too small for 3Dfx (eg: 8x128 is 1x16 : use 1x8)
	if (j == 4)
	{
		j = 3;
		//CONS_Debug(DBG_RENDER, "HWR_ResizeBlock : bad aspect ratio %dx%d\n", blockwidth,blockheight);
		if (blockwidth < blockheight)
			blockwidth = max>>3;
		else
			blockheight = max>>3;
	}
	if (blockwidth < blockheight)
		j += 4;
	grInfo->aspectRatioLog2 = gr_aspects[j].aspect;

	blocksize = blockwidth * blockheight;

	//CONS_Debug(DBG_RENDER, "Width is %d, Height is %d\n", blockwidth, blockheight);
}


static const INT32 format2bpp[16] =
{
	0, //0
	0, //1
	1, //2  GR_TEXFMT_ALPHA_8
	1, //3  GR_TEXFMT_INTENSITY_8
	1, //4  GR_TEXFMT_ALPHA_INTENSITY_44
	1, //5  GR_TEXFMT_P_8
	4, //6  GR_RGBA
	0, //7
	0, //8
	0, //9
	2, //10 GR_TEXFMT_RGB_565
	2, //11 GR_TEXFMT_ARGB_1555
	2, //12 GR_TEXFMT_ARGB_4444
	2, //13 GR_TEXFMT_ALPHA_INTENSITY_88
	2, //14 GR_TEXFMT_AP_88
};

static UINT8 *MakeBlock(GLMipmap_t *grMipmap)
{
	UINT8 *block;
	INT32 bpp, i;
	UINT16 bu16 = ((0x00 <<8) | HWR_PATCHES_CHROMAKEY_COLORINDEX);

	bpp =  format2bpp[grMipmap->grInfo.format];
	block = Z_Malloc(blocksize*bpp, PU_HWRCACHE, &(grMipmap->grInfo.data));

	switch (bpp)
	{
		case 1: memset(block, HWR_PATCHES_CHROMAKEY_COLORINDEX, blocksize); break;
		case 2:
				// fill background with chromakey, alpha = 0
				for (i = 0; i < blocksize; i++)
					memcpy(block+i*sizeof(UINT16), &bu16, sizeof(UINT16));

				break;
		case 4: memset(block, 0x00, blocksize*sizeof(UINT32)); break;
	}

	return block;
}

#ifdef _WII
// A texture used to be put together a patch at a time, each patch a column
// at a time from top to bottom, into a block a row of which is the width of
// the texture: every texel of a column in a line of the cache of its own,
// and on a 512 wide block the lines of a column fall on a few of the
// cache's sets only, so the next column found none of them still there.
// The thirty-seventh build's log had 153 ms for one 512 x 512 wall. It is
// put together here a band of columns at a time instead, all of its
// patches into the band, which is kept column by column (a column's texels
// one after the other), and the band is then copied into the block a row
// at a time. What ends up in the block is the same.
#define HWR_WIIBANDBYTES 16384
static UINT8 hwr_wiiband[HWR_WIIBANDBYTES] __attribute__((aligned(32)));

// A patch's columns that fall in the block's columns c0 to c1 (not c1), into
// the band: HWR_DrawPatchInCache for 1 byte a texel, with only where the
// texels go changed
static void HWR_WiiDrawPatchBand(UINT8 *band, INT32 c0, INT32 c1,
	INT32 pblockwidth, INT32 pblockheight,
	INT32 ptexturewidth, INT32 ptextureheight,
	INT32 originx, INT32 originy,
	const patch_t *realpatch, const UINT8 *colormap, boolean chromakeyed)
{
	INT32 x, x1, x2, col, ncols, k, kend;
	fixed_t xfrac, xfracstep, yfrac, yfracstep, position, count;
	fixed_t scale_y;

	if (!ptexturewidth || !ptextureheight)
		return;

	x1 = originx;
	x2 = x1 + SHORT(realpatch->width);

	if (x1 < 0)
		x = 0;
	else
		x = x1;

	if (x2 > ptexturewidth)
		x2 = ptexturewidth;

	col = x * pblockwidth / ptexturewidth;
	ncols = ((x2 - x) * pblockwidth) / ptexturewidth;

	// source advance
	xfrac = 0;
	if (x1 < 0)
		xfrac = -x1<<FRACBITS;

	xfracstep = (ptexturewidth << FRACBITS) / pblockwidth;
	yfracstep = (ptextureheight<< FRACBITS) / pblockheight;
	scale_y = (pblockheight << FRACBITS) / ptextureheight;

	// (the block's column col+k is the patch's column xfrac + k*xfracstep)
	k = (c0 > col) ? c0 - col : 0;
	kend = (c1 - col < ncols) ? c1 - col : ncols;
	for (; k < kend; k++)
	{
		UINT8 *column = band + (col + k - c0)*pblockheight;
		INT32 topdelta, prevdelta = -1;
		const column_t *patchcol = (const column_t *)((const UINT8 *)realpatch
		 + LONG(realpatch->columnofs[(xfrac + k*xfracstep)>>FRACBITS]));

		while (patchcol->topdelta != 0xff)
		{
			const UINT8 *source;
			UINT8 *dest;

			topdelta = patchcol->topdelta;
			if (topdelta <= prevdelta)
				topdelta += prevdelta;
			prevdelta = topdelta;
			source = (const UINT8 *)patchcol + 3;
			count  = ((patchcol->length * scale_y) + (FRACUNIT/2)) >> FRACBITS;
			position = originy + topdelta;

			yfrac = 0;
			if (position < 0)
			{
				yfrac = -position<<FRACBITS;
				count += (((position * scale_y) + (FRACUNIT/2)) >> FRACBITS);
				position = 0;
			}

			position = ((position * scale_y) + (FRACUNIT/2)) >> FRACBITS;

			if (position < 0)
				position = 0;

			if (position + count >= pblockheight)
				count = pblockheight - position;

			dest = column + position;
			while (count > 0)
			{
				UINT8 texel = source[yfrac>>FRACBITS];

				count--;
				// a hole is the chromakey colour and nothing else may use it
				if (texel == HWR_PATCHES_CHROMAKEY_COLORINDEX && chromakeyed)
					*dest = HWR_PATCHES_CHROMAKEY_COLORINDEX;
				else
				{
					if (colormap)
						texel = colormap[texel];
					*dest = (texel == HWR_PATCHES_CHROMAKEY_COLORINDEX) ? HWR_CHROMAKEY_EQUIVALENTCOLORINDEX : texel;
				}
				dest++;
				yfrac += yfracstep;
			}
			patchcol = (const column_t *)((const UINT8 *)patchcol + patchcol->length + 4);
		}
	}
}

// Puts the block's columns c0 to c1 (not c1) of the texture together, its
// patches read from the card if they are not in the cache
static void HWR_WiiComposeBands(INT32 texnum, GLTexture_t *grtex, INT32 c0, INT32 c1)
{
	const texture_t *texture = textures[texnum];
	const INT32 bw = grtex->mipmap.width, bh = grtex->mipmap.height;
	const INT32 bandcols = max(1, HWR_WIIBANDBYTES / bh);
	const boolean chromakeyed = (grtex->mipmap.flags & TF_CHROMAKEYED) != 0;
	// what HWR_GenerateTextureBegin filled the block with
	const UINT8 background = chromakeyed ? HWR_PATCHES_CHROMAKEY_COLORINDEX : HWR_CHROMAKEY_EQUIVALENTCOLORINDEX;
	UINT8 *block = grtex->mipmap.grInfo.data;
	INT32 b0, b1, i, r, k;

	if (!block || bh <= 0 || bh*bandcols > HWR_WIIBANDBYTES)
		return;
	if (c1 > bw)
		c1 = bw;

	for (b0 = c0; b0 < c1; b0 = b1)
	{
		b1 = min(b0 + bandcols, c1);
		memset(hwr_wiiband, background, (size_t)((b1 - b0)*bh));

		for (i = 0; i < texture->patchcount; i++)
		{
			const texpatch_t *patch = &texture->patches[i];
			const boolean wascached = W_IsLumpCached(((lumpnum_t)patch->wad << 16) | patch->lump, NULL);
			patch_t *realpatch = W_CacheLumpNumPwad(patch->wad, patch->lump, PU_CACHE);

			HWR_WiiDrawPatchBand(hwr_wiiband, b0, b1, bw, bh, texture->width, texture->height,
				patch->originx, patch->originy,
				HWR_WiiCheckPatch(realpatch, patch->wad, patch->lump, wascached),
				grtex->mipmap.colormap, chromakeyed);
		}

		// into the block, a row at a time
		for (r = 0; r < bh; r++)
		{
			UINT8 *dest = block + r*bw + b0;
			const UINT8 *source = hwr_wiiband + r;

			for (k = 0; k < b1 - b0; k++)
				dest[k] = source[k*bh];
		}
	}
}

// The texture is put together: Z_Unlock does nothing, its patches would
// stay until the level is left, 10MB and more of them in a level with big
// textures, next to the copies GX has. Let go of them.
static void HWR_WiiTexturePatchesDone(INT32 texnum)
{
	const texture_t *texture = textures[texnum];
	INT32 i;

	for (i = 0; i < texture->patchcount; i++)
	{
		const lumpnum_t lumpnum = ((lumpnum_t)texture->patches[i].wad << 16) | texture->patches[i].lump;

		// (the same one may be in it more than once)
		if (W_IsLumpCached(lumpnum, NULL))
			Z_Free(W_CacheLumpNumPwad(texture->patches[i].wad, texture->patches[i].lump, PU_CACHE));
	}
}
#endif

//
// Create a composite texture from patches, adapt the texture size to a power of 2
// height and width for the hardware texture cache.
//
// Everything up to the patches: the block, filled with what is under them,
// and what the texture is.
static UINT8 *HWR_GenerateTextureBegin(INT32 texnum, GLTexture_t *grtex)
{
	UINT8 *block;
	texture_t *texture;
	INT32 i;
	boolean skyspecial = false; //poor hack for Legacy large skies..

	texture = textures[texnum];

	// hack the Legacy skies..
	if (texture->name[0] == 'S' &&
	    texture->name[1] == 'K' &&
	    texture->name[2] == 'Y' &&
	    (texture->name[4] == 0 ||
	     texture->name[5] == 0)
	   )
	{
		skyspecial = true;
		grtex->mipmap.flags = TF_WRAPXY; // don't use the chromakey for sky
	}
	else
		grtex->mipmap.flags = TF_CHROMAKEYED | TF_WRAPXY;

#ifdef _WII
	// (never the sky, which is drawn wider than any wall; it may have
	// become one since the level was loaded)
	if (hwr_wiihalf && (size_t)texnum < hwr_wiihalfnum && hwr_wiihalf[texnum]
		&& texnum != skytexture && texnum != texturetranslation[skytexture])
	{
		if (hwr_wiihalf[texnum] & WIIHALF_HALF)
			grtex->mipmap.flags |= TF_WIIHALF;
		if (hwr_wiihalf[texnum] & WIIHALF_CMPR)
			grtex->mipmap.flags |= TF_WIICMPR;
	}
#endif

	HWR_ResizeBlock (texture->width, texture->height, &grtex->mipmap.grInfo);
	grtex->mipmap.width = (UINT16)blockwidth;
	grtex->mipmap.height = (UINT16)blockheight;
	grtex->mipmap.grInfo.format = textureformat;

	grtex->mipmap.colormap = colormaps;

#ifdef GLENCORE
	if (encoremap)
		grtex->mipmap.colormap += (256*32);
#endif

	block = MakeBlock(&grtex->mipmap);

	if (skyspecial && format2bpp[grtex->mipmap.grInfo.format] == 1)
		memset(block, HWR_CHROMAKEY_EQUIVALENTCOLORINDEX, blocksize); // what follows is for 4 bytes a texel
	else if (skyspecial) //Hurdler: not efficient, but better than holes in the sky (and it's done only at level loading)
	{
		INT32 j;
		RGBA_t col;

		col = V_GetColor(HWR_CHROMAKEY_EQUIVALENTCOLORINDEX);
		for (j = 0; j < blockheight; j++)
		{
			for (i = 0; i < blockwidth; i++)
			{
				block[4*(j*blockwidth+i)+0] = col.s.red;
				block[4*(j*blockwidth+i)+1] = col.s.green;
				block[4*(j*blockwidth+i)+2] = col.s.blue;
				block[4*(j*blockwidth+i)+3] = 0xff;
			}
		}
	}

	grtex->scaleX = 1.0f/(texture->width*FRACUNIT);
	grtex->scaleY = 1.0f/(texture->height*FRACUNIT);
	return block;
}

static void HWR_GenerateTexture(INT32 texnum, GLTexture_t *grtex)
{
	UINT8 *block;
	texture_t *texture = textures[texnum];
	texpatch_t *patch;
	patch_t *realpatch;
	INT32 i;
#ifdef _WII
	// (what it is made from and in is gone again soon, z_zone.c)
	const boolean passing = Z_WiiPassing(true);
#endif

	block = HWR_GenerateTextureBegin(texnum, grtex);

#ifdef _WII
	if (format2bpp[grtex->mipmap.grInfo.format] == 1)
	{
		HWR_WiiComposeBands(texnum, grtex, 0, grtex->mipmap.width);
		HWR_WiiTexturePatchesDone(texnum);
		Z_WiiPassing(passing);
		return;
	}
#endif

	// Composite the columns together.
	for (i = 0, patch = texture->patches; i < texture->patchcount; i++, patch++)
	{
#ifdef _WII
		const boolean wascached = W_IsLumpCached(((lumpnum_t)patch->wad << 16) | patch->lump, NULL);

		realpatch = W_CacheLumpNumPwad(patch->wad, patch->lump, PU_CACHE);
		HWR_DrawPatchInCache(&grtex->mipmap,
		                     blockwidth, blockheight,
		                     blockwidth*format2bpp[grtex->mipmap.grInfo.format],
		                     texture->width, texture->height,
		                     patch->originx, patch->originy,
		                     HWR_WiiCheckPatch(realpatch, patch->wad, patch->lump, wascached),
		                     format2bpp[grtex->mipmap.grInfo.format]);
#else
		realpatch = W_CacheLumpNumPwad(patch->wad, patch->lump, PU_CACHE);
		HWR_DrawPatchInCache(&grtex->mipmap,
		                     blockwidth, blockheight,
		                     blockwidth*format2bpp[grtex->mipmap.grInfo.format],
		                     texture->width, texture->height,
		                     patch->originx, patch->originy,
		                     realpatch,
		                     format2bpp[grtex->mipmap.grInfo.format]);
#endif
#ifdef _WII
		// Z_Unlock does nothing, the patch would stay until the level is
		// left: 10MB and more of them in a level with big textures, next to
		// the copies GX has. Let go of it, unless it is the next one as well.
		if (i + 1 >= texture->patchcount || patch[1].wad != patch->wad || patch[1].lump != patch->lump)
			Z_Free(realpatch);
#else
		Z_Unlock(realpatch);
#endif
	}
	//Hurdler: not efficient at all but I don't remember exactly how HWR_DrawPatchInCache works :(
	if (format2bpp[grtex->mipmap.grInfo.format]==4)
	{
		for (i = 3; i < blocksize*4; i += 4) // blocksize*4 because blocksize doesn't include the bpp
		{
			if (block[i] == 0)
			{
				grtex->mipmap.flags |= TF_TRANSPARENT;
				break;
			}
		}
	}
#ifdef _WII
	Z_WiiPassing(passing);
#endif
}

// patch may be NULL if grMipmap has been initialised already and makebitmap is false
void HWR_MakePatch (patch_t *patch, GLPatch_t *grPatch, GLMipmap_t *grMipmap, boolean makebitmap)
{
	INT32 newwidth, newheight;

	// don't do it twice (like a cache)
	if (grMipmap->width == 0)
	{
		// save the original patch header so that the GLPatch can be casted
		// into a standard patch_t struct and the existing code can get the
		// orginal patch dimensions and offsets.
		// (Left in the byte order of the WAD, that code reads them with SHORT)
		grPatch->width = patch->width;
		grPatch->height = patch->height;
		grPatch->leftoffset = patch->leftoffset;
		grPatch->topoffset = patch->topoffset;

		// resize patch
		HWR_ResizeBlock(SHORT(patch->width), SHORT(patch->height), &grMipmap->grInfo);
		grMipmap->width = (UINT16)blockwidth;
		grMipmap->height = (UINT16)blockheight;

		// no wrap around, no chroma key
		grMipmap->flags = 0;
		// setup the texture info
		grMipmap->grInfo.format = patchformat;
	}
	else
	{
		blockwidth = grMipmap->width;
		blockheight = grMipmap->height;
		blocksize = blockwidth * blockheight;
	}

	Z_Free(grMipmap->grInfo.data);
	grMipmap->grInfo.data = NULL;

	newwidth  = min(SHORT(grPatch->width), blockwidth);
	newheight = min(SHORT(grPatch->height), blockheight);

	if (makebitmap)
	{
		MakeBlock(grMipmap);
		HWR_DrawPatchInCache(grMipmap,
			newwidth, newheight,
			blockwidth*format2bpp[grMipmap->grInfo.format],
			SHORT(grPatch->width), SHORT(grPatch->height),
			0, 0,
			patch,
			format2bpp[grMipmap->grInfo.format]);
	}

	grPatch->max_s = (float)newwidth / (float)blockwidth;
	grPatch->max_t = (float)newheight / (float)blockheight;
}

// =================================================
//             CACHING HANDLING
// =================================================

static size_t gr_numtextures;
static GLTexture_t *gr_textures; // for ALL Doom textures

#ifdef _WII
// Set once all of a level's own textures have been made before it started
// (HWR_PrecacheLevel). What is made after that is worth remembering for the
// next race; without it, that would be everything in the level.
static boolean hwr_notelate = false;

static void HWR_PrecacheForget(void);

// Reading ahead in a level's frames puts a big texture together a band of
// columns to a step (HWR_PrecacheMakeTexture): this is the one under way,
// and the next of its columns. -1 when there is none.
static struct
{
	INT32 texnum;
	INT32 nextcol;
} hwr_wiibanded = {-1, 0};

// a big floor's picture reading ahead read into the cache, for HWR_CacheFlat
static lumpnum_t hwr_aheadflat = LUMPERROR;

// The one under way is to be drawn (HWR_GetTexture), or the textures are let
// go of: all of the rest of it now, or nothing more if its block is gone
static void HWR_WiiBandedFinish(boolean compose)
{
	const INT32 texnum = hwr_wiibanded.texnum;
	GLTexture_t *grtex;
	boolean passing;

	hwr_wiibanded.texnum = -1;
	if (!compose || texnum < 0 || !gr_textures || (size_t)texnum >= gr_numtextures)
		return;
	grtex = &gr_textures[texnum];
	if (grtex->mipmap.downloaded || !grtex->mipmap.grInfo.data)
		return;

	passing = Z_WiiPassing(true);
	HWR_WiiComposeBands(texnum, grtex, hwr_wiibanded.nextcol, grtex->mipmap.width);
	HWR_WiiTexturePatchesDone(texnum);
	Z_WiiPassing(passing);
}

// Another one is to be begun while that one is half made: it is let go of,
// and made whole when it is drawn. (A half made block must never get to GX.)
static void HWR_WiiBandedDrop(void)
{
	const INT32 texnum = hwr_wiibanded.texnum;

	hwr_wiibanded.texnum = -1;
	if (texnum < 0 || !gr_textures || (size_t)texnum >= gr_numtextures)
		return;
	if (!gr_textures[texnum].mipmap.downloaded && gr_textures[texnum].mipmap.grInfo.data)
		Z_Free(gr_textures[texnum].mipmap.grInfo.data); // (that clears it)
}
#endif

#ifdef _WII
// A patch in someone's colours has a GLMipmap_t of its own, found by the
// address of the colour table (HWR_GetMappedPatch). Those tables stay from
// one level to the next now (r_draw.c), and so do these and the textures GX
// has for them: a sprite in a colour looks the same in every level, and
// making the two thousand of them the list knows took 5 MB of card reading
// in the first seconds of every race. What stays must not come out of the
// heap in the middle of a level, where it would lie between what goes: they
// are handed out of one piece taken at the start. One there is no room for,
// or whose table is the level's, is malloc's and goes with the level as all
// of them did.
#define COLORMIPS 4096
static GLMipmap_t *colormips = NULL; // COLORMIPS of them
static GLMipmap_t *colormipfree = NULL; // the ones not handed out, through nextcolormap
static boolean hwr_keeplisted = false; // HWR_FreeTextureCache is asked by a level load

static boolean HWR_ColorMipStays(const GLMipmap_t *mip)
{
	return colormips && mip >= colormips && mip < colormips + COLORMIPS;
}

static GLMipmap_t *HWR_NewColorMip(const UINT8 *colormap)
{
	GLMipmap_t *mip;

	if (colormipfree && R_TranslationStays(colormap))
	{
		mip = colormipfree;
		colormipfree = mip->nextcolormap;
		memset(mip, 0, sizeof (*mip));
		return mip;
	}
	return calloc(1, sizeof (*mip));
}

static void HWR_FreeColorMip(GLMipmap_t *mip)
{
	if (!HWR_ColorMipStays(mip))
	{
		free(mip);
		return;
	}
	mip->nextcolormap = colormipfree;
	colormipfree = mip;
}
#endif

void HWR_InitTextureCache(void)
{
	gr_numtextures = 0;
	gr_textures = NULL;
#ifdef _WII
	if (!colormips)
	{
		size_t i;

		colormips = calloc(COLORMIPS, sizeof (*colormips));
		colormipfree = NULL;
		for (i = COLORMIPS; colormips && i > 0; i--)
		{
			colormips[i - 1].nextcolormap = colormipfree;
			colormipfree = &colormips[i - 1];
		}
	}
#endif
}


// Callback function for HWR_FreeTextureCache.
static void FreeMipmapColormap(INT32 patchnum, void *patch)
{
	GLPatch_t* const pat = patch;
	(void)patchnum; //unused

	// The patch must be valid, obviously
	if (!pat)
		return;

#ifdef _WII
	// The ones GX still has a texture for stay: after a level those are the
	// ones marked to (HWR_LoadMappedPatch, GXDrv_ClearLevelTextures), after
	// anything else none.
	if (pat->mipmap)
	{
		GLMipmap_t **link = &pat->mipmap->nextcolormap;

		while (*link)
		{
			GLMipmap_t *mip = *link;

			if (hwr_keeplisted && mip->downloaded && HWR_ColorMipStays(mip))
			{
				link = &mip->nextcolormap;
				continue;
			}

			*link = mip->nextcolormap;
			if (mip->grInfo.data)
				Z_Free(mip->grInfo.data);
			mip->grInfo.data = NULL;
			HWR_FreeColorMip(mip);
		}
	}
#else

	// The mipmap must be valid, obviously
	while (pat->mipmap)
	{
		// Confusing at first, but pat->mipmap->nextcolormap
		// at the beginning of the loop is the first colormap
		// from the linked list of colormaps.
		GLMipmap_t *next = NULL;

		// No mipmap in this patch, break out of the loop.
		if (!pat->mipmap)
			break;

		// No colormap mipmaps either.
		if (!pat->mipmap->nextcolormap)
			break;

		// Set the first colormap to the one that comes after it.
		next = pat->mipmap->nextcolormap;
		if (!next)
			break;

		pat->mipmap->nextcolormap = next->nextcolormap;

		// Free image data from memory.
		if (next->grInfo.data)
			Z_Free(next->grInfo.data);
		next->grInfo.data = NULL;

		// Free the old colormap mipmap from memory.
		free(next);
	}
#endif
}

#ifdef _WII
// The HUD, the items and the like are the same patches in every level, and
// making some thousands of them again took most of each load. The ones that
// are drawn as they are (HWR_GetPatch) stay with GX from one level to the
// next. (Not the ones in a player's colours: those are found by a table
// that goes with the level.)
//
// From the twenty-second build to the twenty-ninth none stayed: what stays
// lay in the heap between the level's own things and left the memory the
// level gave back in pieces. The textures have memory of their own since
// (r_gx.c), which nothing but they and a big level's overflow is in, so
// they stay again, and all of them: the list had grown to 3700 textures,
// 13 MB, that every load read from the card and made again, four or five
// seconds of it, most of them in the first lap of a net game's race. When
// a level needs the room, what was not shown for longest goes first
// (GXDrv_MakeTextureRoom, GXDrv_TexAlloc, GXDrv_LevelAlloc) and is made
// again when it is next asked for, as it was at every load before.
static INT32 hwr_keptbytes = 0;

// A level is over: let go of its textures
void HWR_ClearLevelTextures(void)
{
	hwr_keptbytes = GXDrv_ClearLevelTextures();
}

// The game goes back to its title screen, and the level it leaves is not
// freed until the next one is loaded: let go of the textures at least, they
// are most of it. What the title and the menus show is made again as it is
// drawn. (The title music is 2.1 MB in one piece, and the twenty-first
// build ended there, out of memory.)
//
// Only when a level has been loaded since the last time: the end of the
// intro and a join that came to nothing go to the title screen as well,
// and what the intro and the menus made ahead of the first race (p_setup.c)
// went with it.
static boolean hwr_levelsince = false;

void HWR_ClearTexturesForTitle(void)
{
	if (!hwr_levelsince)
		return;
	hwr_levelsince = false;

	HWD.pfnClearMipMapCache();
	hwr_keptbytes = 0;
	hwr_notelate = false; // nothing of this is worth remembering for a race
}

// The heap has run out (z_zone.c): the textures that are not on the screen
// can be made again. Returns how many bytes that gave back, in the heap or
// in the textures' own memory.
size_t HWR_DropOldTextures(void)
{
	if (rendermode != render_opengl)
		return 0;
	return GXDrv_DropOldTextures();
}
#endif

void HWR_FreeTextureCache(void)
{
	INT32 i;
	// free references to the textures
#ifdef _WII
	HWR_WiiBandedFinish(false); // (its block is freed below)
	hwr_aheadflat = LUMPERROR;
	free(hwr_wiihalf);
	hwr_wiihalf = NULL;
	hwr_wiihalfnum = 0;
	hwr_wiihalfabove = hwr_wiicmprabove = 0;

	// (the ones that stay are not among what is freed below: a patch's
	// first mipmap is neither a wall's nor a coloured copy)
	if (hwr_keeplisted)
		HWR_ClearLevelTextures();
	else
#endif
	HWD.pfnClearMipMapCache();

	// free all hardware-converted graphics cached in the heap
	// our gool is only the textures since user of the texture is the texture cache
	Z_FreeTags(PU_HWRCACHE, PU_HWRCACHE);
	Z_FreeTags(PU_HWRCACHE_UNLOCKED, PU_HWRCACHE_UNLOCKED);

	// Alam: free the Z_Blocks before freeing it's users

	// free all patch colormaps after each level: must be done after ClearMipMapCache!
	for (i = 0; i < numwadfiles; i++)
		M_AATreeIterate(wadfiles[i]->hwrcache, FreeMipmapColormap);

	// now the heap don't have any 'user' pointing to our
	// texturecache info, we can free it
	if (gr_textures)
		free(gr_textures);
	gr_textures = NULL;
	gr_numtextures = 0;
}

void HWR_PrepLevelCache(size_t pnumtextures)
{
	// problem: the mipmap cache management hold a list of mipmaps.. but they are
	//           reallocated on each level..
	//sub-optimal, but 1) just need re-download stuff in hardware cache VERY fast
	//   2) sprite/menu stuff mixed with level textures so can't do anything else

	// we must free it since numtextures changed
#ifdef _WII
	hwr_keeplisted = true;
	HWR_FreeTextureCache();
	hwr_keeplisted = false;
	hwr_notelate = false;
	hwr_levelsince = true;
	HWR_PrecacheForget();
#else
	HWR_FreeTextureCache();
#endif

	gr_numtextures = pnumtextures;
	gr_textures = calloc(pnumtextures, sizeof (*gr_textures));
	if (gr_textures == NULL)
		I_Error("HWR_PrepLevelCache: can't alloc gr_textures");
}

#ifdef _WII
// --------------------------------------------------------------------------
// Levels with more big walls and floors than the textures' memory holds
// --------------------------------------------------------------------------

// MAP59 (Opulence) of the thirty-eighth build's log has walls and floors of
// 21.6 MB as GX holds them, seven of them 1024 by 1024 or bigger, in a
// memory of 22.5 MB that the sprites, the HUD and a megabyte of the level's
// own blocks share. So every lap let go of what the last one had shown and
// made it again: 2478 textures (31 MB) let go of in one race, 24 MB read
// from the card while it ran, frames of 230-320 ms each time the kart came
// back to one of the big ones (a megabyte read from the card for it) and
// 45-65 ms for the smaller paintings. Four of the 108 levels have more than
// the memory holds (MAP59, MAP12, MAP58, MAPH8), a few more come close.
//
// On those the biggest walls and floors are made compressed (fortieth build,
// r_gx.c: half the memory, at their full size), the biggest first and only
// as many as it takes to fit. If even all of them do not, the biggest are
// made half as wide and tall as well, a quarter of the memory again (down to
// HALFLEAST texels). The rest of the level, the sky and every other level
// look as before.

// What is left of the level's part of the textures' memory for the rest of
// what a level shows that does not stay from level to level: the sprites
// and pictures the list does not have (a few hundred KB a race in the
// fortieth build's logs). The list's textures are in the other part, and
// none of that counts: what it has free after a level that let go of some
// of them is made full again in the race (MAP32 of that log, 3.4 MB). Up to
// the fortieth build
// the room was the whole memory less 5 MB for those: MAP40 was said to have
// 9788 KB for 8403 KB of walls and floors, while the part that stays held
// 10.5 MB of the list's textures and the level's own blocks 7.6 MB of the
// rest, so 2442 textures (17 MB) were let go of and made again in the race,
// frames of 50-158 ms.
#define HALFKEEPROOM (3u<<19)
// Walls and floors of this many texels or fewer are never halved. Over 512 by
// 512 at first (thirty-ninth build); MAP31 has none that big and still
// needed 11 MB of walls with 7 MB of room, so they went and came back every
// lap (3756 textures let go of, frames of 45-156 ms). Down to 256 by 128 now,
// the biggest still first and only as many as it takes.
#define HALFLEAST (128*128)

// What the level's own blocks in the textures' memory may still grow by in
// the race once the room the load leaves (z_zone.c, LEVELMEM_KEEP) is taken
#define HALFGROWTH (512u<<10)

// Compressed (CMPR, see r_gx.c) first, the biggest first: half the memory
// of a paletted texture at the same size. Only those with no holes can be,
// and none of this many texels or fewer.
#define CMPRLEAST (64*64)
// Nor over this many: one of 1024 by 1024 compressed while a race runs would
// hold it up for a good part of a second (my estimate, a PC's time scaled
// to this processor, not measured). Those are made at half size, as before.
#define CMPRMOST (512*512)

typedef struct
{
	UINT32 texels; // of its block
	UINT32 count; // 1 for walls, the frames for an animated floor
	UINT32 full, cmpr, half, cmprhalf; // bytes as it is, compressed, at half size, both (all frames)
	boolean holes; // can't be compressed
} halfitem_t;

static int HWR_CompareHalf(const void *a, const void *b)
{
	const halfitem_t *one = a, *other = b;

	if (one->texels != other->texels)
		return (one->texels > other->texels) ? -1 : 1;
	return 0;
}

// The block a wall texture is made in, as HWR_ResizeBlock has it (without
// setting what that sets): powers of two, up to 2048, no flatter than 8 to 1
static void HWR_WiiBlockOf(INT32 width, INT32 height, INT32 *bw, INT32 *bh)
{
	INT32 w = 1, h = 1, most, least, k, j;

	while (w < width)
		w <<= 1;
	while (h < height)
		h <<= 1;
	w = min(w, 2048);
	h = min(h, 2048);
	most = max(w, h);
	least = min(w, h);
	for (k = most, j = 0; k > least && j < 4; j++)
		k >>= 1;
	if (j == 4)
	{
		if (w < h)
			w = most>>3;
		else
			h = most>>3;
	}
	*bw = w;
	*bh = h;
}

// A floor's side, as HWR_CacheFlat has it
static INT32 HWR_WiiFlatSide(lumpnum_t lumpnum)
{
	switch (W_LumpLength(lumpnum))
	{
		case 4194304: return 2048;
		case 1048576: return 1024;
		case 262144: return 512;
		case 65536: return 256;
		case 16384: return 128;
		case 1024: return 32;
		default: return 64;
	}
}

void HWR_WiiLevelTextureBudget(void)
{
	UINT32 *used = NULL, *sky = NULL;
	halfitem_t *items = NULL;
	size_t numitems = 0, maxitems, i;
	UINT32 poolsize = 0, keptsize = 0, need = 0, room = 0, flatpics = 0;
	UINT32 cmprabove = UINT32_MAX, halfabove = UINT32_MAX; // texels; none
	UINT32 cmprsaved = 0, cmprcount = 0, halfsaved = 0, halfcount = 0;
	INT32 bw, bh, k;

	free(hwr_wiihalf);
	hwr_wiihalf = NULL;
	hwr_wiihalfnum = 0;
	hwr_wiihalfabove = hwr_wiicmprabove = 0;

	if (rendermode != render_opengl || !gr_textures || !GXDrv_TexturePool(&poolsize, NULL, NULL))
		return;

	for (i = 0; i < numlevelflats; i++)
		flatpics += (levelflats[i].speed && levelflats[i].numpics > 0) ? (UINT32)levelflats[i].numpics : 1;
	maxitems = gr_numtextures + flatpics;

	used = malloc(gr_numtextures * sizeof (*used));
	sky = malloc(gr_numtextures * sizeof (*sky));
	items = malloc(maxitems * sizeof (*items));
	hwr_wiihalf = calloc(gr_numtextures, 1);
	if (!used || !sky || !items || !hwr_wiihalf)
	{
		free(hwr_wiihalf);
		hwr_wiihalf = NULL;
		goto done; // (then it is as it always was)
	}
	hwr_wiihalfnum = gr_numtextures;

	// The walls the level has (and every frame of an animated one), the
	// sky's frames apart
	memset(used, 0xff, gr_numtextures * sizeof (*used));
	memset(sky, 0xff, gr_numtextures * sizeof (*sky));
	for (i = 0; i < numsides; i++)
	{
		INT32 tex[3];

		tex[0] = sides[i].toptexture;
		tex[1] = sides[i].midtexture;
		tex[2] = sides[i].bottomtexture;
		for (k = 0; k < 3; k++)
			if (tex[k] > 0 && (size_t)tex[k] < gr_numtextures)
				used[tex[k]] = 0;
	}
	P_NearAnimatedTextures(used, gr_numtextures);
	if (skytexture > 0 && (size_t)skytexture < gr_numtextures)
	{
		sky[skytexture] = 0;
		P_NearAnimatedTextures(sky, gr_numtextures);
	}

	for (i = 1; i < gr_numtextures; i++)
	{
		halfitem_t *item = &items[numitems];

		if (used[i] == UINT32_MAX && sky[i] == UINT32_MAX)
			continue;
		HWR_WiiBlockOf(textures[i]->width, textures[i]->height, &bw, &bh);
		item->full = GXDrv_TextureBytes(bw, bh, true, false, false);
		need += item->full;
		if (sky[i] == UINT32_MAX && (UINT32)(bw*bh) > CMPRLEAST)
		{
			item->texels = (UINT32)(bw*bh);
			item->count = 1;
			item->cmpr = GXDrv_TextureBytes(bw, bh, true, false, true);
			item->half = GXDrv_TextureBytes(bw, bh, true, true, false);
			item->cmprhalf = GXDrv_TextureBytes(bw, bh, true, true, true);
			item->holes = textures[i]->holes || (UINT32)(bw*bh) > CMPRMOST; // (can't, or won't, be compressed)
			numitems++;
		}
	}

	// The floors and ceilings
	for (i = 0; i < numlevelflats && numitems < maxitems; i++)
	{
		const levelflat_t *flat = &levelflats[i];
		const INT32 count = (flat->speed && flat->numpics > 0) ? flat->numpics : 1;
		const lumpnum_t lump = flat->speed ? flat->baselumpnum : flat->lumpnum;
		halfitem_t *item = &items[numitems];
		INT32 side;

		if ((INT32)i == skyflatnum || lump == LUMPERROR)
			continue;
		side = HWR_WiiFlatSide(lump);
		item->full = GXDrv_TextureBytes(side, side, true, false, false) * (UINT32)count;
		need += item->full;
		if ((UINT32)(side*side) > CMPRLEAST)
		{
			item->texels = (UINT32)(side*side);
			item->count = (UINT32)count;
			item->cmpr = GXDrv_TextureBytes(side, side, true, false, true) * (UINT32)count;
			item->half = GXDrv_TextureBytes(side, side, true, true, false) * (UINT32)count;
			item->cmprhalf = GXDrv_TextureBytes(side, side, true, true, true) * (UINT32)count;
			item->holes = (UINT32)(side*side) > CMPRMOST;
			numitems++;
		}
	}

	GXDrv_TexturePoolKept(&keptsize, NULL);
	keptsize = min(keptsize, poolsize);
	room = (poolsize - keptsize) - min(poolsize - keptsize, GXDrv_LevelBytes() + HALFGROWTH + HALFKEEPROOM);
	if (need <= room || !numitems)
		goto done;

	// Compressed, the biggest first, all of one size at once, until it fits
	qsort(items, numitems, sizeof (*items), HWR_CompareHalf);
	for (i = 0; i < numitems; )
	{
		const UINT32 texels = items[i].texels;

		for (; i < numitems && items[i].texels == texels; i++)
			if (!items[i].holes)
			{
				cmprsaved += items[i].full - items[i].cmpr;
				cmprcount += items[i].count;
			}
		cmprabove = texels - 1;
		if (need - cmprsaved <= room)
			break;
	}

	// Then, if even that does not fit, the biggest at half size as well
	// (compressed or not, as they are by now)
	if (need - cmprsaved > room)
	{
		for (i = 0; i < numitems; )
		{
			const UINT32 texels = items[i].texels;

			if (texels <= HALFLEAST)
				break;
			for (; i < numitems && items[i].texels == texels; i++)
			{
				const boolean cmpr = !items[i].holes && items[i].texels > cmprabove;

				halfsaved += cmpr ? items[i].cmpr - items[i].cmprhalf : items[i].full - items[i].half;
				halfcount += items[i].count;
			}
			halfabove = texels - 1;
			if (need - cmprsaved - halfsaved <= room)
				break;
		}
	}

	// (every wall that big, the ones a switch or a trigger puts up later too;
	// r_gx.c makes one with holes paletted after all)
	if (cmprabove != UINT32_MAX)
		hwr_wiicmprabove = cmprabove;
	if (halfabove != UINT32_MAX)
		hwr_wiihalfabove = halfabove;
	for (i = 1; i < gr_numtextures; i++)
		if (sky[i] == UINT32_MAX)
		{
			HWR_WiiBlockOf(textures[i]->width, textures[i]->height, &bw, &bh);
			hwr_wiihalf[i] = (((UINT32)(bw*bh) > halfabove) ? WIIHALF_HALF : 0)
				| (((UINT32)(bw*bh) > cmprabove && (UINT32)(bw*bh) <= CMPRMOST) ? WIIHALF_CMPR : 0);
		}

done:
	I_OutputMsg("Textures: the level's walls and floors take %u KB, %u KB are there for them; ",
		(unsigned)(need>>10), (unsigned)(room>>10));
	if (cmprabove != UINT32_MAX)
	{
		I_OutputMsg("the %u biggest (over %u texels) are compressed, %u KB less",
			(unsigned)cmprcount, (unsigned)cmprabove, (unsigned)(cmprsaved>>10));
		if (halfabove != UINT32_MAX)
			I_OutputMsg(", and the %u biggest (over %u texels) made at half size, %u KB less again",
				(unsigned)halfcount, (unsigned)halfabove, (unsigned)(halfsaved>>10));
		I_OutputMsg("\n");
	}
	else
		I_OutputMsg("they are made as they are\n");
	free(used);
	free(sky);
	free(items);
}
#endif

#ifdef _WII
// --------------------------------------------------------------------------
// Make what a level is going to show before it starts
// --------------------------------------------------------------------------

// A texture is read from the card and built when it is first drawn, which
// for a big one holds the game up long enough to be felt, and that happened
// all through the first lap of every race. So the level's walls, floors and
// the sprites of what stands in it are made while it is loaded instead.

// How much memory that leaves alone. What doesn't fit is made when it is
// first seen, as everything was before. The heap's share is
// P_LoadAheadKeepFree(); this much is left of the memory the textures have
// to themselves (r_gx.c), for what turns up in the race. What is made
// beyond it there pushes out what has not been seen for longest.
#define PRECACHE_KEEPROOM (3<<20)
#define PRECACHE_KEEPSHOWN (30*60)
#define PRECACHE_KEEPLISTED (1<<20)
#define PRECACHE_KEEPHEAP (1<<20)

static boolean HWR_PrecacheMemory(boolean own)
{
	// (Quick: counting the free memory anew walks through every free piece
	// of it, about 3 ms in the middle of a race. Asked before each of 23000
	// textures, that was three quarters of the time the twenty-first build
	// spent reading ahead, and the reading never got done.)
	// (With memory kept apart for what a level allocates, making a texture
	// asks next to nothing of the heap: the picture it is made from is the
	// level's, the texture has the textures' memory.)
	// (at the menus the heap keeps more: what a join adds and loads comes
	// out of it, see P_LoadAheadKeepFree)
	const UINT32 heapfree = (Z_WiiLevelMemory() && !P_WiiAtMenus()) ? PRECACHE_KEEPHEAP : P_LoadAheadKeepFree();

	if (I_GetFreeMemQuick() < heapfree)
		return false;

	// What other levels left there makes room, the ones not shown for
	// longest first. For the level's own walls, floors and sprites while it
	// is being loaded that is all of them if it has to be, and once it has
	// started what the last half minute has not shown (in pictures, sixty to
	// the second). The list's patches are of the kind that stays, and it is
	// that part of the memory they need room in. They push nothing out: one
	// that had to push out another of the list would have the next load
	// make that one again, and so on round the list for ever. With that
	// part full, what a race asks for and is not there takes the place of
	// what was not shown for longest (GXDrv_TexAlloc), and the part comes to
	// hold what the races do show.
	if (!own)
		return GXDrv_MakeTextureRoom(PRECACHE_KEEPLISTED, 0x40000000, true) >= PRECACHE_KEEPLISTED;

	return GXDrv_MakeTextureRoom(PRECACHE_KEEPROOM, P_LoadAheadWholeLoad() ? 2 : PRECACHE_KEEPSHOWN, false) >= PRECACHE_KEEPROOM;
}

// Time can run out as well: a net game's server only waits so long for a
// level load (see p_setup.c).
static boolean HWR_PrecacheRoom(void)
{
	return P_LoadAheadInTime() && HWR_PrecacheMemory(false);
}

// The same for the level's own walls, floors and sprites, which have longer
static boolean HWR_PrecacheRoomOwn(void)
{
	return P_LoadAheadInTimeOwn() && HWR_PrecacheMemory(true);
}

// In the spare time of a level's frames (p_setup.c) a texture used to be
// one step, the reading of its pictures from the card with it: on MAP33 of
// the thirty-sixth build up to 68 ms for one wall, nearly all of it waiting
// for the card, and the frame it was in came that much late. So there the
// pictures are read first, one to a step that is only begun with time
// enough for it, into the lump cache, where making the texture finds them;
// then making it is a step of its own, as short as the making itself. (A
// level load, which everyone waits for, makes each in one go as before.)
// Returns false when there was no time for the next one: what was read
// stays in the cache for the next frame to go on with. *read is set when
// one was read, and the step under way is then that reading.
// A big one is read a piece to a step (w_wad.c): in the thirty-seventh
// build's MAP58 one of 268 KB was a step of 45 to 75 ms. Up to this many
// bytes is one step, a piece is that many bytes.
#define AHEADLUMPWHOLE (40<<10)
#define AHEADLUMPPIECE (24<<10)

static lumpnum_t hwr_aheadpiece = LUMPERROR; // the one being read in pieces for this

static boolean HWR_PrecacheReadLump(UINT16 wad, UINT16 lump, boolean *read)
{
	const lumpnum_t lumpnum = ((lumpnum_t)wad << 16) | lump;
	boolean passing;

	if (P_LoadAheadWholeLoad() || W_IsLumpCached(lumpnum, NULL))
		return true;

	if (W_LumpLengthPwad(wad, lump) > AHEADLUMPWHOLE)
	{
		// (one begun for a texture that was made meanwhile is not wanted
		// any more; one that is someone else's, the music's, is left alone
		// and this one read whole)
		if (hwr_aheadpiece != lumpnum && hwr_aheadpiece != LUMPERROR && W_PieceIs(hwr_aheadpiece))
			W_PieceDrop();
		if (!W_PieceIs(lumpnum))
			hwr_aheadpiece = LUMPERROR;

		if (hwr_aheadpiece == lumpnum || !W_PieceBusy())
		{
			for (;;)
			{
				boolean done;

				if (!P_LoadAheadStep(AHEADSTEP_LUMPPIECE))
					return false;
				if (hwr_aheadpiece != lumpnum)
				{
					// (what it is read into is gone again once its texture is made, z_zone.c)
					passing = Z_WiiPassing(true);
					done = !W_PieceBegin(lumpnum, PU_CACHE);
					Z_WiiPassing(passing);
					if (done)
						break; // not one that can be read from the middle
					hwr_aheadpiece = lumpnum;
				}
				*read = true;
				if (W_PieceStep(AHEADLUMPPIECE))
					break;
			}
			hwr_aheadpiece = LUMPERROR;
			if (W_IsLumpCached(lumpnum, NULL))
				return true;
			// (what was read was let go of meanwhile: whole, then)
		}
	}

	if (!P_LoadAheadStep(AHEADSTEP_PATCH))
		return false;
	passing = Z_WiiPassing(true);
	W_CacheLumpNumPwad(wad, lump, PU_CACHE);
	Z_WiiPassing(passing);
	*read = true;
	return true;
}

// After pictures were read, making from them needs a step of its own
static boolean HWR_PrecacheMakeAfterRead(boolean read)
{
	return !read || P_LoadAheadStep(AHEADSTEP_WHOLE);
}

// A wall texture's pictures, if it is still to be made
static boolean HWR_PrecacheReadTexture(INT32 texnum)
{
	const GLTexture_t *grtex = &gr_textures[texnum];
	const texture_t *texture = textures[texnum];
	boolean read = false;
	INT32 i;

	if (grtex->mipmap.grInfo.data || grtex->mipmap.downloaded)
		return true;
	for (i = 0; i < texture->patchcount; i++)
		if (!HWR_PrecacheReadLump(texture->patches[i].wad, texture->patches[i].lump, &read))
			return false;
	return HWR_PrecacheMakeAfterRead(read);
}

// A sprite frame's or the list's picture (W_CachePatchNum leaves it in the
// cache when it was there before, w_wad.c)
static boolean HWR_PrecacheReadPatch(UINT16 wad, UINT16 lump)
{
	boolean read = false;

	return HWR_PrecacheReadLump(wad, lump, &read) && HWR_PrecacheMakeAfterRead(read);
}

// A wall texture whose pictures are in. A big one is put together a band of
// its columns to a step, and handed to GX in a step of its own: on the
// thirty-seventh build's MAP58 one 512 x 512 wall was a step of 153 ms.
// Returns false when there was no time for the next step; what is done
// stays for the next frame to go on with.
#define AHEADBANDTEXTURE (256*128) // texels, from this on
#define AHEADBANDTEXELS 8192 // a step's, about

static boolean HWR_PrecacheMakeTexture(INT32 texnum)
{
	GLTexture_t *grtex = &gr_textures[texnum];
	const texture_t *texture = textures[texnum];
	boolean passing;

	if (grtex->mipmap.downloaded)
	{
		if (hwr_wiibanded.texnum == texnum)
			hwr_wiibanded.texnum = -1;
		return true;
	}

	// (a load, which everyone waits for, makes it in one go as before)
	if (P_LoadAheadWholeLoad() || format2bpp[textureformat] != 1
		|| texture->width*texture->height < AHEADBANDTEXTURE)
	{
		HWR_GetTexture(texnum);
		return true;
	}

	if (hwr_wiibanded.texnum != texnum || !grtex->mipmap.grInfo.data)
	{
		if (grtex->mipmap.grInfo.data)
		{
			// put together by someone else, and not handed over yet
			HWR_GetTexture(texnum);
			return true;
		}
		if (hwr_wiibanded.texnum >= 0)
			HWR_WiiBandedDrop();
		if (!P_LoadAheadStep(AHEADSTEP_BAND))
			return false;
		passing = Z_WiiPassing(true);
		HWR_GenerateTextureBegin(texnum, grtex);
		Z_WiiPassing(passing);
		hwr_wiibanded.texnum = texnum;
		hwr_wiibanded.nextcol = 0;
	}

	while (hwr_wiibanded.nextcol < grtex->mipmap.width)
	{
		const INT32 cols = max(1, AHEADBANDTEXELS / max(1, grtex->mipmap.height));
		const INT32 c1 = min(hwr_wiibanded.nextcol + cols, grtex->mipmap.width);

		if (!P_LoadAheadStep(AHEADSTEP_BAND))
			return false;
		passing = Z_WiiPassing(true);
		HWR_WiiComposeBands(texnum, grtex, hwr_wiibanded.nextcol, c1);
		Z_WiiPassing(passing);
		hwr_wiibanded.nextcol = c1;
	}

	if (!P_LoadAheadStep(AHEADSTEP_UPLOAD))
		return false;
	hwr_wiibanded.texnum = -1;
	HWR_WiiTexturePatchesDone(texnum);
	HWR_GetTexture(texnum);
	return true;
}

// A floor's picture, if it is a big one and still to be made: read a piece
// to a step, and then handed to GX in a step of its own (one of 512 x 512 was
// a frame of 67 ms on MAP58). False when there was no time for the next step.
static boolean HWR_PrecacheReadFlat(lumpnum_t lumpnum)
{
	boolean read = false;

	if (P_LoadAheadWholeLoad() || W_LumpLength(lumpnum) <= AHEADLUMPWHOLE)
		return true;
	if (!HWR_PrecacheReadLump(WADFILENUM(lumpnum), LUMPNUM(lumpnum), &read))
		return false;
	if (read)
		hwr_aheadflat = lumpnum; // (HWR_CacheFlat lets go of it once it is made)
	return P_LoadAheadStep(AHEADSTEP_UPLOAD);
}

// What is not in the level when it is loaded can't be found there: the HUD,
// and the sparks, smoke and items that turn up once a race is on. Those
// are learned. A patch that still has to be made in the middle of a level
// goes on the list the card keeps (sdl/i_wii.c), and every level makes
// what is on that list along with its own things.
//
// A line of it reads "P lump name skin color file": the patch by its number
// in its file, with its name to tell when the file is not the same one any
// more, and the skin and color of its translation as R_GetTranslationColormap
// takes them, LISTED_PLAIN for a patch that is drawn as it is.
#define LISTED_PLAIN 999

static const char *HWR_ListedFileName(UINT16 wadnum)
{
	const char *name = wadfiles[wadnum]->filename;
	const char *slash = strrchr(name, '/');
	const char *backslash = strrchr(name, '\\');

	if (backslash && (!slash || backslash > slash))
		slash = backslash;
	return slash ? slash + 1 : name;
}

// A patch is about to be read from the card and made, colormap is NULL for
// one that is drawn as it is
static void HWR_NoteLatePatch(const GLPatch_t *gpatch, const UINT8 *colormap)
{
	const char *lumpname;
	INT32 skinnum = LISTED_PLAIN;
	UINT8 color = 0;
	char line[96];

	if (!hwr_notelate || levelloading || gamestate != GS_LEVEL)
		return;

	// Once textures have been let go of to make room, one that has to be
	// made may be one of those again, and that is not news for the list.
	if (GXDrv_TexturesDropped(NULL))
		return;

	// The text colours and the like are left out, nothing here could ask
	// for the same one again in the next race.
	if (colormap && !R_FindTranslationColormap(colormap, &skinnum, &color))
		return;

	lumpname = W_CheckNameForNumPwad(gpatch->wadnum, gpatch->lumpnum);
	if (!lumpname || !lumpname[0] || strchr(lumpname, ' '))
		return;

	if (snprintf(line, sizeof (line), "P %u %s %d %u %s", (unsigned)gpatch->lumpnum, lumpname,
		(int)skinnum, (unsigned)color, HWR_ListedFileName(gpatch->wadnum)) < (int)sizeof (line))
		I_WiiAheadNote(line);
}

// Has GX got this patch in these colours? (NULL or the level's own table:
// drawn as it is, see HWR_GetMappedPatch)
static boolean HWR_PatchIsMade(const GLPatch_t *gpatch, const UINT8 *colormap)
{
	const GLMipmap_t *grmip = gpatch->mipmap;

	if (colormap == colormaps || colormap == NULL)
		return grmip->downloaded != 0;

	while ((grmip = grmip->nextcolormap) != NULL)
		if (grmip->colormap == colormap)
			return grmip->downloaded != 0;
	return false;
}

// The characters and colours of the karts that are in the level (players,
// and a time attack's ghosts), for the list
static struct
{
	INT32 skinnum;
	UINT8 color;
} skinshere[2*MAXPLAYERS];
static size_t numskinshere;

static void HWR_FindSkinsHere(boolean levelthings)
{
	thinker_t *th;

	numskinshere = 0;

	// Whoever plays on this console, kart in the level or not yet: joining
	// a server's race, the players only come with its game state, after this.
	{
		// (a dedicated server has no player of its own: cv_skin is not
		// registered there and its string is NULL)
		const INT32 skinnum = cv_skin.string ? R_SkinAvailable(cv_skin.string) : -1;

		if (skinnum >= 0 && cv_playercolor.value > 0 && cv_playercolor.value < MAXTRANSLATIONS)
		{
			skinshere[0].skinnum = skinnum;
			skinshere[0].color = (UINT8)cv_playercolor.value;
			numskinshere = 1;
		}
	}

	// (at the menus there is no level, or the one left behind)
	if (!levelthings)
		return;

	for (th = thinkercap.next; th != &thinkercap; th = th->next)
	{
		const mobj_t *mo = (const mobj_t *)th;
		INT32 skinnum;
		size_t i;

		if (th->function.acp1 != (actionf_p1)P_MobjThinker)
			continue;
		if (!mo->skin || !mo->color)
			continue;

		skinnum = (INT32)((skin_t *)mo->skin - skins);
		for (i = 0; i < numskinshere; i++)
			if (skinshere[i].skinnum == skinnum && skinshere[i].color == mo->color)
				break;
		if (i < numskinshere || numskinshere >= sizeof (skinshere) / sizeof (skinshere[0]))
			continue;
		skinshere[numskinshere].skinnum = skinnum;
		skinshere[numskinshere].color = (UINT8)mo->color;
		numskinshere++;
	}
}

static boolean HWR_SkinIsHere(INT32 skinnum, UINT8 color)
{
	size_t i;

	for (i = 0; i < numskinshere; i++)
		if (skinshere[i].skinnum == skinnum && skinshere[i].color == color)
			return true;
	return false;
}

// Make the patch a line of the list is about, if it is still there.
// Returns whether there was anything to make, -1 when there was no time to
// make it (the line is gone through again the next time).
static INT32 HWR_PrecacheListed(const char *line)
{
	unsigned lump = 0, color = 0;
	int skinnum = 0, filename = 0;
	char lumpname[9];
	const char *name;
	GLPatch_t *gpatch;
	UINT16 wad;

	if (sscanf(line, "P %u %8s %d %u %n", &lump, lumpname, &skinnum, &color, &filename) < 4
		|| !filename || !line[filename])
		return false;

	for (wad = 0; wad < numwadfiles; wad++)
		if (!stricmp(HWR_ListedFileName(wad), line + filename))
			break;
	if (wad >= numwadfiles || lump >= wadfiles[wad]->numlumps)
		return false;

	name = W_CheckNameForNumPwad(wad, (UINT16)lump);
	if (!name || stricmp(name, lumpname))
		return false;

	if (skinnum != LISTED_PLAIN && (skinnum < TC_BLINK || skinnum >= numskins || color >= MAXTRANSLATIONS))
		return false;

	// A character's own frames in someone's colour: only for the karts that
	// are in this level. The list remembers everyone who was ever met, and
	// making all of them for every race was a third of it.
	if (skinnum != LISTED_PLAIN && skinnum >= 0 && !HWR_SkinIsHere(skinnum, (UINT8)color))
		return false;

	{
		const UINT8 *colormap = (skinnum == LISTED_PLAIN) ? NULL
			: R_GetTranslationColormap(skinnum, (skincolors_t)color, GTC_CACHE);

		// (what W_CachePatchNum gives, without reading anything yet)
		if (HWR_PatchIsMade(HWR_GetCachedGLPatchPwad(wad, (UINT16)lump), colormap))
			return false;
		if (!HWR_PrecacheReadPatch(wad, (UINT16)lump))
			return -1;

		gpatch = W_CachePatchNum(((lumpnum_t)wad << 16) | lump, PU_CACHE);
		if (!gpatch)
			return false;

		if (skinnum == LISTED_PLAIN)
			HWR_GetPatch(gpatch); // (which marks it to stay when the level is over)
		else
			HWR_GetMappedPatch(gpatch, colormap);
		return true;
	}
}

// Every frame of a sprite from every side, in these colours. Returns false
// when it had to stop before the last one; made is added to either way.
static boolean HWR_PrecacheSprite(const spritedef_t *sprdef, const UINT8 *colormap, size_t *made)
{
	size_t frame;
	INT32 rot;

	for (frame = 0; frame < sprdef->numframes; frame++)
	{
		const spriteframe_t *sprframe = &sprdef->spriteframes[frame];
		lumpnum_t last = LUMPERROR;

		if (sprframe->rotate == SRF_NONE)
			continue;

		for (rot = 0; rot < 8; rot++)
		{
			const lumpnum_t lump = sprframe->lumppat[rot];
			GLPatch_t *gpatch;

			if (lump == LUMPERROR || lump == last)
				continue;
			last = lump;

			// (what W_CachePatchNum gives, without reading anything yet)
			if (HWR_PatchIsMade(HWR_GetCachedGLPatch(lump), colormap))
				continue;
			if (!HWR_PrecacheRoomOwn() || !HWR_PrecacheReadPatch(WADFILENUM(lump), LUMPNUM(lump)))
				return false;
			gpatch = W_CachePatchNum(lump, PU_CACHE);
			if (!gpatch)
				continue;
			HWR_GetMappedPatch(gpatch, colormap);
			(*made)++;
		}
	}

	return true;
}

// A wall texture or a floor's, and how far from where the race starts the
// nearest line is that shows it
typedef struct
{
	UINT32 dist;
	UINT32 item; // the texture's number, or AHEADNEAR_FLAT and the sector it is in
} aheadnear_t;

#define AHEADNEAR_FLAT 0x80000000u
#define AHEADNEAR_CEILING 0x40000000u // the sector's ceiling, not its floor
#define AHEADNEAR_SECTOR 0x3fffffffu

// Where the making of a level's textures has got to. It can stop when time
// is up and go on later from where it was: a net game does part of it during
// the countdown (p_setup.c).
enum
{
	AHEAD_NONE,    // no level to do it for
	AHEAD_WALLS,   // and floors
	AHEAD_FLATS,   // (no longer a step of its own)
	AHEAD_SPRITES,
	AHEAD_LISTED,
	AHEAD_DONE,
	AHEAD_NOROOM   // stopped to leave memory free, for good
};

static struct
{
	INT32 phase;
	boolean marked; // present says what this phase has to make
	size_t next; // the texture, the sector or the line of the list to go on with
	UINT8 *present; // what the phase needs, or has done
	// which of the coloured sprites were done, and in which colours
	struct
	{
		const spritedef_t *sprdef;
		const UINT8 *colormap;
	} done[64];
	size_t numdone;
	size_t numwalls, numflats, numframes, numlisted;
	INT32 levelbytes, listedbytes;
	aheadnear_t *order; // the walls and floors, nearest first
	size_t numorder;
} ahead;

// A new level: nothing of it is made yet
static void HWR_PrecacheForget(void)
{
	free(ahead.present);
	free(ahead.order);
	memset(&ahead, 0, sizeof (ahead));
	ahead.phase = AHEAD_WALLS;
}

// On to the next kind of thing
static void HWR_PrecachePhase(INT32 phase)
{
	free(ahead.present);
	ahead.present = NULL;
	free(ahead.order);
	ahead.order = NULL;
	ahead.numorder = 0;
	ahead.marked = false;
	ahead.next = 0;
	ahead.phase = phase;
}

static int HWR_CompareNear(const void *a, const void *b)
{
	const aheadnear_t *one = a, *other = b;

	if (one->dist != other->dist)
		return (one->dist < other->dist) ? -1 : 1;
	if (one->item != other->item)
		return (one->item < other->item) ? -1 : 1;
	return 0;
}

// Map units between two points, near enough (as P_AproxDistance has it)
static UINT32 HWR_NearDist(fixed_t x, fixed_t y, fixed_t fromx, fixed_t fromy)
{
	const UINT32 dx = (UINT32)abs((x>>FRACBITS) - (fromx>>FRACBITS));
	const UINT32 dy = (UINT32)abs((y>>FRACBITS) - (fromy>>FRACBITS));

	return (dx < dy) ? dx + dy - (dx>>1) : dx + dy - (dy>>1);
}

// A net game's server does not wait for a level load, and the race starts
// under seven seconds after the level did: a load has some three seconds
// (p_setup.c), which is not enough for all the walls and floors of a big
// level. They used to be made in the order of their numbers, so what a cut
// load had made was anything, and the first picture stood still while it
// made what it showed. So they are made nearest first, by the nearest line
// that shows each, from where this console's kart stands or will: the start
// line and the first stretch of the track before the far end of it. What is
// left is made in the frames' spare time in that same order, ahead of the
// kart for the most part.
static void HWR_PrecacheNearest(void)
{
	UINT32 *texdist, *flatdist, *flatfrom;
	fixed_t fromx = 0, fromy = 0;
	boolean from = false;
	size_t i, count = 0;
	INT32 j, s;

	ahead.order = NULL;
	ahead.numorder = 0;

	if (playeringame[consoleplayer] && players[consoleplayer].mo)
	{
		fromx = players[consoleplayer].mo->x;
		fromy = players[consoleplayer].mo->y;
		from = true;
	}
	else if (playerstarts[0])
	{
		fromx = playerstarts[0]->x << FRACBITS;
		fromy = playerstarts[0]->y << FRACBITS;
		from = true;
	}

	texdist = malloc(gr_numtextures * sizeof (*texdist));
	flatdist = malloc((numlevelflats + 1) * sizeof (*flatdist));
	flatfrom = malloc((numlevelflats + 1) * sizeof (*flatfrom));
	if (!texdist || !flatdist || !flatfrom)
	{
		free(texdist);
		free(flatdist);
		free(flatfrom);
		return; // (then they are made as they are seen)
	}
	memset(texdist, 0xff, gr_numtextures * sizeof (*texdist));
	memset(flatdist, 0xff, (numlevelflats + 1) * sizeof (*flatdist));

	for (i = 0; i < numlines; i++)
	{
		const line_t *line = &lines[i];
		UINT32 dist = 0;

		if (from)
		{
			const UINT32 d1 = HWR_NearDist(line->v1->x, line->v1->y, fromx, fromy);
			const UINT32 d2 = HWR_NearDist(line->v2->x, line->v2->y, fromx, fromy);
			const UINT32 d3 = HWR_NearDist((line->v1->x>>1) + (line->v2->x>>1),
				(line->v1->y>>1) + (line->v2->y>>1), fromx, fromy);

			dist = min(d1, min(d2, d3));
		}

		for (s = 0; s < 2; s++)
		{
			const side_t *side;
			INT32 tex[3];

			if (line->sidenum[s] == 0xffff || line->sidenum[s] >= numsides)
				continue;
			side = &sides[line->sidenum[s]];

			tex[0] = side->toptexture;
			tex[1] = side->midtexture;
			tex[2] = side->bottomtexture;
			for (j = 0; j < 3; j++)
				if (tex[j] > 0 && (size_t)tex[j] < gr_numtextures && dist < texdist[tex[j]])
					texdist[tex[j]] = dist;

			if (!side->sector)
				continue;
			for (j = 0; j < 2; j++)
			{
				const INT32 pic = j ? side->sector->ceilingpic : side->sector->floorpic;

				if (pic < 0 || (size_t)pic >= numlevelflats || pic == skyflatnum)
					continue;
				if (dist < flatdist[pic])
				{
					flatdist[pic] = dist;
					flatfrom[pic] = (UINT32)(side->sector - sectors) | (j ? AHEADNEAR_CEILING : 0);
				}
			}
		}
	}

	if (skytexture > 0 && (size_t)skytexture < gr_numtextures)
		texdist[skytexture] = 0;
	P_NearAnimatedTextures(texdist, gr_numtextures);

	for (i = 0; i < gr_numtextures; i++)
		if (texdist[i] != UINT32_MAX)
			count++;
	for (i = 0; i < numlevelflats; i++)
		if (flatdist[i] != UINT32_MAX)
			count++;

	ahead.order = count ? malloc(count * sizeof (*ahead.order)) : NULL;
	if (ahead.order)
	{
		for (i = 0; i < gr_numtextures; i++)
			if (texdist[i] != UINT32_MAX)
			{
				ahead.order[ahead.numorder].dist = texdist[i];
				ahead.order[ahead.numorder].item = (UINT32)i;
				ahead.numorder++;
			}
		for (i = 0; i < numlevelflats; i++)
			if (flatdist[i] != UINT32_MAX)
			{
				ahead.order[ahead.numorder].dist = flatdist[i];
				ahead.order[ahead.numorder].item = AHEADNEAR_FLAT | flatfrom[i];
				ahead.numorder++;
			}
		qsort(ahead.order, ahead.numorder, sizeof (*ahead.order), HWR_CompareNear);
	}

	free(texdist);
	free(flatdist);
	free(flatfrom);
}

// Are the level's own walls, floors and sprites all made (or given up on)?
// What is left then is the list.
boolean HWR_PrecacheOwnDone(void)
{
	return !gr_textures || ahead.phase == AHEAD_NONE || ahead.phase >= AHEAD_LISTED;
}

// Makes textures until there are no more to make or HWR_PrecacheRoom says
// to stop. Returns false when it stopped for the time and there is more to do.
boolean HWR_PrecacheLevel(void)
{
	INT32 mark;
	boolean room = true;
	size_t j;
	mobj_t *thing;

	if (!gr_textures || ahead.phase == AHEAD_NONE)
		return true;
	if (ahead.phase == AHEAD_DONE || ahead.phase == AHEAD_NOROOM)
		return true;

	mark = HWD.pfnGetTextureUsed();
	GXDrv_Precaching(true);
	// (the level's own count as shown for the first minute of it, r_gx.c)
	GXDrv_PrecachingOwn(ahead.phase != AHEAD_LISTED);

	// Walls and the sky, floors and ceilings: the ones nearest to where the
	// race starts first (HWR_PrecacheNearest). An animated one shows every
	// frame it has.
	if (ahead.phase == AHEAD_WALLS)
	{
		if (!ahead.marked)
		{
			HWR_PrecacheNearest();
			ahead.marked = true;
		}

		for (; ahead.next < ahead.numorder; ahead.next++)
		{
			const UINT32 item = ahead.order[ahead.next].item;

			room = HWR_PrecacheRoomOwn();
			if (!room)
				break;

			if (!(item & AHEADNEAR_FLAT))
			{
				room = HWR_PrecacheReadTexture((INT32)item) && HWR_PrecacheMakeTexture((INT32)item);
				if (!room)
					break;
				ahead.numwalls++;
			}
			else
			{
				sector_t *sector = &sectors[item & AHEADNEAR_SECTOR];
				const boolean ceiling = (item & AHEADNEAR_CEILING) != 0;
				const INT32 pic = ceiling ? sector->ceilingpic : sector->floorpic;
				const levelflat_t *flat = &levelflats[pic];
				lumpnum_t lump = flat->speed ? flat->baselumpnum : flat->lumpnum;
				INT32 count = flat->speed ? flat->numpics : 1;

				if (lump == LUMPERROR)
					continue;

				for (; count > 0; count--, lump++)
				{
#ifdef _WII
					// An animated one's frames a step each, not all of them
					// in one (the first has the step asked for above)
					const GLMipmap_t *grmip = HWR_GetCachedGLPatch(lump)->mipmap;

					if (grmip->downloaded || grmip->grInfo.data)
						continue;
					if (lump != (flat->speed ? flat->baselumpnum : flat->lumpnum))
					{
						room = HWR_PrecacheRoomOwn();
						if (!room)
							break;
					}
					room = HWR_PrecacheReadFlat(lump);
					if (!room)
						break;
#endif
					HWR_GetFlat(lump, R_NoEncore(sector, ceiling));
					ahead.numflats++;
				}
				if (!room)
					break;
			}
		}
		if (room)
			HWR_PrecachePhase(AHEAD_SPRITES);
	}

	// The sprites of everything that is in the level, in the colours it
	// is going to be drawn with (see HWR_ProjectSprite).
	if (room && ahead.phase == AHEAD_SPRITES)
	{
		if (!ahead.marked)
		{
			ahead.present = calloc(numsprites, sizeof (*ahead.present));
			ahead.marked = true;
		}

		for (; ahead.present && room && ahead.next < numsectors; ahead.next++)
		{
			// (taken up again, a sector's things are gone through from the
			// first one: they may not be the ones they were. What is done
			// is marked.)
			for (thing = sectors[ahead.next].thinglist; room && thing; thing = thing->snext)
			{
				const spritedef_t *sprdef;
				const UINT8 *colormap;
				UINT8 bit = 0;

				if (thing->sprite == SPR_NULL || (size_t)thing->sprite >= numsprites)
					continue;

				if (thing->skin && thing->sprite == SPR_PLAY)
				{
					// Whoever plays here is on the screen all the time, from all
					// sides. Others come as they are seen, they are small.
					if (!thing->player || !P_IsLocalPlayer(thing->player))
						continue;
					sprdef = &((skin_t *)thing->skin)->spritedef;
				}
				else
					sprdef = &sprites[thing->sprite];

				if (thing->color)
				{
					if (thing->colorized)
						colormap = R_GetTranslationColormap(TC_RAINBOW, thing->color, GTC_CACHE);
					else if (thing->skin && thing->sprite == SPR_PLAY)
						colormap = R_GetTranslationColormap((INT32)((skin_t *)thing->skin - skins), thing->color, GTC_CACHE);
					else
						colormap = R_GetTranslationColormap(TC_DEFAULT, thing->color, GTC_CACHE);
				}
				else
				{
					colormap = colormaps;
#ifdef GLENCORE
					if (encoremap && (thing->flags & (MF_SCENERY|MF_NOTHINK)) && !(thing->flags & MF_DONTENCOREMAP))
						colormap += (256*32);
#endif
				}

				if (sprdef == &sprites[thing->sprite] && (colormap == colormaps || colormap == colormaps + (256*32)))
				{
					// most things: one bit for the sprite as it is, one for encore mode
					bit = (colormap == colormaps) ? 1 : 2;

					if (ahead.present[thing->sprite] & bit)
						continue;
				}
				else
				{
					for (j = 0; j < ahead.numdone; j++)
						if (ahead.done[j].sprdef == sprdef && ahead.done[j].colormap == colormap)
							break;
					if (j < ahead.numdone)
						continue;
				}

				room = HWR_PrecacheRoomOwn() && HWR_PrecacheSprite(sprdef, colormap, &ahead.numframes);
				if (!room)
					break; // (not marked: the rest of its frames the next time)

				if (bit)
					ahead.present[thing->sprite] |= bit;
				// (with no room to note it, it is looked through again: nothing is made twice)
				else if (ahead.numdone < sizeof (ahead.done) / sizeof (ahead.done[0]))
				{
					ahead.done[ahead.numdone].sprdef = sprdef;
					ahead.done[ahead.numdone].colormap = colormap;
					ahead.numdone++;
				}
			}
			if (!room)
				break;
		}
		if (room)
			HWR_PrecachePhase(AHEAD_LISTED);
	}

	// What earlier races had to make in the middle of them
	if (room && ahead.phase == AHEAD_LISTED)
	{
		const INT32 used = HWD.pfnGetTextureUsed();

		ahead.levelbytes += used - mark;
		mark = used;
		GXDrv_PrecachingOwn(false);

		if (!ahead.marked)
		{
			HWR_FindSkinsHere(true);
			ahead.marked = true;
		}

		for (; ahead.next < I_WiiAheadCount(); ahead.next++)
		{
			const char *line = I_WiiAheadLine((unsigned int)ahead.next);
			INT32 made;

			if (line[0] != 'P')
				continue; // a sound
			room = HWR_PrecacheRoom();
			if (!room)
				break;
			made = HWR_PrecacheListed(line);
			if (made < 0)
			{
				room = false;
				break;
			}
			if (made)
				ahead.numlisted++;
		}
		if (room)
			HWR_PrecachePhase(AHEAD_DONE);
	}

	GXDrv_Precaching(false);

	if (ahead.phase == AHEAD_LISTED || ahead.phase == AHEAD_DONE)
		ahead.listedbytes += HWD.pfnGetTextureUsed() - mark;
	else
		ahead.levelbytes += HWD.pfnGetTextureUsed() - mark;

	if (ahead.phase == AHEAD_DONE)
	{
		// from here on, what still has to be made is worth remembering
		hwr_notelate = true;
		return true;
	}

	// Out of memory is not going to change, out of time is
	if (!HWR_PrecacheMemory(ahead.phase != AHEAD_LISTED))
	{
		HWR_PrecachePhase(AHEAD_NOROOM);
		return true;
	}
	return false;
}

// What has been made so far, for the log
void HWR_PrecacheReport(void)
{
	static const char *const where[] = {"", " (stopped in the walls and floors)", " (stopped in the floors)",
		" (stopped in the sprites)", " (stopped in the list)", "",
		" (stopped there to leave memory free, the rest is made when it is seen)"};

	if (!gr_textures)
		return;

	I_OutputMsg("Made ahead, nearest first: %u wall textures, %u flats, %u sprite frames, %d KB%s\n",
		(unsigned)ahead.numwalls, (unsigned)ahead.numflats, (unsigned)ahead.numframes,
		(int)(ahead.levelbytes>>10), where[ahead.phase]);
	I_OutputMsg("Made ahead from the list: %u textures, %d KB, %d KB were still there from the level before\n",
		(unsigned)ahead.numlisted, (int)(ahead.listedbytes>>10), (int)(hwr_keptbytes>>10));
}

// The list's patches at the intro, the title screen and the menus, in the
// time their frames have left (p_setup.c): the HUD, the items and the like,
// and this console's own character in its colour. The others' characters
// need their karts, which only a level has. They are of the kind that stays
// from one level to the next, so the first race finds them made, and its
// load does the rest of the list as before.
static struct
{
	size_t next, numlisted;
	INT32 bytes;
	boolean marked, done, nomemory;
} menuahead;

void HWR_PrecacheMenusBegin(void)
{
	memset(&menuahead, 0, sizeof (menuahead));
}

boolean HWR_PrecacheMenus(void)
{
	INT32 mark;
	boolean room = true;

	if (rendermode != render_opengl || menuahead.done)
		return true;

	mark = HWD.pfnGetTextureUsed();
	GXDrv_Precaching(true);
	GXDrv_PrecachingOwn(false);

	if (!menuahead.marked)
	{
		HWR_FindSkinsHere(false);
		menuahead.marked = true;
	}

	for (; menuahead.next < I_WiiAheadCount(); menuahead.next++)
	{
		const char *line = I_WiiAheadLine((unsigned int)menuahead.next);
		INT32 made;

		if (line[0] != 'P')
			continue; // a sound
		room = HWR_PrecacheRoom();
		if (!room)
			break;
		made = HWR_PrecacheListed(line);
		if (made < 0)
		{
			room = false;
			break;
		}
		if (made)
			menuahead.numlisted++;
	}

	GXDrv_Precaching(false);
	menuahead.bytes += HWD.pfnGetTextureUsed() - mark;

	// out of memory is not going to change at the menus, out of time is
	if (room)
		menuahead.done = true;
	else if (!HWR_PrecacheMemory(false))
		menuahead.done = menuahead.nomemory = true;
	return menuahead.done;
}

void HWR_PrecacheMenusReport(void)
{
	if (rendermode != render_opengl)
		return;
	I_OutputMsg("Made ahead from the list at the menus: %u textures, %d KB%s\n",
		(unsigned)menuahead.numlisted, (int)(menuahead.bytes>>10),
		menuahead.nomemory ? " (stopped there to leave memory free)"
			: !menuahead.done ? " (not through the list yet)" : "");
}
#endif

void HWR_SetPalette(RGBA_t *palette)
{
	//Hudler: 16/10/99: added for OpenGL gamma correction
	RGBA_t gamma_correction = {0x7F7F7F7F};

	//Hurdler 16/10/99: added for OpenGL gamma correction
	gamma_correction.s.red   = (UINT8)cv_grgammared.value;
	gamma_correction.s.green = (UINT8)cv_grgammagreen.value;
	gamma_correction.s.blue  = (UINT8)cv_grgammablue.value;
	HWD.pfnSetPalette(palette, &gamma_correction);

	// hardware driver will flush there own cache if cache is non paletized
	// now flush data texture cache so 32 bit texture are recomputed
	if (patchformat == GR_RGBA || textureformat == GR_RGBA)
	{
		Z_FreeTags(PU_HWRCACHE, PU_HWRCACHE);
		Z_FreeTags(PU_HWRCACHE_UNLOCKED, PU_HWRCACHE_UNLOCKED);
	}
}

#if defined (_WII) && defined (GXPROF)
INT32 hwr_wiilasttexture = -1;
#endif
#ifdef _WII
// The texture the walls are drawn with from here on (hw_main.c notes it with
// each wall HWR_ProcessSeg draws): -1 none (a sky wall's), -2 not known
INT32 hwr_wiisegbound = -2;

// HWR_GetTexture for a wall drawn as it was kept (hw_main.c): one that is
// made and not being finished by reading ahead is only bound, the rest is
// left to HWR_GetTexture
void HWR_WiiBindTexture(INT32 tex)
{
	GLTexture_t *grtex = &gr_textures[tex];

	if (!grtex->mipmap.downloaded || grtex->mipmap.grInfo.data || tex == hwr_wiibanded.texnum)
	{
		HWR_GetTexture(tex);
		return;
	}
#ifdef GXPROF
	hwr_wiilasttexture = tex;
#endif
	HWD.pfnSetTexture(&grtex->mipmap);
	hwr_wiisegbound = tex;
}
#endif

// --------------------------------------------------------------------------
// Make sure texture is downloaded and set it as the source
// --------------------------------------------------------------------------
GLTexture_t *HWR_GetTexture(INT32 tex)
{
	GLTexture_t *grtex;
#ifdef PARANOIA
	if ((unsigned)tex >= gr_numtextures)
		I_Error("HWR_GetTexture: tex >= numtextures\n");
#endif
	grtex = &gr_textures[tex];

#if defined (_WII) && defined (GXPROF)
	hwr_wiilasttexture = tex; // (the walls drawn next have it, HWR_ProjectWall)
#endif
#ifdef _WII
	// (one that reading ahead has put together only some of, the rest now)
	if (tex == hwr_wiibanded.texnum)
		HWR_WiiBandedFinish(true);
#endif

	if (!grtex->mipmap.grInfo.data && !grtex->mipmap.downloaded)
	{
#ifdef _WII
		// (a view nobody sees that has had its time; never the sky, whose
		// size the dome is made from)
		if (tex != skytexture && tex != texturetranslation[skytexture] && HWR_WiiHiddenOverTime())
		{
			hwr_wiisegbound = -2;
			return grtex;
		}
#endif
		HWR_GenerateTexture(tex, grtex);
	}

	HWD.pfnSetTexture(&grtex->mipmap);
#ifdef _WII
	hwr_wiisegbound = tex;
#endif

	// The system-memory data can be purged now.
	Z_ChangeTag(grtex->mipmap.grInfo.data, PU_HWRCACHE_UNLOCKED);

	return grtex;
}


static void HWR_CacheFlat(GLMipmap_t *grMipmap, lumpnum_t flatlumpnum)
{
#ifdef GLENCORE
	UINT8 *flat;
	size_t steppy;
#endif
	size_t size, pflatsize;


	// setup the texture info
	grMipmap->grInfo.smallLodLog2 = GR_LOD_LOG2_64;
	grMipmap->grInfo.largeLodLog2 = GR_LOD_LOG2_64;
	grMipmap->grInfo.aspectRatioLog2 = GR_ASPECT_LOG2_1x1;
	grMipmap->grInfo.format = GR_TEXFMT_P_8;
	grMipmap->flags = TF_WRAPXY|TF_CHROMAKEYED;

	size = W_LumpLength(flatlumpnum);

	switch (size)
	{
		case 4194304: // 2048x2048 lump
			pflatsize = 2048;
			break;
		case 1048576: // 1024x1024 lump
			pflatsize = 1024;
			break;
		case 262144:// 512x512 lump
			pflatsize = 512;
			break;
		case 65536: // 256x256 lump
			pflatsize = 256;
			break;
		case 16384: // 128x128 lump
			pflatsize = 128;
			break;
		case 1024: // 32x32 lump
			pflatsize = 32;
			break;
		default: // 64x64 lump
			pflatsize = 64;
			break;
	}
	grMipmap->width  = (UINT16)pflatsize;
	grMipmap->height = (UINT16)pflatsize;
#ifdef _WII
	if (hwr_wiihalfabove && pflatsize*pflatsize > hwr_wiihalfabove)
		grMipmap->flags |= TF_WIIHALF;
	if (hwr_wiicmprabove && pflatsize*pflatsize > hwr_wiicmprabove && pflatsize*pflatsize <= CMPRMOST)
		grMipmap->flags |= TF_WIICMPR;
#endif

	// the flat raw data needn't be converted with palettized textures
#ifdef _WII
	{
		// (gone again once GX has it, z_zone.c; and what reading ahead read
		// of it in pieces is in the cache, HWR_PrecacheReadFlat)
		const boolean passing = Z_WiiPassing(true);
		UINT8 *block = Z_Malloc(size, PU_HWRCACHE, &grMipmap->grInfo.data);

		if (W_IsLumpCached(flatlumpnum, NULL))
		{
			void *cached = W_CacheLumpNum(flatlumpnum, PU_CACHE);

			memcpy(block, cached, size);
			// (only what reading ahead read for this: someone else's is theirs)
			if (flatlumpnum == hwr_aheadflat)
				Z_Free(cached);
		}
		else
			W_ReadLump(flatlumpnum, block);
		if (flatlumpnum == hwr_aheadflat)
			hwr_aheadflat = LUMPERROR;
		Z_WiiPassing(passing);
	}
#else
	W_ReadLump(flatlumpnum, Z_Malloc(W_LumpLength(flatlumpnum),
		PU_HWRCACHE, &grMipmap->grInfo.data));
#endif

#ifdef GLENCORE
	flat = grMipmap->grInfo.data;
	for (steppy = 0; steppy < size; steppy++)
		if (flat[steppy] != HWR_PATCHES_CHROMAKEY_COLORINDEX)
			flat[steppy] = grMipmap->colormap[flat[steppy]];
#endif
}


// Download a Doom 'flat' to the hardware cache and make it ready for use
#ifdef _WII
// (asked for every floor in sight, a search of the file's tree each time,
// most often for the flat of the floor before; the header found for a
// lump stays where it is for good, PU_HWRPATCHINFO)
// A floor and the ceiling above it, then the next sector's, take turns:
// sixteen of them are kept, each in the place its lump number picks.
static GLMipmap_t *HWR_WiiFlatMipmap(lumpnum_t flatlumpnum)
{
	static lumpnum_t keptlump[16] = {
		LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR,
		LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR, LUMPERROR};
	static GLPatch_t *keptpatch[16];
	const UINT32 slot = (((UINT32)flatlumpnum * 0x9E3779B1u) >> 28) & 15;

	if (flatlumpnum != keptlump[slot] || !keptpatch[slot])
	{
		keptpatch[slot] = HWR_GetCachedGLPatch(flatlumpnum);
		keptlump[slot] = flatlumpnum;
	}
	return keptpatch[slot]->mipmap;
}

// Has a floor's flat been made, with no holes (TF_WIIOPAQUE, r_gx.c)?
boolean HWR_WiiFlatOpaque(lumpnum_t flatlumpnum)
{
	const GLMipmap_t *grmip = HWR_WiiFlatMipmap(flatlumpnum);
	return grmip && (grmip->flags & TF_WIIOPAQUE);
}
#endif

void HWR_GetFlat(lumpnum_t flatlumpnum, boolean noencoremap)
{
	GLMipmap_t *grmip;
#ifdef _WII
	grmip = HWR_WiiFlatMipmap(flatlumpnum);
#else

	grmip = HWR_GetCachedGLPatch(flatlumpnum)->mipmap;
#endif

	grmip->colormap = colormaps;

#ifdef GLENCORE
	if (!noencoremap && encoremap)
		grmip->colormap += (256*32);
#endif

	grmip->colormap = colormaps;

#ifdef GLENCORE
	if (!noencoremap && encoremap)
		grmip->colormap += (256*32);
#endif


	if (!grmip->downloaded && !grmip->grInfo.data)
	{
#ifdef _WII
		if (HWR_WiiHiddenOverTime()) // (see HWR_GetTexture)
			return;
#endif
		HWR_CacheFlat(grmip, flatlumpnum);
	}

	HWD.pfnSetTexture(grmip);

	// The system-memory data can be purged now.
	Z_ChangeTag(grmip->grInfo.data, PU_HWRCACHE_UNLOCKED);
}

//
// HWR_LoadMappedPatch(): replace the skin color of the sprite in cache
//                          : load it first in doom cache if not already
//
static void HWR_LoadMappedPatch(GLMipmap_t *grmip, GLPatch_t *gpatch)
{
#ifdef _WII
	if (!grmip->downloaded && !grmip->grInfo.data && HWR_WiiHiddenOverTime()) // (see HWR_GetTexture)
		return;
#endif
	if (!grmip->downloaded && !grmip->grInfo.data)
	{
#ifdef _WII
		const boolean wascached = W_IsLumpCached(((lumpnum_t)gpatch->wadnum << 16) | gpatch->lumpnum, NULL);
#endif
		patch_t *patch = W_CacheLumpNumPwad(gpatch->wadnum, gpatch->lumpnum, PU_STATIC);
#ifdef _WII
		HWR_NoteLatePatch(gpatch, grmip->colormap);
		HWR_MakePatch(HWR_WiiCheckPatch(patch, gpatch->wadnum, gpatch->lumpnum, wascached), gpatch, grmip, true);
#else
		HWR_MakePatch(patch, gpatch, grmip, true);
#endif

		Z_Free(patch);
	}

#ifdef _WII
	// In these colours it looks the same in every level too: with a table
	// that stays, the texture does (see HWR_NewColorMip)
	if (HWR_ColorMipStays(grmip))
		grmip->flags |= TF_KEEP;
#endif
	HWD.pfnSetTexture(grmip);

	// The system-memory data can be purged now.
	Z_ChangeTag(grmip->grInfo.data, PU_HWRCACHE_UNLOCKED);
}

// -----------------+
// HWR_GetPatch     : Download a patch to the hardware cache and make it ready for use
// -----------------+
void HWR_GetPatch(GLPatch_t *gpatch)
{
#ifdef _WII
	if (!gpatch->mipmap->downloaded && !gpatch->mipmap->grInfo.data && HWR_WiiHiddenOverTime()) // (see HWR_GetTexture)
		return;
#endif
	// is it in hardware cache
	if (!gpatch->mipmap->downloaded && !gpatch->mipmap->grInfo.data)
	{
		// load the software patch, PU_STATIC or the Z_Malloc for hardware patch will
		// flush the software patch before the conversion! oh yeah I suffered
#ifdef _WII
		const boolean wascached = W_IsLumpCached(((lumpnum_t)gpatch->wadnum << 16) | gpatch->lumpnum, NULL);
#endif
		patch_t *patch = W_CacheLumpNumPwad(gpatch->wadnum, gpatch->lumpnum, PU_STATIC);
#ifdef _WII
		HWR_NoteLatePatch(gpatch, NULL);
		HWR_MakePatch(HWR_WiiCheckPatch(patch, gpatch->wadnum, gpatch->lumpnum, wascached), gpatch, gpatch->mipmap, true);
#else
		HWR_MakePatch(patch, gpatch, gpatch->mipmap, true);
#endif

		// this is inefficient.. but the hardware patch in heap is purgeable so it should
		// not fragment memory, and besides the REAL cache here is the hardware memory
		Z_Free(patch);
	}

#ifdef _WII
	// A patch drawn as it is looks the same in every level: its texture
	// stays when this one is over (HWR_ClearLevelTextures), for as long as
	// nothing needs the room.
	gpatch->mipmap->flags |= TF_KEEP;
#endif
	HWD.pfnSetTexture(gpatch->mipmap);

	// The system-memory patch data can be purged now.
	Z_ChangeTag(gpatch->mipmap->grInfo.data, PU_HWRCACHE_UNLOCKED);
}


// -------------------+
// HWR_GetMappedPatch : Same as HWR_GetPatch for sprite color
// -------------------+
void HWR_GetMappedPatch(GLPatch_t *gpatch, const UINT8 *colormap)
{
	GLMipmap_t *grmip, *newmip;

	if (colormap == colormaps || colormap == NULL)
	{
		// Load the default (green) color in doom cache (temporary?) AND hardware cache
		HWR_GetPatch(gpatch);
		return;
	}

	// search for the mimmap
	// skip the first (no colormap translated)
	for (grmip = gpatch->mipmap; grmip->nextcolormap; )
	{
		grmip = grmip->nextcolormap;
		if (grmip->colormap == colormap)
		{
			HWR_LoadMappedPatch(grmip, gpatch);
			return;
		}
	}
	// not found, create it!
	// If we are here, the sprite with the current colormap is not already in hardware memory

	//BP: WARNING: don't free it manually without clearing the cache of harware renderer
	//              (it have a liste of mipmap)
	//    this malloc is cleared in HWR_FreeTextureCache
	//    (...) unfortunately z_malloc fragment alot the memory :(so malloc is better
#ifdef _WII
	newmip = HWR_NewColorMip(colormap);
#else
	newmip = calloc(1, sizeof (*newmip));
#endif
	if (newmip == NULL)
		I_Error("%s: Out of memory", "HWR_GetMappedPatch");
	grmip->nextcolormap = newmip;

	newmip->colormap = colormap;
	HWR_LoadMappedPatch(newmip, gpatch);
}

void HWR_UnlockCachedPatch(GLPatch_t *gpatch)
{
	if (!gpatch)
		return;

	Z_ChangeTag(gpatch->mipmap->grInfo.data, PU_HWRCACHE_UNLOCKED);
	Z_ChangeTag(gpatch, PU_HWRPATCHINFO_UNLOCKED);
}

GLPatch_t *HWR_GetCachedGLPatchPwad(UINT16 wadnum, UINT16 lumpnum)
{
	aatree_t *hwrcache = wadfiles[wadnum]->hwrcache;
	GLPatch_t *grpatch;
#ifdef _WII
	// Every sprite, HUD picture and floor drawn asks for its header, every
	// frame: a search of the file's tree of thousands, a dozen levels and
	// more of nodes allocated one by one. The headers stay where they are
	// for good (PU_HWRPATCHINFO, freed by nothing), so the last ones found
	// are kept, each in the place its lump picks.
#define KEPTPATCHES 1024
	static UINT32 keptkey[KEPTPATCHES];
	static GLPatch_t *keptpatch[KEPTPATCHES];
	const UINT32 key = ((UINT32)wadnum << 16) | lumpnum;
	const UINT32 slot = ((key * 0x9E3779B1u) >> 22) & (KEPTPATCHES - 1);
#undef KEPTPATCHES

	if (keptpatch[slot] && keptkey[slot] == key)
		return keptpatch[slot];
#endif

	if (!(grpatch = M_AATreeGet(hwrcache, lumpnum)))
	{
		grpatch = Z_Calloc(sizeof(GLPatch_t), PU_HWRPATCHINFO, NULL);
		grpatch->wadnum = wadnum;
		grpatch->lumpnum = lumpnum;
		grpatch->mipmap = Z_Calloc(sizeof(GLMipmap_t), PU_HWRPATCHINFO, NULL);
		M_AATreeSet(hwrcache, lumpnum, grpatch);
	}

#ifdef _WII
	keptkey[slot] = key;
	keptpatch[slot] = grpatch;
#endif
	return grpatch;
}

GLPatch_t *HWR_GetCachedGLPatch(lumpnum_t lumpnum)
{
	return HWR_GetCachedGLPatchPwad(WADFILENUM(lumpnum),LUMPNUM(lumpnum));
}

// Need to do this because they aren't powers of 2
static void HWR_DrawFadeMaskInCache(GLMipmap_t *mipmap, INT32 pblockwidth, INT32 pblockheight,
	lumpnum_t fademasklumpnum, UINT16 fmwidth, UINT16 fmheight)
{
	INT32 i,j;
	fixed_t posx, posy, stepx, stepy;
	UINT8 *block = mipmap->grInfo.data; // places the data directly into here, it already has the space allocated from HWR_ResizeBlock
	UINT8 *flat;
	UINT8 *dest, *src, texel;
	RGBA_t col;

	// Place the flats data into flat
	W_ReadLump(fademasklumpnum, Z_Malloc(W_LumpLength(fademasklumpnum),
		PU_HWRCACHE, &flat));

	stepy = ((INT32)fmheight<<FRACBITS)/pblockheight;
	stepx = ((INT32)fmwidth<<FRACBITS)/pblockwidth;
	posy = 0;
	for (j = 0; j < pblockheight; j++)
	{
		posx = 0;
		dest = &block[j*blockwidth]; // 1bpp
		src = &flat[(posy>>FRACBITS)*fmwidth];
		for (i = 0; i < pblockwidth;i++)
		{
			// fademask bpp is always 1, and is used just for alpha
			texel = src[(posx)>>FRACBITS];
			col = V_GetColor(texel);
			*dest = col.s.red; // take the red level of the colour and use it for alpha, as fademasks do

			dest++;
			posx += stepx;
		}
		posy += stepy;
	}

	Z_Free(flat);
}

static void HWR_CacheFadeMask(GLMipmap_t *grMipmap, lumpnum_t fademasklumpnum)
{
	size_t size;
	UINT16 fmheight = 0, fmwidth = 0;

	// setup the texture info
	grMipmap->grInfo.format = GR_TEXFMT_ALPHA_8; // put the correct alpha levels straight in so I don't need to convert it later
	grMipmap->flags = 0;

	size = W_LumpLength(fademasklumpnum);

	switch (size)
	{
		// None of these are powers of 2, so I'll need to do what is done for textures and make them powers of 2 before they can be used
		case 256000: // 640x400
			fmwidth = 640;
			fmheight = 400;
			break;
		case 64000: // 320x200
			fmwidth = 320;
			fmheight = 200;
			break;
		case 16000: // 160x100
			fmwidth = 160;
			fmheight = 100;
			break;
		case 4000: // 80x50 (minimum)
			fmwidth = 80;
			fmheight = 50;
			break;
		default: // Bad lump
			CONS_Alert(CONS_WARNING, "Fade mask lump of incorrect size, ignored\n"); // I should avoid this by checking the lumpnum in HWR_RunWipe
			break;
	}

	// Thankfully, this will still work for this scenario
	HWR_ResizeBlock(fmwidth, fmheight, &grMipmap->grInfo);

	grMipmap->width  = blockwidth;
	grMipmap->height = blockheight;

	MakeBlock(grMipmap);

	HWR_DrawFadeMaskInCache(grMipmap, blockwidth, blockheight, fademasklumpnum, fmwidth, fmheight);

	// I DO need to convert this because it isn't power of 2 and we need the alpha
}


void HWR_GetFadeMask(lumpnum_t fademasklumpnum)
{
	GLMipmap_t *grmip;

	grmip = HWR_GetCachedGLPatch(fademasklumpnum)->mipmap;

	if (!grmip->downloaded && !grmip->grInfo.data)
		HWR_CacheFadeMask(grmip, fademasklumpnum);

	HWD.pfnSetTexture(grmip);

	// The system-memory data can be purged now.
	Z_ChangeTag(grmip->grInfo.data, PU_HWRCACHE_UNLOCKED);
}

#endif //HWRENDER
