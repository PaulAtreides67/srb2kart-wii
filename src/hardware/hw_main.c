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
/// \brief hardware renderer, using the standard HardWareRender driver DLL for SRB2

#include <math.h>

#include "../doomstat.h"

#ifdef HWRENDER
#include "hw_main.h"
#include "hw_glob.h"
#include "hw_drv.h"
#include "hw_md2.h"
#include "hw_clip.h"
#include "hw_light.h"
#ifdef _WII
#include "r_gx.h" // the profile's count of views from inside a wall
#endif

#include "../i_video.h" // for rendermode == render_glide
#include "../v_video.h"
#include "../p_local.h"
#include "../p_setup.h"
#include "../r_fps.h"
#include "../r_local.h"
#include "../r_bsp.h"	// R_NoEncore
#include "../r_main.h"	// cv_fov
#include "../d_clisrv.h"
#include "../w_wad.h"
#include "../z_zone.h"
#include "../r_splats.h"
#include "../g_game.h"
#include "../st_stuff.h"
#include "../i_system.h"
#include "../m_cheat.h"
#ifdef _WII
#include "../d_main.h" // srb2home, for noheightcull.txt
#include "../m_misc.h"
#include <malloc.h> // memalign
#ifdef BENCH
#include "../m_argv.h" // (the native bench's -nokeep)
#endif
#endif

#ifdef ESLOPE
#include "../p_slopes.h"
#endif

#include <stdlib.h> // qsort

#define ABS(x) ((x) < 0 ? -(x) : (x))

#ifdef BENCH
// (the native bench, -old: the walk as it was before the forty-ninth build's
// changes to it, to compare what is drawn)
boolean hwr_benchold = false;
INT32 hwr_benchoff = 0; // (-oldN: only change N as it was)
UINT32 hwr_benchviews = 0, hwr_benchxray = 0, hwr_benchxraysolid = 0; // (views, views with the x-ray on, of them with the camera in solid)
#define WIINEW(n) (!hwr_benchold && hwr_benchoff != (n))
#else
#define WIINEW(n) 1
#endif

// The profile's split of the drawing in parts and its count of what the
// walk does (r_gx.c), nothing without GXPROF
#if defined (_WII) && defined (GXPROF)
#define HWR_PROFPART(p) GXDrv_ProfPart(p)
#define HWR_PROFCOUNT(c) (gxprof_count[c]++)
#else
#define HWR_PROFPART(p) ((void)0)
#define HWR_PROFCOUNT(c) ((void)0)
#endif

// ==========================================================================
// the hardware driver object
// ==========================================================================
struct hwdriver_s hwdriver;

#ifdef _WII
static boolean hwrhiddenview = false; // a view nobody sees is being drawn (HWR_WiiDrawHidden)
#endif

// ==========================================================================
// Commands and console variables
// ==========================================================================

static void CV_filtermode_ONChange(void);
static void CV_anisotropic_ONChange(void);

static CV_PossibleValue_t grfiltermode_cons_t[]= {{HWD_SET_TEXTUREFILTER_POINTSAMPLED, "Nearest"},
	{HWD_SET_TEXTUREFILTER_BILINEAR, "Bilinear"}, {HWD_SET_TEXTUREFILTER_TRILINEAR, "Trilinear"},
	{HWD_SET_TEXTUREFILTER_MIXED1, "Linear_Nearest"},
	{HWD_SET_TEXTUREFILTER_MIXED2, "Nearest_Linear"},
	{HWD_SET_TEXTUREFILTER_MIXED3, "Nearest_Mipmap"},
	{0, NULL}};
CV_PossibleValue_t granisotropicmode_cons_t[] = {{1, "MIN"}, {16, "MAX"}, {0, NULL}};

consvar_t cv_grrounddown = {"gr_rounddown", "Off", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};


consvar_t cv_grfiltermode = {"gr_filtermode", "Nearest", CV_CALL|CV_SAVE, grfiltermode_cons_t,
                             CV_filtermode_ONChange, 0, NULL, NULL, 0, 0, NULL};
consvar_t cv_granisotropicmode = {"gr_anisotropicmode", "1", CV_CALL|CV_SAVE, granisotropicmode_cons_t,
                             CV_anisotropic_ONChange, 0, NULL, NULL, 0, 0, NULL};
consvar_t cv_grcorrecttricks = {"gr_correcttricks", "Off", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};
consvar_t cv_grsolvetjoin = {"gr_solvetjoin", "On", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};

consvar_t cv_grbatching = {"gr_batching", "On", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};

static void CV_filtermode_ONChange(void)
{
	HWD.pfnSetSpecialState(HWD_SET_TEXTUREFILTERMODE, cv_grfiltermode.value);
}

static void CV_anisotropic_ONChange(void)
{
	HWD.pfnSetSpecialState(HWD_SET_TEXTUREANISOTROPICMODE, cv_granisotropicmode.value);
}

// ==========================================================================
// Globals
// ==========================================================================

// base values set at SetViewSize
static float gr_basecentery;
static float gr_basecenterx;

float gr_baseviewwindowy, gr_basewindowcentery;
float gr_baseviewwindowx, gr_basewindowcenterx;
float gr_viewwidth, gr_viewheight; // viewport clipping boundaries (screen coords)

static float gr_centerx;
static float gr_viewwindowx;
static float gr_windowcenterx; // center of view window, for projection

static float gr_centery;
static float gr_viewwindowy; // top left corner of view window
static float gr_windowcentery;

static float gr_pspritexscale, gr_pspriteyscale;


static seg_t *gr_curline;
static side_t *gr_sidedef;
static line_t *gr_linedef;
static sector_t *gr_frontsector;
static sector_t *gr_backsector;

boolean gr_shadersavailable = true;

// ==========================================================================
// View position
// ==========================================================================

FTransform atransform;

// Float variants of viewx, viewy, viewz, etc.
static float gr_viewx, gr_viewy, gr_viewz;
static float gr_viewsin, gr_viewcos;

static angle_t gr_aimingangle;
static float gr_viewludsin, gr_viewludcos;
#ifdef _WII
// Sprites wholly beside the view are not drawn (HWR_ProjectSprite): the
// tangent of the angle the walls are clipped to, a few degrees wider, and
// whether the view has such an angle at all (gld_FrustumAngle)
static boolean gr_sprsidecull = false;
static float gr_sprsidetan = 0.0f;
// counts the views drawn, for the sectors' light lists (HWR_Subsector)
static UINT32 hwr_prepview = 0;
// the camera is where nothing fits: under its sector's floor, over its
// ceiling, or in one with no room at all (see CheckClip)
static boolean hwr_viewinsolid = false;
// The view's own kart cannot be seen from the camera: the walls nearer to
// the camera than it is are left out of the picture (see HWR_WiiXrayView),
// those that reach past it are cut where it is, into hwr_xrayseg.
static boolean hwr_xray = false;
static float hwr_xraydepth = 0.0f; // the cut, ahead of the camera
static seg_t hwr_xrayseg;
static polyvertex_t hwr_xrayv1, hwr_xrayv2;
#endif

#ifdef _WII
// --------------------------------------------------------------------------
// Hidden by height
// --------------------------------------------------------------------------
// The walk only ever left out what lies behind whole walls, by their angle
// (the clipper): everything behind a step, a hill or the edge of a pyramid
// was made, lit and sent to GX, every piece of it, for the depth buffer to
// throw away. The software renderer never draws those, it keeps a top and a
// bottom for every column of the screen as it goes from front to back. Here
// the same, coarser and only to leave things out: the view straight ahead
// (without its tilt) is cut into OCCBINS columns, each a vertical plane
// through the eye, u its sideways tangent and v the up-and-down one of a
// point (height above the eye over distance ahead), w one over that distance.
// In each column occfwin is the v under which everything is covered by what
// has been drawn so far, occcwin the v over which it is. A floor or wall
// piece of a later subsector (behind, the walk being front to back) that is
// under the one or over the other in every column it is in is left out.
//
// The two only grow as the software renderer's floorclip and ceilingclip
// do, with what a line crossed whole in that column covers: its front
// sector's floor from the line crossed before (occfh, the height covered
// there, has to reach it) and the wall over it, its lower wall when the back
// floor is higher, both only when they are drawn and have no holes
// (TF_WIIOPAQUE, r_gx.c), and the same upside down for the ceiling. A floor
// that is not drawn (sky, above the eye, see-through) stops that chain; so
// does a line the clipper shuts, what is behind it is not walked. Checked
// before it went in on 12,000 views of five levels (native, a z-buffered
// picture of each made from the same pieces): no piece left out would have
// shown more than the odd pixel where two floors meet. Polyobjects, views
// from inside a wall and views with the X-ray cut (HWR_WiiXrayView) are
// left alone. Off unless heightcull.txt is next to the game: on the console
// (forty-eighth build) it cost 1.3-2.2 ms a frame on MAP17/33/35 and up to
// 5.6 ms in their heaviest views, and left out only 6-10% of the pieces
// (the native check, without 3D floors, lights and slopes, said 15-35%).
#define OCCBINS 128
#define OCCNEAR 4.0f // nearer than this ahead: not worked out
#define OCCMARGIN 0.002f // (about half a pixel)
#define OCCHEPS (1.0f/64.0f) // heights this close are the same (a sloped edge's, worked back)
#define OCCFAR 1e30f
static boolean hwr_occon = false; // a view's walk is going on, with this
static boolean hwr_occoff = false; // no heightcull.txt
static boolean hwr_occchecked = false;
static float occulim; // the tangent of the walk's half angle
static float occfwin[OCCBINS], occcwin[OCCBINS], occfh[OCCBINS], occch[OCCBINS];
static UINT32 occwalls, occwallsleft, occplanes, occplanesleft, occviews; // for the profile

// What HWR_ProcessSeg drew of the seg being looked at, its front sector's
// floor and ceiling at its two ends, for HWR_WiiOccCover
typedef struct
{
	float zf1, zf2, zc1, zc2; // front floor and ceiling at v1 and v2
	boolean lower, upper; // a wall with no holes over the floor / under the ceiling
	float zl1, zl2, zu1, zu2; // its top / its bottom at v1 and v2
} occseg_t;
static occseg_t hwr_occseg;

// The heights of a sloped seg's sectors at its ends, from CheckClip, which
// HWR_ProcessSeg needs next for the same seg: 8 P_GetZAt each, for every
// two-sided line of a sloped level that is looked at (Volcanic Valley has
// thousands). line is NULL when there are none for the seg being looked at.
static struct
{
	seg_t *line;
	sector_t *front, *back;
	fixed_t f1, f2, c1, c2, bf1, bf2, bc1, bc2;
} hwr_segz;
// What HWR_ProcessSeg draws of a seg is written down while it does it, to be
// drawn again from that (see HWR_WiiSegKeep): HWR_ProjectWall and
// HWR_AddTransparentWall hand it to HWR_WiiSegNote while this is on
static boolean hwr_segnoting = false;
extern INT32 hwr_wiisegbound; // (hw_cache.c) the texture bound for walls: -1 none, -2 not known
void HWR_WiiBindTexture(INT32 tex); // (hw_cache.c) HWR_GetTexture, quicker when it is made
#define SEGOP_WALL 0 // drawn at once, HWR_ProjectWall
#define SEGOP_TRANS 1 // sorted and drawn later, HWR_AddTransparentWall
static void HWR_WiiSegNote(UINT8 kind, const FOutVector *v, const FSurfaceInfo *surf, INT32 tex, FBITFIELD blend,
	boolean fogwall, INT32 light, extracolormap_t *colormap);
static boolean hwr_occfdrawn, hwr_occcdrawn; // the front sector's floor and ceiling are drawn, whole
static float hwr_occfmax, hwr_occcmin; // the highest of that floor, the lowest of that ceiling

// The highest point of a sloped floor, the lowest of a sloped ceiling: at
// one of the sector's corners (a slope is a plane). Kept for the level for a
// slope that never moves, worked out again in every view for one that may.
typedef struct
{
	float fmax, cmin;
	UINT32 fview, cview; // the view they are for (hwr_prepview), 0: none, or:
} occsecbound_t;
#define OCCFORGOOD 0xFFFFFFFFu
static occsecbound_t *occsecbounds = NULL; // PU_LEVEL

static float HWR_WiiOccSlopeBound(sector_t *sec, pslope_t *slope, boolean highest)
{
	float best = highest ? -OCCFAR : OCCFAR;
	size_t i;

	for (i = 0; i < sec->linecount; i++)
	{
		const line_t *ld = sec->lines[i];
		const float a = FIXED_TO_FLOAT(P_GetZAt(slope, ld->v1->x, ld->v1->y));
		const float b = FIXED_TO_FLOAT(P_GetZAt(slope, ld->v2->x, ld->v2->y));
		if (highest)
			best = max(best, max(a, b));
		else
			best = min(best, min(a, b));
	}
	return best;
}

// fmax/cmin of a sector as the walk has it (R_FakeFlat's copy: unknown)
static void HWR_WiiOccSectorBounds(sector_t *sec, float *fmax, float *cmin)
{
	const boolean real = (sec >= sectors && sec < sectors + numsectors);
	occsecbound_t *b = NULL;

	if (real && (sec->f_slope || sec->c_slope))
	{
		if (!occsecbounds)
			occsecbounds = Z_Calloc(numsectors * sizeof (*occsecbounds), PU_LEVEL, &occsecbounds);
		b = &occsecbounds[sec - sectors];
	}

	if (!sec->f_slope)
		*fmax = FIXED_TO_FLOAT(sec->floorheight);
	else if (!b)
		*fmax = OCCFAR;
	else
	{
		const UINT32 want = (sec->f_slope->flags & SL_NODYNAMIC) ? OCCFORGOOD : hwr_prepview;
		if (b->fview != want)
		{
			b->fmax = HWR_WiiOccSlopeBound(sec, sec->f_slope, true);
			b->fview = want;
		}
		*fmax = b->fmax;
	}

	if (!sec->c_slope)
		*cmin = FIXED_TO_FLOAT(sec->ceilingheight);
	else if (!b)
		*cmin = -OCCFAR;
	else
	{
		const UINT32 want = (sec->c_slope->flags & SL_NODYNAMIC) ? OCCFORGOOD : hwr_prepview;
		if (b->cview != want)
		{
			b->cmin = HWR_WiiOccSlopeBound(sec, sec->c_slope, false);
			b->cview = want;
		}
		*cmin = b->cmin;
	}
}

// A view's walk begins (a1: the clipper's half angle) and ends
static void HWR_WiiOccBegin(angle_t a1)
{
	INT32 b;

	if (!hwr_occchecked)
	{
		hwr_occchecked = true;
		hwr_occoff = !FIL_ReadFileOK(va(pandf, srb2home, "heightcull.txt"));
		I_OutputMsg("Walls and floors hidden by height are %s\n", hwr_occoff ? "drawn" : "left out (heightcull.txt is there)");
	}

	hwr_occon = !hwr_occoff && !hwr_xray && !hwr_viewinsolid && a1 < ANGLE_90;
	if (!hwr_occon)
		return;
	occviews++;
	// (a degree and a half inside the walk's wedge, which is three wider than
	// the picture, HWR_WiiFrustumAngle: where the two meet, the clipper's own
	// measure of angles and this one round differently, and a line it leaves
	// out could be one the columns take to be in)
	occulim = (float)tan((double)a1 * (3.14159265358979323846 / 2147483648.0) - 1.5 * (3.14159265358979323846 / 180.0));
	for (b = 0; b < OCCBINS; b++)
	{
		occfwin[b] = -OCCFAR;
		occcwin[b] = OCCFAR;
		occfh[b] = OCCFAR; // (the eye: nothing between it and the first line)
		occch[b] = -OCCFAR;
	}
}

static void HWR_WiiOccEnd(void)
{
	hwr_occon = false;
}

static inline float HWR_WiiOccBinU(INT32 b)
{
	return -occulim + 2.0f * occulim * (float)b / (float)OCCBINS;
}

// Points (x, y) with a low and a high height each, all of a convex piece:
// is all of it covered?
static boolean HWR_WiiOccHidden(const float *xs, const float *ys, const float *zlo, const float *zhi, INT32 n)
{
	float umin = OCCFAR, umax = -OCCFAR, vmin = OCCFAR, vmax = -OCCFAR;
	INT32 i, b0, b1, b;

	for (i = 0; i < n; i++)
	{
		const float dx = xs[i] - gr_viewx, dy = ys[i] - gr_viewy;
		const float f = dx * gr_viewcos + dy * gr_viewsin;
		float rf, u, v1, v2;

		if (f < OCCNEAR)
			return false;
		rf = 1.0f / f;
		u = (dy * gr_viewcos - dx * gr_viewsin) * rf;
		v1 = (zlo[i] - gr_viewz) * rf;
		v2 = (zhi[i] - gr_viewz) * rf;
		if (u < umin) umin = u;
		if (u > umax) umax = u;
		if (v1 < vmin) vmin = v1;
		if (v2 > vmax) vmax = v2;
	}
	if (umax < -occulim || umin > occulim)
		return false; // (the walk's wedge has it out already, or nearly)
	b0 = (INT32)floorf((umin + occulim) / (2.0f * occulim) * OCCBINS);
	b1 = (INT32)floorf((umax + occulim) / (2.0f * occulim) * OCCBINS);
	if (b0 < 0) b0 = 0;
	if (b1 > OCCBINS - 1) b1 = OCCBINS - 1;
	for (b = b0; b <= b1; b++)
		if (!(vmax < occfwin[b] - OCCMARGIN || vmin > occcwin[b] + OCCMARGIN))
			return false;
	return true;
}

// A wall piece as the walls are drawn: 0, 1 the bottom, 3, 2 the top
static boolean HWR_WiiOccWallHidden(const FOutVector *w)
{
	float xs[2], ys[2], lo[2], hi[2];

	occwalls++;
	xs[0] = w[0].x; ys[0] = w[0].z;
	xs[1] = w[1].x; ys[1] = w[1].z;
	lo[0] = min(w[0].y, w[3].y); hi[0] = max(w[0].y, w[3].y);
	lo[1] = min(w[1].y, w[2].y); hi[1] = max(w[1].y, w[2].y);
	if (!HWR_WiiOccHidden(xs, ys, lo, hi, 2))
		return false;
	occwallsleft++;
	return true;
}

// A subsector's floor, ceiling or 3D floor plane at that height or slope
static boolean HWR_WiiOccPlaneHidden(extrasubsector_t *xsub, fixed_t height, pslope_t *slope)
{
	float xs[32], ys[32], zs[32];
	const polyvertex_t *pv;
	INT32 n, i;

	if (!xsub->planepoly || xsub->planepoly->numpts < 3 || xsub->planepoly->numpts > 32)
		return false;
	occplanes++;
	n = xsub->planepoly->numpts;
	pv = xsub->planepoly->pts;
	if (slope)
	{
		const float zd = FIXED_TO_FLOAT(slope->zdelta);
		const float ox = FIXED_TO_FLOAT(slope->o.x), oy = FIXED_TO_FLOAT(slope->o.y), oz = FIXED_TO_FLOAT(slope->o.z);
		const float dx = FIXED_TO_FLOAT(slope->d.x) * zd, dy = FIXED_TO_FLOAT(slope->d.y) * zd;
		for (i = 0; i < n; i++)
		{
			xs[i] = pv[i].x;
			ys[i] = pv[i].y;
			zs[i] = oz + (pv[i].x - ox) * dx + (pv[i].y - oy) * dy;
		}
	}
	else
	{
		const float z = FIXED_TO_FLOAT(height);
		for (i = 0; i < n; i++)
		{
			xs[i] = pv[i].x;
			ys[i] = pv[i].y;
			zs[i] = z;
		}
	}
	if (!HWR_WiiOccHidden(xs, ys, zs, zs, n))
		return false;
	occplanesleft++;
	return true;
}

// The line crossed from p1 to p2: what it and the front sector cover from now
// on (hwr_occseg, hwr_occfdrawn...). shut: the clipper shuts its angle.
static void HWR_WiiOccCover(const polyvertex_t *p1, const polyvertex_t *p2, boolean shut)
{
	const occseg_t *s = &hwr_occseg;
	const float vz = gr_viewz;
	float x1 = p1->x, y1 = p1->y, x2 = p2->x, y2 = p2->y;
	float zf1 = s->zf1, zf2 = s->zf2, zc1 = s->zc1, zc2 = s->zc2;
	float zl1 = s->zl1, zl2 = s->zl2, zu1 = s->zu1, zu2 = s->zu2;
	float g1, g2, u1, u2, w1, w2;
	boolean cut1 = false, cut2 = false;
	INT32 b, b0, b1;

	g1 = (x1 - gr_viewx) * gr_viewcos + (y1 - gr_viewy) * gr_viewsin;
	g2 = (x2 - gr_viewx) * gr_viewcos + (y2 - gr_viewy) * gr_viewsin;
	if (g1 < OCCNEAR && g2 < OCCNEAR)
	{
		// close by or behind: the line crossed before is not known any more
		for (b = 0; b < OCCBINS; b++)
		{
			occfh[b] = -OCCFAR;
			occch[b] = OCCFAR;
		}
		return;
	}
	if (g1 < OCCNEAR || g2 < OCCNEAR)
	{
		// cut where it comes OCCNEAR ahead, the heights with it
		const float t = (OCCNEAR - g1) / (g2 - g1); // 0 at p1, 1 at p2
		const float cx = x1 + t * (x2 - x1), cy = y1 + t * (y2 - y1);
		const float cf = zf1 + t * (zf2 - zf1), cc = zc1 + t * (zc2 - zc1);
		const float cl = zl1 + t * (zl2 - zl1), cu = zu1 + t * (zu2 - zu1);
		if (g1 < OCCNEAR)
		{
			x1 = cx; y1 = cy; zf1 = cf; zc1 = cc; zl1 = cl; zu1 = cu;
			cut1 = true;
		}
		else
		{
			x2 = cx; y2 = cy; zf2 = cf; zc2 = cc; zl2 = cl; zu2 = cu;
			cut2 = true;
		}
		g1 = (x1 - gr_viewx) * gr_viewcos + (y1 - gr_viewy) * gr_viewsin;
		g2 = (x2 - gr_viewx) * gr_viewcos + (y2 - gr_viewy) * gr_viewsin;
	}
	w1 = 1.0f / g1;
	w2 = 1.0f / g2;
	u1 = ((y1 - gr_viewy) * gr_viewcos - (x1 - gr_viewx) * gr_viewsin) * w1;
	u2 = ((y2 - gr_viewy) * gr_viewcos - (x2 - gr_viewx) * gr_viewsin) * w2;
	if (u1 > u2)
	{
		float t;
		boolean c;
#define OCCSWAP(a, b) (t = a, a = b, b = t)
		OCCSWAP(u1, u2); OCCSWAP(w1, w2);
		OCCSWAP(zf1, zf2); OCCSWAP(zc1, zc2); OCCSWAP(zl1, zl2); OCCSWAP(zu1, zu2);
#undef OCCSWAP
		c = cut1; cut1 = cut2; cut2 = c;
	}
	// the part that was cut off goes on to the edge of the view on its side
	if (cut1)
		for (b = 0; b < OCCBINS && HWR_WiiOccBinU(b) < u1; b++)
		{
			occfh[b] = -OCCFAR;
			occch[b] = OCCFAR;
		}
	if (cut2)
		for (b = OCCBINS - 1; b >= 0 && HWR_WiiOccBinU(b + 1) > u2; b--)
		{
			occfh[b] = -OCCFAR;
			occch[b] = OCCFAR;
		}
	if (u2 - u1 < 1e-7f || u2 < -occulim || u1 > occulim)
		return;

	b0 = (INT32)floorf((u1 + occulim) / (2.0f * occulim) * OCCBINS);
	b1 = (INT32)floorf((u2 + occulim) / (2.0f * occulim) * OCCBINS);
	if (b0 < 0) b0 = 0;
	if (b1 > OCCBINS - 1) b1 = OCCBINS - 1;
	{
		// v of each edge along the line is a straight line in u
		const float du = 1.0f / (u2 - u1);
		const float vf1 = (zf1 - vz) * w1, vf2 = (zf2 - vz) * w2;
		const float vc1 = (zc1 - vz) * w1, vc2 = (zc2 - vz) * w2;
		const float vl1 = (zl1 - vz) * w1, vl2 = (zl2 - vz) * w2;
		const float vu1 = (zu1 - vz) * w1, vu2 = (zu2 - vz) * w2;

		for (b = b0; b <= b1; b++)
		{
			const float ua = HWR_WiiOccBinU(b), ub = HWR_WiiOccBinU(b + 1);
			float ta, tb, wa, wb, wmin, wmax, scr, hb, cb;

			if (ua < u1 || ub > u2)
			{
				// some of the column's rays crossed this line last, some another
				occfh[b] = -OCCFAR;
				occch[b] = OCCFAR;
				continue;
			}
			ta = (ua - u1) * du;
			tb = (ub - u1) * du;
			wa = w1 + (w2 - w1) * ta;
			wb = w1 + (w2 - w1) * tb;
			wmin = min(wa, wb);
			wmax = max(wa, wb);

// the height of an edge there (a level one's own, not the same worked back
// from the picture: 1999.9999 is not 2000, and the chain below compares them)
#define OCCH(z1, z2, v1, v2, t, w) ((z1) == (z2) ? (z1) : vz + ((v1) + ((v2) - (v1)) * (t)) / (w))
			// Floor side: up to what height is everything covered at this line?
			scr = (occfwin[b] <= -OCCFAR) ? -OCCFAR
				: (occfwin[b] >= 0.0f ? vz + occfwin[b] / wmax : vz + occfwin[b] / wmin);
			{
				const boolean chain = hwr_occfdrawn && occfh[b] >= hwr_occfmax - OCCHEPS;
				const float hfa = OCCH(zf1, zf2, vf1, vf2, ta, wa), hfb = OCCH(zf1, zf2, vf1, vf2, tb, wb);
				if (s->lower)
				{
					const float hla = OCCH(zl1, zl2, vl1, vl2, ta, wa), hlb = OCCH(zl1, zl2, vl1, vl2, tb, wb);
					hb = (chain || scr >= max(hfa, hfb)) ? max(scr, min(hla, hlb)) : scr;
				}
				else
					hb = chain ? max(scr, min(hfa, hfb)) : scr;
			}
			// Ceiling side: down to what height?
			scr = (occcwin[b] >= OCCFAR) ? OCCFAR
				: (occcwin[b] <= 0.0f ? vz + occcwin[b] / wmax : vz + occcwin[b] / wmin);
			{
				const boolean chain = hwr_occcdrawn && occch[b] <= hwr_occcmin + OCCHEPS;
				const float hca = OCCH(zc1, zc2, vc1, vc2, ta, wa), hcb = OCCH(zc1, zc2, vc1, vc2, tb, wb);
				if (s->upper)
				{
					const float hua = OCCH(zu1, zu2, vu1, vu2, ta, wa), hub = OCCH(zu1, zu2, vu1, vu2, tb, wb);
					cb = (chain || scr <= min(hca, hcb)) ? min(scr, max(hua, hub)) : scr;
				}
				else
					cb = chain ? min(scr, max(hca, hcb)) : scr;
			}
#undef OCCH
			if (hb > -OCCFAR)
			{
				const float v = (hb >= vz) ? (hb - vz) * wmin : (hb - vz) * wmax;
				if (v > occfwin[b])
					occfwin[b] = v;
			}
			if (cb < OCCFAR)
			{
				const float v = (cb <= vz) ? (cb - vz) * wmin : (cb - vz) * wmax;
				if (v < occcwin[b])
					occcwin[b] = v;
			}
			// (what is behind a line the clipper shuts is not walked)
			occfh[b] = shut ? -OCCFAR : hb;
			occch[b] = shut ? OCCFAR : cb;
		}
	}
}

// Does a sector's light list leave parts of its walls out (HWR_SplitWall)?
static boolean HWR_WiiOccCutsSolids(const sector_t *sec)
{
	INT32 i;
	for (i = 0; i < sec->numlights; i++)
		if (sec->lightlist[i].flags & FF_CUTSOLIDS)
			return true;
	return false;
}
#endif

static INT32 drawcount = 0;

// ==========================================================================
// Lighting
// ==========================================================================

void HWR_Lighting(FSurfaceInfo *Surface, INT32 light_level, extracolormap_t *colormap)
{
	RGBA_t poly_color, tint_color, fade_color;

	poly_color.rgba = 0xFFFFFFFF;
	tint_color.rgba = (colormap != NULL) ? (UINT32)colormap->rgba : GL_DEFAULTMIX;
	fade_color.rgba = (colormap != NULL) ? (UINT32)colormap->fadergba : GL_DEFAULTFOG;

	// Crappy backup coloring if you can't do shaders
	if (!(cv_grshaders.value && gr_shadersavailable))
	{
		// be careful, this may get negative for high lightlevel values.
		float tint_alpha, fade_alpha;
		float red, green, blue;
#ifdef _WII
		// This is done for every polygon drawn and the CPU has no square
		// root instruction, look the two below up instead.
		static float roots[256];
		static boolean rootsmade = false;
		const INT32 darkness = 255 - light_level;
		// The answer depends on the light and the two colours only. A level
		// has a few dozen of those, but a view goes from one sector's to
		// another's and back all the time (on Volcanic Valley this function
		// was still a twentieth of the drawing with a cache of the last one),
		// so the answers are kept, 64 of them, each in the place its light
		// and colours pick.
#define LIGHTKEPT 64
		static struct
		{
			INT32 light;
			UINT32 tint, fade, color;
		} kept[LIGHTKEPT];
		static boolean keptmade = false;
		UINT32 slot;

		if (!rootsmade)
		{
			INT32 i;
			for (i = 0; i < 256; i++)
				roots[i] = (float)sqrt(i);
			rootsmade = true;
		}
		if (!keptmade)
		{
			INT32 i;
			for (i = 0; i < LIGHTKEPT; i++)
				kept[i].light = INT32_MIN; // no light level is that
			keptmade = true;
		}

		slot = ((UINT32)light_level * 0x9E3779B1u) ^ (tint_color.rgba * 0x85EBCA77u) ^ (fade_color.rgba * 0xC2B2AE3Du);
		slot = (slot >> 26) & (LIGHTKEPT - 1);
#undef LIGHTKEPT

		if (kept[slot].light == light_level && kept[slot].tint == tint_color.rgba && kept[slot].fade == fade_color.rgba)
			poly_color.rgba = kept[slot].color;
		else
		{
#endif

		red = (float)poly_color.s.red;
		green = (float)poly_color.s.green;
		blue = (float)poly_color.s.blue;

#ifdef _WII
		tint_alpha = (roots[tint_color.s.alpha] * 48) / 255.0f;
		if (darkness <= 0)
			fade_alpha = 0.0f;
		else if (darkness > 255)
			fade_alpha = (float)(sqrt(darkness) * 12) / 255.0f;
		else
			fade_alpha = (roots[darkness] * 12) / 255.0f;
#else
		// 48 is just an arbritrary value that looked relatively okay.
		tint_alpha = (float)(sqrt(tint_color.s.alpha) * 48) / 255.0f;

		// 8 is roughly the brightness of the "close" color in Software, and 16 the brightness of the "far" color.
		// 8 is too bright for dark levels, and 16 is too dark for bright levels.
		// 12 is the compromise value. It doesn't look especially good anywhere, but it's the most balanced.
		// (Also, as far as I can tell, fade_color's alpha is actually not used in Software, so we only use light level.)
		fade_alpha = (float)(sqrt(255-light_level) * 12) / 255.0f;
#endif

		// Clamp the alpha values
		tint_alpha = min(max(tint_alpha, 0.0f), 1.0f);
		fade_alpha = min(max(fade_alpha, 0.0f), 1.0f);

		red = (tint_color.s.red * tint_alpha) + (red * (1.0f - tint_alpha));
		green = (tint_color.s.green * tint_alpha) + (green * (1.0f - tint_alpha));
		blue = (tint_color.s.blue * tint_alpha) + (blue * (1.0f - tint_alpha));

		red = (fade_color.s.red * fade_alpha) + (red * (1.0f - fade_alpha));
		green = (fade_color.s.green * fade_alpha) + (green * (1.0f - fade_alpha));
		blue = (fade_color.s.blue * fade_alpha) + (blue * (1.0f - fade_alpha));

		poly_color.s.red = (UINT8)red;
		poly_color.s.green = (UINT8)green;
		poly_color.s.blue = (UINT8)blue;
#ifdef _WII
		kept[slot].light = light_level;
		kept[slot].tint = tint_color.rgba;
		kept[slot].fade = fade_color.rgba;
		kept[slot].color = poly_color.rgba;
		}
#endif
	}

	Surface->PolyColor.rgba = poly_color.rgba;
	Surface->TintColor.rgba = tint_color.rgba;
	Surface->FadeColor.rgba = fade_color.rgba;
	Surface->LightInfo.light_level = light_level;
	Surface->LightInfo.fade_start = (colormap != NULL) ? colormap->fadestart : 0;
	Surface->LightInfo.fade_end = (colormap != NULL) ? colormap->fadeend : 31;
}

UINT8 HWR_FogBlockAlpha(INT32 light, extracolormap_t *colormap) // Let's see if this can work
{
	RGBA_t realcolor, surfcolor;
	INT32 alpha;

	realcolor.rgba = (colormap != NULL) ? colormap->rgba : GL_DEFAULTMIX;

	if (!(cv_grshaders.value && gr_shadersavailable))
	{
		light = light - (255 - light);

		// Don't go out of bounds
		if (light < 0)
			light = 0;
		else if (light > 255)
			light = 255;

		alpha = (realcolor.s.alpha*255)/25;

		// at 255 brightness, alpha is between 0 and 127, at 0 brightness alpha will always be 255
		surfcolor.s.alpha = (alpha*light) / (2*256) + 255-light;
	}
	else
	{
		surfcolor.s.alpha = (255 - light);
	}

	return surfcolor.s.alpha;
}

static FUINT HWR_CalcWallLight(FUINT lightnum, fixed_t v1x, fixed_t v1y, fixed_t v2x, fixed_t v2y)
{
	INT16 finallight = lightnum;

	if (cv_grfakecontrast.value != 0)
	{
		const UINT8 contrast = 8;
		fixed_t extralight = 0;

		if (cv_grfakecontrast.value == 2) // Smooth setting
		{
			extralight = (-(contrast<<FRACBITS) +
			FixedDiv(AngleFixed(R_PointToAngle2(0, 0,
				abs(v1x - v2x),
				abs(v1y - v2y))), 90<<FRACBITS)
			* (contrast * 2)) >> FRACBITS;
		}
		else
		{
			if (v1y == v2y)
				extralight = -contrast;
			else if (v1x == v2x)
				extralight = contrast;
		}

		if (extralight != 0)
		{
			finallight += extralight;

			if (finallight < 0)
				finallight = 0;
			if (finallight > 255)
				finallight = 255;
		}
	}

	return (FUINT)finallight;
}

#ifdef _WII
// ==========================================================================
// What was drawn, kept
// ==========================================================================
// The walk works out every wall of every seg in sight and every floor and
// ceiling from scratch in every frame (HWR_ProcessSeg, HWR_RenderPlane):
// heights from the sectors and their slopes, pegging, texture coordinates,
// the light list's cuts, the 3D floors' sides, the sky walls, lighting. Next
// to none of it changes from one frame to the next, and none of it depends on
// where the camera is. In the native bench (the game built for a PC with this
// renderer, a counting driver in place of GX, playing the staff replays) the
// two were a third to a half of the processor's drawing on Ancient Tomb and
// Volcanic Valley, depending on how dear its float work is taken to be. So
// what they hand on is written down, the corners of each polygon as a GX
// display list (GXDrv_KeptMake), and the next time the same seg or floor is
// drawn and nothing it was worked out from has changed, that is handed on
// again instead, in the same order: GX draws the same to the last bit (the
// bench, over every frame of seven levels' replays), and the processor
// sends three words for each polygon in place of its corners. What they
// were worked out from goes in as hashes (HWR_WiiSegSig, HWR_RenderPlane).
// A moving floor, a scrolling or animated texture or a flickering light has
// what it touches worked out again, as all of it was before.
//
// They are kept in one ring of memory, each seg, floor and ceiling finding
// its own through a table of places. New ones go at the head; at the start
// of each frame (HWR_WiiKeptAge) the oldest at the tail are moved up to the
// head if they were drawn in the last second and given up otherwise, until
// KEPTFREE is free for the frame (or KEPTMOVES were moved: given up from then
// on). nokeep.txt next to the game turns all of this off.
#define KEPTRING_SIZE (2048u<<10)
#define KEPTFREE (192u<<10) // what a frame begins with, at least
#define KEPTMOVES (48u<<10) // the most a frame moves up
#define KEPTHOT 60 // frames: drawn from within this many, moved up and not given up

// A kept one's head and what is checked and handed on to draw it fit in its
// first 32 bytes, one line of the processor's cache: the native bench (with
// the Broadway's caches) found the walk waiting for memory more than for
// anything else, and the kept ones' heads, checks and walls in two or three
// lines each were a quarter of what it waited for.
typedef struct
{
	UINT32 tag; // what it is (*KEPT_MAGIC) ^ its own place in the ring, 0 once given up
	UINT32 bytes; // all of it, a multiple of 32
	UINT32 stamp; // when it was last drawn from (keptstamp)
	UINT32 *owner; // its place in the tables
} kepthead_t; // 16 bytes

static struct
{
	UINT8 *base;
	UINT32 size;
	UINT32 head; // where the next one goes
	UINT32 tail; // the oldest one
	UINT32 end; // where the ones before the head stop, once it has gone round
	UINT32 count;
	boolean round; // the head has gone round, the tail not yet
} keptring;
static boolean keepoff = false; // nokeep.txt
static boolean keepchecked = false;
// for the profile: given up for room, moved up, given up while GX was waited for
static UINT32 keptdropped, keptmoved, keptsyncs;

// GX reads a kept one's display list some time after it is handed over
// (GXDrv_DrawKept): it may not be written over before then. Each drawing
// from one stamps it with keptstamp: the frames GX is done with
// (GXDrv_FramesDone) times 256, plus the times GX was waited for in this
// frame. keptsafestamp is the stamp from when GX was last known to have done
// all it was given (at the start of a frame, or waited for): one stamped with
// it or later is only given up for room in the middle of a frame once GX has
// caught up (GXDrv_Sync); the quarter of the ring a frame begins with free is
// there to make that rare.
static UINT32 keptstamp = 0, keptsafestamp = 0, keptdoneframe = 0;
#define KEPTSTAMPFRAME 256u

static inline void HWR_WiiKeptUsed(kepthead_t *k)
{
	k->stamp = keptstamp;
}

// Its place in the ring
static inline UINT32 HWR_WiiKeptOffset(const kepthead_t *k)
{
	return (UINT32)((const UINT8 *)k - keptring.base);
}

static void HWR_WiiKeptClear(void)
{
	keptring.head = keptring.tail = keptring.count = 0;
	keptring.end = keptring.size;
	keptring.round = false;
}

// The tail one is gone (given up, or moved up)
static void HWR_WiiKeptPastTail(void)
{
	kepthead_t *k = (kepthead_t *)(keptring.base + keptring.tail);

	k->tag = 0;
	keptring.tail += k->bytes;
	keptring.count--;
	if (keptring.round && keptring.tail >= keptring.end)
	{
		keptring.tail = 0;
		keptring.end = keptring.size;
		keptring.round = false;
	}
	if (!keptring.count)
		HWR_WiiKeptClear();
}

// The bytes free from the head on, in one piece. When there are not this
// many before the end of the ring, the head goes round to its start first.
static UINT32 HWR_WiiKeptRoomAtHead(UINT32 bytes)
{
	if (!keptring.round)
	{
		if (keptring.head + bytes <= keptring.size || !keptring.count)
			return keptring.size - keptring.head;
		// (the rest at the end is left as it is, the tail goes past it there)
		keptring.end = keptring.head;
		keptring.head = 0;
		keptring.round = true;
	}
	return keptring.tail - keptring.head;
}

static kepthead_t *HWR_WiiKeptPlace(UINT32 bytes, UINT32 magic)
{
	kepthead_t *k = (kepthead_t *)(keptring.base + keptring.head);

	k->tag = magic ^ keptring.head;
	k->bytes = bytes;
	k->stamp = keptsafestamp - KEPTSTAMPFRAME; // (not drawn from yet)
	k->owner = NULL;
	keptring.head += bytes;
	keptring.count++;
	return k;
}

// The start of a view: once a frame (GX is done with all the frames before),
// room is made for it. The oldest at the tail is moved up to the head if it
// was drawn from not long ago and is still its owner's, given up otherwise;
// once round the ring at most.
static void HWR_WiiKeptAge(void)
{
	UINT32 looked = 0, moved = 0;

	if (!keptring.base || GXDrv_FramesDone() == keptdoneframe)
		return;
	keptdoneframe = GXDrv_FramesDone();
	keptstamp = keptsafestamp = keptdoneframe * KEPTSTAMPFRAME;

	while (keptring.count && looked < keptring.size)
	{
		kepthead_t *t = (kepthead_t *)(keptring.base + keptring.tail);
		const UINT32 bytes = t->bytes;
		const UINT32 free = keptring.round ? keptring.tail - keptring.head
			: keptring.size - keptring.head + keptring.tail;

		if (free >= KEPTFREE)
			break;
		looked += bytes;
		if (moved < KEPTMOVES && keptstamp - t->stamp <= KEPTHOT * KEPTSTAMPFRAME + (KEPTSTAMPFRAME - 1)
			&& t->owner && *t->owner == 1 + (keptring.tail >> 4)
			&& HWR_WiiKeptRoomAtHead(bytes) >= bytes)
		{
			UINT32 *owner = t->owner;
			const UINT32 stamp = t->stamp;
			kepthead_t *k = HWR_WiiKeptPlace(bytes, t->tag ^ keptring.tail);

			memcpy(k + 1, t + 1, bytes - sizeof (kepthead_t));
			k->stamp = stamp;
			k->owner = owner;
			*owner = 1 + (HWR_WiiKeptOffset(k) >> 4);
			GXDrv_KeptMoved(k, bytes); // (its display lists are read from the new place)
			HWR_WiiKeptPastTail();
			keptmoved++;
			moved += bytes;
			continue;
		}
		HWR_WiiKeptPastTail();
		keptdropped++;
	}
}

// Room for one of this many bytes (a multiple of 32), for owner; NULL if it
// is too big. The oldest is given up for it as needed, GX waited for first
// if it may still read that one (see keptsafestamp).
static kepthead_t *HWR_WiiKeptTake(UINT32 bytes, UINT32 magic, UINT32 *owner)
{
	kepthead_t *k;

	if (!keptring.base || bytes > keptring.size / 4)
		return NULL;
	while (HWR_WiiKeptRoomAtHead(bytes) < bytes)
	{
		if ((INT32)(((kepthead_t *)(keptring.base + keptring.tail))->stamp - keptsafestamp) >= 0)
		{
			GXDrv_Sync();
			if ((keptstamp & (KEPTSTAMPFRAME - 1)) != KEPTSTAMPFRAME - 1)
				keptstamp++; // (after 255 times in a frame, every later one waits again)
			keptsafestamp = keptstamp;
			keptsyncs++;
		}
		HWR_WiiKeptPastTail();
		keptdropped++;
	}
	k = HWR_WiiKeptPlace(bytes, magic);
	k->owner = owner;
	*owner = 1 + (HWR_WiiKeptOffset(k) >> 4);
	return k;
}

// What a table of places points to (1 + place / 16, 0 none), if it is still
// there, of this kind and the table place's own
static inline kepthead_t *HWR_WiiKeptAt(const UINT32 *owner, UINT32 magic)
{
	const UINT32 ref = *owner;
	kepthead_t *k;

	if (!ref)
		return NULL;
	k = (kepthead_t *)(keptring.base + ((ref - 1) << 4));
	if (k->tag != (magic ^ ((ref - 1) << 4)) || k->owner != owner)
		return NULL;
	return k;
}

// A flat's length (its size), looked up through its file's directory only
// when it is another than the one before: most floors in sight are of the
// flat before (HWR_RenderPlane)
static inline size_t HWR_WiiFlatLength(lumpnum_t lumpnum)
{
	static lumpnum_t lastlump = LUMPERROR;
	static size_t lastlen = 0;

	if (lumpnum != lastlump)
	{
		lastlen = W_LumpLength(lumpnum);
		lastlump = lumpnum;
	}
	return lastlen;
}

// R_GetTextureNum, without the call
static inline INT32 HWR_WiiTextureNum(INT32 texnum)
{
	return (texnum < 0 || texnum >= numtextures) ? 0 : texturetranslation[texnum];
}

// The settings that change what HWR_ProcessSeg draws and how HWR_Lighting
// lights it, as one number (HWR_RenderFrame)
static UINT32 keptsettings = 0;
static UINT32 keptsettingsstamp = 0; // the view (wiiworldepoch) they last changed in

static inline void HWR_WiiMix(UINT32 *h, UINT32 v)
{
	h[0] = (h[0] ^ v) * 16777619u;
	h[1] = (h[1] + v) * 0x9E3779B1u;
}

// (a slope that never moves is the same slope as long as it is there)
static inline void HWR_WiiMixSlope(UINT32 *h, const pslope_t *slope)
{
	HWR_WiiMix(h, (UINT32)(size_t)slope);
	if (slope && !(slope->flags & SL_NODYNAMIC))
	{
		HWR_WiiMix(h, (UINT32)slope->o.x);
		HWR_WiiMix(h, (UINT32)slope->o.y);
		HWR_WiiMix(h, (UINT32)slope->o.z);
		HWR_WiiMix(h, (UINT32)slope->d.x);
		HWR_WiiMix(h, (UINT32)slope->d.y);
		HWR_WiiMix(h, (UINT32)slope->zdelta);
	}
}

// The tables of places: for each seg, for each subsector's floor and
// ceiling (with the view their hashes were last found right in,
// HWR_WiiPlaneUnchanged); a 3D floor's planes in a smaller one, by a hash of
// all three
typedef struct
{
	UINT32 ref;
	UINT32 checked;
} planeslot_t;
static UINT32 *segkeptat = NULL;
static planeslot_t *planekeptat = NULL;

// Each seg's ends, the floats of its pv1 and pv2, side by side for the walk
// (HWR_AddLine): half of the segs it looks at face away or are hidden, and
// for those it read the seg (68 bytes, a cache miss of its own) and both its
// ends (two more, the polygons' corners are all over the level) only to find
// that out. A sixth of what MAP35's heaviest views missed the cache for in
// the native bench. Made at a level's first view (the polyobjects are there
// then); a polyobject's seg has SEGENDS_POLY for x1, HWR_Subsector leaves
// those out.
typedef struct
{
	float x1, y1, x2, y2;
} segends_t;
static segends_t *segends = NULL;
static boolean segendsready = false;
#define SEGENDS_POLY 0x7FC0DEADu // (a NaN, compared as bits)

static inline boolean HWR_WiiSegEndsPoly(const segends_t *e)
{
	union { float f; UINT32 u; } x;

	x.f = e->x1;
	return x.u == SEGENDS_POLY;
}

#ifdef GXPROF
// Where the walk's tables are, MEM1 or MEM2 (the misses cost 42 and 112 ns on
// the console, z_zone.c's log line): written down at a level's first view,
// logged with its profile
static char wiitablesat[320];

static const char *HWR_WiiWhere(const void *p, size_t bytes)
{
	const size_t a = (size_t)p, e = a + (bytes ? bytes - 1 : 0);
	const boolean a1 = (a >= 0x80000000u && a < 0x81800000u), e1 = (e >= 0x80000000u && e < 0x81800000u);

	if (!p)
		return "none";
	return (a1 && e1) ? "MEM1" : (!a1 && !e1) ? "MEM2" : "both";
}

static void HWR_WiiTablesAt(void)
{
	snprintf(wiitablesat, sizeof (wiitablesat),
		"segs %s, their ends %s, subsectors %s, nodes %s, sectors %s, sides %s, lines %s, vertexes %s, polygons %s (the first's corners %s), kept walls and floors %s, their tables %s and %s",
		HWR_WiiWhere(segs, numsegs * sizeof (*segs)), HWR_WiiWhere(segends, numsegs * sizeof (*segends)),
		HWR_WiiWhere(subsectors, numsubsectors * sizeof (*subsectors)), HWR_WiiWhere(nodes, numnodes * sizeof (*nodes)),
		HWR_WiiWhere(sectors, numsectors * sizeof (*sectors)), HWR_WiiWhere(sides, numsides * sizeof (*sides)),
		HWR_WiiWhere(lines, numlines * sizeof (*lines)), HWR_WiiWhere(vertexes, numvertexes * sizeof (*vertexes)),
		HWR_WiiWhere(extrasubsectors, addsubsector * sizeof (*extrasubsectors)),
		HWR_WiiWhere((extrasubsectors && addsubsector && extrasubsectors[0].planepoly) ? extrasubsectors[0].planepoly->pts : NULL, sizeof (polyvertex_t)),
		HWR_WiiWhere(keptring.base, keptring.size), HWR_WiiWhere(segkeptat, numsegs * sizeof (*segkeptat)),
		HWR_WiiWhere(planekeptat, addsubsector * 2 * sizeof (*planekeptat)));
}
#endif

static void HWR_WiiSegEndsFill(void)
{
	size_t i;

	segendsready = true;
	for (i = 0; i < numsegs; i++)
	{
		const seg_t *seg = &segs[i];
		segends_t *e = &segends[i];

		if (seg->polyseg || !seg->pv1 || !seg->pv2)
		{
			union { float f; UINT32 u; } x;

			x.u = SEGENDS_POLY;
			e->x1 = e->y1 = e->x2 = e->y2 = x.f;
			if (!seg->polyseg) // (no polygon corners: none of it can be looked at quickly)
			{
				free(segends);
				segends = NULL;
				return;
			}
			continue;
		}
		e->x1 = ((const polyvertex_t *)seg->pv1)->x;
		e->y1 = ((const polyvertex_t *)seg->pv1)->y;
		e->x2 = ((const polyvertex_t *)seg->pv2)->x;
		e->y2 = ((const polyvertex_t *)seg->pv2)->y;
	}
}
#define PLANEFOFKEPT 8192
static UINT32 planefofkeptat[PLANEFOFKEPT];
static size_t planekeptsubs = 0;

// for the profile: segs drawn from what was kept, worked out and kept, worked
// out and not kept; floors and ceilings the same; the most bytes of kept ones
// a view went through, and that view's so far
static UINT32 segkeptdrawn, segkeptmade, segkeptpassed;
// why those segs were not kept: no tables, a setting (hiding by height,
// wallwatch.txt), a polyobject or not one of the level's segs, a sector
// R_FakeFlat stands in for, the camera's own sector, a back sector that is
// not the seg's, a sector not hashed, a hidden view, a wall with no texture
// known, more walls than SEGOPS_MOST, no room in the ring
enum { SEGWHY_TABLE, SEGWHY_SETTING, SEGWHY_POLY, SEGWHY_STANDIN, SEGWHY_VIEWSEC, SEGWHY_BACK, SEGWHY_SECHASH,
	SEGWHY_HIDDEN, SEGWHY_TEXTURE, SEGWHY_MANY, SEGWHY_ROOM, SEGWHYS };
static UINT32 segwhy[SEGWHYS];
static UINT32 planekeptdrawn, planekeptmade, planekeptpassed;
// of the ones drawn as kept, those that were not hashed again (HWR_WiiSegUnchanged, HWR_WiiPlaneUnchanged)
static UINT32 segkeptsame, planekeptsame;
static UINT32 keptviewbytes, keptviewmost;

#ifdef GXPROF
// What keeping saves, timed on the console: one call in eight of each
// kind, as it went (GXDrv_Ticks)
enum
{
	KEPTCLOCK_SEGKEPT, KEPTCLOCK_SEGMADE, KEPTCLOCK_SEGPASSED,
	KEPTCLOCK_PLANEKEPT, KEPTCLOCK_PLANEMADE, KEPTCLOCK_PLANEPASSED,
	KEPTCLOCK_SIGS, // hashing sectors
	KEPTCLOCK_AGE, // making room at the start of a frame
	KEPTCLOCKS
};
static struct
{
	UINT32 calls, timed;
	UINT64 ticks;
} keptclock[KEPTCLOCKS];
static UINT32 keptclockturn = 0;
static INT32 keptclockkind; // what the call being timed turned out to be
#define KEPTCLOCK_BEGIN const boolean keptclocking = ((++keptclockturn & 7) == 0); const UINT32 keptclockstart = keptclocking ? GXDrv_Ticks() : 0
#define KEPTCLOCK_END(kind) do { keptclock[kind].calls++; if (keptclocking) { keptclock[kind].timed++; keptclock[kind].ticks += (UINT32)(GXDrv_Ticks() - keptclockstart); } } while (0)
#else
#define KEPTCLOCK_BEGIN ((void)0)
#define KEPTCLOCK_END(kind) ((void)0)
#endif

// The ring's memory, once, at the start (HWR_Startup), while the heap still
// has it in one piece
static void HWR_WiiKeptStartup(void)
{
	if (keepchecked)
		return;
	keepchecked = true;
	keepoff = FIL_ReadFileOK(va(pandf, srb2home, "nokeep.txt"))
#ifdef BENCH
		|| M_CheckParm("-nokeep")
#endif
		;
#ifdef BENCH
	hwr_benchold = M_CheckParm("-old");
	hwr_benchoff = M_CheckParm("-old1") ? 1 : M_CheckParm("-old2") ? 2 : M_CheckParm("-old3") ? 3 : 0;
	if (hwr_benchold)
		keepoff = true;
#endif
	if (!keepoff)
	{
		keptring.base = memalign(32, KEPTRING_SIZE); // (display lists in it, GXDrv_KeptMake)
		keptring.size = keptring.base ? KEPTRING_SIZE : 0;
	}
	I_OutputMsg("Walls and floors: %s\n", keepoff ? "worked out in every frame (nokeep.txt is there)"
		: keptring.base ? "kept from frame to frame, 2 MB for it" : "worked out in every frame (no memory to keep them)");
}

// A level's polygons were made (HWR_CreatePlanePolygons): nothing kept is of
// any use any more
void HWR_WiiWorldCacheReset(void)
{
	HWR_WiiKeptClear();
	// (from the heap: the levels' memory in MEM1 is for the level's tables)
	free(segkeptat);
	free(planekeptat);
	segkeptat = NULL;
	planekeptat = NULL;
	planekeptsubs = 0;
	free(segends);
	segends = numsegs ? malloc(numsegs * sizeof (*segends)) : NULL;
	segendsready = false;
	memset(planefofkeptat, 0, sizeof (planefofkeptat));
	if (keptring.base && numsegs && addsubsector)
	{
		segkeptat = calloc(numsegs, sizeof (*segkeptat));
		planekeptat = calloc(addsubsector * 2, sizeof (*planekeptat));
		if (!segkeptat || !planekeptat)
		{
			free(segkeptat);
			free(planekeptat);
			segkeptat = NULL;
			planekeptat = NULL;
		}
		else
			planekeptsubs = addsubsector;
	}
	segkeptdrawn = segkeptmade = segkeptpassed = 0;
	planekeptdrawn = planekeptmade = planekeptpassed = 0;
	segkeptsame = planekeptsame = 0;
	keptdropped = keptmoved = keptsyncs = keptviewmost = 0;
}

// --------------------------------------------------------------------------
// A floor or ceiling, kept
// --------------------------------------------------------------------------
#define PLANEKEPT_MAGIC 0x504C4E4Bu

typedef struct
{
	kepthead_t head;
	UINT32 sig[2]; // what it was worked out from and which one it is, hashed (HWR_RenderPlane)
	// what HWR_RenderPlane hands on, the corners in a display list after this
	UINT32 color; // FSurfaceInfo.PolyColor, lit
	UINT32 flagsverts; // its polygon flags (PLANEKEPT_FLAGS) and how many corners it has (over PLANEKEPT_VERTSHIFT)
} planekept_t; // 32 bytes (the display list after it is on 32)
typedef char planekept_size_check[(sizeof (planekept_t) == 32) ? 1 : -1];
#define PLANEKEPT_VERTSHIFT 19 // (no PF_ flag is that high)
#define PLANEKEPT_FLAGS ((1u << PLANEKEPT_VERTSHIFT) - 1)
#define PLANEKEPT_MOSTVERTS ((1u << (32 - PLANEKEPT_VERTSHIFT)) - 1)

// Where a floor or ceiling's place is in the tables, and when its hashes
// were last found right (none for a 3D floor's)
static UINT32 *HWR_WiiPlaneRef(const extrasubsector_t *xsub, boolean isceiling, const sector_t *fofsector, UINT32 **checked)
{
	const size_t n = (size_t)(xsub - extrasubsectors);

	*checked = NULL;
	if (!planekeptat || xsub < extrasubsectors || n >= planekeptsubs)
		return NULL;
	if (!fofsector)
	{
		planeslot_t *slot = &planekeptat[n * 2 + (isceiling ? 1 : 0)];
		*checked = &slot->checked;
		return &slot->ref;
	}
	return &planefofkeptat[((UINT32)n * 2654435761u ^ (UINT32)(fofsector - sectors) * 40503u ^ (isceiling ? 0x9E3779B1u : 0))
		>> 19 & (PLANEFOFKEPT - 1)];
}

static void HWR_WiiSectorSigMake(sector_t *sec);
static inline boolean HWR_WiiSectorSig(sector_t *sec, UINT32 *out);

// A sector's own floor or ceiling (gr_frontsector's, not a 3D floor's):
// since its hashes were last found right (checked, a view), has nothing they
// are made from changed? Its sector's hashes (wiisig: heights, slopes, flats,
// light, light list; wiiflat: offsets, turn, the light of a sector it takes
// its light from), an animated floor's frame, the settings, and what is not
// followed one by one: if so it is drawn as kept without hashing it again.
// The sector's hashes must be this view's (HWR_WiiSectorSig).
static inline boolean HWR_WiiPlaneUnchanged(UINT32 checked, boolean isceiling)
{
	const sector_t *sec = gr_frontsector;
	const INT32 pic = isceiling ? sec->ceilingpic : sec->floorpic;

	return checked && sec->wiisigchanged < checked && sec->wiiflatchanged < checked
		&& keptsettingsstamp < checked && wiiallstamp < checked
		&& (size_t)pic < numlevelflats && (!levelflats[pic].speed || wiiflatanimstamp < checked);
}

// A floor or ceiling as it was kept, handed on again
static inline void HWR_WiiPlaneDrawKept(planekept_t *kept)
{
	FSurfaceInfo lit;
	const FBITFIELD flags = kept->flagsverts & PLANEKEPT_FLAGS;

	planekeptdrawn++;
#ifdef GXPROF
	keptclockkind = KEPTCLOCK_PLANEKEPT;
#endif
	keptviewbytes += kept->head.bytes;
	HWR_WiiKeptUsed(&kept->head);
	lit.PolyColor.rgba = kept->color;
	HWD.pfnSetShader((flags & PF_Fog) ? 6 : (flags & PF_Ripple) ? 5 : 1);
	GXDrv_DrawKept(&lit, kept + 1, kept->flagsverts >> PLANEKEPT_VERTSHIFT, flags);
}
#endif

// ==========================================================================
// Floor and ceiling generation from subsectors
// ==========================================================================

// HWR_RenderPlane
// Render a floor or ceiling convex polygon
#ifdef _WII
static void HWR_RenderPlaneNow(extrasubsector_t *xsub, boolean isceiling, fixed_t fixedheight, FBITFIELD PolyFlags, INT32 lightlevel, lumpnum_t lumpnum, sector_t *FOFsector, UINT8 alpha, extracolormap_t *planecolormap);

// (timed, see keptclock)
void HWR_RenderPlane(extrasubsector_t *xsub, boolean isceiling, fixed_t fixedheight, FBITFIELD PolyFlags, INT32 lightlevel, lumpnum_t lumpnum, sector_t *FOFsector, UINT8 alpha, extracolormap_t *planecolormap)
{
#ifdef GXPROF
	KEPTCLOCK_BEGIN;
	keptclockkind = KEPTCLOCK_PLANEPASSED;
#endif
	HWR_RenderPlaneNow(xsub, isceiling, fixedheight, PolyFlags, lightlevel, lumpnum, FOFsector, alpha, planecolormap);
#ifdef GXPROF
	KEPTCLOCK_END(keptclockkind);
#endif
}

static void HWR_RenderPlaneNow(extrasubsector_t *xsub, boolean isceiling, fixed_t fixedheight, FBITFIELD PolyFlags, INT32 lightlevel, lumpnum_t lumpnum, sector_t *FOFsector, UINT8 alpha, extracolormap_t *planecolormap)
#else
void HWR_RenderPlane(extrasubsector_t *xsub, boolean isceiling, fixed_t fixedheight, FBITFIELD PolyFlags, INT32 lightlevel, lumpnum_t lumpnum, sector_t *FOFsector, UINT8 alpha, extracolormap_t *planecolormap)
#endif
{
	polyvertex_t *  pv;
	float           height; //constant y for all points on the convex flat polygon
	FOutVector      *v3d;
	INT32             nrPlaneVerts;   //verts original define of convex flat polygon
	INT32             i;
	float           flatxref,flatyref;
	float fflatsize, rflatsize;
	INT32 flatflag;
	size_t len;
	float scrollx = 0.0f, scrolly = 0.0f;
	angle_t angle = 0;
	FSurfaceInfo    Surf;
	fixed_t tempxsow, tempytow;
#ifdef ESLOPE
	pslope_t *slope = NULL;
#endif

	static FOutVector *planeVerts = NULL;
	static UINT16 numAllocedPlaneVerts = 0;
#ifdef _WII
	UINT32 *keptref = NULL, *keptchecked = NULL;
	planekept_t *kept;
	UINT32 keptsig[2] = {0, 0};
	boolean keptfast = false; // HWR_WiiPlaneUnchanged can be asked about it
#endif

	// no convex poly were generated for this subsector
	if (!xsub->planepoly)
		return;
	HWR_PROFCOUNT(GXCOUNT_PLANES);

#ifdef ESLOPE
	// Get the slope pointer to simplify future code
	if (FOFsector)
	{
		if (FOFsector->f_slope && !isceiling)
			slope = FOFsector->f_slope;
		else if (FOFsector->c_slope && isceiling)
			slope = FOFsector->c_slope;
	}
	else
	{
		if (gr_frontsector->f_slope && !isceiling)
			slope = gr_frontsector->f_slope;
		else if (gr_frontsector->c_slope && isceiling)
			slope = gr_frontsector->c_slope;
	}

#ifndef _WII
	// Set fixedheight to the slope's height from our viewpoint, if we have a slope
	if (slope)
		fixedheight = P_GetZAt(slope, viewx, viewy);
#else
	// (not needed: every corner of a sloped one is worked out from the
	// slope's plane below)
#endif
#endif

#ifdef _WII
	// Drawn as it was kept, if nothing it is worked out from has changed
	// (see "What was drawn, kept")
	if (keptring.base && (keptref = HWR_WiiPlaneRef(xsub, isceiling, FOFsector, &keptchecked)) != NULL)
	{
		const sector_t *osec = FOFsector ? FOFsector : gr_frontsector;

		// A sector's own (not one R_FakeFlat stands in for, and one whose
		// hashes cover all: wiisig is 0 otherwise) is looked at through the
		// sector's hashes first
		if (keptchecked && gr_frontsector >= sectors && gr_frontsector < sectors + numsectors)
		{
			UINT32 secsig[2];

			keptfast = HWR_WiiSectorSig(gr_frontsector, secsig);
			if (keptfast && HWR_WiiPlaneUnchanged(*keptchecked, isceiling)
				&& (kept = (planekept_t *)HWR_WiiKeptAt(keptref, PLANEKEPT_MAGIC)) != NULL)
			{
				planekeptsame++;
				HWR_WiiPlaneDrawKept(kept);
				return;
			}
		}

		keptsig[0] = 2166136261u;
		keptsig[1] = 0x510E527Fu;
		// (which one it is: a 3D floor's planes share places in the table)
		HWR_WiiMix(keptsig, (UINT32)(size_t)xsub);
		HWR_WiiMix(keptsig, (UINT32)(size_t)FOFsector);
		HWR_WiiMix(keptsig, (UINT32)isceiling);
		HWR_WiiMixSlope(keptsig, slope);
		HWR_WiiMix(keptsig, slope ? 0 : (UINT32)fixedheight);
		HWR_WiiMix(keptsig, (UINT32)lumpnum); // (its size, len below, goes with it)
		if (osec)
		{
			HWR_WiiMix(keptsig, (UINT32)(isceiling ? osec->ceiling_xoffs : osec->floor_xoffs));
			HWR_WiiMix(keptsig, (UINT32)(isceiling ? osec->ceiling_yoffs : osec->floor_yoffs));
			HWR_WiiMix(keptsig, (UINT32)(isceiling ? osec->ceilingpic_angle : osec->floorpic_angle));
		}
		HWR_WiiMix(keptsig, (UINT32)lightlevel);
		HWR_WiiMix(keptsig, (UINT32)(size_t)planecolormap);
		HWR_WiiMix(keptsig, (UINT32)PolyFlags);
		HWR_WiiMix(keptsig, (UINT32)alpha);
		HWR_WiiMix(keptsig, keptsettings);

		kept = (planekept_t *)HWR_WiiKeptAt(keptref, PLANEKEPT_MAGIC);
		if (kept && kept->sig[0] == keptsig[0] && kept->sig[1] == keptsig[1])
		{
			if (keptchecked)
				*keptchecked = keptfast ? wiiworldepoch : 0;
			HWR_WiiPlaneDrawKept(kept);
			return;
		}
	}
	len = HWR_WiiFlatLength(lumpnum);
#endif

	height = FIXED_TO_FLOAT(fixedheight);

	pv  = xsub->planepoly->pts;
	nrPlaneVerts = xsub->planepoly->numpts;

	if (nrPlaneVerts < 3)   //not even a triangle ?
		return;

	// Allocate plane-vertex buffer if we need to
	if (!planeVerts || nrPlaneVerts > numAllocedPlaneVerts)
	{
		numAllocedPlaneVerts = (UINT16)nrPlaneVerts;
		Z_Free(planeVerts);
		Z_Malloc(numAllocedPlaneVerts * sizeof (FOutVector), PU_LEVEL, &planeVerts);
	}

#ifndef _WII
	len = W_LumpLength(lumpnum);
#endif

	switch (len)
	{
		case 4194304: // 2048x2048 lump
			fflatsize = 2048.0f;
			flatflag = 2047;
			break;
		case 1048576: // 1024x1024 lump
			fflatsize = 1024.0f;
			flatflag = 1023;
			break;
		case 262144:// 512x512 lump
			fflatsize = 512.0f;
			flatflag = 511;
			break;
		case 65536: // 256x256 lump
			fflatsize = 256.0f;
			flatflag = 255;
			break;
		case 16384: // 128x128 lump
			fflatsize = 128.0f;
			flatflag = 127;
			break;
		case 1024: // 32x32 lump
			fflatsize = 32.0f;
			flatflag = 31;
			break;
		default: // 64x64 lump
			fflatsize = 64.0f;
			flatflag = 63;
			break;
	}

#ifdef _WII
	// Two divisions for every corner of every floor and ceiling in sight,
	// some ten thousand a frame, and six more for each floor, on a processor
	// that takes seventeen cycles over one. A flat's size is a power of two:
	// times one over it is the same number to the last bit.
	rflatsize = 1.0f/fflatsize;

	// reference point for flat texture coord for each vertex around the polygon
	flatxref = (float)(((fixed_t)pv->x & (~flatflag)) * rflatsize);
	flatyref = (float)(((fixed_t)pv->y & (~flatflag)) * rflatsize);
#else
	rflatsize = 1.0f/fflatsize;

	// reference point for flat texture coord for each vertex around the polygon
	flatxref = (float)(((fixed_t)pv->x & (~flatflag)) / fflatsize);
	flatyref = (float)(((fixed_t)pv->y & (~flatflag)) / fflatsize);
#endif

	// transform
	v3d = planeVerts;

	if (FOFsector != NULL)
	{
		if (!isceiling) // it's a floor
		{
			scrollx = FIXED_TO_FLOAT(FOFsector->floor_xoffs)*rflatsize;
			scrolly = FIXED_TO_FLOAT(FOFsector->floor_yoffs)*rflatsize;
			angle = FOFsector->floorpic_angle;
		}
		else // it's a ceiling
		{
			scrollx = FIXED_TO_FLOAT(FOFsector->ceiling_xoffs)*rflatsize;
			scrolly = FIXED_TO_FLOAT(FOFsector->ceiling_yoffs)*rflatsize;
			angle = FOFsector->ceilingpic_angle;
		}
	}
	else if (gr_frontsector)
	{
		if (!isceiling) // it's a floor
		{
			scrollx = FIXED_TO_FLOAT(gr_frontsector->floor_xoffs)*rflatsize;
			scrolly = FIXED_TO_FLOAT(gr_frontsector->floor_yoffs)*rflatsize;
			angle = gr_frontsector->floorpic_angle;
		}
		else // it's a ceiling
		{
			scrollx = FIXED_TO_FLOAT(gr_frontsector->ceiling_xoffs)*rflatsize;
			scrolly = FIXED_TO_FLOAT(gr_frontsector->ceiling_yoffs)*rflatsize;
			angle = gr_frontsector->ceilingpic_angle;
		}
	}


	if (angle) // Only needs to be done if there's an altered angle
	{

		angle = InvAngle(angle)>>ANGLETOFINESHIFT;

		// This needs to be done so that it scrolls in a different direction after rotation like software
		/*tempxsow = FLOAT_TO_FIXED(scrollx);
		tempytow = FLOAT_TO_FIXED(scrolly);
		scrollx = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
		scrolly = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINESINE(angle)) + FixedMul(tempytow, FINECOSINE(angle))));*/

		// This needs to be done so everything aligns after rotation
		// It would be done so that rotation is done, THEN the translation, but I couldn't get it to rotate AND scroll like software does
		tempxsow = FLOAT_TO_FIXED(flatxref);
		tempytow = FLOAT_TO_FIXED(flatyref);
		flatxref = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
		flatyref = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINESINE(angle)) + FixedMul(tempytow, FINECOSINE(angle))));
	}



#if defined (_WII) && defined (ESLOPE)
	// A sloped plane's height at each corner, as a plane in floats: the
	// fixed point way took two conversions to fixed, three 64-bit products
	// and one back for every corner (Volcanic Valley is thousands of sloped
	// subsectors). Hundredths of a unit from P_GetZAt's at most, drawing only.
	{
		float slox = 0.0f, sloy = 0.0f, sloz = 0.0f, slodx = 0.0f, slody = 0.0f;
		if (slope)
		{
			const float zd = FIXED_TO_FLOAT(slope->zdelta);
			slox = FIXED_TO_FLOAT(slope->o.x);
			sloy = FIXED_TO_FLOAT(slope->o.y);
			sloz = FIXED_TO_FLOAT(slope->o.z);
			slodx = FIXED_TO_FLOAT(slope->d.x) * zd;
			slody = FIXED_TO_FLOAT(slope->d.y) * zd;
		}
#endif
	for (i = 0; i < nrPlaneVerts; i++,v3d++,pv++)
	{
		// Hurdler: add scrolling texture on floor/ceiling
#ifdef _WII
		v3d->s = (float)((pv->x * rflatsize) - flatxref + scrollx);
		v3d->t = (float)(flatyref - (pv->y * rflatsize) + scrolly);
#else
		v3d->s = (float)((pv->x / fflatsize) - flatxref + scrollx);
		v3d->t = (float)(flatyref - (pv->y / fflatsize) + scrolly);
#endif

		//v3d->s = (float)(pv->x / fflatsize);
		//v3d->t = (float)(pv->y / fflatsize);

		// Need to rotate before translate
		if (angle) // Only needs to be done if there's an altered angle
		{
			tempxsow = FLOAT_TO_FIXED(v3d->s);
			tempytow = FLOAT_TO_FIXED(v3d->t);
			v3d->s = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
			v3d->t = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINESINE(angle)) + FixedMul(tempytow, FINECOSINE(angle))));
		}

		//v3d->s = (float)(v3d->s - flatxref + scrollx);
		//v3d->t = (float)(flatyref - v3d->t + scrolly);

		v3d->x = pv->x;
		v3d->y = height;
		v3d->z = pv->y;

#ifdef ESLOPE
		if (slope)
		{
#ifdef _WII
			v3d->y = sloz + (pv->x - slox) * slodx + (pv->y - sloy) * slody;
#else
			fixedheight = P_GetZAt(slope, FLOAT_TO_FIXED(pv->x), FLOAT_TO_FIXED(pv->y));
			v3d->y = FIXED_TO_FLOAT(fixedheight);
#endif
		}
#endif
	}
#if defined (_WII) && defined (ESLOPE)
	}
#endif

	HWR_Lighting(&Surf, lightlevel, planecolormap);

	if (PolyFlags & (PF_Translucent|PF_Fog))
	{
		Surf.PolyColor.s.alpha = (UINT8)alpha;
		PolyFlags |= PF_Modulated;
	}
	else
		PolyFlags |= PF_Masked|PF_Modulated;

	if (PolyFlags & PF_Fog)
		HWD.pfnSetShader(6);	// fog shader
	else if (PolyFlags & PF_Ripple)
		HWD.pfnSetShader(5);	// water shader
	else
		HWD.pfnSetShader(1);	// floor shader

	HWD.pfnDrawPolygon(&Surf, planeVerts, nrPlaneVerts, PolyFlags);

#ifdef _WII
	if (!keptref)
	{
		planekeptpassed++;
		return;
	}
	if ((UINT32)nrPlaneVerts > PLANEKEPT_MOSTVERTS || (PolyFlags & ~PLANEKEPT_FLAGS))
	{
		planekeptpassed++;
		return;
	}
	kept = (planekept_t *)HWR_WiiKeptTake(sizeof (planekept_t) + GXDrv_KeptBytes(nrPlaneVerts), PLANEKEPT_MAGIC, keptref);
	if (!kept)
		return;
	if (keptchecked)
		*keptchecked = keptfast ? wiiworldepoch : 0;
	kept->sig[0] = keptsig[0];
	kept->sig[1] = keptsig[1];
	kept->color = Surf.PolyColor.rgba;
	kept->flagsverts = (UINT32)PolyFlags | ((UINT32)nrPlaneVerts << PLANEKEPT_VERTSHIFT);
	GXDrv_KeptMake(kept + 1, planeVerts, nrPlaneVerts);
	planekeptmade++;
#ifdef GXPROF
	keptclockkind = KEPTCLOCK_PLANEMADE;
#endif
	keptviewbytes += kept->head.bytes;
#endif
}

#ifdef WALLSPLATS
static void HWR_DrawSegsSplats(FSurfaceInfo * pSurf)
{
	FOutVector wallVerts[4];
	wallsplat_t *splat;
	GLPatch_t *gpatch;
	fixed_t i;
	// seg bbox
	fixed_t segbbox[4];

	M_ClearBox(segbbox);
	M_AddToBox(segbbox,
		FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->x),
		FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->y));
	M_AddToBox(segbbox,
		FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->x),
		FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->y));

	splat = (wallsplat_t *)gr_curline->linedef->splats;
	for (; splat; splat = splat->next)
	{
		//BP: don't draw splat extern to this seg
		//    this is quick fix best is explain in logboris.txt at 12-4-2000
		if (!M_PointInBox(segbbox,splat->v1.x,splat->v1.y) && !M_PointInBox(segbbox,splat->v2.x,splat->v2.y))
			continue;

		gpatch = W_CachePatchNum(splat->patch, PU_CACHE);
		HWR_GetPatch(gpatch);

		wallVerts[0].x = wallVerts[3].x = FIXED_TO_FLOAT(splat->v1.x);
		wallVerts[0].z = wallVerts[3].z = FIXED_TO_FLOAT(splat->v1.y);
		wallVerts[2].x = wallVerts[1].x = FIXED_TO_FLOAT(splat->v2.x);
		wallVerts[2].z = wallVerts[1].z = FIXED_TO_FLOAT(splat->v2.y);

		i = splat->top;
		if (splat->yoffset)
			i += *splat->yoffset;

		wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(i)+(SHORT(gpatch->height)>>1);
		wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(i)-(SHORT(gpatch->height)>>1);

		wallVerts[3].s = wallVerts[3].t = wallVerts[2].s = wallVerts[0].t = 0.0f;
		wallVerts[1].s = wallVerts[1].t = wallVerts[2].t = wallVerts[0].s = 1.0f;

		switch (splat->flags & SPLATDRAWMODE_MASK)
		{
			case SPLATDRAWMODE_OPAQUE :
				pSurf.PolyColor.s.alpha = 0xff;
				i = PF_Translucent;
				break;
			case SPLATDRAWMODE_TRANS :
				pSurf.PolyColor.s.alpha = 128;
				i = PF_Translucent;
				break;
			case SPLATDRAWMODE_SHADE :
				pSurf.PolyColor.s.alpha = 0xff;
				i = PF_Substractive;
				break;
		}

		HWD.pfnSetShader(2);	// wall shader
		HWD.pfnDrawPolygon(&pSurf, wallVerts, 4, i|PF_Modulated|PF_Decal);
	}
}
#endif

FBITFIELD HWR_TranstableToAlpha(INT32 transtablenum, FSurfaceInfo *pSurf)
{
	switch (transtablenum)
	{
		case tr_trans10 : pSurf->PolyColor.s.alpha = 0xe6;return  PF_Translucent;
		case tr_trans20 : pSurf->PolyColor.s.alpha = 0xcc;return  PF_Translucent;
		case tr_trans30 : pSurf->PolyColor.s.alpha = 0xb3;return  PF_Translucent;
		case tr_trans40 : pSurf->PolyColor.s.alpha = 0x99;return  PF_Translucent;
		case tr_trans50 : pSurf->PolyColor.s.alpha = 0x80;return  PF_Translucent;
		case tr_trans60 : pSurf->PolyColor.s.alpha = 0x66;return  PF_Translucent;
		case tr_trans70 : pSurf->PolyColor.s.alpha = 0x4c;return  PF_Translucent;
		case tr_trans80 : pSurf->PolyColor.s.alpha = 0x33;return  PF_Translucent;
		case tr_trans90 : pSurf->PolyColor.s.alpha = 0x19;return  PF_Translucent;
	}
	return PF_Translucent;
}

// ==========================================================================
// Wall generation from subsector segs
// ==========================================================================

#if defined (_WII) && defined (GXPROF)
// A wall of the ice level (MAP17) went from one look to another and back in
// every picture, on its first lap only, and nothing read from the code says
// why. Each piece of wall drawn remembers how it looked in the last two
// pictures; one that looks as it did two pictures ago and not as in the
// last one has flickered, and what changed is written to the log at the end
// of the level. The views drawn from inside a wall are written down too.
extern INT32 hwr_wiilasttexture; // (hw_cache.c, HWR_GetTexture)

typedef struct
{
	INT32 texnum;      // the game's texture
	const void *gxmem; // where GX has it
	UINT32 color;      // what the light made of it
	INT32 light;       // and what that was worked out from
	INT32 colormap;
} walllook_t;

typedef struct
{
	UINT32 key;          // the seg and the piece's heights
	UINT32 view, before; // the pictures the two looks are from
	walllook_t last, prev;
} wallseen_t;

#define WALLSEEN 4096
static wallseen_t wallseen[WALLSEEN];
static UINT32 wallview = 0; // pictures drawn (the views anyone sees)
static boolean wallwatch = false; // a view anyone sees is being drawn
// Each wall's look is only noted (HWR_WiiNoteWall) with wallwatch.txt next to
// the game: it found nothing from the forty-sixth build on, and costs a
// table lookup for every wall in every frame
static boolean wallflickon = false, wallflickchecked = false;

#define WALLFLICKERS 16
static struct
{
	tic_t time;
	INT32 line, side, sector, numlights;
	float top, bottom;
	fixed_t x, y, z;
	walllook_t a, b;
} wallflicker[WALLFLICKERS];
static UINT32 wallflickers = 0;

// The view's own kart was not drawn in a picture (on Sand Valley it went
// missing for a second with the level all there): whether the walk came to
// its sector at all, and whether HWR_ProjectSprite then made it a sprite.
static mobj_t *wallwatchmo = NULL; // the kart watched in this view
static boolean wallmoasked, wallmomade;
#define KARTMISSING 12
static struct
{
	tic_t time;
	boolean visited, asked, insolid;
	INT32 viewsec, mosec;
	fixed_t x, y, z, mx, my, mz;
} kartmissing[KARTMISSING];
static UINT32 kartmissings = 0, kartmissingsince = 0;

#define INWALLVIEWS 12
static struct
{
	tic_t time;
	INT32 sector, line; // line: the 3D floor's, -1 for the sector itself
	fixed_t x, y, z, floor, ceiling;
} inwallview[INWALLVIEWS];
static UINT32 inwallviews = 0, inwallsince = 0;

static boolean HWR_WiiSameLook(const walllook_t *a, const walllook_t *b)
{
	return a->texnum == b->texnum && a->gxmem == b->gxmem && a->color == b->color
		&& a->light == b->light && a->colormap == b->colormap;
}

static void HWR_WiiNoteWall(FOutVector *wallVerts, FSurfaceInfo *pSurf, FBITFIELD blendmode, INT32 lightlevel, extracolormap_t *wallcolormap)
{
	union { float f; UINT32 u; } top, bottom;
	walllook_t now;
	wallseen_t *seen;
	UINT32 key;

	if (!wallwatch || !wallflickon || !gr_curline || gr_curline == &hwr_xrayseg || (blendmode & PF_NoTexture))
		return;

	top.f = wallVerts[3].y;
	bottom.f = wallVerts[0].y;
	key = (UINT32)(gr_curline - segs) * 2654435761u ^ top.u * 40503u ^ bottom.u * 2246822519u;
	seen = &wallseen[(key >> 20) & (WALLSEEN - 1)];

	now.texnum = hwr_wiilasttexture;
	now.gxmem = GXDrv_ProfBoundTexture();
	now.color = pSurf->PolyColor.rgba;
	now.light = lightlevel;
	now.colormap = wallcolormap ? (INT32)(wallcolormap - extra_colormaps) : -1;

	if (seen->key != key)
	{
		seen->key = key;
		seen->view = wallview;
		seen->before = 0;
		seen->last = now;
		return;
	}
	if (seen->view == wallview)
		return; // (drawn twice in one picture: the first one counts)

	if (seen->view == wallview - 1 && seen->before == wallview - 2
		&& !HWR_WiiSameLook(&seen->last, &seen->prev) && HWR_WiiSameLook(&now, &seen->prev))
	{
		if (wallflickers < WALLFLICKERS)
		{
			wallflicker[wallflickers].time = leveltime;
			wallflicker[wallflickers].line = gr_curline->linedef ? (INT32)(gr_curline->linedef - lines) : -1;
			wallflicker[wallflickers].side = gr_curline->side;
			wallflicker[wallflickers].sector = gr_curline->frontsector ? (INT32)(gr_curline->frontsector - sectors) : -1;
			wallflicker[wallflickers].numlights = gr_frontsector ? gr_frontsector->numlights : -1;
			wallflicker[wallflickers].top = top.f;
			wallflicker[wallflickers].bottom = bottom.f;
			wallflicker[wallflickers].x = viewx;
			wallflicker[wallflickers].y = viewy;
			wallflicker[wallflickers].z = viewz;
			wallflicker[wallflickers].a = now;
			wallflicker[wallflickers].b = seen->last;
		}
		wallflickers++;
	}

	seen->prev = seen->last;
	seen->before = seen->view;
	seen->last = now;
	seen->view = wallview;
}

static void HWR_WiiWallLookText(char *buf, size_t size, const walllook_t *look)
{
	snprintf(buf, size, "%.8s (GX %p), colour %08x, light %d, colormap %d",
		(look->texnum >= 0 && (size_t)look->texnum < (size_t)numtextures && textures[look->texnum]) ? textures[look->texnum]->name : "?",
		look->gxmem, (unsigned)look->color, (int)look->light, (int)look->colormap);
}

void HWR_WiiWallReport(void)
{
	UINT32 i;
	char a[96], b[96];

	I_OutputMsg("GX profile, hidden by height and left out: %u of %u wall pieces, %u of %u floors and ceilings, over %u views\n",
		(unsigned)occwallsleft, (unsigned)occwalls, (unsigned)occplanesleft, (unsigned)occplanes, (unsigned)occviews);
	I_OutputMsg("GX profile, runs of views with the camera inside a wall or a solid 3D floor: %u\n", (unsigned)inwallviews);
	for (i = 0; i < inwallviews && i < INWALLVIEWS; i++)
		I_OutputMsg("GX profile,   %u.%02u s in: sector %d, %s %d, from %d to %d high, camera at %d %d %d\n",
			(unsigned)(inwallview[i].time/TICRATE), (unsigned)((inwallview[i].time%TICRATE)*100/TICRATE),
			(int)inwallview[i].sector, inwallview[i].line < 0 ? "itself" : "the 3D floor of line", (int)inwallview[i].line,
			(int)(inwallview[i].floor>>FRACBITS), (int)(inwallview[i].ceiling>>FRACBITS),
			(int)(inwallview[i].x>>FRACBITS), (int)(inwallview[i].y>>FRACBITS), (int)(inwallview[i].z>>FRACBITS));

	I_OutputMsg("GX profile, runs of pictures without the view's own kart (not flashing, not hidden): %u\n", (unsigned)kartmissings);
	for (i = 0; i < kartmissings && i < KARTMISSING; i++)
		I_OutputMsg("GX profile,   %u.%02u s in: its sector %d %s, %s; camera in sector %d%s at %d %d %d, kart at %d %d %d\n",
			(unsigned)(kartmissing[i].time/TICRATE), (unsigned)((kartmissing[i].time%TICRATE)*100/TICRATE),
			(int)kartmissing[i].mosec, kartmissing[i].visited ? "was walked into" : "was not walked into",
			kartmissing[i].asked ? "its sprite was asked for and not made" : "its sprite was not asked for",
			(int)kartmissing[i].viewsec, kartmissing[i].insolid ? " (where nothing fits)" : "",
			(int)(kartmissing[i].x>>FRACBITS), (int)(kartmissing[i].y>>FRACBITS), (int)(kartmissing[i].z>>FRACBITS),
			(int)(kartmissing[i].mx>>FRACBITS), (int)(kartmissing[i].my>>FRACBITS), (int)(kartmissing[i].mz>>FRACBITS));

	I_OutputMsg("GX profile, segs whose walls were drawn as they were kept: %u (%u without hashing again), worked out and kept: %u, worked out and not kept: %u; floors and ceilings: %u (%u), %u, %u; kept ones given up for room: %u (GX waited for first %u times), moved up %u; the most a view went through %u KB\n",
		(unsigned)segkeptdrawn, (unsigned)segkeptsame, (unsigned)segkeptmade, (unsigned)segkeptpassed,
		(unsigned)planekeptdrawn, (unsigned)planekeptsame, (unsigned)planekeptmade, (unsigned)planekeptpassed, (unsigned)keptdropped, (unsigned)keptsyncs,
		(unsigned)keptmoved, (unsigned)(keptviewmost>>10));
	I_OutputMsg("GX profile, segs not kept for: no tables %u, a setting %u, polyobject %u, stand-in sector %u, the camera's sector %u, other back sector %u, sector not hashed %u, hidden view %u, a wall without a known texture %u, too many walls %u, no room %u\n",
		(unsigned)segwhy[SEGWHY_TABLE], (unsigned)segwhy[SEGWHY_SETTING], (unsigned)segwhy[SEGWHY_POLY], (unsigned)segwhy[SEGWHY_STANDIN],
		(unsigned)segwhy[SEGWHY_VIEWSEC], (unsigned)segwhy[SEGWHY_BACK], (unsigned)segwhy[SEGWHY_SECHASH], (unsigned)segwhy[SEGWHY_HIDDEN],
		(unsigned)segwhy[SEGWHY_TEXTURE], (unsigned)segwhy[SEGWHY_MANY], (unsigned)segwhy[SEGWHY_ROOM]);
	memset(segwhy, 0, sizeof (segwhy));
	if (wiitablesat[0])
		I_OutputMsg("GX profile, where the walk's tables are: %s\n", wiitablesat);
	wiitablesat[0] = '\0';
	segkeptdrawn = segkeptmade = segkeptpassed = planekeptdrawn = planekeptmade = planekeptpassed = keptdropped = keptsyncs = keptmoved = keptviewmost = 0;
	segkeptsame = planekeptsame = 0;
	{
		UINT32 ns[KEPTCLOCKS];
		for (i = 0; i < KEPTCLOCKS; i++)
			ns[i] = keptclock[i].timed ? GXDrv_TicksToNs(keptclock[i].ticks) / keptclock[i].timed : 0;
		I_OutputMsg("GX profile, timed one call in eight: a seg's walls as kept %u.%02u us (%u calls), worked out and kept %u.%02u us (%u), worked out %u.%02u us (%u); "
			"a floor or ceiling as kept %u.%02u us (%u), worked out and kept %u.%02u us (%u), worked out %u.%02u us (%u); a sector hashed %u.%02u us (%u)\n",
			ns[0]/1000, (ns[0]%1000)/10, keptclock[0].calls, ns[1]/1000, (ns[1]%1000)/10, keptclock[1].calls, ns[2]/1000, (ns[2]%1000)/10, keptclock[2].calls,
			ns[3]/1000, (ns[3]%1000)/10, keptclock[3].calls, ns[4]/1000, (ns[4]%1000)/10, keptclock[4].calls, ns[5]/1000, (ns[5]%1000)/10, keptclock[5].calls,
			ns[6]/1000, (ns[6]%1000)/10, keptclock[6].calls);
		memset(keptclock, 0, sizeof (keptclock));
	}
	I_OutputMsg("GX profile, wall pieces that looked one way, another, then the first again in three pictures in a row: %u%s\n",
		(unsigned)wallflickers, wallflickon ? "" : " (not looked for: no wallwatch.txt)");
	for (i = 0; i < wallflickers && i < WALLFLICKERS; i++)
	{
		HWR_WiiWallLookText(a, sizeof a, &wallflicker[i].a);
		HWR_WiiWallLookText(b, sizeof b, &wallflicker[i].b);
		I_OutputMsg("GX profile,   %u.%02u s in: line %d side %d, sector %d (%d lights), %d to %d high, camera at %d %d %d: %s, between them %s\n",
			(unsigned)(wallflicker[i].time/TICRATE), (unsigned)((wallflicker[i].time%TICRATE)*100/TICRATE),
			(int)wallflicker[i].line, (int)wallflicker[i].side, (int)wallflicker[i].sector, (int)wallflicker[i].numlights,
			(int)wallflicker[i].bottom, (int)wallflicker[i].top,
			(int)(wallflicker[i].x>>FRACBITS), (int)(wallflicker[i].y>>FRACBITS), (int)(wallflicker[i].z>>FRACBITS), a, b);
	}
}

void HWR_WiiWallReset(void)
{
	memset(wallseen, 0, sizeof (wallseen));
	occwalls = occwallsleft = occplanes = occplanesleft = occviews = 0;
	wallflickers = 0;
	inwallviews = inwallsince = 0;
	kartmissings = kartmissingsince = 0;
	wallview = 0;
	wallwatchmo = NULL;
}

// The walk of a view anyone sees is over: was the view's own kart drawn?
static void HWR_WiiKartCheck(void)
{
	mobj_t *mo = wallwatchmo;

	wallwatchmo = NULL;
	if (!wallwatch || !mo || P_MobjWasRemoved(mo) || !mo->subsector
		|| wallmomade || (mo->flags2 & MF2_DONTDRAW) || mo->sprite == SPR_NULL)
		return;

	// (the first picture of each run of them)
	if (!(kartmissingsince && kartmissingsince == wallview - 1) && kartmissings++ < KARTMISSING)
	{
		kartmissing[kartmissings-1].time = leveltime;
		kartmissing[kartmissings-1].visited = (mo->subsector->sector->validcount == validcount);
		kartmissing[kartmissings-1].asked = wallmoasked;
		kartmissing[kartmissings-1].insolid = hwr_viewinsolid;
		kartmissing[kartmissings-1].viewsec = viewsector ? (INT32)(viewsector - sectors) : -1;
		kartmissing[kartmissings-1].mosec = (INT32)(mo->subsector->sector - sectors);
		kartmissing[kartmissings-1].x = viewx;
		kartmissing[kartmissings-1].y = viewy;
		kartmissing[kartmissings-1].z = viewz;
		kartmissing[kartmissings-1].mx = mo->x;
		kartmissing[kartmissings-1].my = mo->y;
		kartmissing[kartmissings-1].mz = mo->z;
	}
	kartmissingsince = wallview;
}

// A view is begun: one anyone sees, or not (a skybox's, a hidden one)
static void HWR_WiiWallView(boolean seen)
{
	if (!wallflickchecked)
	{
		wallflickchecked = true;
		wallflickon = FIL_ReadFileOK(va(pandf, srb2home, "wallwatch.txt"));
	}
	wallwatch = seen;
	wallwatchmo = NULL;
	if (!seen)
		return;
	if (viewplayer && viewplayer->mo && !viewplayer->spectator)
	{
		wallwatchmo = viewplayer->mo;
		wallmoasked = wallmomade = false;
	}
	wallview++;
	if (viewsector)
	{
		const ffloor_t *rover = NULL;
		fixed_t bottom = viewsector->floorheight, top = viewsector->ceilingheight;

		// or inside a solid 3D floor that has sides (not on a slope)
		if (top > bottom)
		{
			for (rover = viewsector->ffloors; rover; rover = rover->next)
				if ((rover->flags & FF_EXISTS) && (rover->flags & FF_SOLID) && (rover->flags & FF_RENDERSIDES)
#ifdef ESLOPE
					&& !*rover->t_slope && !*rover->b_slope
#endif
					&& viewz > *rover->bottomheight && viewz < *rover->topheight)
					break;
			if (!rover)
				return;
			bottom = *rover->bottomheight;
			top = *rover->topheight;
		}

		// (the first view of each run of them)
		if (!(inwallsince && inwallsince == wallview - 1) && inwallviews++ < INWALLVIEWS)
		{
			inwallview[inwallviews-1].time = leveltime;
			inwallview[inwallviews-1].sector = (INT32)(viewsector - sectors);
			inwallview[inwallviews-1].line = rover ? (INT32)(rover->master - lines) : -1;
			inwallview[inwallviews-1].x = viewx;
			inwallview[inwallviews-1].y = viewy;
			inwallview[inwallviews-1].z = viewz;
			inwallview[inwallviews-1].floor = bottom;
			inwallview[inwallviews-1].ceiling = top;
		}
		inwallsince = wallview;
	}
}
#endif

//
// HWR_ProjectWall
//
void HWR_ProjectWall(FOutVector *wallVerts, FSurfaceInfo *pSurf, FBITFIELD blendmode, INT32 lightlevel, extracolormap_t *wallcolormap)
{
#ifdef _WII
	if (hwr_occon && HWR_WiiOccWallHidden(wallVerts))
		return;
	if (hwr_segnoting)
		HWR_WiiSegNote(SEGOP_WALL, wallVerts, pSurf, hwr_wiisegbound, blendmode, false, lightlevel, wallcolormap);
#endif
	HWR_Lighting(pSurf, lightlevel, wallcolormap);
#if defined (_WII) && defined (GXPROF)
	HWR_WiiNoteWall(wallVerts, pSurf, blendmode, lightlevel, wallcolormap);
#endif

	HWD.pfnSetShader(2);	// wall shader
	HWD.pfnDrawPolygon(pSurf, wallVerts, 4, blendmode|PF_Modulated|PF_Occlude);

#ifdef WALLSPLATS
	if (gr_curline->linedef->splats && cv_splats.value)
		HWR_DrawSegsSplats(pSurf);
#endif
}

//
// HWR_SplitWall
//
void HWR_SplitWall(sector_t *sector, FOutVector *wallVerts, INT32 texnum, FSurfaceInfo* Surf, INT32 cutflag, ffloor_t *pfloor)
{
	/* SoM: split up and light walls according to the
	 lightlist. This may also include leaving out parts
	 of the wall that can't be seen */

	float realtop, realbot, top, bot;
	float pegt, pegb, pegmul;
	float height = 0.0f, bheight = 0.0f;

#ifdef ESLOPE
	float endrealtop, endrealbot, endtop, endbot;
	float endpegt, endpegb, endpegmul;
	float endheight = 0.0f, endbheight = 0.0f;

	fixed_t v1x = FLOAT_TO_FIXED(wallVerts[0].x);
	fixed_t v1y = FLOAT_TO_FIXED(wallVerts[0].z); // not a typo
	fixed_t v2x = FLOAT_TO_FIXED(wallVerts[1].x);
	fixed_t v2y = FLOAT_TO_FIXED(wallVerts[1].z); // not a typo
	// compiler complains when P_GetZAt is used in FLOAT_TO_FIXED directly
	// use this as a temp var to store P_GetZAt's return value each time
	fixed_t temp;
#endif

	INT32   solid, i;
	lightlist_t *  list = sector->lightlist;
	const UINT8 alpha = Surf->PolyColor.s.alpha;
	FUINT lightnum;
	extracolormap_t *colormap = NULL;

#ifdef _WII
	if (hwr_occon && HWR_WiiOccWallHidden(wallVerts))
		return;
#endif
	lightnum = HWR_CalcWallLight(sector->lightlevel, v1x, v1y, v2x, v2y);
	realtop = top = wallVerts[3].y;
	realbot = bot = wallVerts[0].y;
	pegt = wallVerts[3].t;
	pegb = wallVerts[0].t;
#ifdef _WII
	// (an end with no height: a sloped wall's, or a 3D floor's side that
	// closes up there, HWR_WiiFofSideCut; 0/0 made the texture there NaN)
	pegmul = (top != bot) ? (pegb - pegt) / (top - bot) : 0.0f;
#else
	pegmul = (pegb - pegt) / (top - bot);
#endif

#ifdef ESLOPE
	endrealtop = endtop = wallVerts[2].y;
	endrealbot = endbot = wallVerts[1].y;
	endpegt = wallVerts[2].t;
	endpegb = wallVerts[1].t;
#ifdef _WII
	endpegmul = (endtop != endbot) ? (endpegb - endpegt) / (endtop - endbot) : 0.0f;
#else
	endpegmul = (endpegb - endpegt) / (endtop - endbot);
#endif
#endif

	for (i = 0; i < sector->numlights; i++)
	{
#ifdef ESLOPE
		if (endtop < endrealbot)
#endif
		if (top < realbot)
			return;

		if (!(list[i].flags & FF_NOSHADE))
		{
			if (pfloor && (pfloor->flags & FF_FOG))
			{
				lightnum = HWR_CalcWallLight(pfloor->master->frontsector->lightlevel, v1x, v1y, v2x, v2y);
				colormap = pfloor->master->frontsector->extra_colormap;
			}
			else
			{
				lightnum = HWR_CalcWallLight(*list[i].lightlevel, v1x, v1y, v2x, v2y);
				colormap = list[i].extra_colormap;
			}
		}

		solid = false;

		if ((sector->lightlist[i].flags & FF_CUTSOLIDS) && !(cutflag & FF_EXTRA))
			solid = true;
		else if ((sector->lightlist[i].flags & FF_CUTEXTRA) && (cutflag & FF_EXTRA))
		{
			if (sector->lightlist[i].flags & FF_EXTRA)
			{
				if ((sector->lightlist[i].flags & (FF_FOG|FF_SWIMMABLE)) == (cutflag & (FF_FOG|FF_SWIMMABLE))) // Only merge with your own types
					solid = true;
			}
			else
				solid = true;
		}
		else
			solid = false;

#ifdef ESLOPE
		if (list[i].slope)
		{
			temp = P_GetZAt(list[i].slope, v1x, v1y);
			height = FIXED_TO_FLOAT(temp);
			temp = P_GetZAt(list[i].slope, v2x, v2y);
			endheight = FIXED_TO_FLOAT(temp);
		}
		else
			height = endheight = FIXED_TO_FLOAT(list[i].height);
		if (solid)
		{
			if (*list[i].caster->b_slope)
			{
				temp = P_GetZAt(*list[i].caster->b_slope, v1x, v1y);
				bheight = FIXED_TO_FLOAT(temp);
				temp = P_GetZAt(*list[i].caster->b_slope, v2x, v2y);
				endbheight = FIXED_TO_FLOAT(temp);
			}
			else
				bheight = endbheight = FIXED_TO_FLOAT(*list[i].caster->bottomheight);
		}
#else
		height = FIXED_TO_FLOAT(list[i].height);
		if (solid)
			bheight = FIXED_TO_FLOAT(*list[i].caster->bottomheight);
#endif

#ifdef ESLOPE
		if (endheight >= endtop)
#endif
		if (height >= top)
		{
			if (solid && top > bheight)
				top = bheight;
#ifdef ESLOPE
			if (solid && endtop > endbheight)
				endtop = endbheight;
#endif
		}

#ifdef ESLOPE
		if (i + 1 < sector->numlights)
		{
			if (list[i+1].slope)
			{
				temp = P_GetZAt(list[i+1].slope, v1x, v1y);
				bheight = FIXED_TO_FLOAT(temp);
				temp = P_GetZAt(list[i+1].slope, v2x, v2y);
				endbheight = FIXED_TO_FLOAT(temp);
			}
			else
				bheight = endbheight = FIXED_TO_FLOAT(list[i+1].height);
		}
		else
		{
			bheight = realbot;
			endbheight = endrealbot;
		}
#else
		if (i + 1 < sector->numlights)
		{
			bheight = FIXED_TO_FLOAT(list[i+1].height);
		}
		else
		{
			bheight = realbot;
		}
#endif

#ifdef ESLOPE
		if (endbheight >= endtop)
#endif
		if (bheight >= top)
			continue;

		//Found a break;
		bot = bheight;

		if (bot < realbot)
			bot = realbot;

#ifdef ESLOPE
		endbot = endbheight;

		if (endbot < endrealbot)
			endbot = endrealbot;
#endif
#ifdef _WII
		// Once the wall has been drawn down to its bottom, every light under
		// it gave a piece with nothing between its top and bottom, lit,
		// sent to GX (or sorted with the see-through ones) and not seen. The
		// light and colours worked out above still go on to the next.
		if (bot == top
#ifdef ESLOPE
			&& endbot == endtop
#endif
			)
			continue;
#endif
		Surf->PolyColor.s.alpha = alpha;

#ifdef ESLOPE
		wallVerts[3].t = pegt + ((realtop - top) * pegmul);
		wallVerts[2].t = endpegt + ((endrealtop - endtop) * endpegmul);
		wallVerts[0].t = pegt + ((realtop - bot) * pegmul);
		wallVerts[1].t = endpegt + ((endrealtop - endbot) * endpegmul);

		// set top/bottom coords
		wallVerts[3].y = top;
		wallVerts[2].y = endtop;
		wallVerts[0].y = bot;
		wallVerts[1].y = endbot;
#else
		wallVerts[3].t = wallVerts[2].t = pegt + ((realtop - top) * pegmul);
		wallVerts[0].t = wallVerts[1].t = pegt + ((realtop - bot) * pegmul);

		// set top/bottom coords
		wallVerts[2].y = wallVerts[3].y = top;
		wallVerts[0].y = wallVerts[1].y = bot;
#endif

		if (cutflag & FF_FOG)
			HWR_AddTransparentWall(wallVerts, Surf, texnum, PF_Fog|PF_NoTexture, true, lightnum, colormap);
		else if (cutflag & FF_TRANSLUCENT)
			HWR_AddTransparentWall(wallVerts, Surf, texnum, PF_Translucent, false, lightnum, colormap);
		else
			HWR_ProjectWall(wallVerts, Surf, PF_Masked, lightnum, colormap);

		top = bot;
#ifdef ESLOPE
		endtop = endbot;
#endif
	}

	bot = realbot;
#ifdef ESLOPE
	endbot = endrealbot;
	if (endtop <= endrealbot)
#endif
	if (top <= realbot)
		return;

	Surf->PolyColor.s.alpha = alpha;

#ifdef ESLOPE
	wallVerts[3].t = pegt + ((realtop - top) * pegmul);
	wallVerts[2].t = endpegt + ((endrealtop - endtop) * endpegmul);
	wallVerts[0].t = pegt + ((realtop - bot) * pegmul);
	wallVerts[1].t = endpegt + ((endrealtop - endbot) * endpegmul);

	// set top/bottom coords
	wallVerts[3].y = top;
	wallVerts[2].y = endtop;
	wallVerts[0].y = bot;
	wallVerts[1].y = endbot;
#else
    wallVerts[3].t = wallVerts[2].t = pegt + ((realtop - top) * pegmul);
    wallVerts[0].t = wallVerts[1].t = pegt + ((realtop - bot) * pegmul);

    // set top/bottom coords
    wallVerts[2].y = wallVerts[3].y = top;
    wallVerts[0].y = wallVerts[1].y = bot;
#endif

	if (cutflag & FF_FOG)
		HWR_AddTransparentWall(wallVerts, Surf, texnum, PF_Fog|PF_NoTexture, true, lightnum, colormap);
	else if (cutflag & FF_TRANSLUCENT)
		HWR_AddTransparentWall(wallVerts, Surf, texnum, PF_Translucent, false, lightnum, colormap);
	else
		HWR_ProjectWall(wallVerts, Surf, PF_Masked, lightnum, colormap);
}

// HWR_DrawSkyWalls
// Draw walls into the depth buffer so that anything behind is culled properly
void HWR_DrawSkyWall(FOutVector *wallVerts, FSurfaceInfo *Surf)
{
	HWD.pfnSetTexture(NULL);
#ifdef _WII
	hwr_wiisegbound = -1;
#endif
	// no texture
	wallVerts[3].t = wallVerts[2].t = 0;
	wallVerts[0].t = wallVerts[1].t = 0;
	wallVerts[0].s = wallVerts[3].s = 0;
	wallVerts[2].s = wallVerts[1].s = 0;

	HWR_ProjectWall(wallVerts, Surf, PF_Invisible|PF_NoTexture, 255, NULL);
	// PF_Invisible so it's not drawn into the colour buffer
	// PF_NoTexture for no texture
	// PF_Occlude is set in HWR_ProjectWall to draw into the depth buffer
}

#if defined (_WII) && defined (ESLOPE)
// A 3D floor's side on a line is only seen where the line is open, over the
// higher of its two floors and under the lower of its two ceilings: the
// software renderer clips its thick sides to that. Here it was cut so too
// only when nothing about the line was sloped; with a slope anywhere, the
// side went on over the line's lower or upper wall, and both were drawn in
// the same plane. The two fought over it from one picture to the next (on
// Sub-Zero Peak, a snow ramp's snow 3D floor reaches down to -1024: its side
// over the ice wall under the ramp, a triangle of either showing in turn).
// The side is cut to the opening at each end (cut: bottom at pv1, at pv2,
// top at pv1, at pv2); where it closes up between the ends, it is ended
// there: the corners at the closed end are moved to that point (and the
// texture across with them, HWR_WiiFofSideAcross). False when nothing is
// left of it. The corners' places are put back first each time.
static INT32 hwr_fofcutend = 0; // 0, or the end that was moved: 1 pv1's, 2 pv2's
static float hwr_fofcutf = 0.0f; // where to, from pv1 (0) to pv2 (1)

static boolean HWR_WiiFofSideCut(FOutVector *wallVerts, const v2d_t *vs, const v2d_t *ve,
	fixed_t *h, fixed_t *hS, fixed_t *l, fixed_t *lS, const fixed_t *cut)
{
	fixed_t d1, d2;
	float f;

	wallVerts[0].x = wallVerts[3].x = vs->x;
	wallVerts[0].z = wallVerts[3].z = vs->y;
	wallVerts[2].x = wallVerts[1].x = ve->x;
	wallVerts[2].z = wallVerts[1].z = ve->y;
	hwr_fofcutend = 0;

	if (*l < cut[0])
		*l = cut[0];
	if (*lS < cut[1])
		*lS = cut[1];
	if (*h > cut[2])
		*h = cut[2];
	if (*hS > cut[3])
		*hS = cut[3];

	d1 = *h - *l;
	d2 = *hS - *lS;
	if (d1 <= 0 && d2 <= 0)
		return false;
	if (d1 >= 0 && d2 >= 0)
		return true;

	// closed at one end only: where between the ends it closes
	f = FIXED_TO_FLOAT(d1) / (FIXED_TO_FLOAT(d1) - FIXED_TO_FLOAT(d2));
	if (d1 < 0)
	{
		const fixed_t z = *l + FLOAT_TO_FIXED(FIXED_TO_FLOAT(*lS - *l) * f);
		wallVerts[0].x = wallVerts[3].x = vs->x + (ve->x - vs->x) * f;
		wallVerts[0].z = wallVerts[3].z = vs->y + (ve->y - vs->y) * f;
		*h = *l = z;
		hwr_fofcutend = 1;
	}
	else
	{
		const fixed_t z = *l + FLOAT_TO_FIXED(FIXED_TO_FLOAT(*lS - *l) * f);
		wallVerts[2].x = wallVerts[1].x = vs->x + (ve->x - vs->x) * f;
		wallVerts[2].z = wallVerts[1].z = vs->y + (ve->y - vs->y) * f;
		*hS = *lS = z;
		hwr_fofcutend = 2;
	}
	hwr_fofcutf = f;
	return true;
}

// The texture across a side that HWR_WiiFofSideCut ended short
static void HWR_WiiFofSideAcross(FOutVector *wallVerts)
{
	const float s1 = wallVerts[0].s, s2 = wallVerts[1].s;

	if (hwr_fofcutend == 1)
		wallVerts[0].s = wallVerts[3].s = s1 + (s2 - s1) * hwr_fofcutf;
	else if (hwr_fofcutend == 2)
		wallVerts[1].s = wallVerts[2].s = s1 + (s2 - s1) * hwr_fofcutf;
}
#endif

#ifdef _WII
// A two-sided line's sky walls were drawn before its own walls, and often
// overlap them: a lower wall that reaches above the sector's sky ceiling
// (MAP17 has 135 such lines, Ancient Tomb 1599). The two are in one plane
// but are not the same polygon, and GX does not work out the same depth for
// both from one picture to the next as a PC's card does, so a triangle of
// the wall lost to the invisible sky wall in front of it now and then, and
// the sky showed through: the walls that flickered. Drawn after the line's
// walls instead, a sky wall writes the same depth there (it draws no colour)
// and hides nothing of them.
#define SKYWALLSLATER 4
static FOutVector skywallslater[SKYWALLSLATER][4];
static INT32 numskywallslater = 0;

static void HWR_WiiSkyWallLater(FOutVector *wallVerts, FSurfaceInfo *Surf)
{
	if (numskywallslater >= SKYWALLSLATER)
	{
		HWR_DrawSkyWall(wallVerts, Surf);
		return;
	}
	memcpy(skywallslater[numskywallslater++], wallVerts, sizeof (skywallslater[0]));
}

static void HWR_WiiSkyWallsNow(FSurfaceInfo *Surf)
{
	INT32 i;

	for (i = 0; i < numskywallslater; i++)
		HWR_DrawSkyWall(skywallslater[i], Surf);
	numskywallslater = 0;
}
#define HWR_DrawTwoSidedSkyWall HWR_WiiSkyWallLater
#else
#define HWR_DrawTwoSidedSkyWall HWR_DrawSkyWall
#endif

#ifdef _WII
// --------------------------------------------------------------------------
// The walls of a seg, kept (see "What was drawn, kept")
// --------------------------------------------------------------------------
// While HWR_ProcessSeg works a seg out, each wall it draws at once (with the
// texture bound for it and its lit surface) and each see-through one it
// sorts for later is written down (HWR_WiiSegNote, from HWR_ProjectWall and
// HWR_AddTransparentWall), and handed on again from that (HWR_WiiSegDrawKept)
// as long as the seg's hashes are the same (HWR_WiiSegSig): its two sectors'
// (HWR_WiiSectorSig: heights, slopes, flats, light, colormap, light list, 3D
// floors), its side's and line's (offsets, textures after animation, flags,
// special, the textures of the 3D floors' sides drawn on it) and the
// settings that change walls (fake contrast, shaders). A sector is hashed
// once a view.
//
// Left to the old way: segs of polyobjects, of the camera's own sector (from
// inside a wall some walls are not drawn, see CheckClip), cut by the X-ray
// (HWR_WiiXrayView), of a sector R_FakeFlat stands in for, of a 3D floor
// whose sides take another line's texture (ML_TFERLINE), with hiding by
// height on, and nothing is written down in a view nobody sees (a texture it
// skips making would have no size, HWR_WiiHiddenOverTime).
#define SEGKEPT_MAGIC 0x5345474Bu
#define SEGOPS_MOST 64 // a seg that draws more is not kept

// One wall, as written down
typedef struct
{
	FOutVector v[4];
	FSurfaceInfo lit; // SEGOP_WALL: its surface, lit (HWR_Lighting)
	extracolormap_t *colormap;
	FBITFIELD blend;
	INT32 tex; // SEGOP_WALL: the texture bound for it, -1 none; SEGOP_TRANS: the one it is sorted with
	INT32 light;
	UINT8 kind; // SEGOP_*
	UINT8 alpha; // the surface's, for one sorted for later
	UINT8 fogwall;
	UINT8 pad;
} segnote_t;

// and as kept: in the kept one after its head, then the walls' display lists
// (GXDrv_KeptMake) and the see-through ones' segtrans_t (data: where, from
// the head)
typedef struct
{
	UINT32 color; // SEGOP_WALL: FSurfaceInfo.PolyColor, lit
	FBITFIELD flags; // SEGOP_WALL: as drawn (with PF_Modulated|PF_Occlude); SEGOP_TRANS: blend
	INT16 tex;
	UINT8 kind;
	UINT8 pad;
	UINT32 data;
} segop_t; // 16 bytes

typedef struct
{
	FOutVector v[4];
	extracolormap_t *colormap;
	INT32 light;
	UINT8 alpha;
	UINT8 fogwall;
	UINT8 pad[6];
} segtrans_t; // 96 bytes

typedef struct
{
	kepthead_t head;
	UINT32 sig[2]; // front sector, back sector, side and line (HWR_WiiSegSecSig, HWR_WiiSegSideSig), hashed together
	UINT32 checked; // the view (wiiworldepoch) they were last found right in, 0: hashed in every view (HWR_WiiSegUnchanged)
	UINT16 numops;
	UINT8 animated; // its side has a texture of an animation
	UINT8 pad;
} segkept_t; // 32 bytes, and its segop_t's
typedef char segkept_size_check[(sizeof (segkept_t) == 32) ? 1 : -1];

static segnote_t segnoted[SEGOPS_MOST];
static UINT32 segnotednum;
static boolean segnotedbad;

static void HWR_ProcessSegNow(void);

static void HWR_WiiSegNote(UINT8 kind, const FOutVector *v, const FSurfaceInfo *surf, INT32 tex, FBITFIELD blend,
	boolean fogwall, INT32 light, extracolormap_t *colormap)
{
	segnote_t *op;

	if (segnotednum >= SEGOPS_MOST || (kind == SEGOP_WALL && tex < -1) || tex > INT16_MAX)
	{
		if (!segnotedbad)
			segwhy[segnotednum >= SEGOPS_MOST ? SEGWHY_MANY : SEGWHY_TEXTURE]++;
		segnotedbad = true;
		return;
	}
	op = &segnoted[segnotednum++];
	memcpy(op->v, v, sizeof (op->v));
	op->colormap = colormap;
	op->blend = blend;
	op->tex = tex;
	op->light = light;
	op->kind = kind;
	op->alpha = surf->PolyColor.s.alpha;
	op->fogwall = (UINT8)fogwall;
	op->pad = 0;
	// (lit as HWR_ProjectWall lights it; the light and colormap are part
	// of what the seg is kept by, and the settings that change the outcome)
	op->lit = *surf;
	if (kind == SEGOP_WALL)
		HWR_Lighting(&op->lit, light, colormap);
}

static inline segkept_t *HWR_WiiSegKeptFor(size_t segnum)
{
	return (segkept_t *)HWR_WiiKeptAt(&segkeptat[segnum], SEGKEPT_MAGIC);
}

// Two hashes of a sector, once a view (HWR_WiiSectorSig):
//
// wiigeo, what its light list is made from (R_Prep3DFloors): the ceiling,
// its colormap, and for each 3D floor its flags, heights, slopes and its
// control sector's colormap number. The same as when the list was last made
// (wiiprepsig), the list would come out the same: see HWR_Subsector.
//
// wiisig, what the walls on its lines are drawn from (HWR_ProcessSeg,
// HWR_SplitWall), 0 when its walls are not to be kept: wiigeo, its floor,
// flats, light, tag and slopes, the light list as the number of times it was
// made (wiilistcount) with the light levels it points to, and each 3D floor's
// see-through and, for fog, its light. HWR_Subsector making the list again
// in the same view has the sector hashed again (wiisigview = 0).
static void HWR_WiiSectorSigMake(sector_t *sec)
{
	UINT32 g[2] = {2166136261u, 0x3C6EF372u}, h[2] = {2166136261u, 0x6A09E667u};
	const ffloor_t *rover;
	INT32 i;
	// (a sector with a colormap of its own, midmap, is R_FakeFlat'ed as it
	// is, with that colormap: it was left out here as well until the sixty-
	// first build, and with it every wall of a level that puts one on all
	// its sectors, MAPK8 and MAPAX of the Csharpmore set)
	boolean keep = (sec->heightsec == -1);
	KEPTCLOCK_BEGIN;

	// (lines' flags only change when a level or a net game's state is
	// loaded, wiiallstamp: their lines are not looked at in every view)
	if (!sec->wiitferat || sec->wiitferat <= wiiallstamp)
	{
		sec->wiitfer = false;
		for (rover = sec->ffloors; rover; rover = rover->next)
			if (rover->master->flags & ML_TFERLINE)
				sec->wiitfer = true;
		sec->wiitferat = wiiworldepoch;
	}
	if (sec->wiitfer)
		keep = false;
	HWR_WiiMix(g, (UINT32)sec->ceilingheight);
	HWR_WiiMixSlope(g, sec->c_slope);
	HWR_WiiMix(g, (UINT32)(size_t)sec->extra_colormap);
	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		HWR_WiiMix(g, (UINT32)rover->flags);
		HWR_WiiMix(g, (UINT32)*rover->topheight);
		HWR_WiiMix(g, (UINT32)*rover->bottomheight);
		HWR_WiiMixSlope(g, *rover->t_slope);
		HWR_WiiMixSlope(g, *rover->b_slope);
		HWR_WiiMix(g, (UINT32)sectors[rover->secnum].midmap);
		// (the textures of their sides go with the segs they are on, HWR_WiiSegSig)
		HWR_WiiMix(h, (UINT32)rover->alpha);
		if (rover->flags & FF_FOG)
		{
			HWR_WiiMix(h, (UINT32)rover->master->frontsector->lightlevel);
			HWR_WiiMix(h, (UINT32)(size_t)rover->master->frontsector->extra_colormap);
		}
	}
	sec->wiigeo[0] = g[0];
	sec->wiigeo[1] = g[1];

	HWR_WiiMix(h, g[0]);
	HWR_WiiMix(h, g[1]);
	HWR_WiiMix(h, (UINT32)sec->floorheight);
	HWR_WiiMix(h, (UINT32)sec->floorpic);
	HWR_WiiMix(h, (UINT32)sec->ceilingpic);
	HWR_WiiMix(h, (UINT32)sec->lightlevel);
	HWR_WiiMix(h, (UINT32)sec->tag);
	HWR_WiiMixSlope(h, sec->f_slope);
	HWR_WiiMix(h, (UINT32)(size_t)sec->lightlist);
	HWR_WiiMix(h, sec->wiilistcount);
	HWR_WiiMix(h, (UINT32)sec->numlights);
	for (i = 0; i < sec->numlights; i++)
		HWR_WiiMix(h, sec->lightlist[i].lightlevel ? (UINT32)*sec->lightlist[i].lightlevel : 0xFFFFFFFFu);

	if (!keep || !(h[0] | h[1]))
		h[0] = h[1] = 0;
	if (sec->wiisig[0] != h[0] || sec->wiisig[1] != h[1])
		sec->wiisigchanged = wiiworldepoch;
	sec->wiisig[0] = h[0];
	sec->wiisig[1] = h[1];

	// what more its own floor and ceiling are drawn from
	g[0] = 2166136261u;
	g[1] = 0x3C6EF372u;
	HWR_WiiMix(g, (UINT32)sec->floor_xoffs);
	HWR_WiiMix(g, (UINT32)sec->floor_yoffs);
	HWR_WiiMix(g, (UINT32)sec->floorpic_angle);
	HWR_WiiMix(g, (UINT32)sec->ceiling_xoffs);
	HWR_WiiMix(g, (UINT32)sec->ceiling_yoffs);
	HWR_WiiMix(g, (UINT32)sec->ceilingpic_angle);
	HWR_WiiMix(g, (UINT32)sec->floorlightsec);
	if (sec->floorlightsec != -1)
		HWR_WiiMix(g, (UINT32)sectors[sec->floorlightsec].lightlevel);
	HWR_WiiMix(g, (UINT32)sec->ceilinglightsec);
	if (sec->ceilinglightsec != -1)
		HWR_WiiMix(g, (UINT32)sectors[sec->ceilinglightsec].lightlevel);
	if (sec->wiiflat[0] != g[0] || sec->wiiflat[1] != g[1])
		sec->wiiflatchanged = wiiworldepoch;
	sec->wiiflat[0] = g[0];
	sec->wiiflat[1] = g[1];

	sec->wiisigview = hwr_prepview;
	KEPTCLOCK_END(KEPTCLOCK_SIGS);
}

static inline boolean HWR_WiiSectorSig(sector_t *sec, UINT32 *out)
{
	if (sec->wiisigview != hwr_prepview)
		HWR_WiiSectorSigMake(sec);
	out[0] = sec->wiisig[0];
	out[1] = sec->wiisig[1];
	return (out[0] | out[1]) != 0;
}

// What the seg in gr_curline is drawn from, its sectors' part (sig[0] to
// sig[3]), false if it is not to be kept
static boolean HWR_WiiSegSecSig(UINT32 *sig)
{
	INT32 why = -1;

	if (!segkeptat)
		why = SEGWHY_TABLE;
	else if (hwr_occon || wallflickon)
		why = SEGWHY_SETTING;
	else if (gr_curline < segs || gr_curline >= segs + numsegs || gr_curline->polyseg)
		why = SEGWHY_POLY;
	else if (gr_frontsector != gr_curline->frontsector)
		why = SEGWHY_STANDIN;
	else if (gr_frontsector == viewsector)
		why = SEGWHY_VIEWSEC;
	else if (gr_backsector != gr_curline->backsector)
		why = SEGWHY_BACK;
	else if (!HWR_WiiSectorSig(gr_frontsector, sig))
		why = SEGWHY_SECHASH;
	else if (!gr_backsector)
		sig[2] = sig[3] = 1;
	else if (!HWR_WiiSectorSig(gr_backsector, sig + 2))
		why = SEGWHY_SECHASH;
	if (why >= 0)
	{
		segwhy[why]++;
		return false;
	}
	return true;
}

// and its side's and line's (sig[4], sig[5]); true if 3D floors' sides are
// drawn on it (their own sides' textures are in it)
static boolean HWR_WiiSegSideSig(UINT32 *sig)
{
	const side_t *side;
	const line_t *line;
	boolean fofsides = false;

	side = gr_curline->sidedef;
	line = gr_curline->linedef;
	sig[4] = 2166136261u;
	sig[5] = 0xBB67AE85u;
	HWR_WiiMix(sig + 4, (UINT32)side->textureoffset);
	HWR_WiiMix(sig + 4, (UINT32)side->rowoffset);
	HWR_WiiMix(sig + 4, (UINT32)HWR_WiiTextureNum(side->toptexture));
	HWR_WiiMix(sig + 4, (UINT32)HWR_WiiTextureNum(side->bottomtexture));
	HWR_WiiMix(sig + 4, (UINT32)HWR_WiiTextureNum(side->midtexture));
	HWR_WiiMix(sig + 4, (UINT32)side->repeatcnt);
	HWR_WiiMix(sig + 4, (UINT32)line->flags);
	HWR_WiiMix(sig + 4, (UINT32)line->special);
	HWR_WiiMix(sig + 4, keptsettings);
	// The textures of the 3D floors' sides drawn on it, when there are any:
	// the ones HWR_ProcessSeg goes on to draw (their flags and heights are in
	// the sectors' hashes). Many are scrolled or animated, and every seg of a
	// sector with one of those would be worked out again in every frame.
	if (gr_backsector && gr_frontsector->tag != gr_backsector->tag && (gr_backsector->ffloors || gr_frontsector->ffloors))
	{
		const fixed_t highcut = gr_frontsector->ceilingheight < gr_backsector->ceilingheight ? gr_frontsector->ceilingheight : gr_backsector->ceilingheight;
		const fixed_t lowcut = gr_frontsector->floorheight > gr_backsector->floorheight ? gr_frontsector->floorheight : gr_backsector->floorheight;
		ffloor_t *rover;

		for (rover = gr_backsector->ffloors; rover; rover = rover->next)
		{
			if (!(rover->flags & FF_EXISTS) || !(rover->flags & FF_RENDERSIDES) || (rover->flags & FF_INVERTSIDES)
				|| *rover->topheight < lowcut || *rover->bottomheight > highcut)
				continue;
			side = &sides[rover->master->sidenum[0]];
			HWR_WiiMix(sig + 4, (UINT32)HWR_WiiTextureNum(side->midtexture));
			HWR_WiiMix(sig + 4, (UINT32)side->rowoffset);
			fofsides = true;
		}
		HWR_WiiMix(sig + 4, 0x7FFFFFFFu);
		for (rover = gr_frontsector->ffloors; rover; rover = rover->next)
		{
			if (!(rover->flags & FF_EXISTS) || !(rover->flags & FF_RENDERSIDES) || !(rover->flags & FF_ALLSIDES)
				|| *rover->topheight < lowcut || *rover->bottomheight > highcut)
				continue;
			side = &sides[rover->master->sidenum[0]];
			HWR_WiiMix(sig + 4, (UINT32)HWR_WiiTextureNum(side->midtexture));
			HWR_WiiMix(sig + 4, (UINT32)side->rowoffset);
			fofsides = true;
		}
	}
	return fofsides;
}

// Since a kept seg's hashes were last found right (checked, a view), has
// nothing they are made from changed? Its sectors' hashes (HWR_WiiSectorSig,
// this view's), its side and line (wiisidestamp, wiilinestamp: every change
// to them is stamped, r_state.h), texture animations if it has an animated
// texture, the settings, and what is not followed one by one: if so, it is
// drawn as kept without hashing its side and line again. Looking at those
// in every view (two cache misses for each seg, the side's and the line's)
// was a fifth of what the kept segs waited for in the native bench. 0 for
// one that is always hashed (3D floors' sides drawn on it: their own sides
// are not followed). The stamps are only looked up when any side or line has
// changed since (wiisidestampmax, wiilinestampmax): two misses a kept seg
// otherwise, 8% of the misses of MAP35's heaviest views.
static inline boolean HWR_WiiSegUnchanged(UINT32 checked, boolean animated)
{
	return checked && wiisidestamp && wiilinestamp
		&& gr_frontsector->wiisigchanged < checked && (!gr_backsector || gr_backsector->wiisigchanged < checked)
		&& (wiisidestampmax < checked || wiisidestamp[gr_curline->sidedef - sides] < checked)
		&& (wiilinestampmax < checked || wiilinestamp[gr_curline->linedef - lines] < checked)
		&& keptsettingsstamp < checked && wiiallstamp < checked
		&& (!animated || wiitexanimstamp < checked);
}

// Whether a seg's side has a texture of an animation (HWR_WiiSegUnchanged)
static boolean HWR_WiiSegAnimated(void)
{
	const side_t *side = gr_curline->sidedef;

	return P_WiiTextureAnimated(side->toptexture) || P_WiiTextureAnimated(side->midtexture)
		|| P_WiiTextureAnimated(side->bottomtexture);
}

// The walls of a seg, as they were written down, handed on again
static void HWR_WiiSegDrawKept(segkept_t *k)
{
	const segop_t *op = (const segop_t *)(k + 1);
	INT32 bound = -3;
	UINT32 i;
	FSurfaceInfo Surf;

	HWR_PROFCOUNT(GXCOUNT_WALLSEGS);
	gr_sidedef = gr_curline->sidedef;
	gr_linedef = gr_curline->linedef;
	HWR_WiiKeptUsed(&k->head);

	for (i = 0; i < k->numops; i++, op++)
	{
		if (op->kind == SEGOP_WALL)
		{
			if (op->tex != bound)
			{
				if (op->tex < 0)
				{
					HWD.pfnSetTexture(NULL);
					hwr_wiisegbound = -1;
				}
				else
					HWR_WiiBindTexture(op->tex);
				bound = op->tex;
			}
			// (HWR_ProjectWall, lit already)
			Surf.PolyColor.rgba = op->color;
			HWD.pfnSetShader(2);
			GXDrv_DrawKept(&Surf, (const UINT8 *)k + op->data, 4, op->flags);
		}
		else
		{
			segtrans_t *t = (segtrans_t *)((UINT8 *)k + op->data);

			memset(&Surf, 0, sizeof (Surf));
			Surf.PolyColor.s.alpha = t->alpha; // (the only part of it that counts)
			HWR_AddTransparentWall(t->v, &Surf, op->tex, op->flags, t->fogwall, t->light, t->colormap);
		}
	}
}

//
// HWR_ProcessSeg
// The walls of the seg in gr_curline: as they were kept, or worked out and
// kept (see above). Returns which of the keptclock's it was.
//
static INT32 HWR_WiiProcessSeg(void)
{
	UINT32 sig6[6], sig[2];
	segkept_t *k;
	size_t segnum;
	UINT32 bytes, i;
	boolean fofsides;

	if (!HWR_WiiSegSecSig(sig6))
	{
		segkeptpassed++;
		HWR_ProcessSegNow();
		return 2;
	}
	segnum = (size_t)(gr_curline - segs);
	k = HWR_WiiSegKeptFor(segnum);
	if (k && HWR_WiiSegUnchanged(k->checked, k->animated))
	{
		segkeptdrawn++;
		segkeptsame++;
		keptviewbytes += k->head.bytes;
		HWR_WiiSegDrawKept(k);
		return 0;
	}
	fofsides = HWR_WiiSegSideSig(sig6);
	sig[0] = 2166136261u;
	sig[1] = 0x243F6A88u;
	for (i = 0; i < 6; i++)
		HWR_WiiMix(sig, sig6[i]);
	if (k && k->sig[0] == sig[0] && k->sig[1] == sig[1])
	{
		segkeptdrawn++;
		k->checked = fofsides ? 0 : wiiworldepoch;
		k->animated = HWR_WiiSegAnimated() ? 1 : 0;
		keptviewbytes += k->head.bytes;
		HWR_WiiSegDrawKept(k);
		return 0;
	}
	if (hwrhiddenview)
	{
		segkeptpassed++;
		segwhy[SEGWHY_HIDDEN]++;
		HWR_ProcessSegNow();
		return 2;
	}

	segnotednum = 0;
	segnotedbad = false;
	hwr_wiisegbound = -2;
	hwr_segnoting = true;
	HWR_ProcessSegNow();
	hwr_segnoting = false;
	if (segnotedbad)
	{
		segkeptpassed++;
		return 2;
	}

	// the head, the walls, then the walls' display lists and the see-through
	// ones' corners, all on 32 bytes
	bytes = (UINT32)((sizeof (segkept_t) + segnotednum * sizeof (segop_t) + 31) & ~31u);
	for (i = 0; i < segnotednum; i++)
		bytes += (segnoted[i].kind == SEGOP_WALL) ? GXDrv_KeptBytes(4) : (UINT32)sizeof (segtrans_t);
	k = (segkept_t *)HWR_WiiKeptTake(bytes, SEGKEPT_MAGIC, &segkeptat[segnum]);
	if (!k)
	{
		segwhy[SEGWHY_ROOM]++;
		return 2;
	}
	k->sig[0] = sig[0];
	k->sig[1] = sig[1];
	k->checked = fofsides ? 0 : wiiworldepoch;
	k->numops = (UINT16)segnotednum;
	k->animated = HWR_WiiSegAnimated() ? 1 : 0;
	k->pad = 0;
	{
		segop_t *op = (segop_t *)(k + 1);
		UINT32 data = (UINT32)((sizeof (segkept_t) + segnotednum * sizeof (segop_t) + 31) & ~31u);

		for (i = 0; i < segnotednum; i++, op++)
		{
			const segnote_t *n = &segnoted[i];

			op->kind = n->kind;
			op->pad = 0;
			op->tex = (INT16)n->tex;
			op->data = data;
			if (n->kind == SEGOP_WALL)
			{
				op->color = n->lit.PolyColor.rgba;
				op->flags = n->blend|PF_Modulated|PF_Occlude;
				GXDrv_KeptMake((UINT8 *)k + data, n->v, 4);
				data += GXDrv_KeptBytes(4);
			}
			else
			{
				segtrans_t *t = (segtrans_t *)((UINT8 *)k + data);

				op->color = 0;
				op->flags = n->blend;
				memcpy(t->v, n->v, sizeof (t->v));
				t->colormap = n->colormap;
				t->light = n->light;
				t->alpha = n->alpha;
				t->fogwall = n->fogwall;
				data += sizeof (segtrans_t);
			}
		}
	}
	segkeptmade++;
	keptviewbytes += bytes;
	return 1;
}

void HWR_ProcessSeg(void)
{
#ifdef GXPROF
	KEPTCLOCK_BEGIN;
	const INT32 kind = HWR_WiiProcessSeg();
	KEPTCLOCK_END(KEPTCLOCK_SEGKEPT + kind);
#else
	HWR_WiiProcessSeg();
#endif
}
#endif

//
// HWR_ProcessSeg
// A portion or all of a wall segment will be drawn, from startfrac to endfrac,
//  where 0 is the start of the segment, 1 the end of the segment
// Anything between means the wall segment has been clipped with solidsegs,
//  reducing wall overdraw to a minimum
//
#ifdef _WII
static void HWR_ProcessSegNow(void)
#else
void HWR_ProcessSeg(void) // Sort of like GLWall::Process in GZDoom
#endif
{
	FOutVector wallVerts[4];
	v2d_t vs, ve; // start, end vertices of 2d line (view from above)

	fixed_t worldtop, worldbottom;
	fixed_t worldhigh = 0, worldlow = 0;
#ifdef ESLOPE
	fixed_t worldtopslope, worldbottomslope;
	fixed_t worldhighslope = 0, worldlowslope = 0;
	fixed_t v1x, v1y, v2x, v2y;
#endif

	GLTexture_t *grTex = NULL;
	float cliplow = 0.0f, cliphigh = 0.0f;
	INT32 gr_midtexture;
	fixed_t h, l; // 3D sides and 2s middle textures
#ifdef ESLOPE
	fixed_t hS, lS;
#endif

	FUINT lightnum = 0; // shut up compiler
	extracolormap_t *colormap;
	FSurfaceInfo Surf;
#ifdef _WII
	boolean viewinshut; // see CheckClip
#endif

	HWR_PROFCOUNT(GXCOUNT_WALLSEGS);
	gr_sidedef = gr_curline->sidedef;
	gr_linedef = gr_curline->linedef;

	vs.x = ((polyvertex_t *)gr_curline->pv1)->x;
	vs.y = ((polyvertex_t *)gr_curline->pv1)->y;
	ve.x = ((polyvertex_t *)gr_curline->pv2)->x;
	ve.y = ((polyvertex_t *)gr_curline->pv2)->y;

#ifdef ESLOPE
	v1x = FLOAT_TO_FIXED(vs.x);
	v1y = FLOAT_TO_FIXED(vs.y);
	v2x = FLOAT_TO_FIXED(ve.x);
	v2y = FLOAT_TO_FIXED(ve.y);
#endif
#ifdef ESLOPE

#define SLOPEPARAMS(slope, end1, end2, normalheight) \
	if (slope) { \
		end1 = P_GetZAt(slope, v1x, v1y); \
		end2 = P_GetZAt(slope, v2x, v2y); \
	} else \
		end1 = end2 = normalheight;

#ifdef _WII
	if (hwr_segz.line == gr_curline && hwr_segz.front == gr_frontsector && gr_backsector && hwr_segz.back == gr_backsector)
	{
		worldtop = hwr_segz.c1; worldtopslope = hwr_segz.c2;
		worldbottom = hwr_segz.f1; worldbottomslope = hwr_segz.f2;
	}
	else
#endif
	{
	SLOPEPARAMS(gr_frontsector->c_slope, worldtop,    worldtopslope,    gr_frontsector->ceilingheight)
	SLOPEPARAMS(gr_frontsector->f_slope, worldbottom, worldbottomslope, gr_frontsector->floorheight)
	}
#else
	worldtop    = gr_frontsector->ceilingheight;
	worldbottom = gr_frontsector->floorheight;
#endif

#ifdef _WII
	viewinshut = (gr_frontsector == viewsector && (hwr_viewinsolid || (worldtop <= worldbottom
#ifdef ESLOPE
		&& worldtopslope <= worldbottomslope
#endif
		)));

	// (what is drawn of it is noted below, HWR_WiiOccCover)
	hwr_occseg.zf1 = hwr_occseg.zu1 = FIXED_TO_FLOAT(worldbottom);
	hwr_occseg.zc1 = hwr_occseg.zl1 = FIXED_TO_FLOAT(worldtop);
#ifdef ESLOPE
	hwr_occseg.zf2 = hwr_occseg.zu2 = FIXED_TO_FLOAT(worldbottomslope);
	hwr_occseg.zc2 = hwr_occseg.zl2 = FIXED_TO_FLOAT(worldtopslope);
#else
	hwr_occseg.zf2 = hwr_occseg.zu2 = hwr_occseg.zf1;
	hwr_occseg.zc2 = hwr_occseg.zl2 = hwr_occseg.zc1;
#endif
	hwr_occseg.lower = hwr_occseg.upper = false;
#endif

	// remember vertices ordering
	//  3--2
	//  | /|
	//  |/ |
	//  0--1
	// make a wall polygon (with 2 triangles), using the floor/ceiling heights,
	// and the 2d map coords of start/end vertices
	wallVerts[0].x = wallVerts[3].x = vs.x;
	wallVerts[0].z = wallVerts[3].z = vs.y;
	wallVerts[2].x = wallVerts[1].x = ve.x;
	wallVerts[2].z = wallVerts[1].z = ve.y;

	// x offset the texture
	{
		fixed_t texturehpeg = gr_sidedef->textureoffset + gr_curline->offset;
		cliplow = (float)texturehpeg;
		cliphigh = (float)(texturehpeg + (gr_curline->flength*FRACUNIT));
	}

	lightnum = HWR_CalcWallLight(gr_frontsector->lightlevel, vs.x, vs.y, ve.x, ve.y);
	colormap = gr_frontsector->extra_colormap;

	if (gr_frontsector)
		Surf.PolyColor.s.alpha = 255;

	if (gr_backsector)
	{
		INT32 gr_toptexture, gr_bottomtexture;
		// two sided line

#ifdef ESLOPE
#ifdef _WII
		if (hwr_segz.line == gr_curline && hwr_segz.front == gr_frontsector && hwr_segz.back == gr_backsector)
		{
			worldhigh = hwr_segz.bc1; worldhighslope = hwr_segz.bc2;
			worldlow = hwr_segz.bf1; worldlowslope = hwr_segz.bf2;
		}
		else
#endif
		{
		SLOPEPARAMS(gr_backsector->c_slope, worldhigh, worldhighslope, gr_backsector->ceilingheight)
		SLOPEPARAMS(gr_backsector->f_slope, worldlow,  worldlowslope,  gr_backsector->floorheight)
		}
#undef SLOPEPARAMS
#else
		worldhigh = gr_backsector->ceilingheight;
		worldlow  = gr_backsector->floorheight;
#endif

		// Sky culling
		if (!gr_curline->polyseg) // Don't do it for polyobjects
		{
			// Sky Ceilings
			wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(INT32_MAX);

			if (gr_frontsector->ceilingpic == skyflatnum)
			{
				if (gr_backsector->ceilingpic == skyflatnum)
				{
					// Both front and back sectors are sky, needs skywall from the frontsector's ceiling, but only if the
					// backsector is lower
					if ((worldhigh <= worldtop && worldhighslope <= worldtopslope)// Assuming ESLOPE is always on with my changes
					&& (worldhigh != worldtop || worldhighslope != worldtopslope))
					// Removing the second line above will render more rarely visible skywalls. Example: Cave garden ceiling in Dark race
					{
#ifdef ESLOPE
						wallVerts[0].y = FIXED_TO_FLOAT(worldhigh);
						wallVerts[1].y = FIXED_TO_FLOAT(worldhighslope);
#else
						wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldhigh);
#endif
						HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
					}
				}
				else
#ifdef _WII
				// not from inside a wall: it would stand between the view
				// and the room, from the wall's own height up
				if (!viewinshut)
#endif
				{
					// Only the frontsector is sky, just draw a skywall from the front ceiling
#ifdef ESLOPE
					wallVerts[0].y = FIXED_TO_FLOAT(worldtop);
					wallVerts[1].y = FIXED_TO_FLOAT(worldtopslope);
#else
					wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldtop);
#endif
					HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
				}
			}
			else if (gr_backsector->ceilingpic == skyflatnum)
			{
				// Only the backsector is sky, just draw a skywall from the front ceiling
#ifdef ESLOPE
				wallVerts[0].y = FIXED_TO_FLOAT(worldtop);
				wallVerts[1].y = FIXED_TO_FLOAT(worldtopslope);
#else
				wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldtop);
#endif
				HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
			}


			// Sky Floors
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(INT32_MIN);

			if (gr_frontsector->floorpic == skyflatnum)
			{
				if (gr_backsector->floorpic == skyflatnum)
				{
					// Both front and back sectors are sky, needs skywall from the backsector's floor, but only if the
					// it's higher, also needs to check for bottomtexture as the floors don't usually move down
					// when both sides are sky floors
					if ((worldlow >= worldbottom && worldlowslope >= worldbottomslope)
					&& (worldlow != worldbottom || worldlowslope != worldbottomslope)
					// Removing the second line above will render more rarely visible skywalls. Example: Cave garden ceiling in Dark race
					&& !(gr_sidedef->bottomtexture))
					{
#ifdef ESLOPE
						wallVerts[3].y = FIXED_TO_FLOAT(worldlow);
						wallVerts[2].y = FIXED_TO_FLOAT(worldlowslope);
#else
						wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(worldlow);
#endif

						HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
					}
				}
				else
#ifdef _WII
				if (!viewinshut) // the same, from the wall's height down
#endif
				{
					// Only the backsector has sky, just draw a skywall from the back floor
#ifdef ESLOPE
					wallVerts[3].y = FIXED_TO_FLOAT(worldbottom);
					wallVerts[2].y = FIXED_TO_FLOAT(worldbottomslope);
#else
					wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(worldbottom);
#endif

					HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
				}
			}
			else if ((gr_backsector->floorpic == skyflatnum) && !(gr_sidedef->bottomtexture))
			{
				// Only the backsector has sky, just draw a skywall from the back floor if there's no bottomtexture
#ifdef ESLOPE
				wallVerts[3].y = FIXED_TO_FLOAT(worldlow);
				wallVerts[2].y = FIXED_TO_FLOAT(worldlowslope);
#else
				wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(worldlow);
#endif

				HWR_DrawTwoSidedSkyWall(wallVerts, &Surf);
			}

		}

		// hack to allow height changes in outdoor areas
		// This is what gets rid of the upper textures if there should be sky
		if (gr_frontsector->ceilingpic == skyflatnum &&
			gr_backsector->ceilingpic  == skyflatnum)
		{
			worldtop = worldhigh;
#ifdef ESLOPE
			worldtopslope = worldhighslope;
#endif
		}

		gr_toptexture = R_GetTextureNum(gr_sidedef->toptexture);
		gr_bottomtexture = R_GetTextureNum(gr_sidedef->bottomtexture);

		// check TOP TEXTURE
		if ((
#ifdef ESLOPE
			worldhighslope < worldtopslope ||
#endif
            worldhigh < worldtop
            ) && gr_toptexture)
		{
			{
				fixed_t texturevpegtop; // top

				grTex = HWR_GetTexture(gr_toptexture);

				// PEGGING
				if (gr_linedef->flags & ML_DONTPEGTOP)
					texturevpegtop = 0;
#ifdef ESLOPE
				else if (gr_linedef->flags & ML_EFFECT1)
					texturevpegtop = worldhigh + textureheight[gr_sidedef->toptexture] - worldtop;
				else
					texturevpegtop = gr_backsector->ceilingheight + textureheight[gr_sidedef->toptexture] - gr_frontsector->ceilingheight;
#else
                else
                    texturevpegtop = worldhigh + textureheight[gr_sidedef->toptexture] - worldtop;
#endif

				texturevpegtop += gr_sidedef->rowoffset;

				// This is so that it doesn't overflow and screw up the wall, it doesn't need to go higher than the texture's height anyway
#ifdef _WII
				// (the same height from the table the game keeps of them, and a
				// remainder is only worked out when there is one: a division,
				// for nearly every wall that has a top or a bottom, otherwise)
				{
					const fixed_t texh = textureheight[gr_toptexture];
					if (texturevpegtop >= texh || texturevpegtop <= -texh)
						texturevpegtop %= texh;
				}
#else
				texturevpegtop %= textures[gr_toptexture]->height<<FRACBITS;
#endif

				wallVerts[3].t = wallVerts[2].t = texturevpegtop * grTex->scaleY;
				wallVerts[0].t = wallVerts[1].t = (texturevpegtop + gr_frontsector->ceilingheight - gr_backsector->ceilingheight) * grTex->scaleY;
				wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
				wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;

#ifdef ESLOPE
				// Adjust t value for sloped walls
				if (!(gr_linedef->flags & ML_EFFECT1))
				{
					// Unskewed
					wallVerts[3].t -= (worldtop - gr_frontsector->ceilingheight) * grTex->scaleY;
					wallVerts[2].t -= (worldtopslope - gr_frontsector->ceilingheight) * grTex->scaleY;
					wallVerts[0].t -= (worldhigh - gr_backsector->ceilingheight) * grTex->scaleY;
					wallVerts[1].t -= (worldhighslope - gr_backsector->ceilingheight) * grTex->scaleY;
				}
				else if (gr_linedef->flags & ML_DONTPEGTOP)
				{
					// Skewed by top
					wallVerts[0].t = (texturevpegtop + worldtop - worldhigh) * grTex->scaleY;
					wallVerts[1].t = (texturevpegtop + worldtopslope - worldhighslope) * grTex->scaleY;
				}
				else
				{
					// Skewed by bottom
					wallVerts[0].t = wallVerts[1].t = (texturevpegtop + worldtop - worldhigh) * grTex->scaleY;
					wallVerts[3].t = wallVerts[0].t - (worldtop - worldhigh) * grTex->scaleY;
					wallVerts[2].t = wallVerts[1].t - (worldtopslope - worldhighslope) * grTex->scaleY;
				}
#endif
			}

			// set top/bottom coords
#ifdef ESLOPE
			wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = FIXED_TO_FLOAT(worldhigh);
			wallVerts[2].y = FIXED_TO_FLOAT(worldtopslope);
			wallVerts[1].y = FIXED_TO_FLOAT(worldhighslope);
#else
			wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldhigh);
#endif
#ifdef _WII
			if ((grTex->mipmap.flags & TF_WIIOPAQUE) && !HWR_WiiOccCutsSolids(gr_frontsector)
				&& worldhigh <= worldtop
#ifdef ESLOPE
				&& worldhighslope <= worldtopslope
#endif
				)
			{
				hwr_occseg.upper = true;
				hwr_occseg.zu1 = wallVerts[0].y;
				hwr_occseg.zu2 = wallVerts[1].y;
			}
#endif

			if (gr_frontsector->numlights)
				HWR_SplitWall(gr_frontsector, wallVerts, gr_toptexture, &Surf, FF_CUTLEVEL, NULL);
			else if (grTex->mipmap.flags & TF_TRANSPARENT)
				HWR_AddTransparentWall(wallVerts, &Surf, gr_toptexture, PF_Environment, false, lightnum, colormap);
			else
				HWR_ProjectWall(wallVerts, &Surf, PF_Masked, lightnum, colormap);
		}

		// check BOTTOM TEXTURE
		if ((
#ifdef ESLOPE
			worldlowslope > worldbottomslope ||
#endif
            worldlow > worldbottom) && gr_bottomtexture) //only if VISIBLE!!!
		{
			{
				fixed_t texturevpegbottom = 0; // bottom

				grTex = HWR_GetTexture(gr_bottomtexture);

				// PEGGING
#ifdef ESLOPE
				if (!(gr_linedef->flags & ML_DONTPEGBOTTOM))
					texturevpegbottom = 0;
				else if (gr_linedef->flags & ML_EFFECT1)
					texturevpegbottom = worldbottom - worldlow;
				else
					texturevpegbottom = gr_frontsector->floorheight - gr_backsector->floorheight;
#else
				if (gr_linedef->flags & ML_DONTPEGBOTTOM)
					texturevpegbottom = worldbottom - worldlow;
                else
                    texturevpegbottom = 0;
#endif

				texturevpegbottom += gr_sidedef->rowoffset;

				// This is so that it doesn't overflow and screw up the wall, it doesn't need to go higher than the texture's height anyway
#ifdef _WII
				{
					const fixed_t texh = textureheight[gr_bottomtexture];
					if (texturevpegbottom >= texh || texturevpegbottom <= -texh)
						texturevpegbottom %= texh;
				}
#else
				texturevpegbottom %= textures[gr_bottomtexture]->height<<FRACBITS;
#endif

				wallVerts[3].t = wallVerts[2].t = texturevpegbottom * grTex->scaleY;
				wallVerts[0].t = wallVerts[1].t = (texturevpegbottom + gr_backsector->floorheight - gr_frontsector->floorheight) * grTex->scaleY;
				wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
				wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;

#ifdef ESLOPE
				// Adjust t value for sloped walls
				if (!(gr_linedef->flags & ML_EFFECT1))
				{
					// Unskewed
					wallVerts[0].t -= (worldbottom - gr_frontsector->floorheight) * grTex->scaleY;
					wallVerts[1].t -= (worldbottomslope - gr_frontsector->floorheight) * grTex->scaleY;
					wallVerts[3].t -= (worldlow - gr_backsector->floorheight) * grTex->scaleY;
					wallVerts[2].t -= (worldlowslope - gr_backsector->floorheight) * grTex->scaleY;
				}
				else if (gr_linedef->flags & ML_DONTPEGBOTTOM)
				{
					// Skewed by bottom
					wallVerts[0].t = wallVerts[1].t = (texturevpegbottom + worldlow - worldbottom) * grTex->scaleY;
					//wallVerts[3].t = wallVerts[0].t - (worldlow - worldbottom) * grTex->scaleY; // no need, [3] is already this
					wallVerts[2].t = wallVerts[1].t - (worldlowslope - worldbottomslope) * grTex->scaleY;
				}
				else
				{
					// Skewed by top
					wallVerts[0].t = (texturevpegbottom + worldlow - worldbottom) * grTex->scaleY;
					wallVerts[1].t = (texturevpegbottom + worldlowslope - worldbottomslope) * grTex->scaleY;
				}
#endif
			}

			// set top/bottom coords
#ifdef ESLOPE
			wallVerts[3].y = FIXED_TO_FLOAT(worldlow);
			wallVerts[0].y = FIXED_TO_FLOAT(worldbottom);
			wallVerts[2].y = FIXED_TO_FLOAT(worldlowslope);
			wallVerts[1].y = FIXED_TO_FLOAT(worldbottomslope);
#else
			wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(worldlow);
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldbottom);
#endif
#ifdef _WII
			if ((grTex->mipmap.flags & TF_WIIOPAQUE) && !HWR_WiiOccCutsSolids(gr_frontsector)
				&& worldlow >= worldbottom
#ifdef ESLOPE
				&& worldlowslope >= worldbottomslope
#endif
				)
			{
				hwr_occseg.lower = true;
				hwr_occseg.zl1 = wallVerts[3].y;
				hwr_occseg.zl2 = wallVerts[2].y;
			}
#endif

			if (gr_frontsector->numlights)
				HWR_SplitWall(gr_frontsector, wallVerts, gr_bottomtexture, &Surf, FF_CUTLEVEL, NULL);
			else if (grTex->mipmap.flags & TF_TRANSPARENT)
				HWR_AddTransparentWall(wallVerts, &Surf, gr_bottomtexture, PF_Environment, false, lightnum, colormap);
			else
				HWR_ProjectWall(wallVerts, &Surf, PF_Masked, lightnum, colormap);
		}
		gr_midtexture = R_GetTextureNum(gr_sidedef->midtexture);
		if (gr_midtexture)
		{
			FBITFIELD blendmode;
			sector_t *front, *back;
			fixed_t  popentop, popenbottom, polytop, polybottom, lowcut, highcut;
			fixed_t     texturevpeg = 0;
			INT32 repeats;

			if (gr_linedef->frontsector->heightsec != -1)
				front = &sectors[gr_linedef->frontsector->heightsec];
			else
				front = gr_linedef->frontsector;

			if (gr_linedef->backsector->heightsec != -1)
				back = &sectors[gr_linedef->backsector->heightsec];
			else
				back = gr_linedef->backsector;

			if (gr_sidedef->repeatcnt)
				repeats = 1 + gr_sidedef->repeatcnt;
			else if (gr_linedef->flags & ML_EFFECT5)
			{
				fixed_t high, low;

				if (front->ceilingheight > back->ceilingheight)
					high = back->ceilingheight;
				else
					high = front->ceilingheight;

				if (front->floorheight > back->floorheight)
					low = front->floorheight;
				else
					low = back->floorheight;

				repeats = (high - low)/textureheight[gr_sidedef->midtexture];
				if ((high-low)%textureheight[gr_sidedef->midtexture])
					repeats++; // tile an extra time to fill the gap -- Monster Iestyn
			}
			else
				repeats = 1;

			// SoM: a little note: This code re-arranging will
			// fix the bug in Nimrod map02. popentop and popenbottom
			// record the limits the texture can be displayed in.
			// polytop and polybottom, are the ideal (i.e. unclipped)
			// heights of the polygon, and h & l, are the final (clipped)
			// poly coords.

#ifdef POLYOBJECTS
			// NOTE: With polyobjects, whenever you need to check the properties of the polyobject sector it belongs to,
			// you must use the linedef's backsector to be correct
			// From CB
			if (gr_curline->polyseg)
			{
				popentop = back->ceilingheight;
				popenbottom = back->floorheight;
			}
			else
#endif
            {
#ifdef ESLOPE
				popentop = min(worldtop, worldhigh);
				popenbottom = max(worldbottom, worldlow);
#else
				popentop = min(front->ceilingheight, back->ceilingheight);
				popenbottom = max(front->floorheight, back->floorheight);
#endif
			}

#ifdef ESLOPE
			if (gr_linedef->flags & ML_EFFECT2)
			{
				if (!!(gr_linedef->flags & ML_DONTPEGBOTTOM) ^ !!(gr_linedef->flags & ML_EFFECT3))
				{
					polybottom = max(front->floorheight, back->floorheight) + gr_sidedef->rowoffset;
					polytop = polybottom + textureheight[gr_midtexture]*repeats;
				}
				else
				{
					polytop = min(front->ceilingheight, back->ceilingheight) + gr_sidedef->rowoffset;
					polybottom = polytop - textureheight[gr_midtexture]*repeats;
				}
			}
			else if (!!(gr_linedef->flags & ML_DONTPEGBOTTOM) ^ !!(gr_linedef->flags & ML_EFFECT3))
#else
            if (gr_linedef->flags & ML_DONTPEGBOTTOM)
#endif
			{
				polybottom = popenbottom + gr_sidedef->rowoffset;
				polytop = polybottom + textureheight[gr_midtexture]*repeats;
			}
			else
			{
				polytop = popentop + gr_sidedef->rowoffset;
				polybottom = polytop - textureheight[gr_midtexture]*repeats;
			}
			// CB
#ifdef POLYOBJECTS
			// NOTE: With polyobjects, whenever you need to check the properties of the polyobject sector it belongs to,
			// you must use the linedef's backsector to be correct
			if (gr_curline->polyseg)
			{
				lowcut = polybottom;
				highcut = polytop;
			}
#endif
			else
			{
				// The cut-off values of a linedef can always be constant, since every line has an absoulute front and or back sector
				lowcut = popenbottom;
				highcut = popentop;
			}

			h = min(highcut, polytop);
			l = max(polybottom, lowcut);

			{
				// PEGGING
#ifdef ESLOPE
				if (!!(gr_linedef->flags & ML_DONTPEGBOTTOM) ^ !!(gr_linedef->flags & ML_EFFECT3))
#else
				if (gr_linedef->flags & ML_DONTPEGBOTTOM)
#endif
					texturevpeg = textureheight[gr_sidedef->midtexture]*repeats - h + polybottom;
				else
					texturevpeg = polytop - h;

				grTex = HWR_GetTexture(gr_midtexture);

				wallVerts[3].t = wallVerts[2].t = texturevpeg * grTex->scaleY;
				wallVerts[0].t = wallVerts[1].t = (h - l + texturevpeg) * grTex->scaleY;
				wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
				wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;
			}

			// set top/bottom coords
			// Take the texture peg into account, rather than changing the offsets past
			// where the polygon might not be.
			wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(h);
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(l);

#ifdef ESLOPE
			// Correct to account for slopes
			{
				fixed_t midtextureslant;

				if (gr_linedef->flags & ML_EFFECT2)
					midtextureslant = 0;
				else if (!!(gr_linedef->flags & ML_DONTPEGBOTTOM) ^ !!(gr_linedef->flags & ML_EFFECT3))
					midtextureslant = worldlow < worldbottom
							  ? worldbottomslope-worldbottom
							  : worldlowslope-worldlow;
				else
					midtextureslant = worldtop < worldhigh
							  ? worldtopslope-worldtop
							  : worldhighslope-worldhigh;

				polytop += midtextureslant;
				polybottom += midtextureslant;

				highcut += worldtop < worldhigh
						 ? worldtopslope-worldtop
						 : worldhighslope-worldhigh;
				lowcut += worldlow < worldbottom
						? worldbottomslope-worldbottom
						: worldlowslope-worldlow;

				// Texture stuff
				h = min(highcut, polytop);
				l = max(polybottom, lowcut);

				{
					// PEGGING
					if (!!(gr_linedef->flags & ML_DONTPEGBOTTOM) ^ !!(gr_linedef->flags & ML_EFFECT3))
						texturevpeg = textureheight[gr_sidedef->midtexture]*repeats - h + polybottom;
					else
						texturevpeg = polytop - h;
					wallVerts[2].t = texturevpeg * grTex->scaleY;
					wallVerts[1].t = (h - l + texturevpeg) * grTex->scaleY;
				}

				wallVerts[2].y = FIXED_TO_FLOAT(h);
				wallVerts[1].y = FIXED_TO_FLOAT(l);
			}
#endif

			// set alpha for transparent walls (new boom and legacy linedef types)
			// ooops ! this do not work at all because render order we should render it in backtofront order
			switch (gr_linedef->special)
			{
				case 900:
					blendmode = HWR_TranstableToAlpha(tr_trans10, &Surf);
					break;
				case 901:
					blendmode = HWR_TranstableToAlpha(tr_trans20, &Surf);
					break;
				case 902:
					blendmode = HWR_TranstableToAlpha(tr_trans30, &Surf);
					break;
				case 903:
					blendmode = HWR_TranstableToAlpha(tr_trans40, &Surf);
					break;
				case 904:
					blendmode = HWR_TranstableToAlpha(tr_trans50, &Surf);
					break;
				case 905:
					blendmode = HWR_TranstableToAlpha(tr_trans60, &Surf);
					break;
				case 906:
					blendmode = HWR_TranstableToAlpha(tr_trans70, &Surf);
					break;
				case 907:
					blendmode = HWR_TranstableToAlpha(tr_trans80, &Surf);
					break;
				case 908:
					blendmode = HWR_TranstableToAlpha(tr_trans90, &Surf);
					break;
				//  Translucent
				case 102:
				case 121:
				case 123:
				case 124:
				case 125:
				case 141:
				case 142:
				case 144:
				case 145:
				case 174:
				case 175:
				case 192:
				case 195:
				case 221:
				case 253:
				case 256:
					blendmode = PF_Translucent;
					break;
				default:
					blendmode = PF_Masked;
					break;
			}

#ifdef POLYOBJECTS
			if (gr_curline->polyseg && gr_curline->polyseg->translucency > 0)
			{
				if (gr_curline->polyseg->translucency >= NUMTRANSMAPS) // wall not drawn
				{
					Surf.PolyColor.s.alpha = 0x00; // This shouldn't draw anything regardless of blendmode
					blendmode = PF_Masked;
				}
				else
					blendmode = HWR_TranstableToAlpha(gr_curline->polyseg->translucency, &Surf);
			}
#endif

			if (gr_frontsector->numlights)
			{
				if (!(blendmode & PF_Masked))
					HWR_SplitWall(gr_frontsector, wallVerts, gr_midtexture, &Surf, FF_TRANSLUCENT, NULL);
				else
				{
					HWR_SplitWall(gr_frontsector, wallVerts, gr_midtexture, &Surf, FF_CUTLEVEL, NULL);
				}
			}
			else if (!(blendmode & PF_Masked))
				HWR_AddTransparentWall(wallVerts, &Surf, gr_midtexture, blendmode, false, lightnum, colormap);
			else
				HWR_ProjectWall(wallVerts, &Surf, blendmode, lightnum, colormap);
		}
	}
	else
	{
		// Single sided line... Deal only with the middletexture (if one exists)
		gr_midtexture = R_GetTextureNum(gr_sidedef->midtexture);
		if (gr_midtexture && gr_linedef->special != 41) // (Ignore horizon line for OGL)
		{
			{
				fixed_t     texturevpeg;
				// PEGGING
#ifdef ESLOPE
				if ((gr_linedef->flags & (ML_DONTPEGBOTTOM|ML_EFFECT2)) == (ML_DONTPEGBOTTOM|ML_EFFECT2))
					texturevpeg = gr_frontsector->floorheight + textureheight[gr_sidedef->midtexture] - gr_frontsector->ceilingheight + gr_sidedef->rowoffset;
				else
#endif
				if (gr_linedef->flags & ML_DONTPEGBOTTOM)
					texturevpeg = worldbottom + textureheight[gr_sidedef->midtexture] - worldtop + gr_sidedef->rowoffset;
				else
					// top of texture at top
					texturevpeg = gr_sidedef->rowoffset;

				grTex = HWR_GetTexture(gr_midtexture);

				wallVerts[3].t = wallVerts[2].t = texturevpeg * grTex->scaleY;
				wallVerts[0].t = wallVerts[1].t = (texturevpeg + gr_frontsector->ceilingheight - gr_frontsector->floorheight) * grTex->scaleY;
				wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
				wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;

#ifdef ESLOPE
				// Texture correction for slopes
				if (gr_linedef->flags & ML_EFFECT2) {
					wallVerts[3].t += (gr_frontsector->ceilingheight - worldtop) * grTex->scaleY;
					wallVerts[2].t += (gr_frontsector->ceilingheight - worldtopslope) * grTex->scaleY;
					wallVerts[0].t += (gr_frontsector->floorheight - worldbottom) * grTex->scaleY;
					wallVerts[1].t += (gr_frontsector->floorheight - worldbottomslope) * grTex->scaleY;
				} else if (gr_linedef->flags & ML_DONTPEGBOTTOM) {
					wallVerts[3].t = wallVerts[0].t + (worldbottom-worldtop) * grTex->scaleY;
					wallVerts[2].t = wallVerts[1].t + (worldbottomslope-worldtopslope) * grTex->scaleY;
				} else {
					wallVerts[0].t = wallVerts[3].t - (worldbottom-worldtop) * grTex->scaleY;
					wallVerts[1].t = wallVerts[2].t - (worldbottomslope-worldtopslope) * grTex->scaleY;
				}
#endif
			}
#ifdef ESLOPE
			//Set textures properly on single sided walls that are sloped
			wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = FIXED_TO_FLOAT(worldbottom);
			wallVerts[2].y = FIXED_TO_FLOAT(worldtopslope);
			wallVerts[1].y = FIXED_TO_FLOAT(worldbottomslope);
#else
			// set top/bottom coords
			wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldbottom);
#endif
#ifdef _WII
			// (from the floor to the ceiling: as a lower wall up to the
			// ceiling and an upper one down to the floor, HWR_WiiOccCover)
			if ((grTex->mipmap.flags & TF_WIIOPAQUE) && !HWR_WiiOccCutsSolids(gr_frontsector))
			{
				hwr_occseg.lower = hwr_occseg.upper = true;
				hwr_occseg.zl1 = hwr_occseg.zc1;
				hwr_occseg.zl2 = hwr_occseg.zc2;
				hwr_occseg.zu1 = hwr_occseg.zf1;
				hwr_occseg.zu2 = hwr_occseg.zf2;
			}
#endif

			if (gr_frontsector->numlights)
				HWR_SplitWall(gr_frontsector, wallVerts, gr_midtexture, &Surf, FF_CUTLEVEL, NULL);
			// I don't think that solid walls can use translucent linedef types...
			else
			{
				if (grTex->mipmap.flags & TF_TRANSPARENT)
					HWR_AddTransparentWall(wallVerts, &Surf, gr_midtexture, PF_Environment, false, lightnum, colormap);
				else
					HWR_ProjectWall(wallVerts, &Surf, PF_Masked, lightnum, colormap);
			}
		}
		else
		{
#ifdef ESLOPE
			//Set textures properly on single sided walls that are sloped
			wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = FIXED_TO_FLOAT(worldbottom);
			wallVerts[2].y = FIXED_TO_FLOAT(worldtopslope);
			wallVerts[1].y = FIXED_TO_FLOAT(worldbottomslope);
#else
			// set top/bottom coords
			wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(worldtop);
			wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldbottom);
#endif

			// When there's no midtexture, draw a skywall to prevent rendering behind it
			HWR_DrawSkyWall(wallVerts, &Surf);
		}


		// Single sided lines are simple for skywalls, just need to draw from the top or bottom of the sector if there's
		// a sky flat
		if (!gr_curline->polyseg)
		{
			if (gr_frontsector->ceilingpic == skyflatnum) // It's a single-sided line with sky for its sector
			{
				wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(INT32_MAX);
#ifdef ESLOPE
				wallVerts[0].y = FIXED_TO_FLOAT(worldtop);
				wallVerts[1].y = FIXED_TO_FLOAT(worldtopslope);
#else
				wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(worldtop);
#endif
				HWR_DrawSkyWall(wallVerts, &Surf);
			}
			if (gr_frontsector->floorpic == skyflatnum)
			{
#ifdef ESLOPE
				wallVerts[3].y = FIXED_TO_FLOAT(worldbottom);
				wallVerts[2].y = FIXED_TO_FLOAT(worldbottomslope);
#else
				wallVerts[3].y = wallVerts[2].y = FIXED_TO_FLOAT(worldbottom);
#endif
				wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(INT32_MIN);

				HWR_DrawSkyWall(wallVerts, &Surf);
			}
		}
	}


	//Hurdler: 3d-floors test
	if (gr_frontsector && gr_backsector && gr_frontsector->tag != gr_backsector->tag && (gr_backsector->ffloors || gr_frontsector->ffloors))
	{
		ffloor_t * rover;
		fixed_t    highcut = 0, lowcut = 0;
#if defined (_WII) && defined (ESLOPE)
		fixed_t    fofcut[4]; // the opening: bottom at pv1, at pv2, top at pv1, at pv2
#endif

		INT32 texnum;
		line_t * newline = NULL; // Multi-Property FOF

        ///TODO add slope support (fixing cutoffs, proper wall clipping) - maybe just disable highcut/lowcut if either sector or FOF has a slope
        ///     to allow fun plane intersecting in OGL? But then people would abuse that and make software look bad. :C
		highcut = gr_frontsector->ceilingheight < gr_backsector->ceilingheight ? gr_frontsector->ceilingheight : gr_backsector->ceilingheight;
		lowcut = gr_frontsector->floorheight > gr_backsector->floorheight ? gr_frontsector->floorheight : gr_backsector->floorheight;
#if defined (_WII) && defined (ESLOPE)
		// (the line's opening at each end, slopes and all: see HWR_WiiFofSideCut)
		{
			const fixed_t fc1 = gr_frontsector->c_slope ? P_GetZAt(gr_frontsector->c_slope, v1x, v1y) : gr_frontsector->ceilingheight;
			const fixed_t fc2 = gr_frontsector->c_slope ? P_GetZAt(gr_frontsector->c_slope, v2x, v2y) : gr_frontsector->ceilingheight;

			fofcut[0] = max(worldbottom, worldlow);
			fofcut[1] = max(worldbottomslope, worldlowslope);
			fofcut[2] = min(fc1, worldhigh);
			fofcut[3] = min(fc2, worldhighslope);
		}
#endif

		if (gr_backsector->ffloors)
		{
			for (rover = gr_backsector->ffloors; rover; rover = rover->next)
			{
				if (!(rover->flags & FF_EXISTS) || !(rover->flags & FF_RENDERSIDES) || (rover->flags & FF_INVERTSIDES))
					continue;
				if (*rover->topheight < lowcut || *rover->bottomheight > highcut)
					continue;

				texnum = R_GetTextureNum(sides[rover->master->sidenum[0]].midtexture);

				if (rover->master->flags & ML_TFERLINE)
				{
					size_t linenum = min((size_t)(gr_curline->linedef-gr_backsector->lines[0]), rover->master->frontsector->linecount);
					newline = rover->master->frontsector->lines[0] + linenum;
					texnum = R_GetTextureNum(sides[newline->sidenum[0]].midtexture);
				}

#ifdef ESLOPE
				h  = *rover->t_slope ? P_GetZAt(*rover->t_slope, v1x, v1y) : *rover->topheight;
				hS = *rover->t_slope ? P_GetZAt(*rover->t_slope, v2x, v2y) : *rover->topheight;
				l  = *rover->b_slope ? P_GetZAt(*rover->b_slope, v1x, v1y) : *rover->bottomheight;
				lS = *rover->b_slope ? P_GetZAt(*rover->b_slope, v2x, v2y) : *rover->bottomheight;
#ifdef _WII
				if (!HWR_WiiFofSideCut(wallVerts, &vs, &ve, &h, &hS, &l, &lS, fofcut))
					continue;
#else
				if (!(*rover->t_slope) && !gr_frontsector->c_slope && !gr_backsector->c_slope && h > highcut)
					h = hS = highcut;
				if (!(*rover->b_slope) && !gr_frontsector->f_slope && !gr_backsector->f_slope && l < lowcut)
					l = lS = lowcut;
#endif
				//Hurdler: HW code starts here
				//FIXME: check if peging is correct
				// set top/bottom coords

				wallVerts[3].y = FIXED_TO_FLOAT(h);
				wallVerts[2].y = FIXED_TO_FLOAT(hS);
				wallVerts[0].y = FIXED_TO_FLOAT(l);
				wallVerts[1].y = FIXED_TO_FLOAT(lS);
#else
				h = *rover->topheight;
				l = *rover->bottomheight;
				if (h > highcut)
					h = highcut;
				if (l < lowcut)
					l = lowcut;
				//Hurdler: HW code starts here
				//FIXME: check if peging is correct
				// set top/bottom coords
				wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(h);
				wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(l);
#endif
				if (rover->flags & FF_FOG)
				{
					wallVerts[3].t = wallVerts[2].t = 0;
					wallVerts[0].t = wallVerts[1].t = 0;
					wallVerts[0].s = wallVerts[3].s = 0;
					wallVerts[2].s = wallVerts[1].s = 0;
				}
				else
				{
					fixed_t texturevpeg;
					boolean attachtobottom = false;
#ifdef ESLOPE
					boolean slopeskew = false; // skew FOF walls with slopes?
#endif

					// Wow, how was this missing from OpenGL for so long?
					// ...Oh well, anyway, Lower Unpegged now changes pegging of FOFs like in software
					// -- Monster Iestyn 26/06/18
					if (newline)
					{
						texturevpeg = sides[newline->sidenum[0]].rowoffset;
						attachtobottom = !!(newline->flags & ML_DONTPEGBOTTOM);
#ifdef ESLOPE
						slopeskew = !!(newline->flags & ML_DONTPEGTOP);
#endif
					}
					else
					{
						texturevpeg = sides[rover->master->sidenum[0]].rowoffset;
						attachtobottom = !!(gr_linedef->flags & ML_DONTPEGBOTTOM);
#ifdef ESLOPE
						slopeskew = !!(rover->master->flags & ML_DONTPEGTOP);
#endif
					}

					grTex = HWR_GetTexture(texnum);

#ifdef ESLOPE
					if (!slopeskew) // no skewing
					{
						if (attachtobottom)
							texturevpeg -= *rover->topheight - *rover->bottomheight;
						wallVerts[3].t = (*rover->topheight - h + texturevpeg) * grTex->scaleY;
						wallVerts[2].t = (*rover->topheight - hS + texturevpeg) * grTex->scaleY;
						wallVerts[0].t = (*rover->topheight - l + texturevpeg) * grTex->scaleY;
						wallVerts[1].t = (*rover->topheight - lS + texturevpeg) * grTex->scaleY;
					}
					else
					{
						if (!attachtobottom) // skew by top
						{
							wallVerts[3].t = wallVerts[2].t = texturevpeg * grTex->scaleY;
							wallVerts[0].t = (h - l + texturevpeg) * grTex->scaleY;
							wallVerts[1].t = (hS - lS + texturevpeg) * grTex->scaleY;
						}
						else // skew by bottom
						{
							wallVerts[0].t = wallVerts[1].t = texturevpeg * grTex->scaleY;
							wallVerts[3].t = wallVerts[0].t - (h - l) * grTex->scaleY;
							wallVerts[2].t = wallVerts[1].t - (hS - lS) * grTex->scaleY;
						}
					}
#else
					if (attachtobottom)
						texturevpeg -= *rover->topheight - *rover->bottomheight;
					wallVerts[3].t = wallVerts[2].t = (*rover->topheight - h + texturevpeg) * grTex->scaleY;
					wallVerts[0].t = wallVerts[1].t = (*rover->topheight - l + texturevpeg) * grTex->scaleY;
#endif

					wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
					wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;
#if defined (_WII) && defined (ESLOPE)
					HWR_WiiFofSideAcross(wallVerts);
#endif
				}
				if (rover->flags & FF_FOG)
				{
					FBITFIELD blendmode;

					blendmode = PF_Fog|PF_NoTexture;

					lightnum = HWR_CalcWallLight(rover->master->frontsector->lightlevel, vs.x, vs.y, ve.x, ve.y);
					colormap = rover->master->frontsector->extra_colormap;

					Surf.PolyColor.s.alpha = HWR_FogBlockAlpha(rover->master->frontsector->lightlevel, rover->master->frontsector->extra_colormap);

					if (gr_frontsector->numlights)
						HWR_SplitWall(gr_frontsector, wallVerts, 0, &Surf, rover->flags, rover);
					else
						HWR_AddTransparentWall(wallVerts, &Surf, 0, blendmode, true, lightnum, colormap);
				}
				else
				{
					FBITFIELD blendmode = PF_Masked;

					if (rover->flags & FF_TRANSLUCENT && rover->alpha < 256)
					{
						blendmode = PF_Translucent;
						Surf.PolyColor.s.alpha = (UINT8)rover->alpha-1 > 255 ? 255 : rover->alpha-1;
					}

					if (gr_frontsector->numlights)
						HWR_SplitWall(gr_frontsector, wallVerts, texnum, &Surf, rover->flags, rover);
					else
					{
						if (blendmode != PF_Masked)
							HWR_AddTransparentWall(wallVerts, &Surf, texnum, blendmode, false, lightnum, colormap);
						else
							HWR_ProjectWall(wallVerts, &Surf, PF_Masked, lightnum, colormap);
					}
				}
			}
		}

		if (gr_frontsector->ffloors) // Putting this seperate should allow 2 FOF sectors to be connected without too many errors? I think?
		{
			for (rover = gr_frontsector->ffloors; rover; rover = rover->next)
			{
				if (!(rover->flags & FF_EXISTS) || !(rover->flags & FF_RENDERSIDES) || !(rover->flags & FF_ALLSIDES))
					continue;
				if (*rover->topheight < lowcut || *rover->bottomheight > highcut)
					continue;

				texnum = R_GetTextureNum(sides[rover->master->sidenum[0]].midtexture);

				if (rover->master->flags & ML_TFERLINE)
				{
					size_t linenum = min((size_t)(gr_curline->linedef-gr_backsector->lines[0]), rover->master->frontsector->linecount);
					newline = rover->master->frontsector->lines[0] + linenum;
					texnum = R_GetTextureNum(sides[newline->sidenum[0]].midtexture);
				}

#ifdef ESLOPE //backsides
				h  = *rover->t_slope ? P_GetZAt(*rover->t_slope, v1x, v1y) : *rover->topheight;
				hS = *rover->t_slope ? P_GetZAt(*rover->t_slope, v2x, v2y) : *rover->topheight;
				l  = *rover->b_slope ? P_GetZAt(*rover->b_slope, v1x, v1y) : *rover->bottomheight;
				lS = *rover->b_slope ? P_GetZAt(*rover->b_slope, v2x, v2y) : *rover->bottomheight;
#ifdef _WII
				if (!HWR_WiiFofSideCut(wallVerts, &vs, &ve, &h, &hS, &l, &lS, fofcut))
					continue;
#else
				if (!(*rover->t_slope) && !gr_frontsector->c_slope && !gr_backsector->c_slope && h > highcut)
					h = hS = highcut;
				if (!(*rover->b_slope) && !gr_frontsector->f_slope && !gr_backsector->f_slope && l < lowcut)
					l = lS = lowcut;
#endif
				//Hurdler: HW code starts here
				//FIXME: check if peging is correct
				// set top/bottom coords

				wallVerts[3].y = FIXED_TO_FLOAT(h);
				wallVerts[2].y = FIXED_TO_FLOAT(hS);
				wallVerts[0].y = FIXED_TO_FLOAT(l);
				wallVerts[1].y = FIXED_TO_FLOAT(lS);
#else
				h = *rover->topheight;
				l = *rover->bottomheight;
				if (h > highcut)
					h = highcut;
				if (l < lowcut)
					l = lowcut;
				//Hurdler: HW code starts here
				//FIXME: check if peging is correct
				// set top/bottom coords
				wallVerts[2].y = wallVerts[3].y = FIXED_TO_FLOAT(h);
				wallVerts[0].y = wallVerts[1].y = FIXED_TO_FLOAT(l);
#endif
				if (rover->flags & FF_FOG)
				{
					wallVerts[3].t = wallVerts[2].t = 0;
					wallVerts[0].t = wallVerts[1].t = 0;
					wallVerts[0].s = wallVerts[3].s = 0;
					wallVerts[2].s = wallVerts[1].s = 0;
				}
				else
				{
					grTex = HWR_GetTexture(texnum);

					if (newline)
					{
						wallVerts[3].t = wallVerts[2].t = (*rover->topheight - h + sides[newline->sidenum[0]].rowoffset) * grTex->scaleY;
						wallVerts[0].t = wallVerts[1].t = (h - l + (*rover->topheight - h + sides[newline->sidenum[0]].rowoffset)) * grTex->scaleY;
					}
					else
					{
						wallVerts[3].t = wallVerts[2].t = (*rover->topheight - h + sides[rover->master->sidenum[0]].rowoffset) * grTex->scaleY;
						wallVerts[0].t = wallVerts[1].t = (h - l + (*rover->topheight - h + sides[rover->master->sidenum[0]].rowoffset)) * grTex->scaleY;
					}

					wallVerts[0].s = wallVerts[3].s = cliplow * grTex->scaleX;
					wallVerts[2].s = wallVerts[1].s = cliphigh * grTex->scaleX;
#if defined (_WII) && defined (ESLOPE)
					HWR_WiiFofSideAcross(wallVerts);
#endif
				}

				if (rover->flags & FF_FOG)
				{
					FBITFIELD blendmode;

					blendmode = PF_Fog|PF_NoTexture;

					lightnum = HWR_CalcWallLight(rover->master->frontsector->lightlevel, vs.x, vs.y, ve.x, ve.y);
					colormap = rover->master->frontsector->extra_colormap;

					Surf.PolyColor.s.alpha = HWR_FogBlockAlpha(rover->master->frontsector->lightlevel, rover->master->frontsector->extra_colormap);

					if (gr_backsector->numlights)
						HWR_SplitWall(gr_backsector, wallVerts, 0, &Surf, rover->flags, rover);
					else
						HWR_AddTransparentWall(wallVerts, &Surf, 0, blendmode, true, lightnum, colormap);
				}
				else
				{
					FBITFIELD blendmode = PF_Masked;

					if (rover->flags & FF_TRANSLUCENT && rover->alpha < 256)
					{
						blendmode = PF_Translucent;
						Surf.PolyColor.s.alpha = (UINT8)rover->alpha-1 > 255 ? 255 : rover->alpha-1;
					}

					if (gr_backsector->numlights)
						HWR_SplitWall(gr_backsector, wallVerts, texnum, &Surf, rover->flags, rover);
					else
					{
						if (blendmode != PF_Masked)
							HWR_AddTransparentWall(wallVerts, &Surf, texnum, blendmode, false, lightnum, colormap);
						else
							HWR_ProjectWall(wallVerts, &Surf, PF_Masked, lightnum, colormap);
					}
				}
			}
		}
	}
//Hurdler: end of 3d-floors test
#ifdef _WII
	HWR_WiiSkyWallsNow(&Surf); // (after all of the line's own walls, see HWR_WiiSkyWallLater)
#endif
}

// From PrBoom:
//
// e6y: Check whether the player can look beyond this line, rturns true if we can't
//

boolean checkforemptylines = true;
// Don't modify anything here, just check
// Kalaron: Modified for sloped linedefs
static boolean CheckClip(sector_t * afrontsector, sector_t * abacksector)
{
	fixed_t frontf1,frontf2, frontc1, frontc2; // front floor/ceiling ends
	fixed_t backf1, backf2, backc1, backc2; // back floor ceiling ends

	// GZDoom method of sloped line clipping

#ifdef ESLOPE
	if (afrontsector->f_slope || afrontsector->c_slope || abacksector->f_slope || abacksector->c_slope)
	{
		fixed_t v1x, v1y, v2x, v2y; // the seg's vertexes as fixed_t
		v1x = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->x);
		v1y = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->y);
		v2x = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->x);
		v2y = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->y);
#define SLOPEPARAMS(slope, end1, end2, normalheight) \
		if (slope) { \
			end1 = P_GetZAt(slope, v1x, v1y); \
			end2 = P_GetZAt(slope, v2x, v2y); \
		} else \
			end1 = end2 = normalheight;

		SLOPEPARAMS(afrontsector->f_slope, frontf1, frontf2, afrontsector->floorheight)
		SLOPEPARAMS(afrontsector->c_slope, frontc1, frontc2, afrontsector->ceilingheight)
		SLOPEPARAMS( abacksector->f_slope, backf1,  backf2,  abacksector->floorheight)
		SLOPEPARAMS( abacksector->c_slope, backc1,  backc2,  abacksector->ceilingheight)
#undef SLOPEPARAMS
#ifdef _WII
		// (HWR_ProcessSeg wants the same eight heights of the same seg next)
		hwr_segz.line = gr_curline;
		hwr_segz.front = afrontsector;
		hwr_segz.back = abacksector;
		hwr_segz.f1 = frontf1; hwr_segz.f2 = frontf2; hwr_segz.c1 = frontc1; hwr_segz.c2 = frontc2;
		hwr_segz.bf1 = backf1; hwr_segz.bf2 = backf2; hwr_segz.bc1 = backc1; hwr_segz.bc2 = backc2;
#endif
	}
	else
#endif
	{
		frontf1 = frontf2 = afrontsector->floorheight;
		frontc1 = frontc2 = afrontsector->ceilingheight;
		backf1 = backf2 = abacksector->floorheight;
		backc1 = backc2 = abacksector->ceilingheight;
	}


#ifdef _WII
	// The camera goes through walls in this game (NOCLIPCAM), and a wall is
	// often a sector with its ceiling down on its floor, level borders above
	// all. Seen from inside one of those every line around it is a shut door
	// by the checks below: nothing of the level was drawn, there was sky and
	// nothing else for as long as the camera stayed in the wall. The software
	// renderer shuts no door of the sector the view is in (R_AddLine), so
	// there the wall is all that goes missing. Here that is only done while
	// the camera is where nothing fits: in such a sector, or under the floor
	// of a raised one or over the ceiling of a low one (a block of wall built
	// as a sector, Ancient Tomb's, where backing into it took the level and
	// the player away too). With the camera in a sector's room these checks
	// are what stops the level behind a wall from being drawn.
	if (afrontsector == viewsector && (hwr_viewinsolid || (frontc1 <= frontf1 && frontc2 <= frontf2)))
	{
		checkforemptylines = false;
		return false;
	}
#endif

	// now check for closed sectors!

	// here we're talking about a CEILING lower than a floor. ...yeah we don't even need to bother.
	if (backc1 <= frontf1 && backc2 <= frontf2)
	{
		checkforemptylines = false;
		return true;
	}

	// here we're talking about floors higher than ceilings, don't even bother either.
	if (backf1 >= frontc1 && backf2 >= frontc2)
	{
		checkforemptylines = false;
		return true;
	}

	// Lat: Ok, here's what we need to do, we want to draw thok barriers. Let's define what a thok barrier is;
	// -Must have ceilheight <= floorheight
	// -ceilpic must be skyflatnum
	// -an adjacant sector needs to have a ceilingheight or a floor height different than the one we have, otherwise, it's just a huge ass wall, we shouldn't render past it.
	// -said adjacant sector cannot also be a thok barrier, because that's also dumb and we could render far more than we need to as a result :V

	if (backc1 <= backf1 && backc2 <= backf2)
	{
		checkforemptylines = false;

		// before we do anything, if both sectors are thok barriers, GET ME OUT OF HERE!
		if (frontc1 <= backc1 && frontc2 <= backc2)
			return true;	// STOP RENDERING.

		// draw floors at the top of thok barriers:
		if (backc1 < frontc1 || backc2 < frontc2)
			return false;

		if (backf1 > frontf1 || backf2 > frontf2)
			return false;

		return true;
	}

	// Window.
	// We know it's a window when the above isn't true and the back and front sectors don't match
	if (backc1 != frontc1 || backc2 != frontc2
		|| backf1 != frontf1 || backf2 != frontf2)
	{
		checkforemptylines = false;
		return false;
	}

	// In this case we just need to check whether there is actually a need to render any lines, so checkforempty lines
	// stays true
	return false;
}

#ifdef _WII
// The clipper (hw_clip.c) only ever compares the angles it is given with
// each other, around the view: any measure that goes round in the same order
// does as well as the angle. This one is dy/(|dx|+|dy|) in each half of the
// circle, one division, where the angle (R_PointToAngleEx) takes two, a
// table and a dozen branches. GZDoom's clipper does the same. The angles
// came to 1.5 ms of every picture on SM Special Stage 3 (thirty-ninth build's
// log), four of them for each wall and box in sight.
//
// A quarter turn is still ANGLE_90 and half a turn ANGLE_180 exactly, and the
// way round from any direction to its opposite is ANGLE_180 exactly too
// (the truncation is the same both ways), so the test for a wall's back side
// in HWR_AddLine decides as it did.
static inline angle_t HWR_PseudoAngle(float dx, float dy)
{
	float s;

	if (dx == 0.0f && dy == 0.0f)
		return 0;
	s = dy / (fabsf(dx) + fabsf(dy));
	if (dx >= 0.0f)
		return (angle_t)(INT32)(s * 1073741824.0f);
	return ANGLE_180 - (angle_t)(INT32)(s * 1073741824.0f);
}

// The same measure for a direction (the edges of the view)
static angle_t HWR_AngleToPseudo(angle_t angle)
{
	const angle_t fine = angle >> ANGLETOFINESHIFT;

	return HWR_PseudoAngle(FIXED_TO_FLOAT(FINECOSINE(fine)), FIXED_TO_FLOAT(FINESINE(fine)));
}

// How far round from the view's direction anything of the picture can be,
// seen from above: what the clipper is started with (HWR_RenderFrame), and
// every wall and floor outside it is left out of the walk.
//
// gld_FrustumAngle's guess is 67 degrees each way at a field of view of 90,
// where the picture (GXDrv_SetTransform, GXDrv_Perspective) shows 45: every
// view walked and drew the walls and floors of a 134 degree wedge, a third
// of them for GX to throw away (the native survey of all 108 maps: a quarter
// fewer of them in a 48 degree wedge). This is the picture's own: its four
// corners are the directions furthest round, tilted with the view's aiming
// (the view turns, then tilts about its sideways axis, then is scaled
// upright by scaley):
//   atan(t / (cos p - s |sin p|))
// t the tangent across (the aspect times that of half the field of view,
// fovadd in it), s the one up and down (over scaley), p the aiming. Three
// degrees to spare. The old guess when the view tilts so far that a corner
// of the picture goes past straight up or down.
static angle_t HWR_WiiFrustumAngle(float fpov, angle_t guess)
{
	const double rad = 3.14159265358979323846 / 180.0;
	double fov = fpov, aspect = 1.0, t, s, p, ahead, deg;

	if (splitscreen == 1) // (as GXDrv_SetTransform's special_splitscreen)
	{
		fov = atan(tan(fov * rad / 2.0) * 0.8) * 2.0 / rad;
		aspect = 2.0;
	}
	if (fov <= 0.0 || fov >= 179.0 || atransform.scaley <= 0.0f)
		return guess;
	t = aspect * tan(fov * rad / 2.0);
	s = tan(fov * rad / 2.0) / atransform.scaley;
	p = (double)atransform.anglex; // (0 to 360: from an angle_t)
	if (p > 180.0)
		p -= 360.0;
	p = fabs(p) * rad;
	if (atransform.shearing) // (the view is not tilted then, the picture is shifted up or down)
		p = 0.0;
	if (p > 3.14159265358979323846 / 2.0)
		return guess;
	ahead = cos(p) - s * sin(p);
	if (ahead < 0.05)
		return guess;
	deg = atan2(t, ahead) / rad + 3.0;
	if (deg >= 89.0)
		return guess;
	return (angle_t)(deg * (4294967296.0 / 360.0));
}

// While the view's own kart cannot be seen (HWR_WiiXrayView), a wall nearer
// to the camera than the cut is not drawn and hides nothing; one that crosses
// the cut is the part of it beyond, in hwr_xrayseg (gr_curline then), its
// texture where it was. False when nothing of the seg is left.
static boolean HWR_WiiXrayCut(seg_t *line, const segends_t *ends)
{
	const polyvertex_t *a, *b;
	float da, db, f;

	// (its ends from segends when it has them: the seg is only read to be cut)
	if (ends)
	{
		da = (ends->x1 - gr_viewx) * gr_viewcos + (ends->y1 - gr_viewy) * gr_viewsin;
		db = (ends->x2 - gr_viewx) * gr_viewcos + (ends->y2 - gr_viewy) * gr_viewsin;
	}
	else
	{
		a = (const polyvertex_t *)line->pv1;
		b = (const polyvertex_t *)line->pv2;
		da = (a->x - gr_viewx) * gr_viewcos + (a->y - gr_viewy) * gr_viewsin;
		db = (b->x - gr_viewx) * gr_viewcos + (b->y - gr_viewy) * gr_viewsin;
	}

	if (da >= hwr_xraydepth && db >= hwr_xraydepth)
		return true;
	if (da < hwr_xraydepth && db < hwr_xraydepth)
		return false;

	a = (const polyvertex_t *)line->pv1;
	b = (const polyvertex_t *)line->pv2;
	f = (hwr_xraydepth - da) / (db - da); // where the cut is, from pv1 (0) to pv2 (1)
	hwr_xrayseg = *line;
	hwr_xrayv1 = *a;
	hwr_xrayv2 = *b;
	if (da < hwr_xraydepth)
	{
		hwr_xrayv1.x = a->x + (b->x - a->x) * f;
		hwr_xrayv1.y = a->y + (b->y - a->y) * f;
		hwr_xrayseg.offset += FLOAT_TO_FIXED(line->flength * f);
		hwr_xrayseg.flength = line->flength * (1.0f - f);
	}
	else
	{
		hwr_xrayv2.x = a->x + (b->x - a->x) * f;
		hwr_xrayv2.y = a->y + (b->y - a->y) * f;
		hwr_xrayseg.flength = line->flength * f;
	}
	hwr_xrayseg.pv1 = &hwr_xrayv1;
	hwr_xrayseg.pv2 = &hwr_xrayv2;
	gr_curline = &hwr_xrayseg;
	return true;
}

// Whether the walls between the camera and the view's own kart are left out
// in this view, and where they are cut. The camera has no collision in this
// game (NOCLIPCAM): backed into a wall it ends up inside it, or through it
// in the room behind, and the walk then stopped at the wall's sides, kart
// and track gone (Ancient Tomb and Sand Valley in the forty-fifth build's
// log: under a raised block's floor whose sides shut the view, in a pocket
// of the sky sector closed by a one-sided line, behind a block in a strip of
// open floor). The software renderer only leaves the camera's own sector
// open, which none of those is. So: when the camera is where nothing fits,
// or the kart is wholly out of its sight (P_WiiSightFromView, the game's
// line of sight from the camera's eye), every wall nearer than the kart is
// as if it were not there. Floors, ceilings and sprites are drawn as before.
#define XRAYLEAST (32.0f) // the kart closer ahead than this: a view from it, or beside it
#define XRAYMARGIN (16.0f) // the cut is this much nearer than the kart's middle
static void HWR_WiiXrayView(boolean skybox)
{
	mobj_t *mo;
	interpmobjstate_t interp = {0};
	float depth;

	hwr_xray = false;
#ifdef BENCH
	if (!skybox && !hwrhiddenview)
		hwr_benchviews++;
#endif
	if (skybox || hwrhiddenview || !viewplayer || !viewplayer->mo
		|| P_MobjWasRemoved(viewplayer->mo) || !viewplayer->mo->subsector)
		return;
	mo = viewplayer->mo;
	R_InterpolateMobjState(mo, (R_UsingFrameInterpolation() && !paused) ? rendertimefrac : FRACUNIT, &interp);
	depth = (FIXED_TO_FLOAT(interp.x) - gr_viewx) * gr_viewcos + (FIXED_TO_FLOAT(interp.y) - gr_viewy) * gr_viewsin;
	if (depth < XRAYLEAST)
		return;
	if (!hwr_viewinsolid && P_WiiSightFromView(viewx, viewy, viewz, mo))
		return;
#ifdef BENCH
	hwr_benchxray++;
	if (hwr_viewinsolid)
		hwr_benchxraysolid++;
#endif
	hwr_xray = true;
	hwr_xraydepth = depth - XRAYMARGIN;
}
#endif

#ifdef _WII
// The front sector's floor and ceiling at the ends of a seg HWR_ProcessSeg
// is not given (an empty line), nothing drawn on it: hwr_occseg
static void HWR_WiiOccFront(void)
{
	const polyvertex_t *p1 = (const polyvertex_t *)gr_curline->pv1;
	const polyvertex_t *p2 = (const polyvertex_t *)gr_curline->pv2;

	hwr_occseg.zf1 = hwr_occseg.zf2 = FIXED_TO_FLOAT(gr_frontsector->floorheight);
	hwr_occseg.zc1 = hwr_occseg.zc2 = FIXED_TO_FLOAT(gr_frontsector->ceilingheight);
#ifdef ESLOPE
	if (gr_frontsector->f_slope)
	{
		hwr_occseg.zf1 = FIXED_TO_FLOAT(P_GetZAt(gr_frontsector->f_slope, FLOAT_TO_FIXED(p1->x), FLOAT_TO_FIXED(p1->y)));
		hwr_occseg.zf2 = FIXED_TO_FLOAT(P_GetZAt(gr_frontsector->f_slope, FLOAT_TO_FIXED(p2->x), FLOAT_TO_FIXED(p2->y)));
	}
	if (gr_frontsector->c_slope)
	{
		hwr_occseg.zc1 = FIXED_TO_FLOAT(P_GetZAt(gr_frontsector->c_slope, FLOAT_TO_FIXED(p1->x), FLOAT_TO_FIXED(p1->y)));
		hwr_occseg.zc2 = FIXED_TO_FLOAT(P_GetZAt(gr_frontsector->c_slope, FLOAT_TO_FIXED(p2->x), FLOAT_TO_FIXED(p2->y)));
	}
#else
	(void)p1;
	(void)p2;
#endif
	hwr_occseg.zl1 = hwr_occseg.zc1;
	hwr_occseg.zl2 = hwr_occseg.zc2;
	hwr_occseg.zu1 = hwr_occseg.zf1;
	hwr_occseg.zu2 = hwr_occseg.zf2;
	hwr_occseg.lower = hwr_occseg.upper = false;
}
#endif

// HWR_AddLine
// Clips the given segment and adds any visible pieces to the line list.
#ifdef _WII
// (ends: its ends in segends, from HWR_Subsector; NULL for another seg, or
// without them, and the seg is read for them)
static void HWR_WiiAddLine(seg_t *line, const segends_t *ends);

void HWR_AddLine(seg_t *line)
{
	HWR_WiiAddLine(line, NULL);
}

static void HWR_WiiAddLine(seg_t *line, const segends_t *ends)
#else
void HWR_AddLine(seg_t *line)
#endif
{
	angle_t angle1, angle2;

	// SoM: Backsector needs to be run through R_FakeFlat
	static sector_t tempsec;

#ifndef _WII
	fixed_t v1x, v1y, v2x, v2y; // the seg's vertexes as fixed_t
#else
	boolean occshut = false; // the clipper shuts its angle (HWR_WiiOccCover)
#endif
#ifdef POLYOBJECTS
#ifdef _WII
	if (!ends) // (one of the level's segs: HWR_Subsector left the polyobjects' out)
#endif
	if (line->polyseg && !(line->polyseg->flags & POF_RENDERSIDES))
		return;
#endif

	HWR_PROFCOUNT(GXCOUNT_SEGS);
	gr_curline = line;
#ifdef _WII
	hwr_segz.line = NULL; // (CheckClip's heights are for this seg only)
	if (hwr_xray)
	{
		if (!HWR_WiiXrayCut(line, ends))
			return;
		if (gr_curline != line)
			ends = NULL; // (cut: hwr_xrayseg's own ends)
	}
#endif

#ifndef _WII
	v1x = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->x);
	v1y = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv1)->y);
	v2x = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->x);
	v2y = FLOAT_TO_FIXED(((polyvertex_t *)gr_curline->pv2)->y);
#endif

	// OPTIMIZE: quickly reject orthogonal back sides.
#ifdef _WII
	{
		// A subsector's segs go around it one after the other, and where
		// one ends the next most often begins: that corner's angle was
		// worked out a moment ago.
		static float lastx, lasty, lastviewx, lastviewy;
		static angle_t lastangle;
		static boolean lastknown = false;
		float p1x, p1y, p2x, p2y;

		if (ends)
		{
			p1x = ends->x1;
			p1y = ends->y1;
			p2x = ends->x2;
			p2y = ends->y2;
		}
		else
		{
			const polyvertex_t *p1 = (const polyvertex_t *)gr_curline->pv1;
			const polyvertex_t *p2 = (const polyvertex_t *)gr_curline->pv2;

			p1x = p1->x;
			p1y = p1->y;
			p2x = p2->x;
			p2y = p2->y;
		}

		// The back side test below, without the divisions, for a seg that
		// is turned away by more than a tenth of a degree (half of the segs
		// looked at are). Nearer to edge-on, the angles decide as before.
		{
			const float x1 = p1x - gr_viewx, y1 = p1y - gr_viewy;
			const float x2 = p2x - gr_viewx, y2 = p2y - gr_viewy;

			if (WIINEW(1) && x1 * y2 - y1 * x2 > 0.002f * (fabsf(x1) + fabsf(y1)) * (fabsf(x2) + fabsf(y2)))
				return;
		}

		if (lastknown && p1x == lastx && p1y == lasty && gr_viewx == lastviewx && gr_viewy == lastviewy)
			angle1 = lastangle;
		else
			angle1 = HWR_PseudoAngle(p1x - gr_viewx, p1y - gr_viewy);
		angle2 = HWR_PseudoAngle(p2x - gr_viewx, p2y - gr_viewy);

		lastx = p2x;
		lasty = p2y;
		lastviewx = gr_viewx;
		lastviewy = gr_viewy;
		lastangle = angle2;
		lastknown = true;
	}
#else
	angle1 = R_PointToAngleEx(viewx, viewy, v1x, v1y);
	angle2 = R_PointToAngleEx(viewx, viewy, v2x, v2y);
#endif

	 // PrBoom: Back side, i.e. backface culling - read: endAngle >= startAngle!
	if (angle2 - angle1 < ANGLE_180)
		return;

	// PrBoom: use REAL clipping math YAYYYYYYY!!!
	if (!gld_clipper_SafeCheckRange(angle2, angle1))
		return;

	checkforemptylines = true;

	gr_backsector = line->backsector;

	if (!line->backsector)
	{
		gld_clipper_SafeAddClipRange(angle2, angle1);
#ifdef _WII
		occshut = true;
#endif
	}
	else
	{
#ifdef _WII
		if (WIINEW(2) && gr_backsector->midmap == -1 && gr_backsector->heightsec == -1)
			gr_backsector->extra_colormap = NULL; // (R_FakeFlat, see HWR_Subsector)
		else
#endif
		gr_backsector = R_FakeFlat(gr_backsector, &tempsec, NULL, NULL, true);
		if (CheckClip(gr_frontsector, gr_backsector))
		{
			gld_clipper_SafeAddClipRange(angle2, angle1);
			checkforemptylines = false;
#ifdef _WII
			occshut = true;
#endif
		}
		// Reject empty lines used for triggers and special events.
		// Identical floor and ceiling on both sides,
		//  identical light levels on both sides,
		//  and no middle texture.
		if (checkforemptylines && R_IsEmptyLine(line, gr_frontsector, gr_backsector))
		{
#ifdef _WII
			// (crossed all the same)
			if (hwr_occon && !line->polyseg)
			{
				HWR_WiiOccFront();
				HWR_WiiOccCover((polyvertex_t *)gr_curline->pv1, (polyvertex_t *)gr_curline->pv2, false);
			}
#endif
			return;
		}
    }

	HWR_ProcessSeg(); // Doesn't need arguments because they're defined globally :D
#ifdef _WII
	if (hwr_occon && !line->polyseg)
		HWR_WiiOccCover((polyvertex_t *)gr_curline->pv1, (polyvertex_t *)gr_curline->pv2, occshut);
#endif
	return;
}

// HWR_CheckBBox
// Checks BSP node/subtree bounding box.
// Returns true
//  if some part of the bbox might be visible.
//
// modified to use local variables

boolean HWR_CheckBBox(fixed_t *bspcoord)
{
	INT32 boxpos;
	fixed_t px1, py1, px2, py2;
	angle_t angle1, angle2;

	// Find the corners of the box
	// that define the edges from current viewpoint.
	if (viewx <= bspcoord[BOXLEFT])
		boxpos = 0;
	else if (viewx < bspcoord[BOXRIGHT])
		boxpos = 1;
	else
		boxpos = 2;

	if (viewy >= bspcoord[BOXTOP])
		boxpos |= 0;
	else if (viewy > bspcoord[BOXBOTTOM])
		boxpos |= 1<<2;
	else
		boxpos |= 2<<2;

	if (boxpos == 5)
		return true;

	px1 = bspcoord[checkcoord[boxpos][0]];
	py1 = bspcoord[checkcoord[boxpos][1]];
	px2 = bspcoord[checkcoord[boxpos][2]];
	py2 = bspcoord[checkcoord[boxpos][3]];

#ifdef _WII
	// (the clipper's measure, see HWR_PseudoAngle)
	angle1 = HWR_PseudoAngle(FIXED_TO_FLOAT(px1) - gr_viewx, FIXED_TO_FLOAT(py1) - gr_viewy);
	angle2 = HWR_PseudoAngle(FIXED_TO_FLOAT(px2) - gr_viewx, FIXED_TO_FLOAT(py2) - gr_viewy);
#else
	angle1 = R_PointToAngleEx(viewx, viewy, px1, py1);
	angle2 = R_PointToAngleEx(viewx, viewy, px2, py2);
#endif
	return gld_clipper_SafeCheckRange(angle2, angle1);
}

#ifdef POLYOBJECTS

//
// HWR_AddPolyObjectSegs
//
// haleyjd 02/19/06
// Adds all segs in all polyobjects in the given subsector.
// Modified for hardware rendering.
//
void HWR_AddPolyObjectSegs(void)
{
	size_t i, j;
	seg_t *gr_fakeline = Z_Calloc(sizeof(seg_t), PU_STATIC, NULL);
	polyvertex_t *pv1 = Z_Calloc(sizeof(polyvertex_t), PU_STATIC, NULL);
	polyvertex_t *pv2 = Z_Calloc(sizeof(polyvertex_t), PU_STATIC, NULL);

	// Sort through all the polyobjects
	for (i = 0; i < numpolys; ++i)
	{
		// Render the polyobject's lines
		for (j = 0; j < po_ptrs[i]->segCount; ++j)
		{
			// Copy the info of a polyobject's seg, then convert it to OpenGL floating point
			M_Memcpy(gr_fakeline, po_ptrs[i]->segs[j], sizeof(seg_t));

			// Now convert the line to float and add it to be rendered
			pv1->x = FIXED_TO_FLOAT(gr_fakeline->v1->x);
			pv1->y = FIXED_TO_FLOAT(gr_fakeline->v1->y);
			pv2->x = FIXED_TO_FLOAT(gr_fakeline->v2->x);
			pv2->y = FIXED_TO_FLOAT(gr_fakeline->v2->y);

			gr_fakeline->pv1 = pv1;
			gr_fakeline->pv2 = pv2;

			HWR_AddLine(gr_fakeline);
		}
	}

	// Free temporary data no longer needed
	Z_Free(pv2);
	Z_Free(pv1);
	Z_Free(gr_fakeline);
}

#ifdef POLYOBJECTS_PLANES
void HWR_RenderPolyObjectPlane(polyobj_t *polysector, boolean isceiling, fixed_t fixedheight, FBITFIELD blendmode, UINT8 lightlevel, lumpnum_t lumpnum, sector_t *FOFsector, UINT8 alpha, extracolormap_t *planecolormap)
{
	float           height; //constant y for all points on the convex flat polygon
	FOutVector      *v3d;
	INT32             i;
	float           flatxref,flatyref;
	float fflatsize;
	INT32 flatflag;
	size_t len;
	float scrollx = 0.0f, scrolly = 0.0f;
	angle_t angle = 0;
	FSurfaceInfo    Surf;
	fixed_t tempxsow, tempytow;
	size_t nrPlaneVerts;

	static FOutVector *planeVerts = NULL;
	static UINT16 numAllocedPlaneVerts = 0;

	nrPlaneVerts = polysector->numVertices;

	height = FIXED_TO_FLOAT(fixedheight);

	if (nrPlaneVerts < 3)   //not even a triangle ?
		return;

	if (nrPlaneVerts > INT16_MAX) // FIXME: exceeds plVerts size
	{
		CONS_Debug(DBG_RENDER, "polygon size of %s exceeds max value of %d vertices\n", sizeu1(nrPlaneVerts), UINT16_MAX);
		return;
	}

	// Allocate plane-vertex buffer if we need to
	if (!planeVerts || nrPlaneVerts > numAllocedPlaneVerts)
	{
		numAllocedPlaneVerts = (UINT16)nrPlaneVerts;
		Z_Free(planeVerts);
		Z_Malloc(numAllocedPlaneVerts * sizeof (FOutVector), PU_LEVEL, &planeVerts);
	}

	len = W_LumpLength(lumpnum);

	switch (len)
	{
		case 4194304: // 2048x2048 lump
			fflatsize = 2048.0f;
			flatflag = 2047;
			break;
		case 1048576: // 1024x1024 lump
			fflatsize = 1024.0f;
			flatflag = 1023;
			break;
		case 262144:// 512x512 lump
			fflatsize = 512.0f;
			flatflag = 511;
			break;
		case 65536: // 256x256 lump
			fflatsize = 256.0f;
			flatflag = 255;
			break;
		case 16384: // 128x128 lump
			fflatsize = 128.0f;
			flatflag = 127;
			break;
		case 1024: // 32x32 lump
			fflatsize = 32.0f;
			flatflag = 31;
			break;
		default: // 64x64 lump
			fflatsize = 64.0f;
			flatflag = 63;
			break;
	}

	// reference point for flat texture coord for each vertex around the polygon
	flatxref = (float)(((fixed_t)FIXED_TO_FLOAT(polysector->origVerts[0].x) & (~flatflag)) / fflatsize);
	flatyref = (float)(((fixed_t)FIXED_TO_FLOAT(polysector->origVerts[0].y) & (~flatflag)) / fflatsize);

	// transform
	v3d = planeVerts;

	if (FOFsector != NULL)
	{
		if (!isceiling) // it's a floor
		{
			scrollx = FIXED_TO_FLOAT(FOFsector->floor_xoffs)/fflatsize;
			scrolly = FIXED_TO_FLOAT(FOFsector->floor_yoffs)/fflatsize;
			angle = FOFsector->floorpic_angle>>ANGLETOFINESHIFT;
		}
		else // it's a ceiling
		{
			scrollx = FIXED_TO_FLOAT(FOFsector->ceiling_xoffs)/fflatsize;
			scrolly = FIXED_TO_FLOAT(FOFsector->ceiling_yoffs)/fflatsize;
			angle = FOFsector->ceilingpic_angle>>ANGLETOFINESHIFT;
		}
	}
	else if (gr_frontsector)
	{
		if (!isceiling) // it's a floor
		{
			scrollx = FIXED_TO_FLOAT(gr_frontsector->floor_xoffs)/fflatsize;
			scrolly = FIXED_TO_FLOAT(gr_frontsector->floor_yoffs)/fflatsize;
			angle = gr_frontsector->floorpic_angle>>ANGLETOFINESHIFT;
		}
		else // it's a ceiling
		{
			scrollx = FIXED_TO_FLOAT(gr_frontsector->ceiling_xoffs)/fflatsize;
			scrolly = FIXED_TO_FLOAT(gr_frontsector->ceiling_yoffs)/fflatsize;
			angle = gr_frontsector->ceilingpic_angle>>ANGLETOFINESHIFT;
		}
	}

	if (angle) // Only needs to be done if there's an altered angle
	{
		// This needs to be done so that it scrolls in a different direction after rotation like software
		tempxsow = FLOAT_TO_FIXED(scrollx);
		tempytow = FLOAT_TO_FIXED(scrolly);
		scrollx = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
		scrolly = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINESINE(angle)) + FixedMul(tempytow, FINECOSINE(angle))));

		// This needs to be done so everything aligns after rotation
		// It would be done so that rotation is done, THEN the translation, but I couldn't get it to rotate AND scroll like software does
		tempxsow = FLOAT_TO_FIXED(flatxref);
		tempytow = FLOAT_TO_FIXED(flatyref);
		flatxref = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
		flatyref = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINESINE(angle)) + FixedMul(tempytow, FINECOSINE(angle))));
	}

	for (i = 0; i < (INT32)nrPlaneVerts; i++,v3d++)
	{
		// Hurdler: add scrolling texture on floor/ceiling
		v3d->s = (float)((FIXED_TO_FLOAT(polysector->origVerts[i].x) / fflatsize) - flatxref + scrollx); // Go from the polysector's original vertex locations
		v3d->t = (float)(flatyref - (FIXED_TO_FLOAT(polysector->origVerts[i].y) / fflatsize) + scrolly); // Means the flat is offset based on the original vertex locations

		// Need to rotate before translate
		if (angle) // Only needs to be done if there's an altered angle
		{
			tempxsow = FLOAT_TO_FIXED(v3d->s);
			tempytow = FLOAT_TO_FIXED(v3d->t);
			v3d->s = (FIXED_TO_FLOAT(FixedMul(tempxsow, FINECOSINE(angle)) - FixedMul(tempytow, FINESINE(angle))));
			v3d->t = (FIXED_TO_FLOAT(-FixedMul(tempxsow, FINESINE(angle)) - FixedMul(tempytow, FINECOSINE(angle))));
		}

		v3d->x = FIXED_TO_FLOAT(polysector->vertices[i]->x);
		v3d->y = height;
		v3d->z = FIXED_TO_FLOAT(polysector->vertices[i]->y);
	}

	HWR_Lighting(&Surf, lightlevel, planecolormap);

	if (blendmode & PF_Translucent)
	{
		Surf.PolyColor.s.alpha = (UINT8)alpha;
		blendmode |= PF_Modulated|PF_Occlude;
	}
	else
		blendmode |= PF_Masked|PF_Modulated;

	HWD.pfnSetShader(1);	// floor shader
	HWD.pfnDrawPolygon(&Surf, planeVerts, nrPlaneVerts, blendmode);
}

void HWR_AddPolyObjectPlanes(void)
{
	size_t i;
	sector_t *polyobjsector;

	// Polyobject Planes need their own function for drawing because they don't have extrasubsectors by themselves
	// It should be okay because polyobjects should always be convex anyway

	for (i  = 0; i < numpolys; i++)
	{
		polyobjsector = po_ptrs[i]->lines[0]->backsector; // the in-level polyobject sector

		if (!(po_ptrs[i]->flags & POF_RENDERPLANES)) // Only render planes when you should
			continue;

		if (po_ptrs[i]->translucency >= NUMTRANSMAPS)
			continue;

		if (polyobjsector->floorheight <= gr_frontsector->ceilingheight
			&& polyobjsector->floorheight >= gr_frontsector->floorheight
			&& (viewz < polyobjsector->floorheight))
		{
			if (po_ptrs[i]->translucency > 0)
			{
				FSurfaceInfo Surf;
				FBITFIELD blendmode = HWR_TranstableToAlpha(po_ptrs[i]->translucency, &Surf);
				HWR_AddTransparentPolyobjectFloor(levelflats[polyobjsector->floorpic].lumpnum, po_ptrs[i], false, polyobjsector->floorheight,
													polyobjsector->lightlevel, Surf.PolyColor.s.alpha, polyobjsector, blendmode, NULL);
			}
			else
			{
				HWR_GetFlat(levelflats[polyobjsector->floorpic].lumpnum, R_NoEncore(polyobjsector, false));
				HWR_RenderPolyObjectPlane(po_ptrs[i], false, polyobjsector->floorheight, PF_Occlude,
										polyobjsector->lightlevel, levelflats[polyobjsector->floorpic].lumpnum,
										polyobjsector, 255, NULL);
			}
		}

		if (polyobjsector->ceilingheight >= gr_frontsector->floorheight
			&& polyobjsector->ceilingheight <= gr_frontsector->ceilingheight
			&& (viewz > polyobjsector->ceilingheight))
		{
			if (po_ptrs[i]->translucency > 0)
			{
				FSurfaceInfo Surf;
				FBITFIELD blendmode;
				memset(&Surf, 0x00, sizeof(Surf));
				blendmode = HWR_TranstableToAlpha(po_ptrs[i]->translucency, &Surf);
				HWR_AddTransparentPolyobjectFloor(levelflats[polyobjsector->ceilingpic].lumpnum, po_ptrs[i], true, polyobjsector->ceilingheight,
				                                  polyobjsector->lightlevel, Surf.PolyColor.s.alpha, polyobjsector, blendmode, NULL);
			}
			else
			{
				HWR_GetFlat(levelflats[polyobjsector->ceilingpic].lumpnum, R_NoEncore(polyobjsector, true));
				HWR_RenderPolyObjectPlane(po_ptrs[i], true, polyobjsector->ceilingheight, PF_Occlude,
				                          polyobjsector->lightlevel, levelflats[polyobjsector->floorpic].lumpnum,
				                          polyobjsector, 255, NULL);
			}
		}
	}
}
#endif
#endif

// -----------------+
// HWR_Subsector    : Determine floor/ceiling planes.
//                  : Add sprites of things in sector.
//                  : Draw one or more line segments.
// -----------------+
void HWR_Subsector(size_t num)
{
	INT16 count;
	seg_t *line;
	subsector_t *sub;
	static sector_t tempsec; //SoM: 4/7/2000
	INT32 floorlightlevel;
	INT32 ceilinglightlevel;
	INT32 locFloorHeight, locCeilingHeight;
	INT32 cullFloorHeight, cullCeilingHeight;
	INT32 light = 0;
	extracolormap_t *floorcolormap;
	extracolormap_t *ceilingcolormap;
	ffloor_t *rover;

#ifdef PARANOIA //no risk while developing, enough debugging nights!
	if (num >= addsubsector)
		I_Error("HWR_Subsector: ss %s with numss = %s, addss = %s\n",
			sizeu1(num), sizeu2(numsubsectors), sizeu3(addsubsector));
#endif

	HWR_PROFCOUNT(GXCOUNT_SUBS);

	if (num < numsubsectors)
	{
		// subsector
		sub = &subsectors[num];
		// sector
		gr_frontsector = sub->sector;
		// how many linedefs
		count = sub->numlines;
		// first line seg
		line = &segs[sub->firstline];
	}
	else
	{
		// there are no segs but only planes
		sub = &subsectors[0];
		gr_frontsector = sub->sector;
		count = 0;
		line = NULL;
	}

	//SoM: 4/7/2000: Test to make Boom water work in Hardware mode.
#ifdef _WII
	// (what R_FakeFlat does for a sector it does not stand in for, without
	// the call: for every subsector in sight and every two-sided line)
	if (WIINEW(2) && gr_frontsector->midmap == -1 && gr_frontsector->heightsec == -1)
	{
		floorlightlevel = gr_frontsector->floorlightsec == -1 ? gr_frontsector->lightlevel : sectors[gr_frontsector->floorlightsec].lightlevel;
		ceilinglightlevel = gr_frontsector->ceilinglightsec == -1 ? gr_frontsector->lightlevel : sectors[gr_frontsector->ceilinglightsec].lightlevel;
		gr_frontsector->extra_colormap = NULL;
	}
	else
#endif
	gr_frontsector = R_FakeFlat(gr_frontsector, &tempsec, &floorlightlevel,
								&ceilinglightlevel, false);
	//FIXME: Use floorlightlevel and ceilinglightlevel insted of lightlevel.

	floorcolormap = ceilingcolormap = gr_frontsector->extra_colormap;

// ----- for special tricks with HW renderer -----
	if (gr_frontsector->pseudoSector)
	{
		cullFloorHeight = locFloorHeight = gr_frontsector->virtualFloorheight;
		cullCeilingHeight = locCeilingHeight = gr_frontsector->virtualCeilingheight;
	}
	else if (gr_frontsector->virtualFloor)
	{
		///@TODO Is this whole virtualFloor mess even useful? I don't think it even triggers ever.
		cullFloorHeight = locFloorHeight = gr_frontsector->virtualFloorheight;
		if (gr_frontsector->virtualCeiling)
			cullCeilingHeight = locCeilingHeight = gr_frontsector->virtualCeilingheight;
		else
			cullCeilingHeight = locCeilingHeight = gr_frontsector->ceilingheight;
	}
	else if (gr_frontsector->virtualCeiling)
	{
		cullCeilingHeight = locCeilingHeight = gr_frontsector->virtualCeilingheight;
		cullFloorHeight   = locFloorHeight   = gr_frontsector->floorheight;
	}
	else
	{
		cullFloorHeight   = locFloorHeight   = gr_frontsector->floorheight;
		cullCeilingHeight = locCeilingHeight = gr_frontsector->ceilingheight;

#ifdef ESLOPE
		if (gr_frontsector->f_slope)
		{
			cullFloorHeight = P_GetZAt(gr_frontsector->f_slope, viewx, viewy);
			locFloorHeight = P_GetZAt(gr_frontsector->f_slope, gr_frontsector->soundorg.x, gr_frontsector->soundorg.y);
		}

		if (gr_frontsector->c_slope)
		{
			cullCeilingHeight = P_GetZAt(gr_frontsector->c_slope, viewx, viewy);
			locCeilingHeight = P_GetZAt(gr_frontsector->c_slope, gr_frontsector->soundorg.x, gr_frontsector->soundorg.y);
		}
#endif
	}
// ----- end special tricks -----

	if (gr_frontsector->ffloors)
	{
		boolean anyMoved = gr_frontsector->moved;

		if (anyMoved == false)
		{
			for (rover = gr_frontsector->ffloors; rover; rover = rover->next)
			{
				sector_t *controlSec = &sectors[rover->secnum];

				if (controlSec->moved == true)
				{
					anyMoved = true;
					break;
				}
			}
		}

#ifdef _WII
		// The control sectors' "moved" is never taken back, so the list was
		// made again for every subsector of the sector, in every frame, one
		// after the other while nothing of the game could change: the same
		// list each time. Once a view now (not for a sector seen through
		// R_FakeFlat's copy, which other sectors share).
		if (anyMoved == true && gr_frontsector == sub->sector && sub->sector->wiiprepview == hwr_prepview)
			anyMoved = false;
		// Nor in the next views, as long as nothing it is made from has
		// changed since it was made (wiigeo, HWR_WiiSectorSigMake): it would come out the
		// same. It was made again in every view for every sector with 3D
		// floors in sight (4% of Ancient Tomb's drawing in the native bench).
		if (WIINEW(3) && anyMoved == true && gr_frontsector == sub->sector && sub->sector->lightlist && sub->sector->wiilistcount)
		{
			if (sub->sector->wiisigview != hwr_prepview)
				HWR_WiiSectorSigMake(sub->sector);
			if (sub->sector->wiigeo[0] == sub->sector->wiiprepsig[0] && sub->sector->wiigeo[1] == sub->sector->wiiprepsig[1])
			{
				sub->sector->wiiprepview = hwr_prepview;
				sub->sector->moved = false;
				anyMoved = false;
			}
		}
#endif
		if (anyMoved == true)
		{
			gr_frontsector->numlights = sub->sector->numlights = 0;
			R_Prep3DFloors(gr_frontsector);
			sub->sector->lightlist = gr_frontsector->lightlist;
			sub->sector->numlights = gr_frontsector->numlights;
#ifdef _WII
			sub->sector->maxlights = gr_frontsector->maxlights;
			sub->sector->wiiprepview = (gr_frontsector == sub->sector) ? hwr_prepview : 0;
			sub->sector->wiisigview = gr_frontsector->wiisigview = 0; // (a new light list, HWR_WiiSectorSig)
			sub->sector->wiilistcount++;
			if (gr_frontsector == sub->sector)
			{
				HWR_WiiSectorSigMake(sub->sector); // (its wiigeo, with the new list)
				sub->sector->wiiprepsig[0] = sub->sector->wiigeo[0];
				sub->sector->wiiprepsig[1] = sub->sector->wiigeo[1];
			}
			else
				sub->sector->wiiprepsig[0] = sub->sector->wiiprepsig[1] = 0; // (made from R_FakeFlat's copy)
#endif
			sub->sector->moved = gr_frontsector->moved = false;
		}

		light = R_GetPlaneLight(gr_frontsector, locFloorHeight, false);
		if (gr_frontsector->floorlightsec == -1)
			floorlightlevel = *gr_frontsector->lightlist[light].lightlevel;
		floorcolormap = gr_frontsector->lightlist[light].extra_colormap;

		light = R_GetPlaneLight(gr_frontsector, locCeilingHeight, false);
		if (gr_frontsector->ceilinglightsec == -1)
			ceilinglightlevel = *gr_frontsector->lightlist[light].lightlevel;
		ceilingcolormap = gr_frontsector->lightlist[light].extra_colormap;
	}

	sub->sector->extra_colormap = gr_frontsector->extra_colormap;

#ifdef _WII
	if (hwr_occon)
	{
		// Are this sector's floor and ceiling drawn, all of them and solid,
		// for HWR_WiiOccCover? (not the stand-ins of the special tricks above)
		const boolean plain = !gr_frontsector->pseudoSector && !gr_frontsector->virtualFloor && !gr_frontsector->virtualCeiling;
		hwr_occfdrawn = plain && cullFloorHeight < viewz && gr_frontsector->floorpic != skyflatnum
			&& HWR_WiiFlatOpaque(levelflats[gr_frontsector->floorpic].lumpnum);
		hwr_occcdrawn = plain && cullCeilingHeight > viewz && gr_frontsector->ceilingpic != skyflatnum
			&& HWR_WiiFlatOpaque(levelflats[gr_frontsector->ceilingpic].lumpnum);
		HWR_WiiOccSectorBounds(gr_frontsector, &hwr_occfmax, &hwr_occcmin);
	}
#define OCCPLANEHIDDEN(height, slope) (hwr_occon && HWR_WiiOccPlaneHidden(&extrasubsectors[num], (height), (slope)))
#else
#define OCCPLANEHIDDEN(height, slope) false
#endif

	// render floor ?
	// yeah, easy backface cull! :)
	if (cullFloorHeight < viewz)
	{
		if (gr_frontsector->floorpic != skyflatnum)
		{
			if (sub->validcount != validcount
				&& !OCCPLANEHIDDEN(locFloorHeight == cullFloorHeight ? locFloorHeight : gr_frontsector->floorheight, gr_frontsector->f_slope))
			{
				HWR_GetFlat(levelflats[gr_frontsector->floorpic].lumpnum, R_NoEncore(gr_frontsector, false));
				HWR_RenderPlane(&extrasubsectors[num], false,
					// Hack to make things continue to work around slopes.
					locFloorHeight == cullFloorHeight ? locFloorHeight : gr_frontsector->floorheight,
					// We now return you to your regularly scheduled rendering.
					PF_Occlude, floorlightlevel, levelflats[gr_frontsector->floorpic].lumpnum, NULL, 255, floorcolormap);
			}
		}
	}

	if (cullCeilingHeight > viewz)
	{
		if (gr_frontsector->ceilingpic != skyflatnum)
		{
			if (sub->validcount != validcount
				&& !OCCPLANEHIDDEN(locCeilingHeight == cullCeilingHeight ? locCeilingHeight : gr_frontsector->ceilingheight, gr_frontsector->c_slope))
			{
				HWR_GetFlat(levelflats[gr_frontsector->ceilingpic].lumpnum, R_NoEncore(gr_frontsector, true));
				HWR_RenderPlane(&extrasubsectors[num], true,
					// Hack to make things continue to work around slopes.
					locCeilingHeight == cullCeilingHeight ? locCeilingHeight : gr_frontsector->ceilingheight,
					// We now return you to your regularly scheduled rendering.
					PF_Occlude, ceilinglightlevel, levelflats[gr_frontsector->ceilingpic].lumpnum,NULL, 255, ceilingcolormap);
			}
		}
	}

	if (gr_frontsector->ffloors)
	{
		/// \todo fix light, xoffs, yoffs, extracolormap ?
		for (rover = gr_frontsector->ffloors;
			rover; rover = rover->next)
		{
			fixed_t cullHeight, centerHeight;

            // bottom plane
#ifdef ESLOPE
			if (*rover->b_slope)
			{
				cullHeight = P_GetZAt(*rover->b_slope, viewx, viewy);
				centerHeight = P_GetZAt(*rover->b_slope, gr_frontsector->soundorg.x, gr_frontsector->soundorg.y);
			}
			else
#endif
		    cullHeight = centerHeight = *rover->bottomheight;

			if (!(rover->flags & FF_EXISTS) || !(rover->flags & FF_RENDERPLANES))
				continue;
			if (sub->validcount == validcount)
				continue;

			if (centerHeight <= locCeilingHeight &&
			    centerHeight >= locFloorHeight &&
			    ((viewz < cullHeight && !(rover->flags & FF_INVERTPLANES)) ||
			     (viewz > cullHeight && (rover->flags & FF_BOTHPLANES || rover->flags & FF_INVERTPLANES)))
				&& !OCCPLANEHIDDEN(*rover->bottomheight, *rover->b_slope))
			{
				if (rover->flags & FF_FOG)
				{
					UINT8 alpha;

					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);

					alpha = HWR_FogBlockAlpha(*gr_frontsector->lightlist[light].lightlevel, rover->master->frontsector->extra_colormap);

					HWR_AddTransparentFloor(0,
					                       &extrasubsectors[num],
										   false,
					                       *rover->bottomheight,
					                       *gr_frontsector->lightlist[light].lightlevel,
					                       alpha, rover->master->frontsector, PF_Fog|PF_NoTexture,
										   true, rover->master->frontsector->extra_colormap);
				}
				else if (rover->flags & FF_TRANSLUCENT && rover->alpha < 256) // SoM: Flags are more efficient
				{
					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);
					HWR_AddTransparentFloor(levelflats[*rover->bottompic].lumpnum,
					                       &extrasubsectors[num],
										   false,
					                       *rover->bottomheight,
					                       *gr_frontsector->lightlist[light].lightlevel,
					                       rover->alpha-1 > 255 ? 255 : rover->alpha-1, rover->master->frontsector, (rover->flags & FF_RIPPLE ? PF_Ripple : 0)|PF_Translucent,
					                       false, gr_frontsector->lightlist[light].extra_colormap);
				}
				else
				{
					HWR_GetFlat(levelflats[*rover->bottompic].lumpnum, R_NoEncore(gr_frontsector, false));
					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);
					HWR_RenderPlane(&extrasubsectors[num], false, *rover->bottomheight, (rover->flags & FF_RIPPLE ? PF_Ripple : 0)|PF_Occlude, *gr_frontsector->lightlist[light].lightlevel, levelflats[*rover->bottompic].lumpnum,
					                rover->master->frontsector, 255, gr_frontsector->lightlist[light].extra_colormap);
				}
			}

			// top plane
#ifdef ESLOPE
			if (*rover->t_slope)
			{
				cullHeight = P_GetZAt(*rover->t_slope, viewx, viewy);
				centerHeight = P_GetZAt(*rover->t_slope, gr_frontsector->soundorg.x, gr_frontsector->soundorg.y);
			}
			else
#endif
		    cullHeight = centerHeight = *rover->topheight;

			if (centerHeight >= locFloorHeight &&
			    centerHeight <= locCeilingHeight &&
			    ((viewz > cullHeight && !(rover->flags & FF_INVERTPLANES)) ||
			     (viewz < cullHeight && (rover->flags & FF_BOTHPLANES || rover->flags & FF_INVERTPLANES)))
				&& !OCCPLANEHIDDEN(*rover->topheight, *rover->t_slope))
			{
				if (rover->flags & FF_FOG)
				{
					UINT8 alpha;

					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);

					alpha = HWR_FogBlockAlpha(*gr_frontsector->lightlist[light].lightlevel, rover->master->frontsector->extra_colormap);

					HWR_AddTransparentFloor(0,
					                       &extrasubsectors[num],
										   true,
					                       *rover->topheight,
					                       *gr_frontsector->lightlist[light].lightlevel,
					                       alpha, rover->master->frontsector, PF_Fog|PF_NoTexture,
										   true, rover->master->frontsector->extra_colormap);
				}
				else if (rover->flags & FF_TRANSLUCENT && rover->alpha < 256)
				{
					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);
					HWR_AddTransparentFloor(levelflats[*rover->toppic].lumpnum,
					                        &extrasubsectors[num],
											true,
					                        *rover->topheight,
					                        *gr_frontsector->lightlist[light].lightlevel,
					                        rover->alpha-1 > 255 ? 255 : rover->alpha-1, rover->master->frontsector, (rover->flags & FF_RIPPLE ? PF_Ripple : 0)|PF_Translucent,
					                        false, gr_frontsector->lightlist[light].extra_colormap);
				}
				else
				{
					HWR_GetFlat(levelflats[*rover->toppic].lumpnum, R_NoEncore(gr_frontsector, true));
					light = R_GetPlaneLight(gr_frontsector, centerHeight, viewz < cullHeight ? true : false);
					HWR_RenderPlane(&extrasubsectors[num], true, *rover->topheight, (rover->flags & FF_RIPPLE ? PF_Ripple : 0)|PF_Occlude, *gr_frontsector->lightlist[light].lightlevel, levelflats[*rover->toppic].lumpnum,
					                  rover->master->frontsector, 255, gr_frontsector->lightlist[light].extra_colormap);
				}
			}
		}
	}

#ifdef POLYOBJECTS
	// Draw all the polyobjects in this subsector
	if (sub->polyList)
	{
		polyobj_t *po = sub->polyList;

		numpolys = 0;

		// Count all the polyobjects, reset the list, and recount them
		while (po)
		{
			++numpolys;
			po = (polyobj_t *)(po->link.next);
		}

		// Sort polyobjects
		R_SortPolyObjects(sub);

		// Draw polyobject lines.
		HWR_AddPolyObjectSegs();

#ifdef POLYOBJECTS_PLANES
		if (sub->validcount != validcount) // This validcount situation seems to let us know that the floors have already been drawn.
		{
			// Draw polyobject planes
			HWR_AddPolyObjectPlanes();
		}
#endif
	}
#endif

// Hurder ici se passe les choses INT32�essantes!
// on vient de tracer le sol et le plafond
// on trace �pr�ent d'abord les sprites et ensuite les murs
// hurdler: faux: on ajoute seulement les sprites, le murs sont trac� d'abord
	if (line)
	{
		// draw sprites first, coz they are clipped to the solidsegs of
		// subsectors more 'in front'
		HWR_AddSprites(gr_frontsector);

		//Hurdler: at this point validcount must be the same, but is not because
		//         gr_frontsector doesn't point anymore to sub->sector due to
		//         the call gr_frontsector = R_FakeFlat(...)
		//         if it's not done, the sprite is drawn more than once,
		//         what looks really bad with translucency or dynamic light,
		//         without talking about the overdraw of course.
		sub->sector->validcount = validcount;/// \todo fix that in a better way

#ifdef _WII
		if (segendsready && segends)
		{
			const segends_t *e = &segends[line - segs];

			for (; count--; line++, e++)
				if (!HWR_WiiSegEndsPoly(e)) // (a polyobject's, segends)
					HWR_WiiAddLine(line, e);
		}
		else
#endif
		while (count--)
		{
#ifdef POLYOBJECTS
				if (!line->polyseg) // ignore segs that belong to polyobjects
#endif
				HWR_AddLine(line);
				line++;
		}
	}

	sub->validcount = validcount;
}

//
// Renders all subsectors below a given node,
//  traversing subtree recursively.
// Just call with BSP root.

void HWR_RenderBSPNode(INT32 bspnum)
{
	node_t *bsp = &nodes[bspnum];

	// Decide which side the view point is on
	INT32 side;

	// Found a subsector?
	if (bspnum & NF_SUBSECTOR)
	{
		if (bspnum != -1)
			HWR_Subsector(bspnum&(~NF_SUBSECTOR));
		return;
	}

	HWR_PROFCOUNT(GXCOUNT_NODES);

	// Decide which side the view point is on.
	side = R_PointOnSide(viewx, viewy, bsp);

	// Recursively divide front space.
	HWR_RenderBSPNode(bsp->children[side]);

	// Possibly divide back space.
	if (HWR_CheckBBox(bsp->bbox[side^1]))
		HWR_RenderBSPNode(bsp->children[side^1]);
}

// ==========================================================================
// gr_things.c
// ==========================================================================

// sprites are drawn after all wall and planes are rendered, so that
// sprite translucency effects apply on the rendered view (instead of the background sky!!)

static UINT32 gr_visspritecount;
static gr_vissprite_t *gr_visspritechunks[MAXVISSPRITES >> VISSPRITECHUNKBITS] = {NULL};

// --------------------------------------------------------------------------
// HWR_ClearSprites
// Called at frame start.
// --------------------------------------------------------------------------
static void HWR_ClearSprites(void)
{
	gr_visspritecount = 0;
}

// --------------------------------------------------------------------------
// HWR_NewVisSprite
// --------------------------------------------------------------------------
static gr_vissprite_t gr_overflowsprite;

static gr_vissprite_t *HWR_GetVisSprite(UINT32 num)
{
		UINT32 chunk = num >> VISSPRITECHUNKBITS;

		// Allocate chunk if necessary
		if (!gr_visspritechunks[chunk])
			Z_Malloc(sizeof(gr_vissprite_t) * VISSPRITESPERCHUNK, PU_LEVEL, &gr_visspritechunks[chunk]);

		return gr_visspritechunks[chunk] + (num & VISSPRITEINDEXMASK);
}

static gr_vissprite_t *HWR_NewVisSprite(void)
{
	if (gr_visspritecount == MAXVISSPRITES)
		return &gr_overflowsprite;

	return HWR_GetVisSprite(gr_visspritecount++);
}

// Finds a floor through which light does not pass.
static fixed_t HWR_OpaqueFloorAtPos(fixed_t x, fixed_t y, fixed_t z, fixed_t height)
{
	const sector_t *sec = R_PointInSubsector(x, y)->sector;
	fixed_t floorz = sec->floorheight;

	if (sec->ffloors)
	{
		ffloor_t *rover;
		fixed_t delta1, delta2;
		const fixed_t thingtop = z + height;

		for (rover = sec->ffloors; rover; rover = rover->next)
		{
			if (!(rover->flags & FF_EXISTS)
			|| !(rover->flags & FF_RENDERPLANES)
			|| rover->flags & FF_TRANSLUCENT
			|| rover->flags & FF_FOG
			|| rover->flags & FF_INVERTPLANES)
				continue;

			delta1 = z - (*rover->bottomheight + ((*rover->topheight - *rover->bottomheight)/2));
			delta2 = thingtop - (*rover->bottomheight + ((*rover->topheight - *rover->bottomheight)/2));
			if (*rover->topheight > floorz && abs(delta1) < abs(delta2))
				floorz = *rover->topheight;
		}
	}

	return floorz;
}

//
// HWR_DoCulling
// Hardware version of R_DoCulling
// (see r_main.c)
static boolean HWR_DoCulling(line_t *cullheight, line_t *viewcullheight, float vz, float bottomh, float toph)
{
	float cullplane;

	if (!cullheight)
		return false;

	cullplane = FIXED_TO_FLOAT(cullheight->frontsector->floorheight);
	if (cullheight->flags & ML_NOCLIMB) // Group culling
	{
		if (!viewcullheight)
			return false;

		// Make sure this is part of the same group
		if (viewcullheight->frontsector == cullheight->frontsector)
		{
			// OK, we can cull
			if (vz > cullplane && toph < cullplane) // Cull if below plane
				return true;

			if (bottomh > cullplane && vz <= cullplane) // Cull if above plane
				return true;
		}
	}
	else // Quick culling
	{
		if (vz > cullplane && toph < cullplane) // Cull if below plane
			return true;

		if (bottomh > cullplane && vz <= cullplane) // Cull if above plane
			return true;
	}

	return false;
}

static void HWR_DrawSpriteShadow(gr_vissprite_t *spr, GLPatch_t *gpatch, float this_scale)
{
	FOutVector swallVerts[4];
	FSurfaceInfo sSurf;
	fixed_t floorheight, mobjfloor;
	float offset = 0;

	mobjfloor = HWR_OpaqueFloorAtPos(
		spr->mobj->x, spr->mobj->y,
		spr->mobj->z, spr->mobj->height);
	if (cv_shadowoffs.value)
	{
		angle_t shadowdir;

		// Set direction
		if (splitscreen && stplyr == &players[displayplayers[1]])
			shadowdir = localangle[1] + FixedAngle(cv_cam2_rotate.value);
		else if (splitscreen > 1 && stplyr == &players[displayplayers[2]])
			shadowdir = localangle[2] + FixedAngle(cv_cam3_rotate.value);
		else if (splitscreen > 2 && stplyr == &players[displayplayers[3]])
			shadowdir = localangle[3] + FixedAngle(cv_cam4_rotate.value);
		else
			shadowdir = localangle[0] + FixedAngle(cv_cam_rotate.value);

		// Find floorheight
		floorheight = HWR_OpaqueFloorAtPos(
			spr->mobj->x + P_ReturnThrustX(spr->mobj, shadowdir, spr->mobj->z - mobjfloor),
			spr->mobj->y + P_ReturnThrustY(spr->mobj, shadowdir, spr->mobj->z - mobjfloor),
			spr->mobj->z, spr->mobj->height);

		// The shadow is falling ABOVE it's mobj?
		// Don't draw it, then!
		if (spr->mobj->z < floorheight)
			return;
		else
		{
			fixed_t floorz;
			floorz = HWR_OpaqueFloorAtPos(
				spr->mobj->x + P_ReturnThrustX(spr->mobj, shadowdir, spr->mobj->z - floorheight),
				spr->mobj->y + P_ReturnThrustY(spr->mobj, shadowdir, spr->mobj->z - floorheight),
				spr->mobj->z, spr->mobj->height);
			// The shadow would be falling on a wall? Don't draw it, then.
			// Would draw midair otherwise.
			if (floorz < floorheight)
				return;
		}

		floorheight = FixedInt(spr->mobj->z - floorheight);

		offset = floorheight;
	}
	else
		floorheight = FixedInt(spr->mobj->z - mobjfloor);

	// create the sprite billboard
	//
	//  3--2
	//  | /|
	//  |/ |
	//  0--1

	// x1/x2 were already scaled in HWR_ProjectSprite
	// First match the normal sprite
	swallVerts[0].x = swallVerts[3].x = spr->x1;
	swallVerts[2].x = swallVerts[1].x = spr->x2;
	swallVerts[0].z = swallVerts[3].z = spr->z1;
	swallVerts[2].z = swallVerts[1].z = spr->z2;

	if (spr->mobj && fabsf(this_scale - 1.0f) > 1.0E-36f)
	{
		// Always a pixel above the floor, perfectly flat.
		swallVerts[0].y = swallVerts[1].y = swallVerts[2].y = swallVerts[3].y = spr->ty - SHORT(gpatch->topoffset) * this_scale - (floorheight+3);

		// Now transform the TOP vertices along the floor in the direction of the camera
		swallVerts[3].x = spr->x1 + ((SHORT(gpatch->height) * this_scale) + offset) * gr_viewcos;
		swallVerts[2].x = spr->x2 + ((SHORT(gpatch->height) * this_scale) + offset) * gr_viewcos;
		swallVerts[3].z = spr->z1 + ((SHORT(gpatch->height) * this_scale) + offset) * gr_viewsin;
		swallVerts[2].z = spr->z2 + ((SHORT(gpatch->height) * this_scale) + offset) * gr_viewsin;
	}
	else
	{
		// Always a pixel above the floor, perfectly flat.
		swallVerts[0].y = swallVerts[1].y = swallVerts[2].y = swallVerts[3].y = spr->ty - SHORT(gpatch->topoffset) - (floorheight+3);

		// Now transform the TOP vertices along the floor in the direction of the camera
		swallVerts[3].x = spr->x1 + (SHORT(gpatch->height) + offset) * gr_viewcos;
		swallVerts[2].x = spr->x2 + (SHORT(gpatch->height) + offset) * gr_viewcos;
		swallVerts[3].z = spr->z1 + (SHORT(gpatch->height) + offset) * gr_viewsin;
		swallVerts[2].z = spr->z2 + (SHORT(gpatch->height) + offset) * gr_viewsin;
	}

	// We also need to move the bottom ones away when shadowoffs is on
	if (cv_shadowoffs.value)
	{
		swallVerts[0].x = spr->x1 + offset * gr_viewcos;
		swallVerts[1].x = spr->x2 + offset * gr_viewcos;
		swallVerts[0].z = spr->z1 + offset * gr_viewsin;
		swallVerts[1].z = spr->z2 + offset * gr_viewsin;
	}

	if (spr->flip)
	{
		swallVerts[0].s = swallVerts[3].s = gpatch->max_s;
		swallVerts[2].s = swallVerts[1].s = 0;
	}
	else
	{
		swallVerts[0].s = swallVerts[3].s = 0;
		swallVerts[2].s = swallVerts[1].s = gpatch->max_s;
	}

	// flip the texture coords (look familiar?)
	if (spr->vflip)
	{
		swallVerts[3].t = swallVerts[2].t = gpatch->max_t;
		swallVerts[0].t = swallVerts[1].t = 0;
	}
	else
	{
		swallVerts[3].t = swallVerts[2].t = 0;
		swallVerts[0].t = swallVerts[1].t = gpatch->max_t;
	}

	sSurf.PolyColor.s.red = 0x00;
	sSurf.PolyColor.s.blue = 0x00;
	sSurf.PolyColor.s.green = 0x00;

	// shadow is always half as translucent as the sprite itself
	if (!cv_translucency.value) // use default translucency (main sprite won't have any translucency)
		sSurf.PolyColor.s.alpha = 0x80; // default
	else if (spr->mobj->flags2 & MF2_SHADOW)
		sSurf.PolyColor.s.alpha = 0x20;
	else if (spr->mobj->frame & FF_TRANSMASK)
	{
		HWR_TranstableToAlpha((spr->mobj->frame & FF_TRANSMASK)>>FF_TRANSSHIFT, &sSurf);
		sSurf.PolyColor.s.alpha /= 2; //cut alpha in half!
	}
	else
		sSurf.PolyColor.s.alpha = 0x80; // default

	if (sSurf.PolyColor.s.alpha > floorheight/4)
	{
		sSurf.PolyColor.s.alpha = (UINT8)(sSurf.PolyColor.s.alpha - floorheight/4);
		HWD.pfnSetShader(1);	// floor shader
		HWD.pfnDrawPolygon(&sSurf, swallVerts, 4, PF_Translucent|PF_Modulated);
	}
}

// This is expecting a pointer to an array containing 4 wallVerts for a sprite
static void HWR_RotateSpritePolyToAim(gr_vissprite_t *spr, FOutVector *wallVerts)
{
	if (cv_grspritebillboarding.value && spr && spr->mobj && !(spr->mobj->frame & FF_PAPERSPRITE) && wallVerts)
	{
		// uncapped/interpolation
		interpmobjstate_t interp = {0};
		float basey, lowy;

#ifdef _WII
		// (the projection worked out the same height a moment ago)
		interp.z = spr->interpz;
		if (spr->precip)
			basey = FIXED_TO_FLOAT(interp.z); // (weather is never flipped: it has no eflags)
		else
#else
		// do interpolation
		if (R_UsingFrameInterpolation() && !paused)
		{
			if (spr->precip)
			{
				R_InterpolatePrecipMobjState((precipmobj_t *)spr->mobj, rendertimefrac, &interp);
			}
			else
			{
				R_InterpolateMobjState(spr->mobj, rendertimefrac, &interp);
			}
		}
		else
		{
			if (spr->precip)
			{
				R_InterpolatePrecipMobjState((precipmobj_t *)spr->mobj, FRACUNIT, &interp);
			}
			else
			{
				R_InterpolateMobjState(spr->mobj, FRACUNIT, &interp);
			}
		}
#endif

		if (P_MobjFlip(spr->mobj) == -1)
		{
			basey = FIXED_TO_FLOAT(interp.z + spr->mobj->height);
		}
		else
		{
			basey = FIXED_TO_FLOAT(interp.z);
		}
		lowy = wallVerts[0].y;

		// Rotate sprites to fully billboard with the camera
		// X, Y, AND Z need to be manipulated for the polys to rotate around the
		// origin, because of how the origin setting works I believe that should
		// be mobj->z or mobj->z + mobj->height
		wallVerts[2].y = wallVerts[3].y = (spr->ty - basey) * gr_viewludsin + basey;
		wallVerts[0].y = wallVerts[1].y = (lowy - basey) * gr_viewludsin + basey;
		// translate back to be around 0 before translating back
		wallVerts[3].x += ((spr->ty - basey) * gr_viewludcos) * gr_viewcos;
		wallVerts[2].x += ((spr->ty - basey) * gr_viewludcos) * gr_viewcos;

		wallVerts[0].x += ((lowy - basey) * gr_viewludcos) * gr_viewcos;
		wallVerts[1].x += ((lowy - basey) * gr_viewludcos) * gr_viewcos;

		wallVerts[3].z += ((spr->ty - basey) * gr_viewludcos) * gr_viewsin;
		wallVerts[2].z += ((spr->ty - basey) * gr_viewludcos) * gr_viewsin;

		wallVerts[0].z += ((lowy - basey) * gr_viewludcos) * gr_viewsin;
		wallVerts[1].z += ((lowy - basey) * gr_viewludcos) * gr_viewsin;
	}
}

static void HWR_SplitSprite(gr_vissprite_t *spr)
{
	float this_scale = 1.0f;
	FOutVector wallVerts[4];
	FOutVector baseWallVerts[4]; // This is what the verts should end up as
	GLPatch_t *gpatch;
	FSurfaceInfo Surf;
	const boolean hires = (spr->mobj && spr->mobj->skin && ((skin_t *)spr->mobj->skin)->flags & SF_HIRES);
	extracolormap_t *colormap;
	FUINT lightlevel;
	FBITFIELD blend = 0;
	UINT8 alpha;

	INT32 i;
	float realtop, realbot, top, bot;
	float towtop, towbot, towmult;
	float bheight;
	float realheight, heightmult;
	const sector_t *sector = spr->mobj->subsector->sector;
	const lightlist_t *list = sector->lightlist;
#ifdef ESLOPE
	float endrealtop, endrealbot, endtop, endbot;
	float endbheight;
	float endrealheight;
	fixed_t temp;
	fixed_t v1x, v1y, v2x, v2y;
#endif

	this_scale = FIXED_TO_FLOAT(spr->mobj->scale);

	if (hires)
		this_scale = this_scale * FIXED_TO_FLOAT(((skin_t *)spr->mobj->skin)->highresscale);

	gpatch = W_CachePatchNum(spr->patchlumpnum, PU_CACHE);

	// cache the patch in the graphics card memory
	//12/12/99: Hurdler: same comment as above (for md2)
	//Hurdler: 25/04/2000: now support colormap in hardware mode
	HWR_GetMappedPatch(gpatch, spr->colormap);

	// Draw shadow BEFORE sprite
	if (cv_shadow.value // Shadows enabled
		&& (spr->mobj->flags & (MF_SCENERY|MF_SPAWNCEILING|MF_NOGRAVITY)) != (MF_SCENERY|MF_SPAWNCEILING|MF_NOGRAVITY) // Ceiling scenery have no shadow.
		&& !(spr->mobj->flags2 & MF2_DEBRIS) // Debris have no corona or shadow.
		&& (spr->mobj->z >= spr->mobj->floorz)) // Without this, your shadow shows on the floor, even after you die and fall through the ground.
	{
		////////////////////
		// SHADOW SPRITE! //
		////////////////////
		HWR_DrawSpriteShadow(spr, gpatch, this_scale);
	}

	baseWallVerts[0].x = baseWallVerts[3].x = spr->x1;
	baseWallVerts[2].x = baseWallVerts[1].x = spr->x2;
	baseWallVerts[0].z = baseWallVerts[3].z = spr->z1;
	baseWallVerts[1].z = baseWallVerts[2].z = spr->z2;

	baseWallVerts[2].y = baseWallVerts[3].y = spr->ty;
	if (spr->mobj && fabsf(this_scale - 1.0f) > 1.0E-36f)
		baseWallVerts[0].y = baseWallVerts[1].y = spr->ty - SHORT(gpatch->height) * this_scale;
	else
		baseWallVerts[0].y = baseWallVerts[1].y = spr->ty - SHORT(gpatch->height);

	v1x = FLOAT_TO_FIXED(spr->x1);
	v1y = FLOAT_TO_FIXED(spr->z1);
	v2x = FLOAT_TO_FIXED(spr->x2);
	v2y = FLOAT_TO_FIXED(spr->z2);

	if (spr->flip)
	{
		baseWallVerts[0].s = baseWallVerts[3].s = gpatch->max_s;
		baseWallVerts[2].s = baseWallVerts[1].s = 0;
	}
	else
	{
		baseWallVerts[0].s = baseWallVerts[3].s = 0;
		baseWallVerts[2].s = baseWallVerts[1].s = gpatch->max_s;
	}

	// flip the texture coords (look familiar?)
	if (spr->vflip)
	{
		baseWallVerts[3].t = baseWallVerts[2].t = gpatch->max_t;
		baseWallVerts[0].t = baseWallVerts[1].t = 0;
	}
	else
	{
		baseWallVerts[3].t = baseWallVerts[2].t = 0;
		baseWallVerts[0].t = baseWallVerts[1].t = gpatch->max_t;
	}

	// Let dispoffset work first since this adjust each vertex
	HWR_RotateSpritePolyToAim(spr, baseWallVerts);

	// push it toward the camera to mitigate floor-clipping sprites
	{
		float sprdist = sqrtf((spr->x1 - gr_viewx)*(spr->x1 - gr_viewx) + (spr->z1 - gr_viewy)*(spr->z1 - gr_viewy) + (spr->ty - gr_viewz)*(spr->ty - gr_viewz));
		float distfact = ((2.0f*spr->dispoffset) + 20.0f) / sprdist;
		for (i = 0; i < 4; i++)
		{
			baseWallVerts[i].x += (gr_viewx - baseWallVerts[i].x)*distfact;
			baseWallVerts[i].z += (gr_viewy - baseWallVerts[i].z)*distfact;
			baseWallVerts[i].y += (gr_viewz - baseWallVerts[i].y)*distfact;
		}
	}

	realtop = top = baseWallVerts[3].y;
	realbot = bot = baseWallVerts[0].y;
	towtop = baseWallVerts[3].t;
	towbot = baseWallVerts[0].t;
	towmult = (towbot - towtop) / (top - bot);

#ifdef ESLOPE
	endrealtop = endtop = baseWallVerts[2].y;
	endrealbot = endbot = baseWallVerts[1].y;
#endif

	// copy the contents of baseWallVerts into the drawn wallVerts array
	// baseWallVerts is used to know the final shape to easily get the vertex
	// co-ordinates
	memcpy(wallVerts, baseWallVerts, sizeof(baseWallVerts));

	if (!cv_translucency.value) // translucency disabled
	{
		Surf.PolyColor.s.alpha = 0xFF;
		blend = PF_Translucent|PF_Occlude;
	}
	else if (spr->mobj->flags2 & MF2_SHADOW)
	{
		Surf.PolyColor.s.alpha = 0x40;
		blend = PF_Translucent;
	}
	else if (spr->mobj->frame & FF_TRANSMASK)
		blend = HWR_TranstableToAlpha((spr->mobj->frame & FF_TRANSMASK)>>FF_TRANSSHIFT, &Surf);
	else
	{
		// BP: i agree that is little better in environement but it don't
		//     work properly under glide nor with fogcolor to ffffff :(
		// Hurdler: PF_Environement would be cool, but we need to fix
		//          the issue with the fog before
		Surf.PolyColor.s.alpha = 0xFF;
		blend = PF_Translucent|PF_Occlude;
	}

	alpha = Surf.PolyColor.s.alpha;

	// Start with the lightlevel and colormap from the top of the sprite
	lightlevel = *list[sector->numlights - 1].lightlevel;
	colormap = list[sector->numlights - 1].extra_colormap;
	i = 0;
	temp = FLOAT_TO_FIXED(realtop);

	if (spr->mobj->frame & FF_FULLBRIGHT)
		lightlevel = 255;

#ifdef ESLOPE
	for (i = 1; i < sector->numlights; i++)
	{
		fixed_t h = sector->lightlist[i].slope ? P_GetZAt(sector->lightlist[i].slope, spr->mobj->x, spr->mobj->y)
					: sector->lightlist[i].height;
		if (h <= temp)
		{
			if (!(spr->mobj->frame & FF_FULLBRIGHT))
				lightlevel = *list[i-1].lightlevel > 255 ? 255 : *list[i-1].lightlevel;
			colormap = list[i-1].extra_colormap;
			break;
		}
	}
#else
	i = R_GetPlaneLight(sector, temp, false);
	if (!(spr->mobj->frame & FF_FULLBRIGHT))
		lightlevel = *list[i].lightlevel > 255 ? 255 : *list[i].lightlevel;
	colormap = list[i].extra_colormap;
#endif

	for (i = 0; i < sector->numlights; i++)
	{
#ifdef ESLOPE
		if (endtop < endrealbot)
#endif
		if (top < realbot)
			return;

		// even if we aren't changing colormap or lightlevel, we still need to continue drawing down the sprite
		if (!(list[i].flags & FF_NOSHADE) && (list[i].flags & FF_CUTSPRITES))
		{
			if (!(spr->mobj->frame & FF_FULLBRIGHT))
				lightlevel = *list[i].lightlevel > 255 ? 255 : *list[i].lightlevel;
			colormap = list[i].extra_colormap;
		}

#ifdef ESLOPE
		if (i + 1 < sector->numlights)
		{
			if (list[i+1].slope)
			{
				temp = P_GetZAt(list[i+1].slope, v1x, v1y);
				bheight = FIXED_TO_FLOAT(temp);
				temp = P_GetZAt(list[i+1].slope, v2x, v2y);
				endbheight = FIXED_TO_FLOAT(temp);
			}
			else
				bheight = endbheight = FIXED_TO_FLOAT(list[i+1].height);
		}
		else
		{
			bheight = realbot;
			endbheight = endrealbot;
		}
#else
		if (i + 1 < sector->numlights)
		{
			bheight = FIXED_TO_FLOAT(list[i+1].height);
		}
		else
		{
			bheight = realbot;
		}
#endif

#ifdef ESLOPE
		if (endbheight >= endtop)
#endif
		if (bheight >= top)
			continue;

		bot = bheight;

		if (bot < realbot)
			bot = realbot;

#ifdef ESLOPE
		endbot = endbheight;

		if (endbot < endrealbot)
			endbot = endrealbot;
#endif

#ifdef ESLOPE
		wallVerts[3].t = towtop + ((realtop - top) * towmult);
		wallVerts[2].t = towtop + ((endrealtop - endtop) * towmult);
		wallVerts[0].t = towtop + ((realtop - bot) * towmult);
		wallVerts[1].t = towtop + ((endrealtop - endbot) * towmult);

		wallVerts[3].y = top;
		wallVerts[2].y = endtop;
		wallVerts[0].y = bot;
		wallVerts[1].y = endbot;

		// The x and y only need to be adjusted in the case that it's not a papersprite
		if (cv_grspritebillboarding.value && spr->mobj && !(spr->mobj->frame & FF_PAPERSPRITE))
		{
			// Get the x and z of the vertices so billboarding draws correctly
			realheight = realbot - realtop;
			endrealheight = endrealbot - endrealtop;
			heightmult = (realtop - top) / realheight;
			wallVerts[3].x = baseWallVerts[3].x + (baseWallVerts[3].x - baseWallVerts[0].x) * heightmult;
			wallVerts[3].z = baseWallVerts[3].z + (baseWallVerts[3].z - baseWallVerts[0].z) * heightmult;

			heightmult = (endrealtop - endtop) / endrealheight;
			wallVerts[2].x = baseWallVerts[2].x + (baseWallVerts[2].x - baseWallVerts[1].x) * heightmult;
			wallVerts[2].z = baseWallVerts[2].z + (baseWallVerts[2].z - baseWallVerts[1].z) * heightmult;

			heightmult = (realtop - bot) / realheight;
			wallVerts[0].x = baseWallVerts[3].x + (baseWallVerts[3].x - baseWallVerts[0].x) * heightmult;
			wallVerts[0].z = baseWallVerts[3].z + (baseWallVerts[3].z - baseWallVerts[0].z) * heightmult;

			heightmult = (endrealtop - endbot) / endrealheight;
			wallVerts[1].x = baseWallVerts[2].x + (baseWallVerts[2].x - baseWallVerts[1].x) * heightmult;
			wallVerts[1].z = baseWallVerts[2].z + (baseWallVerts[2].z - baseWallVerts[1].z) * heightmult;
		}
#else
		wallVerts[3].t = wallVerts[2].t = towtop + ((realtop - top) * towmult);
		wallVerts[0].t = wallVerts[1].t = towtop + ((realtop - bot) * towmult);

		wallVerts[2].y = wallVerts[3].y = top;
		wallVerts[0].y = wallVerts[1].y = bot;

		// The x and y only need to be adjusted in the case that it's not a papersprite
		if (cv_grspritebillboarding.value && spr->mobj && !(spr->mobj->frame & FF_PAPERSPRITE))
		{
			// Get the x and z of the vertices so billboarding draws correctly
			realheight = realbot - realtop;
			heightmult = (realtop - top) / realheight;
			wallVerts[3].x = baseWallVerts[3].x + (baseWallVerts[3].x - baseWallVerts[0].x) * heightmult;
			wallVerts[3].z = baseWallVerts[3].z + (baseWallVerts[3].z - baseWallVerts[0].z) * heightmult;
			wallVerts[2].x = baseWallVerts[2].x + (baseWallVerts[2].x - baseWallVerts[1].x) * heightmult;
			wallVerts[2].z = baseWallVerts[2].z + (baseWallVerts[2].z - baseWallVerts[1].z) * heightmult;

			heightmult = (realtop - bot) / realheight;
			wallVerts[0].x = baseWallVerts[3].x + (baseWallVerts[3].x - baseWallVerts[0].x) * heightmult;
			wallVerts[0].z = baseWallVerts[3].z + (baseWallVerts[3].z - baseWallVerts[0].z) * heightmult;
			wallVerts[1].x = baseWallVerts[2].x + (baseWallVerts[2].x - baseWallVerts[1].x) * heightmult;
			wallVerts[1].z = baseWallVerts[2].z + (baseWallVerts[2].z - baseWallVerts[1].z) * heightmult;
		}
#endif

		HWR_Lighting(&Surf, lightlevel, colormap);

		Surf.PolyColor.s.alpha = alpha;

		HWD.pfnSetShader(3);	// sprite shader
		HWD.pfnDrawPolygon(&Surf, wallVerts, 4, blend|PF_Modulated);

		top = bot;
#ifdef ESLOPE
		endtop = endbot;
#endif
	}

	bot = realbot;
#ifdef ESLOPE
	endbot = endrealbot;
	if (endtop <= endrealbot)
#endif
	if (top <= realbot)
		return;

	// If we're ever down here, somehow the above loop hasn't draw all the light levels of sprite
#ifdef ESLOPE
	wallVerts[3].t = towtop + ((realtop - top) * towmult);
	wallVerts[2].t = towtop + ((endrealtop - endtop) * towmult);
	wallVerts[0].t = towtop + ((realtop - bot) * towmult);
	wallVerts[1].t = towtop + ((endrealtop - endbot) * towmult);

	wallVerts[3].y = top;
	wallVerts[2].y = endtop;
	wallVerts[0].y = bot;
	wallVerts[1].y = endbot;
#else
	wallVerts[3].t = wallVerts[2].t = towtop + ((realtop - top) * towmult);
	wallVerts[0].t = wallVerts[1].t = towtop + ((realtop - bot) * towmult);

	wallVerts[2].y = wallVerts[3].y = top;
	wallVerts[0].y = wallVerts[1].y = bot;
#endif

	HWR_Lighting(&Surf, lightlevel, colormap);

	Surf.PolyColor.s.alpha = alpha;

	HWD.pfnSetShader(3);	// sprite shader
	HWD.pfnDrawPolygon(&Surf, wallVerts, 4, blend|PF_Modulated);
}

// -----------------+
// HWR_DrawSprite   : Draw flat sprites
//                  : (monsters, bonuses, weapons, lights, ...)
// Returns          :
// -----------------+
static void HWR_DrawSprite(gr_vissprite_t *spr)
{
	float this_scale = 1.0f;
	FOutVector wallVerts[4];
	GLPatch_t *gpatch; // sprite patch converted to hardware
	FSurfaceInfo Surf;
	const boolean hires = (spr->mobj && spr->mobj->skin && ((skin_t *)spr->mobj->skin)->flags & SF_HIRES);
	if (spr->mobj)
		this_scale = FIXED_TO_FLOAT(spr->mobj->scale);
	if (hires)
		this_scale = this_scale * FIXED_TO_FLOAT(((skin_t *)spr->mobj->skin)->highresscale);

	if (!spr->mobj)
		return;

	if (!spr->mobj->subsector)
		return;

	if (spr->mobj->subsector->sector->numlights)
	{
		HWR_SplitSprite(spr);
		return;
	}

	// cache sprite graphics
	//12/12/99: Hurdler:
	//          OK, I don't change anything for MD2 support because I want to be
	//          sure to do it the right way. So actually, we keep normal sprite
	//          in memory and we add the md2 model if it exists for that sprite

	gpatch = W_CachePatchNum(spr->patchlumpnum, PU_CACHE);

	// create the sprite billboard
	//
	//  3--2
	//  | /|
	//  |/ |
	//  0--1

	// these were already scaled in HWR_ProjectSprite
	wallVerts[0].x = wallVerts[3].x = spr->x1;
	wallVerts[2].x = wallVerts[1].x = spr->x2;
	wallVerts[2].y = wallVerts[3].y = spr->ty;
	if (spr->mobj && fabsf(this_scale - 1.0f) > 1.0E-36f)
		wallVerts[0].y = wallVerts[1].y = spr->ty - SHORT(gpatch->height) * this_scale;
	else
		wallVerts[0].y = wallVerts[1].y = spr->ty - SHORT(gpatch->height);

	// make a wall polygon (with 2 triangles), using the floor/ceiling heights,
	// and the 2d map coords of start/end vertices
	wallVerts[0].z = wallVerts[3].z = spr->z1;
	wallVerts[1].z = wallVerts[2].z = spr->z2;

	if (spr->flip)
	{
		wallVerts[0].s = wallVerts[3].s = gpatch->max_s;
		wallVerts[2].s = wallVerts[1].s = 0;
	}else{
		wallVerts[0].s = wallVerts[3].s = 0;
		wallVerts[2].s = wallVerts[1].s = gpatch->max_s;
	}

	// flip the texture coords (look familiar?)
	if (spr->vflip)
	{
		wallVerts[3].t = wallVerts[2].t = gpatch->max_t;
		wallVerts[0].t = wallVerts[1].t = 0;
	}else{
		wallVerts[3].t = wallVerts[2].t = 0;
		wallVerts[0].t = wallVerts[1].t = gpatch->max_t;
	}

	// cache the patch in the graphics card memory
	//12/12/99: Hurdler: same comment as above (for md2)
	//Hurdler: 25/04/2000: now support colormap in hardware mode
	HWR_GetMappedPatch(gpatch, spr->colormap);

	// Draw shadow BEFORE sprite
	if (cv_shadow.value // Shadows enabled
		&& (spr->mobj->flags & (MF_SCENERY|MF_SPAWNCEILING|MF_NOGRAVITY)) != (MF_SCENERY|MF_SPAWNCEILING|MF_NOGRAVITY) // Ceiling scenery have no shadow.
		&& !(spr->mobj->flags2 & MF2_DEBRIS) // Debris have no corona or shadow.
		&& (spr->mobj->z >= spr->mobj->floorz)) // Without this, your shadow shows on the floor, even after you die and fall through the ground.
	{
		////////////////////
		// SHADOW SPRITE! //
		////////////////////
		HWR_DrawSpriteShadow(spr, gpatch, this_scale);
	}

	// Let dispoffset work first since this adjust each vertex
	// ...nah
	HWR_RotateSpritePolyToAim(spr, wallVerts);

	// push it toward the camera to mitigate floor-clipping sprites
	{
		float sprdist = sqrtf((spr->x1 - gr_viewx)*(spr->x1 - gr_viewx) + (spr->z1 - gr_viewy)*(spr->z1 - gr_viewy) + (spr->ty - gr_viewz)*(spr->ty - gr_viewz));
		float distfact = ((2.0f*spr->dispoffset) + 20.0f) / sprdist;
		size_t i;
		for (i = 0; i < 4; i++)
		{
			wallVerts[i].x += (gr_viewx - wallVerts[i].x)*distfact;
			wallVerts[i].z += (gr_viewy - wallVerts[i].z)*distfact;
			wallVerts[i].y += (gr_viewz - wallVerts[i].y)*distfact;
		}
	}

	// This needs to be AFTER the shadows so that the regular sprites aren't drawn completely black.
	// sprite lighting by modulating the RGB components
	/// \todo coloured

	// colormap test
	{
		sector_t *sector = spr->mobj->subsector->sector;
		UINT8 lightlevel = 255;
		extracolormap_t *colormap = sector->extra_colormap;

		if (!(spr->mobj->frame & FF_FULLBRIGHT))
			lightlevel = sector->lightlevel > 255 ? 255 : sector->lightlevel;

		HWR_Lighting(&Surf, lightlevel, colormap);
	}

	{
		FBITFIELD blend = 0;
		if (!cv_translucency.value) // translucency disabled
		{
			Surf.PolyColor.s.alpha = 0xFF;
			blend = PF_Translucent|PF_Occlude;
		}
		else if (spr->mobj->flags2 & MF2_SHADOW)
		{
			Surf.PolyColor.s.alpha = 0x40;
			blend = PF_Translucent;
		}
		else if (spr->mobj->frame & FF_TRANSMASK)
			blend = HWR_TranstableToAlpha((spr->mobj->frame & FF_TRANSMASK)>>FF_TRANSSHIFT, &Surf);
		else
		{
			// BP: i agree that is little better in environement but it don't
			//     work properly under glide nor with fogcolor to ffffff :(
			// Hurdler: PF_Environement would be cool, but we need to fix
			//          the issue with the fog before
			Surf.PolyColor.s.alpha = 0xFF;
			blend = PF_Translucent|PF_Occlude;
		}

		HWD.pfnSetShader(3);	// sprite shader
		HWD.pfnDrawPolygon(&Surf, wallVerts, 4, blend|PF_Modulated);
	}
}

// Sprite drawer for precipitation
static inline void HWR_DrawPrecipitationSprite(gr_vissprite_t *spr)
{
	FBITFIELD blend = 0;
	FOutVector wallVerts[4];
	GLPatch_t *gpatch; // sprite patch converted to hardware
	FSurfaceInfo Surf;

	if (!spr->mobj)
		return;

	if (!spr->mobj->subsector)
		return;

	// cache sprite graphics
	gpatch = W_CachePatchNum(spr->patchlumpnum, PU_CACHE);

	// create the sprite billboard
	//
	//  3--2
	//  | /|
	//  |/ |
	//  0--1
	wallVerts[0].x = wallVerts[3].x = spr->x1;
	wallVerts[2].x = wallVerts[1].x = spr->x2;
	wallVerts[2].y = wallVerts[3].y = spr->ty;
	wallVerts[0].y = wallVerts[1].y = spr->ty - SHORT(gpatch->height);

	// make a wall polygon (with 2 triangles), using the floor/ceiling heights,
	// and the 2d map coords of start/end vertices
	wallVerts[0].z = wallVerts[3].z = spr->z1;
	wallVerts[1].z = wallVerts[2].z = spr->z2;

	// Let dispoffset work first since this adjust each vertex
	HWR_RotateSpritePolyToAim(spr, wallVerts);

	wallVerts[0].s = wallVerts[3].s = 0;
	wallVerts[2].s = wallVerts[1].s = gpatch->max_s;

	wallVerts[3].t = wallVerts[2].t = 0;
	wallVerts[0].t = wallVerts[1].t = gpatch->max_t;

	// cache the patch in the graphics card memory
	//12/12/99: Hurdler: same comment as above (for md2)
	//Hurdler: 25/04/2000: now support colormap in hardware mode
	HWR_GetMappedPatch(gpatch, spr->colormap);

	// colormap test
	{
		sector_t *sector = spr->mobj->subsector->sector;
		UINT8 lightlevel = 255;
		extracolormap_t *colormap = sector->extra_colormap;

		if (sector->numlights)
		{
			INT32 light;

			light = R_GetPlaneLight(sector, spr->mobj->z + spr->mobj->height, false); // Always use the light at the top instead of whatever I was doing before

			if (!(spr->mobj->frame & FF_FULLBRIGHT))
				lightlevel = *sector->lightlist[light].lightlevel > 255 ? 255 : *sector->lightlist[light].lightlevel;

			if (sector->lightlist[light].extra_colormap)
				colormap = sector->lightlist[light].extra_colormap;
		}
		else
		{
			if (!(spr->mobj->frame & FF_FULLBRIGHT))
				lightlevel = sector->lightlevel > 255 ? 255 : sector->lightlevel;

			if (sector->extra_colormap)
				colormap = sector->extra_colormap;
		}

		HWR_Lighting(&Surf, lightlevel, colormap);
	}

#ifdef _WII
	// A precipmobj_t has no flags2: in this build the pointer bnext lies
	// where an mobj_t has it (upstream it is read past the end of the
	// drop), so about half the drops, changing as they went from block to
	// block, were drawn at a quarter alpha or not see-through. A drop's own
	// frame says how see-through it is.
	if (spr->mobj->frame & FF_TRANSMASK)
#else
	if (spr->mobj->flags2 & MF2_SHADOW)
	{
		Surf.PolyColor.s.alpha = 0x40;
		blend = PF_Translucent;
	}
	else if (spr->mobj->frame & FF_TRANSMASK)
#endif
		blend = HWR_TranstableToAlpha((spr->mobj->frame & FF_TRANSMASK)>>FF_TRANSSHIFT, &Surf);
	else
	{
		// BP: i agree that is little better in environement but it don't
		//     work properly under glide nor with fogcolor to ffffff :(
		// Hurdler: PF_Environement would be cool, but we need to fix
		//          the issue with the fog before
		Surf.PolyColor.s.alpha = 0xFF;
		blend = PF_Translucent|PF_Occlude;
	}

	HWD.pfnSetShader(3);	// sprite shader
	HWD.pfnDrawPolygon(&Surf, wallVerts, 4, blend|PF_Modulated);
}

// --------------------------------------------------------------------------
// Sort vissprites by distance
// --------------------------------------------------------------------------

gr_vissprite_t* gr_vsprorder[MAXVISSPRITES];

// For more correct transparency the transparent sprites would need to be
// sorted and drawn together with transparent surfaces.
static int CompareVisSprites(const void *p1, const void *p2)
{
	gr_vissprite_t* spr1 = *(gr_vissprite_t*const*)p1;
	gr_vissprite_t* spr2 = *(gr_vissprite_t*const*)p2;
	int idiff;
	float fdiff;
	
	// make transparent sprites last
	// "boolean to int"
	
#ifdef _WII
	// (worked out when they were projected, nothing has changed them since)
	int transparency1 = spr1->see_through;
	int transparency2 = spr2->see_through;
#else
	int transparency1 = (spr1->mobj->flags2 & MF2_SHADOW) || (spr1->mobj->frame & FF_TRANSMASK);
	int transparency2 = (spr2->mobj->flags2 & MF2_SHADOW) || (spr2->mobj->frame & FF_TRANSMASK);
#endif
	idiff = transparency1 - transparency2;
	if (idiff != 0) return idiff;

	fdiff = spr2->tz - spr1->tz;// this order seems correct when checking with apitrace. Back to front.
	if (fabsf(fdiff) < 1.0E-36f)
		return spr1->dispoffset - spr2->dispoffset;// smallest dispoffset first if sprites are at (almost) same location.
	else if (fdiff > 0)
		return 1;
	else
		return -1;
}


#ifdef _WII
// Wii sort keys. newlib's qsort calls the comparator through a pointer for every
// comparison, and each one chases pointers into big records. The sorts below copy
// what the comparators read into a flat array and merge-sort that. The merge sort
// is stable, so equal keys keep their order (as glibc's merge sort does in the bench).
typedef struct
{
	INT32 i1;   // sprite: see_through; drawnode: drawcount; plane: ABS(fixedheight - viewz)
	float f1;   // sprite: tz
	INT32 i2;   // sprite: dispoffset
	size_t idx; // sprite: index into gr_vsprorder (HWR_GetVisSprite(idx)); drawnode/plane: index into sortindex
} HWR_WiiSortKey;

enum { WIISORT_SPRITE, WIISORT_DRAWNODE, WIISORT_PLANE };

static HWR_WiiSortKey *wiisort_keys = NULL;
static HWR_WiiSortKey *wiisort_tmp = NULL;
static size_t wiisort_cap = 0;

// Both buffers hold at least n keys (grown, never shrunk). False when out of
// memory: the caller then uses qsort.
static boolean HWR_WiiSortReserve(size_t n)
{
	size_t want;
	HWR_WiiSortKey *nk, *nt;
	if (n <= wiisort_cap)
		return true;
	want = wiisort_cap ? wiisort_cap : 256;
	while (want < n)
		want *= 2;
	nk = realloc(wiisort_keys, want * sizeof(*nk));
	if (!nk)
		return false;
	wiisort_keys = nk;
	nt = realloc(wiisort_tmp, want * sizeof(*nt));
	if (!nt)
		return false;
	wiisort_tmp = nt;
	wiisort_cap = want;
	return true;
}

// Same sign as CompareVisSprites(spr1, spr2) for the sprites a and b were made from.
static inline int HWR_WiiSprKeyCmp(const HWR_WiiSortKey *a, const HWR_WiiSortKey *b)
{
	int idiff = a->i1 - b->i1;
	float fdiff;
	if (idiff != 0)
		return idiff;
	fdiff = b->f1 - a->f1;
	if (fabsf(fdiff) < 1.0E-36f)
		return a->i2 - b->i2;
	else if (fdiff > 0)
		return 1;
	else
		return -1;
}

// Same sign as the comparator of the given kind (a > 0 means a goes after b).
static inline int HWR_WiiKeyCmp(const HWR_WiiSortKey *a, const HWR_WiiSortKey *b, int kind)
{
	if (kind == WIISORT_SPRITE)
		return HWR_WiiSprKeyCmp(a, b);
	if (kind == WIISORT_DRAWNODE)
	{
		// CompareDrawNodes: v2 - v1, and equal drawcounts are an error
		if (a->i1 == b->i1)
			I_Error("diff is zero");
		return (b->i1 > a->i1) ? 1 : -1;
	}
	// CompareDrawNodePlanes: key(b) - key(a), as a sign (no subtraction)
	return (b->i1 > a->i1) ? 1 : ((b->i1 < a->i1) ? -1 : 0);
}

// Stable sort of a[0..n-1] (wiisort_tmp is the scratch buffer, see HWR_WiiSortReserve).
static void HWR_WiiMergeSortKeys(HWR_WiiSortKey *a, size_t n, int kind)
{
	HWR_WiiSortKey *src = a, *dst = wiisort_tmp, *swap;
	size_t i, width;

	// already in order (a stable sort of it changes nothing): most of the
	// runs of planes and many sprite lists are; 3.8% of an 8-kart online
	// race's drawing went to sorting them all the same
	for (i = 1; i < n; i++)
		if (HWR_WiiKeyCmp(&a[i - 1], &a[i], kind) > 0)
			break;
	if (i >= n)
		return;

	// insertion sort in runs of 8: an element only moves left past strictly greater ones
	for (i = 0; i < n; i += 8)
	{
		size_t end = (n - i > 8) ? i + 8 : n;
		size_t k;
		for (k = i + 1; k < end; k++)
		{
			HWR_WiiSortKey x = a[k];
			size_t j = k;
			while (j > i && HWR_WiiKeyCmp(&a[j - 1], &x, kind) > 0)
			{
				a[j] = a[j - 1];
				j--;
			}
			a[j] = x;
		}
	}

	// bottom-up merges; take from the left run when cmp(left, right) <= 0 (stable)
	for (width = 8; width < n; width *= 2)
	{
		size_t lo;
		for (lo = 0; lo < n; lo += 2 * width)
		{
			size_t mid = (n - lo > width) ? lo + width : n;
			size_t hi = (n - lo > 2 * width) ? lo + 2 * width : n;
			size_t l = lo, r = mid, o = lo;
			while (l < mid && r < hi)
			{
				if (HWR_WiiKeyCmp(&src[l], &src[r], kind) <= 0)
					dst[o++] = src[l++];
				else
					dst[o++] = src[r++];
			}
			while (l < mid)
				dst[o++] = src[l++];
			while (r < hi)
				dst[o++] = src[r++];
		}
		swap = src;
		src = dst;
		dst = swap;
	}

	if (src != a)
		memcpy(a, src, n * sizeof(*a));
}

// Same result as qsort(gr_vsprorder, ..., CompareVisSprites). False: use qsort.
static boolean HWR_WiiSortVisSprites(void)
{
	UINT32 i;
	if (!HWR_WiiSortReserve(gr_visspritecount))
		return false;
	for (i = 0; i < gr_visspritecount; i++)
	{
		const gr_vissprite_t *spr = gr_vsprorder[i];
		wiisort_keys[i].i1 = spr->see_through;
		wiisort_keys[i].f1 = spr->tz;
		wiisort_keys[i].i2 = spr->dispoffset;
		wiisort_keys[i].idx = i;
	}
	HWR_WiiMergeSortKeys(wiisort_keys, gr_visspritecount, WIISORT_SPRITE);
	for (i = 0; i < gr_visspritecount; i++)
		gr_vsprorder[i] = HWR_GetVisSprite(wiisort_keys[i].idx);
	return true;
}
#endif

static void HWR_SortVisSprites(void)
{
	UINT32 i;
	for (i = 0; i < gr_visspritecount; i++)
	{
		gr_vsprorder[i] = HWR_GetVisSprite(i);
	}
#ifdef _WII
	if (!(gr_visspritecount > 1 && HWR_WiiSortVisSprites()))
#endif
	qsort(gr_vsprorder, gr_visspritecount, sizeof(gr_vissprite_t*), CompareVisSprites);
}

// A drawnode is something that points to a 3D floor, 3D side, or masked
// middle texture. This is used for sorting with sprites.
typedef struct
{
	FOutVector    wallVerts[4];
	FSurfaceInfo  Surf;
	INT32         texnum;
	FBITFIELD     blend;
	INT32         drawcount;
	boolean fogwall;
	INT32 lightlevel;
	extracolormap_t *wallcolormap; // Doing the lighting in HWR_RenderWall now for correct fog after sorting
} wallinfo_t;

static wallinfo_t *wallinfo = NULL;
static size_t numwalls = 0; // a list of transparent walls to be drawn

typedef struct
{
	extrasubsector_t *xsub;
	boolean isceiling;
	fixed_t fixedheight;
	INT32 lightlevel;
	lumpnum_t lumpnum;
	INT32 alpha;
	sector_t *FOFSector;
	FBITFIELD blend;
	boolean fogplane;
	extracolormap_t *planecolormap;
	INT32 drawcount;
} planeinfo_t;

static size_t numplanes = 0; // a list of transparent floors to be drawn
static planeinfo_t *planeinfo = NULL;

typedef struct
{
	polyobj_t *polysector;
	boolean isceiling;
	fixed_t fixedheight;
	INT32 lightlevel;
	lumpnum_t lumpnum;
	INT32 alpha;
	sector_t *FOFSector;
	FBITFIELD blend;
	extracolormap_t *planecolormap;
	INT32 drawcount;
} polyplaneinfo_t;

static size_t numpolyplanes = 0; // a list of transparent poyobject floors to be drawn
static polyplaneinfo_t *polyplaneinfo = NULL;

typedef struct gr_drawnode_s
{
	planeinfo_t *plane;
	polyplaneinfo_t *polyplane;
	wallinfo_t *wall;
	gr_vissprite_t *sprite;
} gr_drawnode_t;

#define MAX_TRANSPARENTWALL 256
#define MAX_TRANSPARENTFLOOR 512

// This will likely turn into a copy of HWR_Add3DWater and replace it.
void HWR_AddTransparentFloor(lumpnum_t lumpnum, extrasubsector_t *xsub, boolean isceiling, fixed_t fixedheight, INT32 lightlevel, INT32 alpha, sector_t *FOFSector, FBITFIELD blend, boolean fogplane, extracolormap_t *planecolormap)
{
	static size_t allocedplanes = 0;

	// Force realloc if buffer has been freed
	if (!planeinfo)
		allocedplanes = 0;

	if (allocedplanes < numplanes + 1)
	{
		allocedplanes += MAX_TRANSPARENTFLOOR;
		Z_Realloc(planeinfo, allocedplanes * sizeof (*planeinfo), PU_LEVEL, &planeinfo);
	}

	planeinfo[numplanes].isceiling = isceiling;
	planeinfo[numplanes].fixedheight = fixedheight;
	planeinfo[numplanes].lightlevel = lightlevel;
	planeinfo[numplanes].lumpnum = lumpnum;
	planeinfo[numplanes].xsub = xsub;
	planeinfo[numplanes].alpha = alpha;
	planeinfo[numplanes].FOFSector = FOFSector;
	planeinfo[numplanes].blend = blend;
	planeinfo[numplanes].fogplane = fogplane;
	planeinfo[numplanes].planecolormap = planecolormap;
	planeinfo[numplanes].drawcount = drawcount++;

	numplanes++;
}

// Adding this for now until I can create extrasubsector info for polyobjects
// When that happens it'll just be done through HWR_AddTransparentFloor and HWR_RenderPlane
void HWR_AddTransparentPolyobjectFloor(lumpnum_t lumpnum, polyobj_t *polysector, boolean isceiling, fixed_t fixedheight, INT32 lightlevel, INT32 alpha, sector_t *FOFSector, FBITFIELD blend, extracolormap_t *planecolormap)
{
	static size_t allocedpolyplanes = 0;

	// Force realloc if buffer has been freed
	if (!polyplaneinfo)
		allocedpolyplanes = 0;

	if (allocedpolyplanes < numpolyplanes + 1)
	{
		allocedpolyplanes += MAX_TRANSPARENTFLOOR;
		Z_Realloc(polyplaneinfo, allocedpolyplanes * sizeof (*polyplaneinfo), PU_LEVEL, &polyplaneinfo);
	}

	polyplaneinfo[numpolyplanes].isceiling = isceiling;
	polyplaneinfo[numpolyplanes].fixedheight = fixedheight;
	polyplaneinfo[numpolyplanes].lightlevel = lightlevel;
	polyplaneinfo[numpolyplanes].lumpnum = lumpnum;
	polyplaneinfo[numpolyplanes].polysector = polysector;
	polyplaneinfo[numpolyplanes].alpha = alpha;
	polyplaneinfo[numpolyplanes].FOFSector = FOFSector;
	polyplaneinfo[numpolyplanes].blend = blend;
	polyplaneinfo[numpolyplanes].planecolormap = planecolormap;
	polyplaneinfo[numpolyplanes].drawcount = drawcount++;
	numpolyplanes++;
}

// putting sortindex and sortnode here so the comparator function can see them
gr_drawnode_t *sortnode;
size_t *sortindex;

static int CompareDrawNodes(const void *p1, const void *p2)
{
	size_t n1 = *(const size_t*)p1;
	size_t n2 = *(const size_t*)p2;
	INT32 v1 = 0;
	INT32 v2 = 0;
	INT32 diff;
	if (sortnode[n1].plane)
		v1 = sortnode[n1].plane->drawcount;
	else if (sortnode[n1].polyplane)
		v1 = sortnode[n1].polyplane->drawcount;
	else if (sortnode[n1].wall)
		v1 = sortnode[n1].wall->drawcount;
	else I_Error("n1 unknown");

	if (sortnode[n2].plane)
		v2 = sortnode[n2].plane->drawcount;
	else if (sortnode[n2].polyplane)
		v2 = sortnode[n2].polyplane->drawcount;
	else if (sortnode[n2].wall)
		v2 = sortnode[n2].wall->drawcount;
	else I_Error("n2 unknown");

	diff = v2 - v1;
	if (diff == 0) I_Error("diff is zero");
	return diff;
}

static int CompareDrawNodePlanes(const void *p1, const void *p2)
{
	size_t n1 = *(const size_t*)p1;
	size_t n2 = *(const size_t*)p2;
	if (!sortnode[n1].plane) I_Error("Uh.. This isn't a plane! (n1)");
	if (!sortnode[n2].plane) I_Error("Uh.. This isn't a plane! (n2)");
	return ABS(sortnode[n2].plane->fixedheight - viewz) - ABS(sortnode[n1].plane->fixedheight - viewz);
}

#ifdef _WII
// Same result as qsort(sortindex, p, ..., CompareDrawNodes). False: use qsort.
// The draw nodes are the planes, then the polyobject planes, then the walls,
// each list in the order they were added, which is rising drawcount: a few
// rising runs of unique keys. Largest first is then those runs turned round
// and merged, in a single pass each (the keys are unique, so there is only
// one right order). Up to 8 runs; false for more (the merge sort does it).
#define WIIDRAWRUNS 8
static boolean HWR_WiiMergeRisingRuns(size_t p)
{
	size_t start[WIIDRAWRUNS + 1], nruns = 0, k, r;
	HWR_WiiSortKey *src = wiisort_keys, *dst = wiisort_tmp;

	start[nruns++] = 0;
	for (k = 1; k < p; k++)
		if (src[k - 1].i1 > src[k].i1)
		{
			if (nruns == WIIDRAWRUNS)
				return false;
			start[nruns++] = k;
		}
	start[nruns] = p;

	// each run turned round: falling
	for (r = 0; r < nruns; r++)
	{
		size_t lo = start[r], hi = start[r + 1];
		while (hi - lo > 1)
		{
			const HWR_WiiSortKey t = src[lo];
			src[lo] = src[hi - 1];
			src[hi - 1] = t;
			lo++;
			hi--;
		}
	}

	// merged two by two, larger key first
	while (nruns > 1)
	{
		size_t newstart[WIIDRAWRUNS + 1], nnew = 0;
		HWR_WiiSortKey *swap;
		for (r = 0; r < nruns; r += 2)
		{
			size_t l = start[r], mid = start[r + 1], hi = (r + 1 < nruns) ? start[r + 2] : start[r + 1];
			size_t rr = mid, o = l;
			newstart[nnew++] = l;
			if (r + 1 >= nruns)
				mid = hi; // (a run left over: copied as it is)
			while (l < mid && rr < hi)
				dst[o++] = (src[l].i1 > src[rr].i1) ? src[l++] : src[rr++];
			while (l < mid)
				dst[o++] = src[l++];
			while (rr < hi)
				dst[o++] = src[rr++];
		}
		newstart[nnew] = p;
		for (r = 0; r <= nnew; r++)
			start[r] = newstart[r];
		nruns = nnew;
		swap = src;
		src = dst;
		dst = swap;
	}
	if (src != wiisort_keys)
		memcpy(wiisort_keys, src, p * sizeof (*src));
	return true;
}

static boolean HWR_WiiSortDrawNodes(size_t p)
{
	size_t k;
	boolean inorder = true;
	if (!HWR_WiiSortReserve(p))
		return false;
	for (k = 0; k < p; k++)
	{
		const gr_drawnode_t *nd = &sortnode[sortindex[k]];
		if (nd->plane)
			wiisort_keys[k].i1 = nd->plane->drawcount;
		else if (nd->polyplane)
			wiisort_keys[k].i1 = nd->polyplane->drawcount;
		else if (nd->wall)
			wiisort_keys[k].i1 = nd->wall->drawcount;
		else
			I_Error("n1 unknown");
		wiisort_keys[k].idx = sortindex[k];
	}
	// already in order (strictly larger drawcount first): nothing to do
	for (k = 0; k + 1 < p; k++)
	{
		if (wiisort_keys[k].i1 == wiisort_keys[k + 1].i1)
			I_Error("diff is zero");
		if (wiisort_keys[k].i1 < wiisort_keys[k + 1].i1)
			inorder = false;
	}
	if (!inorder)
	{
		if (!HWR_WiiMergeRisingRuns(p))
			HWR_WiiMergeSortKeys(wiisort_keys, p, WIISORT_DRAWNODE);
		for (k = 0; k < p; k++)
			sortindex[k] = wiisort_keys[k].idx;
	}
	return true;
}

// Same result as qsort(sortindex + start, cnt, ..., CompareDrawNodePlanes), for a run of planes.
// False: use qsort.
static boolean HWR_WiiSortPlaneRun(size_t *run, size_t cnt)
{
	size_t k;
	if (!HWR_WiiSortReserve(cnt))
		return false;
	for (k = 0; k < cnt; k++)
	{
		const size_t nidx = run[k];
		if (!sortnode[nidx].plane)
			I_Error("Uh.. This isn't a plane! (n1)");
		wiisort_keys[k].i1 = ABS(sortnode[nidx].plane->fixedheight - viewz);
		wiisort_keys[k].idx = nidx;
	}
	HWR_WiiMergeSortKeys(wiisort_keys, cnt, WIISORT_PLANE);
	for (k = 0; k < cnt; k++)
		run[k] = wiisort_keys[k].idx;
	return true;
}
#endif

// HWR_RenderDrawNodes
// Creates, sorts and renders a list of drawnodes for the current frame.
void HWR_RenderDrawNodes(void)
{
	UINT32 i = 0, p = 0;
	size_t run_start = 0;

#ifdef _WII
	// The list was allocated and cleared every frame at the size of the
	// planes', walls' and polyobject planes' own records (a wall's is over a
	// hundred bytes) when a node is four pointers: kept from frame to frame
	// now, and only the nodes used are cleared.
	static gr_drawnode_t *keptnodes = NULL;
	static size_t *keptindex = NULL;
	static size_t keptmax = 0;
	const size_t total = numplanes + numpolyplanes + numwalls;

	if (total > keptmax)
	{
		size_t more = keptmax ? keptmax : 256;
		while (more < total)
			more *= 2;
		free(keptnodes);
		free(keptindex);
		keptnodes = malloc(more * sizeof (*keptnodes));
		keptindex = malloc(more * sizeof (*keptindex));
		if (!keptnodes || !keptindex)
			I_Error("HWR_RenderDrawNodes: out of memory");
		keptmax = more;
	}
	sortnode = keptnodes;
	sortindex = keptindex;
	memset(sortnode, 0, total * sizeof (*sortnode));
#else
	// Dump EVERYTHING into a huge drawnode list. Then we'll sort it!
	// Could this be optimized into _AddTransparentWall/_AddTransparentPlane?
	// Hell yes! But sort algorithm must be modified to use a linked list.
	sortnode = Z_Calloc((sizeof(planeinfo_t)*numplanes)
									+ (sizeof(polyplaneinfo_t)*numpolyplanes)
									+ (sizeof(wallinfo_t)*numwalls)
									,PU_STATIC, NULL);
	// todo:
	// However, in reality we shouldn't be re-copying and shifting all this information
	// that is already lying around. This should all be in some sort of linked list or lists.
	sortindex = Z_Calloc(sizeof(size_t) * (numplanes + numpolyplanes + numwalls), PU_STATIC, NULL);
#endif

	for (i = 0; i < numplanes; i++, p++)
	{
		sortnode[p].plane = &planeinfo[i];
		sortindex[p] = p;
	}

	for (i = 0; i < numpolyplanes; i++, p++)
	{
		sortnode[p].polyplane = &polyplaneinfo[i];
		sortindex[p] = p;
	}

	for (i = 0; i < numwalls; i++, p++)
	{
		sortnode[p].wall = &wallinfo[i];
		sortindex[p] = p;
	}

	// p is the number of stuff to sort

	// Add the 3D floors, thicksides, and masked textures...
	// Instead of going through drawsegs, we need to iterate
	// through the lists of masked textures and
	// translucent ffloors being drawn.

	// im not sure if this sort on the next line is needed.
	// it sorts the list based on the value of the 'drawcount' member of the drawnodes.
	// im thinking the list might already be in that order, but i havent bothered to check yet.
	// anyway doing this sort does not hurt and does not take much time.
	// the while loop after this sort is important however!
#ifdef _WII
	if (!(p > 1 && HWR_WiiSortDrawNodes(p)))
#endif
	qsort(sortindex, p, sizeof(size_t), CompareDrawNodes);

	// try solving floor order here. for each consecutive run of floors in the list, sort that run.
	while (run_start < p-1)// p-1 because a 1 plane run at the end of the list does not count
	{
		// locate run start
		if (sortnode[sortindex[run_start]].plane)
		{
			// found it, now look for run end
			size_t run_end;// (inclusive)
			for (i = run_start+1; i < p; i++)// size_t and UINT32 being used mixed here... shouldnt break anything though..
			{
				if (!sortnode[sortindex[i]].plane) break;
			}
			run_end = i-1;
			if (run_end > run_start)// if there are multiple consecutive planes, not just one
			{
				// consecutive run of planes found, now sort it
				// not sure how long these runs can be in reality...
#ifdef _WII
				if (!HWR_WiiSortPlaneRun(sortindex + run_start, run_end - run_start + 1))
#endif
				qsort(sortindex + run_start, run_end - run_start + 1, sizeof(size_t), CompareDrawNodePlanes);
			}
			run_start = run_end + 1;// continue looking for runs coming right after this one
		}
		else
		{
			// this wasnt the run start, try next one
			run_start++;
		}
	}

	// Okay! Let's draw it all! Woo!
	HWD.pfnSetTransform(&atransform);
	HWD.pfnSetShader(0);

	for (i = 0; i < p; i++)
	{
		if (sortnode[sortindex[i]].plane)
		{
			// We aren't traversing the BSP tree, so make gr_frontsector null to avoid crashes.
			gr_frontsector = NULL;

			if (!(sortnode[sortindex[i]].plane->blend & PF_NoTexture))
				HWR_GetFlat(sortnode[sortindex[i]].plane->lumpnum, R_NoEncore(sortnode[sortindex[i]].plane->FOFSector, sortnode[sortindex[i]].plane->isceiling));
			HWR_RenderPlane(sortnode[sortindex[i]].plane->xsub, sortnode[sortindex[i]].plane->isceiling, sortnode[sortindex[i]].plane->fixedheight, sortnode[sortindex[i]].plane->blend, sortnode[sortindex[i]].plane->lightlevel,
				sortnode[sortindex[i]].plane->lumpnum, sortnode[sortindex[i]].plane->FOFSector, sortnode[sortindex[i]].plane->alpha, /*sortnode[sortindex[i]].plane->fogplane,*/ sortnode[sortindex[i]].plane->planecolormap);
		}
		else if (sortnode[sortindex[i]].polyplane)
		{
			// We aren't traversing the BSP tree, so make gr_frontsector null to avoid crashes.
			gr_frontsector = NULL;

			if (!(sortnode[sortindex[i]].polyplane->blend & PF_NoTexture))
				HWR_GetFlat(sortnode[sortindex[i]].polyplane->lumpnum, R_NoEncore(sortnode[sortindex[i]].polyplane->FOFSector, sortnode[sortindex[i]].polyplane->isceiling));
			HWR_RenderPolyObjectPlane(sortnode[sortindex[i]].polyplane->polysector, sortnode[sortindex[i]].polyplane->isceiling, sortnode[sortindex[i]].polyplane->fixedheight, sortnode[sortindex[i]].polyplane->blend, sortnode[sortindex[i]].polyplane->lightlevel,
				sortnode[sortindex[i]].polyplane->lumpnum, sortnode[sortindex[i]].polyplane->FOFSector, sortnode[sortindex[i]].polyplane->alpha, sortnode[sortindex[i]].polyplane->planecolormap);
		}
		else if (sortnode[sortindex[i]].wall)
		{
			if (!(sortnode[sortindex[i]].wall->blend & PF_NoTexture))
				HWR_GetTexture(sortnode[sortindex[i]].wall->texnum);
			HWR_RenderWall(sortnode[sortindex[i]].wall->wallVerts, &sortnode[sortindex[i]].wall->Surf, sortnode[sortindex[i]].wall->blend, sortnode[sortindex[i]].wall->fogwall,
				sortnode[sortindex[i]].wall->lightlevel, sortnode[sortindex[i]].wall->wallcolormap);
		}
	}

	numwalls = 0;
	numplanes = 0;
	numpolyplanes = 0;

#ifndef _WII
	// No mem leaks, please.
	Z_Free(sortnode);
	Z_Free(sortindex);
#endif
}

// --------------------------------------------------------------------------
//  Draw all vissprites
// --------------------------------------------------------------------------
void HWR_DrawSprites(void)
{
	UINT32 i;
	for (i = 0; i < gr_visspritecount; i++)
	{
		gr_vissprite_t *spr = gr_vsprorder[i];
		HWR_PROFCOUNT(GXCOUNT_SPRITES);
		if (spr->precip)
			HWR_DrawPrecipitationSprite(spr);
		else
			if (spr->mobj && spr->mobj->skin && spr->mobj->sprite == SPR_PLAY)
			{
				// 8/1/19: Only don't display player models if no default SPR_PLAY is found.
				if (!cv_grmdls.value || ((md2_playermodels[(skin_t*)spr->mobj->skin-skins].notfound || md2_playermodels[(skin_t*)spr->mobj->skin-skins].scale < 0.0f) && ((!cv_grfallbackplayermodel.value) || md2_models[SPR_PLAY].notfound || md2_models[SPR_PLAY].scale < 0.0f)) || spr->mobj->state == &states[S_PLAY_SIGN])
					HWR_DrawSprite(spr);
				else
					HWR_DrawMD2(spr);
			}
			else
			{
				if (!cv_grmdls.value || md2_models[spr->mobj->sprite].notfound || md2_models[spr->mobj->sprite].scale < 0.0f)
					HWR_DrawSprite(spr);
				else
					HWR_DrawMD2(spr);
			}
	}
}

// --------------------------------------------------------------------------
// HWR_AddSprites
// During BSP traversal, this adds sprites by sector.
// --------------------------------------------------------------------------
void HWR_AddSprites(sector_t *sec)
{
	mobj_t *thing;
	precipmobj_t *precipthing;
	fixed_t approx_dist, limit_dist;

	INT32 splitflags;
	boolean split_drawsprite;	// drawing with splitscreen flags

	// BSP is traversed by subsector.
	// A sector might have been split into several
	//  subsectors during BSP building.
	// Thus we check whether its already added.
	if (sec->validcount == validcount)
		return;

	// Well, now it will be done.
	sec->validcount = validcount;

	// Handle all things in sector.
	// If a limit exists, handle things a tiny bit different.
	if ((limit_dist = (fixed_t)(/*(maptol & TOL_NIGHTS) ? cv_drawdist_nights.value : */cv_drawdist.value) << FRACBITS))
	{
		for (thing = sec->thinglist; thing; thing = thing->snext)
		{

			split_drawsprite = false;

			if (thing->sprite == SPR_NULL || thing->flags2 & MF2_DONTDRAW)
				continue;

			splitflags = thing->eflags & (MFE_DRAWONLYFORP1|MFE_DRAWONLYFORP2|MFE_DRAWONLYFORP3|MFE_DRAWONLYFORP4);

			if (splitscreen && splitflags)
			{
				if (thing->eflags & MFE_DRAWONLYFORP1)
					if (viewssnum == 0)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP2)
					if (viewssnum == 1)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP3 && splitscreen > 1)
					if (viewssnum == 2)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP4 && splitscreen > 2)
					if (viewssnum == 3)
						split_drawsprite = true;
			}
			else
				split_drawsprite = true;

			if (!split_drawsprite)
				continue;

			approx_dist = P_AproxDistance(viewx-thing->x, viewy-thing->y);

			if (approx_dist > limit_dist)
				continue;

			HWR_ProjectSprite(thing);
		}
	}
	else
	{
		// Draw everything in sector, no checks
		for (thing = sec->thinglist; thing; thing = thing->snext)
		{

			split_drawsprite = false;

			if (thing->sprite == SPR_NULL || thing->flags2 & MF2_DONTDRAW)
				continue;

			splitflags = thing->eflags & (MFE_DRAWONLYFORP1|MFE_DRAWONLYFORP2|MFE_DRAWONLYFORP3|MFE_DRAWONLYFORP4);

			if (splitscreen && splitflags)
			{
				if (thing->eflags & MFE_DRAWONLYFORP1)
					if (viewssnum == 0)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP2)
					if (viewssnum == 1)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP3 && splitscreen > 1)
					if (viewssnum == 2)
						split_drawsprite = true;

				if (thing->eflags & MFE_DRAWONLYFORP4 && splitscreen > 2)
					if (viewssnum == 3)
						split_drawsprite = true;
			}
			else
				split_drawsprite = true;

			if (!split_drawsprite)
				continue;

			HWR_ProjectSprite(thing);
		}
	}

#ifdef _WII
	// (the weather of the sectors seen is added when the BSP has been
	// walked, see HWR_AddPrecipitationNear)
	(void)precipthing;
#else
	// No to infinite precipitation draw distance.
	if ((limit_dist = (fixed_t)cv_drawdist_precip.value << FRACBITS))
	{
		for (precipthing = sec->preciplist; precipthing; precipthing = precipthing->snext)
		{
			if (precipthing->precipflags & PCF_INVISIBLE)
				continue;

			approx_dist = P_AproxDistance(viewx-precipthing->x, viewy-precipthing->y);

			if (approx_dist > limit_dist)
				continue;

			HWR_ProjectPrecipitationSprite(precipthing);
		}
	}
#endif
}

#ifdef _WII
// Is a drop this far from the view within the weather's draw distance?
// The game's own test is P_AproxDistance(dx, dy) <= limit, and this gives
// that test's answer: the distance it works out (two 64-bit divisions,
// which this processor has no instruction for) is never under the longer
// of the two sides, and never over the longer one, half the shorter one and
// a 256th (it is off by a 2000th at the most). Only what lies between is
// asked.
static boolean HWR_PrecipInReach(fixed_t dx, fixed_t dy, fixed_t limit)
{
	if (dx != INT32_MIN && dy != INT32_MIN && limit > 0)
	{
		UINT32 lng = (UINT32)abs(dx), shrt = (UINT32)abs(dy);

		if (lng < shrt)
		{
			const UINT32 swap = lng;
			lng = shrt;
			shrt = swap;
		}

		if (lng > (UINT32)limit)
			return false;
		if (lng + (shrt >> 1) + (lng >> 8) <= (UINT32)limit)
			return true;
	}
	return P_AproxDistance(dx, dy) <= limit;
}

static void HWR_AddPrecipitationChain(precipmobj_t *precipthing, fixed_t limit_dist)
{
	for (; precipthing; precipthing = precipthing->bnext)
	{
		// the ones HWR_AddSprites would have been given: those of a sector
		// that this view's walk of the BSP came to
		if (precipthing->subsector->sector->validcount != validcount)
			continue;

		if (precipthing->precipflags & PCF_INVISIBLE)
			continue;

		if (!HWR_PrecipInReach(viewx-precipthing->x, viewy-precipthing->y, limit_dist))
			continue;

		HWR_ProjectPrecipitationSprite(precipthing);
	}
}

// The weather of every sector the BSP walk came to (those have this view's
// validcount, see HWR_AddSprites), within the weather's draw distance. The
// same drops HWR_AddSprites used to pick out of each sector's whole list,
// found by the blocks of the map that the distance reaches instead
// (p_maputl.c): a few hundred looked at where it was every drop under the
// sky, in every frame. Call it right after the walk, before anything else
// counts validcount on.
static void HWR_AddPrecipitationNear(void)
{
	const fixed_t limit_dist = (fixed_t)cv_drawdist_precip.value << FRACBITS;
	INT64 xl, xh, yl, yh;
	INT32 bx, by;

	// No to infinite precipitation draw distance.
	if (limit_dist <= 0)
		return;

	xl = ((INT64)viewx - limit_dist - bmaporgx) >> MAPBLOCKSHIFT;
	xh = ((INT64)viewx + limit_dist - bmaporgx) >> MAPBLOCKSHIFT;
	yl = ((INT64)viewy - limit_dist - bmaporgy) >> MAPBLOCKSHIFT;
	yh = ((INT64)viewy + limit_dist - bmaporgy) >> MAPBLOCKSHIFT;

	if (xl < 0)
		xl = 0;
	if (yl < 0)
		yl = 0;
	if (xh > bmapwidth - 1)
		xh = bmapwidth - 1;
	if (yh > bmapheight - 1)
		yh = bmapheight - 1;

	for (by = (INT32)yl; by <= (INT32)yh; by++)
		for (bx = (INT32)xl; bx <= (INT32)xh; bx++)
			HWR_AddPrecipitationChain(P_PrecipInBlock(bx, by), limit_dist);

	HWR_AddPrecipitationChain(P_PrecipOutsideBlocks(), limit_dist);
}
#endif

// --------------------------------------------------------------------------
// HWR_ProjectSprite
//  Generates a vissprite for a thing if it might be visible.
// --------------------------------------------------------------------------
// BP why not use xtoviexangle/viewangletox like in bsp ?....
void HWR_ProjectSprite(mobj_t *thing)
{
	gr_vissprite_t *vis;
	float tr_x, tr_y;
	float tz;
	float x1, x2;
	float z1, z2;
	float rightsin, rightcos;
	float this_scale;
	float gz, gzt;
	spritedef_t *sprdef;
	spriteframe_t *sprframe;
	size_t lumpoff;
	unsigned rot;
	UINT8 flip;
	angle_t ang;
	const boolean papersprite = (thing->frame & FF_PAPERSPRITE);
	INT32 heightsec, phs;

	// uncapped/interpolation
	interpmobjstate_t interp = {0};

	if (!thing)
		return;
#if defined (_WII) && defined (GXPROF)
	if (thing == wallwatchmo)
		wallmoasked = true;
#endif

	if (R_UsingFrameInterpolation() && !paused)
	{
		R_InterpolateMobjState(thing, rendertimefrac, &interp);
	}
	else
	{
		R_InterpolateMobjState(thing, FRACUNIT, &interp);
	}

	this_scale = FIXED_TO_FLOAT(interp.scale);

	// transform the origin point
	tr_x = FIXED_TO_FLOAT(interp.x) - gr_viewx;
	tr_y = FIXED_TO_FLOAT(interp.y) - gr_viewy;

	// rotation around vertical axis
	tz = (tr_x * gr_viewcos) + (tr_y * gr_viewsin);

	// thing is behind view plane?
	if (tz < ZCLIP_PLANE && !papersprite && (!cv_grmdls.value || md2_models[thing->sprite].notfound == true)) //Yellow: Only MD2's dont disappear
		return;

	// The above can stay as it works for cutting sprites that are too close
	tr_x = FIXED_TO_FLOAT(interp.x);
	tr_y = FIXED_TO_FLOAT(interp.y);

	// decide which patch to use for sprite relative to player
#ifdef RANGECHECK
	if ((unsigned)thing->sprite >= numsprites)
		I_Error("HWR_ProjectSprite: invalid sprite number %i ", thing->sprite);
#endif

	rot = thing->frame&FF_FRAMEMASK;

	//Fab : 02-08-98: 'skin' override spritedef currently used for skin
	if (thing->skin && thing->sprite == SPR_PLAY)
		sprdef = &((skin_t *)thing->skin)->spritedef;
	else
		sprdef = &sprites[thing->sprite];

	if (rot >= sprdef->numframes)
	{
		CONS_Alert(CONS_ERROR, M_GetText("HWR_ProjectSprite: invalid sprite frame %s/%s for %s\n"),
			sizeu1(rot), sizeu2(sprdef->numframes), sprnames[thing->sprite]);
		thing->sprite = states[S_UNKNOWN].sprite;
		thing->frame = states[S_UNKNOWN].frame;
		sprdef = &sprites[thing->sprite];
		rot = thing->frame&FF_FRAMEMASK;
		thing->state->sprite = thing->sprite;
		thing->state->frame = thing->frame;
	}

	sprframe = &sprdef->spriteframes[rot];

#ifdef PARANOIA
	if (!sprframe)
		I_Error("sprframes NULL for sprite %d\n", thing->sprite);
#endif

	ang = R_PointToAngle (interp.x, interp.y) - interp.angle;

	if (sprframe->rotate == SRF_SINGLE)
	{
		// use single rotation for all views
		rot = 0;                        //Fab: for vis->patch below
		lumpoff = sprframe->lumpid[0];     //Fab: see note above
		flip = sprframe->flip; // Will only be 0x00 or 0xFF

		if (papersprite && ang < ANGLE_180)
		{
			if (flip)
				flip = 0;
			else
				flip = 255;
		}
	}
	else
	{
		// choose a different rotation based on player view
		if ((ang < ANGLE_180) && (sprframe->rotate & SRF_RIGHT)) // See from right
			rot = 6; // F7 slot
		else if ((ang >= ANGLE_180) && (sprframe->rotate & SRF_LEFT)) // See from left
			rot = 2; // F3 slot
		else // Normal behaviour
			rot = (ang+ANGLE_202h)>>29;

		//Fab: lumpid is the index for spritewidth,spriteoffset... tables
		lumpoff = sprframe->lumpid[rot];
		flip = sprframe->flip & (1<<rot);

		if (papersprite && ang < ANGLE_180)
		{
			if (flip)
				flip = 0;
			else
				flip = 1<<rot;
		}
	}

	if (thing->skin && ((skin_t *)thing->skin)->flags & SF_HIRES)
		this_scale = this_scale * FIXED_TO_FLOAT(((skin_t *)thing->skin)->highresscale);

	if (papersprite)
	{
		rightsin = FIXED_TO_FLOAT(FINESINE(interp.angle >> ANGLETOFINESHIFT));
		rightcos = FIXED_TO_FLOAT(FINECOSINE(interp.angle >> ANGLETOFINESHIFT));
	}
	else
	{
		rightsin = FIXED_TO_FLOAT(FINESINE((viewangle + ANGLE_90)>>ANGLETOFINESHIFT));
		rightcos = FIXED_TO_FLOAT(FINECOSINE((viewangle + ANGLE_90)>>ANGLETOFINESHIFT));
	}

	if (flip)
	{
		x1 = (FIXED_TO_FLOAT(spritecachedinfo[lumpoff].width - spritecachedinfo[lumpoff].offset) * this_scale);
		x2 = (FIXED_TO_FLOAT(spritecachedinfo[lumpoff].offset) * this_scale);
	}
	else
	{
		x1 = (FIXED_TO_FLOAT(spritecachedinfo[lumpoff].offset) * this_scale);
		x2 = (FIXED_TO_FLOAT(spritecachedinfo[lumpoff].width - spritecachedinfo[lumpoff].offset) * this_scale);
	}

#ifdef _WII
	// One that lies wholly to the side of the view is not drawn: the walk
	// adds every thing of every sector it comes to, and those beside the view
	// were sorted, lit, bound and sent all the same for GX to throw away.
	// Outside the angle the walls are clipped to (gr_sprsidetan), with the
	// sprite's width and height as room to spare. Not for paper sprites
	// (they lie along their own angle) or models.
	// (How far in front a corner is once the view is tilted up or down is
	// at most tz, its height from the view, and how far it reaches.)
	if (gr_sprsidecull && !papersprite && !cv_grmdls.value)
	{
		const float side = (tr_x - gr_viewx) * gr_viewsin - (tr_y - gr_viewy) * gr_viewcos;
		const float reach = fabsf(x1) + fabsf(x2) + FIXED_TO_FLOAT(spritecachedinfo[lumpoff].height) * fabsf(this_scale) + 32.0f;
		const float ahead = tz + fabsf(FIXED_TO_FLOAT(interp.z) - gr_viewz) + reach
			+ fabsf(FIXED_TO_FLOAT(spritecachedinfo[lumpoff].topoffset) * this_scale) + FIXED_TO_FLOAT(thing->height);

		if (fabsf(side) - reach > ahead * gr_sprsidetan)
			return;
	}
#endif

	z1 = tr_y + x1 * rightsin;
	z2 = tr_y - x2 * rightsin;
	x1 = tr_x + x1 * rightcos;
	x2 = tr_x - x2 * rightcos;


	if (thing->eflags & MFE_VERTICALFLIP)
	{
		gz = FIXED_TO_FLOAT(interp.z + thing->height) - FIXED_TO_FLOAT(spritecachedinfo[lumpoff].topoffset) * this_scale;
		gzt = gz + FIXED_TO_FLOAT(spritecachedinfo[lumpoff].height) * this_scale;
	}
	else
	{
		gzt = FIXED_TO_FLOAT(interp.z) + FIXED_TO_FLOAT(spritecachedinfo[lumpoff].topoffset) * this_scale;
		gz = gzt - FIXED_TO_FLOAT(spritecachedinfo[lumpoff].height) * this_scale;
	}

	if (thing->subsector->sector->cullheight)
	{
		if (HWR_DoCulling(thing->subsector->sector->cullheight, viewsector->cullheight, gr_viewz, gz, gzt))
			return;
	}

	heightsec = thing->subsector->sector->heightsec;
	if (viewplayer->mo && viewplayer->mo->subsector)
		phs = viewplayer->mo->subsector->sector->heightsec;
	else
		phs = -1;

	if (heightsec != -1 && phs != -1) // only clip things which are in special sectors
	{
		if (gr_viewz < FIXED_TO_FLOAT(sectors[phs].floorheight) ?
		FIXED_TO_FLOAT(interp.z) >= FIXED_TO_FLOAT(sectors[heightsec].floorheight) :
		gzt < FIXED_TO_FLOAT(sectors[heightsec].floorheight))
			return;
		if (gr_viewz > FIXED_TO_FLOAT(sectors[phs].ceilingheight) ?
		gzt < FIXED_TO_FLOAT(sectors[heightsec].ceilingheight) && gr_viewz >= FIXED_TO_FLOAT(sectors[heightsec].ceilingheight) :
		FIXED_TO_FLOAT(interp.z) >= FIXED_TO_FLOAT(sectors[heightsec].ceilingheight))
			return;
	}

	// store information in a vissprite
	vis = HWR_NewVisSprite();
#if defined (_WII) && defined (GXPROF)
	if (thing == wallwatchmo)
		wallmomade = true;
#endif
	vis->x1 = x1;
	vis->x2 = x2;
	vis->z1 = z1;
	vis->z2 = z2;
	vis->tz = tz; // Keep tz for the simple sprite sorting that happens
	vis->dispoffset = thing->info->dispoffset; // Monster Iestyn: 23/11/15: HARDWARE SUPPORT AT LAST
	vis->patchlumpnum = sprframe->lumppat[rot];
	vis->flip = flip;
	vis->mobj = thing;
#ifdef _WII
	vis->see_through = ((thing->flags2 & MF2_SHADOW) || (thing->frame & FF_TRANSMASK));
	vis->interpz = interp.z;
#endif


	//Hurdler: 25/04/2000: now support colormap in hardware mode
	if ((vis->mobj->flags & MF_BOSS) && (vis->mobj->flags2 & MF2_FRET) && (leveltime & 1)) // Bosses "flash"
	{
		if (vis->mobj->type == MT_CYBRAKDEMON)
			vis->colormap = R_GetTranslationColormap(TC_ALLWHITE, 0, GTC_CACHE);
		else if (vis->mobj->type == MT_METALSONIC_BATTLE)
			vis->colormap = R_GetTranslationColormap(TC_METALSONIC, 0, GTC_CACHE);
		else
			vis->colormap = R_GetTranslationColormap(TC_BOSS, 0, GTC_CACHE);
	}
	else if (thing->color)
	{
		// New colormap stuff for skins Tails 06-07-2002
		if (thing->colorized)
			vis->colormap = R_GetTranslationColormap(TC_RAINBOW, thing->color, GTC_CACHE);
		else if (thing->skin && thing->sprite == SPR_PLAY) // This thing is a player!
		{
			size_t skinnum = (skin_t*)thing->skin-skins;
			vis->colormap = R_GetTranslationColormap((INT32)skinnum, thing->color, GTC_CACHE);
		}
		else
			vis->colormap = R_GetTranslationColormap(TC_DEFAULT, thing->color, GTC_CACHE);
	}
	else
	{
		vis->colormap = colormaps;
#ifdef GLENCORE
		if (encoremap && (thing->flags & (MF_SCENERY|MF_NOTHINK)) && !(thing->flags & MF_DONTENCOREMAP))
			vis->colormap += (256*32);
#endif
	}

	// set top/bottom coords
	vis->ty = gzt;

	//CONS_Debug(DBG_RENDER, "------------------\nH: sprite  : %d\nH: frame   : %x\nH: type    : %d\nH: sname   : %s\n\n",
	//            thing->sprite, thing->frame, thing->type, sprnames[thing->sprite]);

	if (thing->eflags & MFE_VERTICALFLIP)
		vis->vflip = true;
	else
		vis->vflip = false;

	vis->precip = false;
}

// Precipitation projector for hardware mode
void HWR_ProjectPrecipitationSprite(precipmobj_t *thing)
{
	gr_vissprite_t *vis;
	float tr_x, tr_y;
	float tz;
	float x1, x2;
	float z1, z2;
	float rightsin, rightcos;
	spritedef_t *sprdef;
	spriteframe_t *sprframe;
	size_t lumpoff;
	unsigned rot = 0;
	UINT8 flip;

	// uncapped/interpolation
	interpmobjstate_t interp = {0};

	if (!thing)
		return;

	// do interpolation
	if (R_UsingFrameInterpolation() && !paused)
	{
		R_InterpolatePrecipMobjState(thing, rendertimefrac, &interp);
	}
	else
	{
		R_InterpolatePrecipMobjState(thing, FRACUNIT, &interp);
	}

	// transform the origin point
	tr_x = FIXED_TO_FLOAT(interp.x) - gr_viewx;
	tr_y = FIXED_TO_FLOAT(interp.y) - gr_viewy;

	// rotation around vertical axis
	tz = (tr_x * gr_viewcos) + (tr_y * gr_viewsin);

	// thing is behind view plane?
	if (tz < ZCLIP_PLANE)
		return;

	tr_x = FIXED_TO_FLOAT(interp.x);
	tr_y = FIXED_TO_FLOAT(interp.y);

	// decide which patch to use for sprite relative to player
	if ((unsigned)thing->sprite >= numsprites)
#ifdef RANGECHECK
		I_Error("HWR_ProjectPrecipitationSprite: invalid sprite number %i ",
		        thing->sprite);
#else
		return;
#endif

	sprdef = &sprites[thing->sprite];

	if ((size_t)(thing->frame&FF_FRAMEMASK) >= sprdef->numframes)
#ifdef RANGECHECK
		I_Error("HWR_ProjectPrecipitationSprite: invalid sprite frame %i : %i for %s",
		        thing->sprite, thing->frame, sprnames[thing->sprite]);
#else
		return;
#endif

	sprframe = &sprdef->spriteframes[ thing->frame & FF_FRAMEMASK];

	// use single rotation for all views
	lumpoff = sprframe->lumpid[0];
	flip = sprframe->flip; // Will only be 0x00 or 0xFF

	rightsin = FIXED_TO_FLOAT(FINESINE((viewangle + ANGLE_90)>>ANGLETOFINESHIFT));
	rightcos = FIXED_TO_FLOAT(FINECOSINE((viewangle + ANGLE_90)>>ANGLETOFINESHIFT));
	if (flip)
	{
		x1 = FIXED_TO_FLOAT(spritecachedinfo[lumpoff].width - spritecachedinfo[lumpoff].offset);
		x2 = FIXED_TO_FLOAT(spritecachedinfo[lumpoff].offset);
	}
	else
	{
		x1 = FIXED_TO_FLOAT(spritecachedinfo[lumpoff].offset);
		x2 = FIXED_TO_FLOAT(spritecachedinfo[lumpoff].width - spritecachedinfo[lumpoff].offset);
	}

	z1 = tr_y + x1 * rightsin;
	z2 = tr_y - x2 * rightsin;
	x1 = tr_x + x1 * rightcos;
	x2 = tr_x - x2 * rightcos;

	// okay, we can't return now... this is a hack, but weather isn't networked, so it should be ok
#ifdef _WII
	if (thing->thunktic != preciptic) // (see p_tick.c)
#else
	if (!(thing->precipflags & PCF_THUNK))
#endif
	{
		if (thing->precipflags & PCF_RAIN)
			P_RainThinker(thing);
		else
			P_SnowThinker(thing);
		thing->precipflags |= PCF_THUNK;
#ifdef _WII
		thing->thunktic = preciptic;
#endif
	}

#ifdef _WII
	// A drop wholly to the side of the view is not drawn (see
	// HWR_ProjectSprite); it has been moved above all the same, the rain
	// falls as it did.
	if (gr_sprsidecull)
	{
		const float side = (FIXED_TO_FLOAT(interp.x) - gr_viewx) * gr_viewsin - (FIXED_TO_FLOAT(interp.y) - gr_viewy) * gr_viewcos;
		const float reach = FIXED_TO_FLOAT(spritecachedinfo[lumpoff].width + spritecachedinfo[lumpoff].height) + 32.0f;
		const float ahead = tz + fabsf(FIXED_TO_FLOAT(interp.z) - gr_viewz) + reach
			+ fabsf(FIXED_TO_FLOAT(spritecachedinfo[lumpoff].topoffset));

		if (fabsf(side) - reach > ahead * gr_sprsidetan)
			return;
	}
#endif

	//
	// store information in a vissprite
	//
	vis = HWR_NewVisSprite();
	vis->x1 = x1;
	vis->x2 = x2;
	vis->z1 = z1;
	vis->z2 = z2;
	vis->tz = tz;
	vis->dispoffset = 0; // Monster Iestyn: 23/11/15: HARDWARE SUPPORT AT LAST
	vis->patchlumpnum = sprframe->lumppat[rot];
	vis->flip = flip;
	vis->mobj = (mobj_t *)thing;
#ifdef _WII
	// (a drop has no flags2: what was read for it as MF2_SHADOW was a bit of
	// the pointer that lies there in a precipmobj_t, see HWR_DrawPrecipitationSprite)
	vis->see_through = (thing->frame & FF_TRANSMASK) != 0;
	vis->interpz = interp.z;
#endif

	vis->colormap = colormaps;

#ifdef GLENCORE
	if (encoremap && !(thing->flags & MF_DONTENCOREMAP))
		vis->colormap += (256*32);
#endif

	// set top/bottom coords
	vis->ty = FIXED_TO_FLOAT(interp.z + spritecachedinfo[lumpoff].topoffset);

	vis->precip = true;
}

static boolean drewsky = false;

void HWR_DrawSkyBackground(float fpov)
{
	FTransform dometransform;

	if (drewsky)
		return;

	memset(&dometransform, 0x00, sizeof(FTransform));

	//04/01/2000: Hurdler: added for T&L
	//                     It should replace all other gr_viewxxx when finished
	if (!atransform.shearing)
		dometransform.anglex = (float)(aimingangle>>ANGLETOFINESHIFT)*(360.0f/(float)FINEANGLES);
	dometransform.angley = (float)((viewangle-ANGLE_270)>>ANGLETOFINESHIFT)*(360.0f/(float)FINEANGLES);

	dometransform.flip = atransform.flip;
	dometransform.mirror = atransform.mirror;
	dometransform.shearing = atransform.shearing;
	dometransform.viewaiming = atransform.viewaiming;

	dometransform.scalex = 1;
	dometransform.scaley = (float)vid.width/vid.height;
	dometransform.scalez = 1;
	dometransform.fovxangle = fpov; // Tails
	dometransform.fovyangle = fpov; // Tails
	dometransform.splitscreen = splitscreen;

	HWR_GetTexture(texturetranslation[skytexture]);
	HWD.pfnSetShader(7);	// sky shader
	HWD.pfnRenderSkyDome(skytexture, textures[skytexture]->width, textures[skytexture]->height, dometransform);
	HWD.pfnSetShader(0);
}


// -----------------+
// HWR_ClearView : clear the viewwindow, with maximum z value
// -----------------+
static inline void HWR_ClearView(void)
{
	HWD.pfnGClipRect((INT32)gr_viewwindowx,
	                 (INT32)gr_viewwindowy,
	                 (INT32)(gr_viewwindowx + gr_viewwidth),
	                 (INT32)(gr_viewwindowy + gr_viewheight),
	                 ZCLIP_PLANE);
	HWD.pfnClearBuffer(false, true, 0);
}


// -----------------+
// HWR_SetViewSize  : set projection and scaling values
// -----------------+
void HWR_SetViewSize(void)
{
	// setup view size
	gr_viewwidth = (float)vid.width;
	gr_viewheight = (float)vid.height;

	if (splitscreen)
		gr_viewheight /= 2;

	if (splitscreen > 1)
		gr_viewwidth /= 2;

	gr_basecenterx = gr_viewwidth / 2;
	gr_basecentery = gr_viewheight / 2;

	gr_baseviewwindowy = 0;
	gr_basewindowcentery = (float)(gr_viewheight / 2);

	gr_baseviewwindowx = 0;
	gr_basewindowcenterx = (float)(gr_viewwidth / 2);

	gr_pspritexscale = ((vid.width*gr_pspriteyscale*BASEVIDHEIGHT)/BASEVIDWIDTH)/vid.height;
	gr_pspriteyscale = ((vid.height*gr_pspritexscale*BASEVIDWIDTH)/BASEVIDHEIGHT)/vid.width;

	HWD.pfnFlushScreenTextures();
}


// ==========================================================================
// Render the current frame.
// ==========================================================================
void HWR_RenderFrame(INT32 viewnumber, player_t *player, boolean skybox)
{
	angle_t a1;
	const float fpov = FIXED_TO_FLOAT(cv_fov.value+player->fovadd);
	postimg_t *postprocessor = &postimgtype[0];
	INT32 i;

	// set window position
	gr_centerx = gr_basecenterx;
	gr_viewwindowx = gr_baseviewwindowx;
	gr_windowcenterx = gr_basewindowcenterx;
	gr_centery = gr_basecentery;
	gr_viewwindowy = gr_baseviewwindowy;
	gr_windowcentery = gr_basewindowcentery;

	if ((splitscreen == 1 && viewnumber == 1) || (splitscreen > 1 && viewnumber > 1))
	{
		gr_viewwindowy += gr_viewheight;
		gr_windowcentery += gr_viewheight;
	}

	if (splitscreen > 1 && viewnumber & 1)
	{
		gr_viewwindowx += gr_viewwidth;
		gr_windowcenterx += gr_viewwidth;
	}

	// check for new console commands.
	NetUpdate();

	gr_viewx = FIXED_TO_FLOAT(viewx);
	gr_viewy = FIXED_TO_FLOAT(viewy);
	gr_viewz = FIXED_TO_FLOAT(viewz);
	gr_viewsin = FIXED_TO_FLOAT(viewsin);
	gr_viewcos = FIXED_TO_FLOAT(viewcos);

	// Set T&L transform
	atransform.x = gr_viewx;
	atransform.y = gr_viewy;
	atransform.z = gr_viewz;

	atransform.scalex = 1;
	atransform.scaley = (float)vid.width/vid.height;
	atransform.scalez = 1;

	// 14042019
	gr_aimingangle = aimingangle;
	atransform.shearing = false;
	atransform.viewaiming = aimingangle;

	if (cv_grshearing.value)
	{
		gr_aimingangle = 0;
		atransform.shearing = true;
	}

	gr_viewludsin = FIXED_TO_FLOAT(FINECOSINE(gr_aimingangle>>ANGLETOFINESHIFT));
	gr_viewludcos = FIXED_TO_FLOAT(-FINESINE(gr_aimingangle>>ANGLETOFINESHIFT));

	atransform.anglex = (float)(gr_aimingangle>>ANGLETOFINESHIFT)*(360.0f/(float)FINEANGLES);
	atransform.angley = (float)(viewangle>>ANGLETOFINESHIFT)*(360.0f/(float)FINEANGLES);

	atransform.fovxangle = fpov; // Tails
	atransform.fovyangle = fpov; // Tails
	atransform.splitscreen = splitscreen;

	for (i = 0; i <= splitscreen; i++)
	{
		if (player == &players[displayplayers[i]])
			postprocessor = &postimgtype[i];
	}

	atransform.flip = false;
	if (*postprocessor == postimg_flip)
		atransform.flip = true;

	atransform.mirror = false;
	if (*postprocessor == postimg_mirror)
		atransform.mirror = true;

	// Clear view, set viewport (glViewport), set perspective...
	HWR_ClearView();
	HWR_ClearSprites();

	ST_doPaletteStuff();

	// (a skybox's view counts as one part, all of it)
	HWR_PROFPART(skybox ? GXPART_SKYBOX : GXPART_SKY);

	// Draw the sky background.
	HWR_DrawSkyBackground(fpov);
	if (skybox)
		drewsky = true;

	a1 = gld_FrustumAngle(gr_aimingangle);
	gld_clipper_Clear();
#ifdef _WII
	a1 = HWR_WiiFrustumAngle(fpov, a1);
	{
		// (five degrees more than the walls get, see gr_sprsidetan, or ten
		// more than the picture's own half angle if that is wider)
		double half = (double)a1 * (360.0 / 4294967296.0) + 5.0;
		if (half < fpov / 2.0 + 10.0)
			half = fpov / 2.0 + 10.0;
		// (not in splitscreen, whose views are wider than they are tall)
		gr_sprsidecull = (!splitscreen && a1 < ANGLE_90 && half < 85.0);
		gr_sprsidetan = gr_sprsidecull ? (float)tan(half * (3.14159265358979323846 / 180.0)) : 0.0f;
	}
	// (in the clipper's measure, see HWR_PseudoAngle)
	gld_clipper_SafeAddClipRange(HWR_AngleToPseudo(viewangle + a1), HWR_AngleToPseudo(viewangle - a1));
#else
	gld_clipper_SafeAddClipRange(viewangle + a1, viewangle - a1);
#endif
#ifdef HAVE_SPHEREFRUSTRUM
	gld_FrustrumSetup();
#endif

	// Set transform.
	HWD.pfnSetTransform(&atransform);

	// Reset the shader state.
	HWD.pfnSetSpecialState(HWD_SET_SHADERS, cv_grshaders.value);
	HWD.pfnSetShader(0);

	if (cv_grbatching.value)
		HWD.pfnStartBatching();

	drawcount = 0;
	validcount++;
#ifdef _WII
	if (++hwr_prepview == 0) // (0 is never a view's)
		hwr_prepview = 1;
	{
		fixed_t floorz = viewsector->floorheight, ceilingz = viewsector->ceilingheight;
#ifdef ESLOPE
		if (viewsector->f_slope)
			floorz = P_GetZAt(viewsector->f_slope, viewx, viewy);
		if (viewsector->c_slope)
			ceilingz = P_GetZAt(viewsector->c_slope, viewx, viewy);
#endif
		hwr_viewinsolid = (ceilingz <= floorz || viewz < floorz || viewz > ceilingz);
	}
	HWR_WiiXrayView(skybox);
	validcount++; // (the line of sight marks lines with the one before)
	HWR_WiiOccBegin(a1);
	HWR_WiiKeptAge();
	keptviewbytes = 0;
	if (++wiiworldepoch == 0) // (r_state.h; 0 is never a view's)
		wiiworldepoch = 1;
	{
		const UINT32 settings = (UINT32)cv_grfakecontrast.value * 2u + (UINT32)(cv_grshaders.value && gr_shadersavailable);
		if (settings != keptsettings)
			keptsettingsstamp = wiiworldepoch;
		keptsettings = settings;
	}
#endif

#if defined (_WII) && defined (GXPROF)
	if (!skybox && !hwrhiddenview && viewsector->ceilingheight <= viewsector->floorheight)
		GXDrv_ProfViewInWall();
	HWR_WiiWallView(!skybox && !hwrhiddenview);
#endif

	if (!skybox)
		HWR_PROFPART(GXPART_BSP);

#ifdef _WII
	if (segends && !segendsready)
	{
		HWR_WiiSegEndsFill();
#ifdef GXPROF
		HWR_WiiTablesAt();
#endif
	}
#endif
	// Recursively "render" the BSP tree.
	HWR_RenderBSPNode((INT32)numnodes-1);
#ifdef _WII
	HWR_WiiOccEnd();
	if (keptviewbytes > keptviewmost)
		keptviewmost = keptviewbytes;
	HWR_AddPrecipitationNear();
#endif
#if defined (_WII) && defined (GXPROF)
	HWR_WiiKartCheck();
#endif

	if (cv_grbatching.value)
	{
		int dummy = 0;// the vars in RenderBatches are meant for render stats. But we don't have that stuff in this branch
					// so that stuff could be removed...
		HWD.pfnRenderBatches(&dummy, &dummy, &dummy, &dummy, &dummy, &dummy, &dummy);
	}

	// Check for new console commands.
	// this was removed since it caused crashes on leaving record attack with models on since it was removing mobjs that were about to be rendered
	//NetUpdate();

	if (!skybox)
		HWR_PROFPART(GXPART_SPRITES);

	// Draw MD2 and sprites
	HWR_SortVisSprites();
	HWR_DrawSprites();

	if (!skybox)
		HWR_PROFPART(GXPART_TRANSLUCENT);

	if (numplanes || numpolyplanes || numwalls) // Render FOFs and translucent walls after everything
		HWR_RenderDrawNodes();

	HWR_PROFPART(GXPART_REST);

	// Unset transform and shader
	HWD.pfnSetTransform(NULL);
	HWD.pfnUnSetShader();

	// Run post processor effects
	if (!skybox)
		HWR_DoPostProcessor(player);

	// Check for new console commands.
	NetUpdate();

	// added by Hurdler for correct splitscreen
	// moved here by hurdler so it works with the new near clipping plane
	HWD.pfnGClipRect(0, 0, vid.width, vid.height, NZCLIP_PLANE);
}

// ==========================================================================
// Render the player view.
// ==========================================================================
void HWR_RenderPlayerView(INT32 viewnumber, player_t *player)
{
	const boolean skybox = (skyboxmo[0] && cv_skybox.value); // True if there's a skybox object and skyboxes are on

	// Clear the color buffer, stops HOMs. Also seems to fix the skybox issue on Intel GPUs.
	if (viewnumber == 0) // Only do it if it's the first screen being rendered
	{
		FRGBAFloat ClearColor;

		ClearColor.red = 0.0f;
		ClearColor.green = 0.0f;
		ClearColor.blue = 0.0f;
		ClearColor.alpha = 1.0f;

		HWD.pfnClearBuffer(true, false, &ClearColor);
	}

	if (viewnumber > 3)
		return;

	// Render the skybox if there is one.
	drewsky = false;
	if (skybox)
	{
		R_SkyboxFrame(player);
		HWR_RenderFrame(viewnumber, player, true);
	}

	R_SetupFrame(player, false); // This can stay false because it is only used to set viewsky in r_main.c, which isn't used here
	framecount++; // for timedemo
	HWR_RenderFrame(viewnumber, player, false);
}

#ifdef _WII
// The view player's camera put at another place for once (at, a whole
// camera_t: P_WiiIntroCameraAt in p_user.c) and the level drawn from there
// and never shown, for the textures it needs: they are made now and not
// when the camera gets there. Nothing of the game's is left changed: the
// camera and the views kept for interpolation are put back, the GX driver
// throws the picture away (GXDrv_HidePicture). What is made counts as the
// level's own, made ahead (GXDrv_PrecachingOwn), not as made in the race.
// One of those views may take this long; the textures it has not made by
// then are left for the next ones, the countdown's reading ahead or the
// picture that shows them. In the forty-first build's log one view of MAP12
// took 3.4 s (66 textures, 4.6 MB), the title card standing still all along.
// It was 700 ms until the sixty-third build, whose log had views of 714 and
// 798 ms: the console read nothing from the server meanwhile, and the join
// began with a stop of 3.9 s. The next views come in the next passes of the
// main loop, the server's tics read and run between them, so a short limit
// costs nothing but more of them.
#define HIDDENVIEWMOST 150 // ms

static precise_t hwrhiddenbegan;
static UINT32 hwrhiddenleft = 0;

boolean HWR_WiiHiddenOverTime(void)
{
	if (!hwrhiddenview
		|| ((I_GetPreciseTime() - hwrhiddenbegan) * 1000) / I_GetPrecisePrecision() < HIDDENVIEWMOST)
		return false;
	hwrhiddenleft++;
	return true;
}

UINT32 HWR_WiiHiddenLeft(void)
{
	const UINT32 left = hwrhiddenleft;

	hwrhiddenleft = 0;
	return left;
}

void HWR_WiiDrawHidden(player_t *player, const camera_t *at)
{
	const camera_t keep = camera[0];
	const fixed_t keepfrac = rendertimefrac;

	R_WiiKeepViews(false);
	camera[0] = *at;
	rendertimefrac = FRACUNIT;
	hwrhiddenview = true;
	hwrhiddenbegan = I_GetPreciseTime();
	GXDrv_Precaching(true);
	GXDrv_PrecachingOwn(true);
	GXDrv_HidePicture(true);

	HWR_RenderPlayerView(0, player);
	GXDrv_FinishUpdate(0);

	GXDrv_HidePicture(false);
	GXDrv_Precaching(false);
	hwrhiddenview = false;
	rendertimefrac = keepfrac;
	camera[0] = keep;
	R_WiiKeepViews(true);
}
#endif

// ==========================================================================
//                                                         3D ENGINE COMMANDS
// ==========================================================================

// **************************************************************************
//                                                            3D ENGINE SETUP
// **************************************************************************

// --------------------------------------------------------------------------
// Add hardware engine commands & consvars
// --------------------------------------------------------------------------
//added by Hurdler: console varibale that are saved
void HWR_AddCommands(void)
{
	CV_RegisterVar(&cv_grrounddown);
	CV_RegisterVar(&cv_grfiltermode);
	CV_RegisterVar(&cv_granisotropicmode);
	CV_RegisterVar(&cv_grcorrecttricks);
	CV_RegisterVar(&cv_grsolvetjoin);

	CV_RegisterVar(&cv_grbatching);
}

// --------------------------------------------------------------------------
// Setup the hardware renderer
// --------------------------------------------------------------------------
void HWR_Startup(void)
{
	static boolean startupdone = false;

	// do this once
	if (!startupdone)
	{
		CONS_Printf("HWR_Startup()...\n");
		HWR_InitTextureCache();
		HWR_InitMD2();
#ifdef _WII
		HWR_WiiKeptStartup();
#endif
	}

	if (rendermode == render_opengl)
		textureformat = patchformat =
#if defined (_NDS) || defined (_WII) // GX draws paletted textures as they are, at a quarter of the memory
			GR_TEXFMT_P_8;
#else
			GR_RGBA;
#endif

	startupdone = true;

	// jimita
	HWD.pfnKillShaders();
	if (!HWD.pfnLoadShaders())
		gr_shadersavailable = false;
}


// --------------------------------------------------------------------------
// Free resources allocated by the hardware renderer
// --------------------------------------------------------------------------
void HWR_Shutdown(void)
{
	CONS_Printf("HWR_Shutdown()\n");
	HWR_FreeExtraSubsectors();
	HWR_FreeTextureCache();
	HWD.pfnFlushScreenTextures();
}

void HWR_AddTransparentWall(FOutVector *wallVerts, FSurfaceInfo *pSurf, INT32 texnum, FBITFIELD blend, boolean fogwall, INT32 lightlevel, extracolormap_t *wallcolormap)
{
	static size_t allocedwalls = 0;

#ifdef _WII
	if (hwr_occon && HWR_WiiOccWallHidden(wallVerts))
		return;
	if (hwr_segnoting)
		HWR_WiiSegNote(SEGOP_TRANS, wallVerts, pSurf, texnum, blend, fogwall, lightlevel, wallcolormap);
#endif
	// Force realloc if buffer has been freed
	if (!wallinfo)
		allocedwalls = 0;

	if (allocedwalls < numwalls + 1)
	{
		allocedwalls += MAX_TRANSPARENTWALL;
		Z_Realloc(wallinfo, allocedwalls * sizeof (*wallinfo), PU_LEVEL, &wallinfo);
	}

	M_Memcpy(wallinfo[numwalls].wallVerts, wallVerts, sizeof (wallinfo[numwalls].wallVerts));
	M_Memcpy(&wallinfo[numwalls].Surf, pSurf, sizeof (FSurfaceInfo));
	wallinfo[numwalls].texnum = texnum;
	wallinfo[numwalls].blend = blend;
	wallinfo[numwalls].drawcount = drawcount++;
	wallinfo[numwalls].fogwall = fogwall;
	wallinfo[numwalls].lightlevel = lightlevel;
	wallinfo[numwalls].wallcolormap = wallcolormap;
	numwalls++;
}

void HWR_RenderWall(FOutVector *wallVerts, FSurfaceInfo *pSurf, FBITFIELD blend, boolean fogwall, INT32 lightlevel, extracolormap_t *wallcolormap)
{
	FBITFIELD blendmode = blend;
	UINT8 alpha = pSurf->PolyColor.s.alpha; // retain the alpha

	// Lighting is done here instead so that fog isn't drawn incorrectly on transparent walls after sorting
	HWR_Lighting(pSurf, lightlevel, wallcolormap);

	pSurf->PolyColor.s.alpha = alpha; // put the alpha back after lighting

	HWD.pfnSetShader(2);	// wall shader

	if (blend & PF_Environment)
		blendmode |= PF_Occlude;	// PF_Occlude must be used for solid objects

	if (fogwall)
	{
		blendmode |= PF_Fog;
		HWD.pfnSetShader(6);	// fog shader
	}

	blendmode |= PF_Modulated;	// No PF_Occlude means overlapping (incorrect) transparency

	HWD.pfnDrawPolygon(pSurf, wallVerts, 4, blendmode);

#ifdef WALLSPLATS
	if (gr_curline->linedef->splats && cv_splats.value)
		HWR_DrawSegsSplats(pSurf);
#endif
}

void HWR_DoPostProcessor(player_t *player)
{
	postimg_t *type = &postimgtype[0];
	UINT8 i;

	HWD.pfnUnSetShader();

	for (i = splitscreen; i > 0; i--)
	{
		if (player == &players[displayplayers[i]])
		{
			type = &postimgtype[i];
			break;
		}
	}

	// Armageddon Blast Flash!
	// Could this even be considered postprocessor?
	if (player->flashcount)
	{
		FOutVector      v[4];
		FSurfaceInfo Surf;

		v[0].x = v[2].y = v[3].x = v[3].y = -4.0f;
		v[0].y = v[1].x = v[1].y = v[2].x = 4.0f;
		v[0].z = v[1].z = v[2].z = v[3].z = 4.0f; // 4.0 because of the same reason as with the sky, just after the screen is cleared so near clipping plane is 3.99

		// This won't change if the flash palettes are changed unfortunately, but it works for its purpose
		if (player->flashpal == PAL_NUKE)
		{
			Surf.PolyColor.s.red = 0xff;
			Surf.PolyColor.s.green = Surf.PolyColor.s.blue = 0x7F; // The nuke palette is kind of pink-ish
		}
		else
			Surf.PolyColor.s.red = Surf.PolyColor.s.green = Surf.PolyColor.s.blue = 0xff;

		Surf.PolyColor.s.alpha = 0xc0; // match software mode

		HWD.pfnDrawPolygon(&Surf, v, 4, PF_Modulated|PF_Translucent|PF_NoTexture|PF_NoDepthTest);
	}

	// Capture the screen for intermission and screen waving
	if(gamestate != GS_INTERMISSION)
		HWD.pfnMakeScreenTexture();

	if (splitscreen) // Not supported in splitscreen - someone want to add support?
		return;

	// Drunken vision! WooOOooo~
	if (*type == postimg_water || *type == postimg_heat)
	{
		// 10 by 10 grid. 2 coordinates (xy)
		float v[SCREENVERTS][SCREENVERTS][2];
		static double disStart = 0;

		UINT8 x, y;
		INT32 WAVELENGTH;
		INT32 AMPLITUDE;
		INT32 FREQUENCY;

		// Modifies the wave.
		if (*type == postimg_water)
		{
			WAVELENGTH = 5;
			AMPLITUDE = 20;
			FREQUENCY = 8;
		}
		else
		{
			WAVELENGTH = 10;
			AMPLITUDE = 60;
			FREQUENCY = 4;
		}

		for (x = 0; x < SCREENVERTS; x++)
		{
			for (y = 0; y < SCREENVERTS; y++)
			{
				// Change X position based on its Y position.
				v[x][y][0] = (x/((float)(SCREENVERTS-1.0f)/9.0f))-4.5f + (float)sin((disStart+(y*WAVELENGTH))/FREQUENCY)/AMPLITUDE;
				v[x][y][1] = (y/((float)(SCREENVERTS-1.0f)/9.0f))-4.5f;
			}
		}
		HWD.pfnPostImgRedraw(v);
		if (!(paused || P_AutoPause()))
			disStart += FIXED_TO_FLOAT(renderdeltatics);

		// Capture the screen again for screen waving on the intermission
		if(gamestate != GS_INTERMISSION)
			HWD.pfnMakeScreenTexture();
	}
	// Flipping of the screen isn't done here anymore
}

void HWR_StartScreenWipe(void)
{
	HWD.pfnStartScreenWipe();
}

void HWR_EndScreenWipe(void)
{
	HWD.pfnEndScreenWipe();
}

void HWR_DrawIntermissionBG(void)
{
	HWD.pfnDrawIntermissionBG();
}

void HWR_DoWipe(UINT8 wipenum, UINT8 scrnnum)
{
	static char lumpname[9] = "FADEmmss";
	lumpnum_t lumpnum;
	size_t lsize;

	if (wipenum > 99 || scrnnum > 99) // not a valid wipe number
		return; // shouldn't end up here really, the loop should've stopped running beforehand

	// puts the numbers into the lumpname
	sprintf(&lumpname[4], "%.2hu%.2hu", (UINT16)wipenum, (UINT16)scrnnum);
	lumpnum = W_CheckNumForName(lumpname);

	if (lumpnum == LUMPERROR) // again, shouldn't be here really
		return;

	lsize = W_LumpLength(lumpnum);

	if (!(lsize == 256000 || lsize == 64000 || lsize == 16000 || lsize == 4000))
	{
		CONS_Alert(CONS_WARNING, "Fade mask lump %s of incorrect size, ignored\n", lumpname);
		return; // again, shouldn't get here if it is a bad size
	}

	HWR_GetFadeMask(lumpnum);
	HWD.pfnDoScreenWipe();
}

void HWR_MakeScreenFinalTexture(void)
{
    HWD.pfnMakeScreenFinalTexture();
}

void HWR_DrawScreenFinalTexture(int width, int height)
{
    HWD.pfnDrawScreenFinalTexture(width, height);
}

// jimita 18032019
typedef struct
{
	char type[16];
	INT32 id;
} shaderxlat_t;

static inline UINT16 HWR_CheckShader(UINT16 wadnum)
{
	UINT16 i;
	lumpinfo_t *lump_p;

	lump_p = wadfiles[wadnum]->lumpinfo;
	for (i = 0; i < wadfiles[wadnum]->numlumps; i++, lump_p++)
		if (memcmp(lump_p->name, "SHADERS", 7) == 0)
			return i;

	return INT16_MAX;
}

void HWR_LoadShaders(UINT16 wadnum, boolean PK3)
{
	UINT16 lump;
	char *shaderdef, *line;
	char *stoken;
	char *value;
	size_t size;
	int linenum = 1;
	int shadertype = 0;
	int i;

	#define SHADER_TYPES 7
	shaderxlat_t shaderxlat[SHADER_TYPES] =
	{
		{"Flat", 1},
		{"WallTexture", 2},
		{"Sprite", 3},
		{"Model", 4},
		{"WaterRipple", 5},
		{"Fog", 6},
		{"Sky", 7},
	};

	lump = HWR_CheckShader(wadnum);
	if (lump == INT16_MAX)
		return;

	shaderdef = W_CacheLumpNumPwad(wadnum, lump, PU_CACHE);
	size = W_LumpLengthPwad(wadnum, lump);

	line = Z_Malloc(size+1, PU_STATIC, NULL);
	if (!line)
		I_Error("HWR_LoadShaders: No more free memory\n");

	M_Memcpy(line, shaderdef, size);
	line[size] = '\0';

	stoken = strtok(line, "\r\n ");
	while (stoken)
	{
		if ((stoken[0] == '/' && stoken[1] == '/')
			|| (stoken[0] == '#'))// skip comments
		{
			stoken = strtok(NULL, "\r\n");
			goto skip_field;
		}

		if (!stricmp(stoken, "GLSL"))
		{
			value = strtok(NULL, "\r\n ");
			if (!value)
			{
				CONS_Alert(CONS_WARNING, "HWR_LoadShaders: Missing shader type (file %s, line %d)\n", wadfiles[wadnum]->filename, linenum);
				stoken = strtok(NULL, "\r\n"); // skip end of line
				goto skip_lump;
			}

			if (!stricmp(value, "VERTEX"))
				shadertype = 1;
			else if (!stricmp(value, "FRAGMENT"))
				shadertype = 2;

skip_lump:
			stoken = strtok(NULL, "\r\n ");
			linenum++;
		}
		else
		{
			value = strtok(NULL, "\r\n= ");
			if (!value)
			{
				CONS_Alert(CONS_WARNING, "HWR_LoadShaders: Missing shader target (file %s, line %d)\n", wadfiles[wadnum]->filename, linenum);
				stoken = strtok(NULL, "\r\n"); // skip end of line
				goto skip_field;
			}

			if (!shadertype)
			{
				CONS_Alert(CONS_ERROR, "HWR_LoadShaders: Missing shader type (file %s, line %d)\n", wadfiles[wadnum]->filename, linenum);
				Z_Free(line);
				return;
			}

			for (i = 0; i < SHADER_TYPES; i++)
			{
				if (!stricmp(shaderxlat[i].type, stoken))
				{
					size_t shader_size;
					char *shader_source;
					char *shader_lumpname;
					UINT16 shader_lumpnum;

					if (PK3)
					{
						shader_lumpname = Z_Malloc(strlen(value) + 12, PU_STATIC, NULL);
						strcpy(shader_lumpname, "Shaders/sh_");
						strcat(shader_lumpname, value);
						shader_lumpnum = W_CheckNumForFullNamePK3(shader_lumpname, wadnum, 0);
					}
					else
					{
						shader_lumpname = Z_Malloc(strlen(value) + 4, PU_STATIC, NULL);
						strcpy(shader_lumpname, "SH_");
						strcat(shader_lumpname, value);
						shader_lumpnum = W_CheckNumForNamePwad(shader_lumpname, wadnum, 0);
					}

					if (shader_lumpnum == INT16_MAX)
					{
						CONS_Alert(CONS_ERROR, "HWR_LoadShaders: Missing shader source %s (file %s, line %d)\n", shader_lumpname, wadfiles[wadnum]->filename, linenum);
						Z_Free(shader_lumpname);
						continue;
					}

					shader_size = W_LumpLengthPwad(wadnum, shader_lumpnum);
					shader_source = Z_Malloc(shader_size, PU_STATIC, NULL);
					W_ReadLumpPwad(wadnum, shader_lumpnum, shader_source);

					HWD.pfnLoadCustomShader(shaderxlat[i].id, shader_source, shader_size, (shadertype == 2));

					Z_Free(shader_source);
					Z_Free(shader_lumpname);
				}
			}

skip_field:
			stoken = strtok(NULL, "\r\n= ");
			linenum++;
		}
	}

	HWD.pfnInitCustomShaders();

	Z_Free(line);
	return;
}

#endif // HWRENDER
