// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Wired USB gamepads on the Wii
///
///        The Wii's SDL only knows the Nintendo controllers. A USB pad
///        plugged into the console is read here with libogc's raw USB calls
///        and handed to SDL as a virtual game controller, so the rest of the
///        game sees it like any other pad: it is given to a player when it
///        appears, shows in "Select Gamepad...", and its buttons and sticks
///        come in as SDL controller events.
///
///        Known pads (PlayStation, Switch) are read with their own code. Any
///        other HID device is asked once for its report description, and if
///        that describes a joystick or gamepad it is read from that.
///
///        The USB side is taken from ioQuake3-wii (code/input/wii_usb_hid.c),
///        where these rules were learnt on the console:
///        - never USB_SetConfiguration(), IOS has configured the pad already;
///        - every buffer IOS writes to is 32-byte aligned and not on the
///          stack, and the report buffer is as long as the largest report
///          (a 32-byte one crashed on a 64-byte DualShock 4 report);
///        - nothing blocking and no file I/O in the IOS callback, it only
///          parses the report and asks for the next one;
///        - pads coming and going are found by asking for the device list
///          now and then, USB_DeviceChangeNotifyAsync() froze the console;
///        - only HID class devices: Xbox pads (vendor class 0xFF) crash the
///          console on their first report, inside libogc/IOS.
///        One pad at a time. USB_Initialize() has already been called by
///        MOUSE_Init() at startup, calling it again does nothing.
///
///        Kept clear of the game's headers, like i_wii.c.

#ifdef _WII

#include <gccore.h>
#include <ogc/usb.h>
#include <ogc/lwp_watchdog.h>
#include <malloc.h>
#include <string.h>
#include <stdio.h>

#include "SDL.h"

void I_OutputMsg(const char *fmt, ...);
void I_WiiUSBPadPoll(void);
void I_WiiUSBPadShutdown(void);

// Buttons in SDL's own game controller order, so that the virtual pad's
// button N is SDL_CONTROLLER_BUTTON N (see VIRTUAL_JoystickGetGamepadMapping)
#define PAD_A      (1u << SDL_CONTROLLER_BUTTON_A)
#define PAD_B      (1u << SDL_CONTROLLER_BUTTON_B)
#define PAD_X      (1u << SDL_CONTROLLER_BUTTON_X)
#define PAD_Y      (1u << SDL_CONTROLLER_BUTTON_Y)
#define PAD_BACK   (1u << SDL_CONTROLLER_BUTTON_BACK)
#define PAD_GUIDE  (1u << SDL_CONTROLLER_BUTTON_GUIDE)
#define PAD_START  (1u << SDL_CONTROLLER_BUTTON_START)
#define PAD_L3     (1u << SDL_CONTROLLER_BUTTON_LEFTSTICK)
#define PAD_R3     (1u << SDL_CONTROLLER_BUTTON_RIGHTSTICK)
#define PAD_LB     (1u << SDL_CONTROLLER_BUTTON_LEFTSHOULDER)
#define PAD_RB     (1u << SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)
#define PAD_DUP    (1u << SDL_CONTROLLER_BUTTON_DPAD_UP)
#define PAD_DDOWN  (1u << SDL_CONTROLLER_BUTTON_DPAD_DOWN)
#define PAD_DLEFT  (1u << SDL_CONTROLLER_BUTTON_DPAD_LEFT)
#define PAD_DRIGHT (1u << SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
#define PAD_NUMBUTTONS (SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1)

typedef struct
{
	u32 buttons;
	s16 lx, ly, rx, ry; // -32767..32767, up is negative like SDL
	u8 lt, rt; // 0..255
} usbpad_t;

typedef struct
{
	u16 vid, pid;
	const char *name;
	s32 (*init)(s32 fd, u8 out_ep); // NULL if the pad talks by itself
	void (*parse)(const u8 *report, u16 len, usbpad_t *out);
	int switchsteps; // talked into sending with SwitchStep() from the poll
} usbprofile_t;

static u32 HatButtons(u8 hat)
{
	switch (hat & 0x0F) // 0 up, clockwise to 7 up-left, anything else let go
	{
		case 0: return PAD_DUP;
		case 1: return PAD_DUP|PAD_DRIGHT;
		case 2: return PAD_DRIGHT;
		case 3: return PAD_DRIGHT|PAD_DDOWN;
		case 4: return PAD_DDOWN;
		case 5: return PAD_DDOWN|PAD_DLEFT;
		case 6: return PAD_DLEFT;
		case 7: return PAD_DLEFT|PAD_DUP;
		default: return 0;
	}
}

static s16 Centred8(u8 v)
{
	return (s16)(((s32)v - 128)*256);
}

// DualShock 4: report 0x01, needs nothing to start. Face buttons by position.
static void PS4_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	u32 b;

	if (len < 10 || d[0] != 0x01)
		return;

	out->lx = Centred8(d[1]);
	out->ly = Centred8(d[2]);
	out->rx = Centred8(d[3]);
	out->ry = Centred8(d[4]);

	b = HatButtons(d[5]);
	if (d[5] & 0x10) b |= PAD_X; // square
	if (d[5] & 0x20) b |= PAD_A; // cross
	if (d[5] & 0x40) b |= PAD_B; // circle
	if (d[5] & 0x80) b |= PAD_Y; // triangle
	if (d[6] & 0x01) b |= PAD_LB;
	if (d[6] & 0x02) b |= PAD_RB;
	if (d[6] & 0x10) b |= PAD_BACK; // share
	if (d[6] & 0x20) b |= PAD_START; // options
	if (d[6] & 0x40) b |= PAD_L3;
	if (d[6] & 0x80) b |= PAD_R3;
	if (d[7] & 0x01) b |= PAD_GUIDE; // PS
	out->buttons = b;

	out->lt = d[8];
	out->rt = d[9];
}

// DualSense: like the DualShock 4 with the bytes moved (hid-playstation.c)
static void DualSense_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	u32 b;

	if (len < 11 || d[0] != 0x01)
		return;

	out->lx = Centred8(d[1]);
	out->ly = Centred8(d[2]);
	out->rx = Centred8(d[3]);
	out->ry = Centred8(d[4]);
	out->lt = d[5];
	out->rt = d[6];

	b = HatButtons(d[8]);
	if (d[8] & 0x10) b |= PAD_X;
	if (d[8] & 0x20) b |= PAD_A;
	if (d[8] & 0x40) b |= PAD_B;
	if (d[8] & 0x80) b |= PAD_Y;
	if (d[9] & 0x01) b |= PAD_LB;
	if (d[9] & 0x02) b |= PAD_RB;
	if (d[9] & 0x10) b |= PAD_BACK; // create
	if (d[9] & 0x20) b |= PAD_START; // options
	if (d[9] & 0x40) b |= PAD_L3;
	if (d[9] & 0x80) b |= PAD_R3;
	if (d[10] & 0x01) b |= PAD_GUIDE; // PS
	out->buttons = b;
}

// Sixaxis / DualShock 3 stays in "charging only" until these two feature
// reports have been read (hid-sony.c)
static s32 PS3_Init(s32 fd, u8 out_ep)
{
	u8 *buf = memalign(32, 32);
	s32 ret;

	(void)out_ep;
	if (!buf)
		return USB_FAILED;
	ret = USB_ReadCtrlMsg(fd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT,
		(USB_REPTYPE_FEATURE << 8) | 0xF2, 0, 17, buf);
	if (ret >= 0)
		ret = USB_ReadCtrlMsg(fd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT,
			(USB_REPTYPE_FEATURE << 8) | 0xF5, 0, 8, buf);
	free(buf);
	return ret;
}

static void PS3_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	u32 b = 0;

	if (len < 10 || d[0] != 0x01)
		return;

	if (d[2] & 0x01) b |= PAD_BACK; // select
	if (d[2] & 0x02) b |= PAD_L3;
	if (d[2] & 0x04) b |= PAD_R3;
	if (d[2] & 0x08) b |= PAD_START;
	if (d[2] & 0x10) b |= PAD_DUP;
	if (d[2] & 0x20) b |= PAD_DRIGHT;
	if (d[2] & 0x40) b |= PAD_DDOWN;
	if (d[2] & 0x80) b |= PAD_DLEFT;
	if (d[3] & 0x04) b |= PAD_LB;
	if (d[3] & 0x08) b |= PAD_RB;
	if (d[3] & 0x10) b |= PAD_Y; // triangle
	if (d[3] & 0x20) b |= PAD_A; // cross
	if (d[3] & 0x40) b |= PAD_B; // circle
	if (d[3] & 0x80) b |= PAD_X; // square
	if (d[4] & 0x01) b |= PAD_GUIDE; // PS
	out->buttons = b;

	out->lx = Centred8(d[6]);
	out->ly = Centred8(d[7]);
	out->rx = Centred8(d[8]);
	out->ry = Centred8(d[9]);
	out->lt = (len > 18) ? d[18] : ((d[3] & 0x01) ? 255 : 0); // L2 pressure, else the bit
	out->rt = (len > 19) ? d[19] : ((d[3] & 0x02) ? 255 : 0);
}

// Switch Pro Controller, and the pads of other makers that say they are one.
// It stays silent until it has been taken through the steps a Switch takes it
// through (hid-nintendo.c): see SwitchStep(). Its input comes in reports
// 0x30 (full mode), 0x21 (answers to settings, with the same input bytes in
// front) and 0x3F (plain HID mode, some third-party pads stay in it). Buttons
// by their labels, like the Classic Controller in this port: A accelerates.
static void SwitchPro_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	u32 b = 0;
	u16 lx, ly, rx, ry;

	if (len >= 12 && d[0] == 0x3F)
	{
		// plain HID: B A Y X L R ZL ZR, then - + LS RS Home, a hat, four
		// 16-bit sticks centred on 0x8000 with down positive
		if (d[1] & 0x01) b |= PAD_B;
		if (d[1] & 0x02) b |= PAD_A;
		if (d[1] & 0x04) b |= PAD_Y;
		if (d[1] & 0x08) b |= PAD_X;
		if (d[1] & 0x10) b |= PAD_LB;
		if (d[1] & 0x20) b |= PAD_RB;
		if (d[2] & 0x01) b |= PAD_BACK;
		if (d[2] & 0x02) b |= PAD_START;
		if (d[2] & 0x04) b |= PAD_L3;
		if (d[2] & 0x08) b |= PAD_R3;
		if (d[2] & 0x10) b |= PAD_GUIDE;
		b |= HatButtons(d[3]);
		out->buttons = b;
		out->lt = (d[1] & 0x40) ? 255 : 0;
		out->rt = (d[1] & 0x80) ? 255 : 0;
		out->lx = (s16)((s32)(d[4] | (d[5] << 8)) - 32768);
		out->ly = (s16)((s32)(d[6] | (d[7] << 8)) - 32768);
		out->rx = (s16)((s32)(d[8] | (d[9] << 8)) - 32768);
		out->ry = (s16)((s32)(d[10] | (d[11] << 8)) - 32768);
		if (out->lx == -32768) out->lx = -32767;
		if (out->ly == -32768) out->ly = -32767;
		if (out->rx == -32768) out->rx = -32767;
		if (out->ry == -32768) out->ry = -32767;
		return;
	}

	if (len < 12 || (d[0] != 0x30 && d[0] != 0x21 && d[0] != 0x31))
		return;

	if (d[3] & 0x08) b |= PAD_A;
	if (d[3] & 0x04) b |= PAD_B;
	if (d[3] & 0x02) b |= PAD_X;
	if (d[3] & 0x01) b |= PAD_Y;
	if (d[3] & 0x40) b |= PAD_RB; // R
	if (d[5] & 0x40) b |= PAD_LB; // L
	if (d[4] & 0x01) b |= PAD_BACK; // minus
	if (d[4] & 0x02) b |= PAD_START; // plus
	if (d[4] & 0x04) b |= PAD_R3;
	if (d[4] & 0x08) b |= PAD_L3;
	if (d[4] & 0x10) b |= PAD_GUIDE; // home
	if (d[5] & 0x01) b |= PAD_DDOWN;
	if (d[5] & 0x02) b |= PAD_DUP;
	if (d[5] & 0x04) b |= PAD_DRIGHT;
	if (d[5] & 0x08) b |= PAD_DLEFT;
	out->buttons = b;

	out->rt = (d[3] & 0x80) ? 255 : 0; // ZR, a button
	out->lt = (d[5] & 0x80) ? 255 : 0; // ZL

	// 12 bits each, up is positive on this pad
	lx = (u16)(d[6] | ((d[7] & 0x0F) << 8));
	ly = (u16)((d[7] >> 4) | (d[8] << 4));
	rx = (u16)(d[9] | ((d[10] & 0x0F) << 8));
	ry = (u16)((d[10] >> 4) | (d[11] << 4));
	out->lx = (s16)(((s32)lx - 2048)*16);
	out->ly = (s16)(-((s32)ly - 2048)*16);
	out->rx = (s16)(((s32)rx - 2048)*16);
	out->ry = (s16)(-((s32)ry - 2048)*16);
}

// The wired Switch pads of Hori, PowerA and the like: an 8-byte report with
// no report number, 16 button bits, a hat and four 8-bit sticks (the same
// layout as the Pokken Tournament pad). Not tried on a console.
static void HoriSwitch_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	u16 bits;
	u32 b;

	if (len < 7)
		return;

	bits = (u16)(d[0] | (d[1] << 8));
	b = HatButtons(d[2]);
	if (bits & 0x0001) b |= PAD_Y;
	if (bits & 0x0002) b |= PAD_B;
	if (bits & 0x0004) b |= PAD_A;
	if (bits & 0x0008) b |= PAD_X;
	if (bits & 0x0010) b |= PAD_LB; // L
	if (bits & 0x0020) b |= PAD_RB; // R
	if (bits & 0x0100) b |= PAD_BACK; // minus
	if (bits & 0x0200) b |= PAD_START; // plus
	if (bits & 0x0400) b |= PAD_L3;
	if (bits & 0x0800) b |= PAD_R3;
	if (bits & 0x1000) b |= PAD_GUIDE; // home
	out->buttons = b;

	out->lt = (bits & 0x0040) ? 255 : 0; // ZL
	out->rt = (bits & 0x0080) ? 255 : 0; // ZR
	out->lx = Centred8(d[3]);
	out->ly = Centred8(d[4]);
	out->rx = Centred8(d[5]);
	out->ry = Centred8(d[6]);
}

// HIDPARSE BEGIN (cut out and tested natively, keep it free of libogc)
//
// Any other pad: read from what its HID report description says. Only
// what is inside a Joystick or Gamepad collection counts (a keyboard or a
// mouse has none), and only the input fields of one report: X Y Z Rx Ry Rz,
// a hat, the accelerator and brake of the simulation page, buttons 1-32.
// Left stick X/Y, right stick Z/Rz (else Rx/Ry), triggers brake/accelerator
// (else Rx/Ry when the right stick is Z/Rz). Buttons in their own order:
// 1 A, 2 B, 3 X, 4 Y, 5 LB, 6 RB, 7 left trigger, 8 right trigger, 9 back,
// 10 start, 11 L3, 12 R3, 13 guide; the game's controls can be set to any.

#define HIDF_MAX 48
enum
{
	HIDU_X, HIDU_Y, HIDU_Z, HIDU_RX, HIDU_RY, HIDU_RZ, HIDU_HAT, HIDU_ACCEL, HIDU_BRAKE,
	HIDU_BUTTON // + button number - 1, up to 32
};

typedef struct
{
	unsigned short bit; // from the start of the report's data, after its number
	unsigned char size;
	unsigned char what; // HIDU_
	long lmin, lmax;
} hidfield_t;

typedef struct
{
	hidfield_t f[HIDF_MAX];
	int n;
	int usesids; // reports begin with their number
	int id; // the one the pad's fields are in
	int bytes; // that report's length, number included
	int axes, buttons, hat, triggers; // what was found, for the log
	signed char role[HIDU_BUTTON]; // HIDU_ axis -> 0 lx 1 ly 2 rx 3 ry 4 lt 5 rt, -1 not used
} hidpad_t;

static unsigned long HID_Data(const unsigned char *p, int size)
{
	switch (size)
	{
		case 1: return p[0];
		case 2: return p[0] | (p[1] << 8);
		case 4: return p[0] | (p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
		default: return 0;
	}
}

static long HID_Signed(unsigned long v, int size)
{
	switch (size)
	{
		case 1: return (signed char)v;
		case 2: return (short)v;
		case 4: return (long)(int)v;
		default: return 0;
	}
}

// 1 if the description is a pad that was understood
static int HID_ParsePad(const unsigned char *d, int len, hidpad_t *pad)
{
	struct { unsigned long page; long lmin, lmax; int lminsize, lmaxsize; int rsize, rcount, rid; } g, stack[4];
	unsigned long usages[16];
	int nusages = 0, sp = 0;
	unsigned long umin = 0, umax = 0;
	int hasmin = 0, hasmax = 0;
	int depth = 0, paddepth = -1;
	static unsigned short offs[256];
	int i = 0, k;

	memset(pad, 0, sizeof (*pad));
	memset(offs, 0, sizeof (offs));
	memset(&g, 0, sizeof (g));
	pad->id = -1;

	while (i < len)
	{
		const int prefix = d[i];
		int size = prefix & 3, type, tag;
		unsigned long v;

		if (prefix == 0xFE) // long item
		{
			if (i + 2 >= len)
				break;
			i += 3 + d[i+1];
			continue;
		}
		if (size == 3)
			size = 4;
		if (i + 1 + size > len)
			break;
		v = HID_Data(d + i + 1, size);
		type = (prefix >> 2) & 3;
		tag = prefix >> 4;
		i += 1 + size;

		if (type == 1) // global
		{
			switch (tag)
			{
				case 0: g.page = v; break;
				case 1: g.lmin = HID_Signed(v, size); g.lminsize = size; break;
				case 2: g.lmax = HID_Signed(v, size); g.lmaxsize = size; break;
				case 7: g.rsize = (int)v; break;
				case 8: g.rid = (int)(v & 0xFF); pad->usesids = 1; break;
				case 9: g.rcount = (int)v; break;
				case 10: if (sp < 4) memcpy(&stack[sp++], &g, sizeof (g)); break;
				case 11: if (sp > 0) memcpy(&g, &stack[--sp], sizeof (g)); break;
			}
			continue;
		}
		if (type == 2) // local
		{
			if (size < 4)
				v |= g.page << 16;
			switch (tag)
			{
				case 0: if (nusages < 16) usages[nusages++] = v; break;
				case 1: umin = v; hasmin = 1; break;
				case 2: umax = v; hasmax = 1; break;
			}
			continue;
		}
		if (type != 0)
			continue;

		// main items
		if (tag == 10) // collection
		{
			const unsigned long u = nusages ? usages[0] : 0;
			if (v == 1 && paddepth < 0 && (u == 0x10004 || u == 0x10005))
				paddepth = depth;
			depth++;
		}
		else if (tag == 12) // end collection
		{
			if (depth > 0)
				depth--;
			if (depth == paddepth)
				paddepth = -1;
		}
		else if (tag == 8) // input
		{
			long lmin = g.lmin, lmax = g.lmax;

			// a maximum that only fits unsigned in its size, over a minimum of 0 or more
			// (a 32-bit one stays as it is, and the field is left out below)
			if (lmin >= 0 && lmax < 0 && g.lmaxsize < 4)
				lmax &= (g.lmaxsize == 1) ? 0xFF : 0xFFFF;

			for (k = 0; k < g.rcount; k++)
			{
				const unsigned bit = offs[g.rid];
				unsigned long u;
				int what = -1;

				offs[g.rid] = (unsigned short)(bit + g.rsize);
				if (paddepth < 0 || (v & 1) || !(v & 2)) // outside a pad, constant, or an array
					continue;
				if (hasmin && hasmax)
					u = (umin + (unsigned long)k <= umax) ? umin + k : umax;
				else if (nusages)
					u = usages[k < nusages ? k : nusages - 1];
				else
					continue;

				if ((u >> 16) == 1 && (u & 0xFFFF) >= 0x30 && (u & 0xFFFF) <= 0x35)
					what = HIDU_X + (int)((u & 0xFFFF) - 0x30);
				else if (u == 0x10039)
					what = HIDU_HAT;
				else if (u == 0x200C4)
					what = HIDU_ACCEL;
				else if (u == 0x200C5)
					what = HIDU_BRAKE;
				else if ((u >> 16) == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 32)
					what = HIDU_BUTTON + (int)(u & 0xFFFF) - 1;
				if (what < 0 || g.rsize < 1 || g.rsize > 32 || pad->n >= HIDF_MAX)
					continue;
				if (pad->id < 0)
					pad->id = g.rid;
				else if (pad->id != g.rid)
					continue;
				pad->f[pad->n].bit = (unsigned short)bit;
				pad->f[pad->n].size = (unsigned char)g.rsize;
				pad->f[pad->n].what = (unsigned char)what;
				pad->f[pad->n].lmin = lmin;
				pad->f[pad->n].lmax = lmax;
				pad->n++;
			}
		}
		// every main item ends the local items
		nusages = 0;
		hasmin = hasmax = 0;
	}

	if (pad->id < 0)
		return 0;
	pad->bytes = (offs[pad->id] + 7)/8 + (pad->usesids ? 1 : 0);

	{
		int has[HIDU_BUTTON];
		memset(has, 0, sizeof (has));
		for (k = 0; k < HIDU_BUTTON; k++)
			pad->role[k] = -1;
		for (k = 0; k < pad->n; k++)
		{
			if (pad->f[k].what < HIDU_BUTTON)
				has[pad->f[k].what] = 1;
			else
				pad->buttons++;
		}
		if (has[HIDU_X]) pad->role[HIDU_X] = 0;
		if (has[HIDU_Y]) pad->role[HIDU_Y] = 1;
		if (has[HIDU_Z] && has[HIDU_RZ])
		{
			pad->role[HIDU_Z] = 2;
			pad->role[HIDU_RZ] = 3;
			if (!has[HIDU_BRAKE] && !has[HIDU_ACCEL] && has[HIDU_RX] && has[HIDU_RY])
			{
				pad->role[HIDU_RX] = 4;
				pad->role[HIDU_RY] = 5;
			}
		}
		else if (has[HIDU_RX] && has[HIDU_RY])
		{
			pad->role[HIDU_RX] = 2;
			pad->role[HIDU_RY] = 3;
		}
		if (has[HIDU_BRAKE]) pad->role[HIDU_BRAKE] = 4;
		if (has[HIDU_ACCEL]) pad->role[HIDU_ACCEL] = 5;
		for (k = HIDU_X; k <= HIDU_RZ; k++)
			if (pad->role[k] >= 0 && pad->role[k] < 4)
				pad->axes++;
		for (k = 0; k < HIDU_BUTTON; k++)
			if (pad->role[k] >= 4)
				pad->triggers++;
		pad->hat = has[HIDU_HAT];
	}
	return pad->axes > 0 || pad->buttons > 0;
}

static unsigned long HID_Bits(const unsigned char *d, int len, int bit, int size)
{
	unsigned long v = 0;
	int i;

	for (i = 0; i < size; i++, bit++)
	{
		if ((bit >> 3) >= len)
			break;
		if (d[bit >> 3] & (1 << (bit & 7)))
			v |= 1ul << i;
	}
	return v;
}

// buttons 1-13 onto the virtual pad (-1 and -2 are the triggers)
static const signed char hidbuttonslots[13] =
{
	SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
	SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, -1, -2,
	SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_START,
	SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK, SDL_CONTROLLER_BUTTON_GUIDE
};

static void HID_ReadPad(const hidpad_t *pad, const unsigned char *d, int len, unsigned long *buttons,
	short axes[4], unsigned char triggers[2])
{
	int k, digitall = 0, digitalr = 0;
	unsigned long b = 0;

	if (pad->usesids)
	{
		if (len < 1 || d[0] != pad->id)
			return;
		d++;
		len--;
	}
	for (k = 0; k < pad->n; k++)
	{
		const hidfield_t *f = &pad->f[k];
		long v = (long)HID_Bits(d, len, f->bit, f->size);
		const long range = f->lmax - f->lmin;

		if (f->lmin < 0 && f->size < 32 && (v & (1L << (f->size - 1))))
			v -= 1L << f->size; // signed field

		if (f->what >= HIDU_BUTTON)
		{
			const int n = f->what - HIDU_BUTTON;
			if (!v || n >= 13)
				continue;
			if (hidbuttonslots[n] == -1)
				digitall = 1;
			else if (hidbuttonslots[n] == -2)
				digitalr = 1;
			else
				b |= 1ul << hidbuttonslots[n];
		}
		else if (f->what == HIDU_HAT)
		{
			const long h = v - f->lmin;
			if (range == 7 && h >= 0 && h <= 7)
				b |= HatButtons((unsigned char)h);
			else if (range == 3 && h >= 0 && h <= 3)
				b |= HatButtons((unsigned char)(h*2));
		}
		else if (pad->role[f->what] >= 0 && range > 0)
		{
			const int r = pad->role[f->what];
			if (v < f->lmin)
				v = f->lmin;
			if (v > f->lmax)
				v = f->lmax;
			if (r < 4)
				axes[r] = (short)((long long)(v - f->lmin)*65534/range - 32767);
			else
				triggers[r - 4] = (unsigned char)((long long)(v - f->lmin)*255/range);
		}
	}
	*buttons = b;
	if (digitall && triggers[0] < 255)
		triggers[0] = 255;
	if (digitalr && triggers[1] < 255)
		triggers[1] = 255;
}
// HIDPARSE END

static hidpad_t genericpad;
static char genericname[32];

static void Generic_Parse(const u8 *d, u16 len, usbpad_t *out)
{
	unsigned long buttons = 0;
	short axes[4];
	unsigned char triggers[2] = {0, 0};

	if (genericpad.usesids && (len < 1 || d[0] != genericpad.id))
		return; // another report: leave the pad as it was
	axes[0] = out->lx; axes[1] = out->ly; axes[2] = out->rx; axes[3] = out->ry;
	HID_ReadPad(&genericpad, d, len, &buttons, axes, triggers);
	out->buttons = (u32)buttons;
	out->lx = axes[0]; out->ly = axes[1]; out->rx = axes[2]; out->ry = axes[3];
	out->lt = triggers[0];
	out->rt = triggers[1];
}

static usbprofile_t genericprofile = {0, 0, genericname, NULL, Generic_Parse, 0};

// USB_CLASS_HID also covers keyboards and mice: only these are opened at once,
// anything else is asked for its description first
static const usbprofile_t profiles[] =
{
	{0x054C, 0x0268, "DualShock 3", PS3_Init, PS3_Parse, 0},
	{0x054C, 0x05C4, "DualShock 4", NULL, PS4_Parse, 0},
	{0x054C, 0x09CC, "DualShock 4", NULL, PS4_Parse, 0},
	{0x054C, 0x0CE6, "DualSense", NULL, DualSense_Parse, 0},
	{0x054C, 0x0DF2, "DualSense Edge", NULL, DualSense_Parse, 0},
	{0x057E, 0x2009, "Switch Pro Controller", NULL, SwitchPro_Parse, 1},
	{0x0F0D, 0x00C1, "HORIPAD for Switch", NULL, HoriSwitch_Parse, 0},
	{0x0F0D, 0x0092, "Hori Pokken pad", NULL, HoriSwitch_Parse, 0},
	{0x20D6, 0xA711, "PowerA Switch pad", NULL, HoriSwitch_Parse, 0},
};
#define NUMPROFILES (sizeof (profiles)/sizeof (profiles[0]))

#define REPORTSIZE 64 // IOS writes as much as the endpoint's packet, not what was asked for
#define LISTSIZE 16
#define SCANFRAMES 90 // look for a pad about every second and a half
#define REPORTKINDS 8
#define WATCHMS 3000 // what a pad sent in this long after it was opened goes in the log

static int started = 0;
static volatile s32 padfd = -1; // read in the IOS callback
static const usbprofile_t *volatile profile = NULL; // read in the IOS callback
static u8 inep = 0, outep = 0, padiface = 0;
static u16 outsize = 0;
static usbpad_t pad; // written by the IOS callback
static u8 report[REPORTSIZE] ATTRIBUTE_ALIGN(32);
static u8 *outbuf = NULL; // what is sent to the pad, 32-byte aligned
static volatile int closeasked = 0; // set by the callback, acted on by the poll
static volatile s32 closeresult = 0;
static int scanwait = 0;

// What the pad sent, kept by the callback for the log: each kind of report
// (its first byte), how many and how long, and the start of the first one
static volatile u8 kindid[REPORTKINDS], kindlen[REPORTKINDS];
static volatile u32 kindcount[REPORTKINDS];
static u8 kindfirst[REPORTKINDS][16];
static volatile int kinds = 0;
static u64 openedat;
static int watchlogged = 0;

// Answers the pad gave to SwitchStep(), kept by the callback
static volatile u8 sw81 = 0; // the command the last 0x81 answered
static volatile u8 sw21 = 0; // the setting the last 0x21 answered
static volatile u32 swanswers = 0; // goes up with each answer

// A pad that answers nothing on its interrupt endpoint (the GameSir T3 Lite in
// both its Switch and its DualShock 4 mode, sixty-second and sixty-third
// builds) is asked what a PC asks a new pad for, each answer in the log, and
// if it hands over its input report when asked for it on the control
// endpoint (HID GET_REPORT), it is read that way, once a frame
#define PROBEMS 1000 // nothing on the interrupt endpoint in this long: ask
#define ASKEDMS 2000 // still nothing in this long: read it by asking
static volatile u32 intrreports = 0; // reports that came on the interrupt endpoint
static volatile s32 readerr = 0; // asking IOS for the next one failed with this
static int readerrlogged = 0;
static int probed = 0;
static int byasking = 0; // read with GET_REPORT
static int askid = -1; // the report it gave when asked, -1 none
static u8 askreport[REPORTSIZE] ATTRIBUTE_ALIGN(32);
static volatile int askbusy = 0;
static volatile u32 askanswers = 0, askfailed = 0;
static volatile s32 askerr = 0;
static int swsentok = 0, swsentfailed = 0;
static s32 swsenterr = 0;

static SDL_Joystick *virtualpad = NULL;
static SDL_JoystickID virtualid = -1;
static u16 seenvid[16], seenpid[16]; // devices already looked at and not taken
static unsigned int seencount = 0;

static void NoteReport(const u8 *d, u16 len)
{
	int i, n = kinds;

	if (!len)
		return;
	for (i = 0; i < n; i++)
		if (kindid[i] == d[0])
		{
			kindcount[i]++;
			return;
		}
	if (n >= REPORTKINDS)
		return;
	kindid[n] = d[0];
	kindlen[n] = (u8)((len > 255) ? 255 : len);
	kindcount[n] = 1;
	memcpy(kindfirst[n], d, (len < 16) ? len : 16);
	kinds = n + 1;
}

static s32 ReadDone(s32 result, void *usrdata)
{
	const usbprofile_t *prof;

	(void)usrdata;
	// an IOS callback: no logging, nothing that waits
	if (result < 0)
	{
		closeresult = result;
		closeasked = 1; // unplugged, most likely; asking again here crashed the console
		return 0;
	}
	NoteReport(report, (u16)result);
	intrreports++;
	prof = profile;
	if (prof)
	{
		if (prof->switchsteps && result >= 2 && report[0] == 0x81)
		{
			sw81 = report[1];
			swanswers++;
		}
		else if (prof->switchsteps && result >= 15 && report[0] == 0x21)
		{
			sw21 = report[14];
			swanswers++;
		}
		prof->parse(report, (u16)result, &pad);
	}
	if (padfd >= 0)
	{
		s32 ret = USB_ReadIntrMsgAsync(padfd, inep, REPORTSIZE, report, ReadDone, NULL);
		if (ret < 0)
			readerr = ret; // logged by the poll
	}
	return 0;
}

// An answer to GET_REPORT, asked for by AskPoll()
static s32 AskDone(s32 result, void *usrdata)
{
	const usbprofile_t *prof = profile;

	(void)usrdata;
	// an IOS callback: no logging, nothing that waits
	if (result > 0)
	{
		askanswers++;
		NoteReport(askreport, (u16)result);
		if (prof)
			prof->parse(askreport, (u16)result, &pad);
	}
	else
	{
		askfailed++;
		askerr = result;
		if (result == -7022 && padfd >= 0) // USB_ECANCELED: unplugged
		{
			closeresult = result;
			closeasked = 1;
		}
	}
	askbusy = 0;
	return 0;
}

static void AskPoll(void)
{
	s32 ret;

	if (askbusy || askid < 0 || padfd < 0)
		return;
	askbusy = 1;
	ret = USB_ReadCtrlMsgAsync(padfd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT,
		(USB_REPTYPE_INPUT << 8) | (u8)askid, padiface, REPORTSIZE, askreport, AskDone, NULL);
	if (ret < 0)
	{
		askfailed++;
		askerr = ret;
		askbusy = 0;
	}
}

// The Switch's steps, one each poll, waiting for the answer to each before
// the next (the sixty-first build sent them all at once without reading the
// answers, and a third-party "Switch Pro Controller" never sent its input).
// Sent on the interrupt endpoint, padded to its packet length like a Switch
// does; if the first two get no answer that way, all over again as HID
// SET_REPORT on the control endpoint.
typedef struct
{
	u8 sub; // 0: an 0x80 command, else a setting (0x01 report) with this number
	u8 arg;
	u16 waitms; // for its answer
} swstep_t;

static const swstep_t swsteps[] =
{
	{0, 0x01, 150}, // status
	{0, 0x02, 150}, // handshake
	{0, 0x03, 150}, // faster link
	{0, 0x02, 150}, // handshake again at that speed
	{0, 0x04, 60}, // talk USB only, no timeout: no answer to it
	{0x03, 0x30, 200}, // report mode: full, 0x30
	{0x48, 0x01, 200}, // rumble on
	{0x30, 0x01, 200}, // player 1 light
};
#define NUMSWSTEPS (sizeof (swsteps)/sizeof (swsteps[0]))

static int swstep = -1; // -1 not started, NUMSWSTEPS done
static int swbycontrol = 0;
static u64 swsentat;
static u32 swanswersbefore;
static int swanswered, swmissed;
static u8 swcounter;

static s32 SwitchSendOnce(const swstep_t *s)
{
	const u16 len = outsize ? outsize : 64;

	memset(outbuf, 0, 64);
	if (!s->sub)
	{
		outbuf[0] = 0x80;
		outbuf[1] = s->arg;
	}
	else
	{
		static const u8 rumbleoff[8] = {0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40};
		outbuf[0] = 0x01;
		outbuf[1] = swcounter++ & 0x0F;
		memcpy(outbuf + 2, rumbleoff, 8);
		outbuf[10] = s->sub;
		outbuf[11] = s->arg;
	}
	if (swbycontrol || !outep)
		return USB_WriteCtrlMsg(padfd, USB_REQTYPE_INTERFACE_SET, USB_REQ_SETREPORT,
			(USB_REPTYPE_OUTPUT << 8) | outbuf[0], padiface, len, outbuf);
	return USB_WriteIntrMsg(padfd, outep, len, outbuf);
}

// The same, what IOS said kept for the log
static void SwitchSend(const swstep_t *s)
{
	const s32 ret = SwitchSendOnce(s);

	if (ret < 0)
	{
		swsentfailed++;
		swsenterr = ret;
	}
	else
		swsentok++;
}

static int SwitchAnswered(const swstep_t *s)
{
	if (swanswers == swanswersbefore)
		return 0;
	return s->sub ? (sw21 == s->sub) : (sw81 == s->arg);
}

static void SwitchStep(void)
{
	const swstep_t *s;
	u32 waited;

	if (swstep < 0)
	{
		swstep = 0;
		swanswered = swmissed = 0;
		swanswersbefore = swanswers;
		SwitchSend(&swsteps[0]);
		swsentat = gettime();
		return;
	}
	if (swstep >= (int)NUMSWSTEPS)
		return;

	s = &swsteps[swstep];
	waited = ticks_to_millisecs(gettime() - swsentat);
	if (s->sub || s->arg != 0x04)
	{
		if (SwitchAnswered(s))
			swanswered++;
		else if (waited < s->waitms)
			return;
		else
			swmissed++;
	}
	else if (waited < s->waitms)
		return;

	swstep++;
	if (swstep == 2 && !swanswered && !swbycontrol)
	{
		swbycontrol = 1; // no answer on the interrupt endpoint: try the other way
		swstep = 0;
		swmissed = 0;
	}
	if (swstep >= (int)NUMSWSTEPS)
	{
		I_OutputMsg("USB pad: %s: %d of %d steps of the Switch's start answered, sent %s; IOS took %d of the sends, refused %d (last %d)\n",
			profile->name, swanswered, (int)NUMSWSTEPS - 1, swbycontrol ? "as SET_REPORT" : "on the interrupt endpoint",
			swsentok, swsentfailed, (int)swsenterr);
		return;
	}
	swanswersbefore = swanswers;
	SwitchSend(&swsteps[swstep]);
	swsentat = gettime();
}

static void LogReports(const char *when)
{
	char line[256];
	int i, j, n = kinds, pos;

	pos = snprintf(line, sizeof line, "USB pad: %s %s: ", profile ? profile->name : "pad", when);
	if (!n)
		snprintf(line + pos, sizeof line - pos, "it sent nothing");
	for (i = 0; i < n && pos < (int)sizeof line - 32; i++)
		pos += snprintf(line + pos, sizeof line - pos, "%sreport %02x x%u (%u bytes)",
			i ? ", " : "it sent ", kindid[i], (unsigned)kindcount[i], kindlen[i]);
	I_OutputMsg("%s\n", line);
	for (i = 0; i < n; i++)
	{
		pos = snprintf(line, sizeof line, "USB pad:   first %02x:", kindid[i]);
		for (j = 0; j < 16 && j < kindlen[i]; j++)
			pos += snprintf(line + pos, sizeof line - pos, " %02x", kindfirst[i][j]);
		I_OutputMsg("%s\n", line);
	}
}

static size_t HexBytes(char *out, size_t size, const u8 *d, int n)
{
	size_t len = 0;
	int i;

	for (i = 0; i < n && len < size; i++)
		len += (size_t)snprintf(out + len, size - len, " %02x", d[i]);
	return len;
}

/*	Nothing on the interrupt endpoint: what a PC asks a new pad for (the
	strings, SET_IDLE, and for a DualShock 4 the feature reports a PS4 reads),
	then its input report asked for on the control endpoint. Each answer
	goes in the log; an input report handed over makes askid. Done once a
	pad, only for a pad that sent nothing, all of it waits for IOS. */
static void ProbeSilentPad(void)
{
	static const u8 ps4features[3][2] = {{0x02, 37}, {0x12, 16}, {0xA3, 49}};
	u8 *buf;
	char line[320];
	size_t len;
	s32 ret;
	int i, ids[2], nids = 0;

	probed = 1;
	buf = memalign(32, REPORTSIZE);
	if (!buf)
		return;

	len = (size_t)snprintf(line, sizeof line, "USB pad: %s sent nothing on its interrupt endpoint in %d ms; asked for strings 0/1/2:",
		profile->name, PROBEMS);
	for (i = 0; i < 3; i++)
	{
		memset(buf, 0, REPORTSIZE);
		ret = USB_GetAsciiString(padfd, (u8)i, i ? 0x0409 : 0, REPORTSIZE, buf);
		len += (size_t)snprintf(line + len, sizeof line - len, " %d", (int)ret);
	}
	ret = USB_WriteCtrlMsg(padfd, USB_REQTYPE_INTERFACE_SET, USB_REQ_SETIDLE, 0, padiface, 0, NULL);
	len += (size_t)snprintf(line + len, sizeof line - len, ", SET_IDLE %d", (int)ret);
	if (profile->parse == PS4_Parse)
		for (i = 0; i < 3 && len < sizeof line; i++)
		{
			ret = USB_ReadCtrlMsg(padfd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT,
				(USB_REPTYPE_FEATURE << 8) | ps4features[i][0], padiface, ps4features[i][1], buf);
			len += (size_t)snprintf(line + len, sizeof line - len, ", feature %02x %d", ps4features[i][0], (int)ret);
		}
	I_OutputMsg("%s\n", line);

	if (profile->switchsteps)
	{
		ids[nids++] = 0x30;
		ids[nids++] = 0x3F;
	}
	else if (profile == &genericprofile)
		ids[nids++] = genericpad.usesids ? genericpad.id : 0;
	else if (profile->parse == HoriSwitch_Parse)
		ids[nids++] = 0;
	else
		ids[nids++] = 0x01; // the PlayStation pads' input report
	for (i = 0; i < nids; i++)
	{
		memset(buf, 0, REPORTSIZE);
		ret = USB_ReadCtrlMsg(padfd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT,
			(USB_REPTYPE_INPUT << 8) | (u8)ids[i], padiface, REPORTSIZE, buf);
		len = (size_t)snprintf(line, sizeof line, "USB pad: %s: input report %02x asked for gave %d", profile->name, ids[i], (int)ret);
		if (ret > 0)
		{
			len += (size_t)snprintf(line + len, sizeof line - len, ":");
			HexBytes(line + len, sizeof line - len, buf, (ret < 16) ? (int)ret : 16);
			if (askid < 0)
				askid = ids[i];
		}
		I_OutputMsg("%s\n", line);
	}
	free(buf);
}

static void ClosePad(void)
{
	if (profile && probed)
		I_OutputMsg("USB pad: %s: %u reports on the interrupt endpoint, %u when asked, %u asks failed (last %d)\n",
			profile->name, (unsigned)intrreports, (unsigned)askanswers, (unsigned)askfailed, (int)askerr);
	byasking = 0;
	askid = -1;
	if (padfd >= 0)
	{
		s32 fd = padfd;
		padfd = -1;
		USB_CloseDevice(&fd);
	}
	if (profile)
	{
		if (closeasked)
			I_OutputMsg("USB pad: %s let go of (reading it gave %d)\n", profile->name, (int)closeresult);
		else
			I_OutputMsg("USB pad: %s let go of\n", profile->name);
		if (!watchlogged)
			LogReports("before that");
	}
	profile = NULL;
	closeasked = 0;
	memset(&pad, 0, sizeof (pad));
}

// The first interrupt endpoints of an interface (all of them if iface < 0)
static int FindEndpoints(usb_devdesc *dd, int iface, u8 *in, u8 *out, u16 *outmax)
{
	int c, i, e;

	*in = *out = 0;
	*outmax = 0;
	for (c = 0; c < dd->bNumConfigurations; c++)
	{
		usb_configurationdesc *cd = &dd->configurations[c];
		for (i = 0; i < cd->bNumInterfaces; i++)
		{
			usb_interfacedesc *id = &cd->interfaces[i];
			if (iface >= 0 && id->bInterfaceNumber != iface)
				continue;
			for (e = 0; e < id->bNumEndpoints; e++)
			{
				usb_endpointdesc *ep = &id->endpoints[e];
				if ((ep->bmAttributes & 0x03) != USB_ENDPOINT_INTERRUPT)
					continue;
				if (ep->bEndpointAddress & USB_ENDPOINT_IN)
				{
					if (!*in)
						*in = ep->bEndpointAddress;
				}
				else if (!*out)
				{
					*out = ep->bEndpointAddress;
					*outmax = ep->wMaxPacketSize;
				}
			}
		}
	}
	return *in != 0;
}

// The endpoints as IOS hands them over (HID v5 keeps one interrupt IN and one
// interrupt OUT per device and picks them itself: the program only says which
// way), for the log
static void LogEndpoints(usb_devdesc *dd, int iface, const char *name)
{
	static const char *const types[4] = {"control", "isochronous", "bulk", "interrupt"};
	char line[256];
	size_t len;
	int c, i, e;

	len = (size_t)snprintf(line, sizeof line, "USB pad: %s: IOS gives", name);
	for (c = 0; c < dd->bNumConfigurations; c++)
	{
		usb_configurationdesc *cd = &dd->configurations[c];
		for (i = 0; i < cd->bNumInterfaces && len < sizeof line; i++)
		{
			usb_interfacedesc *id = &cd->interfaces[i];
			if (iface >= 0 && id->bInterfaceNumber != iface)
				continue;
			len += (size_t)snprintf(line + len, sizeof line - len, " interface #%d (class %02x, %d endpoints):",
				id->bInterfaceNumber, id->bInterfaceClass, id->bNumEndpoints);
			for (e = 0; e < id->bNumEndpoints && len < sizeof line; e++)
			{
				usb_endpointdesc *ep = &id->endpoints[e];
				len += (size_t)snprintf(line + len, sizeof line - len, " %02x %s %s %u bytes every %u",
					ep->bEndpointAddress, types[ep->bmAttributes & 3],
					(ep->bEndpointAddress & USB_ENDPOINT_IN) ? "in" : "out",
					(unsigned)ep->wMaxPacketSize, (unsigned)ep->bInterval);
			}
		}
	}
	I_OutputMsg("%s\n", line);
}

// The HID interfaces that are not a boot keyboard or mouse, in order; how many
#define MAXPADIFACES 8
static int PadInterfaces(usb_devdesc *dd, int *ifaces)
{
	int c, i, n = 0;

	for (c = 0; c < dd->bNumConfigurations; c++)
	{
		usb_configurationdesc *cd = &dd->configurations[c];
		for (i = 0; i < cd->bNumInterfaces && n < MAXPADIFACES; i++)
		{
			usb_interfacedesc *id = &cd->interfaces[i];
			if (id->bInterfaceClass == USB_CLASS_HID && id->bInterfaceProtocol != 1 && id->bInterfaceProtocol != 2)
				ifaces[n++] = id->bInterfaceNumber;
		}
	}
	return n;
}

// Its report description, parsed: 1 if it is a pad (filled in), 0 if not,
// -1 if it could not be had; *size is its length or the error
static int InterfaceIsPad(s32 fd, int iface, hidpad_t *out, s32 *size)
{
	u8 *desc;
	int ok;

	*size = USB_GetReportDescriptorSize(fd, (u8)iface);
	if (*size < 1 || *size > 4096)
		return -1;
	desc = memalign(32, (*size + 31) & ~31);
	if (!desc)
		return -1;
	if (USB_GetReportDescriptor(fd, (u8)iface, desc, (u16)*size) < 0)
	{
		free(desc);
		return -1;
	}
	ok = HID_ParsePad(desc, *size, out);
	free(desc);
	return ok ? 1 : 0;
}

/*	Which interface is the pad, -1 if none: the first whose own description
	has a joystick or gamepad in it, else (known: 1) the first. The pad code
	took the first HID interface, and for the pads it knows the first
	interrupt endpoint of the whole device; a pad that puts another HID
	interface in front (a maker's own settings channel) was then read where
	nothing comes: the GameSir that "sent nothing" as a Switch Pro and as a
	DualShock 4 (sixty-second build) may be that, not proven. Each device's
	layout is written to the log once. */
static int ChoosePadInterface(s32 fd, usb_devdesc *dd, u16 vid, u16 pid, int known, hidpad_t *out)
{
	int ifaces[MAXPADIFACES], kinds[MAXPADIFACES];
	s32 sizes[MAXPADIFACES];
	hidpad_t tmp;
	int n, i, chosen = -1;
	char line[256];
	size_t len;

	n = PadInterfaces(dd, ifaces);
	for (i = 0; i < n; i++)
	{
		kinds[i] = InterfaceIsPad(fd, ifaces[i], &tmp, &sizes[i]);
		if (kinds[i] == 1 && chosen < 0)
		{
			chosen = ifaces[i];
			if (out)
				*out = tmp;
		}
	}
	if (chosen < 0 && known && n > 0)
		chosen = ifaces[0];

	len = (size_t)snprintf(line, sizeof line, "USB: %04x:%04x has %d HID interface%s that %s not a keyboard or mouse:",
		vid, pid, n, n == 1 ? "" : "s", n == 1 ? "is" : "are");
	for (i = 0; i < n && len < sizeof line; i++)
		len += (size_t)snprintf(line + len, sizeof line - len, " #%d (%s, %d bytes)", ifaces[i],
			kinds[i] == 1 ? "a pad" : kinds[i] == 0 ? "no pad" : "no description", (int)sizes[i]);
	if (len < sizeof line)
		snprintf(line + len, sizeof line - len, "; #%d used\n", chosen);
	I_OutputMsg("%s", line);
	return chosen;
}

static int Seen(u16 vid, u16 pid)
{
	unsigned int i;

	for (i = 0; i < seencount; i++)
		if (seenvid[i] == vid && seenpid[i] == pid)
			return 1;
	return 0;
}

static void NoteSeen(u16 vid, u16 pid)
{
	if (seencount < sizeof (seenvid)/sizeof (seenvid[0]))
	{
		seenvid[seencount] = vid;
		seenpid[seencount] = pid;
		seencount++;
	}
}

// A device nobody knows, its pad interface found: genericpad is filled in
static void DescribedPad(u16 vid, u16 pid)
{
	snprintf(genericname, sizeof genericname, "USB pad %04x:%04x", vid, pid);
	I_OutputMsg("USB pad: %04x:%04x is read from its own description: report %d of %d bytes, %d stick axes, %d triggers, %s, %d buttons\n",
		vid, pid, genericpad.usesids ? genericpad.id : 0, genericpad.bytes, genericpad.axes, genericpad.triggers,
		genericpad.hat ? "a hat" : "no hat", genericpad.buttons);
}

static int OpenPad(const usb_device_entry *ent)
{
	const usbprofile_t *prof = NULL;
	usb_devdesc *dd;
	u8 in, out;
	u16 outmax;
	int ok, iface = -1;
	s32 fd;
	unsigned int p;

	for (p = 0; p < NUMPROFILES; p++)
		if (profiles[p].vid == ent->vid && profiles[p].pid == ent->pid)
		{
			prof = &profiles[p];
			break;
		}
	if (!prof && Seen(ent->vid, ent->pid))
		return 0;

	dd = memalign(32, sizeof (usb_devdesc));
	if (!dd)
		return 0;
	memset(dd, 0, sizeof (*dd));
	if (USB_OpenDevice(ent->device_id, ent->vid, ent->pid, &fd) != USB_OK)
	{
		if (prof)
			I_OutputMsg("USB pad: %s found but could not be opened\n", prof->name);
		else
		{
			I_OutputMsg("USB: device %04x:%04x is not a pad this game knows, and could not be opened\n", ent->vid, ent->pid);
			NoteSeen(ent->vid, ent->pid);
		}
		free(dd);
		return 0;
	}
	if (USB_GetDescriptors(fd, dd) != USB_OK)
	{
		I_OutputMsg("USB pad: %04x:%04x did not describe itself\n", ent->vid, ent->pid);
		if (!prof)
			NoteSeen(ent->vid, ent->pid);
		USB_CloseDevice(&fd);
		free(dd);
		return 0;
	}
	if (!prof)
	{
		iface = ChoosePadInterface(fd, dd, ent->vid, ent->pid, 0, &genericpad);
		if (iface < 0)
		{
			I_OutputMsg("USB: device %04x:%04x is not a pad\n", ent->vid, ent->pid);
			NoteSeen(ent->vid, ent->pid);
			USB_FreeDescriptors(dd);
			USB_CloseDevice(&fd);
			free(dd);
			return 0;
		}
		DescribedPad(ent->vid, ent->pid);
		genericprofile.vid = ent->vid;
		genericprofile.pid = ent->pid;
		prof = &genericprofile;
	}
	else
		iface = ChoosePadInterface(fd, dd, ent->vid, ent->pid, 1, NULL);
	ok = FindEndpoints(dd, iface, &in, &out, &outmax);
	LogEndpoints(dd, iface, prof->name);
	USB_FreeDescriptors(dd);
	free(dd);
	if (!ok)
	{
		I_OutputMsg("USB pad: %s has no endpoint to read\n", prof->name);
		if (prof == &genericprofile)
			NoteSeen(ent->vid, ent->pid);
		USB_CloseDevice(&fd);
		return 0;
	}
	if (prof->init && prof->init(fd, out) < 0)
	{
		I_OutputMsg("USB pad: %s would not start\n", prof->name);
		USB_CloseDevice(&fd);
		return 0;
	}

	memset(&pad, 0, sizeof (pad));
	kinds = 0;
	watchlogged = 0;
	openedat = gettime();
	swstep = -1;
	swbycontrol = 0;
	swcounter = 0;
	swsentok = swsentfailed = 0;
	swsenterr = 0;
	intrreports = 0;
	readerr = 0;
	readerrlogged = 0;
	probed = 0;
	byasking = 0;
	askid = -1;
	askbusy = 0;
	askanswers = askfailed = 0;
	askerr = 0;
	inep = in;
	outep = out;
	outsize = (outmax > 64 || !outmax) ? 64 : outmax;
	padiface = (u8)((iface < 0) ? 0 : iface);
	closeasked = 0;
	profile = prof;
	padfd = fd;
	I_OutputMsg("USB pad: %s (%04x:%04x) in use\n", prof->name, ent->vid, ent->pid);
	// reading first, so that the answers to SwitchStep() are taken in
	{
		s32 ret = USB_ReadIntrMsgAsync(padfd, inep, REPORTSIZE, report, ReadDone, NULL);
		if (ret < 0)
			readerr = ret; // logged by the poll
	}
	return 1;
}

static void Scan(void)
{
	usb_device_entry *list;
	u8 count = 0;
	int i;

	list = memalign(32, sizeof (usb_device_entry)*LISTSIZE);
	if (!list)
		return;
	if (USB_GetDeviceList(list, LISTSIZE, USB_CLASS_HID, &count) == USB_OK)
	{
		for (i = 0; i < count && i < LISTSIZE; i++)
		{
			if (!list[i].vid && !list[i].pid)
				continue;
			if (OpenPad(&list[i]))
				break;
		}
	}
	free(list);
}

static void AttachVirtual(void)
{
	SDL_VirtualJoystickDesc desc;
	int index;

	SDL_zero(desc);
	desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
	desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
	desc.naxes = SDL_CONTROLLER_AXIS_MAX;
	desc.nbuttons = PAD_NUMBUTTONS;
	desc.button_mask = (1u << PAD_NUMBUTTONS) - 1;
	desc.axis_mask = (1u << SDL_CONTROLLER_AXIS_MAX) - 1;
	// no vendor/product: SDL's controller list must not give it another layout
	desc.name = profile->name;

	index = SDL_JoystickAttachVirtualEx(&desc);
	if (index < 0)
	{
		I_OutputMsg("USB pad: SDL took no virtual pad: %s\n", SDL_GetError());
		return;
	}
	virtualpad = SDL_JoystickOpen(index);
	if (!virtualpad)
	{
		SDL_JoystickDetachVirtual(index);
		return;
	}
	virtualid = SDL_JoystickInstanceID(virtualpad);
}

static void DetachVirtual(void)
{
	int i, n;

	if (!virtualpad)
		return;
	SDL_JoystickClose(virtualpad);
	virtualpad = NULL;
	n = SDL_NumJoysticks();
	for (i = 0; i < n; i++)
		if (SDL_JoystickGetDeviceInstanceID(i) == virtualid)
		{
			SDL_JoystickDetachVirtual(i);
			break;
		}
	virtualid = -1;
}

// Hand the pad's state to SDL, which turns the changes into events at the
// next SDL_GameControllerUpdate
static void FeedVirtual(void)
{
	const volatile usbpad_t *v = (const volatile usbpad_t *)&pad;
	const u32 b = v->buttons;
	int i;

	for (i = 0; i < PAD_NUMBUTTONS; i++)
		SDL_JoystickSetVirtualButton(virtualpad, i, (b & (1u << i)) ? SDL_PRESSED : SDL_RELEASED);
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_LEFTX, v->lx);
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_LEFTY, v->ly);
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_RIGHTX, v->rx);
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_RIGHTY, v->ry);
	// triggers from 0 up, as the Gamecube pad sends them (see Impl_WiiTriggerValue)
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_TRIGGERLEFT, (Sint16)(v->lt*128));
	SDL_JoystickSetVirtualAxis(virtualpad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, (Sint16)(v->rt*128));
}

/**	\brief Once a frame, before SDL reads its controllers
*/
void I_WiiUSBPadPoll(void)
{
	if (!SDL_WasInit(SDL_INIT_JOYSTICK))
		return;

	if (!started)
	{
		if (USB_Initialize() != USB_OK)
			return;
		if (!outbuf)
			outbuf = memalign(32, 64);
		if (!outbuf)
			return;
		started = 1;
		scanwait = 0;
	}

	if (closeasked)
	{
		DetachVirtual();
		ClosePad();
		scanwait = 0; // plugged back in: no need to wait
	}

	if (padfd < 0)
	{
		if (--scanwait > 0)
			return;
		scanwait = SCANFRAMES;
		Scan();
		if (padfd < 0)
			return;
	}

	if (profile && profile->switchsteps)
		SwitchStep();
	if (readerr && !readerrlogged)
	{
		I_OutputMsg("USB pad: %s: IOS would not read its interrupt endpoint: %d\n", profile->name, (int)readerr);
		readerrlogged = 1;
	}
	if (profile && !byasking)
	{
		const u32 ms = ticks_to_millisecs(gettime() - openedat);
		if (!probed && !intrreports && ms >= PROBEMS && (!profile->switchsteps || swstep >= (int)NUMSWSTEPS))
			ProbeSilentPad();
		else if (probed == 1 && ms >= ASKEDMS)
		{
			probed = 2; // decided
			if (intrreports)
				I_OutputMsg("USB pad: %s: its interrupt endpoint started after the questions (%u reports)\n",
					profile->name, (unsigned)intrreports);
			else if (askid >= 0)
			{
				byasking = 1;
				I_OutputMsg("USB pad: %s: read by asking for report %02x once a frame, its interrupt endpoint stays silent\n",
					profile->name, askid);
			}
			else
				I_OutputMsg("USB pad: %s: still silent, and it gives no input report when asked\n", profile->name);
		}
	}
	if (byasking)
		AskPoll();
	if (!watchlogged && ticks_to_millisecs(gettime() - openedat) >= WATCHMS)
	{
		LogReports("in its first 3 s");
		watchlogged = 1;
	}

	if (!virtualpad)
		AttachVirtual();
	if (virtualpad)
		FeedVirtual();
}

/**	\brief Let go of the pad, when the game quits
*/
void I_WiiUSBPadShutdown(void)
{
	if (!started)
		return;
	if (SDL_WasInit(SDL_INIT_JOYSTICK))
		DetachVirtual();
	virtualpad = NULL; // SDL let go of it by itself otherwise
	virtualid = -1;
	ClosePad();
	started = 0;
}

#endif
