// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Wii GX driver for the hardware renderer
///
///	Does what r_opengl.c does for the PC, with the fixed function GX
///	pipeline: no shaders, one TEV stage for nearly everything.
///	The game keeps drawing in its own 320 pixel wide mode, the driver
///	stretches that onto the whole EFB, so the 3D view comes out at the
///	full resolution of the TV mode.

#if defined (_WII) && defined (HWRENDER)

#include <math.h>
#include <float.h>
#include <malloc.h>
#include <string.h>

#include "../doomdef.h"
#include "../tables.h"
#include "../z_zone.h"
#include "hw_drv.h"
#include "hw_main.h"
#include "r_gx.h"
#include "../i_system.h"
#include "../sdl/wiidl.h"
#ifdef GXPROF
#include "../i_sound.h" // I_SoundLateReport
#include "../s_sound.h" // S_WantedSfxReport
#include "../d_clisrv.h" // NetWaitReport
#endif
#ifdef GXDIAG
#include "../i_time.h"
#include "../r_fps.h"
#include "../r_main.h"
#endif

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#ifdef GXPROF
#include "../p_tick.h" // leveltime
#include "../g_state.h" // gamestate
#endif

// ==========================================================================
//                                                                  CONSTANTS
// ==========================================================================

#define ASPECT_RATIO       (1.0f)
#define FAR_CLIPPING_PLANE 32768.0f

// GX can't sample anything bigger
#define MAXTEXSIZE 1024

// how many sizes later than GX would a texture's smaller copies come in
#define MIPLODBIAS (-1.0f)

// every paletted texture goes through this one
#define GAMETLUT GX_TLUT0

// what the one TEV stage does
enum
{
	TEV_NONE = -1,
	TEV_MODULATE, // texture * colour
	TEV_REPLACE,  // texture
	TEV_PASSCLR,  // colour
};

// which attributes a vertex is sent with
enum
{
	VTX_NONE = -1,
	VTX_POS,
	VTX_POS_TEX,
	VTX_POS_CLR_TEX,
};

// ==========================================================================
//                                                                    GLOBALS
// ==========================================================================

// a texture in the format GX wants it, FTextureInfo.downloaded points at one
typedef struct
{
	GXTexObj obj;
	void *data;
	size_t size;
	UINT8 wraps, wrapt; // what the texture asked for
	UINT8 curwraps, curwrapt; // what obj is set to
	UINT8 compressed; // CMPR, its colours are the palette's when it was made
	UINT8 levels; // 1, or that many sizes of it with the smaller copies
	UINT8 world; // a wall's, a floor's or the sky's: what Texture Filter is for
	UINT32 seen; // the frame it was last asked for in
} gxtex_t;

// compressed textures made (GXDrv_TileCmpr) since the log was last told
static struct
{
	UINT32 count, bytes, saved; // textures, their bytes, bytes less than paletted
	u64 ticks, most; // time taken compressing them, and for the longest
	UINT32 holes; // asked to be compressed, made paletted as they have holes
	UINT32 coarse; // and as they came out too far from the palette's colours
} cmprmade;

// Mean squared error a channel (against the palette's colours, 0-255) over
// which a compressed texture is not used: about 26 dB
#define CMPRWORST 160

// The textures have memory of their own, off the top of MEM2: they go with
// the level, and in the heap what they gave back lay in thousands of pieces
// between the little headers the game makes along with them, which stay
// (the twenty-second build ended with eleven megabytes free and no piece of
// 256 KB). A texture lies in it behind its gxtex_t. What a big level has
// too much of for its own memory comes here as well (GXDrv_LevelAlloc), so
// it is a heap of sdl/wiidl.c's: tens of thousands of small blocks among
// the textures are nothing a walk from block to block can find room in.
//
// 24 MB: with the sounds' 12 that leaves the heap some 20 MB when a level
// is loaded, of which a level, its music and the rest took 10 in the
// twenty-second build's log. The heaviest levels have more textures than
// this; what does not fit goes into the heap as all of them did before,
// as long as that has TEXHEAP_KEEPFREE left.
// Since the thirty-eighth build 1.5 MB of those 24 are what textures are made
// from and in (z_zone.c, PASSINGMEM_SIZE), out of the part for the level.
#define TEXPOOL_SIZE ((22u<<20) + (512u<<10))
// Two parts, by how long what is in them lasts. The patches that are drawn
// as they are (the HUD, the items, most sprites) are the same in every level
// and stay from one to the next; the walls, the floors, the sprites in
// someone's colours and what a big level allocates beyond its own memory
// all go when the level does. In one heap the level's big blocks found no
// room between the textures that had stayed without pushing nearly all of
// them out (a PC run of the biggest map's tables said so). Each kind goes
// to its own part first and to the other one when that is full.
#define TEXPOOL_KEPT (11u<<20)
#define TEXPOOL_LEAVE (12u<<20) // what MEM2 must still have for the heap after it
#define TEXHEAP_KEEPFREE (6u<<20)
#define TEXHEAD 64

typedef char gxtex_fits_its_head[(sizeof (gxtex_t) <= TEXHEAD) ? 1 : -1];

void *I_WiiTakeMEM2(unsigned int size, unsigned int leave); // sdl/i_wii.c

enum
{
	TEXPART_LEVEL, // what goes when the level does
	TEXPART_KEPT,  // the textures that stay
	TEXPARTS,
	TEXPART_ANY = TEXPARTS // (for the functions that let go of textures)
};

static struct
{
	UINT8 *base; // NULL when there is none
	size_t size, used; // bytes of it, and bytes of it that are taken
	struct
	{
		void *heap; // what sdl/wiidl.c knows it as
		UINT8 *base;
		size_t size, used;
	} part[TEXPARTS];
} texpool;
static UINT32 texframe = 0; // counts the frames that were shown
static size_t texoutside = 0; // bytes of textures that are in the heap
static size_t textaken = 0; // bytes of all the textures there are (GXDrv_GetTextureUsed)
static size_t texlevel = 0; // bytes of the pool that are not textures, see GXDrv_LevelAlloc
// let go of to make room for others, since they were last all let go of
static UINT32 texdropped = 0, texdroppedbytes = 0;

// a copy of the screen
typedef struct
{
	GXTexObj obj;
	void *data;
	size_t size;
	UINT16 width, height;
	boolean valid;
} gxscreen_t;

static GXRModeObj *rmode = NULL;

// The TV shows a field fifty or sixty times a second, and a picture that is
// handed over (VIDEO_SetNextFramebuffer) goes out with the field that begins
// next. There are three buffers: the one on the TV, the one handed over for
// the next field, and one that waits for the field after that, which the
// video interrupt hands over when the next one has gone out
// (GXDrv_Retrace). A picture is copied into a buffer that is none of those.
//
// Every pass of the main loop begins in a field of its own and takes the
// begin of that field for the game's time (GXDrv_SinceField, i_time.c), and
// its picture goes out two fields after it, never sooner: what moves does so
// in even steps. A pass that runs a tic of the game can take more than a
// field, one that does not takes much less: with the picture before it
// waiting in the third buffer, the long one is still on time, and the short
// one after it makes the time up. Up to the fortieth build there were two
// buffers and the picture went out a field after its time: the passes that
// ran a tic were often late, a picture on two fields each time (MAP28,
// MAP40 and MAP32 of the fortieth build's log, though the passes took 10-11
// ms of a field's 16.7 on average). The cost is a field more between the
// controller and the TV.
#define NUMXFB 3
static void *xfb[NUMXFB];
static INT32 xfb_last = -1; // what the last picture was copied into (with vi_dead)
// (written by the video interrupt and with it held off: -1 for none)
static volatile INT32 xfb_shown = -1, xfb_next = -1, xfb_queued = -1;
static volatile u32 xfb_gamefield[NUMXFB]; // the field whose begin is the game's time in each
static volatile u32 shown_since = 0; // the field the one on the TV went on with

static volatile u32 vi_fields = 0; // fields begun since the driver started
static volatile u32 vi_tick = 0; // gettick() when the last one did
static volatile u32 vi_period = 0; // and how long after the one before
static VIRetraceCallback vi_chain = NULL;
static boolean vi_dead = false; // they stopped coming, nothing waits for them any more

static u32 pass_field = 0; // the field whose begin the game's time was taken from last

// What the video interrupt saw go on the TV, for GXDrv_FinishUpdate: how many
// fields the picture before was on, and how many after its game time the
// one that went on did (two when it was on time)
#define PICLOG 16
static volatile UINT8 piclog_fields[PICLOG], piclog_lag[PICLOG];
static volatile u32 piclog_in = 0, piclog_out = 0;

// How many fields each of the last pictures was on, for the frame rate the
// game shows in its corner (GXDrv_PicturesPerSecond)
#define SHOWNPICS 32
static UINT8 shownpics[SHOWNPICS];
static UINT32 shownnext = 0, shownhave = 0;

#ifdef GXPROF
static UINT32 prof_passes[2]; // passes that began in a field at once, and that waited for one
static UINT32 prof_flipwaits; // pictures that had to wait for a buffer to copy into
static UINT32 prof_handed[2]; // pictures handed over at once, and put in the third buffer
#endif

// where the game's screen sits in the EFB
static INT32 scr_x = 0, scr_y = 0, scr_w = 640, scr_h = 480;
static float scr_scale = 2.0f;
static INT32 game_w = 320, game_h = 240;

// the part of it being drawn to, in EFB pixels
static INT32 clip_x = 0, clip_y = 0, clip_w = 640, clip_h = 480;

static float fov = 90.0f;
static float near_clipping_plane = NZCLIP_PLANE;
static Mtx cur_modelview;
static Mtx44 cur_projection;

static FBITFIELD cur_polyflags = 0xffffffff;
static GXColor cur_polycolor = {255, 255, 255, 255};
static GXColor cur_matcolor;
static boolean matcolor_valid = false;
static INT32 cur_tev = TEV_NONE;
static INT32 cur_vtx = VTX_NONE;

static FTextureInfo *gr_cachetail = NULL;
static FTextureInfo *gr_cachehead = NULL;
static gxtex_t *bound_tex = NULL; // what SetTexture chose
static gxtex_t *loaded_tex = NULL; // what GX has in GX_TEXMAP0

// Video Options > OpenGL > Texture Filter and Anisotropic (gr_filtermode,
// gr_anisotropicmode, hw_main.c), for walls, floors and the sky only: the
// HUD and the sprites stay sharp. GXDrv_TexFilter.
static INT32 texfiltermode = HWD_SET_TEXTUREFILTER_POINTSAMPLED;
static INT32 texaniso = 1;

static u16 gametlut[256] ATTRIBUTE_ALIGN(32);
static GXTlutObj gametlutobj;
static boolean tlut_dirty = true;

// the same colours as they were given, and the way back from a colour to one of them
static UINT8 gamepalette[256][3];
static UINT8 *nearestcolor = NULL; // by 5 bits each of red, green and blue
static boolean nearest_dirty = true;
static boolean precaching = false; // a level's textures are being made before it starts
static boolean precachingown = false; // and they are its own ones, not the list's
static UINT32 texmadecount = 0, texmadebytes = 0; // GXDrv_TexturesMade

static gxscreen_t screentexture, startwipe, endwipe;

static const GXColor gx_white = {255, 255, 255, 255};

#ifdef GXDIAG
enum
{
	DIAG_NORMAL,    // as it is meant to be
	DIAG_NOZTEST,   // nothing in the view is tested against the depth buffer
	DIAG_FLAT,      // and no textures or alpha test either, a colour for each texture
	DIAG_MODES
};
#define DIAG_SECONDS 6 // each one's turn

static INT32 diag_mode = DIAG_NORMAL;
static boolean diag_inview = false; // from a view's depth clear to its last polygon
static boolean diag_sampling = false; // this view goes into the log
static boolean diag_seen = false;
static tic_t diag_start = 0, diag_lastview = 0, diag_lastsample = 0;
static UINT32 diag_clearz[3];

static struct
{
	UINT32 polys, verts, badverts;
	UINT32 ztest, zwrite, notex, sky;
	UINT8 minalpha;
} diag_count;

static struct
{
	UINT32 made, noroom, nosource;
} diag_tex;

#define DIAG_NOZTEST_NOW (diag_inview && diag_mode >= DIAG_NOZTEST)
#define DIAG_FLAT_NOW (diag_inview && diag_mode == DIAG_FLAT)
#else
#define DIAG_NOZTEST_NOW false
#define DIAG_FLAT_NOW false
#endif

#ifdef GXPROF
// the graphics chip counts two things at a time, these take turns
static const struct
{
	u32 perf0, perf1;
} prof_gpmodes[] =
{
	{GX_PERF0_XF_WAIT_IN, GX_PERF1_CLOCKS},
	{GX_PERF0_XF_WAIT_OUT, GX_PERF1_TX_MEMSTALL},
	{GX_PERF0_TRIANGLES, GX_PERF1_TEXELS},
	{GX_PERF0_VERTICES, GX_PERF1_TC_MISS},
};
#define PROF_GPMODES 4
#define PROF_GPTURN 32 // frames each
// Its clocks in a microsecond, taking them to be the chip's 243 MHz. The
// clocks counted for a whole frame are in the log to check that against.
#define PROF_GPCLOCK 243

// how many frames were this long or shorter, in microseconds, and the rest
// (a field of a 60 Hz TV is 16.7 ms)
static const UINT32 prof_spread[] = {17500, 25000, 34500, 51000};
#define PROF_SPREAD 5
// and how many of the TV's fields a picture stayed on, none to four or more
#define PROF_FIELDS 5

// The frames are also looked at this many in a row, to keep the sums of the
// slowest such stretch: what a level is like at its worst.
#define PROF_STRETCH 35

typedef struct
{
	UINT32 frames;
	tic_t tic; // of the level, when it began
	u64 length;
	u64 ticks[GXPROF_SECTIONS];
	UINT32 polys;
	u64 parts[GXPARTS]; // the drawing's parts
	UINT32 partpolys[GXPARTS];
	UINT32 counts[GXCOUNTS];
} profstretch_t;

// A frame longer than this many microseconds is felt as a stop. The first
// so many of a level are kept one by one, with what was loaded in them.
#define PROF_LONGFRAME 45000
#define PROF_LONGFRAMES 48

typedef struct
{
	tic_t tic; // of the level
	UINT32 length;
	UINT32 us[GXPROF_SECTIONS];
	UINT32 reads, readsize; // lumps from the card, and their bytes
	UINT32 sounds, textures;
	char sound[8]; // the last of those sounds
	// where the game was seen to be while it lasted (i_system.h)
	unsigned int numsamples, samples[WIISAMPLER_MAX*WIISAMPLER_WORDS];
} proflong_t;

static struct
{
	INT32 map;
	UINT32 frames;
	u64 length; // of all of them, in ticks
	UINT32 longest; // microseconds
	UINT32 spread[PROF_SPREAD];
	UINT32 fields[PROF_FIELDS];
	UINT32 passes[2], flipwaits, handed[2];
	UINT32 lag[PROF_FIELDS]; // pictures that went on the TV that many fields after their game time
	u64 ticks[GXPROF_SECTIONS];
	UINT32 polys, verts, texloads;
	u64 parts[GXPARTS]; // the drawing's parts (GXDrv_ProfPart)
	UINT32 partpolys[GXPARTS];
	u64 counts[GXCOUNTS]; // what the walk did (gxprof_count)
	UINT32 latetex, latetexsize; // textures that were made after the level had started
	UINT32 reads, readsize, sounds; // what was loaded while it ran
	UINT32 inwall; // views drawn with the camera inside a wall
	UINT32 setback, setbackmost; // passes whose clock was the begin of their field, and how far back that was
	u64 setbacksum; // (microseconds)
	profstretch_t slowest;
	UINT32 numlong; // all the long frames, kept or not
	proflong_t longframes[PROF_LONGFRAMES];
	struct
	{
		UINT32 frames;
		u64 count[2];
	} gp[PROF_GPMODES];
} prof;

static profstretch_t prof_stretch; // the one being counted

// The results and the vote between two races have no view, and none of the
// above counts them. The thirty-seventh build's user saw the game stop for
// a moment on a vote screen and the log had nothing from there; so their
// frames are counted on their own, and the long ones kept as above (their
// "tic" is the milliseconds since that screen began). A screen with little
// on it shows a shorter stop, so a frame is long there from this on.
#define PROF_BETWEENLONG 30000
#define PROF_BETWEENKEPT 16

static struct
{
	UINT32 frames[2]; // the results, the vote
	u64 length[2];
	UINT32 longest;
	UINT32 spread[PROF_SPREAD];
	UINT32 reads, readsize, sounds, textures;
	UINT32 numlong;
	proflong_t longframes[PROF_BETWEENKEPT];
	UINT8 screen[PROF_BETWEENKEPT]; // 0 the results, 1 the vote
} profbetween;

static INT32 prof_betweenscreen = -1; // the screen the last frame was on, -1 for none of those
static u64 prof_betweensince = 0; // when it began
static u64 prof_lastany = 0; // when the last frame of any kind was finished, 0 after a level was loaded

// the frame being made
static u64 prof_frameticks[GXPROF_SECTIONS];
// The drawing's time split in parts: the time and polygons of each part of
// the frame being made, the part it is in and since when. Read first when a
// level runs slow: which part grew. (gettime is the time base register,
// about ten of these a frame.)
static u64 part_frameticks[GXPARTS];
static UINT32 part_framepolys[GXPARTS];
static INT32 part_cur = GXPART_REST;
static u64 part_start = 0;
UINT32 gxprof_count[GXCOUNTS];
static UINT32 prof_framepolys = 0, prof_frameverts = 0, prof_frametexloads = 0;
static UINT32 prof_framereads = 0, prof_framereadsize = 0, prof_framesounds = 0, prof_frametextures = 0;
static char prof_framesound[8] = "";
static boolean prof_frameview = false; // a view was drawn in it

static INT32 prof_section = GXPROF_OTHER;
static u64 prof_sectionstart = 0;
static u64 prof_lastframe = 0; // when the one before was finished, 0 if that one doesn't count
static INT32 prof_gpmode = -1;
static UINT32 prof_gpturn = 0;
static boolean prof_gpfresh = true; // the chip was told what to count during this frame
#endif

// ==========================================================================
//                                                                   MATRICES
// ==========================================================================

static void Mtx_Identity(Mtx m)
{
	memset(m, 0, sizeof (Mtx));
	m[0][0] = m[1][1] = m[2][2] = 1.0f;
}

// out = a * b, out can't be one of them
static void Mtx_Multiply(Mtx a, Mtx b, Mtx out)
{
	INT32 i, j;
	for (i = 0; i < 3; i++)
	{
		for (j = 0; j < 4; j++)
			out[i][j] = a[i][0]*b[0][j] + a[i][1]*b[1][j] + a[i][2]*b[2][j];
		out[i][3] += a[i][3];
	}
}

static void Mtx_Scale(Mtx m, float x, float y, float z)
{
	memset(m, 0, sizeof (Mtx));
	m[0][0] = x;
	m[1][1] = y;
	m[2][2] = z;
}

static void Mtx_Translate(Mtx m, float x, float y, float z)
{
	Mtx_Identity(m);
	m[0][3] = x;
	m[1][3] = y;
	m[2][3] = z;
}

static void Mtx_RotateX(Mtx m, float degrees)
{
	const float s = sinf(degrees * (float)(M_PI/180.0)), c = cosf(degrees * (float)(M_PI/180.0));
	Mtx_Identity(m);
	m[1][1] = c; m[1][2] = -s;
	m[2][1] = s; m[2][2] = c;
}

static void Mtx_RotateY(Mtx m, float degrees)
{
	const float s = sinf(degrees * (float)(M_PI/180.0)), c = cosf(degrees * (float)(M_PI/180.0));
	Mtx_Identity(m);
	m[0][0] = c; m[0][2] = s;
	m[2][0] = -s; m[2][2] = c;
}

// Same picture as the PC driver's GLPerspective, with the depth range GX
// wants (-w to 0). shear is how far down the view is slid, for y-shearing.
static void GXDrv_Perspective(float fovy, float aspect, float shear)
{
	// a touch closer than asked, things get drawn right on the near plane
	const float zNear = near_clipping_plane * 0.99f;
	const float zFar = FAR_CLIPPING_PLANE;
	const float radians = fovy / 2.0f * (float)(M_PI/180.0);
	const float sine = sinf(radians);
	float cotangent;

	if (fabsf(sine) < 1.0E-6f || fabsf(aspect) < 1.0E-6f)
		return;
	cotangent = cosf(radians) / sine;

	memset(cur_projection, 0, sizeof (cur_projection));
	cur_projection[0][0] = cotangent / aspect;
	cur_projection[1][1] = cotangent;
	cur_projection[1][2] = shear;
	cur_projection[2][2] = -zNear / (zFar - zNear);
	cur_projection[2][3] = -(zFar * zNear) / (zFar - zNear);
	cur_projection[3][2] = -1.0f;
	GX_LoadProjectionMtx(cur_projection, GX_PERSPECTIVE);
}

// ==========================================================================
//                                                                      STATE
// ==========================================================================

static void GXDrv_SetVtx(INT32 vtx)
{
	if (cur_vtx == vtx)
		return;
	cur_vtx = vtx;

	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	if (vtx == VTX_POS_CLR_TEX)
		GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	if (vtx != VTX_POS)
		GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
}

static void GXDrv_SetTev(INT32 tev)
{
	if (cur_tev == tev)
		return;
	cur_tev = tev;

	if (tev == TEV_PASSCLR)
	{
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
		GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	}
	else
	{
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
		GX_SetTevOp(GX_TEVSTAGE0, (tev == TEV_MODULATE) ? GX_MODULATE : GX_REPLACE);
	}
}

static void GXDrv_SetMatColor(GXColor color)
{
	if (matcolor_valid && !memcmp(&cur_matcolor, &color, sizeof (color)))
		return;
	cur_matcolor = color;
	matcolor_valid = true;
	GX_SetChanMatColor(GX_COLOR0A0, color);
}

static void GXDrv_LoadTlut(void)
{
	DCFlushRange(gametlut, sizeof (gametlut));
	GX_InitTlutObj(&gametlutobj, gametlut, GX_TL_RGB5A3, 256);
	GX_LoadTlut(&gametlutobj, GAMETLUT);
	tlut_dirty = false;
	loaded_tex = NULL;
}

static void GXDrv_BindTexture(gxtex_t *tex, FBITFIELD PolyFlags)
{
	UINT8 wraps = tex->wraps, wrapt = tex->wrapt;

	if (PolyFlags & PF_ForceWrapX)
		wraps = GX_REPEAT;
	if (PolyFlags & PF_RemoveYWrap)
		wrapt = GX_CLAMP;
	else if (PolyFlags & PF_ForceWrapY)
		wrapt = GX_REPEAT;

	if (tlut_dirty)
		GXDrv_LoadTlut();

	if (tex->curwraps != wraps || tex->curwrapt != wrapt)
	{
		GX_InitTexObjWrapMode(&tex->obj, wraps, wrapt);
		tex->curwraps = wraps;
		tex->curwrapt = wrapt;
		loaded_tex = NULL;
	}

	if (loaded_tex != tex)
	{
		GX_LoadTexObj(&tex->obj, GX_TEXMAP0);
		loaded_tex = tex;
#ifdef GXPROF
		prof_frametexloads++;
#endif
	}
}

// Everything a polygon drawn with these flags needs that SetBlend doesn't do
static void GXDrv_SetupPolygon(FBITFIELD PolyFlags)
{
	gxtex_t *tex = (PolyFlags & PF_NoTexture) ? NULL : bound_tex;

	GXDrv_SetVtx(VTX_POS_TEX);
#ifdef GXDIAG
	if (DIAG_FLAT_NOW)
	{
		const UINT32 hash = (UINT32)(size_t)tex * 2654435761U;
		GXColor color;

		color.r = (u8)(64 + ((hash >> 24) & 0x7f));
		color.g = (u8)(64 + ((hash >> 16) & 0x7f));
		color.b = (u8)(64 + ((hash >> 8) & 0x7f));
		color.a = (PolyFlags & PF_Modulated) ? cur_polycolor.a : 255;
		GXDrv_SetTev(TEV_PASSCLR);
		GXDrv_SetMatColor(color);
		return;
	}
#endif
	if (!tex)
	{
		GXDrv_SetTev(TEV_PASSCLR);
		GXDrv_SetMatColor((PolyFlags & PF_Modulated) ? cur_polycolor : gx_white);
		return;
	}

	if (PolyFlags & PF_Modulated)
	{
		GXDrv_SetTev(TEV_MODULATE);
		GXDrv_SetMatColor(cur_polycolor);
	}
	else
		GXDrv_SetTev(TEV_REPLACE);
	GXDrv_BindTexture(tex, PolyFlags);
}

// Make the next SetBlend and polygon send everything again
static void GXDrv_ForgetState(void)
{
	const FBITFIELD flags = cur_polyflags;

	cur_tev = TEV_NONE;
	cur_vtx = VTX_NONE;
	matcolor_valid = false;
	loaded_tex = NULL;

	cur_polyflags = ~flags;
	GXDrv_SetBlend(flags);
}

static void GXDrv_SetClip(void)
{
	GX_SetViewport((f32)clip_x, (f32)clip_y, (f32)clip_w, (f32)clip_h, 0.0f, 1.0f);
	GX_SetScissor((u32)clip_x, (u32)clip_y, (u32)clip_w, (u32)clip_h);
}

// Draw straight onto a rectangle of the EFB, corners at -1 and 1,
// whatever the game last set for a view. z is 0 (near) to -1 (far),
// nothing is tested against the depth buffer or written to it.
static void GXDrv_Begin2D(INT32 x, INT32 y, INT32 w, INT32 h)
{
	Mtx44 ortho;
	Mtx identity;

	memset(ortho, 0, sizeof (ortho));
	ortho[0][0] = 1.0f;
	ortho[1][1] = 1.0f;
	ortho[2][2] = -1.0f;
	ortho[2][3] = -1.0f;
	ortho[3][3] = 1.0f;
	Mtx_Identity(identity);

	GX_LoadProjectionMtx(ortho, GX_ORTHOGRAPHIC);
	GX_LoadPosMtxImm(identity, GX_PNMTX0);
	GX_SetViewport((f32)x, (f32)y, (f32)w, (f32)h, 0.0f, 1.0f);
	GX_SetScissor((u32)x, (u32)y, (u32)w, (u32)h);
	GX_SetClipMode(GX_CLIP_DISABLE);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetZCompLoc(GX_TRUE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_FALSE);
}

static void GXDrv_End2D(void)
{
	GX_SetClipMode(GX_CLIP_ENABLE);
	GX_LoadProjectionMtx(cur_projection, GX_PERSPECTIVE);
	GX_LoadPosMtxImm(cur_modelview, GX_PNMTX0);
	GXDrv_SetClip();
	GXDrv_ForgetState();
}

// A rectangle over all of what Begin2D was given.
// It sits in the middle of the depth range: a real Wii draws nothing of
// one that is right on the far plane.
static void GXDrv_Quad2D(boolean textured)
{
	const float z = -0.5f;

	GXDrv_SetVtx(textured ? VTX_POS_TEX : VTX_POS);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	GX_Position3f32(-1.0f, 1.0f, z);
	if (textured) GX_TexCoord2f32(0.0f, 0.0f);
	GX_Position3f32(1.0f, 1.0f, z);
	if (textured) GX_TexCoord2f32(1.0f, 0.0f);
	GX_Position3f32(1.0f, -1.0f, z);
	if (textured) GX_TexCoord2f32(1.0f, 1.0f);
	GX_Position3f32(-1.0f, -1.0f, z);
	if (textured) GX_TexCoord2f32(0.0f, 1.0f);
	GX_End();
}

// what the copy that clears the depth buffer writes, nothing reads it:
// half of the biggest EFB at 4 bits a pixel, in blocks of 8 by 8
static u8 depthscratch[(320/8) * (264/8) * 32] ATTRIBUTE_ALIGN(32);

// Clear the depth of the game's picture. GX only clears when it copies out
// of the EFB, and then only what may be written to, so this is a copy with
// nothing but depth writes on. What is copied is thrown away.
// (A polygon on the far plane did this before. A real Wii never drew it,
// the depth of every earlier frame stayed and hid the whole world.)
static void GXDrv_ClearDepth(void)
{
	GX_SetColorUpdate(GX_FALSE);
	GX_SetAlphaUpdate(GX_FALSE);
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
	GX_SetCopyFilter(GX_FALSE, rmode->sample_pattern, GX_FALSE, rmode->vfilter);
	GX_SetTexCopySrc((u16)scr_x, (u16)scr_y, (u16)scr_w, (u16)scr_h);
	GX_SetTexCopyDst((u16)(scr_w/2), (u16)(scr_h/2), GX_TF_I4, GX_TRUE);
	GX_CopyTex(depthscratch, GX_TRUE);
	GX_PixModeSync();
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
	GX_SetAlphaUpdate(GX_TRUE);
	GXDrv_ForgetState();
}

#ifdef GXDIAG
// Read the EFB in the middle of the game's picture, this far down it
static const INT32 diag_where[3] = {30, 60, 85};

static void GXDiag_Peek(UINT32 *z, GXColor *color)
{
	INT32 i;

	GX_DrawDone(); // everything sent so far has to be in the EFB
	for (i = 0; i < 3; i++)
	{
		const u16 x = (u16)(scr_x + scr_w/2), y = (u16)(scr_y + scr_h*diag_where[i]/100);
		u32 depth = 0;

		GX_PeekZ(x, y, &depth);
		z[i] = depth & 0xffffff;
		if (color)
			GX_PeekARGB(x, y, &color[i]);
	}
}

// A view is about to be drawn, its depth clear is what says so
static void GXDiag_BeginView(void)
{
	const tic_t now = I_GetTime();

	// the first way's turn begins with the level
	if (!diag_seen || now - diag_lastview > TICRATE)
		diag_start = now;
	diag_lastview = now;
	diag_seen = true;

	diag_mode = (INT32)(((now - diag_start)/(DIAG_SECONDS*TICRATE)) % DIAG_MODES);
	diag_inview = true;
	diag_sampling = (now - diag_lastsample >= TICRATE);
	if (diag_sampling)
	{
		diag_lastsample = now;
		memset(&diag_count, 0, sizeof (diag_count));
		diag_count.minalpha = 255;
	}
}

// The view's last polygon has been sent
static void GXDiag_EndView(void)
{
	if (diag_sampling)
	{
		UINT32 z[3];
		GXColor c[3];

		GXDiag_Peek(z, c);
		I_OutputMsg("GXDIAG tic %u test %d: z cleared %06x %06x %06x, z drawn %06x %06x %06x, rgb %02x%02x%02x %02x%02x%02x %02x%02x%02x\n"
			"GXDIAG  polygons %u, vertices %u (%u not numbers), depth tested %u, depth written %u, untextured %u, lowest alpha %u, skies %u\n"
			"GXDIAG  textures made %u, no room %u, no source %u, %d KB, %u KB free\n"
			"GXDIAG  fpscap %d, interpolating %d, timefrac %d, view at %d %d %d\n"
			"GXDIAG  near %f, projection %f %f %f %f %f\n"
			"GXDIAG  modelview %f %f %f %f / %f %f %f %f / %f %f %f %f\n",
			(unsigned)I_GetTime(), diag_mode + 1,
			(unsigned)diag_clearz[0], (unsigned)diag_clearz[1], (unsigned)diag_clearz[2],
			(unsigned)z[0], (unsigned)z[1], (unsigned)z[2],
			c[0].r, c[0].g, c[0].b, c[1].r, c[1].g, c[1].b, c[2].r, c[2].g, c[2].b,
			(unsigned)diag_count.polys, (unsigned)diag_count.verts, (unsigned)diag_count.badverts,
			(unsigned)diag_count.ztest, (unsigned)diag_count.zwrite, (unsigned)diag_count.notex,
			(unsigned)diag_count.minalpha, (unsigned)diag_count.sky,
			(unsigned)diag_tex.made, (unsigned)diag_tex.noroom, (unsigned)diag_tex.nosource,
			(int)(GXDrv_GetTextureUsed()>>10), (unsigned)(I_GetFreeMem(NULL)>>10),
			(int)cv_fpscap.value, R_UsingFrameInterpolation() ? 1 : 0, (int)rendertimefrac,
			(int)(viewx>>FRACBITS), (int)(viewy>>FRACBITS), (int)(viewz>>FRACBITS),
			near_clipping_plane,
			cur_projection[0][0], cur_projection[1][1], cur_projection[1][2], cur_projection[2][2], cur_projection[2][3],
			cur_modelview[0][0], cur_modelview[0][1], cur_modelview[0][2], cur_modelview[0][3],
			cur_modelview[1][0], cur_modelview[1][1], cur_modelview[1][2], cur_modelview[1][3],
			cur_modelview[2][0], cur_modelview[2][1], cur_modelview[2][2], cur_modelview[2][3]);
	}

	diag_inview = false;
	diag_sampling = false;
	GXDrv_ForgetState();
}

// What is being tried, to put on the screen. NULL when no view is drawn.
const char *GXDrv_DiagLabel(void)
{
	static const char *const labels[DIAG_MODES] = {"GX TEST 1", "GX TEST 2", "GX TEST 3"};

	if (!diag_seen || I_GetTime() - diag_lastview > TICRATE/2)
		return NULL;
	return labels[diag_mode];
}
#endif

// Everything that stays the way it is set here
static void GXDrv_SetStates(void)
{
	static const GXColor black = {0, 0, 0, 255};
	f32 yscale;
	u32 xfbheight;

	GX_SetPixelFmt(GX_PF_RGB8_Z24, GX_ZC_LINEAR);
	GX_SetCopyClear(black, GX_MAX_Z24);
	GX_SetDispCopyGamma(GX_GM_1_0);
	GX_SetDispCopySrc(0, 0, rmode->fbWidth, rmode->efbHeight);
	yscale = GX_GetYScaleFactor(rmode->efbHeight, rmode->xfbHeight);
	xfbheight = GX_SetDispCopyYScale(yscale);
	GX_SetDispCopyDst(rmode->fbWidth, xfbheight);
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
	GX_SetFieldMode(rmode->field_rendering,
		(rmode->viHeight == 2*rmode->xfbHeight) ? GX_ENABLE : GX_DISABLE);

	GX_SetCullMode(GX_CULL_NONE);
	GX_SetClipMode(GX_CLIP_ENABLE);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetFog(GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, black);

	// one format, the vertex descriptor says which of these are sent
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);

	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetNumTevStages(1);
	GX_SetCurrentMtx(GX_PNMTX0);

	// what SDL may have left behind from its own drawing
	GX_SetNumIndStages(0);
	GX_SetTevDirect(GX_TEVSTAGE0);
	GX_SetTevDirect(GX_TEVSTAGE1);
	GX_SetTevSwapModeTable(GX_TEV_SWAP0, GX_CH_RED, GX_CH_GREEN, GX_CH_BLUE, GX_CH_ALPHA);
	GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_SetTevSwapMode(GX_TEVSTAGE1, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_InvVtxCache(); // it sent its texture coordinates by index

	cur_polyflags = 0xffffffff;
	GXDrv_ForgetState();
	GXDrv_SetBlend(0);
}

// ==========================================================================
//                                                                   TEXTURES
// ==========================================================================

// How much room w by h texels of 8 bits take, they come in blocks of 8 by 4
static size_t GXDrv_Size8(INT32 w, INT32 h)
{
	return (size_t)(((w + 7)/8) * ((h + 3)/4) * 32);
}

// Lay out 8 bit texels the way GX reads them, taking every step'th one
static UINT8 *GXDrv_Tile8(UINT8 *dest, const UINT8 *source, INT32 pitch, INT32 w, INT32 h, INT32 step, UINT8 fill)
{
	INT32 bx, by, x, y;

	for (by = 0; by < h; by += 4)
	{
		for (bx = 0; bx < w; bx += 8)
		{
			for (y = by; y < by + 4; y++, dest += 8)
			{
				const UINT8 *row = source + (size_t)(y*step)*pitch;

				if (y >= h)
					memset(dest, fill, 8);
				else if (step == 1 && bx + 8 <= w)
					memcpy(dest, row + bx, 8);
				else for (x = 0; x < 8; x++)
					dest[x] = (bx + x < w) ? row[(bx + x)*step] : fill;
			}
		}
	}

	return dest;
}

static inline boolean GXDrv_PowerOfTwo(INT32 n)
{
	return (n & (n - 1)) == 0;
}

// Which palette entry comes closest to each colour, for making the smaller
// copies of textures. Made again when the palette changes, about 8 million
// comparisons.
static boolean GXDrv_FindNearestColors(void)
{
	INT32 r, g, b, i;
	UINT8 *p;

	if (!nearestcolor)
		nearestcolor = malloc(32*32*32);
	if (!nearestcolor)
		return false;

	p = nearestcolor;
	for (r = 0; r < 32; r++)
	for (g = 0; g < 32; g++)
	for (b = 0; b < 32; b++)
	{
		const INT32 red = (r << 3)|(r >> 2), green = (g << 3)|(g >> 2), blue = (b << 3)|(b >> 2);
		INT32 best = 0, bestdistance = INT32_MAX;

		for (i = 0; i < 256; i++)
		{
			const INT32 dr = red - gamepalette[i][0], dg = green - gamepalette[i][1], db = blue - gamepalette[i][2];
			const INT32 distance = dr*dr + dg*dg + db*db;

			if (distance < bestdistance && i != HWR_PATCHES_CHROMAKEY_COLORINDEX)
			{
				bestdistance = distance;
				best = i;
			}
		}
		*p++ = (UINT8)best;
	}

	nearest_dirty = false;
	return true;
}

// The palette as GXDrv_Halve8 adds it up: red, green and blue ten bits
// apart, so four of them add up in one go (4 x 255 fits in ten bits).
// The chromakey is 0, it is counted apart. Kept with gamepalette.
static UINT32 halvepal[256];

// The palette as floats, for compressing (GXDrv_CmprBlock): a byte turned
// into a float is a store and a load on this processor, 48 of them a block.
static float cmprpal[256][3];

// Which colours the blocks in GXDrv_TileCmpr's cache were compressed with
static UINT32 cmprgen = 1;

static void GXDrv_SetHalvePalette(INT32 i)
{
	halvepal[i] = (i == HWR_PATCHES_CHROMAKEY_COLORINDEX) ? 0
		: ((UINT32)gamepalette[i][0] << 20) | ((UINT32)gamepalette[i][1] << 10) | (UINT32)gamepalette[i][2];
	cmprpal[i][0] = (float)gamepalette[i][0];
	cmprpal[i][1] = (float)gamepalette[i][1];
	cmprpal[i][2] = (float)gamepalette[i][2];
	cmprgen++; // the blocks compressed with the colours before are no use now
}

// Make a paletted picture half as wide and tall, each texel the palette's
// best match for the average of four. It is half a hole or more that makes
// a hole. dest may be source if that has nothing between its texels.
//
// (The sums used to be three divisions a texel, by three or four: about
// 60 ms of the 1024 by 1024 texture that took a 70 ms step of the thirty-
// eighth build's reading ahead on MAP30. The four is a shift now, the three
// a multiplication that gives the same whole number for every sum there can
// be, 0 to 765, then divided by eight in the same go: x*21846 >> 19 is
// x/24 rounded down for all of those.)
static void GXDrv_Halve8(UINT8 *dest, const UINT8 *source, INT32 pitch, INT32 w, INT32 h, INT32 step)
{
	const UINT8 key = HWR_PATCHES_CHROMAKEY_COLORINDEX;
	INT32 x, y;

	for (y = 0; y < h; y++)
	{
		const UINT8 *row = source + (size_t)(y*2*step)*pitch;
		const UINT8 *nextrow = row + (size_t)step*pitch;

		for (x = 0; x < w; x++, row += 2*step, nextrow += 2*step)
		{
			const UINT8 t0 = row[0], t1 = row[step], t2 = nextrow[0], t3 = nextrow[step];
			UINT32 sum, solid;

			if (t0 == t1 && t0 == t2 && t0 == t3)
			{
				*dest++ = t0;
				continue;
			}

			solid = 4 - (t0 == key) - (t1 == key) - (t2 == key) - (t3 == key);
			if (solid < 3)
			{
				*dest++ = key;
				continue;
			}

			sum = halvepal[t0] + halvepal[t1] + halvepal[t2] + halvepal[t3];
			if (solid == 4)
				*dest++ = nearestcolor[((sum >> 25) << 10) | (((sum >> 15) & 31) << 5) | ((sum >> 5) & 31)];
			else
				*dest++ = nearestcolor[((((sum >> 20) * 21846) >> 19) << 10)
					| (((((sum >> 10) & 1023) * 21846) >> 19) << 5)
					| (((sum & 1023) * 21846) >> 19)];
		}
	}
}

// --------------------------------------------------------------------------
// Compressed textures (CMPR)
// --------------------------------------------------------------------------

// GX's own compressed format, S3TC/DXT1 as GX lays it out: four bits a texel
// where the palette's indexes take eight. It is used for the walls and
// floors of a level that has more than the textures' memory holds (see
// HWR_WiiLevelTextureBudget), where the biggest of them used to be made at
// half the size instead: a quarter of the memory, but blurred. Each 4 by 4
// block keeps two colours and two in between, so this is not the palette's
// picture to the texel either; only walls and floors with no holes in them
// are made so (the format has holes of its own, nothing here has tried them
// on the console).
//
// The encoder is ioQuake3-wii's (code/renderer/tr_gx_texture.c, gx_cmpr_*),
// whose textures look right on the console, the same sums on the same
// numbers: it reads the palette's colours where that reads RGBA bytes. Its
// notes: CMPR is DXT1 in 8x8 tiles of four 4x4 blocks (TL, TR, BL, BR),
// big-endian RGB565 endpoints, MSB-first 2-bit indices, and GX blends at
// 5/8-3/8 instead of 2/3-1/3. The endpoints are the two texels farthest
// apart along the block's main colour axis, then a least-squares refinement
// (stb_dxt's way).
#define CMPR_POWER_ITERATIONS 4
// below this the block has no usable principal axis; stb_dxt then uses luminance weights
#define CMPR_MIN_AXIS 4.0f

// Bytes w by h texels take compressed: blocks of 8 by 8 in 32 bytes
static size_t GXDrv_SizeCmpr(INT32 w, INT32 h)
{
	return (size_t)(((w + 7)/8) * ((h + 7)/8) * 32);
}

static u16 GXDrv_CmprPack(const float *rgb)
{
	static const float scale[3] = {31.0f / 255.0f, 63.0f / 255.0f, 31.0f / 255.0f};
	static const INT32 top[3] = {31, 63, 31};
	INT32 value[3];
	INT32 k;

	for (k = 0; k < 3; k++)
	{
		value[k] = (INT32)(rgb[k] * scale[k] + 0.5f);
		if (value[k] < 0)
			value[k] = 0;
		else if (value[k] > top[k])
			value[k] = top[k];
	}
	return (u16)((value[0] << 11) | (value[1] << 5) | value[2]);
}

static void GXDrv_CmprUnpack(u16 color, INT32 *rgb)
{
	const INT32 r = (color >> 11) & 31, g = (color >> 5) & 63, b = color & 31;

	rgb[0] = (r << 3) | (r >> 2);
	rgb[1] = (g << 2) | (g >> 4);
	rgb[2] = (b << 3) | (b >> 2);
}

// Palette index per texel as if c0 > c1, matching GX's blend; returns the squared error
static INT32 GXDrv_CmprIndexes(const UINT8 *texels, u16 c0, u16 c1, UINT8 *indexes)
{
	INT32 palette[4][3], axis[3];
	INT32 lengthsq, error = 0, i, k;

	GXDrv_CmprUnpack(c0, palette[0]);
	GXDrv_CmprUnpack(c1, palette[1]);
	for (k = 0; k < 3; k++)
	{
		palette[2][k] = (palette[0][k] * 5 + palette[1][k] * 3) >> 3;
		palette[3][k] = (palette[0][k] * 3 + palette[1][k] * 5) >> 3;
		axis[k] = palette[0][k] - palette[1][k];
	}
	lengthsq = axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2];
	for (i = 0; i < 16; i++)
	{
		const UINT8 *c = gamepalette[texels[i]];
		INT32 p = 0;

		if (lengthsq)
		{
			// 16x the position on the line; entries 1, 3, 2, 0 sit at 0, 6, 10 and 16
			const INT32 step = 16 * ((c[0] - palette[1][0]) * axis[0] +
				(c[1] - palette[1][1]) * axis[1] +
				(c[2] - palette[1][2]) * axis[2]);

			p = step < 3 * lengthsq ? 1 : step < 8 * lengthsq ? 3 :
				step < 13 * lengthsq ? 2 : 0;
		}
		for (k = 0; k < 3; k++)
		{
			const INT32 d = c[k] - palette[p][k];

			error += d * d;
		}
		indexes[i] = (UINT8)p;
	}
	return error;
}

// The two texels farthest apart along the colour covariance's principal axis (stb_dxt)
static void GXDrv_CmprEndpoints(const UINT8 *texels, float *high, float *low)
{
	float mean[3] = {0.0f, 0.0f, 0.0f};
	float cov[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
	float axis[3];
	INT32 mincolor[3] = {255, 255, 255};
	INT32 maxcolor[3] = {0, 0, 0};
	float mindot = 1e30f, maxdot = -1e30f;
	INT32 mintexel = 0, maxtexel = 0;
	INT32 i, k;

	for (i = 0; i < 16; i++)
	{
		const UINT8 *c = gamepalette[texels[i]];
		const float *f = cmprpal[texels[i]];

		for (k = 0; k < 3; k++)
		{
			mean[k] += f[k];
			if (c[k] < mincolor[k])
				mincolor[k] = c[k];
			if (c[k] > maxcolor[k])
				maxcolor[k] = c[k];
		}
	}
	for (k = 0; k < 3; k++)
		mean[k] *= 1.0f / 16.0f;
	for (i = 0; i < 16; i++)
	{
		const float *f = cmprpal[texels[i]];
		const float r = f[0] - mean[0];
		const float g = f[1] - mean[1];
		const float b = f[2] - mean[2];

		cov[0] += r * r;
		cov[1] += r * g;
		cov[2] += r * b;
		cov[3] += g * g;
		cov[4] += g * b;
		cov[5] += b * b;
	}
	for (k = 0; k < 3; k++)
		axis[k] = (float)(maxcolor[k] - mincolor[k]);
	for (i = 0; i < CMPR_POWER_ITERATIONS; i++)
	{
		const float x = axis[0] * cov[0] + axis[1] * cov[1] + axis[2] * cov[2];
		const float y = axis[0] * cov[1] + axis[1] * cov[3] + axis[2] * cov[4];
		const float z = axis[0] * cov[2] + axis[1] * cov[4] + axis[2] * cov[5];
		float largest = fabsf(x);

		if (fabsf(y) > largest)
			largest = fabsf(y);
		if (fabsf(z) > largest)
			largest = fabsf(z);
		if (largest < CMPR_MIN_AXIS)
		{
			axis[0] = 0.299f;
			axis[1] = 0.587f;
			axis[2] = 0.114f;
			break;
		}
		axis[0] = x / largest;
		axis[1] = y / largest;
		axis[2] = z / largest;
	}
	for (i = 0; i < 16; i++)
	{
		const float *f = cmprpal[texels[i]];
		const float d = f[0] * axis[0] + f[1] * axis[1] + f[2] * axis[2];

		if (d < mindot)
		{
			mindot = d;
			mintexel = i;
		}
		if (d > maxdot)
		{
			maxdot = d;
			maxtexel = i;
		}
	}
	for (k = 0; k < 3; k++)
	{
		high[k] = cmprpal[texels[maxtexel]][k];
		low[k] = cmprpal[texels[mintexel]][k];
	}
}

// Least-squares endpoints for fixed indexes (stb_dxt RefineBlock); false when degenerate
static boolean GXDrv_CmprRefine(const UINT8 *texels, const UINT8 *indexes, float *high, float *low)
{
	static const float weights[4] = {1.0f, 0.0f, 5.0f / 8.0f, 3.0f / 8.0f};
	float aa = 0.0f, ab = 0.0f, bb = 0.0f;
	float ax[3] = {0.0f, 0.0f, 0.0f};
	float bx[3] = {0.0f, 0.0f, 0.0f};
	float det;
	INT32 i, k;

	for (i = 0; i < 16; i++)
	{
		const float *f = cmprpal[texels[i]];
		const float a = weights[indexes[i]];
		const float b = 1.0f - a;

		aa += a * a;
		ab += a * b;
		bb += b * b;
		for (k = 0; k < 3; k++)
		{
			ax[k] += a * f[k];
			bx[k] += b * f[k];
		}
	}
	det = aa * bb - ab * ab;
	if (fabsf(det) < 1e-6f)
		return false;
	det = 1.0f / det;
	for (k = 0; k < 3; k++)
	{
		high[k] = (bb * ax[k] - ab * bx[k]) * det;
		low[k] = (aa * bx[k] - ab * ax[k]) * det;
	}
	return true;
}

// The squared error of a palette colour as an endpoint keeps it (RGB565)
static INT32 GXDrv_CmprLoss(UINT8 index, u16 packed)
{
	const UINT8 *c = gamepalette[index];
	INT32 rgb[3], k, error = 0;

	GXDrv_CmprUnpack(packed, rgb);
	for (k = 0; k < 3; k++)
		error += (c[k] - rgb[k]) * (c[k] - rgb[k]);
	return error;
}

static void GXDrv_CmprPut(UINT8 *out, u16 c0, u16 c1, const UINT8 *indexes)
{
	INT32 row;

	out[0] = (UINT8)(c0 >> 8);
	out[1] = (UINT8)c0;
	out[2] = (UINT8)(c1 >> 8);
	out[3] = (UINT8)c1;
	for (row = 0; row < 4; row++)
		out[4 + row] = (UINT8)((indexes[row * 4] << 6) | (indexes[row * 4 + 1] << 4) |
			(indexes[row * 4 + 2] << 2) | indexes[row * 4 + 3]);
}

// One 4x4 block of palette indexes (row by row) into 8 bytes; returns the
// squared error of what it shows against the palette's colours
static INT32 GXDrv_CmprBlock(const UINT8 *texels, UINT8 *out)
{
	float high[3], low[3];
	UINT8 indexes[16], refined[16];
	u16 c0, c1;
	INT32 error, i;


	// One colour all over, as on two blocks in five of the game's floors:
	// what the long way below comes to for it (both ends that colour, all
	// indexes 0)
	for (i = 1; i < 16 && texels[i] == texels[0]; i++)
		;
	if (i == 16)
	{
		c0 = GXDrv_CmprPack(cmprpal[texels[0]]);
		memset(indexes, 0, sizeof (indexes));
		GXDrv_CmprPut(out, c0, c0, indexes);
		return 16 * GXDrv_CmprLoss(texels[0], c0);
	}

	// (Not so for blocks of two colours: the two colours themselves as the
	// ends, tried once, came out further from them than the long way's ends,
	// which put the blends in between where they land closer than the
	// 16-bit ends do.)
	GXDrv_CmprEndpoints(texels, high, low);
	c0 = GXDrv_CmprPack(high);
	c1 = GXDrv_CmprPack(low);
	error = GXDrv_CmprIndexes(texels, c0, c1, indexes);
	if (error && GXDrv_CmprRefine(texels, indexes, high, low))
	{
		const u16 r0 = GXDrv_CmprPack(high);
		const u16 r1 = GXDrv_CmprPack(low);
		const INT32 rerror = GXDrv_CmprIndexes(texels, r0, r1, refined);

		if (rerror < error)
		{
			c0 = r0;
			c1 = r1;
			error = rerror;
			memcpy(indexes, refined, sizeof (indexes));
		}
	}
	// Four-colour mode needs c0 > c1; with equal endpoints index 3 would be transparent
	if (c0 < c1)
	{
		const u16 swap = c0;

		c0 = c1;
		c1 = swap;
		for (i = 0; i < 16; i++)
			indexes[i] ^= 1;
	}
	else if (c0 == c1)
		memset(indexes, 0, sizeof (indexes));
	GXDrv_CmprPut(out, c0, c1, indexes);
	return error;
}

// Does a picture of palette indexes (every step'th texel, as GXDrv_Tile8
// takes them) have a hole anywhere?
static boolean GXDrv_HasKey(const UINT8 *source, INT32 pitch, INT32 w, INT32 h, INT32 step)
{
	const UINT8 key = HWR_PATCHES_CHROMAKEY_COLORINDEX;
	INT32 x, y;

	for (y = 0; y < h; y++)
	{
		const UINT8 *row = source + (size_t)(y*step)*pitch;

		if (step == 1)
		{
			if (memchr(row, key, (size_t)w))
				return true;
			continue;
		}
		for (x = 0; x < w; x++)
			if (row[x*step] == key)
				return true;
	}
	return false;
}

// Blocks worked out before, by their sixteen texels: the same texels with
// the same colours always come out as the same eight bytes, and the game's
// walls and floors repeat themselves (a wall is often one picture several
// times over, a floor a tile, and their smaller mipmaps do the same). The
// forty-first build's log had 1.5 s of compressing on MAP12, the longest
// texture 113 ms, all of it in the game's frames.
#define CMPRCACHE 2048 // a power of two
static struct
{
	UINT32 texels[4];
	INT32 error;
	UINT32 gen; // cmprgen when it was made, 0 for never
	UINT8 out[8];
} cmprcache[CMPRCACHE];
static UINT32 cmprhits = 0, cmprblocks = 0; // since the last profile lines

// Lay out w by h palette indexes (every step'th one) compressed. Texels past
// the picture's edge (levels under 8x8) repeat the edge; GX never samples
// them. A block just like the one before, or one in the cache above, is not
// worked out again. The squared error of every block is added to *error.
static UINT8 *GXDrv_TileCmpr(UINT8 *dest, const UINT8 *source, INT32 pitch, INT32 w, INT32 h, INT32 step, UINT64 *error)
{
	UINT8 texels[16], last[16];
	boolean havelast = false;
	INT32 tx, ty, sub, px, py, lasterror = 0;
	UINT32 key[4], hash;

	for (ty = 0; ty < h; ty += 8)
	{
		for (tx = 0; tx < w; tx += 8)
		{
			for (sub = 0; sub < 4; sub++, dest += 8)
			{
				const INT32 bx = tx + (sub & 1) * 4;
				const INT32 by = ty + (sub >> 1) * 4;

				for (py = 0; py < 4; py++)
				{
					const INT32 sy = (by + py < h) ? by + py : h - 1;
					const UINT8 *row = source + (size_t)(sy*step)*pitch;

					for (px = 0; px < 4; px++)
					{
						const INT32 sx = (bx + px < w) ? bx + px : w - 1;

						texels[py * 4 + px] = row[sx*step];
					}
				}
				cmprblocks++;
				if (havelast && !memcmp(texels, last, sizeof (texels)))
				{
					memcpy(dest, dest - 8, 8);
					*error += (UINT64)lasterror;
					cmprhits++;
					continue;
				}
				memcpy(key, texels, sizeof (key));
				hash = (key[0] * 0x9E3779B1u) ^ (key[1] * 0x85EBCA77u) ^ (key[2] * 0xC2B2AE3Du) ^ (key[3] * 0x27D4EB2Fu);
				hash = (hash ^ (hash >> 15) ^ (hash >> 27)) & (CMPRCACHE - 1);
				if (cmprcache[hash].gen == cmprgen && !memcmp(cmprcache[hash].texels, key, sizeof (key)))
				{
					memcpy(dest, cmprcache[hash].out, 8);
					lasterror = cmprcache[hash].error;
					cmprhits++;
				}
				else
				{
					lasterror = GXDrv_CmprBlock(texels, dest);
					memcpy(cmprcache[hash].texels, key, sizeof (key));
					memcpy(cmprcache[hash].out, dest, 8);
					cmprcache[hash].error = lasterror;
					cmprcache[hash].gen = cmprgen;
				}
				*error += (UINT64)lasterror;
				memcpy(last, texels, sizeof (texels));
				havelast = true;
			}
		}
	}
	return dest;
}

static void GXDrv_PoolDamaged(void)
{
	I_Error("The memory kept for textures and levels has been written over");
}

// The textures' memory out of size bytes at base, in its two parts.
// False when that is too little for them (there is none then).
static boolean GXDrv_PoolCreate(void *base, size_t size)
{
	const size_t kept = (size_t)TEXPOOL_KEPT & ~(size_t)4095;
	void *heaps[TEXPARTS];

	if (!base || kept == 0 || kept >= size)
		return false;

	heaps[TEXPART_LEVEL] = WiiDL_Create(base, size - kept);
	heaps[TEXPART_KEPT] = WiiDL_Create((UINT8 *)base + (size - kept), kept);
	if (!heaps[TEXPART_LEVEL] || !heaps[TEXPART_KEPT])
		return false;

	memset(&texpool, 0, sizeof (texpool));
	texpool.base = base;
	texpool.size = size;
	texpool.part[TEXPART_LEVEL].heap = heaps[TEXPART_LEVEL];
	texpool.part[TEXPART_LEVEL].base = base;
	texpool.part[TEXPART_LEVEL].size = size - kept;
	texpool.part[TEXPART_KEPT].heap = heaps[TEXPART_KEPT];
	texpool.part[TEXPART_KEPT].base = (UINT8 *)base + (size - kept);
	texpool.part[TEXPART_KEPT].size = kept;
	return true;
}

static boolean GXDrv_PoolHas(const void *p)
{
	return (texpool.base && (const UINT8 *)p >= texpool.base && (const UINT8 *)p < texpool.base + texpool.size);
}

// Which part of the textures' memory p is in, -1 when it is not from there
static INT32 GXDrv_PoolPart(const void *p)
{
	if (!GXDrv_PoolHas(p))
		return -1;
	return ((const UINT8 *)p >= texpool.part[TEXPART_KEPT].base) ? TEXPART_KEPT : TEXPART_LEVEL;
}

// Room in one part of the textures' memory. A texture's has to begin and
// end on a multiple of 32 (GX reads it from memory, past the processor's
// cache, in lines of that many bytes).
static void *GXDrv_PoolAllocIn(INT32 part, size_t size, boolean texture)
{
	void *p;

	if (!texpool.base)
		return NULL;

	if (texture)
		p = WiiDL_AllocAligned(texpool.part[part].heap, 32, (size + 31) & ~(size_t)31);
	else
		p = WiiDL_Alloc(texpool.part[part].heap, size);
	if (p)
	{
		const size_t taken = WiiDL_Taken(p);

		texpool.used += taken;
		texpool.part[part].used += taken;
	}
	return p;
}

// Room in the textures' memory: in this part, and in the other one when
// this one has none
static void *GXDrv_PoolAlloc(INT32 first, size_t size, boolean texture)
{
	void *p = GXDrv_PoolAllocIn(first, size, texture);

	if (!p)
		p = GXDrv_PoolAllocIn(first ^ 1, size, texture);
	return p;
}

// Gives back what GXDrv_PoolAlloc returned. Returns how many bytes of the
// textures' memory that were, 0 when p is not from there (nothing is done then).
static size_t GXDrv_PoolFree(void *p)
{
	const INT32 part = GXDrv_PoolPart(p);
	size_t taken;

	if (part < 0)
		return 0;

	taken = WiiDL_Taken(p);
	texpool.used -= taken;
	texpool.part[part].used -= taken;
	WiiDL_Free(texpool.part[part].heap, p);
	return taken;
}

// Bytes that are free in a part, or in both
static UINT32 GXDrv_PartRoom(INT32 part)
{
	if (!texpool.base)
		return 0;
	if (part == TEXPART_ANY)
		return (UINT32)(texpool.size - texpool.used);
	return (UINT32)(texpool.part[part].size - texpool.part[part].used);
}

// A level's own walls, floors and sprites that are made before it starts
// (GXDrv_PrecachingOwn) are the lap ahead: they count as just shown until
// this many pictures after they were made, a minute, and only get older
// from then on if nothing has shown them. What the list had made, which
// may or may not turn up, gets older from the moment it is made and goes
// before them when room is needed.
#define TEXOWNFRESH (60*60)

// How many pictures ago a texture was last asked for
static UINT32 GXDrv_TexAge(const gxtex_t *tex)
{
	const INT32 age = (INT32)(texframe - tex->seen);

	return (age > 0) ? (UINT32)age : 0;
}

static void GXDrv_TexFree(gxtex_t *tex)
{
	textaken -= tex->size;

	if (GXDrv_PoolFree(tex))
		return;

	texoutside -= tex->size;
	free(tex->data);
	free(tex);
}

// Lets go of the textures that were not asked for in the last so many
// frames. The game makes one again when it is next asked for: it has no
// copy of its own of any of them (see the end of GXDrv_Download).
// Returns how many bytes that gave back.
//
// (Nothing still to be drawn reads these: every frame ends with
// GX_DrawDone, and a texture asked for in this frame is never old.)
//
// part: only the ones in that part of the textures' memory, TEXPART_ANY for
// all of them, the ones in the heap too.
//
// whole, budget: the ones that were asked for in the last whole frames (and
// not in the last frames) only go until budget bytes of them have gone. The
// thirtieth build let go of every texture of an age at once, and the ones a
// load makes ahead are all of one age until they are shown: 2650 textures,
// 14 MB, went in one go in its first online race for the megabyte or two
// that was needed, the walls of the lap ahead among them, and were made
// again one by one as the kart came to them.
static size_t GXDrv_DropAgedIn(UINT32 frames, UINT32 whole, size_t budget, INT32 part)
{
	FTextureInfo *tmp = gr_cachehead, *next;
	size_t bytes = 0;

	gr_cachetail = gr_cachehead = NULL;
	for (; tmp; tmp = next)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)tmp->downloaded;
		boolean stays = false;

		next = tmp->nextmipmap;
		tmp->nextmipmap = NULL;

		if (tex)
		{
			const UINT32 age = GXDrv_TexAge(tex);

			if (age < frames || tex == bound_tex
				|| (part != TEXPART_ANY && GXDrv_PoolPart(tex) != part))
				stays = true;
			else if (age < whole)
			{
				if (!budget)
					stays = true;
				else
					budget -= min(budget, tex->size);
			}
		}

		if (stays)
		{
			if (gr_cachetail)
				gr_cachetail->nextmipmap = tmp;
			else
				gr_cachehead = tmp;
			gr_cachetail = tmp;
			continue;
		}

		if (tex)
		{
			bytes += tex->size;
			texdropped++;
			texdroppedbytes += (UINT32)tex->size;
			GXDrv_TexFree(tex);
		}
		tmp->downloaded = 0;
	}

	if (bytes)
	{
		// another texture may come to lie where one of these was
		loaded_tex = NULL;
		GX_InvalidateTexAll();
	}
	return bytes;
}

// what the last call of GXDrv_DropUnseenIn left: nothing that old, as long as
// no frame is shown
static UINT32 leftframe[TEXPARTS + 1], leftunder[TEXPARTS + 1];

static size_t GXDrv_DropUnseenIn(UINT32 frames, INT32 part)
{
	// A texture only gets older when a frame is shown. So until the next one
	// there is nothing here for whoever asks again for the same age or an
	// older one, and when the memory is full that is everything a level
	// allocates, hundreds of times a frame: no going through the list then.
	if (leftunder[part] && leftframe[part] == texframe && frames >= leftunder[part])
		return 0;
	if (leftunder[TEXPART_ANY] && leftframe[TEXPART_ANY] == texframe && frames >= leftunder[TEXPART_ANY])
		return 0;
	leftframe[part] = texframe;
	leftunder[part] = frames;

	return GXDrv_DropAgedIn(frames, frames, 0, part);
}

static size_t GXDrv_DropUnseen(UINT32 frames)
{
	return GXDrv_DropUnseenIn(frames, TEXPART_ANY);
}

// The textures that every level shows alike stay from one level to the
// next now (hw_cache.c), so this memory is full most of the time and
// whatever needs room in it has to take it from them. The ones that were
// not shown for longest go first, and no more of them than it takes:
// what the last race showed is what the next one will most likely ask for.
//
// Lets go of at least this many bytes of textures, oldest first, none that
// was asked for in the last minage frames; part as for GXDrv_DropUnseenIn.
// Returns the bytes that gave back, 0 when there is nothing that old left.
//
// (One walk through the textures to see how old they are, and one to let
// go of them. Whoever is short asks for a megabyte more than it needs, so
// this is not walked for each of a big level's hundred thousand blocks; and
// once there was nothing left to give, it says so without looking until a
// picture has been shown. The twenty-fourth build stood still for minutes
// over a walk like that.)
#define TEXAGESTEP (5*60) // pictures: five seconds
#define TEXAGES 256 // twenty minutes and over in the last one
#define TEXROOMMORE (1<<20)

// what the last call of GXDrv_DropOldestIn found: nothing of that age or over
static UINT32 noneframe[TEXPARTS + 1], noneage[TEXPARTS + 1];

static size_t GXDrv_DropOldestIn(size_t bytes, UINT32 minage, INT32 part)
{
	static UINT32 byage[TEXAGES];
	const FTextureInfo *tmp;
	size_t sum = 0, older = 0;
	UINT32 frames, whole;
	INT32 i;

	if (!minage)
		minage = 1;

	if (noneage[part] && noneframe[part] == texframe && minage >= noneage[part])
		return 0;
	if (noneage[TEXPART_ANY] && noneframe[TEXPART_ANY] == texframe && minage >= noneage[TEXPART_ANY])
		return 0;

	memset(byage, 0, sizeof (byage));
	for (tmp = gr_cachehead; tmp; tmp = tmp->nextmipmap)
	{
		const gxtex_t *tex = (const gxtex_t *)(size_t)tmp->downloaded;
		UINT32 age;

		if (!tex || tex == bound_tex)
			continue;
		if (part != TEXPART_ANY && GXDrv_PoolPart(tex) != part)
			continue;
		age = GXDrv_TexAge(tex);
		if (age < minage)
			continue;
		age /= TEXAGESTEP;
		byage[age < TEXAGES ? age : TEXAGES - 1] += (UINT32)tex->size;
	}

	// The oldest five seconds' worth that it takes all of, and of the next
	// only as many bytes as are still missing then
	for (i = TEXAGES - 1; i >= 0; i--)
	{
		if (sum + byage[i] >= bytes)
			break;
		sum += byage[i];
	}
	older = sum;
	if (i >= 0)
		sum += byage[i];

	if (i < 0)
	{
		// (all there is of that age is less than was asked for)
		frames = whole = minage;
		older = 0;
	}
	else
	{
		frames = (UINT32)i*TEXAGESTEP;
		if (frames < minage)
			frames = minage;
		// (the last of them holds every age from there up)
		whole = (i == TEXAGES - 1) ? UINT32_MAX : (UINT32)(i + 1)*TEXAGESTEP;
		if (whole < frames)
			whole = frames;
	}

	sum = sum ? GXDrv_DropAgedIn(frames, whole, bytes - min(bytes, older), part) : 0;
	if (!sum)
	{
		noneframe[part] = texframe;
		noneage[part] = minage;
	}
	return sum;
}

// The textures that count as just shown without having been (TEXOWNFRESH)
// count as shown two pictures ago instead: memory has run out, and they can
// be made again like any other.
static void GXDrv_Unfresh(void)
{
	const FTextureInfo *tmp;
	boolean any = false;

	for (tmp = gr_cachehead; tmp; tmp = tmp->nextmipmap)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)tmp->downloaded;

		if (tex && (INT32)(texframe - tex->seen) < 0)
		{
			tex->seen = texframe - 2;
			any = true;
		}
	}

	if (any) // there is something of that age again
	{
		memset(leftunder, 0, sizeof (leftunder));
		memset(noneage, 0, sizeof (noneage));
	}
}

// Room for a texture of this many bytes, NULL when there is none.
// kept: it is one that stays when the level is over (TF_KEEP).
static gxtex_t *GXDrv_TexAlloc(size_t size, boolean kept)
{
	// what goes to make room when no texture is older than a lap of a race
	// (in pictures shown, sixty to the second)
	static const UINT32 frames[] = {30*60, 8*60, 2*60, 2};
	// A lap of Volcanic Valley is 79 s: with only the 30 s above in front of
	// the heap, its walls went at every lap and were made again, while the
	// heap had megabytes to spare. A level's own textures go to the heap
	// before anything shown in the last 100 s goes.
	const UINT32 longago = 100*60;
	const INT32 first = kept ? TEXPART_KEPT : TEXPART_LEVEL;
	gxtex_t *tex = NULL;
	size_t i;

	if (texpool.base)
	{
		tex = GXDrv_PoolAllocIn(first, TEXHEAD + size, true);

		// The ones that stay make room among themselves before one of them
		// goes to lie in the level's part: the oldest of them go.
		if (kept)
			while (!tex && GXDrv_DropOldestIn(TEXHEAD + size + TEXROOMMORE, frames[0], TEXPART_KEPT))
				tex = GXDrv_PoolAllocIn(first, TEXHEAD + size, true);

		if (!tex)
			tex = GXDrv_PoolAllocIn(first ^ 1, TEXHEAD + size, true);
		// (the ones that stay keep from the heap as long as they can: from
		// one level to the next they would cut it into pieces)
		while (!tex && GXDrv_DropOldestIn(TEXHEAD + size + TEXROOMMORE, kept ? frames[0] : longago, TEXPART_ANY))
			tex = GXDrv_PoolAlloc(first, TEXHEAD + size, true);
	}

	// The heap, as long as that leaves it enough for everything else
	if (!tex && (!texpool.base || I_GetFreeMemQuick() >= TEXHEAP_KEEPFREE))
	{
		tex = calloc(1, sizeof (*tex));
		if (tex)
		{
			tex->data = memalign(32, size);
			if (tex->data)
			{
				tex->size = size;
				texoutside += size;
				return tex;
			}
			free(tex);
			tex = NULL;
		}
	}

	// Neither: textures that were on the screen not long ago have to go,
	// and after those the ones the load made that nothing has shown yet
	for (i = kept ? 1 : 0; !tex && texpool.base && i <= sizeof (frames) / sizeof (frames[0]); i++)
	{
		UINT32 minage;

		if (i < sizeof (frames) / sizeof (frames[0]))
			minage = frames[i];
		else
		{
			GXDrv_Unfresh();
			minage = 2;
		}
		while (!tex && GXDrv_DropOldestIn(TEXHEAD + size + TEXROOMMORE, minage, TEXPART_ANY))
			tex = GXDrv_PoolAlloc(first, TEXHEAD + size, true);
	}

	if (tex)
	{
		memset(tex, 0, TEXHEAD);
		tex->data = (UINT8 *)tex + TEXHEAD;
		tex->size = size;
	}
	return tex;
}

// The half dozen biggest levels allocate more than the memory that is kept
// for what a level allocates (z_zone.c). What does not fit there comes here
// before it goes to the heap: this memory is emptied with every level as
// well, and it can make room, by letting go of textures nothing has shown
// for a while. Those levels have that much less for their textures.
// NULL when there is no room to be had (or no such memory).
void *GXDrv_LevelAlloc(size_t size)
{
	void *p;

	if (!texpool.base)
		return NULL;

	// (down to what was shown two seconds ago, as before)
	p = GXDrv_PoolAlloc(TEXPART_LEVEL, size, false);
	while (!p && GXDrv_DropOldestIn(size + TEXROOMMORE, 2*60, TEXPART_ANY))
		p = GXDrv_PoolAlloc(TEXPART_LEVEL, size, false);

	if (p)
		texlevel += WiiDL_Taken(p);
	return p;
}

// Is p in the textures' memory? (As GXDrv_LevelAlloc's are, and the textures.)
boolean GXDrv_LevelHas(const void *p)
{
	return GXDrv_PoolHas(p);
}

// Gives back what GXDrv_LevelAlloc returned; false when p is not from there
boolean GXDrv_LevelFree(void *p)
{
	const size_t taken = GXDrv_PoolFree(p);

	if (!taken)
		return false;
	texlevel -= taken;
	return true;
}

// How GX samples a texture, by Texture Filter. Until the forty-eighth build
// every texture was point sampled whatever that said ("Nearest", the PC's
// default too), and a wall seen from far off or nearly edge on twinkled
// as the view moved: MAP17's garland fence (XMAS06) and its striped ice
// walls. "Bilinear" and the rest blend each texture's own texels. GX can
// do that for palette indexes too, the palette is looked up first; what it
// cannot do with them is blend two sizes of a texture (libogc's gx.h), so
// "Trilinear" is the bilinear one for those, and only the compressed
// textures (CMPR) of a level too big for its memory get both. Anisotropic
// needs the blend of two sizes as well (gx.h: GX_InitTexObjMaxAniso).
// Point sampled ones take their smaller sizes one sooner, as they always
// have (MIPLODBIAS); blended ones at the size GX works out.
static void GXDrv_TexFilter(gxtex_t *tex)
{
	const boolean mips = (tex->levels > 1);
	boolean linmin = false, linmag = false, between = false;
	u8 minfilt, aniso = GX_ANISO_1;

	if (tex->world)
	{
		switch (texfiltermode)
		{
			case HWD_SET_TEXTUREFILTER_BILINEAR:
				linmin = linmag = true;
				break;
			case HWD_SET_TEXTUREFILTER_TRILINEAR:
				linmin = linmag = between = true;
				break;
			case HWD_SET_TEXTUREFILTER_MIXED1: // Linear_Nearest: up close blended
				linmag = true;
				break;
			case HWD_SET_TEXTUREFILTER_MIXED2: // Nearest_Linear: far off blended
				linmin = true;
				break;
			case HWD_SET_TEXTUREFILTER_MIXED3: // Nearest_Mipmap: far off blended, sizes too
				linmin = between = true;
				break;
			default: // Nearest
				break;
		}
	}
	if (!tex->compressed)
		between = false;

	if (!mips)
		minfilt = linmin ? GX_LINEAR : GX_NEAR;
	else if (!linmin)
		minfilt = GX_NEAR_MIP_NEAR;
	else if (between)
	{
		minfilt = GX_LIN_MIP_LIN;
		aniso = (texaniso >= 4) ? GX_ANISO_4 : (texaniso >= 2) ? GX_ANISO_2 : GX_ANISO_1;
	}
	else
		minfilt = GX_LIN_MIP_NEAR;

	GX_InitTexObjLOD(&tex->obj, minfilt, linmag ? GX_LINEAR : GX_NEAR,
		0.0f, (f32)(tex->levels - 1), (mips && !linmin) ? MIPLODBIAS : 0.0f,
		GX_DISABLE, (aniso != GX_ANISO_1) ? GX_ENABLE : GX_DISABLE, aniso);
}

static void GXDrv_Download(FTextureInfo *pTexInfo)
{
	const UINT8 *source = (const UINT8 *)pTexInfo->grInfo.data;
	const boolean paletted = (pTexInfo->grInfo.format == GR_TEXFMT_P_8);
	gxtex_t *tex;
	INT32 w, h, step = 1, levels = 1, i;
	UINT8 *dest, *smaller = NULL;
	UINT8 fill, wraps, wrapt;
	size_t size = 0;
	boolean cmpr = false;

	if (!source || (!paletted && pTexInfo->grInfo.format != GR_TEXFMT_ALPHA_8))
	{
		// nothing in the game asks for anything else with models off
		CONS_Debug(DBG_RENDER, "GXDrv_SetTexture: no drawer for format %ld\n", (long)pTexInfo->grInfo.format);
#ifdef GXDIAG
		diag_tex.nosource++;
#endif
		return;
	}

	// (one of a level's biggest, when they do not all fit, see TF_WIIHALF)
	if (pTexInfo->flags & TF_WIIHALF)
		step = 2;
	while (pTexInfo->width/step > MAXTEXSIZE || pTexInfo->height/step > MAXTEXSIZE)
		step *= 2;
	w = pTexInfo->width/step;
	h = pTexInfo->height/step;
	if (w < 1 || h < 1)
		return;

	wraps = ((pTexInfo->flags & TF_WRAPX) && GXDrv_PowerOfTwo(w)) ? GX_REPEAT : GX_CLAMP;
	wrapt = ((pTexInfo->flags & TF_WRAPY) && GXDrv_PowerOfTwo(h)) ? GX_REPEAT : GX_CLAMP;

	// Walls and floors get smaller copies of themselves to be drawn far away
	// with, without them the texture cache is refilled for every polygon.
	if (paletted && (pTexInfo->flags & TF_WRAPXY) == TF_WRAPXY && GXDrv_PowerOfTwo(w) && GXDrv_PowerOfTwo(h))
	{
		while (levels < 6 && (w >> levels) >= 8 && (h >> levels) >= 8)
			levels++;

		// Somewhere to make them, and the table to make them with. The table
		// is brought up to date with the palette when a level is loaded: a
		// palette that flashes by in the middle of one is no reason to stop
		// the game for all those comparisons, and the colours a texture is
		// looked at with are the level's, not the flash's.
		if (levels > 1)
			smaller = malloc((size_t)(w/2)*(h/2));
		if (!smaller || ((!nearestcolor || (nearest_dirty && precaching)) && !GXDrv_FindNearestColors()))
			levels = 1;
	}

	// (a level's wall or floor, when they do not all fit: TF_WIICMPR; not
	// with holes, they stay as they are)
	// A wall's or floor's with no holes in it hides what is behind it
	// (HWR_WiiOccCover, hw_main.c): those the game marks for the palette's
	// see-through colour are looked through for it, the others have none.
	pTexInfo->flags &= ~TF_WIIOPAQUE;
	{
		const boolean world = paletted && (pTexInfo->flags & TF_WRAPXY) == TF_WRAPXY;
		const boolean wantcmpr = paletted && (pTexInfo->flags & TF_WIICMPR) && w >= 8 && h >= 8;
		const boolean haskey = (wantcmpr || (world && (pTexInfo->flags & TF_CHROMAKEYED)))
			&& GXDrv_HasKey(source, pTexInfo->width, w, h, step);

		if (world && !((pTexInfo->flags & TF_CHROMAKEYED) && haskey))
			pTexInfo->flags |= TF_WIIOPAQUE;
		if (wantcmpr)
		{
			cmpr = !haskey;
			if (!cmpr)
				cmprmade.holes++;
		}
	}

again:
	size = 0;
	for (i = 0; i < levels; i++)
		size += cmpr ? GXDrv_SizeCmpr(w >> i, h >> i) : GXDrv_Size8(w >> i, h >> i);

	tex = GXDrv_TexAlloc(size, (pTexInfo->flags & TF_KEEP) != 0);
	if (!tex)
	{
		free(smaller);
#ifdef GXDIAG
		diag_tex.noroom++;
#endif
		return;
	}
	textaken += tex->size;
	texmadecount++;
	texmadebytes += (UINT32)tex->size;
	tex->wraps = wraps;
	tex->wrapt = wrapt;
	tex->seen = texframe + (precachingown ? TEXOWNFRESH : 0);
#ifdef GXDIAG
	diag_tex.made++;
#endif
#ifdef GXPROF
	if (!precaching)
	{
		prof.latetex++;
		prof.latetexsize += (UINT32)tex->size;
		prof_frametextures++;
	}
#endif

	fill = paletted ? HWR_PATCHES_CHROMAKEY_COLORINDEX : 0;
	if (cmpr)
	{
		// The smaller copies are made the same way, then compressed too
		const u64 began = gettime();
		UINT64 error = 0;
		u64 took;

		dest = GXDrv_TileCmpr(tex->data, source, pTexInfo->width, w, h, step, &error);

		// Too far from what the palette shows (a noisy grass or a pattern of
		// little bright dots: 41 of the 2200 floors of textures.kart would
		// have been under 24 dB): made paletted after all, and not tried
		// again until the game makes the texture anew
		if (error > (UINT64)CMPRWORST * (UINT64)(w*h*3))
		{
			cmprmade.ticks += gettime() - began;
			cmprmade.coarse++;
			texmadecount--;
			texmadebytes -= (UINT32)tex->size;
			GXDrv_TexFree(tex);
			pTexInfo->flags &= ~TF_WIICMPR;
			cmpr = false;
			goto again;
		}

		for (i = 1; i < levels; i++)
		{
			if (i == 1)
				GXDrv_Halve8(smaller, source, pTexInfo->width, w >> 1, h >> 1, step);
			else
				GXDrv_Halve8(smaller, smaller, w >> (i - 1), w >> i, h >> i, 1);
			dest = GXDrv_TileCmpr(dest, smaller, w >> i, w >> i, h >> i, 1, &error);
		}
		took = gettime() - began;
		cmprmade.count++;
		cmprmade.bytes += (UINT32)size;
		for (i = 0; i < levels; i++)
			cmprmade.saved += (UINT32)(GXDrv_Size8(w >> i, h >> i) - GXDrv_SizeCmpr(w >> i, h >> i));
		cmprmade.ticks += took;
		if (took > cmprmade.most)
			cmprmade.most = took;
		tex->compressed = 1;
	}
	else
	{
		dest = GXDrv_Tile8(tex->data, source, pTexInfo->width, w, h, step, fill);
		for (i = 1; i < levels; i++)
		{
			if (i == 1)
				GXDrv_Halve8(smaller, source, pTexInfo->width, w >> 1, h >> 1, step);
			else
				GXDrv_Halve8(smaller, smaller, w >> (i - 1), w >> i, h >> i, 1);
			dest = GXDrv_Tile8(dest, smaller, w >> i, w >> i, h >> i, 1, fill);
		}
	}
	free(smaller);
	DCFlushRange(tex->data, tex->size);

	tex->levels = (UINT8)levels;
	tex->world = (paletted && (pTexInfo->flags & TF_WRAPXY) == TF_WRAPXY);
	if (cmpr)
	{
		// (filtered and held back as the paletted ones are, to look the same)
		GX_InitTexObj(&tex->obj, tex->data, w, h, GX_TF_CMPR, tex->wraps, tex->wrapt, (levels > 1) ? GX_TRUE : GX_FALSE);
		GXDrv_TexFilter(tex);
	}
	else if (paletted)
	{
		GX_InitTexObjCI(&tex->obj, tex->data, w, h, GX_TF_CI8, tex->wraps, tex->wrapt, (levels > 1) ? GX_TRUE : GX_FALSE, GAMETLUT);
		// Point sampled (Texture Filter "Nearest"), the smaller copies are
		// held back a good deal: GX picks them by the most squeezed
		// direction, which on a floor seen from a kart turns everything a
		// few steps ahead into one flat colour. GXDrv_TexFilter.
		GXDrv_TexFilter(tex);
	}
	else
	{
		GX_InitTexObj(&tex->obj, tex->data, w, h, GX_TF_I8, tex->wraps, tex->wrapt, GX_FALSE);
		GX_InitTexObjLOD(&tex->obj, GX_LINEAR, GX_LINEAR, 0.0f, 0.0f, 0.0f, GX_DISABLE, GX_DISABLE, GX_ANISO_1);
	}
	tex->curwraps = tex->wraps;
	tex->curwrapt = tex->wrapt;

	pTexInfo->downloaded = (UINT32)(size_t)tex;
	pTexInfo->nextmipmap = NULL;
	if (gr_cachetail)
	{
		gr_cachetail->nextmipmap = pTexInfo;
		gr_cachetail = pTexInfo;
	}
	else
		gr_cachetail = gr_cachehead = pTexInfo;

	// GX has its own copy now and there is no room for two.
	// The game makes this again from the WAD should it ever be needed.
	Z_Free(pTexInfo->grInfo.data);
	pTexInfo->grInfo.data = NULL;
}

// Every texture made since the game started, and its bytes (the log takes
// the difference over what it reports on)
void GXDrv_TexturesMade(UINT32 *count, UINT32 *bytes)
{
	*count = texmadecount;
	*bytes = texmadebytes;
}

void GXDrv_Precaching(boolean on)
{
	precaching = on;
	if (!on)
		precachingown = false;
}

// What is made from here on is the level's own (walls, floors, the sprites
// of what stands in it), or no longer: see TEXOWNFRESH
void GXDrv_PrecachingOwn(boolean on)
{
	precachingown = on;
}

// -----------------+
// SetTexture       : The mipmap becomes the current texture source
// -----------------+
void GXDrv_SetTexture(FTextureInfo *pTexInfo)
{
	if (!pTexInfo)
	{
		bound_tex = NULL;
		return;
	}

	if (!pTexInfo->downloaded)
		GXDrv_Download(pTexInfo);

	bound_tex = (gxtex_t *)(size_t)pTexInfo->downloaded;
	// (one that counts as shown later than now, TEXOWNFRESH, stays so)
	if (bound_tex && (INT32)(texframe - bound_tex->seen) > 0)
		bound_tex->seen = texframe;
}

// -----------------+
// Flush            : Free every texture GX was given
// -----------------+
static void GXDrv_Flush(void)
{
	// what is waiting to be drawn may still read them
	if (gr_cachehead)
		GX_DrawDone();

	while (gr_cachehead)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)gr_cachehead->downloaded;
		if (tex)
			GXDrv_TexFree(tex);
		gr_cachehead->downloaded = 0;
		gr_cachehead = gr_cachehead->nextmipmap;
	}
	gr_cachetail = gr_cachehead = NULL;

	bound_tex = loaded_tex = NULL;
	texdropped = texdroppedbytes = 0;
	GX_InvalidateTexAll();
}

void GXDrv_ClearMipMapCache(void)
{
	GXDrv_Flush();
}

// A level is over: free its textures, and leave the ones marked TF_KEEP
// where they are. Those are the same in every level and making them again
// took a good part of each load. Returns how many bytes stayed.
// Whoever calls this frees the other textures' FTextureInfo afterwards, so
// none of them may be left in the list.
INT32 GXDrv_ClearLevelTextures(void)
{
	FTextureInfo *tmp = gr_cachehead, *next;
	INT32 kept = 0;

	// what is waiting to be drawn may still read them
	if (gr_cachehead)
		GX_DrawDone();

	gr_cachetail = gr_cachehead = NULL;
	for (; tmp; tmp = next)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)tmp->downloaded;

		next = tmp->nextmipmap;
		tmp->nextmipmap = NULL;

		// (Only where the ones that stay belong. One that had to go to the
		// level's part, or to the heap, would lie in the way of the next
		// level's big tables there; it is made again when it is asked for.)
		if (tex && (tmp->flags & TF_KEEP) && GXDrv_PoolPart(tex) == TEXPART_KEPT)
		{
			if (gr_cachetail)
				gr_cachetail->nextmipmap = tmp;
			else
				gr_cachehead = tmp;
			gr_cachetail = tmp;
			kept += (INT32)tex->size;
			continue;
		}

		if (tex)
			GXDrv_TexFree(tex);
		tmp->downloaded = 0;
	}

	bound_tex = loaded_tex = NULL;
	texdropped = texdroppedbytes = 0;
	GX_InvalidateTexAll();
	return kept;
}

// How the textures' own memory stands: bytes of it, bytes taken by textures
// (these count what lies before each texture too), and the bytes of the
// textures that had to go into the heap. False when they have none of
// their own.
boolean GXDrv_TexturePool(UINT32 *size, UINT32 *used, UINT32 *outside)
{
	if (size)
		*size = (UINT32)texpool.size;
	if (used)
		*used = (UINT32)(texpool.used - texlevel);
	if (outside)
		*outside = (UINT32)texoutside;
	return texpool.base != NULL;
}

// Bytes of the textures' memory that a level's own blocks have now
// (GXDrv_LevelAlloc), none of it for textures
UINT32 GXDrv_LevelBytes(void)
{
	return (UINT32)texlevel;
}

// The bytes a wall or floor of width by height texels takes here, as
// GXDrv_Download makes it: wrapped ones have smaller copies when both are
// powers of two; half: TF_WIIHALF; compressed: TF_WIICMPR
UINT32 GXDrv_TextureBytes(INT32 width, INT32 height, boolean wrapped, boolean half, boolean compressed)
{
	INT32 step = half ? 2 : 1, w, h, levels = 1, i;
	size_t size = 0;

	while (width/step > MAXTEXSIZE || height/step > MAXTEXSIZE)
		step *= 2;
	w = width/step;
	h = height/step;
	if (w < 1 || h < 1)
		return 0;
	if (wrapped && GXDrv_PowerOfTwo(w) && GXDrv_PowerOfTwo(h))
		while (levels < 6 && (w >> levels) >= 8 && (h >> levels) >= 8)
			levels++;
	if (w < 8 || h < 8)
		compressed = false;
	for (i = 0; i < levels; i++)
		size += compressed ? GXDrv_SizeCmpr(w >> i, h >> i) : GXDrv_Size8(w >> i, h >> i);
	return (UINT32)((TEXHEAD + size + 31) & ~(size_t)31);
}

// Bytes that are free for more textures without any having to go
UINT32 GXDrv_TextureRoom(void)
{
	if (!texpool.base)
		return UINT32_MAX; // as much as the heap has, whoever asks looks at that too
	return (UINT32)(texpool.size - texpool.used);
}

// Reading ahead wants this many bytes free: what earlier levels left here
// goes for it, the ones not shown for longest first, none that was asked
// for in the last minage pictures. kept: free in the part for the textures
// that stay, and only those go; otherwise anywhere. Returns the room there
// is afterwards.
UINT32 GXDrv_MakeTextureRoom(UINT32 bytes, UINT32 minage, boolean kept)
{
	const INT32 part = kept ? TEXPART_KEPT : TEXPART_ANY;

	if (!texpool.base)
		return UINT32_MAX;

	while (GXDrv_PartRoom(part) < bytes)
		if (!GXDrv_DropOldestIn(bytes - GXDrv_PartRoom(part), minage, part))
			break;
	return GXDrv_PartRoom(part);
}

// The part for the textures that stay: bytes of it, and bytes taken
void GXDrv_TexturePoolKept(UINT32 *size, UINT32 *used)
{
	if (size)
		*size = (UINT32)texpool.part[TEXPART_KEPT].size;
	if (used)
		*used = (UINT32)texpool.part[TEXPART_KEPT].used;
}

// How many were let go of to make room since they were last all let go of
UINT32 GXDrv_TexturesDropped(UINT32 *bytes)
{
	if (bytes)
		*bytes = texdroppedbytes;
	return texdropped;
}

// The heap has run out: every texture that is not on the screen goes, the
// ones in the heap among them. Returns how many bytes that gave back.
size_t GXDrv_DropOldTextures(void)
{
	GXDrv_Unfresh();
	return GXDrv_DropUnseen(2);
}

INT32 GXDrv_GetTextureUsed(void)
{
	// (Kept as textures come and go. Reading ahead asks this twice for
	// every texture it makes, and adding them all up each time, three or
	// four thousand of them, was a quarter of what a texture took.)
	return (INT32)textaken;
}

// -----------------+
// SetPalette       : The colours every paletted texture is drawn with
// -----------------+
// Compressed textures have the colours of the palette they were made with
// in them: when it changes they go, and are made again when next drawn.
static void GXDrv_DropCompressed(void)
{
	FTextureInfo *tmp = gr_cachehead, *next;
	boolean any = false;

	gr_cachetail = gr_cachehead = NULL;
	for (; tmp; tmp = next)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)tmp->downloaded;

		next = tmp->nextmipmap;
		tmp->nextmipmap = NULL;

		if (tex && tex->compressed)
		{
			if (!any)
				GX_DrawDone(); // (what is waiting to be drawn may read them)
			any = true;
			if (tex == bound_tex)
				bound_tex = NULL;
			GXDrv_TexFree(tex);
			tmp->downloaded = 0;
			continue;
		}

		if (gr_cachetail)
			gr_cachetail->nextmipmap = tmp;
		else
			gr_cachehead = tmp;
		gr_cachetail = tmp;
	}

	if (any)
	{
		loaded_tex = NULL;
		GX_InvalidateTexAll();
	}
}

void GXDrv_SetPalette(RGBA_t *ppal, RGBA_t *pgamma)
{
	INT32 i;
	boolean changed = false;

	for (i = 0; i < 256; i++)
	{
		const UINT32 red   = min((ppal[i].s.red   * (UINT32)pgamma->s.red)  /127, 255);
		const UINT32 green = min((ppal[i].s.green * (UINT32)pgamma->s.green)/127, 255);
		const UINT32 blue  = min((ppal[i].s.blue  * (UINT32)pgamma->s.blue) /127, 255);

		gametlut[i] = (u16)(0x8000 | ((red >> 3) << 10) | ((green >> 3) << 5) | (blue >> 3));

		if (gamepalette[i][0] != red || gamepalette[i][1] != green || gamepalette[i][2] != blue)
		{
			gamepalette[i][0] = (UINT8)red;
			gamepalette[i][1] = (UINT8)green;
			gamepalette[i][2] = (UINT8)blue;
			GXDrv_SetHalvePalette(i);
			nearest_dirty = true;
			changed = true;
		}
	}
	if (changed)
		GXDrv_DropCompressed();
	// the holes in everything
	gametlut[HWR_PATCHES_CHROMAKEY_COLORINDEX] = 0x0000;

	// textures are indexes into this, nothing has to be made again
	tlut_dirty = true;
}

// ==========================================================================
//                                                                    DRAWING
// ==========================================================================

// -----------------+
// SetBlend         : Set render mode
// -----------------+
void GXDrv_SetBlend(FBITFIELD PolyFlags)
{
	const FBITFIELD Xor = cur_polyflags ^ PolyFlags;

	if (Xor & PF_Blending) // if blending mode must be changed
	{
		switch (PolyFlags & PF_Blending)
		{
			case PF_Translucent & PF_Blending:
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR); // alpha = level of transparency
				break;
			case PF_Masked & PF_Blending:
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ZERO, GX_LO_CLEAR); // 0 alpha = holes in texture
				break;
			case PF_Additive & PF_Blending:
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_CLEAR); // src * alpha + dest
				break;
			case PF_Environment & PF_Blending:
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_ONE, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
				break;
			case PF_Substractive & PF_Blending:
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_ZERO, GX_BL_INVSRCCLR, GX_LO_CLEAR);
				break;
			case PF_Fog & PF_Fog:
				// multiplies input colour by input alpha, and destination colour by input colour, then adds them
				GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_SRCCLR, GX_LO_CLEAR);
				break;
			default: // must be 0, otherwise it's an error
				GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
				break;
		}
	}

	if (Xor & (PF_Blending|PF_NoAlphaTest))
	{
		if ((PolyFlags & PF_NoAlphaTest) || DIAG_FLAT_NOW)
		{
			GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
			GX_SetZCompLoc(GX_TRUE);
		}
		else
		{
			// discard 0 alpha pixels (holes in texture)
			const FBITFIELD blending = PolyFlags & PF_Blending;
			GX_SetAlphaCompare(GX_GREATER, (blending == 0 || blending == PF_Masked) ? 127 : 0, GX_AOP_AND, GX_ALWAYS, 0);
			// and don't let them into the depth buffer
			GX_SetZCompLoc(GX_FALSE);
		}
	}

	if (Xor & (PF_NoDepthTest|PF_Occlude))
	{
		GX_SetZMode(GX_TRUE,
			((PolyFlags & PF_NoDepthTest) || DIAG_NOZTEST_NOW) ? GX_ALWAYS : GX_LEQUAL,
			(PolyFlags & PF_Occlude) ? GX_TRUE : GX_FALSE); // depth test but (no) depth write
	}

	if (Xor & PF_Invisible)
		GX_SetColorUpdate((PolyFlags & PF_Invisible) ? GX_FALSE : GX_TRUE);

	cur_polyflags = PolyFlags;
}

// -----------------+
// DrawPolygon      : Render a polygon, set the texture, set render mode
// -----------------+
void GXDrv_DrawPolygon(FSurfaceInfo *pSurf, FOutVector *pOutVerts, FUINT iNumPts, FBITFIELD PolyFlags)
{
	FUINT i;

	if (iNumPts < 3 || iNumPts > 0xffff)
		return;

	GXDrv_SetBlend(PolyFlags);

	// If Modulated, mix the surface colour to the texture
	if (pSurf && (PolyFlags & PF_Modulated))
	{
		cur_polycolor.r = pSurf->PolyColor.s.red;
		cur_polycolor.g = pSurf->PolyColor.s.green;
		cur_polycolor.b = pSurf->PolyColor.s.blue;
		cur_polycolor.a = pSurf->PolyColor.s.alpha;
	}

#ifdef GXDIAG
	if (diag_sampling)
	{
		diag_count.polys++;
		diag_count.verts += iNumPts;
		for (i = 0; i < iNumPts; i++)
		{
			if (!isfinite(pOutVerts[i].x) || !isfinite(pOutVerts[i].y) || !isfinite(pOutVerts[i].z))
				diag_count.badverts++;
		}
		if (!(PolyFlags & PF_NoDepthTest))
			diag_count.ztest++;
		if (PolyFlags & PF_Occlude)
			diag_count.zwrite++;
		if (!(PolyFlags & PF_NoTexture) && !bound_tex)
			diag_count.notex++;
		if ((PolyFlags & PF_Modulated) && cur_polycolor.a < diag_count.minalpha)
			diag_count.minalpha = cur_polycolor.a;
	}
#endif

	GXDrv_SetupPolygon(PolyFlags);
#ifdef GXPROF
	prof_framepolys++;
	prof_frameverts += iNumPts;
	part_framepolys[part_cur]++;
#endif

	GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, (u16)iNumPts);
	for (i = 0; i < iNumPts; i++, pOutVerts++)
	{
		GX_Position3f32(pOutVerts->x, pOutVerts->y, pOutVerts->z);
		GX_TexCoord2f32(pOutVerts->s, pOutVerts->t);
	}
	GX_End();
}

// -----------------+
// Kept polygons    : one put into a display list once and drawn from it in
//                    later frames (hw_main.c, "What was drawn, kept"): the
//                    processor sends GX three words in place of each corner
// -----------------+
// The bytes a polygon of n corners takes in one, a multiple of 32
UINT32 GXDrv_KeptBytes(FUINT n)
{
	return (UINT32)((3 + n * sizeof (FOutVector) + 31) & ~31u);
}

// Writes one at dl (32-byte aligned, GXDrv_KeptBytes long): what
// GXDrv_DrawPolygon sends for the polygon, a triangle fan in VTXFMT0 with each
// corner's position and texture coordinates as floats (VTX_POS_TEX; an
// FOutVector is the five of them in that order), then nothing to do (GX_NOP)
void GXDrv_KeptMake(void *dl, const FOutVector *v, FUINT n)
{
	UINT8 *p = dl;
	const UINT32 bytes = GXDrv_KeptBytes(n);

	*p++ = GX_TRIANGLEFAN | (GX_VTXFMT0 & 7);
	*p++ = (UINT8)(n >> 8);
	*p++ = (UINT8)n;
	memcpy(p, v, n * sizeof (FOutVector));
	p += n * sizeof (FOutVector);
	memset(p, 0, (size_t)((UINT8 *)dl + bytes - p)); // (GX_NOP)
	DCFlushRange(dl, bytes); // (GX reads it from memory)
}

// GXDrv_DrawPolygon, the corners from one made by GXDrv_KeptMake
void GXDrv_DrawKept(FSurfaceInfo *pSurf, const void *dl, FUINT iNumPts, FBITFIELD PolyFlags)
{
	GXDrv_SetBlend(PolyFlags);

	if (pSurf && (PolyFlags & PF_Modulated))
	{
		cur_polycolor.r = pSurf->PolyColor.s.red;
		cur_polycolor.g = pSurf->PolyColor.s.green;
		cur_polycolor.b = pSurf->PolyColor.s.blue;
		cur_polycolor.a = pSurf->PolyColor.s.alpha;
	}

	GXDrv_SetupPolygon(PolyFlags);
#ifdef GXPROF
	prof_framepolys++;
	prof_frameverts += iNumPts;
	part_framepolys[part_cur]++;
#endif

	GX_CallDispList((void *)dl, GXDrv_KeptBytes(iNumPts));
}

// Frames GX is done with (GX_DrawDone at the end of each): a kept one used in
// a frame not counted yet may still be read, it is not written over
UINT32 GXDrv_FramesDone(void)
{
	return texframe;
}

// Kept ones were copied to another place: GX reads them from memory
void GXDrv_KeptMoved(void *at, UINT32 bytes)
{
	DCFlushRange(at, bytes);
}

// The time base, for timing pieces of the drawing (hw_main.c, keptclock)
UINT32 GXDrv_Ticks(void)
{
	return (UINT32)gettime();
}

UINT32 GXDrv_TicksToNs(UINT64 ticks)
{
	return (UINT32)ticks_to_nanosecs(ticks);
}

// Wait for GX to have done all it was given
void GXDrv_Sync(void)
{
	GX_DrawDone();
}

// -----------------+
// Draw2DLine       : Render a 2D line
// -----------------+
void GXDrv_Draw2DLine(F2DCoord *v1, F2DCoord *v2, RGBA_t Color)
{
	float dx, dy, angle;
	GXColor color;

	// a line is a thin polygon
	if (fabsf(v2->x - v1->x) > FLT_EPSILON)
		angle = atanf((v2->y - v1->y)/(v2->x - v1->x));
	else
		angle = (float)(M_PI/2.0);
	dx = sinf(angle) / (float)game_w;
	dy = cosf(angle) / (float)game_h;

	color.r = Color.s.red;
	color.g = Color.s.green;
	color.b = Color.s.blue;
	color.a = Color.s.alpha;

	GXDrv_SetVtx(VTX_POS);
	GXDrv_SetTev(TEV_PASSCLR);
	GXDrv_SetMatColor(color);

	GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, 4);
	GX_Position3f32(v1->x - dx, -(v1->y + dy), 1.0f);
	GX_Position3f32(v2->x - dx, -(v2->y + dy), 1.0f);
	GX_Position3f32(v2->x + dx, -(v2->y - dy), 1.0f);
	GX_Position3f32(v1->x + dx, -(v1->y - dy), 1.0f);
	GX_End();
}

// -----------------+
// ClearBuffer      : Clear the color/alpha/depth buffer(s)
// -----------------+
void GXDrv_ClearBuffer(FBOOLEAN ColorMask, FBOOLEAN DepthMask, FRGBAFloat *ClearColor)
{
	static GXColor color = {0, 0, 0, 255};

	if (ColorMask && ClearColor)
	{
		color.r = (u8)(ClearColor->red * 255.0f);
		color.g = (u8)(ClearColor->green * 255.0f);
		color.b = (u8)(ClearColor->blue * 255.0f);
		color.a = (u8)(ClearColor->alpha * 255.0f);
	}

	GXDrv_SetBlend(DepthMask ? (cur_polyflags | PF_Occlude) : (cur_polyflags & ~PF_Occlude));

	if (!ColorMask && !DepthMask)
		return;

#ifdef GXDIAG
	// depth and nothing else is how the game begins a view
	if (DepthMask && !ColorMask)
		GXDiag_BeginView();
#endif
#ifdef GXPROF
	if (DepthMask && !ColorMask)
		prof_frameview = true;
#endif

	if (ColorMask)
	{
		// GX has no clear to one colour of its own, it takes a polygon
		GXDrv_Begin2D(scr_x, scr_y, scr_w, scr_h);
		GXDrv_SetTev(TEV_PASSCLR);
		GXDrv_SetMatColor(color);
		GXDrv_Quad2D(false);
		GXDrv_End2D();
	}

	if (DepthMask)
		GXDrv_ClearDepth();

#ifdef GXDIAG
	if (DepthMask && !ColorMask && diag_sampling)
		GXDiag_Peek(diag_clearz, NULL);
#endif
}

// -----------------+
// GClipRect        : Defines the 2D hardware clipping window
// -----------------+
void GXDrv_GClipRect(INT32 minx, INT32 miny, INT32 maxx, INT32 maxy, float nearclip)
{
	clip_x = scr_x + (INT32)(minx * scr_scale);
	clip_y = scr_y + (INT32)(miny * scr_scale);
	clip_w = (INT32)((maxx - minx) * scr_scale);
	clip_h = (INT32)((maxy - miny) * scr_scale);
	GXDrv_SetClip();

	near_clipping_plane = nearclip;
	GXDrv_Perspective(fov, ASPECT_RATIO, 0.0f);
}

// -----------------+
// SetTransform     :
// -----------------+
void GXDrv_SetTransform(FTransform *stransform)
{
	static boolean special_splitscreen;
	float used_fov, shear = 0.0f;

#ifdef GXDIAG
	// the game lets go of the view's transform once the world is drawn
	if (!stransform && diag_inview)
		GXDiag_EndView();
#endif

	if (stransform)
	{
		Mtx a, b, c;

		used_fov = stransform->fovxangle;

		// mirroring from Kart
		if (stransform->mirror)
			Mtx_Scale(a, -stransform->scalex, stransform->scaley, -stransform->scalez);
		else if (stransform->flip)
			Mtx_Scale(a, stransform->scalex, -stransform->scaley, -stransform->scalez);
		else
			Mtx_Scale(a, stransform->scalex, stransform->scaley, -stransform->scalez);

		Mtx_RotateX(b, stransform->anglex);
		Mtx_Multiply(a, b, c);
		Mtx_RotateY(a, stransform->angley + 270.0f);
		Mtx_Multiply(c, a, b);
		Mtx_Translate(a, -stransform->x, -stransform->z, -stransform->y);
		Mtx_Multiply(b, a, cur_modelview);

		// Simulate Software's y-shearing
		if (stransform->shearing)
			shear = (FIXED_TO_FLOAT(AIMINGTODY(stransform->viewaiming)) * 2) / BASEVIDHEIGHT;

		special_splitscreen = (stransform->splitscreen == 1);
	}
	else
	{
		used_fov = fov;
		Mtx_Scale(cur_modelview, 1.0f, 1.0f, -1.0f);
	}
	GX_LoadPosMtxImm(cur_modelview, GX_PNMTX0);

	if (special_splitscreen)
	{
		used_fov = atanf(tanf(used_fov*(float)(M_PI/360.0))*0.8f)*(float)(360.0/M_PI);
		GXDrv_Perspective(used_fov, 2*ASPECT_RATIO, shear);
	}
	else
		GXDrv_Perspective(used_fov, ASPECT_RATIO, shear);
}

// ==========================================================================
//                                                                        SKY
// ==========================================================================

// Sky dome code, the same dome the PC driver builds

typedef struct
{
	float x, y, z;
	float u, v;
	UINT8 a;
} skyvertex_t;

typedef struct
{
	UINT8 mode;
	UINT16 vertexcount;
	UINT16 vertexindex;
	boolean use_texture;
} skyloop_t;

#define SKYROWS 4
#define SKYCOLUMNS 64
#define SKYVERTS (2 * SKYROWS * (SKYCOLUMNS * 2 + 2) + SKYCOLUMNS * 2)
#define SKYLOOPS (SKYROWS * 2 + 2)

static skyvertex_t sky_data[SKYVERTS];
static skyloop_t sky_loops[SKYLOOPS];
static INT32 sky_loopcount = 0;
static INT32 sky_lasttex = -1, sky_lastwidth = -1;

static void GXDrv_SkyVertex(skyvertex_t *vbo, INT32 r, INT32 c, boolean yflip, boolean foglayer, float delta, INT32 texw)
{
	const float radians = (float)(M_PI/180.0);
	const float scale = 10000.0f;
	const float maxSideAngle = 60.0f;

	float topAngle = (c / (float)SKYCOLUMNS * 360.0f);
	float sideAngle = (maxSideAngle * (SKYROWS - r) / SKYROWS);
	float height = sinf(sideAngle * radians);
	float realRadius = scale * cosf(sideAngle * radians);
	float x = realRadius * cosf(topAngle * radians);
	float y = (!yflip) ? scale * height : -scale * height;
	float z = realRadius * sinf(topAngle * radians);
	float timesRepeat = (4 * (256.0f / texw));

	vbo->u = vbo->v = 0.0f;
	vbo->a = 255;
	if (!foglayer)
	{
		vbo->a = (r == 0 ? 0 : 255);

		// And the texture coordinates.
		vbo->u = (timesRepeat * c / (float)SKYCOLUMNS);
		if (!yflip)	// Flipped Y is for the lower hemisphere.
			vbo->v = (r / (float)SKYROWS) + 0.5f;
		else
			vbo->v = 1.0f + ((SKYROWS - r) / (float)SKYROWS) + 0.5f;
	}

	if (r != 4)
		y += 300.0f;

	// And finally the vertex.
	vbo->x = x;
	vbo->y = y + delta;
	vbo->z = z;
}

static void GXDrv_BuildSky(INT32 texw)
{
	INT32 c, r, yflip;
	skyvertex_t *vertex_p = sky_data;

	sky_loopcount = 0;
	for (yflip = 0; yflip < 2; yflip++)
	{
		float delta;

		sky_loops[sky_loopcount].mode = GX_TRIANGLEFAN;
		sky_loops[sky_loopcount].vertexindex = (UINT16)(vertex_p - sky_data);
		sky_loops[sky_loopcount].vertexcount = SKYCOLUMNS;
		sky_loops[sky_loopcount].use_texture = false;
		sky_loopcount++;

		for (c = 0; c < SKYCOLUMNS; c++)
			GXDrv_SkyVertex(vertex_p++, 1, c, yflip, true, 0.0f, texw);

		delta = (yflip ? 5.0f : -5.0f) / 128.0f;

		for (r = 0; r < SKYROWS; r++)
		{
			sky_loops[sky_loopcount].mode = GX_TRIANGLESTRIP;
			sky_loops[sky_loopcount].vertexindex = (UINT16)(vertex_p - sky_data);
			sky_loops[sky_loopcount].vertexcount = 2 * SKYCOLUMNS + 2;
			sky_loops[sky_loopcount].use_texture = true;
			sky_loopcount++;

			for (c = 0; c <= SKYCOLUMNS; c++)
			{
				GXDrv_SkyVertex(vertex_p++, r + (yflip ? 1 : 0), c, yflip, false, delta, texw);
				GXDrv_SkyVertex(vertex_p++, r + (yflip ? 0 : 1), c, yflip, false, delta, texw);
			}
		}
	}
}

void GXDrv_RenderSkyDome(INT32 tex, INT32 texture_width, INT32 texture_height, FTransform transform)
{
	Mtx a, b, c;
	INT32 i, j, k;

	if (texture_width <= 0 || !bound_tex)
		return;

#ifdef GXDIAG
	if (diag_sampling)
		diag_count.sky++;
#endif

	GXDrv_SetBlend(PF_Translucent|PF_NoDepthTest|PF_Modulated);
	GXDrv_SetTransform(&transform);

	// Build the sky dome! Yes!
	if (sky_lasttex != tex || sky_lastwidth != texture_width)
	{
		sky_lasttex = tex;
		sky_lastwidth = texture_width;
		GXDrv_BuildSky(texture_width);
	}

	// set transforms
	Mtx_Scale(a, 1.0f, (float)texture_height / 230.0f, 1.0f);
	Mtx_Multiply(cur_modelview, a, b);
	Mtx_RotateY(a, 270.0f);
	Mtx_Multiply(b, a, c);
	GX_LoadPosMtxImm(c, GX_PNMTX0);

	// the dome fades out at the top, with the vertex colours
	GXDrv_SetVtx(VTX_POS_CLR_TEX);
	GXDrv_SetTev(TEV_MODULATE);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GXDrv_BindTexture(bound_tex, 0);

	for (j = 0; j < 2; j++)
	{
		for (i = 0; i < sky_loopcount; i++)
		{
			const skyloop_t *loop = &sky_loops[i];
			const skyvertex_t *v = &sky_data[loop->vertexindex];

			if (j == 0 ? loop->use_texture : !loop->use_texture)
				continue;

			GX_Begin(loop->mode, GX_VTXFMT0, loop->vertexcount);
			for (k = 0; k < loop->vertexcount; k++, v++)
			{
				GX_Position3f32(v->x, v->y, v->z);
				GX_Color4u8(255, 255, 255, v->a);
				GX_TexCoord2f32(v->u, v->v);
			}
			GX_End();
		}
	}

	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_LoadPosMtxImm(cur_modelview, GX_PNMTX0);

	GXDrv_SetBlend(0);
}

// ==========================================================================
//                                                         COPIES OF THE SCREEN
// ==========================================================================

static void GXDrv_FreeScreen(gxscreen_t *screen)
{
	free(screen->data);
	memset(screen, 0, sizeof (*screen));
}

// Copy what the game has drawn into a texture, at half the size if asked
static void GXDrv_GrabScreen(gxscreen_t *screen, boolean half)
{
	const UINT16 width = (UINT16)(half ? scr_w/2 : scr_w);
	const UINT16 height = (UINT16)(half ? scr_h/2 : scr_h);

	if (screen->data && (screen->width != width || screen->height != height))
		GXDrv_FreeScreen(screen);

	if (!screen->data)
	{
		screen->size = GX_GetTexBufferSize(width, height, GX_TF_RGB565, GX_FALSE, 0);
		screen->data = memalign(32, screen->size);
		screen->valid = false;
		if (!screen->data)
			return;
		screen->width = width;
		screen->height = height;
		// (once: the processor never reads or writes this memory again, so
		// nothing of it can come back into its cache; it was done for every
		// copy, every frame of a race, 4800 cache lines each time)
		DCInvalidateRange(screen->data, screen->size);
	}

	// the filter is for what goes to the TV, it would smear this
	GX_SetCopyFilter(GX_FALSE, rmode->sample_pattern, GX_FALSE, rmode->vfilter);
	GX_SetTexCopySrc((u16)scr_x, (u16)scr_y, (u16)scr_w, (u16)scr_h);
	GX_SetTexCopyDst(width, height, GX_TF_RGB565, half ? GX_TRUE : GX_FALSE);
	GX_CopyTex(screen->data, GX_FALSE);
	GX_PixModeSync();
	// the texture cache may hold what was at that address before
	GX_InvalidateTexAll();
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);

	GX_InitTexObj(&screen->obj, screen->data, width, height, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjLOD(&screen->obj, half ? GX_LINEAR : GX_NEAR, half ? GX_LINEAR : GX_NEAR,
		0.0f, 0.0f, 0.0f, GX_DISABLE, GX_DISABLE, GX_ANISO_1);
	screen->valid = true;
	loaded_tex = NULL;
}

static void GXDrv_LoadScreen(gxscreen_t *screen)
{
	GX_LoadTexObj(&screen->obj, GX_TEXMAP0);
	loaded_tex = NULL;
}

// Sryder:	This needs to be called whenever the screen changes resolution in order to reset the screen textures to use
//			a new size
void GXDrv_FlushScreenTextures(void)
{
	if (screentexture.data || startwipe.data || endwipe.data)
		GX_DrawDone();
	GXDrv_FreeScreen(&screentexture);
	GXDrv_FreeScreen(&startwipe);
	GXDrv_FreeScreen(&endwipe);
	GX_InvalidateTexAll();
	loaded_tex = NULL;
}

// Create Screen to fade from
void GXDrv_StartScreenWipe(void)
{
	GXDrv_GrabScreen(&startwipe, false);
}

// Create Screen to fade to
void GXDrv_EndScreenWipe(void)
{
	GXDrv_GrabScreen(&endwipe, false);
}

// Create a texture from the screen.
// This one is taken every frame for the intermission and the heat haze,
// neither needs more than half the size.
void GXDrv_MakeScreenTexture(void)
{
	GXDrv_GrabScreen(&screentexture, true);
}

// Draw the last scene under the intermission
void GXDrv_DrawIntermissionBG(void)
{
	GXDrv_Begin2D(scr_x, scr_y, scr_w, scr_h);
	if (screentexture.valid)
	{
		GXDrv_SetTev(TEV_REPLACE);
		GXDrv_LoadScreen(&screentexture);
		GXDrv_Quad2D(true);
	}
	else
	{
		static const GXColor black = {0, 0, 0, 255};
		GXDrv_SetTev(TEV_PASSCLR);
		GXDrv_SetMatColor(black);
		GXDrv_Quad2D(false);
	}
	GXDrv_End2D();
}

// Do screen fades!
void GXDrv_DoScreenWipe(void)
{
	gxtex_t *fademask = bound_tex; // the fade mask that has been set

	if (!startwipe.valid || !endwipe.valid || !fademask)
		return;

	GXDrv_Begin2D(scr_x, scr_y, scr_w, scr_h);

	// Draw the original screen
	GXDrv_SetTev(TEV_REPLACE);
	GXDrv_LoadScreen(&startwipe);
	GXDrv_Quad2D(true);

	// Draw the end screen that fades in, as far as the mask lets it:
	// its colour from one stage, its alpha from the mask in the next
	GXDrv_LoadScreen(&endwipe);
	GX_LoadTexObj(&fademask->obj, GX_TEXMAP1);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);

	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetNumTevStages(2);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);

	GXDrv_Quad2D(true);

	GX_SetNumTevStages(1);
	GX_SetNumTexGens(1);
	GXDrv_End2D();
}

// The screen was copied into a texture, draw it back bent out of shape
void GXDrv_PostImgRedraw(float points[SCREENVERTS][SCREENVERTS][2])
{
	static const GXColor black = {0, 0, 0, 255};
	INT32 x, y;

	if (!screentexture.valid)
		return;

	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetZCompLoc(GX_TRUE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_FALSE);

	// Draw a black square behind the screen texture,
	// so nothing shows through the edges
	GXDrv_SetVtx(VTX_POS);
	GXDrv_SetTev(TEV_PASSCLR);
	GXDrv_SetMatColor(black);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	GX_Position3f32(-16.0f, -16.0f, 6.0f);
	GX_Position3f32(-16.0f, 16.0f, 6.0f);
	GX_Position3f32(16.0f, 16.0f, 6.0f);
	GX_Position3f32(16.0f, -16.0f, 6.0f);
	GX_End();

	GXDrv_SetVtx(VTX_POS_TEX);
	GXDrv_SetTev(TEV_REPLACE);
	GXDrv_LoadScreen(&screentexture);
	GX_Begin(GX_QUADS, GX_VTXFMT0, (SCREENVERTS-1)*(SCREENVERTS-1)*4);
	for (x = 0; x < SCREENVERTS-1; x++)
	{
		for (y = 0; y < SCREENVERTS-1; y++)
		{
			// the texture has its first line at the top, the grid at the bottom
			const float s1 = (float)x/(SCREENVERTS-1), s2 = (float)(x+1)/(SCREENVERTS-1);
			const float t1 = 1.0f - (float)y/(SCREENVERTS-1), t2 = 1.0f - (float)(y+1)/(SCREENVERTS-1);

			GX_Position3f32(points[x][y][0], points[x][y][1], 4.4f);
			GX_TexCoord2f32(s1, t1);
			GX_Position3f32(points[x][y+1][0], points[x][y+1][1], 4.4f);
			GX_TexCoord2f32(s1, t2);
			GX_Position3f32(points[x+1][y+1][0], points[x+1][y+1][1], 4.4f);
			GX_TexCoord2f32(s2, t2);
			GX_Position3f32(points[x+1][y][0], points[x+1][y][1], 4.4f);
			GX_TexCoord2f32(s2, t1);
		}
	}
	GX_End();

	GXDrv_ForgetState();
}

// The PC stretches its picture onto the window with these two,
// here it is drawn where it belongs to begin with
void GXDrv_MakeScreenFinalTexture(void)
{
}

void GXDrv_DrawScreenFinalTexture(int width, int height)
{
	(void)width;
	(void)height;
}

// -----------------+
// ReadRect         : Read a rectangle region of the truecolor framebuffer
// -----------------+
// Screenshots. Not done, they come out black.
void GXDrv_ReadRect(INT32 x, INT32 y, INT32 width, INT32 height, INT32 dst_stride, UINT16 *dst_data)
{
	(void)x;
	(void)y;
	if (dst_stride == width*3)
		memset(dst_data, 0, (size_t)dst_stride*height);
	else
		memset(dst_data, 0, (size_t)width*height*sizeof (UINT16));
}

// ==========================================================================
//                                                   WHAT GX HAS NO ANSWER FOR
// ==========================================================================

// No shaders: the game falls back to colouring polygons by light level
boolean GXDrv_LoadShaders(void)
{
	return false;
}

void GXDrv_KillShaders(void)
{
}

void GXDrv_SetShader(int shader)
{
	(void)shader;
}

void GXDrv_UnSetShader(void)
{
}

void GXDrv_LoadCustomShader(int number, char *shader, size_t size, boolean fragment)
{
	(void)number;
	(void)shader;
	(void)size;
	(void)fragment;
}

void GXDrv_InitCustomShaders(void)
{
}

// Polygons are drawn as they come
void GXDrv_StartBatching(void)
{
}

void GXDrv_RenderBatches(int *sNumPolys, int *sNumVerts, int *sNumCalls, int *sNumShaders, int *sNumTextures, int *sNumPolyFlags, int *sNumColors)
{
	*sNumPolys = *sNumVerts = *sNumCalls = *sNumShaders = *sNumTextures = *sNumPolyFlags = *sNumColors = 0;
}

// Texture Filter and Anisotropic (GXDrv_TexFilter): the textures there are
// take the new way at once
void GXDrv_SetSpecialState(hwdspecialstate_t IdState, INT32 Value)
{
	FTextureInfo *tmp;

	switch (IdState)
	{
		case HWD_SET_TEXTUREFILTERMODE:
			if (Value == texfiltermode)
				return;
			texfiltermode = Value;
			break;
		case HWD_SET_TEXTUREANISOTROPICMODE:
			if (Value == texaniso)
				return;
			texaniso = Value;
			break;
		default:
			return;
	}

	I_OutputMsg("GX: Texture Filter %d (0 Nearest, 1 Bilinear, 2 Trilinear, 3 Linear_Nearest, 4 Nearest_Linear, 5 Nearest_Mipmap), Anisotropic %d\n",
		(int)texfiltermode, (int)texaniso);

	// (what is waiting to be drawn has its sampling in GX's registers already)
	for (tmp = gr_cachehead; tmp; tmp = tmp->nextmipmap)
	{
		gxtex_t *tex = (gxtex_t *)(size_t)tmp->downloaded;
		if (tex && tex->world)
			GXDrv_TexFilter(tex);
	}
	loaded_tex = NULL;
}

void GXDrv_DrawModel(model_t *model, INT32 frameIndex, float duration, float tics, INT32 nextFrameIndex, FTransform *pos, float scale, UINT8 flipped, FSurfaceInfo *Surface)
{
	(void)model;
	(void)frameIndex;
	(void)duration;
	(void)tics;
	(void)nextFrameIndex;
	(void)pos;
	(void)scale;
	(void)flipped;
	(void)Surface;
}

void GXDrv_CreateModelVBOs(model_t *model)
{
	(void)model;
}

// ==========================================================================
//                                                      WHERE THE TIME GOES
// ==========================================================================

#ifdef GXPROF
// microseconds as milliseconds and tenths, for two %u
#define PROF_MS(us) (unsigned)((us)/1000), (unsigned)(((us)%1000)/100)

void GXDrv_ProfSection(INT32 section)
{
	const u64 now = gettime();

	if (prof_sectionstart)
		prof_frameticks[prof_section] += now - prof_sectionstart;
	// (the drawing's parts are counted while it draws, and it begins with
	// the rest until hw_main.c says otherwise)
	if (prof_section == GXPROF_DRAW && part_start)
		part_frameticks[part_cur] += now - part_start;
	if (section == GXPROF_DRAW)
	{
		part_cur = GXPART_REST;
		part_start = now;
	}
	else
		part_start = 0;
	prof_sectionstart = now;
	prof_section = section;
}

void GXDrv_ProfPart(INT32 part)
{
	if (part_start)
	{
		const u64 now = gettime();
		part_frameticks[part_cur] += now - part_start;
		part_start = now;
	}
	part_cur = part;
}

void GXDrv_ProfCardRead(size_t size)
{
	prof_framereads++;
	prof_framereadsize += (UINT32)size;
}

// Finding where to read on the card (w_wad.c): FatFs walks a file's chain
// of clusters for a seek, see W_WiiHandleFor. Since the last profile lines.
static struct
{
	UINT32 count, most, over1ms;
	u64 us;
} cardseek;

void GXDrv_ProfCardSeek(UINT32 us)
{
	cardseek.count++;
	cardseek.us += us;
	if (us > cardseek.most)
		cardseek.most = us;
	if (us > 1000)
		cardseek.over1ms++;
}

void GXDrv_ProfSoundLoaded(const char *name)
{
	prof_framesounds++;
	snprintf(prof_framesound, sizeof (prof_framesound), "%s", name ? name : "");
}

void GXDrv_ProfViewInWall(void)
{
	prof.inwall++;
}

const void *GXDrv_ProfBoundTexture(void)
{
	return bound_tex ? bound_tex->data : NULL;
}

void GXDrv_ProfSetBack(UINT32 us)
{
	prof.setback++;
	prof.setbacksum += us;
	if (us > prof.setbackmost)
		prof.setbackmost = us;
}

// 0 on the results after a race, 1 on the vote, -1 elsewhere
static INT32 GXProf_BetweenScreen(void)
{
	if (gamestate == GS_INTERMISSION)
		return 0;
	if (gamestate == GS_VOTING)
		return 1;
	return -1;
}

// A frame of the results or the vote is over, it began at prof_lastany
static void GXProf_BetweenFrame(INT32 screen, u64 now, const unsigned int *samples, unsigned int numsamples)
{
	UINT32 length;
	INT32 i;

	if (screen != prof_betweenscreen)
	{
		prof_betweenscreen = screen;
		prof_betweensince = now;
	}
	if (!prof_lastany)
		return;

	length = (UINT32)ticks_to_microsecs(now - prof_lastany);
	profbetween.frames[screen]++;
	profbetween.length[screen] += now - prof_lastany;
	if (length > profbetween.longest)
		profbetween.longest = length;
	for (i = 0; i < PROF_SPREAD - 1 && length > prof_spread[i]; i++)
		;
	profbetween.spread[i]++;
	profbetween.reads += prof_framereads;
	profbetween.readsize += prof_framereadsize;
	profbetween.sounds += prof_framesounds;
	profbetween.textures += prof_frametextures;

	if (length <= PROF_BETWEENLONG)
		return;
	if (profbetween.numlong < PROF_BETWEENKEPT)
	{
		proflong_t *lf = &profbetween.longframes[profbetween.numlong];

		profbetween.screen[profbetween.numlong] = (UINT8)screen;
		// (the first frame of a screen is counted from where the one before
		// it ended, on the screen before: 0 ms into this one)
		lf->tic = (tic_t)(ticks_to_microsecs(now - prof_betweensince)/1000);
		lf->length = length;
		for (i = 0; i < GXPROF_SECTIONS; i++)
			lf->us[i] = (UINT32)ticks_to_microsecs(prof_frameticks[i]);
		lf->reads = prof_framereads;
		lf->readsize = prof_framereadsize;
		lf->sounds = prof_framesounds;
		strcpy(lf->sound, prof_framesound);
		lf->textures = prof_frametextures;
		lf->numsamples = numsamples;
		if (numsamples)
			memcpy(lf->samples, samples, numsamples*WIISAMPLER_WORDS*sizeof (samples[0]));
	}
	profbetween.numlong++;
}

// What the video interrupt saw (piclog): fields is how many fields a picture
// was on (0 when it was not the one that went off), lag how many after its
// game time the one that went on did. Counted with the frame being finished,
// a picture or two after their own: a level's are all counted all the same.
static void GXProf_Picture(UINT32 fields, UINT32 lag)
{
	if (!(prof_frameview && prof_lastframe))
		return;
	if (fields)
		prof.fields[min(fields, PROF_FIELDS - 1)]++;
	prof.lag[min(lag, PROF_FIELDS - 1)]++;
}

// a picture that took the place of the one waiting in the third buffer
static void GXProf_Unshown(void)
{
	if (prof_frameview && prof_lastframe)
		prof.fields[0]++;
}

// A frame is on its way to the TV, the graphics chip has nothing left to do.
static void GXProf_EndFrame(void)
{
	u32 count0 = 0, count1 = 0;
	unsigned int samples[WIISAMPLER_MAX*WIISAMPLER_WORDS], numsamples;
	u64 now;
	INT32 i;

	GXDrv_ProfSection(GXPROF_OTHER);
	now = prof_sectionstart;
	// (the results and the vote are looked at too, but where the game was
	// in them is kept out of the level's places)
	numsamples = I_WiiSamplerFrame(prof_frameview ? 1 : (GXProf_BetweenScreen() >= 0) ? 2 : 0, samples);

	GX_ReadGPMetric(&count0, &count1);

	// Menus and loading screens are left out, and so is the frame that
	// comes after one: what is counted began where the last frame ended.
	if (prof_frameview && prof_lastframe)
	{
		const UINT32 length = (UINT32)ticks_to_microsecs(now - prof_lastframe);

		prof.frames++;
		prof.length += now - prof_lastframe;
		if (length > prof.longest)
			prof.longest = length;
		for (i = 0; i < PROF_SPREAD - 1 && length > prof_spread[i]; i++)
			;
		prof.spread[i]++;
		prof.passes[0] += prof_passes[0];
		prof.passes[1] += prof_passes[1];
		prof.flipwaits += prof_flipwaits;
		prof.handed[0] += prof_handed[0];
		prof.handed[1] += prof_handed[1];

		for (i = 0; i < GXPROF_SECTIONS; i++)
			prof.ticks[i] += prof_frameticks[i];
		for (i = 0; i < GXPARTS; i++)
		{
			prof.parts[i] += part_frameticks[i];
			prof.partpolys[i] += part_framepolys[i];
		}
		for (i = 0; i < GXCOUNTS; i++)
			prof.counts[i] += gxprof_count[i];
		prof.polys += prof_framepolys;
		prof.verts += prof_frameverts;
		prof.texloads += prof_frametexloads;
		prof.reads += prof_framereads;
		prof.readsize += prof_framereadsize;
		prof.sounds += prof_framesounds;

		if (length > PROF_LONGFRAME)
		{
			if (prof.numlong < PROF_LONGFRAMES)
			{
				proflong_t *lf = &prof.longframes[prof.numlong];

				lf->tic = leveltime;
				lf->length = length;
				for (i = 0; i < GXPROF_SECTIONS; i++)
					lf->us[i] = (UINT32)ticks_to_microsecs(prof_frameticks[i]);
				lf->reads = prof_framereads;
				lf->readsize = prof_framereadsize;
				lf->sounds = prof_framesounds;
				strcpy(lf->sound, prof_framesound);
				lf->textures = prof_frametextures;
				lf->numsamples = numsamples;
				if (numsamples)
					memcpy(lf->samples, samples, numsamples*WIISAMPLER_WORDS*sizeof (samples[0]));
			}
			prof.numlong++;
		}

		if (!prof_stretch.frames)
			prof_stretch.tic = leveltime;
		prof_stretch.length += now - prof_lastframe;
		for (i = 0; i < GXPROF_SECTIONS; i++)
			prof_stretch.ticks[i] += prof_frameticks[i];
		for (i = 0; i < GXPARTS; i++)
		{
			prof_stretch.parts[i] += part_frameticks[i];
			prof_stretch.partpolys[i] += part_framepolys[i];
		}
		for (i = 0; i < GXCOUNTS; i++)
			prof_stretch.counts[i] += gxprof_count[i];
		prof_stretch.polys += prof_framepolys;
		if (++prof_stretch.frames >= PROF_STRETCH)
		{
			if (prof_stretch.length > prof.slowest.length)
				prof.slowest = prof_stretch;
			memset(&prof_stretch, 0, sizeof (prof_stretch));
		}

		if (!prof_gpfresh)
		{
			prof.gp[prof_gpmode].frames++;
			prof.gp[prof_gpmode].count[0] += count0;
			prof.gp[prof_gpmode].count[1] += count1;
		}
	}
	prof_lastframe = prof_frameview ? now : 0;

	if (!prof_frameview && GXProf_BetweenScreen() >= 0)
		GXProf_BetweenFrame(GXProf_BetweenScreen(), now, samples, numsamples);
	else
		prof_betweenscreen = -1;
	prof_lastany = now;

	memset(prof_frameticks, 0, sizeof (prof_frameticks));
	memset(part_frameticks, 0, sizeof (part_frameticks));
	memset(part_framepolys, 0, sizeof (part_framepolys));
	memset(gxprof_count, 0, sizeof (gxprof_count));
	prof_framepolys = prof_frameverts = prof_frametexloads = 0;
	prof_framereads = prof_framereadsize = prof_framesounds = prof_frametextures = 0;
	prof_framesound[0] = '\0';
	prof_frameview = false;
	prof_passes[0] = prof_passes[1] = prof_flipwaits = 0;
	prof_handed[0] = prof_handed[1] = 0;

	prof_gpfresh = false;
	if (prof_gpmode < 0 || ++prof_gpturn >= PROF_GPTURN)
	{
		prof_gpmode = (prof_gpmode + 1) % PROF_GPMODES;
		prof_gpturn = 0;
		prof_gpfresh = true;
		GX_SetGPMetric(prof_gpmodes[prof_gpmode].perf0, prof_gpmodes[prof_gpmode].perf1);
	}
	GX_ClearGPMetric();
}

// Where the game was in all of the level's frames, as the timer in
// sdl/i_wii.c counted it: the pieces of the program it was found in most,
// each as the address the piece begins at and how many times. For
// powerpc-eabi-addr2line and the .elf, like the long frames' addresses.
#define PROF_PLACES 144 // at most, in a list
#define PROF_PLACESLINE 8

static void GXProf_Places(INT32 under, unsigned int share)
{
	unsigned int bins, base, step, running, waiting, least, count, i;
	const unsigned int *counts = I_WiiSamplerSpreadCounts(under, &bins, &base, &step, &running, &waiting);
	char line[PROF_PLACESLINE*22 + 1];
	size_t len = 0;

	if (!running)
		return;

	// those with that share of the time or more, fewer if that is too many
	for (least = running/share + 1;; least += least/2 + 1)
	{
		for (count = 0, i = 0; i < bins; i++)
			if (counts[i] >= least)
				count++;
		if (count <= PROF_PLACES)
			break;
	}

	if (!under)
		I_OutputMsg("GX profile, places: the game was seen running %u times and waiting %u times, a place is %u bytes\n",
			running, waiting, step);
	I_OutputMsg("GX profile, places it was %s %u times or more:\n", under ? "in or under" : "in", least);

	for (count = 0, i = 0; i < bins; i++)
	{
		if (counts[i] < least)
			continue;
		len += (size_t)sprintf(line + len, " %08x %u,", base + i*step, counts[i]);
		if (++count == PROF_PLACESLINE)
		{
			I_OutputMsg("GX profile,  %s\n", line);
			count = 0;
			len = 0;
		}
	}
	if (count)
		I_OutputMsg("GX profile,  %s\n", line);
}

// Where the game was at a few moments of a long frame: an address in the
// program, and the ones it was going to return to. "Waiting" is for when
// something else had the processor, the sound mixer for one, and the game
// was held up or kept out.
static void GXProf_LongFrameSamples(const proflong_t *lf)
{
	unsigned int j;

	for (j = 0; j < lf->numsamples; j++)
	{
		const unsigned int *sample = &lf->samples[j*WIISAMPLER_WORDS];
		char callers[(WIISAMPLER_WORDS - 3)*9 + 1];
		size_t len = 0;
		unsigned int k;

		callers[0] = '\0';
		for (k = 3; k < WIISAMPLER_WORDS && sample[k]; k++)
			len += (size_t)sprintf(callers + len, " %08x", sample[k]);

		I_OutputMsg("GX profile,   %u ms into it the game was %s at %08x (link %08x), called from%s\n",
			sample[0]>>1, (sample[0] & 1) ? "running" : "waiting", sample[1], sample[2], callers);
	}
}

// How the results and the vote after the race went, and start again
static void GXProf_BetweenReport(void)
{
	static const char *const screens[2] = {"the results", "the vote"};
	const UINT32 n = profbetween.frames[0] + profbetween.frames[1];
	UINT32 i;

	if (n)
	{
		I_OutputMsg("GX profile, after the race: %s %u frames in %u.%u s, %s %u frames in %u.%u s, longest %u.%u ms\n",
			screens[0], (unsigned)profbetween.frames[0], PROF_MS((UINT32)(ticks_to_microsecs(profbetween.length[0])/1000)),
			screens[1], (unsigned)profbetween.frames[1], PROF_MS((UINT32)(ticks_to_microsecs(profbetween.length[1])/1000)),
			PROF_MS(profbetween.longest));
		I_OutputMsg("GX profile, after the race, frames up to %u.%u ms: %u, to %u.%u ms: %u, to %u.%u ms: %u, to %u.%u ms: %u, longer: %u\n",
			PROF_MS(prof_spread[0]), (unsigned)profbetween.spread[0], PROF_MS(prof_spread[1]), (unsigned)profbetween.spread[1],
			PROF_MS(prof_spread[2]), (unsigned)profbetween.spread[2], PROF_MS(prof_spread[3]), (unsigned)profbetween.spread[3],
			(unsigned)profbetween.spread[4]);
		I_OutputMsg("GX profile, after the race, read from the card: %u lumps, %u KB; %u sounds loaded, %u textures made\n",
			(unsigned)profbetween.reads, (unsigned)(profbetween.readsize>>10), (unsigned)profbetween.sounds, (unsigned)profbetween.textures);

		for (i = 0; i < min(profbetween.numlong, PROF_BETWEENKEPT); i++)
		{
			const proflong_t *lf = &profbetween.longframes[i];

			I_OutputMsg("GX profile, long frame on %s %u.%u s in: %u.%u ms (game %u.%u, drawing %u.%u, GX %u.%u, rest %u.%u), "
				"%u lumps %u KB from the card, %u sounds%s%s%s, %u textures\n",
				screens[profbetween.screen[i]], (unsigned)(lf->tic/1000), (unsigned)((lf->tic%1000)/100), PROF_MS(lf->length),
				PROF_MS(lf->us[GXPROF_GAME]), PROF_MS(lf->us[GXPROF_DRAW]), PROF_MS(lf->us[GXPROF_GXWAIT]),
				PROF_MS(lf->us[GXPROF_OTHER] + lf->us[GXPROF_IDLE]),
				(unsigned)lf->reads, (unsigned)(lf->readsize>>10), (unsigned)lf->sounds,
				lf->sound[0] ? " (" : "", lf->sound, lf->sound[0] ? ")" : "", (unsigned)lf->textures);
			GXProf_LongFrameSamples(lf);
		}
		if (profbetween.numlong > PROF_BETWEENKEPT)
			I_OutputMsg("GX profile, and %u more long frames after the race\n", (unsigned)(profbetween.numlong - PROF_BETWEENKEPT));
	}
	memset(&profbetween, 0, sizeof (profbetween));
}

// The drawing's parts and the walk's counts over n frames, each frame's share
static void GXProf_PartsReport(const char *which, const u64 *parts, const UINT32 *partpolys, const u64 *counts, UINT32 n)
{
	UINT32 us[GXPARTS];
	INT32 i;

	for (i = 0; i < GXPARTS; i++)
		us[i] = (UINT32)(ticks_to_microsecs(parts[i])/n);
	I_OutputMsg("GX profile, %s drawing: walls, floors and ceilings %u.%u ms (%u polygons), sprites %u.%u ms (%u), see-through %u.%u ms (%u), sky %u.%u ms (%u), skybox %u.%u ms (%u), the rest (HUD, 2D) %u.%u ms (%u)\n",
		which,
		PROF_MS(us[GXPART_BSP]), (unsigned)(partpolys[GXPART_BSP]/n),
		PROF_MS(us[GXPART_SPRITES]), (unsigned)(partpolys[GXPART_SPRITES]/n),
		PROF_MS(us[GXPART_TRANSLUCENT]), (unsigned)(partpolys[GXPART_TRANSLUCENT]/n),
		PROF_MS(us[GXPART_SKY]), (unsigned)(partpolys[GXPART_SKY]/n),
		PROF_MS(us[GXPART_SKYBOX]), (unsigned)(partpolys[GXPART_SKYBOX]/n),
		PROF_MS(us[GXPART_REST]), (unsigned)(partpolys[GXPART_REST]/n));
	I_OutputMsg("GX profile, %s walk (a skybox's with it): %u nodes, %u subsectors, %u segs looked at, %u of them drawn, %u floors and ceilings, %u sprites\n",
		which,
		(unsigned)(counts[GXCOUNT_NODES]/n), (unsigned)(counts[GXCOUNT_SUBS]/n), (unsigned)(counts[GXCOUNT_SEGS]/n),
		(unsigned)(counts[GXCOUNT_WALLSEGS]/n), (unsigned)(counts[GXCOUNT_PLANES]/n), (unsigned)(counts[GXCOUNT_SPRITES]/n));
}

void GXDrv_ProfReport(void)
{
	const UINT32 n = prof.frames;
	UINT32 us[GXPROF_SECTIONS];
	INT32 i;

	if (!n)
	{
		// (joined on the results or the vote: nothing of a race to say)
		GXProf_BetweenReport();
		return;
	}

	for (i = 0; i < GXPROF_SECTIONS; i++)
		us[i] = (UINT32)(ticks_to_microsecs(prof.ticks[i])/n);

	I_OutputMsg("GX profile, map %d: %u frames, %u.%u ms each, longest %u.%u ms\n"
		"GX profile, frames up to %u.%u ms: %u, to %u.%u ms: %u, to %u.%u ms: %u, to %u.%u ms: %u, longer: %u\n"
		"GX profile, of each frame: game %u.%u ms, drawing %u.%u ms, waiting for GX %u.%u ms, idle %u.%u ms, other %u.%u ms\n"
		"GX profile, in each frame: %u polygons, %u vertices, %u texture changes\n",
		(int)prof.map, (unsigned)n, PROF_MS((UINT32)(ticks_to_microsecs(prof.length)/n)), PROF_MS(prof.longest),
		PROF_MS(prof_spread[0]), (unsigned)prof.spread[0], PROF_MS(prof_spread[1]), (unsigned)prof.spread[1],
		PROF_MS(prof_spread[2]), (unsigned)prof.spread[2], PROF_MS(prof_spread[3]), (unsigned)prof.spread[3], (unsigned)prof.spread[4],
		PROF_MS(us[GXPROF_GAME]), PROF_MS(us[GXPROF_DRAW]), PROF_MS(us[GXPROF_GXWAIT]), PROF_MS(us[GXPROF_IDLE]), PROF_MS(us[GXPROF_OTHER]),
		(unsigned)(prof.polys/n), (unsigned)(prof.verts/n), (unsigned)(prof.texloads/n));
	GXProf_PartsReport("of each frame's", prof.parts, prof.partpolys, prof.counts, n);

	// What the TV got: a picture that was on one field is a sixtieth of a
	// second of the game (a fiftieth on a 50 Hz TV), one that stayed for two
	// is a thirtieth. "None" can only be when nothing waits for the TV.
	// On time is two fields after the game time in it (see xfb): one that
	// is later shows the game a step further on than the one before it.
	I_OutputMsg("GX profile, the TV has %d fields a second; pictures that were on one field: %u, on two: %u, on three: %u, on more: %u, on none: %u\n"
		"GX profile, pictures that went on the TV two fields after their game time: %u, three: %u, more: %u, sooner: %u\n"
		"GX profile, pictures handed over at once: %u, that waited in the third buffer: %u, that waited for a buffer to copy into: %u; passes of the main loop that waited for a field to begin: %u, that began in one at once: %u\n",
		(int)GXDrv_RefreshRate(),
		(unsigned)prof.fields[1], (unsigned)prof.fields[2], (unsigned)prof.fields[3], (unsigned)prof.fields[4], (unsigned)prof.fields[0],
		(unsigned)prof.lag[2], (unsigned)prof.lag[3], (unsigned)prof.lag[4], (unsigned)(prof.lag[0] + prof.lag[1]),
		(unsigned)prof.handed[0], (unsigned)prof.handed[1], (unsigned)prof.flipwaits, (unsigned)prof.passes[1], (unsigned)prof.passes[0]);
	// (i_time.c: how uneven the steps from one picture to the next would
	// have been with the clock read whenever the pass got to begin)
	if (prof.setback)
		I_OutputMsg("GX profile, the game's clock was the begin of the TV's field in %u passes: %u.%u ms before the pass began on average, %u.%u ms at the most\n",
			(unsigned)prof.setback, PROF_MS((UINT32)(prof.setbacksum/prof.setback)), PROF_MS(prof.setbackmost));

	I_OutputMsg("GX profile, textures made after the level had started: %u, %u KB\n",
		(unsigned)prof.latetex, (unsigned)(prof.latetexsize>>10));
	// (since the level before was left: its load and race)
	if (cmprmade.count || cmprmade.holes || cmprmade.coarse)
		I_OutputMsg("GX profile, textures made compressed since the level was loaded: %u, %u KB, %u KB less than paletted; %u ms compressing them, the longest %u.%u ms; %u were left paletted for their holes, %u as they came out too coarse\n",
			(unsigned)cmprmade.count, (unsigned)(cmprmade.bytes>>10), (unsigned)(cmprmade.saved>>10),
			(unsigned)ticks_to_millisecs(cmprmade.ticks), PROF_MS((UINT32)ticks_to_microsecs(cmprmade.most)), (unsigned)cmprmade.holes, (unsigned)cmprmade.coarse);
	if (cmprblocks)
		I_OutputMsg("GX profile, compressed blocks since the level was loaded: %u, %u of them (%u%%) the same as one worked out before\n",
			(unsigned)cmprblocks, (unsigned)cmprhits, (unsigned)(((UINT64)cmprhits * 100) / cmprblocks));
	cmprblocks = cmprhits = 0;
	memset(&cmprmade, 0, sizeof (cmprmade));
	I_OutputMsg("GX profile, textures let go of to make room for others: %u, %u KB\n",
		(unsigned)texdropped, (unsigned)(texdroppedbytes>>10));
	I_OutputMsg("GX profile, read from the card while it ran: %u lumps, %u KB, and %u sounds loaded\n",
		(unsigned)prof.reads, (unsigned)(prof.readsize>>10), (unsigned)prof.sounds);
	I_OutputMsg("GX profile, finding where to read on the card since the lines before: %u times, %u ms in all, %u over 1 ms, the longest %u.%u ms\n",
		(unsigned)cardseek.count, (unsigned)(cardseek.us/1000), (unsigned)cardseek.over1ms, PROF_MS(cardseek.most));
	memset(&cardseek, 0, sizeof (cardseek));
	I_OutputMsg("GX profile, views drawn with the camera inside a wall (a sector with its ceiling on its floor): %u\n",
		(unsigned)prof.inwall);
	HWR_WiiWallReport(); // where those were, and walls that flickered

	// The stops, one by one. (A level's clock starts with the countdown,
	// the race itself begins some seven seconds in.)
	for (i = 0; i < (INT32)min(prof.numlong, PROF_LONGFRAMES); i++)
	{
		const proflong_t *lf = &prof.longframes[i];

		I_OutputMsg("GX profile, long frame %u.%u s in: %u.%u ms (game %u.%u, drawing %u.%u, GX %u.%u, rest %u.%u), "
			"%u lumps %u KB from the card, %u sounds%s%s%s, %u textures\n",
			(unsigned)(lf->tic/TICRATE), (unsigned)((lf->tic%TICRATE)*10/TICRATE), PROF_MS(lf->length),
			PROF_MS(lf->us[GXPROF_GAME]), PROF_MS(lf->us[GXPROF_DRAW]), PROF_MS(lf->us[GXPROF_GXWAIT]),
			PROF_MS(lf->us[GXPROF_OTHER] + lf->us[GXPROF_IDLE]),
			(unsigned)lf->reads, (unsigned)(lf->readsize>>10), (unsigned)lf->sounds,
			lf->sound[0] ? " (" : "", lf->sound, lf->sound[0] ? ")" : "", (unsigned)lf->textures);

		GXProf_LongFrameSamples(lf);
	}
	if (prof.numlong > PROF_LONGFRAMES)
		I_OutputMsg("GX profile, and %u more long frames\n", (unsigned)(prof.numlong - PROF_LONGFRAMES));

	if (prof.slowest.frames)
	{
		const UINT32 m = prof.slowest.frames;

		for (i = 0; i < GXPROF_SECTIONS; i++)
			us[i] = (UINT32)(ticks_to_microsecs(prof.slowest.ticks[i])/m);

		I_OutputMsg("GX profile, slowest %u frames in a row, %u seconds into the level: %u.%u ms each\n"
			"GX profile, of each of those: game %u.%u ms, drawing %u.%u ms, waiting for GX %u.%u ms, idle %u.%u ms, other %u.%u ms, %u polygons\n",
			(unsigned)m, (unsigned)(prof.slowest.tic/TICRATE), PROF_MS((UINT32)(ticks_to_microsecs(prof.slowest.length)/m)),
			PROF_MS(us[GXPROF_GAME]), PROF_MS(us[GXPROF_DRAW]), PROF_MS(us[GXPROF_GXWAIT]), PROF_MS(us[GXPROF_IDLE]), PROF_MS(us[GXPROF_OTHER]),
			(unsigned)(prof.slowest.polys/m));
		{
			u64 counts[GXCOUNTS];
			for (i = 0; i < GXCOUNTS; i++)
				counts[i] = prof.slowest.counts[i];
			GXProf_PartsReport("of those frames'", prof.slowest.parts, prof.slowest.partpolys, counts, m);
		}
	}

	// what the graphics chip counted, for each frame of the ones it was counting that in
	if (prof.gp[0].frames)
		I_OutputMsg("GX profile, graphics chip: waiting for something to draw %u.%u ms of %u.%u ms\n",
			PROF_MS((UINT32)(prof.gp[0].count[0]/prof.gp[0].frames/PROF_GPCLOCK)),
			PROF_MS((UINT32)(prof.gp[0].count[1]/prof.gp[0].frames/PROF_GPCLOCK)));
	if (prof.gp[1].frames)
		I_OutputMsg("GX profile, graphics chip: transform held up by what comes after it %u.%u ms, textures waiting for memory %u.%u ms\n",
			PROF_MS((UINT32)(prof.gp[1].count[0]/prof.gp[1].frames/PROF_GPCLOCK)),
			PROF_MS((UINT32)(prof.gp[1].count[1]/prof.gp[1].frames/PROF_GPCLOCK)));
	if (prof.gp[2].frames)
		I_OutputMsg("GX profile, graphics chip: %u triangles, %u texels\n",
			(unsigned)(prof.gp[2].count[0]/prof.gp[2].frames), (unsigned)(prof.gp[2].count[1]/prof.gp[2].frames));
	if (prof.gp[3].frames)
		I_OutputMsg("GX profile, graphics chip: %u vertices, %u texture cache misses\n",
			(unsigned)(prof.gp[3].count[0]/prof.gp[3].frames), (unsigned)(prof.gp[3].count[1]/prof.gp[3].frames));

	GXProf_Places(0, 400);
	GXProf_Places(1, 100);

	// what came after the race
	GXProf_BetweenReport();

	// how the sound fared meanwhile
	I_SoundLateReport(true);
	S_WantedSfxReport(true);

	// and the network, if there was a game over it
	NetWaitReport(true);

	// once is enough
	GXDrv_ProfReset(prof.map);
}

void GXDrv_ProfReset(INT32 map)
{
	memset(&prof, 0, sizeof (prof));
	memset(&prof_stretch, 0, sizeof (prof_stretch));
	HWR_WiiWallReset();
	prof.map = map;
	prof_lastframe = 0;
	memset(&profbetween, 0, sizeof (profbetween));
	prof_betweenscreen = -1;
	prof_lastany = 0; // (the frame the load was in is not one of them)

	I_SoundLateReport(false);
	S_WantedSfxReport(false);
	NetWaitReport(false);
	I_WiiSamplerSpreadClear();
	I_WiiSamplerStart(); // this is the main thread, and menus are not looked at
}
#endif

// ==========================================================================
//                                                          STARTING AND FRAMES
// ==========================================================================

// A field of the TV's begins. (Called from the video interrupt, after what
// VIDEO_Flush left for it has been done: a picture handed over before this
// is the one on the TV from here on. One handed over in here goes out with
// the field after this one; libogc's VIDEO_SetNextFramebuffer and
// VIDEO_Flush only hold interrupts off, they may be called from here.)
static void GXDrv_Retrace(u32 count)
{
	const u32 now = gettick();

	if (vi_fields)
		vi_period = now - vi_tick;
	vi_tick = now;
	vi_fields++;

	if (xfb_next >= 0)
	{
		const u32 in = piclog_in;

		if (in - piclog_out < PICLOG)
		{
			piclog_fields[in % PICLOG] = (UINT8)((xfb_shown >= 0) ? min(vi_fields - shown_since, 255) : 0);
			piclog_lag[in % PICLOG] = (UINT8)min(vi_fields - xfb_gamefield[xfb_next], 255);
			piclog_in = in + 1;
		}
		xfb_shown = xfb_next;
		shown_since = vi_fields;
		xfb_next = -1;
	}
	if (xfb_queued >= 0)
	{
		VIDEO_SetNextFramebuffer(xfb[xfb_queued]);
		VIDEO_Flush();
		xfb_next = xfb_queued;
		xfb_queued = -1;
	}

	if (vi_chain)
		vi_chain(count);
}

// How many fields a second the TV mode has
INT32 GXDrv_RefreshRate(void)
{
	const GXRModeObj *mode = rmode ? rmode : VIDEO_GetPreferredMode(NULL);
	const u32 tv = mode ? (mode->viTVMode >> 2) : VI_NTSC;

	return (tv == VI_PAL || tv == VI_DEBUG_PAL) ? 50 : 60;
}

// and how long one lasts, in ticks: as measured, if that is believable
static u32 GXDrv_FieldTicks(void)
{
	const u32 nominal = (u32)microsecs_to_ticks(1000000/GXDrv_RefreshRate());
	const u32 seen = vi_period;

	return (seen > nominal - nominal/8 && seen < nominal + nominal/8) ? seen : nominal;
}

/**	\brief	The GXDrv_SinceField function

	\param	us	microseconds since the field the TV is showing began

	\return	false when that is not known

	For the game's clock (i_time.c). A pass of the main loop begins when it
	gets to: a little after a field does when it waited for one, the sound
	mixer permitting, and some milliseconds into one when the pass before
	was a long one. Its picture goes out with a field all the same, so what
	it shows has to be the game at a whole number of fields after the picture
	before, or things move in steps that are not all the same size. The
	field is kept (pass_field): the picture goes out two after it, and the
	next pass begins in another one.
*/
boolean GXDrv_SinceField(UINT32 *us)
{
	u32 level, since;

	level = IRQ_Disable();
	since = gettick() - vi_tick;
	pass_field = vi_fields;
	IRQ_Restore(level);

	if (!rmode || vi_dead || !vi_fields)
		return false;

	// (one that was not counted, or none for a while: the clock as it is)
	if (since > 2*GXDrv_FieldTicks())
		return false;

	*us = (UINT32)ticks_to_microsecs(since);
	return true;
}

/**	\brief	The GXDrv_PicturesPerSecond function

	\param	fps	pictures that go out to the TV in a second, these days

	\return	false when that is not known

	For the figure in the corner of the screen. The game works that out from
	how long one frame in three took from end to end, the long ones more
	often than the short ones: with a picture on every field and the game's
	tic run in seven passes of twelve, which end that much later than the
	other five, it read 42 to 50 through an online race that the TV got 58
	pictures a second of (the twenty-eighth build's log and capture).
*/
boolean GXDrv_PicturesPerSecond(double *fps)
{
	const u32 field = GXDrv_FieldTicks();
	UINT32 i, fields = 0;

	if (!rmode || vi_dead || shownhave < SHOWNPICS/4)
		return false;

	for (i = 0; i < shownhave; i++)
		fields += shownpics[i];
	if (!fields)
		return false;

	*fps = ((double)TB_TIMER_CLOCK * 1000.0 / (double)field) * (double)shownhave / (double)fields;
	return true;
}

// Until a field other than this one has begun
static void GXDrv_AwaitField(u32 field)
{
	INT32 tries;

	if (vi_dead || vi_fields != field)
		return;

	for (tries = 0; tries < 4 && vi_fields == field; tries++)
		VIDEO_WaitVSync();

	if (vi_fields == field)
	{
		// (nothing known that would do this; a game at a quarter of its
		// speed for good would be a poor way of finding out)
		vi_dead = true;
		I_OutputMsg("GX: the TV's fields are not being counted, pictures go out without waiting for them from here on\n");
	}
}

/**	\brief	The GXDrv_FieldSpare function

	\param	left	microseconds until the next field begins, 0 if one has since the pass began

	\return	whether the next pass of the main loop should wait for that field

	Once in every pass of the main loop, when the picture has been handed
	over. The next pass has to begin in another field than this one did (see
	xfb): a short one waits for the next, a long one goes on at once.
*/
boolean GXDrv_FieldSpare(UINT32 *left)
{
	const u32 field = GXDrv_FieldTicks();
	u32 level, since;
	boolean same;

	*left = 0;
	if (vi_dead)
		return false;

	level = IRQ_Disable();
	same = (vi_fields == pass_field);
	since = gettick() - vi_tick;
	IRQ_Restore(level);

#ifdef GXPROF
	prof_passes[same ? 1 : 0]++;
#endif
	if (same && since < field)
		*left = (UINT32)ticks_to_microsecs(field - since);
	return same;
}

/**	\brief	The GXDrv_FieldWait function

	\param	wait	what GXDrv_FieldSpare said

	The pass is over, the next one begins: with the next field if asked.
*/
void GXDrv_FieldWait(boolean wait)
{
	if (wait)
		GXDrv_AwaitField(pass_field);
}

// -----------------+
// Init             : SDL has started GX and the TV mode by now
// -----------------+
boolean GXDrv_Init(void)
{
	INT32 i;

	if (xfb[0])
		return true;

	rmode = VIDEO_GetPreferredMode(NULL);
	if (!rmode)
		return false;

	vi_chain = VIDEO_SetPostRetraceCallback(GXDrv_Retrace);
	I_OutputMsg("GX: TV mode %u (%s), %d fields a second, %u x %u drawn, %u lines shown\n",
		(unsigned)(rmode->viTVMode >> 2),
		(rmode->viTVMode & 3) == VI_PROGRESSIVE ? "progressive" : (rmode->viTVMode & 3) == VI_NON_INTERLACE ? "not interlaced" : "interlaced",
		(int)GXDrv_RefreshRate(), (unsigned)rmode->fbWidth, (unsigned)rmode->efbHeight, (unsigned)rmode->xfbHeight);

	// SDL keeps the ones it made to itself
	for (i = 0; i < NUMXFB; i++)
	{
		void *fb = SYS_AllocateFramebuffer(rmode);
		if (!fb)
		{
			while (i--)
			{
				free(MEM_K1_TO_K0(xfb[i]));
				xfb[i] = NULL;
			}
			return false;
		}
		xfb[i] = MEM_K0_TO_K1(fb);
		VIDEO_ClearFrameBuffer(rmode, xfb[i], COLOR_BLACK);
	}

	// grey until the game says otherwise
	for (i = 0; i < 256; i++)
	{
		gametlut[i] = (u16)(0x8000 | ((i >> 3) << 10) | ((i >> 3) << 5) | (i >> 3));
		gamepalette[i][0] = gamepalette[i][1] = gamepalette[i][2] = (UINT8)i;
		GXDrv_SetHalvePalette(i);
	}

	// (here and not when the console starts: the software renderer has
	// no use for it and needs the memory in the heap)
	if (!texpool.base)
	{
		void *base = I_WiiTakeMEM2(TEXPOOL_SIZE, TEXPOOL_LEAVE);

		if (GXDrv_PoolCreate(base, TEXPOOL_SIZE))
			WiiDL_OnDamage(GXDrv_PoolDamaged);
		I_OutputMsg("GX: %u KB kept apart for textures, %u KB of it for the ones that stay from level to level; %u KB free for the rest\n",
			(unsigned)(texpool.size>>10), (unsigned)(texpool.part[TEXPART_KEPT].size>>10), (unsigned)(I_GetFreeMem(NULL)>>10));
	}

	return true;
}

/**	\brief	The GXDrv_Surface function

	\param	w	width of the game's video mode
	\param	h	height of the game's video mode

	The mode keeps its shape and is made as big as fits the TV mode.
*/
void GXDrv_Surface(INT32 w, INT32 h)
{
	static const GXColor black = {0, 0, 0, 255};
	const INT32 efbwidth = rmode->fbWidth, efbheight = rmode->efbHeight;

	if (w < 1 || h < 1)
		return;

	GXDrv_FlushScreenTextures();

	game_w = w;
	game_h = h;
	scr_scale = min((float)efbwidth/w, (float)efbheight/h);
	// copies of the screen are made in blocks of 4 pixels
	scr_w = ((INT32)(w * scr_scale)) & ~3;
	scr_h = ((INT32)(h * scr_scale)) & ~3;
	scr_x = ((efbwidth - scr_w)/2) & ~1;
	scr_y = ((efbheight - scr_h)/2) & ~1;

	GXDrv_SetStates();

	// the edges the game doesn't draw to
	GXDrv_Begin2D(0, 0, efbwidth, efbheight);
	GXDrv_SetTev(TEV_PASSCLR);
	GXDrv_SetMatColor(black);
	GXDrv_Quad2D(false);
	GXDrv_End2D();

	GXDrv_SetTransform(NULL);
	GXDrv_GClipRect(0, 0, w, h, NZCLIP_PLANE);

	HWR_Startup();
}

// A level loaded in someone else's net game runs the tics it missed before
// it shows anything (d_main.c), and then draws its first picture once
// without showing it: that makes every texture the view needs, a fifth of
// a second on a big level, while the TV still has the picture from before.
static boolean hidepicture = false;

void GXDrv_HidePicture(boolean hide)
{
	hidepicture = hide;
}

// A buffer that is not on the TV and not waiting to be, -1 if all three are
// (with interrupts held off)
static INT32 GXDrv_FreeBuffer(void)
{
	INT32 i;

	for (i = 1; i <= NUMXFB; i++)
	{
		const INT32 fb = (xfb_last + i) % NUMXFB;

		if (fb != xfb_shown && fb != xfb_next && fb != xfb_queued)
			return fb;
	}
	return -1;
}

static void GXDrv_ShownPicture(UINT8 fields)
{
	shownpics[shownnext] = fields;
	shownnext = (shownnext + 1) % SHOWNPICS;
	if (shownhave < SHOWNPICS)
		shownhave++;
}

/**	\brief	The GXDrv_FinishUpdate function

	\param	waitvbl	wait for video sync

	The EFB is left as it is, the game draws over what it drew before.
	The picture goes into a buffer that is free and is handed over at once
	when that puts it on the TV two fields after its game time or later,
	else it waits in the third buffer for the video interrupt (see xfb).
	The only wait is for a buffer, when all three are taken; without one
	(waitvbl 0) the newest picture takes the place of the one waiting.
*/
void GXDrv_FinishUpdate(INT32 waitvbl)
{
	u32 level;
	INT32 fb, handed;
	boolean unshown = false;

#ifdef GXDIAG
	if (diag_inview) // a view that was never finished
		GXDiag_EndView();
#endif

	if (hidepicture)
	{
		// drawn for the textures it needed made, and nobody is to see it
		GX_DrawDone();
		texframe++;
		return;
	}

	level = IRQ_Disable();
	fb = vi_dead ? -1 : GXDrv_FreeBuffer();
	IRQ_Restore(level);

	if (fb < 0 && waitvbl && !vi_dead)
	{
		// the chip can get on with what it was sent meanwhile
		GX_Flush();
#ifdef GXPROF
		GXDrv_ProfSection(GXPROF_IDLE);
		prof_flipwaits++;
#endif
		// (the next field puts the one handed over on the TV and frees the
		// one that was there)
		while (fb < 0 && !vi_dead)
		{
			GXDrv_AwaitField(vi_fields);
			level = IRQ_Disable();
			fb = GXDrv_FreeBuffer();
			IRQ_Restore(level);
		}
	}
	if (fb < 0 && !vi_dead)
	{
		level = IRQ_Disable();
		if (xfb_queued >= 0)
		{
			fb = xfb_queued;
			xfb_queued = -1;
			unshown = true;
		}
		IRQ_Restore(level);
	}
	if (fb < 0)
		fb = (xfb_last + 1) % NUMXFB; // (nothing is counted: one after the other)

#ifdef GXPROF
	GXDrv_ProfSection(GXPROF_GXWAIT);
#endif
	GX_CopyDisp(xfb[fb], GX_FALSE);
	GX_DrawDone();
	texframe++; // nothing is waiting to be drawn with any texture now
	xfb_last = fb;

	level = IRQ_Disable();
	xfb_gamefield[fb] = pass_field;
	if (vi_dead || (xfb_next < 0 && xfb_queued < 0 && (vi_fields != pass_field || !waitvbl)))
	{
		VIDEO_SetNextFramebuffer(xfb[fb]);
		VIDEO_Flush();
		if (!vi_dead)
			xfb_next = fb;
		handed = 0;
	}
	else
	{
		// (one still waiting can only be one that went in this field, as
		// this did: the newest goes)
		if (xfb_queued >= 0)
			unshown = true;
		xfb_queued = fb;
		handed = 1;
	}
	IRQ_Restore(level);

	if (vi_dead)
		GXDrv_ShownPicture(1);
	if (unshown)
		GXDrv_ShownPicture(0);

	// what went on the TV since the last picture
	while (piclog_out != piclog_in)
	{
		const u32 out = piclog_out % PICLOG;
		const UINT8 fields = piclog_fields[out], lag = piclog_lag[out];

		piclog_out++;
		if (fields)
			GXDrv_ShownPicture(fields);
#ifdef GXPROF
		GXProf_Picture(fields, lag);
#else
		(void)lag;
#endif
	}

#ifdef GXPROF
	prof_handed[handed]++;
	if (unshown)
		GXProf_Unshown();
	GXProf_EndFrame();
#else
	(void)handed;
#endif
}

#endif // _WII && HWRENDER
