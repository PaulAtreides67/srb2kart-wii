// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief The Wii's network, as much of it as the game's socket code asks for
///
///        These go to libogc's net_ calls, not to the BSD names it also
///        has: what the console's network wants differs from a PC's in
///        a few places and they are all dealt with here. Like i_wii.c
///        this is kept clear of the game's headers.

#ifdef _WII

#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "i_wiinet.h"

void I_WiiAlive(const char *stage); // sdl/i_wii.c

// How long the console is given to get on the network. Without an address
// libogc gives up by itself after about 14 seconds.
#define NETSTART_MS 20000

// An address the way the console's network takes it: length, family, port
// and address, and nothing after them.
#define IOSADDR_LEN 8

// what is handed over for the console to write into: a cache line to itself
typedef union
{
	struct sockaddr_in in;
	u8 pad[32];
} iosaddr_t;

static int netup = 0;
static int neterror = 0;
static char netaddress[16] = "";

static int I_WiiNetFail(s32 r)
{
	neterror = r;
	errno = (r < 0 && r > -10000) ? -r : EIO;
	return -1;
}

// Every packet goes to the console's own network processor and back, and
// the game waits for the answer. How long that took and what came of it is
// counted here, so that a net game that stands still can be told apart:
// nothing coming in, nothing going out, or the console itself not answering.
#define NETCOUNTS 2
#define NETSLOW_US 5000

static wiinetcount_t netcount[NETCOUNTS];
static u64 netlastgot = 0;
static u64 probelastanswer = 0; // (the router's last answer, see I_WiiNetProbe)
static u64 probelastlooked = 0; // (and when its answers were last looked for)
#define PROBE_AWAY_MS 1000 // not looked for this long: the game was elsewhere, no silence of the router's

static void I_WiiNetCounted(int sending, u64 began, s32 r)
{
	const u64 now = gettime();
	const unsigned int took = (unsigned int)ticks_to_microsecs(now - began);
	const unsigned int gap = (!sending && r > 0 && netlastgot) ? (unsigned int)ticks_to_millisecs(now - netlastgot) : 0;
	int i;

	for (i = 0; i < NETCOUNTS; i++)
	{
		wiinetcount_t *c = &netcount[i];

		if (sending)
		{
			if (r < 0)
			{
				c->sendfailed++;
				c->lasterror = r;
			}
			else
				c->sent++;
			if (took >= NETSLOW_US)
				c->sendslow++;
			if (took > c->sendworst)
				c->sendworst = took;
			c->sendtime += took;
		}
		else
		{
			c->reads++;
			c->readtime += took;
			if (r > 0)
			{
				c->got++;
				if (gap > c->gapworst)
					c->gapworst = gap;
			}
			else if (r < 0 && r != -EAGAIN)
			{
				c->readfailed++;
				c->lasterror = r;
			}
			if (took >= NETSLOW_US)
				c->readslow++;
			if (took > c->readworst)
				c->readworst = took;
		}
	}

	if (!sending && r > 0)
		netlastgot = now;
}

/**	\brief What went over the network since a count was last started again

	\param	which	0 or 1, two counts that know nothing of each other
	\param	out	where to, if wanted
	\param	again	start this count from nothing
*/
void I_WiiNetCount(int which, wiinetcount_t *out, int again)
{
	if (which < 0 || which >= NETCOUNTS)
		return;
	if (out)
	{
		*out = netcount[which];
		// (the silence that is still going on counts too)
		if (probelastanswer && ticks_to_millisecs(gettime() - probelastlooked) < PROBE_AWAY_MS)
		{
			const unsigned int quiet = (unsigned int)ticks_to_millisecs(gettime() - probelastanswer);

			if (quiet > out->silence)
				out->silence = quiet;
		}
	}
	if (again)
		memset(&netcount[which], 0, sizeof (netcount[which]));
}

/**	\brief Get the console on the network

	Only ever called when a game over the network is asked for. It takes
	a few seconds with an access point in reach and much longer to give up
	without one.

	\return	1 if the network can be used
*/
int I_WiiNetStart(void)
{
	u64 began;
	s32 status;
	u32 ip;

	if (netup)
		return 1;

	// Not net_init(): that one sleeps until the start has come to an end
	// and is never woken if it could not begin. This way it is asked.
	if (net_get_status() != -EBUSY) // unless an earlier try is still on its way
	{
		status = net_init_async(NULL, NULL);
		if (status < 0 && status != -EBUSY)
		{
			neterror = status;
			return 0;
		}
	}

	began = gettime();
	while ((status = net_get_status()) == -EBUSY)
	{
		if (ticks_to_millisecs(gettime() - began) >= NETSTART_MS)
		{
			neterror = -ETIMEDOUT;
			return 0;
		}
		I_WiiAlive(NULL); // (no frames meanwhile, and it is not standing still)
		usleep(50000);
	}

	if (status < 0)
	{
		neterror = status;
		return 0;
	}

	ip = net_gethostip();
	snprintf(netaddress, sizeof (netaddress), "%u.%u.%u.%u",
		(unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255), (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255));

	neterror = 0;
	netup = 1;
	return 1;
}

int I_WiiNetIsUp(void)
{
	return netup;
}

int I_WiiNetError(void)
{
	return neterror;
}

const char *I_WiiNetAddress(void)
{
	return netaddress;
}

int I_WiiNetSocket(int domain, int type, int protocol)
{
	s32 s;

	(void)protocol; // the console's network takes 0 here and nothing else

	if (!netup)
	{
		errno = ENETDOWN;
		return -1;
	}

	s = net_socket(domain, type, 0);
	if (s < 0)
		return I_WiiNetFail(s);
	return s;
}

int I_WiiNetNonBlock(int s)
{
	u32 on = 1;
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}

	r = net_ioctl(s, FIONBIO, &on);
	if (r < 0)
		return I_WiiNetFail(r);
	return 0;
}

int I_WiiNetSetOpt(int s, int level, int option, const void *value, unsigned int len)
{
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}

	r = net_setsockopt(s, level, option, value, len);
	if (r < 0)
		return I_WiiNetFail(r);
	return 0;
}

// The first eight bytes of a BSD address are the console's kind already,
// but for the length that is written in them.
static int I_WiiNetToIOS(struct sockaddr_in *ios, const struct sockaddr *addr, unsigned int len)
{
	struct sockaddr_in in;

	if (!addr || len < IOSADDR_LEN)
		return 0;

	memset(&in, 0, sizeof (in));
	memcpy(&in, addr, len < sizeof (in) ? len : sizeof (in));
	if (in.sin_family != AF_INET)
		return 0;

	memset(ios, 0, sizeof (*ios));
	ios->sin_len = IOSADDR_LEN;
	ios->sin_family = AF_INET;
	ios->sin_port = in.sin_port;
	ios->sin_addr = in.sin_addr;
	return 1;
}

static void I_WiiNetFromIOS(struct sockaddr *addr, unsigned int *len, const struct sockaddr_in *ios)
{
	struct sockaddr_in in;

	if (!addr || !len)
		return;

	memset(&in, 0, sizeof (in));
	in.sin_len = sizeof (in);
	in.sin_family = AF_INET;
	in.sin_port = ios->sin_port;
	in.sin_addr = ios->sin_addr;

	if (*len > sizeof (in))
		*len = sizeof (in);
	memcpy(addr, &in, *len);
}

/**	\brief Give a socket its port

	Port 0, "any that is free", is what a joining game asks for. Whether
	the console's network knows that wish is not something to find out the
	hard way, so a port from the range meant for this is picked here.
*/
int I_WiiNetBind(int s, const struct sockaddr *addr, unsigned int len)
{
	struct sockaddr_in name;
	s32 r = -EINVAL;
	int tries;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}
	if (!I_WiiNetToIOS(&name, addr, len))
	{
		errno = EAFNOSUPPORT;
		return -1;
	}

	if (name.sin_port)
		r = net_bind(s, (struct sockaddr *)&name, IOSADDR_LEN);
	else for (tries = 0; tries < 8; tries++)
	{
		name.sin_len = IOSADDR_LEN; // net_bind writes it, keep it said
		name.sin_port = htons((u16)(49152 + ((gettime() >> 4) + tries*977) % 16384));
		r = net_bind(s, (struct sockaddr *)&name, IOSADDR_LEN);
		if (r >= 0)
			break;
	}

	if (r < 0)
		return I_WiiNetFail(r);
	return 0;
}

int I_WiiNetGetName(int s, struct sockaddr *addr, unsigned int *len)
{
	static iosaddr_t name ATTRIBUTE_ALIGN(32);
	socklen_t namelen = sizeof (name.in);
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}

	memset(&name, 0, sizeof (name));
	r = net_getsockname(s, (struct sockaddr *)&name.in, &namelen);
	if (r < 0)
		return I_WiiNetFail(r);

	I_WiiNetFromIOS(addr, len, &name.in);
	return 0;
}

int I_WiiNetClose(int s)
{
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}

	r = net_close(s);
	if (r < 0)
		return I_WiiNetFail(r);
	return 0;
}

/**	\brief Send a packet to an address

	A packet with nothing in it is not sent: libogc has no way to. The
	game sends those to see whether an address can be reached at all and
	to open the way through a router for somebody who asked the relay.
*/
int I_WiiNetSendTo(int s, const void *buf, int len, int flags, const struct sockaddr *to, unsigned int tolen)
{
	struct sockaddr_in name;
	u64 began;
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}
	if (!I_WiiNetToIOS(&name, to, tolen))
	{
		errno = EAFNOSUPPORT;
		return -1;
	}
	if (len <= 0 || !buf)
		return 0;

	began = gettime();
	r = net_sendto(s, buf, len, flags, (struct sockaddr *)&name, IOSADDR_LEN);
	I_WiiNetCounted(1, began, r);
	if (r < 0)
		return I_WiiNetFail(r);
	return r;
}

/**	\brief Take a packet that has come in, if there is one

	The socket does not wait: with nothing there this says so at once.
	Where it came from is written by the console itself, into memory
	nothing else lives next to.
*/
int I_WiiNetRecvFrom(int s, void *buf, int len, int flags, struct sockaddr *from, unsigned int *fromlen)
{
	static iosaddr_t name ATTRIBUTE_ALIGN(32);
	socklen_t namelen = IOSADDR_LEN;
	u64 began;
	s32 r;

	if (s < 0 || !netup)
	{
		errno = EBADF;
		return -1;
	}

	memset(&name, 0, sizeof (name));
	name.in.sin_len = IOSADDR_LEN;
	began = gettime();
	r = net_recvfrom(s, buf, len, flags, (struct sockaddr *)&name.in, &namelen);
	I_WiiNetCounted(0, began, r);
	if (r < 0)
	{
		// not through I_WiiNetFail: nothing waiting is no error to remember
		errno = (r > -10000) ? -r : EIO;
		return -1;
	}

	I_WiiNetFromIOS(from, fromlen, &name.in);
	return r;
}

// A net game that stands still for want of packets says nothing about where
// they are held up: between the console and the router, or past it. So the
// router is asked something itself, a few times a second on a socket of its
// own, and its answers are timed. What it is asked is a name server's
// question, nearly every home router answers those: the name of 127.0.0.1,
// which it is meant to know without asking anybody. (The router this was
// written against answers that in 1 ms and passes on most other questions,
// "who serves the root" among them: 20 ms, and no longer a matter between
// the console and the router.) A router that goes on answering while the
// game's packets stay away clears the Wi-Fi and the console.
#define PROBE_EVERY_MS 200
#define PROBE_PORT 53
#define PROBE_KEPT 32 // questions whose answer may still come
#define PROBE_READS 8 // answers taken in one go at most
#define PROBE_GUESSES 10 // questions a guessed address gets to answer one of

static int probestate = 0; // 1 asking, -1 it cannot be done
static int probeguessed = 0; // the routing table did not say who the router is
static unsigned int probeanswers = 0;
static s32 probesock = -1;
static struct sockaddr_in probeto;
static char probeaddress[16] = "";
static u16 probenext = 0;
static u64 probelastasked = 0;
static struct
{
	u16 id;
	u8 open;
	u64 asked;
} probekept[PROBE_KEPT];

static void I_WiiNetProbeBegin(void)
{
	struct in_addr local, mask, router;
	struct sockaddr_in any;
	const u8 *b;
	u32 on = 1;

	probestate = -1;

	// The way out of the console's network, from its routing table. If that
	// says nothing: the first address of the network, where routers sit.
	local.s_addr = mask.s_addr = router.s_addr = 0;
	if (if_configex(&local, &mask, &router, true, 1) < 0 || !router.s_addr)
	{
		const u32 host = net_gethostip();

		if (!host)
			return;
		router.s_addr = htonl((host & 0xffffff00) | 1);
		probeguessed = 1;
	}

	probesock = net_socket(AF_INET, SOCK_DGRAM, 0);
	if (probesock < 0)
		return;

	memset(&any, 0, sizeof (any));
	any.sin_len = sizeof (any);
	any.sin_family = AF_INET;
	any.sin_addr.s_addr = htonl(INADDR_ANY);
	if (net_ioctl(probesock, FIONBIO, &on) < 0
		|| I_WiiNetBind(probesock, (struct sockaddr *)&any, sizeof (any)) < 0)
	{
		net_close(probesock);
		probesock = -1;
		return;
	}

	memset(&probeto, 0, sizeof (probeto));
	probeto.sin_len = IOSADDR_LEN;
	probeto.sin_family = AF_INET;
	probeto.sin_port = htons(PROBE_PORT);
	probeto.sin_addr = router;

	b = (const u8 *)&router.s_addr;
	snprintf(probeaddress, sizeof (probeaddress), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
	probestate = 1;
}

void I_WiiNetProbe(void)
{
	static iosaddr_t name ATTRIBUTE_ALIGN(32);
	static u8 answer[576] ATTRIBUTE_ALIGN(32);
	u64 now;
	int i, n;

	if (!netup || probestate < 0)
		return;
	if (!probestate)
	{
		I_WiiNetProbeBegin();
		if (probestate < 0)
			return;
	}

	now = gettime();
	if (ticks_to_millisecs(now - probelastlooked) >= PROBE_AWAY_MS)
		probelastanswer = 0; // back from a level load or the voting screen
	probelastlooked = now;

	for (n = 0; n < PROBE_READS; n++)
	{
		socklen_t namelen = IOSADDR_LEN;
		unsigned int took = 0, quiet;
		u16 id;
		s32 r;

		memset(&name, 0, sizeof (name));
		name.in.sin_len = IOSADDR_LEN;
		r = net_recvfrom(probesock, answer, sizeof (answer), 0, (struct sockaddr *)&name.in, &namelen);
		if (r <= 0)
			break;
		if (r < 12 || !(answer[2] & 0x80)) // not an answer to anything
			continue;

		now = gettime();
		id = (u16)((answer[0] << 8) | answer[1]);
		if (!probekept[id % PROBE_KEPT].open || probekept[id % PROBE_KEPT].id != id)
			continue; // to a question long given up, or answered twice
		probekept[id % PROBE_KEPT].open = 0;
		probeanswers++;
		took = (unsigned int)ticks_to_microsecs(now - probekept[id % PROBE_KEPT].asked);
		quiet = probelastanswer ? (unsigned int)ticks_to_millisecs(now - probelastanswer) : 0;
		probelastanswer = now;

		for (i = 0; i < NETCOUNTS; i++)
		{
			wiinetcount_t *c = &netcount[i];

			c->answered++;
			c->answertime += took;
			if (took > c->answerworst)
				c->answerworst = took;
			if (quiet > c->silence)
				c->silence = quiet;
		}
	}

	now = gettime();
	if (!probelastasked || ticks_to_millisecs(now - probelastasked) >= PROBE_EVERY_MS)
	{
		// header: number, "look further if you have to", one question;
		// the question: 1.0.0.127.in-addr.arpa, the name of it, internet
		u8 packet[40] = {0, 0, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
			1, '1', 1, '0', 1, '0', 3, '1', '2', '7',
			7, 'i', 'n', '-', 'a', 'd', 'd', 'r', 4, 'a', 'r', 'p', 'a', 0,
			0, 12, 0, 1};
		const u16 id = probenext++;

		// a guessed router that has said nothing: the other place they sit at
		if (probeguessed == 1 && id >= PROBE_GUESSES && !probeanswers)
		{
			u8 *b = (u8 *)&probeto.sin_addr.s_addr;

			b[3] = 254;
			snprintf(probeaddress, sizeof (probeaddress), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
			probeguessed = 2;
		}

		packet[0] = (u8)(id >> 8);
		packet[1] = (u8)id;
		probekept[id % PROBE_KEPT].id = id;
		probekept[id % PROBE_KEPT].open = 1;
		probekept[id % PROBE_KEPT].asked = now;
		probelastasked = now;

		if (net_sendto(probesock, packet, sizeof (packet), 0, (struct sockaddr *)&probeto, IOSADDR_LEN) >= 0)
			for (i = 0; i < NETCOUNTS; i++)
				netcount[i].asked++;
	}
}

const char *I_WiiNetProbeAddress(void)
{
	return (probestate > 0) ? probeaddress : "";
}

// Four numbers with dots between them and nothing else. libogc's own
// reading takes a leading zero for octal and lets the first three be
// anything. Also used by sdl/i_wiihttp.c.
int I_WiiNetNumbers(const char *text, struct in_addr *addr);
int I_WiiNetNumbers(const char *text, struct in_addr *addr)
{
	u32 value = 0;
	int part;

	for (part = 0; part < 4; part++)
	{
		u32 n = 0;
		int digits = 0;

		while (*text >= '0' && *text <= '9')
		{
			n = n*10 + (u32)(*text++ - '0');
			if (++digits > 3)
				return 0;
		}
		if (!digits || n > 255)
			return 0;
		value = (value << 8) | n;

		if (part < 3 && *text++ != '.')
			return 0;
	}
	if (*text)
		return 0;

	addr->s_addr = htonl(value);
	return 1;
}

/**	\brief What netdb.h promises and libogc does not have

	One IPv4 address for a name or for numbers, with the port. A name is
	asked of the name server and the game stands still until it answers.
*/
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
	const int flags = hints ? hints->ai_flags : 0;
	struct addrinfo *ai;
	struct sockaddr_in *sin;
	struct in_addr addr;
	long port = 0;

	if (!res)
		return EAI_FAIL;
	*res = NULL;

	if (!node && !service)
		return EAI_NONAME;
	if (hints && hints->ai_family != AF_INET && hints->ai_family != AF_UNSPEC)
		return EAI_FAMILY;

	if (service && service[0])
	{
		char *end;

		port = strtol(service, &end, 10);
		if (*end || port < 0 || port > 65535)
			return EAI_SERVICE;
	}

	if (!node || !node[0])
		addr.s_addr = htonl((flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK);
	else if (I_WiiNetNumbers(node, &addr))
		;
	else if (flags & AI_NUMERICHOST)
		return EAI_NONAME;
	else
	{
		struct hostent *host;

		if (!netup)
			return EAI_FAIL;

		host = net_gethostbyname(node);
		if (!host || !host->h_addr_list || !host->h_addr_list[0])
			return EAI_NONAME;
		memcpy(&addr, host->h_addr_list[0], sizeof (addr));
	}

	ai = calloc(1, sizeof (*ai) + sizeof (*sin));
	if (!ai)
		return EAI_MEMORY;

	sin = (struct sockaddr_in *)(ai + 1);
	sin->sin_len = sizeof (*sin);
	sin->sin_family = AF_INET;
	sin->sin_port = htons((u16)port);
	sin->sin_addr = addr;

	ai->ai_flags = flags;
	ai->ai_family = AF_INET;
	ai->ai_socktype = hints ? hints->ai_socktype : SOCK_DGRAM;
	ai->ai_protocol = hints ? hints->ai_protocol : 0;
	ai->ai_addrlen = sizeof (*sin);
	ai->ai_addr = (struct sockaddr *)sin;

	*res = ai;
	return 0;
}

void freeaddrinfo(struct addrinfo *ai)
{
	while (ai)
	{
		struct addrinfo *next = ai->ai_next;

		free(ai);
		ai = next;
	}
}

#endif // _WII
