// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Wii specific bits that need libogc directly

#ifdef _WII

#include <gccore.h>
#include <wiiuse/wpad.h>
#include <wiikeyboard/keyboard.h>
#include <ogc/usbmouse.h>
#include <ogc/usbstorage.h>
#include <ogc/lwp_watchdog.h>
#include <tuxedo/thread.h>
#include <sdcard/wiisd_io.h>
#include <dvm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <unistd.h>
#include <sys/stat.h>

#include "wiipool.h"

// kept clear of the game's headers, their types collide with libogc's
void I_WiiShowMessage(const char *title, const char *msg, int videoup);
unsigned int I_WiiFreeHeap(void);
unsigned int I_WiiFreeHeapQuick(void);
void I_WiiFreeHeapShape(unsigned int *pieces, unsigned int *atend);
static void I_WiiSoundPool(void);
void *I_WiiTakeMEM2(unsigned int size, unsigned int leave);
void *I_WiiTakeMEM1(unsigned int most, unsigned int least, unsigned int *size);
unsigned int I_WiiLargestFree(void);
void I_WiiPoll(void);
int I_WiiQuitRequested(void);
int I_WiiRemoteTilt(int chan, int *tenths);
void I_WiiPowerOff(void);
int I_WiiAheadNote(const char *line);
unsigned int I_WiiAheadCount(void);
const char *I_WiiAheadLine(unsigned int i);
unsigned int I_WiiAheadSave(void);
void I_WiiSamplerStart(void);
unsigned int I_WiiSamplerFrame(int counting, unsigned int *out);
const unsigned int *I_WiiSamplerSpreadCounts(int under, unsigned int *bins, unsigned int *base, unsigned int *step,
	unsigned int *running, unsigned int *waiting);
void I_WiiSamplerSpreadClear(void);
unsigned int I_WiiThreadAhead(void);
unsigned int I_WiiThreadPriority(void);
int I_WiiOnMainThread(void);
int I_WiiFreeLater(void *p);
void *I_WiiFreeNow(void);
static void I_WiiLibraryMemory(void);
// C++'s new and delete, see I_WiiLibraryMemory
void *_Znwj(size_t size);
void *_Znaj(size_t size);
void _ZdlPv(void *p);
void _ZdaPv(void *p);
void _ZdlPvj(void *p, size_t size);
void _ZdaPvj(void *p, size_t size);

// the game's main, SDL's headers gave it this name
#undef main
int SDL_main(int argc, char **argv);

// libogc gives the main thread 128KB, the renderer, Lua and the 8KB
// text buffers scattered around the game want a good deal more
static unsigned char mainstack[1024*1024] __attribute__((aligned(8)));
void *__ppc_main_sp __attribute__((section(".sdata"))) = &mainstack[sizeof (mainstack)];

// How much of a card or drive is kept in memory, in pages of this many
// sectors: 512KB. Four pages is what there is when nothing is asked for.
#define FATCACHE_PAGES 16
#define FATCACHE_SECTORS 64

// where the game's files may be, and the one that has to be there
static const char *const datadirs[] = {"apps/srb2kart", "srb2kart"};
static const char *const datafiles[] = {"srb2.srb", "srb2.wad"};

// The power and reset buttons. They are pressed in the middle of anything,
// all that happens there is that it is remembered.
static volatile int poweroff_asked = 0, reset_asked = 0;

static void I_WiiPowerPressed(void)
{
	poweroff_asked = 1;
}

static void I_WiiRemotePowerPressed(s32 chan)
{
	(void)chan;
	poweroff_asked = 1;
}

static void I_WiiResetPressed(u32 irq, void *ctx)
{
	(void)irq;
	(void)ctx;
	reset_asked = 1;
}

// Startup check build (make WIIBOOTDIAG=1): the text console goes on the TV
// before anything else and every step up to the game's own start says what
// it is doing. The game's messages follow by themselves, they go to stderr,
// until it starts its own video.
#ifdef WIIBOOTDIAG
#define BOOTMSG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

static void I_WiiBootConsole(void)
{
	GXRModeObj *rmode;
	void *xfb;

	VIDEO_Init();
	rmode = VIDEO_GetPreferredMode(NULL);
	xfb = SYS_AllocateFramebuffer(rmode);
	if (!xfb)
		return;
	xfb = MEM_K0_TO_K1(xfb);

	VIDEO_Configure(rmode);
	VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
	CON_Init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight, rmode->fbWidth*VI_DISPLAY_PIX_SZ);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(FALSE);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();

	printf("\x1b[2;0H");
}
#else
#define BOOTMSG(...) (void)0
#endif

static int I_WiiMountDevice(const char *device)
{
	int tries;

	if (!strcmp(device, "sd"))
		return dvmProbeMountDiscIface("sd", &__io_wiisd, FATCACHE_PAGES, FATCACHE_SECTORS) != 0;

	// a drive takes a while to answer after the power comes on
	for (tries = 0; tries < 20; tries++)
	{
		if (dvmProbeMountDiscIface("usb", &__io_usbstorage, FATCACHE_PAGES, FATCACHE_SECTORS))
			return 1;
		usleep(150000);
	}
	return 0;
}

static int I_WiiDataIn(const char *dir)
{
	const size_t len = strlen(dir);
	const char *slash = (len && dir[len - 1] == '/') ? "" : "/";
	char path[160];
	struct stat st;
	size_t i;

	for (i = 0; i < sizeof (datafiles)/sizeof (datafiles[0]); i++)
	{
		snprintf(path, sizeof (path), "%s%s%s", dir, slash, datafiles[i]);
		if (stat(path, &st) == 0)
			return chdir(dir) == 0;
	}
	return 0;
}

// Go to the game's folder on this device, if it has one.
// exedir is the folder we were started from, or an empty string.
static int I_WiiFindData(const char *device, const char *exedir)
{
	const size_t devlen = strlen(device);
	char dir[64];
	size_t i;

	if (!strncmp(exedir, device, devlen) && exedir[devlen] == ':' && I_WiiDataIn(exedir))
		return 1;

	for (i = 0; i < sizeof (datadirs)/sizeof (datadirs[0]); i++)
	{
		snprintf(dir, sizeof (dir), "%s:/%s", device, datadirs[i]);
		if (I_WiiDataIn(dir))
			return 1;
	}
	return 0;
}

// Mount the card or the drive that has the game on it, and only that one:
// each mounted device keeps its own cache. The one we were started from is
// looked at first.
static void I_WiiMountStorage(const char *exe)
{
	static char exedir[128];
	const char *devices[2] = {"sd", "usb"};
	char *slash;
	int i;

	exedir[0] = '\0';
	if (exe && strchr(exe, ':') && strlen(exe) < sizeof (exedir))
	{
		strcpy(exedir, exe);
		slash = strrchr(exedir, '/');
		if (!slash)
			exedir[0] = '\0';
		else if (slash > exedir && slash[-1] == ':')
			slash[1] = '\0'; // the top of the card keeps its slash
		else
			*slash = '\0';
		if (!strncmp(exedir, "usb", 3))
		{
			devices[0] = "usb";
			devices[1] = "sd";
		}
	}

	for (i = 0; i < 2; i++)
	{
		BOOTMSG("Mounting %s... ", devices[i]);
		if (!I_WiiMountDevice(devices[i]))
		{
			BOOTMSG("nothing there\n");
			continue;
		}
		if (I_WiiFindData(devices[i], exedir))
		{
#ifdef WIIBOOTDIAG
			static char cwd[160];
			BOOTMSG("the game is in %s\n", getcwd(cwd, sizeof (cwd)) ? cwd : "?");
#endif
			return;
		}
		BOOTMSG("the game is not on it\n");
		dvmUnmountVolume(devices[i]);
	}

	// The game is nowhere. The card is still wanted, for the log that says so.
	BOOTMSG("The game's files were not found\n");
	if (I_WiiMountDevice("sd"))
		chdir("sd:/");
}

// What the libraries allocate goes through the zone's (z_zone.c), which has
// the levels' and the textures' memory to fall back on when the heap has
// no piece that long (the fifty-sixth build crashed for want of one).
void *Z_WiiLibMalloc(size_t size);
void *Z_WiiLibCalloc(size_t count, size_t size);
void *Z_WiiLibRealloc(void *p, size_t size);
void Z_WiiLibFree(void *p);
int SDL_SetMemoryFunctions(void *(*malloc_func)(size_t), void *(*calloc_func)(size_t, size_t),
	void *(*realloc_func)(void *, size_t), void (*free_func)(void *));

static lwp_t mainthread = LWP_THREAD_NULL;

/**	\brief Is this the thread the game runs on?
*/
int I_WiiOnMainThread(void)
{
	return mainthread != LWP_THREAD_NULL && LWP_GetSelf() == mainthread;
}

// Blocks outside the heap that another thread gave back, for the main
// thread to give back (Z_WiiLibFree). Put in and taken out with the
// interrupts off: there is one processor, so nothing comes in between.
#define FREELATER 64
static void *freelater[FREELATER];
static volatile unsigned int freelatercount = 0;

/**	\brief Keeps p for I_WiiFreeNow; false when there is no room for it
*/
int I_WiiFreeLater(void *p)
{
	const u32 level = IRQ_Disable();
	int kept = 0;

	if (freelatercount < FREELATER)
	{
		freelater[freelatercount++] = p;
		kept = 1;
	}
	IRQ_Restore(level);
	return kept;
}

/**	\brief One of what I_WiiFreeLater kept, NULL when there is none left
*/
void *I_WiiFreeNow(void)
{
	void *p = NULL;
	u32 level;

	if (!freelatercount)
		return NULL;
	level = IRQ_Disable();
	if (freelatercount)
		p = freelater[--freelatercount];
	IRQ_Restore(level);
	return p;
}

// SDL hands what it frees to the function it is told of, whoever had
// allocated it, and the zone's frees what is in the heap with free(): the
// little SDL allocated before this was asked for is safe all the same.
static void I_WiiLibraryMemory(void)
{
	SDL_SetMemoryFunctions(Z_WiiLibMalloc, Z_WiiLibCalloc, Z_WiiLibRealloc, Z_WiiLibFree);
}

// C++'s new for the module player in SDL's mixer (libmodplug, MAP36's
// music), which is all there is of C++ in the game. Through the zone's as
// SDL's are; and NULL when there is no room anywhere, where the library's
// own new would throw and end the game: libmodplug (its source on GitHub,
// Konstanty/libmodplug) looks at each pattern and instrument it allocates
// and loads less of the music when one is NULL. Its samples are calloc's,
// the heap's alone; the one block it does not look at is its own (some
// 90 KB, ModPlug_Load).
void *_Znwj(size_t size)
{
	return Z_WiiLibMalloc(size);
}

void *_Znaj(size_t size)
{
	return Z_WiiLibMalloc(size);
}

void _ZdlPv(void *p)
{
	Z_WiiLibFree(p);
}

void _ZdaPv(void *p)
{
	Z_WiiLibFree(p);
}

void _ZdlPvj(void *p, size_t size)
{
	(void)size;
	Z_WiiLibFree(p);
}

void _ZdaPvj(void *p, size_t size)
{
	(void)size;
	Z_WiiLibFree(p);
}

/**	\brief Where the program starts

	Does what the main that comes with SDL does, in the same order, but for
	two things. The power and reset buttons are left to the game, SDL
	turns the console off the moment it hears of the first one. And the
	card is mounted here, with more of it kept in memory.
*/
int main(int argc, char **argv)
{
	static char noname[] = "srb2kart";
	static char *noargs[] = {noname, NULL};
	s32 preferred;

#ifdef WIIBOOTDIAG
	I_WiiBootConsole();
#endif
	BOOTMSG("SRB2Kart startup check\n\n");

	// (before SDL has allocated anything, see I_WiiLibraryMemory)
	mainthread = LWP_GetSelf();
	I_WiiLibraryMemory();

	L2Enhance();
	preferred = IOS_GetPreferredVersion();
	BOOTMSG("IOS %d, preferred %d\n", (int)IOS_GetVersion(), (int)preferred);
	if (preferred > 0 && (s32)IOS_GetVersion() != preferred)
	{
		IOS_ReloadIOS(preferred);
		BOOTMSG("IOS reloaded, now %d\n", (int)IOS_GetVersion());
	}

	BOOTMSG("Remotes... ");
	WPAD_Init();
	WPAD_SetPowerButtonCallback(I_WiiRemotePowerPressed);
	SYS_SetPowerCallback(I_WiiPowerPressed);
	SYS_SetResetCallback(I_WiiResetPressed);
	WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
	WPAD_SetVRes(WPAD_CHAN_ALL, 640, 480);
	BOOTMSG("done\n");

	BOOTMSG("USB mouse and keyboard... ");
	MOUSE_Init();
	KEYBOARD_Init(NULL);
	BOOTMSG("done\n");

	if (!argv || !argv[0])
	{
		argc = 1;
		argv = noargs;
	}
	BOOTMSG("Started from %s\n", argv[0]);
	I_WiiMountStorage(argv[0]);
	I_WiiSoundPool();
	BOOTMSG("Free memory: %u KB, and %u KB kept apart for sounds\nStarting the game\n\n",
		I_WiiFreeHeap() >> 10, (unsigned int)(WiiPool_Size() >> 10));

	return SDL_main(argc, argv);
}

void I_OutputMsg(const char *fmt, ...);

static const char *I_WiiExpansionName(s32 state)
{
	switch (state)
	{
		case -2: return "gone";
		case -1: return "connecting";
		case WPAD_EXP_NONE: return "nothing plugged in";
		case WPAD_EXP_NUNCHUK: return "Nunchuk";
		case WPAD_EXP_CLASSIC: return "Classic Controller";
		case WPAD_EXP_GUITARHERO3: return "guitar";
		case WPAD_EXP_WIIBOARD: return "Balance Board";
		default: return "something else";
	}
}

/*	What is plugged into a remote, as libogc's wiiuse finds it out

	wiiuse reads 224 bytes of the attachment (calibration, then its ID at
	the end) and goes by the ID: anything it does not know is taken for a
	Classic Controller. An attachment that is slow to wake (third-party
	Nunchuks are) answers that read with nothing but 0xFF, so it became a
	"Classic Controller" whose buttons were the Nunchuk's tilt: menus went
	mad and races did not answer (sixty-second build). And a Nunchuk whose
	calibration is all 0xFF has wiiuse read it again into the buffer it
	frees right after, then keep 0xFF as its stick's centre and range,
	which SDL reads as a stick that never moves.

	Both handshakes are called from another object of libwiiuse.a, so
	--wrap reaches them (sdl/SRB2WII/Makefile.cfg). Here an ID that is not
	known has the attachment's two start writes done again and the bytes
	read again, up to WIIEXP_TRIES times, before wiiuse is let decide; a
	Nunchuk's blank calibration is read again the same way and then left
	to wiiuse's own defaults. These run in the Bluetooth stack's callbacks:
	no log there, what happened is kept for I_WiiPoll to write. */
#define WIIEXP_CALIBR 0x04A40020
#define WIIEXP_ENABLE1 0x04A400F0
#define WIIEXP_ENABLE2 0x04A400FB
#define WIIEXP_LEN 224
#define WIIEXP_TRIES 20
#define WIIEXP_REMOTES 5 // four remotes and the balance board

int wiiuse_read_data(struct wiimote_t *wm, ubyte *buffer, uint addr, uword len, cmd_blk_cb cb);
int wiiuse_write_data(struct wiimote_t *wm, uint addr, ubyte *data, ubyte len, cmd_blk_cb cb);
void wiiuse_handshake_expansion(struct wiimote_t *wm, ubyte *data, uword len);
int __real_classic_ctrl_handshake(struct wiimote_t *wm, struct classic_ctrl_t *cc, ubyte *data, uword len);
int __real_nunchuk_handshake(struct wiimote_t *wm, struct nunchuk_t *nc, ubyte *data, uword len);
int __wrap_classic_ctrl_handshake(struct wiimote_t *wm, struct classic_ctrl_t *cc, ubyte *data, uword len);
int __wrap_nunchuk_handshake(struct wiimote_t *wm, struct nunchuk_t *nc, ubyte *data, uword len);

enum
{
	WIIEXP_NONE,
	WIIEXP_NUNCHUK,          // known ID, calibration read
	WIIEXP_NUNCHUK_DEFAULTS, // known ID, calibration blank every time: wiiuse's defaults
	WIIEXP_CLASSIC,          // a Classic Controller ID wiiuse knows
	WIIEXP_UNKNOWN           // not known after every try: wiiuse's Classic Controller
};

static u8 *wiiexpbuf[WIIEXP_REMOTES];
static u8 wiiexpstep[WIIEXP_REMOTES];
static u8 wiiexptries[WIIEXP_REMOTES];
// for the log
static volatile u8 wiiexpid[WIIEXP_REMOTES][6];
static volatile u8 wiiexpwhat[WIIEXP_REMOTES];
static volatile u8 wiiexpasked[WIIEXP_REMOTES];
static volatile u8 wiiexpstamp[WIIEXP_REMOTES];

static int I_WiiExpRemote(struct wiimote_t *wm)
{
	return (wm && wm->unid >= 0 && wm->unid < WIIEXP_REMOTES) ? wm->unid : -1;
}

static void I_WiiExpStep(struct wiimote_t *wm, ubyte *data, uword len)
{
	const int r = I_WiiExpRemote(wm);
	ubyte val;

	(void)data;
	(void)len;
	if (r < 0)
		return;
	if (wiiexpstep[r] == 1)
	{
		wiiexpstep[r] = 2;
		val = 0x00;
		wiiuse_write_data(wm, WIIEXP_ENABLE2, &val, 1, I_WiiExpStep);
	}
	else if (wiiexpstep[r] == 2)
	{
		// back into wiiuse's handshake, still at its last step
		wiiexpstep[r] = 0;
		wiiuse_read_data(wm, wiiexpbuf[r], WIIEXP_CALIBR, WIIEXP_LEN, wiiuse_handshake_expansion);
	}
}

// Asks again; true if it did, then the handshake must return 0 (data is kept for the answer)
static int I_WiiExpAskAgain(struct wiimote_t *wm, ubyte *data)
{
	const int r = I_WiiExpRemote(wm);
	ubyte val;

	if (r < 0 || wiiexptries[r] >= WIIEXP_TRIES)
		return 0;
	wiiexptries[r]++;
	wiiexpbuf[r] = data;
	wiiexpstep[r] = 1;
	val = 0x55;
	if (!wiiuse_write_data(wm, WIIEXP_ENABLE1, &val, 1, I_WiiExpStep))
	{
		wiiexpstep[r] = 0;
		return 0;
	}
	return 1;
}

static void I_WiiExpNote(struct wiimote_t *wm, const ubyte *data, int what)
{
	const int r = I_WiiExpRemote(wm);
	int i;

	if (r < 0)
		return;
	for (i = 0; i < 6; i++)
		wiiexpid[r][i] = data[218 + i];
	wiiexpasked[r] = wiiexptries[r];
	wiiexpwhat[r] = (u8)what;
	wiiexpstamp[r]++;
	wiiexptries[r] = 0;
}

static int I_WiiExpKnownClassic(u32 id)
{
	switch (id)
	{
		case 0xa4200101: // Classic Controller (and Pro)
		case 0xa4200120: // Wii U Pro Controller
		case 0x90908f00: case 0x9e9f9c00: case 0x908f8f00: // Nyko Wing
		case 0xa5a2a300: case 0x98999900: case 0xa0a1a000: case 0x8d8d8e00: case 0x93949400: // others wiiuse lists
			return 1;
		default:
			return 0;
	}
}

int __wrap_classic_ctrl_handshake(struct wiimote_t *wm, struct classic_ctrl_t *cc, ubyte *data, uword len)
{
	const u32 id = ((u32)data[220] << 24) | ((u32)data[221] << 16) | ((u32)data[222] << 8) | data[223];

	if (!I_WiiExpKnownClassic(id))
	{
		if (I_WiiExpAskAgain(wm, data))
			return 0;
		I_WiiExpNote(wm, data, WIIEXP_UNKNOWN);
	}
	else
		I_WiiExpNote(wm, data, WIIEXP_CLASSIC);
	return __real_classic_ctrl_handshake(wm, cc, data, len);
}

int __wrap_nunchuk_handshake(struct wiimote_t *wm, struct nunchuk_t *nc, ubyte *data, uword len)
{
	int ret;

	if (data[0] == 0xFF && data[16] == 0xFF)
	{
		if (I_WiiExpAskAgain(wm, data))
			return 0;
		// every answer blank: zeroes make wiiuse use its defaults, and keep it from reading again
		memset(data, 0, 32);
		I_WiiExpNote(wm, data, WIIEXP_NUNCHUK_DEFAULTS);
	}
	else
		I_WiiExpNote(wm, data, WIIEXP_NUNCHUK);
	ret = __real_nunchuk_handshake(wm, nc, data, len);

	// a stick range that cannot be right: wiiuse's defaults (it widens them as the stick moves)
	if (nc->js.center.x < nc->js.min.x + 16 || nc->js.max.x < nc->js.center.x + 16)
	{
		nc->js.min.x = 27; nc->js.center.x = 126; nc->js.max.x = 223;
	}
	if (nc->js.center.y < nc->js.min.y + 16 || nc->js.max.y < nc->js.center.y + 16)
	{
		nc->js.min.y = 30; nc->js.center.y = 131; nc->js.max.y = 222;
	}
	return ret;
}

static const char *I_WiiExpWhat(u8 what)
{
	switch (what)
	{
		case WIIEXP_NUNCHUK: return "a Nunchuk";
		case WIIEXP_NUNCHUK_DEFAULTS: return "a Nunchuk, its calibration blank every time, standard values used";
		case WIIEXP_CLASSIC: return "a Classic Controller";
		case WIIEXP_UNKNOWN: return "not an ID libogc knows, so a Classic Controller to it";
		default: return "nothing read";
	}
}

/**	\brief Once a frame: what SDL leaves alone about the controllers

	A Classic Controller that has just been plugged in read as nothing at
	all on the console until its remote was told again what to report. The
	Nunchuk did the same (sixty-first build: the remote went missing from
	the pad list), so this is done whenever anything is plugged in or
	pulled out, and again every second for a remote that is connected and
	has sent nothing yet, as SDL does not count such a remote as there.
*/
void I_WiiPoll(void)
{
	static s32 last[4] = {-2, -2, -2, -2}; // -2 gone, -1 connecting, else what is plugged in
	static u64 silentsince[4];
	static unsigned char silentasks[4];
	static u8 expstamp[4];
	s32 chan;

	for (chan = WPAD_CHAN_0; chan <= WPAD_CHAN_3; chan++)
	{
		u32 type = WPAD_EXP_NONE;
		const s32 ret = WPAD_Probe(chan, &type);
		const s32 now = (ret == WPAD_ERR_NONE) ? (s32)type : (ret == WPAD_ERR_NOT_READY) ? -1 : -2;

		if (wiiexpstamp[chan] != expstamp[chan])
		{
			expstamp[chan] = wiiexpstamp[chan];
			I_OutputMsg("Wii Remote %d: what was plugged in has the ID %02x %02x %02x %02x %02x %02x: %s (asked again %d times)\n",
				(int)chan + 1, wiiexpid[chan][0], wiiexpid[chan][1], wiiexpid[chan][2],
				wiiexpid[chan][3], wiiexpid[chan][4], wiiexpid[chan][5],
				I_WiiExpWhat(wiiexpwhat[chan]), (int)wiiexpasked[chan]);
		}

		if (now != last[chan])
		{
			// a new attachment gets all its tries
			if (now <= WPAD_EXP_NONE)
				wiiexptries[chan] = 0;
			I_OutputMsg("Wii Remote %d: %s\n", (int)chan + 1, I_WiiExpansionName(now));
			// a remote that has only just connected has been told already
			if (now >= 0 && last[chan] >= 0)
				WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC_IR);
			last[chan] = now;
			silentsince[chan] = gettime();
			silentasks[chan] = 0;
			continue;
		}
		if (now < 0)
			continue;

		// nothing has come from it since it connected (WPAD clears its data then)
		if (WPAD_Data(chan)->data_present != 0)
		{
			silentsince[chan] = gettime();
			silentasks[chan] = 0;
		}
		else if (silentasks[chan] < 10 && ticks_to_millisecs(gettime() - silentsince[chan]) >= 1000)
		{
			WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC_IR);
			if (!silentasks[chan])
				I_OutputMsg("Wii Remote %d: nothing came from it for a second, asked again for its data\n", (int)chan + 1);
			silentasks[chan]++;
			silentsince[chan] = gettime();
		}
	}
}

/**	\brief How far a Wii Remote is tilted like a steering wheel

	For a remote held on its own and sideways. The tilt is the angle of
	its long axis to the floor, from the share of gravity along that axis,
	so it reads the same whether the buttons face the player or the
	ceiling. The front of the remote (the end with the pointer) is held
	on the left, raising it is a turn to the right. The accelerometer
	reads that tilt as minus along its y axis: the sixty-first build
	took it the other way round and steered backwards on the console.

	Light smoothing against the jitter of the sensor; while the remote is
	being shaken (not near 1 g in all) the last reading is kept.

	\param	chan	remote, 0-3
	\param	tenths	tilt in tenths of a degree, + right, -900..900

	\return	0 if the remote has nothing to say (not there, no motion data)
*/
int I_WiiRemoteTilt(int chan, int *tenths)
{
	static float smooth[4];
	static unsigned char started[4];
	const WPADData *data;
	float x, y, z, g, s;

	if (chan < 0 || chan > 3)
		return 0;
	data = WPAD_Data(chan);
	if (!data || data->err != WPAD_ERR_NONE || !(data->data_present & WPAD_DATA_ACCEL))
	{
		started[chan] = 0;
		return 0;
	}

	x = data->gforce.x;
	y = data->gforce.y;
	z = data->gforce.z;
	g = sqrtf(x*x + y*y + z*z);
	if (g > 0.6f && g < 1.5f)
	{
		s = -y/g;
		if (s > 1.0f)
			s = 1.0f;
		else if (s < -1.0f)
			s = -1.0f;
		s = asinf(s)*(1800.0f/3.14159265f);
		if (!started[chan])
			smooth[chan] = s;
		else
			smooth[chan] += (s - smooth[chan])*0.5f;
		started[chan] = 1;
	}
	if (!started[chan])
		return 0;

	*tenths = (int)smooth[chan];
	return 1;
}

/**	\brief Has the power or the reset button been pressed
*/
int I_WiiQuitRequested(void)
{
	return poweroff_asked || reset_asked;
}

/**	\brief Turn the console off, if that is what the game was left for

	For when everything has been saved and shut down. The remotes have to
	be let go of first, the console stays on otherwise.
*/
void I_WiiPowerOff(void)
{
	if (!poweroff_asked)
		return;

	WPAD_Shutdown();
	SYS_ResetSystem(SYS_POWEROFF, 0, 0);
}

/**	\brief Put a message on the TV with the libogc text console and wait

	Meant for fatal errors, there is no message box on this system and
	going straight back to the loader says nothing about what went wrong.

	\param	title	first line
	\param	msg	the message itself
	\param	videoup	false if nothing has started the video hardware yet
*/
void I_WiiShowMessage(const char *title, const char *msg, int videoup)
{
	GXRModeObj *rmode;
	void *xfb;
	int frames;

	if (!videoup)
		VIDEO_Init();

	rmode = VIDEO_GetPreferredMode(NULL);
	xfb = SYS_AllocateFramebuffer(rmode);
	if (!xfb)
		return;
	xfb = MEM_K0_TO_K1(xfb);

	VIDEO_Configure(rmode);
	VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
	CON_Init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight, rmode->fbWidth*VI_DISPLAY_PIX_SZ);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(FALSE);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();

	printf("\x1b[2;0H");
	printf("%s\n\n%s\n\n", title, msg);
	printf("Free memory: %u KB\n\n", I_WiiFreeHeap() >> 10);
	printf("Press any button, or wait, to go back to the loader.\n");

	// about 30 seconds, less if somebody is there to press something
	for (frames = 0; frames < 30*60; frames++)
	{
		VIDEO_WaitVSync();
		if (poweroff_asked || reset_asked)
			break;
		if (frames < 90) // don't catch the button that was held when it happened
			continue;
		WPAD_ScanPads();
		PAD_ScanPads();
		if (WPAD_ButtonsDown(WPAD_CHAN_0) || PAD_ButtonsDown(PAD_CHAN0))
			break;
	}
}

/**	\brief Memory malloc can still hand out

	Free blocks inside the heap plus what the heap has not claimed yet.
	The heap grows through MEM1 until something does not fit there and
	through MEM2 from then on, what was left of MEM1 is not come back to.
*/
unsigned int I_WiiFreeHeap(void)
{
	unsigned int room = (unsigned int)mallinfo().fordblks + SYS_GetArena2Size();
	const char *heapend = sbrk(0);

	if (heapend < (const char *)0x90000000)
		room += SYS_GetArena1Size();
	return room;
}

/**	\brief I_WiiFreeHeap for whoever asks before every little thing

	mallinfo goes to every free piece of the heap to add them up. In the
	middle of a race there are thousands, and it took about 3 ms each time
	(the twenty-first build's log: the main thread was found in there 15135
	times out of 28405 on one map, asked before each texture that was read
	ahead). So the count is kept for a fifth of a second; what is allocated
	in that time is little next to the 8 MB the askers want left free.
*/
unsigned int I_WiiFreeHeapQuick(void)
{
	static unsigned int room = 0;
	static u64 counted = 0;
	const u64 now = gettime();

	if (!counted || diff_msec(counted, now) >= 200)
	{
		room = I_WiiFreeHeap();
		counted = now;
	}
	return room;
}

/**	\brief How the memory I_WiiFreeHeap counts lies

	pieces: the free pieces inside the heap. atend: what is free in one
	piece at the heap's end, with what the heap has not claimed yet (while
	the heap is still in MEM1, all of MEM2 is a piece too, the longer of the
	two). The rest of the free memory is in the other pieces, how long the
	longest of those is this cannot say.
*/
void I_WiiFreeHeapShape(unsigned int *pieces, unsigned int *atend)
{
	const struct mallinfo info = mallinfo();
	const char *heapend = sbrk(0);

	*pieces = (unsigned int)info.ordblks;
	*atend = (unsigned int)info.keepcost;
	if (heapend < (const char *)0x90000000)
	{
		*atend += SYS_GetArena1Size();
		if (SYS_GetArena2Size() > *atend)
			*atend = SYS_GetArena2Size();
	}
	else
		*atend += SYS_GetArena2Size();
}

/**	\brief The biggest single block malloc can hand out right now

	Free memory in pieces smaller than what was asked for looks like plenty
	in the total. (The block goes through a volatile pointer because the
	compiler otherwise takes a malloc that is only freed again for one that
	need not be made: until the twenty-first build this function had no
	call in it at all and always said 65520 KB.)
*/
unsigned int I_WiiLargestFree(void)
{
	size_t fits = 0, toobig = 64<<20;

	while (toobig - fits > 16*1024)
	{
		const size_t size = fits + (toobig - fits)/2;
		void *volatile p = malloc(size);

		if (p)
		{
			free(p);
			fits = size;
		}
		else
			toobig = size;
	}
	return (unsigned int)fits;
}

// The sounds that stay loaded from one level to the next have memory to
// themselves (wiipool.c, used by mixer_sound.c), so that they do not lie
// in between everything a level allocates and frees again. It is cut off
// the top of MEM2 before the game starts, the heap grows up to below it.
// 12 MB: the 137 sounds the user's card had learned by the twenty-first
// build come to about 10.6. A console that somehow has less than this and
// 24 MB more in MEM2 goes without, and the sounds are the zone's as before.
// 10 MB since the forty-seventh build, which keeps a sound with one sample a
// frame when its two sides are the same (sdl/wiisfx.c): all 673 of the
// game's come to 73 MB that way instead of 119. The 167 sounds on the card's
// list by the fortieth build were some 14 MB the old way, about 9 this way
// (estimated from those figures, not measured).
#define SOUNDPOOL_SIZE (10u<<20)
#define SOUNDPOOL_LEAVE (24u<<20)

static void I_WiiSoundPool(void)
{
	void *base = I_WiiTakeMEM2(SOUNDPOOL_SIZE, SOUNDPOOL_LEAVE);

	if (base)
		WiiPool_Init(base, SOUNDPOOL_SIZE);
}

/**	\brief Cuts memory off the top of MEM2, the heap never gets there

	\param	size	how many bytes, a multiple of 32
	\param	leave	how many more MEM2 must still have for the heap after it

	\return	where it starts, NULL when MEM2 has not got that much unclaimed

	This can be done at any time: the heap asks where MEM2 ends each time
	it grows (_sbrk_r in libogc 3.1.0, read in the disassembly).
*/
void *I_WiiTakeMEM2(unsigned int size, unsigned int leave)
{
	unsigned char *lo = SYS_GetArena2Lo(), *hi = SYS_GetArena2Hi();
	unsigned char *base;

	if (hi < lo || (size_t)(hi - lo) < (size_t)size + leave)
		return NULL;

	base = (unsigned char *)(((size_t)hi - size) & ~(size_t)31);
	SYS_SetArena2Hi(base);
	return base;
}

/**	\brief	Takes what the heap has not claimed of MEM1, from the top down

	\param	most	no more bytes than this
	\param	least	with fewer than this to be had, nothing is taken
	\param	size	how many bytes it came to

	\return	where they start, NULL when nothing was taken

	The heap starts in MEM1 and goes on in MEM2 the first time something
	does not fit into the rest of MEM1 (_sbrk_r in libogc 3.1.0 asks where
	MEM1 ends each time it grows, read in the disassembly); the rest was of
	no use to anything from there on. After this the next thing the heap has
	no free piece for is that first time.
*/
void *I_WiiTakeMEM1(unsigned int most, unsigned int least, unsigned int *size)
{
	unsigned char *lo = SYS_GetArena1Lo(), *hi = SYS_GetArena1Hi();
	unsigned char *base;

	lo = (unsigned char *)(((size_t)lo + 31) & ~(size_t)31);
	hi = (unsigned char *)((size_t)hi & ~(size_t)31);
	*size = 0;
	if (hi <= lo || (size_t)(hi - lo) < least)
		return NULL;

	base = ((size_t)(hi - lo) > most) ? hi - most : lo;
	SYS_SetArena1Hi(base);
	*size = (unsigned int)(hi - base);
	return base;
}

// What a race had to read from the card while it was on is written down
// here, a line each, and kept in a file next to the game: a sound, or a
// picture of something that only turns up once the race has started. The
// game loads what is on the list together with the level from then on
// (s_sound.c and hardware/hw_cache.c know what the lines say).
#define AHEAD_FILE "loadahead.txt"
#define AHEAD_MAXLINES 4096
#define AHEAD_MAXLEN 96

static char **ahead_lines = NULL;
static unsigned int ahead_count = 0;
static int ahead_read = 0, ahead_changed = 0;
static unsigned int ahead_saved = 0; // the first this many lines are in the file

// The lines by a hash of them, to find one that is there already: the list
// is read at the intro now (p_setup.c), and comparing each of some four
// thousand lines with all the ones before it would stand the picture still.
#define AHEAD_HASHSIZE 8192
static int *ahead_hashnext = NULL; // AHEAD_MAXLINES of them, -1 ends a chain
static int ahead_hashhead[AHEAD_HASHSIZE];

static unsigned int I_WiiAheadHash(const char *line)
{
	unsigned int hash = 2166136261u;

	while (*line)
		hash = (hash ^ (unsigned char)*line++) * 16777619u;
	return hash & (AHEAD_HASHSIZE - 1);
}

static int I_WiiAheadAdd(const char *line)
{
	const size_t len = strlen(line);
	unsigned int hash;
	int i;
	char *copy;

	if (!len || len >= AHEAD_MAXLEN || ahead_count >= AHEAD_MAXLINES)
		return 0;

	if (!ahead_lines)
	{
		ahead_lines = malloc(AHEAD_MAXLINES*sizeof (*ahead_lines));
		ahead_hashnext = malloc(AHEAD_MAXLINES*sizeof (*ahead_hashnext));
		if (!ahead_lines || !ahead_hashnext)
		{
			free(ahead_lines);
			free(ahead_hashnext);
			ahead_lines = NULL;
			ahead_hashnext = NULL;
			return 0;
		}
		for (i = 0; i < AHEAD_HASHSIZE; i++)
			ahead_hashhead[i] = -1;
	}

	hash = I_WiiAheadHash(line);
	for (i = ahead_hashhead[hash]; i >= 0; i = ahead_hashnext[i])
		if (!strcmp(ahead_lines[i], line))
			return 0;

	copy = malloc(len + 1);
	if (!copy)
		return 0;
	memcpy(copy, line, len + 1);
	ahead_lines[ahead_count] = copy;
	ahead_hashnext[ahead_count] = ahead_hashhead[hash];
	ahead_hashhead[hash] = (int)ahead_count;
	ahead_count++;
	return 1;
}

static void I_WiiAheadRead(void)
{
	char line[AHEAD_MAXLEN + 2];
	FILE *f;

	if (ahead_read)
		return;
	ahead_read = 1;

	f = fopen(AHEAD_FILE, "rt");
	if (!f)
		return;
	while (fgets(line, sizeof (line), f))
	{
		size_t len = strlen(line);

		// a line that is too long to be one of ours is left out, all of it
		if (len && line[len - 1] != '\n' && !feof(f))
		{
			int c;
			while ((c = fgetc(f)) != EOF && c != '\n')
				;
			continue;
		}
		while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		I_WiiAheadAdd(line);
	}
	fclose(f);
	ahead_saved = ahead_count;
}

/**	\brief Put a line on the list of what to load ahead

	\return	1 if it was not there yet
*/
int I_WiiAheadNote(const char *line)
{
	I_WiiAheadRead();
	if (!I_WiiAheadAdd(line))
		return 0;
	ahead_changed = 1;
	return 1;
}

unsigned int I_WiiAheadCount(void)
{
	I_WiiAheadRead();
	return ahead_count;
}

const char *I_WiiAheadLine(unsigned int i)
{
	return (i < ahead_count) ? ahead_lines[i] : "";
}

/**	\brief Write the list to the card, if anything was added to it

	For when a level is left or the game is: never in the middle of a race.
*/
unsigned int I_WiiAheadSave(void)
{
	unsigned int i, written;
	FILE *f;

	if (!ahead_changed)
		return 0;

	// Lines are only ever added, so only the new ones are written, at the
	// end of the file. Writing all of it again (some three thousand lines
	// and more) held the results screen up for half a second in the
	// forty-first build's log, after every race that had added any.
	if (ahead_saved >= ahead_count)
	{
		ahead_changed = 0;
		return 0;
	}
	f = fopen(AHEAD_FILE, "a+");
	if (!f)
		return 0;
	// (a file cut short in the middle of a line: begin on a line of our own)
	if (fseek(f, -1, SEEK_END) == 0 && fgetc(f) != '\n')
	{
		fseek(f, 0, SEEK_END);
		fputc('\n', f);
	}
	fseek(f, 0, SEEK_END);
	for (i = ahead_saved; i < ahead_count; i++)
		fprintf(f, "%s\n", ahead_lines[i]);
	written = ahead_count - ahead_saved;
	if (fclose(f) == 0)
	{
		ahead_saved = ahead_count;
		ahead_changed = 0;
	}
	return written;
}

// Where the main program is while a frame takes too long. A timer looks
// every few milliseconds; once a frame is older than a frame should get, it
// writes down where the main thread is and who called that, a few times
// over. The addresses go into the log (hardware/r_gx.c) and are looked up
// in the .elf afterwards (powerpc-eabi-addr2line -f -e srb2kart.elf.debug).
//
// The timer runs as an interrupt: no floating point in there, and nothing
// that could fault. What it reads is the main thread's saved registers,
// which libogc 3.1 keeps at the start of the thread (LWP_GetSelf() is the
// inverted address of that, see its disassembly): the program counter
// first, the link register fourth, the stack pointer eighth. They are
// those of the moment the interrupt came if the main thread was running,
// and of where it stopped if it is waiting for something.
#define SAMPLER_PERIOD_MS 5
#define SAMPLER_AFTER_MS 40 // this long after the last frame was finished
#define SAMPLER_EVERY_MS 25
#define SAMPLER_MAX 4 // these two are in i_system.h as well
#define SAMPLER_WORDS 9
#define SAMPLER_CALLERS (SAMPLER_WORDS - 3)

static syswd_t sampler_alarm;
static int sampler_on = 0;
static u32 *sampler_mainctx = NULL;
static volatile u32 sampler_framestart = 0; // in milliseconds, 0 while frames don't count
static volatile u32 sampler_count = 0;
static volatile u32 sampler_spreadon = 0; // the frame counts towards the level's places as well
static u32 sampler_last = 0;
static u32 sampler_data[SAMPLER_MAX][SAMPLER_WORDS];

// The timer's other job, for the frames of a whole level and not only the
// long ones: count where it finds the main thread, by address, in pieces of
// SPREAD_STEP bytes of the program. Once for the piece it is in, and once
// for each piece it is in or is going to return to, which is the time spent
// in a function and everything it calls. Two tables of numbers, nothing else.
#define SPREAD_BASE 0x80004000 // where the program begins
#define SPREAD_SHIFT 7
#define SPREAD_BINS 32768 // 4 MB of program, it has less
#define SPREAD_CALLERS 10

static unsigned int spread_at[SPREAD_BINS];
static unsigned int spread_under[SPREAD_BINS];
static volatile unsigned int spread_running = 0, spread_waiting = 0;

static void I_WiiSamplerSpread(void)
{
	const u32 stacklo = (u32)mainstack, stackhi = stacklo + sizeof (mainstack) - 8;
	u32 seen[1 + SPREAD_CALLERS], numseen = 0, bin, sp, i, j;

	// something else has the processor: the game is waiting for the next
	// frame or for the graphics chip, or the sound is being mixed
	if ((u32 *)~(u32)LWP_GetSelf() != sampler_mainctx)
	{
		spread_waiting++;
		return;
	}
	spread_running++;

	bin = (sampler_mainctx[0] - SPREAD_BASE) >> SPREAD_SHIFT;
	if (bin < SPREAD_BINS)
	{
		spread_at[bin]++;
		seen[numseen++] = bin;
	}

	sp = sampler_mainctx[7];
	for (i = 0; i < SPREAD_CALLERS; i++)
	{
		u32 above;

		if (sp < stacklo || sp > stackhi || (sp & 3))
			break;
		above = *(u32 *)sp;
		if (above <= sp || above > stackhi || (above & 3))
			break;
		bin = (*(u32 *)(above + 4) - SPREAD_BASE) >> SPREAD_SHIFT;
		sp = above;
		if (bin >= SPREAD_BINS)
			continue;
		for (j = 0; j < numseen && seen[j] != bin; j++)
			;
		if (j == numseen) // once, however often it is on the way back
			seen[numseen++] = bin;
	}

	for (i = 0; i < numseen; i++)
		spread_under[seen[i]]++;
}

/**	\brief The counts of a level so far

	\param	under	0 for where the main thread was, 1 for where it was or was going to return to
	\param	bins	how many counts there are
	\param	base	the address the first one is for
	\param	step	how many bytes of the program each one is for
	\param	running	how many times the main thread was looked at while it ran
	\param	waiting	and while it did not

	\return	the counts
*/
const unsigned int *I_WiiSamplerSpreadCounts(int under, unsigned int *bins, unsigned int *base, unsigned int *step,
	unsigned int *running, unsigned int *waiting)
{
	*bins = SPREAD_BINS;
	*base = SPREAD_BASE;
	*step = 1<<SPREAD_SHIFT;
	*running = spread_running;
	*waiting = spread_waiting;
	return under ? spread_under : spread_at;
}

void I_WiiSamplerSpreadClear(void)
{
	memset(spread_at, 0, sizeof (spread_at));
	memset(spread_under, 0, sizeof (spread_under));
	spread_running = spread_waiting = 0;
}

static void I_WiiSamplerTick(syswd_t alarm, void *arg)
{
	const u32 start = sampler_framestart, n = sampler_count;
	const u32 stacklo = (u32)mainstack, stackhi = stacklo + sizeof (mainstack) - 8;
	u32 now, sp, i, *sample;

	(void)alarm;
	(void)arg;

	if (!start)
		return;
	if (sampler_spreadon)
		I_WiiSamplerSpread();
	if (n >= SAMPLER_MAX)
		return;
	now = (u32)ticks_to_millisecs(gettime());
	if (now - start < SAMPLER_AFTER_MS || (n && now - sampler_last < SAMPLER_EVERY_MS))
		return;

	sample = sampler_data[n];
	// how old the frame is, and whether the main thread was the one running
	sample[0] = ((now - start) << 1) | ((u32 *)~(u32)LWP_GetSelf() == sampler_mainctx);
	sample[1] = sampler_mainctx[0];
	sample[2] = sampler_mainctx[3];
	for (i = 0; i < SAMPLER_CALLERS; i++)
		sample[3 + i] = 0;

	// Up the stack: each frame begins with the address of the one above
	// it, and a function keeps where it returns to next to that one.
	sp = sampler_mainctx[7];
	for (i = 0; i < SAMPLER_CALLERS; i++)
	{
		u32 above;

		if (sp < stacklo || sp > stackhi || (sp & 3))
			break;
		above = *(u32 *)sp;
		if (above <= sp || above > stackhi || (above & 3))
			break;
		sample[3 + i] = *(u32 *)(above + 4);
		sp = above;
	}

	sampler_last = now;
	sampler_count = n + 1;
}

/**	\brief Start looking. From the main thread, once.
*/
void I_WiiSamplerStart(void)
{
	struct timespec period;
	u32 *ctx;

	if (sampler_on)
		return;
	sampler_on = 1;

	ctx = (u32 *)~(u32)LWP_GetSelf();
	if (((u32)ctx & 3) || (u32)ctx < 0x80000000 || (u32)ctx >= 0x94000000)
		return; // not what it is in the libogc this was written against
	sampler_mainctx = ctx;

	period.tv_sec = 0;
	period.tv_nsec = SAMPLER_PERIOD_MS*1000*1000;
	if (SYS_CreateAlarm(&sampler_alarm) != 0)
		return;
	SYS_SetPeriodicAlarm(sampler_alarm, &period, &period, I_WiiSamplerTick, NULL);
}

/**	\brief A frame is finished: hand over what was seen during it

	\param	counting	whether the frame that begins now is one to look at:
				1 for a level's, 2 for one that is kept out of its places
	\param	out	room for SAMPLER_MAX samples of SAMPLER_WORDS each

	\return	how many samples there were
*/
unsigned int I_WiiSamplerFrame(int counting, unsigned int *out)
{
	u32 n, now;

	// (the timer does nothing while there is no start of a frame)
	sampler_framestart = 0;
	n = sampler_count;
	if (n)
		memcpy(out, sampler_data, n*sizeof (sampler_data[0]));
	sampler_count = 0;

	sampler_spreadon = (counting == 1);
	if (counting && sampler_mainctx)
	{
		now = (u32)ticks_to_millisecs(gettime());
		sampler_framestart = now ? now : 1;
	}
	return n;
}

// SDL asks for its sound thread to run ahead of the rest, and here that
// request goes nowhere: the library says LWP_THREAD_NULL for "this thread",
// which libogc 3.1 takes for no thread at all (LWP_SetThreadPriority and
// OGCAUDIO_ThreadInit, seen in the disassembly of both). The thread keeps
// the main thread's priority then, never interrupts it, and only gets to
// mix while the game waits for something: the music stutters as soon as
// the frames have no time to spare. So the thread asks once more, by its
// own name.
#define THREAD_AHEAD 80 // of 127, the main thread has 64; what SDL's sound driver meant to ask for

unsigned int I_WiiThreadPriority(void)
{
	return KThreadGetSelf()->prio;
}

unsigned int I_WiiThreadAhead(void)
{
	const unsigned int before = KThreadGetSelf()->prio;

	LWP_SetThreadPriority(LWP_GetSelf(), THREAD_AHEAD);
	return before;
}

// Has the game stopped? The twenty-fourth build froze on the way into its
// first online race: the picture stood still, the music played on for half
// a minute, no error came, and the log ended at the last line that had been
// put on the card before. Nothing said where the game was.
//
// So a thread of its own looks once a second, ahead of everything else. The
// game says "still here" at the end of every frame and at each step of
// loading a level (I_WiiAlive). When it has not for ALIVE_LIMIT_MS, the
// thread reads where the main thread is, as the timer above does (it cannot
// be running just then, this thread is), three times a fifth of a second
// apart, writes that over the picture on the TV, and then into the log.
// The screen first: the log needs the card, and the main thread may have
// stopped in the middle of using it.
//
// If the game was only slow and goes on, nothing is lost but a patch of the
// picture for a frame; it is told again the next time.
#define ALIVE_LIMIT_MS 25000
#define ALIVE_CALLERS 12
#define ALIVE_SAMPLES 3
#define ALIVE_ROWS 13 // of text on the TV, 16 lines of the picture each
#define ALIVE_PRIORITY 100 // of 127, the sound's thread has 80

static unsigned char alive_stack[64*1024] __attribute__((aligned(8)));
static lwp_t alive_thread;
static u32 *alive_mainctx = NULL;
static volatile u32 alive_at = 0, alive_stageat = 0; // in milliseconds, 0 before the first frame
static const char *volatile alive_stage = "";
static int alive_logfd = -1;
static const char *alive_build = "";
static char alive_text[2048];

void I_WiiAlive(const char *stage);
void I_WiiAliveStart(int logfd, const char *build);

/**	\brief The game is still going

	\param	stage	what it is doing from here on, a string that stays (the
		same pointer for the same thing), or NULL for "what it was doing"

	Nothing is watched before the first of these.
*/
void I_WiiAlive(const char *stage)
{
	const u32 now = (u32)ticks_to_millisecs(gettime());

	if (stage && stage != alive_stage)
	{
		alive_stage = stage;
		alive_stageat = now;
	}
	alive_at = now ? now : 1;
}

static void I_WiiAliveSample(u32 *out)
{
	const u32 stacklo = (u32)mainstack, stackhi = stacklo + sizeof (mainstack) - 8;
	u32 sp, i;

	out[0] = alive_mainctx[0];
	out[1] = alive_mainctx[3];
	for (i = 0; i < ALIVE_CALLERS; i++)
		out[2 + i] = 0;

	sp = alive_mainctx[7];
	for (i = 0; i < ALIVE_CALLERS; i++)
	{
		u32 above;

		if (sp < stacklo || sp > stackhi || (sp & 3))
			break;
		above = *(u32 *)sp;
		if (above <= sp || above > stackhi || (above & 3))
			break;
		out[2 + i] = *(u32 *)(above + 4);
		sp = above;
	}
}

// Over the picture that is on the TV, and over the one that would be next:
// nobody is there to change from one to the other.
static void I_WiiAliveShow(const char *text)
{
	GXRModeObj *rmode = VIDEO_GetPreferredMode(NULL);
	void *fbs[2];
	int i;

	fbs[0] = VIDEO_GetCurrentFramebuffer();
	fbs[1] = VIDEO_GetNextFramebuffer();
	for (i = 0; i < 2; i++)
	{
		void *fb = fbs[i];

		if (!fb || (i && fb == fbs[0]) || !rmode)
			continue;
		if ((u32)fb < 0xC0000000)
			fb = MEM_K0_TO_K1(fb);
		CON_Init(fb, 16, 24, rmode->fbWidth - 32, 16*ALIVE_ROWS, rmode->fbWidth*VI_DISPLAY_PIX_SZ);
		printf("%s", text);
		fflush(stdout);
	}
}

static void I_WiiAliveReport(u32 stoodfor)
{
	static u32 samples[ALIVE_SAMPLES][2 + ALIVE_CALLERS];
	const KThread *mainthread = (const KThread *)(void *)alive_mainctx;
	const u32 now = (u32)ticks_to_millisecs(gettime());
	size_t len;
	u32 i, j;

	for (i = 0; i < ALIVE_SAMPLES; i++)
	{
		if (i)
			usleep(200000);
		I_WiiAliveSample(samples[i]);
	}

	len = (size_t)snprintf(alive_text, sizeof (alive_text),
		"\nSRB2Kart %s: the game has not moved for %u s.\n"
		"It was at: %s, for %u ms. Main thread: state %u, waits on %08x\n",
		alive_build, (unsigned)(stoodfor/1000), alive_stage, (unsigned)(now - alive_stageat),
		(unsigned)mainthread->state, (unsigned)(u32)mainthread->wait.queue);
	for (i = 0; i < ALIVE_SAMPLES && len < sizeof (alive_text); i++)
	{
		len += (size_t)snprintf(alive_text + len, sizeof (alive_text) - len, "%u pc %08x lr %08x <",
			(unsigned)(i + 1), (unsigned)samples[i][0], (unsigned)samples[i][1]);
		for (j = 0; j < ALIVE_CALLERS && len < sizeof (alive_text); j++)
			len += (size_t)snprintf(alive_text + len, sizeof (alive_text) - len, "%s%08x",
				(j == 5) ? "\n  " : " ", (unsigned)samples[i][2 + j]);
		if (len < sizeof (alive_text))
			len += (size_t)snprintf(alive_text + len, sizeof (alive_text) - len, "\n");
	}
	if (len >= sizeof (alive_text))
		len = sizeof (alive_text) - 1;

	I_WiiAliveShow(alive_text);
	printf("Take a picture of this. Writing it to LOG.TXT... ");
	fflush(stdout);

	if (alive_logfd >= 0)
	{
		write(alive_logfd, alive_text, len);
		fsync(alive_logfd);
	}
	printf("done.\nPOWER turns the console off, RESET goes to the Wii menu.\n");
	fflush(stdout);
}

static void *I_WiiAliveThread(void *arg)
{
	u32 toldat = 0, told = 0;

	(void)arg;
	for (;;)
	{
		const u32 at = alive_at;
		u32 now;

		usleep(toldat ? 250000 : 1000000);
		if (!at)
			continue;

		if (toldat)
		{
			if (alive_at != toldat) // it goes on after all
				toldat = 0;
			else if (poweroff_asked)
				I_WiiPowerOff();
			else if (reset_asked)
				SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
			continue;
		}

		now = (u32)ticks_to_millisecs(gettime());
		if (alive_at != at || now - at < ALIVE_LIMIT_MS || told >= 3)
			continue;

		I_WiiAliveReport(now - at);
		toldat = at;
		told++;
	}
	return NULL;
}

/**	\brief Start watching. From the main thread, once.

	\param	logfd	the log's file, -1 if there is none
	\param	build	what tells this build from the others, a string that stays
*/
void I_WiiAliveStart(int logfd, const char *build)
{
	u32 *ctx = (u32 *)~(u32)LWP_GetSelf();

	if (alive_mainctx)
		return;
	if (((u32)ctx & 3) || (u32)ctx < 0x80000000 || (u32)ctx >= 0x94000000)
		return; // not what it is in the libogc this was written against

	alive_mainctx = ctx;
	alive_logfd = logfd;
	if (build)
		alive_build = build;
	LWP_CreateThread(&alive_thread, I_WiiAliveThread, NULL, alive_stack, sizeof (alive_stack), ALIVE_PRIORITY);
}

// How long a read that misses the caches takes in a piece of memory, in
// tenths of a nanosecond, and how long reading straight through it takes,
// in microseconds. A big level's tables are mostly in MEM2 and the
// renderer goes through them every frame: this says what that costs.
// size: a few times the 256 KB second-level cache. Overwrites the piece.
static void I_WiiMemoryTime(u8 *base, unsigned int size, unsigned int *missns10, unsigned int *throughus)
{
	const unsigned int slots = size / 32; // one a cache line
	const unsigned int step = 20011; // odd: goes through every slot once
	unsigned int i;
	void **p;
	volatile u32 sum = 0;
	u64 t0, t1;

	for (i = 0; i < slots; i++)
		*(void **)(base + 32*i) = base + 32*((i + step) % slots);
	DCFlushRange(base, size); // (written to the memory and out of the cache)

	p = (void **)base;
	t0 = gettime();
	for (i = 0; i < 2*slots; i++)
		p = (void **)*p;
	t1 = gettime();
	*missns10 = (unsigned int)(ticks_to_nanosecs(t1 - t0) * 10 / (2*slots));
	if (p == NULL) // (so that the walk is not left out)
		*missns10 = 0;

	DCFlushRange(base, size);
	t0 = gettime();
	for (i = 0; i < size/4; i += 8) // a word of each line, every line
		sum += ((const u32 *)base)[i];
	t1 = gettime();
	*throughus = (unsigned int)ticks_to_microsecs(t1 - t0);
	(void)sum;
}

// Whether dcbt (__builtin_prefetch) lets the console wait for several
// cache lines at once, which nothing has measured before: the game goes
// through thousands of things a tic one after another (r_fps.c's list of
// them, the thinkers), each a few lines in MEM2 that miss the cache. Lines
// at random places in base, read one after another through a list of
// where they are, with a little work between them (about what the
// interpolation does for a thing), first plainly, then with the line 4
// further down the list asked for (dcbt) before each one is read.
// Times in tenths of ns a line.
#define WIITOUCHLINES 4096
static u8 *wiitouchlist[WIITOUCHLINES + 4];

static unsigned int I_WiiTouchWalk(int touch)
{
	unsigned int i, k;
	volatile u32 sum = 0;
	u64 t0, t1;

	t0 = gettime();
	for (i = 0; i < WIITOUCHLINES; i++)
	{
		u32 w;

		if (touch)
			__builtin_prefetch(wiitouchlist[i + 4]);
		w = *(const u32 *)wiitouchlist[i];
		for (k = 0; k < 8; k++) // (the work)
			w = w*33 + k;
		sum += w;
	}
	t1 = gettime();
	(void)sum;
	return (unsigned int)(ticks_to_nanosecs(t1 - t0) * 10 / WIITOUCHLINES);
}

static void I_WiiTouchTime(u8 *base, unsigned int size, unsigned int *plain, unsigned int *touched)
{
	const unsigned int slots = size / 32;
	unsigned int i;

	for (i = 0; i < WIITOUCHLINES + 4; i++)
		wiitouchlist[i] = base + 32*((i*20011u + 7) % slots);
	DCFlushRange(base, size);
	*plain = I_WiiTouchWalk(0);
	DCFlushRange(base, size);
	*touched = I_WiiTouchWalk(1);
}

// times[0..3]: the miss in MEM1, reading through it, the same in MEM2;
// times[4..7]: lines read through a list in MEM1 plainly and with dcbt, the same in MEM2
void I_WiiMemoryTimes(void *mem1, void *mem2, unsigned int size, unsigned int *times); // (z_zone.c)
void I_WiiMemoryTimes(void *mem1, void *mem2, unsigned int size, unsigned int *times)
{
	I_WiiMemoryTime(mem1, size, &times[0], &times[1]);
	I_WiiMemoryTime(mem2, size, &times[2], &times[3]);
	I_WiiTouchTime(mem1, size, &times[4], &times[5]);
	I_WiiTouchTime(mem2, size, &times[6], &times[7]);
}

#endif // _WII
