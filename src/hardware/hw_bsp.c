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
/// \brief convert SRB2 map

#include "../doomdef.h"
#include "../doomstat.h"
#ifdef HWRENDER
#include "hw_main.h"
#include "hw_glob.h"
#include "../r_local.h"
#include "../z_zone.h"
#include "../console.h"
#include "../v_video.h"
#include "../m_menu.h"
#include "../i_system.h"
#include "../m_argv.h"
#include "../i_video.h"
#include "../w_wad.h"
#include "../p_setup.h" // levelfadecol

// --------------------------------------------------------------------------
// This is global data for planes rendering
// --------------------------------------------------------------------------

extrasubsector_t *extrasubsectors = NULL;

// newsubsectors are subsectors without segs, added for the plane polygons
#define NEWSUBSECTORS 50
static size_t totsubsectors;
size_t addsubsector;

typedef struct
{
	float x, y;
	float dx, dy;
} fdivline_t;

// ==========================================================================
//                                    FLOOR & CEILING CONVEX POLYS GENERATION
// ==========================================================================

//debug counters
static INT32 nobackpoly = 0;
static INT32 skipcut = 0;
static INT32 totalsubsecpolys = 0;

// --------------------------------------------------------------------------
// Polygon fast alloc / free
// --------------------------------------------------------------------------

static poly_t *HWR_AllocPoly(INT32 numpts)
{
	poly_t *p;
	size_t size = sizeof (poly_t) + sizeof (polyvertex_t) * numpts;
	p = Z_Malloc(size, PU_HWRPLANE, NULL);
	p->numpts = numpts;
	return p;
}

static polyvertex_t *HWR_AllocVertex(void)
{
	polyvertex_t *p;
	size_t size = sizeof (polyvertex_t);
	p = Z_Malloc(size, PU_HWRPLANE, NULL);
	return p;
}

/// \todo polygons should be freed in reverse order for efficiency,
/// for now don't free because it doesn't free in reverse order
static void HWR_FreePoly(poly_t *poly)
{
	Z_Free(poly);
}

// Return interception along bsp line,
// with the polygon segment
//
static float bspfrac;
static polyvertex_t *fracdivline(fdivline_t *bsp, polyvertex_t *v1,
	polyvertex_t *v2)
{
	static polyvertex_t pt;
	double frac;
	double num;
	double den;
	double v1x,v1y,v1dx,v1dy;
	double v2x,v2y,v2dx,v2dy;

	// a segment of a polygon
	v1x  = v1->x;
	v1y  = v1->y;
	v1dx = v2->x - v1->x;
	v1dy = v2->y - v1->y;

	// the bsp partition line
	v2x  = bsp->x;
	v2y  = bsp->y;
	v2dx = bsp->dx;
	v2dy = bsp->dy;

	den = v2dy*v1dx - v2dx*v1dy;
	if (fabsf((float)den) < 1.0E-36f) // avoid checking exactly for 0.0
		return NULL;       // parallel

	// first check the frac along the polygon segment,
	// (do not accept hit with the extensions)
	num = (v2x - v1x)*v2dy + (v1y - v2y)*v2dx;
	frac = num / den;
	if (frac < 0.0l || frac > 1.0l)
		return NULL;

	// now get the frac along the BSP line
	// which is useful to determine what is left, what is right
	num = (v2x - v1x)*v1dy + (v1y - v2y)*v1dx;
	frac = num / den;
	bspfrac = (float)frac;


	// find the interception point along the partition line
	pt.x = (float)(v2x + v2dx*frac);
	pt.y = (float)(v2y + v2dy*frac);

	return &pt;
}

// if two vertice coords have a x and/or y difference
// of less or equal than 1 FRACUNIT, they are considered the same
// point. Note: hardcoded value, 1.0f could be anything else.
static boolean SameVertice (polyvertex_t *p1, polyvertex_t *p2)
{
#if 0
	float diff;
	diff = p2->x - p1->x;
	if (diff < -1.5f || diff > 1.5f)
		return false;
	diff = p2->y - p1->y;
	if (diff < -1.5f || diff > 1.5f)
		return false;
#elif 0
	if (p1->x != p2->x)
		return false;
	if (p1->y != p2->y)
		return false;
#elif 0
	if (fabsf( p2->x - p1->x ) > 1.0E-36f )
		return false;
	if (fabsf( p2->y - p1->y ) > 1.0E-36f )
		return false;
#else
#define  DIVLINE_VERTEX_DIFF   0.45f
	float ep = DIVLINE_VERTEX_DIFF;
	if (fabsf( p2->x - p1->x ) > ep )
		return false;
	if (fabsf( p2->y - p1->y ) > ep )
		return false;
#endif
	// p1 and p2 are considered the same vertex
	return true;
}


// split a _CONVEX_ polygon in two convex polygons
// outputs:
//   frontpoly : polygon on right side of bsp line
//   backpoly  : polygon on left side
//
static void SplitPoly (fdivline_t *bsp,         //splitting parametric line
                       poly_t *poly,            //the convex poly we split
                       poly_t **frontpoly,      //return one poly here
                       poly_t **backpoly)       //return the other here
{
	INT32      i,j;
	polyvertex_t *pv;

	INT32          ps = -1,pe = -1;
	INT32          nptfront,nptback;
	polyvertex_t vs = {0,0,0};
	polyvertex_t ve = {0,0,0};
	polyvertex_t lastpv = {0,0,0};
	float        fracs = 0.0f,frace = 0.0f; //used to tell which poly is on
	                                        // the front side of the bsp partition line
	INT32         psonline = 0, peonline = 0;

	for (i = 0; i < poly->numpts; i++)
	{
		j = i + 1;
		if (j == poly->numpts) j = 0;

		// start & end points
		pv = fracdivline(bsp, &poly->pts[i], &poly->pts[j]);

		if (pv == NULL)
			continue;

		if (ps < 0)
		{
			// first point
			ps = i;
			vs = *pv;
			fracs = bspfrac;
		}
		else
		{
			//the partition line traverse a junction between two segments
			// or the two points are so close, they can be considered as one
			// thus, don't accept, since split 2 must be another vertex
			if (SameVertice(pv, &lastpv))
			{
				if (pe < 0)
				{
					ps = i;
					psonline = 1;
				}
				else
				{
					pe = i;
					peonline = 1;
				}
			}
			else
			{
				if (pe < 0)
				{
					pe = i;
					ve = *pv;
					frace = bspfrac;
				}
				else
				{
				// a frac, not same vertice as last one
				// we already got pt2 so pt 2 is not on the line,
				// so we probably got back to the start point
				// which is on the line
					if (SameVertice(pv, &vs))
						psonline = 1;
					break;
				}
			}
		}

		// remember last point intercept to detect identical points
		lastpv = *pv;
	}

	// no split: the partition line is either parallel and
	// aligned with one of the poly segments, or the line is totally
	// out of the polygon and doesn't traverse it (happens if the bsp
	// is fooled by some trick where the sidedefs don't point to
	// the right sectors)
	if (ps < 0)
	{
		//I_Error("SplitPoly: did not split polygon (%d %d)\n"
		//        "debugpos %d",ps,pe,debugpos);

		// this eventually happens with 'broken' BSP's that accept
		// linedefs where each side point the same sector, that is:
		// the deep water effect with the original Doom

		/// \todo make sure front poly is to front of partition line?

		*frontpoly = poly;
		*backpoly = NULL;
		return;
	}

	if (pe < 0)
	{
		//I_Error("SplitPoly: only one point for split line (%d %d)", ps, pe);
		*frontpoly = poly;
		*backpoly = NULL;
		return;
	}
	if (pe <= ps)
		I_Error("SplitPoly: invalid splitting line (%d %d)", ps, pe);

	// number of points on each side, _not_ counting those
	// that may lie just one the line
	nptback  = pe - ps - peonline;
	nptfront = poly->numpts - peonline - psonline - nptback;

	if (nptback > 0)
		*backpoly = HWR_AllocPoly(2 + nptback);
	else
		*backpoly = NULL;
	if (nptfront > 0)
		*frontpoly = HWR_AllocPoly(2 + nptfront);
	else
		*frontpoly = NULL;

	// generate FRONT poly
	if (*frontpoly)
	{
		pv = (*frontpoly)->pts;
		*pv++ = vs;
		*pv++ = ve;
		i = pe;
		do
		{
			if (++i == poly->numpts)
				i = 0;
			*pv++ = poly->pts[i];
		} while (i != ps && --nptfront);
	}

	// generate BACK poly
	if (*backpoly)
	{
		pv = (*backpoly)->pts;
		*pv++ = ve;
		*pv++ = vs;
		i = ps;
		do
		{
			if (++i == poly->numpts)
				i = 0;
			*pv++ = poly->pts[i];
		} while (i != pe && --nptback);
	}

	// make sure frontpoly is the one on the 'right' side
	// of the partition line
	if (fracs > frace)
	{
		poly_t *swappoly;
		swappoly = *backpoly;
		*backpoly = *frontpoly;
		*frontpoly = swappoly;
	}

	HWR_FreePoly (poly);
}


// use each seg of the poly as a partition line, keep only the
// part of the convex poly to the front of the seg (that is,
// the part inside the sector), the part behind the seg, is
// the void space and is cut out
//
static poly_t *CutOutSubsecPoly(seg_t *lseg, INT32 count, poly_t *poly)
{
	INT32 i, j;

	polyvertex_t *pv;

	INT32 nump = 0, ps, pe;
	polyvertex_t vs = {0, 0, 0}, ve = {0, 0, 0},
		p1 = {0, 0, 0}, p2 = {0, 0, 0};
	float fracs = 0.0f;

	fdivline_t cutseg; // x, y, dx, dy as start of node_t struct

	poly_t *temppoly;

	// for each seg of the subsector
	for (; count--; lseg++)
	{
		//x,y,dx,dy (like a divline)
		line_t *line = lseg->linedef;
		p1.x = FIXED_TO_FLOAT(lseg->side ? line->v2->x : line->v1->x);
		p1.y = FIXED_TO_FLOAT(lseg->side ? line->v2->y : line->v1->y);
		p2.x = FIXED_TO_FLOAT(lseg->side ? line->v1->x : line->v2->x);
		p2.y = FIXED_TO_FLOAT(lseg->side ? line->v1->y : line->v2->y);

		cutseg.x = p1.x;
		cutseg.y = p1.y;
		cutseg.dx = p2.x - p1.x;
		cutseg.dy = p2.y - p1.y;

		// see if it cuts the convex poly
		ps = -1;
		pe = -1;
		for (i = 0; i < poly->numpts; i++)
		{
			j = i + 1;
			if (j == poly->numpts)
				j = 0;

			pv = fracdivline(&cutseg, &poly->pts[i], &poly->pts[j]);

			if (pv == NULL)
				continue;

			if (ps < 0)
			{
				ps = i;
				vs = *pv;
				fracs = bspfrac;
			}
			else
			{
				//frac 1 on previous segment,
				//     0 on the next,
				//the split line goes through one of the convex poly
				// vertices, happens quite often since the convex
				// poly is already adjacent to the subsector segs
				// on most borders
				if (SameVertice(pv, &vs))
					continue;

				if (fracs <= bspfrac)
				{
					nump = 2 + poly->numpts - (i-ps);
					pe = ps;
					ps = i;
					ve = *pv;
				}
				else
				{
					nump = 2 + (i-ps);
					pe = i;
					ve = vs;
					vs = *pv;
				}
				//found 2nd point
				break;
			}
		}

		// there was a split
		if (ps >= 0)
		{
			//need 2 points
			if (pe >= 0)
			{
				// generate FRONT poly
				temppoly = HWR_AllocPoly(nump);
				pv = temppoly->pts;
				*pv++ = vs;
				*pv++ = ve;
				do
				{
					if (++ps == poly->numpts)
						ps = 0;
					*pv++ = poly->pts[ps];
				} while (ps != pe);
				HWR_FreePoly(poly);
				poly = temppoly;
			}
			//hmmm... maybe we should NOT accept this, but this happens
			// only when the cut is not needed it seems (when the cut
			// line is aligned to one of the borders of the poly, and
			// only some times..)
			else
				skipcut++;
			//    I_Error("CutOutPoly: only one point for split line (%d %d) %d", ps, pe, debugpos);
		}
	}
	return poly;
}

// At this point, the poly should be convex and the exact
// layout of the subsector, it is not always the case,
// so continue to cut off the poly into smaller parts with
// each seg of the subsector.
//
static inline void HWR_SubsecPoly(INT32 num, poly_t *poly)
{
	INT16 count;
	subsector_t *sub;
	seg_t *lseg;

	sub = &subsectors[num];
	count = sub->numlines;
	lseg = &segs[sub->firstline];

	if (poly)
	{
		poly = CutOutSubsecPoly (lseg,count,poly);
		totalsubsecpolys++;
		//extra data for this subsector
		extrasubsectors[num].planepoly = poly;
	}
}

// the bsp divline have not enouth presition
// search for the segs source of this divline
static inline void SearchDivline(node_t *bsp, fdivline_t *divline)
{
	divline->x = FIXED_TO_FLOAT(bsp->x);
	divline->y = FIXED_TO_FLOAT(bsp->y);
	divline->dx = FIXED_TO_FLOAT(bsp->dx);
	divline->dy = FIXED_TO_FLOAT(bsp->dy);
}

//Hurdler: implement a loading status
#ifdef HWR_LOADING_SCREEN
static size_t ls_count = 0;
static UINT8 ls_percent = 0;

static void loading_status(void)
{
	char s[16];
	int x, y;

	I_OsPolling();
	CON_Drawer();
	sprintf(s, "%d%%", (++ls_percent)<<1);
	x = BASEVIDWIDTH/2;
	y = BASEVIDHEIGHT/2;
	V_DrawFill(0, 0, BASEVIDWIDTH, BASEVIDHEIGHT, 31); // Black background to match fade in effect
	//V_DrawPatchFill(W_CachePatchName("SRB2BACK",PU_CACHE)); // SRB2 background, ehhh too bright.
	M_DrawTextBox(x-58, y-8, 13, 1);
	V_DrawString(x-50, y, V_YELLOWMAP, "Loading...");
	V_DrawRightAlignedString(x+50, y, V_YELLOWMAP, s);

	// Is this really necessary at this point..?
	V_DrawCenteredString(BASEVIDWIDTH/2, 40, V_YELLOWMAP, "OPENGL MODE IS INCOMPLETE AND MAY");
	V_DrawCenteredString(BASEVIDWIDTH/2, 50, V_YELLOWMAP, "NOT DISPLAY SOME SURFACES.");
	V_DrawCenteredString(BASEVIDWIDTH/2, 70, V_YELLOWMAP, "USE AT SONIC'S RISK.");

	I_UpdateNoVsync();
}
#endif

// poly : the convex polygon that encloses all child subsectors
static void WalkBSPNode(INT32 bspnum, poly_t *poly, UINT16 *leafnode, fixed_t *bbox)
{
	node_t *bsp;
	poly_t *backpoly, *frontpoly;
	fdivline_t fdivline;
	polyvertex_t *pt;
	INT32 i;

	// Found a subsector?
	if (bspnum & NF_SUBSECTOR)
	{
		if (bspnum == -1)
		{
			// BP: i think this code is useless and wrong because
			// - bspnum==-1 happens only when numsubsectors == 0
			// - it can't happens in bsp recursive call since bspnum is a INT32 and children is UINT16
			// - the BSP is complet !! (there just can have subsector without segs) (i am not sure of this point)

			// do we have a valid polygon ?
			if (poly && poly->numpts > 2)
			{
				CONS_Debug(DBG_RENDER, "Adding a new subsector\n");
				if (addsubsector == numsubsectors + NEWSUBSECTORS)
					I_Error("WalkBSPNode: not enough addsubsectors\n");
				else if (addsubsector > 0x7fff)
					I_Error("WalkBSPNode: addsubsector > 0x7fff\n");
				*leafnode = (UINT16)((UINT16)addsubsector | NF_SUBSECTOR);
				extrasubsectors[addsubsector].planepoly = poly;
				addsubsector++;
			}

			//add subsectors without segs here?
			//HWR_SubsecPoly(0, NULL);
		}
		else
		{
			HWR_SubsecPoly(bspnum & ~NF_SUBSECTOR, poly);

			//Hurdler: implement a loading status
#ifdef HWR_LOADING_SCREEN
			if (ls_count-- <= 0)
			{
				ls_count = numsubsectors/50;
				loading_status();
			}
#endif
		}
		M_ClearBox(bbox);
		poly = extrasubsectors[bspnum & ~NF_SUBSECTOR].planepoly;

		for (i = 0, pt = poly->pts; i < poly->numpts; i++,pt++)
			M_AddToBox(bbox, FLOAT_TO_FIXED(pt->x), FLOAT_TO_FIXED(pt->y));

		return;
	}

	bsp = &nodes[bspnum];
	SearchDivline(bsp, &fdivline);
	SplitPoly(&fdivline, poly, &frontpoly, &backpoly);
	poly = NULL;

	//debug
	if (!backpoly)
		nobackpoly++;

	// Recursively divide front space.
	if (frontpoly)
	{
		WalkBSPNode(bsp->children[0], frontpoly, &bsp->children[0],bsp->bbox[0]);

		// copy child bbox
		M_Memcpy(bbox, bsp->bbox[0], 4*sizeof (fixed_t));
	}
	else
		I_Error("WalkBSPNode: no front poly?");

	// Recursively divide back space.
	if (backpoly)
	{
		// Correct back bbox to include floor/ceiling convex polygon
		WalkBSPNode(bsp->children[1], backpoly, &bsp->children[1], bsp->bbox[1]);

		// enlarge bbox with second child
		M_AddToBox(bbox, bsp->bbox[1][BOXLEFT  ],
		                 bsp->bbox[1][BOXTOP   ]);
		M_AddToBox(bbox, bsp->bbox[1][BOXRIGHT ],
		                 bsp->bbox[1][BOXBOTTOM]);
	}
}

// FIXME: use Z_Malloc() STATIC ?
void HWR_FreeExtraSubsectors(void)
{
	if (extrasubsectors)
#if defined (_WII) && defined (GEKKO)
		Z_WiiLibFree(extrasubsectors);
#else
		free(extrasubsectors);
#endif
	extrasubsectors = NULL;
}

#define MAXDIST 1.5f
// BP: can't move vertex: DON'T change polygon geometry! (convex)
//#define MOVEVERTEX
static boolean PointInSeg(polyvertex_t *a,polyvertex_t *v1,polyvertex_t *v2)
{
	register float ax,ay,bx,by,cx,cy,d,norm;
	register polyvertex_t *p;

	// check bbox of the seg first
	if (v1->x > v2->x)
	{
		p = v1;
		v1 = v2;
		v2 = p;
	}

	if (a->x < v1->x-MAXDIST || a->x > v2->x+MAXDIST)
		return false;

	if (v1->y > v2->y)
	{
		p = v1;
		v1 = v2;
		v2 = p;
	}
	if (a->y < v1->y-MAXDIST || a->y > v2->y+MAXDIST)
		return false;

	// v1 = origine
	ax= v2->x-v1->x;
	ay= v2->y-v1->y;
	norm = (float)hypot(ax, ay);
	ax /= norm;
	ay /= norm;
	bx = a->x-v1->x;
	by = a->y-v1->y;
	//d = a.b
	d =ax*bx+ay*by;
	// bound of the seg
	if (d < 0 || d > norm)
		return false;
	//c = d.1a-b
	cx = ax*d-bx;
	cy = ay*d-by;
#ifdef MOVEVERTEX
	if (cx*cx+cy*cy <= MAXDIST*MAXDIST)
	{
		// ajust a little the point position
		a->x = ax*d+v1->x;
		a->y = ay*d+v1->y;
		// anyway the correction is not enouth
		return true;
	}
	return false;
#else
	return cx*cx+cy*cy <= MAXDIST*MAXDIST;
#endif
}

static INT32 numsplitpoly;

// A point of one polygon against the sides of a subsector's
static void SearchSegInSubsector(INT32 bspnum,polyvertex_t *p,poly_t *poly)
{
	poly_t  *q;
	INT32     j,k;

	q = extrasubsectors[bspnum].planepoly;
	if (poly == q || !q)
		return;
	for (j = 0; j < q->numpts; j++)
	{
		k = j+1;
		if (k == q->numpts) k = 0;
		if (!SameVertice(p, &q->pts[j])
			&& !SameVertice(p, &q->pts[k])
			&& PointInSeg(p, &q->pts[j],
				&q->pts[k]))
		{
			poly_t *newpoly = HWR_AllocPoly(q->numpts+1);
			INT32 n;

			for (n = 0; n <= j; n++)
				newpoly->pts[n] = q->pts[n];
			newpoly->pts[k] = *p;
			for (n = k+1; n < newpoly->numpts; n++)
				newpoly->pts[n] = q->pts[n-1];
			numsplitpoly++;
			extrasubsectors[bspnum].planepoly =
				newpoly;
			HWR_FreePoly(q);
			return;
		}
	}
}

static void SearchSegInBSP(INT32 bspnum,polyvertex_t *p,poly_t *poly)
{
	if (bspnum & NF_SUBSECTOR)
	{
		if (bspnum != -1)
			SearchSegInSubsector(bspnum & ~NF_SUBSECTOR, p, poly);
		return;
	}

	if ((FIXED_TO_FLOAT(nodes[bspnum].bbox[0][BOXBOTTOM])-MAXDIST <= p->y) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[0][BOXTOP   ])+MAXDIST >= p->y) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[0][BOXLEFT  ])-MAXDIST <= p->x) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[0][BOXRIGHT ])+MAXDIST >= p->x))
		SearchSegInBSP(nodes[bspnum].children[0],p,poly);

	if ((FIXED_TO_FLOAT(nodes[bspnum].bbox[1][BOXBOTTOM])-MAXDIST <= p->y) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[1][BOXTOP   ])+MAXDIST >= p->y) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[1][BOXLEFT  ])-MAXDIST <= p->x) &&
	    (FIXED_TO_FLOAT(nodes[bspnum].bbox[1][BOXRIGHT ])+MAXDIST >= p->x))
		SearchSegInBSP(nodes[bspnum].children[1],p,poly);
}

#ifdef WIIFASTLOAD
// SearchSegInSubsector puts a point on a polygon by making the polygon
// again, one corner longer, and letting go of the one before; and it finds
// the side the point is on by going through every corner of it. Where one
// big floor meets many small ones that is done thousands of times to one
// polygon: on MAPN5 (krl_NightmarePack) one ends with 8430 corners, and the
// load allocated 4.7 GB that way, 0.28 s natively and 37 s on the console
// (the sixty-sixth build's log: the server let it go meanwhile, and the
// count of the level's blocks that went to the textures' memory wrapped).
//
// So here a polygon that gets a point keeps the corners it had and, for
// each of its sides, the points put on that side, each with the one after
// it (a side gets thousands, in no order: moving the ones after along to
// make room was as much again as the copies of the polygons); a side that
// is far from a point (all of its points with it) is not gone through. Its sides are gone through in the order its corners
// would be in, so a point is put where SearchSegInSubsector puts it: after
// the corner of the first side it is on, but on the last side, from the
// last corner to the first, in front of the first corner (that function
// makes it corner 0). So the polygon's corners in order are: the points of
// its last side, corner 0, the points of side 0, corner 1, and so on to the
// last corner. The polygons are made once, at the end.
#if defined (_WII) && defined (GEKKO)
#define TJ_CALLOC Z_WiiLibCalloc
#define TJ_REALLOC Z_WiiLibRealloc
#define TJ_FREE Z_WiiLibFree
#elif defined (BENCH)
// (the native bench can make the Nth of these fail, to try the way back)
void *Bench_TJoinCalloc(size_t count, size_t size);
void *Bench_TJoinRealloc(void *p, size_t size);
#define TJ_CALLOC Bench_TJoinCalloc
#define TJ_REALLOC Bench_TJoinRealloc
#define TJ_FREE free
#else
#define TJ_CALLOC calloc
#define TJ_REALLOC realloc
#define TJ_FREE free
#endif

typedef struct
{
	polyvertex_t v;
	INT32 next; // the point after it on its side, -1 for the side's next corner
} tjpoint_t;

typedef struct
{
	float xlo, xhi, ylo, yhi; // around its two corners and every point put on it
	INT32 num, alloc;
	INT32 first; // the point after its corner, -1 for none
	tjpoint_t *pts; // the points put on it, in the order they were put
} tjside_t;

typedef struct
{
	tjside_t *sides; // side c goes from corner c to c+1 (the last to corner 0); NULL until it gets a point
	INT32 numpts; // its corners and the points put on it
} tjpoly_t;

static struct
{
	tjpoly_t *polys; // one for each subsector; NULL when this is not done (no memory)
	polyvertex_t *flat; // a polygon's corners in order, see HWR_TJoinPoints
	INT32 flatalloc;
} tj;

// (further than PointInSeg's MAXDIST, so that rounding cannot matter)
#define TJFAR (2*MAXDIST)

// PointInSeg is false for every piece of side s, when this is false
static inline boolean HWR_TJoinNear(const tjside_t *s, const polyvertex_t *p)
{
	return p->x >= s->xlo - TJFAR && p->x <= s->xhi + TJFAR
		&& p->y >= s->ylo - TJFAR && p->y <= s->yhi + TJFAR;
}

static inline void HWR_TJoinBox(tjside_t *s, const polyvertex_t *p)
{
	if (p->x < s->xlo) s->xlo = p->x;
	if (p->x > s->xhi) s->xhi = p->x;
	if (p->y < s->ylo) s->ylo = p->y;
	if (p->y > s->yhi) s->yhi = p->y;
}

// SearchSegInSubsector's test of a piece of a side, from a to b
static inline boolean HWR_TJoinOn(polyvertex_t *p, polyvertex_t *a, polyvertex_t *b)
{
	return !SameVertice(p, a) && !SameVertice(p, b) && PointInSeg(p, a, b);
}

// The corners of polygon q (with t's points) in order, into dest
static void HWR_TJoinOrder(const tjpoly_t *t, const poly_t *q, polyvertex_t *dest)
{
	const INT32 m = q->numpts;
	INT32 c;

	for (c = -1; c < m; c++)
	{
		const tjside_t *s = &t->sides[(c < 0) ? m-1 : c];
		INT32 i;

		if (c >= 0)
			*dest++ = q->pts[c];
		if (c < m-1)
			for (i = s->first; i >= 0; i = s->pts[i].next)
				*dest++ = s->pts[i].v;
	}
}

// Subsector l's polygon made with the points put on it
static void HWR_TJoinMake(size_t l)
{
	tjpoly_t *t = &tj.polys[l];
	poly_t *q = extrasubsectors[l].planepoly, *made;
	INT32 c;

	if (!t->sides)
		return;

	made = HWR_AllocPoly(t->numpts);
	HWR_TJoinOrder(t, q, made->pts);
	for (c = 0; c < q->numpts; c++)
		TJ_FREE(t->sides[c].pts);
	TJ_FREE(t->sides);
	t->sides = NULL;
	extrasubsectors[l].planepoly = made;
	HWR_FreePoly(q);
}

// Every polygon made, and SearchSegInSubsector from here on
static void HWR_TJoinStop(void)
{
	size_t l;

	if (!tj.polys)
		return;
	for (l = 0; l < addsubsector; l++)
		HWR_TJoinMake(l);
	TJ_FREE(tj.polys);
	tj.polys = NULL;
}

// Polygon q gets its sides; false when there is no memory for them
static boolean HWR_TJoinStart(tjpoly_t *t, const poly_t *q)
{
	const INT32 m = q->numpts;
	INT32 c;

	t->sides = TJ_CALLOC(m, sizeof (*t->sides));
	if (!t->sides)
		return false;
	for (c = 0; c < m; c++)
	{
		tjside_t *s = &t->sides[c];
		const polyvertex_t *a = &q->pts[c], *b = &q->pts[(c+1 == m) ? 0 : c+1];

		s->xlo = s->xhi = a->x;
		s->ylo = s->yhi = a->y;
		HWR_TJoinBox(s, b);
		s->first = -1;
	}
	t->numpts = m;
	return true;
}

// Puts p on side c after its point after (-1: after its corner); false when
// there is no memory for it
static boolean HWR_TJoinPut(tjpoly_t *t, INT32 c, INT32 after, const polyvertex_t *p)
{
	tjside_t *s = &t->sides[c];
	tjpoint_t *n;

	if (s->num == s->alloc)
	{
		const INT32 newalloc = s->alloc ? s->alloc*2 : 4;
		tjpoint_t *more = TJ_REALLOC(s->pts, newalloc * sizeof (*more));

		if (!more)
			return false;
		s->pts = more;
		s->alloc = newalloc;
	}
	n = &s->pts[s->num];
	n->v = *p;
	if (after < 0)
	{
		n->next = s->first;
		s->first = s->num;
	}
	else
	{
		n->next = s->pts[after].next;
		s->pts[after].next = s->num;
	}
	s->num++;
	HWR_TJoinBox(s, p);
	t->numpts++;
	numsplitpoly++;
	return true;
}

// What SearchSegInSubsector(b, p, subsector l's polygon) does
static void HWR_TJoinSearch(size_t b, polyvertex_t *p, size_t l)
{
	poly_t *q = extrasubsectors[b].planepoly;
	tjpoly_t *t;
	INT32 m, c, after = -1, side = -1;

	if (!tj.polys)
	{
		SearchSegInSubsector((INT32)b, p, extrasubsectors[l].planepoly);
		return;
	}
	if (q == extrasubsectors[l].planepoly || !q)
		return;

	t = &tj.polys[b];
	m = q->numpts;
	if (!t->sides)
	{
		for (c = 0; c < m; c++)
			if (HWR_TJoinOn(p, &q->pts[c], &q->pts[(c+1 == m) ? 0 : c+1]))
				break;
		if (c == m)
			return;
		side = c;
		if (!HWR_TJoinStart(t, q))
			side = -2;
	}
	else
	{
		tjside_t *const last = &t->sides[m-1];
		INT32 i;

		// the last side's points come first, up to corner 0
		if (last->num && HWR_TJoinNear(last, p))
			for (i = last->first; i >= 0; i = last->pts[i].next)
			{
				const INT32 n = last->pts[i].next;

				if (HWR_TJoinOn(p, &last->pts[i].v, (n >= 0) ? &last->pts[n].v : &q->pts[0]))
				{
					side = m-1;
					after = i;
					break;
				}
			}
		for (c = 0; side == -1 && c < m-1; c++)
		{
			tjside_t *s = &t->sides[c];
			polyvertex_t *a = &q->pts[c];

			if (!HWR_TJoinNear(s, p))
				continue;
			for (i = s->first, after = -1;; after = i, i = s->pts[i].next)
			{
				polyvertex_t *z = (i >= 0) ? &s->pts[i].v : &q->pts[c+1];

				if (HWR_TJoinOn(p, a, z))
				{
					side = c;
					break;
				}
				if (i < 0)
					break;
				a = z;
			}
		}
		// then the last corner to what comes first
		if (side == -1 && HWR_TJoinNear(last, p)
			&& HWR_TJoinOn(p, &q->pts[m-1], (last->first >= 0) ? &last->pts[last->first].v : &q->pts[0]))
		{
			side = m-1;
			after = -1;
		}
		if (side == -1)
			return;
	}

	if (side >= 0 && HWR_TJoinPut(t, side, after, p))
		return;

	// No memory: the polygons as they are, and on the old way
	HWR_TJoinStop();
	SearchSegInSubsector((INT32)b, p, extrasubsectors[l].planepoly);
}

// Subsector l's corners, in order; false when it has no polygon. They do
// not change while they are gone through: nothing is put on l's own polygon
// then.
static boolean HWR_TJoinPoints(size_t l, polyvertex_t **pts, INT32 *num)
{
	poly_t *p = extrasubsectors[l].planepoly;

	if (!p)
		return false;
	if (tj.polys && tj.polys[l].sides)
	{
		const tjpoly_t *t = &tj.polys[l];

		if (t->numpts > tj.flatalloc)
		{
			polyvertex_t *more = TJ_REALLOC(tj.flat, t->numpts * sizeof (*more));

			if (more)
			{
				tj.flat = more;
				tj.flatalloc = t->numpts;
			}
		}
		if (t->numpts <= tj.flatalloc)
		{
			HWR_TJoinOrder(t, p, tj.flat);
			*pts = tj.flat;
			*num = t->numpts;
			return true;
		}
		HWR_TJoinStop(); // (no memory)
		p = extrasubsectors[l].planepoly;
	}
	*pts = p->pts;
	*num = p->numpts;
	return true;
}

// SearchSegInBSP goes down the level's tree from its root for every corner
// of every floor polygon, comparing the corner with two boxes at every node
// on its way: a hundred nodes a corner, 80000 corners on the biggest
// level, and four fifths of the 1.3 s its polygons took to make (the
// thirty-first build's map 40: 0.9 s, in a load that someone else's server
// does not wait for).
//
// Which subsectors a corner gets to depends only on where it is: it gets to
// one when it is inside the boxes of every node on the way there, which is
// to say inside the part all of those boxes have in common. That part is
// worked out once for every subsector (HWR_ListReaches, in the order the
// tree is gone down), the subsectors are put in a grid by it, and a corner
// is compared with the ones in its square only: the same subsectors in the
// same order as the tree gave, so the same polygons come out.
typedef struct
{
	float xlo, xhi, ylo, yhi; // a point gets here when it is inside this (edges count)
	INT32 subsector;
} treach_t;

static struct
{
	treach_t *reaches;
	size_t num, alloc;
	boolean failed; // no memory
} tr;

static void HWR_ListReaches(INT32 bspnum, float xlo, float xhi, float ylo, float yhi)
{
	INT32 c;

	if (tr.failed)
		return;

	if (bspnum & NF_SUBSECTOR)
	{
		if (bspnum == -1)
			return;

		if (tr.num >= tr.alloc)
		{
			const size_t newalloc = tr.alloc ? tr.alloc*2 : 4096;
			treach_t *more = realloc(tr.reaches, newalloc * sizeof (*more));

			if (!more)
			{
				tr.failed = true;
				return;
			}
			tr.reaches = more;
			tr.alloc = newalloc;
		}
		tr.reaches[tr.num].xlo = xlo;
		tr.reaches[tr.num].xhi = xhi;
		tr.reaches[tr.num].ylo = ylo;
		tr.reaches[tr.num].yhi = yhi;
		tr.reaches[tr.num].subsector = bspnum & ~NF_SUBSECTOR;
		tr.num++;
		return;
	}

	for (c = 0; c < 2; c++)
	{
		// (the four numbers SearchSegInBSP compares a point with, to the bit)
		const float bottom = FIXED_TO_FLOAT(nodes[bspnum].bbox[c][BOXBOTTOM])-MAXDIST;
		const float top    = FIXED_TO_FLOAT(nodes[bspnum].bbox[c][BOXTOP   ])+MAXDIST;
		const float left   = FIXED_TO_FLOAT(nodes[bspnum].bbox[c][BOXLEFT  ])-MAXDIST;
		const float right  = FIXED_TO_FLOAT(nodes[bspnum].bbox[c][BOXRIGHT ])+MAXDIST;

		HWR_ListReaches(nodes[bspnum].children[c],
			(left > xlo) ? left : xlo, (right < xhi) ? right : xhi,
			(bottom > ylo) ? bottom : ylo, (top < yhi) ? top : yhi);
	}
}

// Which square of the grid a coordinate is in. All that matters is that it
// never goes down when the coordinate goes up.
static inline INT32 HWR_ReachCell(float v, float origin, float percell, INT32 cells)
{
	const float t = (v - origin) * percell;

	if (!(t > 0.0f))
		return 0;
	if (t >= (float)(cells - 1))
		return cells - 1;
	return (INT32)t;
}

#define REACHGRID 128 // squares each way at the most
#define REACHCELL 64.0f // and how small they get
#define REACHMOST (4<<20) // entries; a level that needs more is done the old way
#define REACHFAR 3.0e38f // further than any point is

// Returns false if it could not be done this way (no memory): nothing has
// been changed then.
static boolean HWR_SolveTProblemByPlace(void)
{
	float x0 = 0, y0 = 0, x1 = 0, y1 = 0, cell, percell;
	INT32 gw, gh, cx, cy;
	UINT32 *first = NULL; // where each square's list begins in entries
	INT32 *entries = NULL;
	size_t i, total = 0;
	boolean any = false;
	size_t l;
	INT32 n;

	tr.reaches = NULL;
	tr.num = tr.alloc = 0;
	tr.failed = false;
	HWR_ListReaches((INT32)numnodes-1, -REACHFAR, REACHFAR, -REACHFAR, REACHFAR);
	if (tr.failed)
	{
		free(tr.reaches);
		return false;
	}

	// the grid lies over all the places a point can get anywhere from
	for (i = 0; i < tr.num; i++)
	{
		const treach_t *r = &tr.reaches[i];

		if (r->xlo > r->xhi || r->ylo > r->yhi)
			continue; // (nothing gets here)
		if (!any || r->xlo < x0) x0 = r->xlo;
		if (!any || r->xhi > x1) x1 = r->xhi;
		if (!any || r->ylo < y0) y0 = r->ylo;
		if (!any || r->yhi > y1) y1 = r->yhi;
		any = true;
	}
	if (!any)
	{
		free(tr.reaches);
		return true; // no point gets to any subsector: nothing to do
	}

	cell = ((x1 - x0 > y1 - y0) ? x1 - x0 : y1 - y0) / REACHGRID;
	if (!(cell > REACHCELL))
		cell = REACHCELL;
	percell = 1.0f / cell;
	gw = (INT32)((x1 - x0) * percell) + 1;
	gh = (INT32)((y1 - y0) * percell) + 1;
	if (gw > 2*REACHGRID) gw = 2*REACHGRID;
	if (gh > 2*REACHGRID) gh = 2*REACHGRID;

	// how many subsectors each square has, then which
	first = calloc((size_t)gw*gh + 1, sizeof (*first));
	if (first)
	{
		for (i = 0; i < tr.num; i++)
		{
			const treach_t *r = &tr.reaches[i];
			INT32 cx0, cx1, cy0, cy1;

			if (r->xlo > r->xhi || r->ylo > r->yhi)
				continue;
			cx0 = HWR_ReachCell(r->xlo, x0, percell, gw);
			cx1 = HWR_ReachCell(r->xhi, x0, percell, gw);
			cy0 = HWR_ReachCell(r->ylo, y0, percell, gh);
			cy1 = HWR_ReachCell(r->yhi, y0, percell, gh);
			for (cy = cy0; cy <= cy1; cy++)
				for (cx = cx0; cx <= cx1; cx++)
					first[cy*gw + cx + 1]++;
			total += (size_t)(cx1 - cx0 + 1) * (cy1 - cy0 + 1);
		}
		if (total <= REACHMOST)
			entries = malloc((total ? total : 1) * sizeof (*entries));
	}
	if (!first || !entries)
	{
		free(first);
		free(tr.reaches);
		return false;
	}

	for (i = 1; i <= (size_t)gw*gh; i++)
		first[i] += first[i-1];
	// (first[c+1] is where square c's list ends; filling counts first[c] up
	// to there, and going through the subsectors in their order leaves each
	// list in that order)
	for (i = tr.num; i-- > 0;)
	{
		const treach_t *r = &tr.reaches[i];
		INT32 cx0, cx1, cy0, cy1;

		if (r->xlo > r->xhi || r->ylo > r->yhi)
			continue;
		cx0 = HWR_ReachCell(r->xlo, x0, percell, gw);
		cx1 = HWR_ReachCell(r->xhi, x0, percell, gw);
		cy0 = HWR_ReachCell(r->ylo, y0, percell, gh);
		cy1 = HWR_ReachCell(r->yhi, y0, percell, gh);
		for (cy = cy0; cy <= cy1; cy++)
			for (cx = cx0; cx <= cx1; cx++)
				entries[--first[cy*gw + cx + 1]] = (INT32)i;
	}
	// (now first[c+1] is where square c's list begins and first[c+2] where
	// it ends: every count was taken down to the start of its list)

	// (NULL, no memory: SearchSegInSubsector throughout)
	tj.polys = TJ_CALLOC(addsubsector ? addsubsector : 1, sizeof (*tj.polys));
	tj.flat = NULL;
	tj.flatalloc = 0;
	for (l = 0; l < addsubsector; l++)
	{
		polyvertex_t *pts;
		INT32 num;

		if (HWR_TJoinPoints(l, &pts, &num))
			for (n = 0; n < num; n++)
			{
				polyvertex_t *pt = &pts[n];
				const size_t c = (size_t)HWR_ReachCell(pt->y, y0, percell, gh)*gw + HWR_ReachCell(pt->x, x0, percell, gw);
				const size_t end = (c + 2 <= (size_t)gw*gh) ? first[c+2] : total;

				for (i = first[c+1]; i < end; i++)
				{
					const treach_t *r = &tr.reaches[entries[i]];

					if (r->ylo <= pt->y && r->yhi >= pt->y && r->xlo <= pt->x && r->xhi >= pt->x)
						HWR_TJoinSearch((size_t)r->subsector, pt, l);
				}
			}
	}
	HWR_TJoinStop(); // (the polygons made)
	TJ_FREE(tj.flat);
	tj.flat = NULL;

	free(entries);
	free(first);
	free(tr.reaches);
	return true;
}
#endif

// search for T-intersection problem
// BP : It can be mush more faster doing this at the same time of the splitpoly
// but we must use a different structure : polygone pointing on segs
// segs pointing on polygone and on vertex (too mush complicated, well not
// realy but i am soo lasy), the methode discibed is also better for segs presition
static INT32 SolveTProblem(void)
{
	poly_t *p;
	INT32 i;
	size_t l;

	if (cv_grsolvetjoin.value == 0)
		return 0;

	CONS_Debug(DBG_RENDER, "Solving T-joins. This may take a while. Please wait...\n");

	numsplitpoly = 0;

#ifdef WIIFASTLOAD
	if (HWR_SolveTProblemByPlace())
		return numsplitpoly;
#endif

	for (l = 0; l < addsubsector; l++)
	{
		p = extrasubsectors[l].planepoly;
		if (p)
			for (i = 0; i < p->numpts; i++)
				SearchSegInBSP((INT32)numnodes-1, &p->pts[i], p);
	}
	//CONS_Debug(DBG_RENDER, "numsplitpoly %d\n", numsplitpoly);
	return numsplitpoly;
}

#define NEARDIST (0.75f)
#define MYMAX    (10000000000000.0f)

/* Adjust true segs (from the segs lump) to be exactely the same as
 * plane polygone segs
 * This also convert fixed_t point of segs in float (in moste case
 * it share the same vertice
 */
static void AdjustSegs(void)
{
	size_t i, count;
	INT32 j;
	seg_t *lseg;
	poly_t *p;
	INT32 v1found = 0, v2found = 0;
	float nearv1, nearv2;

	for (i = 0; i < numsubsectors; i++)
	{
		count = subsectors[i].numlines;
		lseg = &segs[subsectors[i].firstline];
		p = extrasubsectors[i].planepoly;
		//if (!p)
			//continue;
		for (; count--; lseg++)
		{
			float distv1,distv2,tmp;
			nearv1 = nearv2 = MYMAX;

#ifdef POLYOBJECTS
			// Don't touch polyobject segs. We'll compensate
			// for this when we go about drawing them.
			if (lseg->polyseg)
				continue;
#endif

			if (p) {
				for (j = 0; j < p->numpts; j++)
				{
					distv1 = p->pts[j].x - FIXED_TO_FLOAT(lseg->v1->x);
					tmp    = p->pts[j].y - FIXED_TO_FLOAT(lseg->v1->y);
					distv1 = distv1*distv1+tmp*tmp;
					if (distv1 <= nearv1)
					{
						v1found = j;
						nearv1 = distv1;
					}
					// the same with v2
					distv2 = p->pts[j].x - FIXED_TO_FLOAT(lseg->v2->x);
					tmp    = p->pts[j].y - FIXED_TO_FLOAT(lseg->v2->y);
					distv2 = distv2*distv2+tmp*tmp;
					if (distv2 <= nearv2)
					{
						v2found = j;
						nearv2 = distv2;
					}
				}
			}
			if (p && nearv1 <= NEARDIST*NEARDIST)
				// share vertice with segs
				lseg->pv1 = &(p->pts[v1found]);
			else
			{
				// BP: here we can do better, using PointInSeg and compute
				// the right point position also split a polygone side to
				// solve a T-intersection, but too mush work

				// convert fixed vertex to float vertex
				polyvertex_t *pv = HWR_AllocVertex();
				pv->x = FIXED_TO_FLOAT(lseg->v1->x);
				pv->y = FIXED_TO_FLOAT(lseg->v1->y);
				lseg->pv1 = pv;
			}
			if (p && nearv2 <= NEARDIST*NEARDIST)
				lseg->pv2 = &(p->pts[v2found]);
			else
			{
				polyvertex_t *pv = HWR_AllocVertex();
				pv->x = FIXED_TO_FLOAT(lseg->v2->x);
				pv->y = FIXED_TO_FLOAT(lseg->v2->y);
				lseg->pv2 = pv;
			}

			// recompute length
			{
				float x,y;
				x = ((polyvertex_t *)lseg->pv2)->x - ((polyvertex_t *)lseg->pv1)->x
					+ FIXED_TO_FLOAT(FRACUNIT/2);
				y = ((polyvertex_t *)lseg->pv2)->y - ((polyvertex_t *)lseg->pv1)->y
					+ FIXED_TO_FLOAT(FRACUNIT/2);
				lseg->flength = (float)hypot(x, y);
				// BP: debug see this kind of segs
				//if (nearv2 > NEARDIST*NEARDIST || nearv1 > NEARDIST*NEARDIST)
				//    lseg->length = 1;
			}
		}
	}
}


// call this routine after the BSP of a Doom wad file is loaded,
// and it will generate all the convex polys for the hardware renderer
void HWR_CreatePlanePolygons(INT32 bspnum)
{
	poly_t *rootp;
	polyvertex_t *rootpv;
	size_t i;
	fixed_t rootbbox[4];

	CONS_Debug(DBG_RENDER, "Creating polygons, please wait...\n");
#ifdef HWR_LOADING_SCREEN
	ls_count = ls_percent = 0; // reset the loading status
	CON_Drawer(); //let the user know what we are doing
	I_FinishUpdate(); // page flip or blit buffer
#endif

	// find min/max boundaries of map
	//CONS_Debug(DBG_RENDER, "Looking for boundaries of map...\n");
	M_ClearBox(rootbbox);
	for (i = 0;i < numvertexes; i++)
		M_AddToBox(rootbbox, vertexes[i].x, vertexes[i].y);

	//CONS_Debug(DBG_RENDER, "Generating subsector polygons... %d subsectors\n", numsubsectors);

	HWR_FreeExtraSubsectors();
	// allocate extra data for each subsector present in map
	totsubsectors = numsubsectors + NEWSUBSECTORS;
#if defined (_WII) && defined (GEKKO)
	// (one piece for the whole level, which may go outside the heap when
	// the heap has none that long: z_zone.c, Z_WiiLibMalloc)
	extrasubsectors = Z_WiiLibCalloc(totsubsectors, sizeof (*extrasubsectors));
#else
	extrasubsectors = calloc(totsubsectors, sizeof (*extrasubsectors));
#endif
	if (extrasubsectors == NULL)
		I_Error("couldn't malloc extrasubsectors totsubsectors %s\n", sizeu1(totsubsectors));

	// allocate table for back to front drawing of subsectors
	/*gr_drawsubsectors = (INT16 *)malloc(sizeof (*gr_drawsubsectors) * totsubsectors);
	if (!gr_drawsubsectors)
		I_Error("couldn't malloc gr_drawsubsectors\n");*/

	// number of the first new subsector that might be added
	addsubsector = numsubsectors;

	// construct the initial convex poly that encloses the full map
	rootp = HWR_AllocPoly(4);
	rootpv = rootp->pts;

	rootpv->x = FIXED_TO_FLOAT(rootbbox[BOXLEFT  ]);
	rootpv->y = FIXED_TO_FLOAT(rootbbox[BOXBOTTOM]);  //lr
	rootpv++;
	rootpv->x = FIXED_TO_FLOAT(rootbbox[BOXLEFT  ]);
	rootpv->y = FIXED_TO_FLOAT(rootbbox[BOXTOP   ]);  //ur
	rootpv++;
	rootpv->x = FIXED_TO_FLOAT(rootbbox[BOXRIGHT ]);
	rootpv->y = FIXED_TO_FLOAT(rootbbox[BOXTOP   ]);  //ul
	rootpv++;
	rootpv->x = FIXED_TO_FLOAT(rootbbox[BOXRIGHT ]);
	rootpv->y = FIXED_TO_FLOAT(rootbbox[BOXBOTTOM]);  //ll
	rootpv++;

	WalkBSPNode(bspnum, rootp, NULL,rootbbox);

	i = SolveTProblem();
	//CONS_Debug(DBG_RENDER, "%d point divides a polygon line\n",i);
	AdjustSegs();

	//debug debug..
	//if (nobackpoly)
	//    CONS_Debug(DBG_RENDER, "no back polygon %u times\n",nobackpoly);
	//"(should happen only with the deep water trick)"
	//if (skipcut)
	//    CONS_Debug(DBG_RENDER, "%u cuts were skipped because of only one point\n",skipcut);

	//CONS_Debug(DBG_RENDER, "done: %u total subsector convex polygons\n", totalsubsecpolys);
#ifdef _WII
	HWR_WiiWorldCacheReset(); // (hw_main.c: what was kept of the level before is of no use)
#endif
}

#endif //HWRENDER
