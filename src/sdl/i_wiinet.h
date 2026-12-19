// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief The Wii's network, as much of it as the game's socket code asks for

#ifndef __I_WIINET__
#define __I_WIINET__

#ifdef _WII

struct sockaddr; // so that this can be read without the socket headers

// What went over the network, for the log. Two counts are kept: 0 for a
// whole level, 1 for the game to start again whenever it likes.
typedef struct
{
	unsigned int sent, sendfailed, sendslow; // packets handed over, refused, and calls that took over 5 ms
	unsigned int sendworst, sendtime; // the longest of those calls and all of them together, microseconds
	unsigned int got, reads, readfailed, readslow; // packets taken, times asked, reads refused for more than "nothing there"
	unsigned int readworst, readtime; // the longest read, with a packet or without, and all of them, microseconds
	unsigned int gapworst; // the longest time from one packet coming in to the next, milliseconds
	int lasterror; // what the console said the last time something was refused
	unsigned int asked, answered; // the router, on its own socket (I_WiiNetProbe)
	unsigned int answerworst, answertime; // its slowest answer and all of them together, microseconds
	unsigned int silence; // the longest time from one answer of its to the next, or to now, milliseconds
} wiinetcount_t;

void I_WiiNetCount(int which, wiinetcount_t *out, int again); // out or again may be left out

// Asks the router something a few times a second and takes its answers, to be
// called once a frame. For the log only: a net game that stands still while
// the router goes on answering is waiting for something past the router.
void I_WiiNetProbe(void);
const char *I_WiiNetProbeAddress(void); // who is asked, "" if nobody could be

// kept to plain types: this is read both by the game and next to libogc's headers
int I_WiiNetStart(void); // 1 once the console is on the network, may take a good while
int I_WiiNetIsUp(void);
int I_WiiNetError(void); // what libogc answered when something last went wrong
const char *I_WiiNetAddress(void); // the console's own address, as text

int I_WiiNetSocket(int domain, int type, int protocol);
int I_WiiNetNonBlock(int s);
int I_WiiNetSetOpt(int s, int level, int option, const void *value, unsigned int len);
int I_WiiNetBind(int s, const struct sockaddr *addr, unsigned int len);
int I_WiiNetGetName(int s, struct sockaddr *addr, unsigned int *len);
int I_WiiNetClose(int s);
int I_WiiNetSendTo(int s, const void *buf, int len, int flags, const struct sockaddr *to, unsigned int tolen);
int I_WiiNetRecvFrom(int s, void *buf, int len, int flags, struct sockaddr *from, unsigned int *fromlen);

#endif

#endif
