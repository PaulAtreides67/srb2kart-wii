// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief One HTTPS GET, for asking the master server on the Wii, and
///        the downloads of a server's addons
///
///        The master server only talks HTTPS and there is no curl and no
///        TLS library among the console's packages, so this brings BearSSL
///        (libs/bearssl) and speaks just enough HTTP/1.0 on top of it: one
///        request, one answer, the connection closed after it.
///
///        A download (I_WiiHttpBegin and the rest, at the end) is the same
///        thing done a slice at a time, so the game can draw its progress
///        between slices: plain HTTP as well as HTTPS, redirects followed,
///        the body handed on as it comes.
///
///        The same file builds on a PC with BSD sockets. That is only there
///        so the TLS and HTTP parts can be tested without a console; the
///        game does not use it. Like i_wii.c this is kept clear of the
///        game's headers.
///
///        Everything big lives in static memory (about 40 KB) and not on
///        the stack, so I_WiiHttpsGet is not reentrant.

#if defined(_WII) || defined(GEKKO)
#define HTTP_WII
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>

#ifdef HTTP_WII
#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#endif

#include <bearssl.h>

#include "i_wiihttp.h"

#define HTTPS_PORT 443

// what the socket functions answer when it is not a number of bytes
#define SOCK_CLOSED 0
#define SOCK_ERROR (-1)
#define SOCK_TIMEOUT (-2)

static int sockerror; // what the system said when SOCK_ERROR came back, negative the way libogc has it

static char *errtext;
static size_t errtextsize;

static void Http_Fail(const char *format, ...) __attribute__ ((format (printf, 1, 2)));

static void Http_Fail(const char *format, ...)
{
	va_list args;

	if (!errtext || !errtextsize)
		return;

	va_start(args, format);
	vsnprintf(errtext, errtextsize, format, args);
	va_end(args);
}

//
// Random numbers
//
// BearSSL needs a seed for its generator and the console has nothing to give
// one: no /dev/urandom, no hardware source. What there is gets hashed
// together: the time base (a counter running at 60.75 MHz) read before and
// after everything that waits for the network, the real time clock, an
// address off the stack and what the last call left behind.
//
// This is weak. Somebody who knows when the console was switched on and
// sees its packets has not much left to guess. It will do for reading a
// public list of servers; it must not be used for anything that is secret.
//

static br_sha256_context seedhash;
static unsigned char seedcarry[br_sha256_SIZE];
static unsigned seedcalls;

static void Seed_Add(const void *data, size_t len)
{
	br_sha256_update(&seedhash, data, len);
}

static void Seed_Clock(void); // the finest clock there is
static void Seed_System(void); // whatever else the system has

static void Seed_Start(void)
{
	const time_t now = time(NULL);
	const void *here = &now;

	br_sha256_init(&seedhash);
	Seed_Add(seedcarry, sizeof (seedcarry));
	Seed_Add(&seedcalls, sizeof (seedcalls));
	seedcalls++;
	Seed_Add(&now, sizeof (now));
	Seed_Add(&here, sizeof (here));
	Seed_System();
}

// Gives the engine what has been gathered up to now. Giving again later
// adds to what it has, it takes nothing away.
static void Seed_Give(br_ssl_engine_context *eng)
{
	unsigned char seed[br_sha256_SIZE];

	Seed_Clock();
	br_sha256_out(&seedhash, seed);
	br_ssl_engine_inject_entropy(eng, seed, sizeof (seed));

	// kept for the next call, and not the same as what was given out
	Seed_Add("carry", 5);
	br_sha256_out(&seedhash, seedcarry);
}

//
// The socket: five functions, once for the console and once for a PC
//
//   Sock_Now    milliseconds on a clock that only goes forward
//   Sock_Open   find the host and connect, 0 or -1 with the reason written
//   Sock_Send   send some of it: bytes sent, SOCK_ERROR or SOCK_TIMEOUT
//   Sock_Recv   wait for some: bytes read, SOCK_CLOSED, SOCK_ERROR or SOCK_TIMEOUT
//   Sock_Close
//

#ifdef HTTP_WII

// How much is asked of the console at once. libogc copies everything through
// its own 64 KB of memory and clears that first, every time.
#define RECV_MOST 8192

// between two looks at a socket that had nothing
#define POLL_USEC 2000

void I_WiiAlive(const char *stage); // sdl/i_wii.c: no frames while this waits, and it is not standing still
int I_WiiNetNumbers(const char *text, struct in_addr *addr); // sdl/i_wiinet.c: 1 for four numbers with dots

static s32 sock = -1;
static u64 clockbase;

static void Seed_Clock(void)
{
	const u64 ticks = gettime();

	Seed_Add(&ticks, sizeof (ticks));
}

static void Seed_System(void)
{
	const u64 rtc = SYS_Time();

	Seed_Add(&rtc, sizeof (rtc));
	Seed_Clock();
}

static uint64_t Sock_Now(void)
{
	// counted from the first call: ticks since the year 2000 are too many
	// to turn into milliseconds without care
	if (!clockbase)
		clockbase = gettime();
	return ticks_to_millisecs(gettime() - clockbase);
}

/**	\brief Find the host and connect to it

	Both steps wait inside the console's network and cannot be cut short:
	the time limit is only looked at between them. The socket is told not
	to wait any more once it is connected.
*/
static int Sock_Open(const char *host, unsigned port, uint64_t deadline)
{
	struct sockaddr_in name;
	struct in_addr addr;
	u32 on = 1;
	s32 r;

	// Numbers are read here and not asked of the console: it answered
	// http://216.128.155.193/ but not http://46.101.77.209:5029/ (2026-10-16)
	if (!I_WiiNetNumbers(host, &addr))
	{
		struct hostent *found;

		Seed_Clock();
		I_WiiAlive(NULL);
		errno = 0;
		found = net_gethostbyname(host);
		Seed_Clock();
		I_WiiAlive(NULL);

		if (!found || !found->h_addr_list || !found->h_addr_list[0])
		{
			Http_Fail("could not resolve host %s (%d)", host, errno);
			return -1;
		}
		memcpy(&addr, found->h_addr_list[0], sizeof (addr));
	}
	if (Sock_Now() >= deadline)
	{
		Http_Fail("timed out");
		return -1;
	}

	// an address the way the console's network takes it: eight bytes, see i_wiinet.c
	memset(&name, 0, sizeof (name));
	name.sin_len = 8;
	name.sin_family = AF_INET;
	name.sin_port = htons((u16)port);
	name.sin_addr = addr;
	Seed_Add(&name.sin_addr, sizeof (name.sin_addr));

	sock = net_socket(AF_INET, SOCK_STREAM, 0); // 0 and nothing else
	if (sock < 0)
	{
		Http_Fail("socket failed (%d)", (int)sock);
		sock = -1;
		return -1;
	}

	r = net_connect(sock, (struct sockaddr *)&name, 8);
	Seed_Clock();
	I_WiiAlive(NULL);
	if (r < 0)
	{
		Http_Fail("connect failed (%d)", (int)r);
		return -1;
	}
	if (Sock_Now() >= deadline)
	{
		Http_Fail("timed out");
		return -1;
	}

	// No select or poll on the console. The socket does not wait from here
	// on and is asked again and again instead.
	r = net_ioctl(sock, FIONBIO, &on);
	if (r < 0)
	{
		Http_Fail("socket setup failed (%d)", (int)r);
		return -1;
	}
	return 0;
}

// Only ever a few hundred bytes go out at a time, a hello, a key, a request:
// far less than a socket holds. It has to stay that way. When libogc's
// net_send has got rid of a part and cannot place the rest, it answers
// -EAGAIN for the lot and the part would be sent twice.
// "Nothing yet, ask again." libogc turns the console's own error numbers
// into the usual ones; the console's number for this one is 6, taken as
// well should some version hand it on as it came.
#define SOCK_AGAIN(r) ((r) == -EAGAIN || (r) == -EWOULDBLOCK || (r) == -6)

static int Sock_Send(const unsigned char *buf, size_t len, uint64_t deadline)
{
	for (;;)
	{
		const s32 r = net_send(sock, buf, (s32)len, 0);

		if (r > 0)
			return r;
		if (r < 0 && !SOCK_AGAIN(r))
		{
			sockerror = r;
			return SOCK_ERROR;
		}
		if (Sock_Now() >= deadline)
			return SOCK_TIMEOUT;
		usleep(POLL_USEC);
	}
}

static int Sock_Recv(unsigned char *buf, size_t len, uint64_t deadline)
{
	if (len > RECV_MOST)
		len = RECV_MOST;

	for (;;)
	{
		const s32 r = net_recv(sock, buf, (s32)len, 0);

		if (r > 0)
			return r;
		if (r == 0)
			return SOCK_CLOSED;
		if (!SOCK_AGAIN(r))
		{
			sockerror = r;
			return SOCK_ERROR;
		}
		if (Sock_Now() >= deadline)
			return SOCK_TIMEOUT;
		usleep(POLL_USEC);
	}
}

static void Sock_Close(void)
{
	if (sock >= 0)
		net_close(sock);
	sock = -1;
}

#else // a PC, for testing

static int sock = -1;

static void Seed_Clock(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	Seed_Add(&ts.tv_sec, sizeof (ts.tv_sec));
	Seed_Add(&ts.tv_nsec, sizeof (ts.tv_nsec));
}

// Here the system has the real thing. Without it only the clock is left,
// which is as weak as on the console.
static void Seed_System(void)
{
	unsigned char pool[32];
	FILE *f = fopen("/dev/urandom", "rb");

	if (f)
	{
		if (fread(pool, 1, sizeof (pool), f) == sizeof (pool))
			Seed_Add(pool, sizeof (pool));
		fclose(f);
	}
	Seed_Clock();
}

static uint64_t Sock_Now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec*1000 + (uint64_t)(ts.tv_nsec/1000000);
}

// 1 once the socket can be read or written, 0 when time is up
static int Sock_Wait(short events, uint64_t deadline)
{
	for (;;)
	{
		const uint64_t now = Sock_Now();
		struct pollfd wanted;
		int r;

		if (now >= deadline)
			return 0;

		wanted.fd = sock;
		wanted.events = events;
		wanted.revents = 0;
		r = poll(&wanted, 1, (deadline - now > 1000) ? 1000 : (int)(deadline - now));
		if (r > 0 || (r < 0 && errno != EINTR))
			return 1; // on an error the next send or recv says which
	}
}

static int Sock_Open(const char *host, unsigned port, uint64_t deadline)
{
	struct addrinfo hints, *found = NULL;
	char service[8];
	int r, problem = 0;
	socklen_t len = sizeof (problem);

	memset(&hints, 0, sizeof (hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(service, sizeof (service), "%u", port);

	if (getaddrinfo(host, service, &hints, &found) != 0 || !found)
	{
		Http_Fail("could not resolve host");
		return -1;
	}

	sock = socket(found->ai_family, found->ai_socktype, found->ai_protocol);
	if (sock < 0)
	{
		Http_Fail("socket failed (%d)", -errno);
		freeaddrinfo(found);
		return -1;
	}

	fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);

	r = connect(sock, found->ai_addr, found->ai_addrlen);
	if (r < 0)
		problem = errno;
	freeaddrinfo(found);

	if (r < 0 && problem == EINPROGRESS)
	{
		if (!Sock_Wait(POLLOUT, deadline))
		{
			Http_Fail("timed out");
			return -1;
		}
		if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &problem, &len) < 0)
			problem = errno;
	}
	if (problem)
	{
		Http_Fail("connect failed (%d)", -problem);
		return -1;
	}
	return 0;
}

static int Sock_Send(const unsigned char *buf, size_t len, uint64_t deadline)
{
	for (;;)
	{
		const ssize_t r = send(sock, buf, len, MSG_NOSIGNAL);

		if (r > 0)
			return (int)r;
		if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
		{
			sockerror = -errno;
			return SOCK_ERROR;
		}
		if (!Sock_Wait(POLLOUT, deadline))
			return SOCK_TIMEOUT;
	}
}

static int Sock_Recv(unsigned char *buf, size_t len, uint64_t deadline)
{
	for (;;)
	{
		const ssize_t r = recv(sock, buf, len, 0);

		if (r > 0)
			return (int)r;
		if (r == 0)
			return SOCK_CLOSED;
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
		{
			sockerror = -errno;
			return SOCK_ERROR;
		}
		if (!Sock_Wait(POLLIN, deadline))
			return SOCK_TIMEOUT;
	}
}

static void Sock_Close(void)
{
	if (sock >= 0)
		close(sock);
	sock = -1;
}

#endif

//
// Who is believed
//
// The roots of Let's Encrypt, which signs for ms.kartkrew.org: ISRG Root X1
// (RSA), ISRG Root X2 (ECDSA) and Root YR (RSA, the one the chain of 2026
// ends in; it is signed by X1 as well, should it have to be dropped again).
//
// Not written by hand. This is what BearSSL's own tool says for the
// certificates from https://letsencrypt.org/certificates/ :
//   brssl ta isrgrootx1.pem isrg-root-x2.pem root-yr.pem
// The tool casts the const away because BearSSL's structure has no const.
//

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"

static const unsigned char TA0_DN[] = {
	0x30, 0x4F, 0x31, 0x0B, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13,
	0x02, 0x55, 0x53, 0x31, 0x29, 0x30, 0x27, 0x06, 0x03, 0x55, 0x04, 0x0A,
	0x13, 0x20, 0x49, 0x6E, 0x74, 0x65, 0x72, 0x6E, 0x65, 0x74, 0x20, 0x53,
	0x65, 0x63, 0x75, 0x72, 0x69, 0x74, 0x79, 0x20, 0x52, 0x65, 0x73, 0x65,
	0x61, 0x72, 0x63, 0x68, 0x20, 0x47, 0x72, 0x6F, 0x75, 0x70, 0x31, 0x15,
	0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x03, 0x13, 0x0C, 0x49, 0x53, 0x52,
	0x47, 0x20, 0x52, 0x6F, 0x6F, 0x74, 0x20, 0x58, 0x31
};

static const unsigned char TA0_RSA_N[] = {
	0xAD, 0xE8, 0x24, 0x73, 0xF4, 0x14, 0x37, 0xF3, 0x9B, 0x9E, 0x2B, 0x57,
	0x28, 0x1C, 0x87, 0xBE, 0xDC, 0xB7, 0xDF, 0x38, 0x90, 0x8C, 0x6E, 0x3C,
	0xE6, 0x57, 0xA0, 0x78, 0xF7, 0x75, 0xC2, 0xA2, 0xFE, 0xF5, 0x6A, 0x6E,
	0xF6, 0x00, 0x4F, 0x28, 0xDB, 0xDE, 0x68, 0x86, 0x6C, 0x44, 0x93, 0xB6,
	0xB1, 0x63, 0xFD, 0x14, 0x12, 0x6B, 0xBF, 0x1F, 0xD2, 0xEA, 0x31, 0x9B,
	0x21, 0x7E, 0xD1, 0x33, 0x3C, 0xBA, 0x48, 0xF5, 0xDD, 0x79, 0xDF, 0xB3,
	0xB8, 0xFF, 0x12, 0xF1, 0x21, 0x9A, 0x4B, 0xC1, 0x8A, 0x86, 0x71, 0x69,
	0x4A, 0x66, 0x66, 0x6C, 0x8F, 0x7E, 0x3C, 0x70, 0xBF, 0xAD, 0x29, 0x22,
	0x06, 0xF3, 0xE4, 0xC0, 0xE6, 0x80, 0xAE, 0xE2, 0x4B, 0x8F, 0xB7, 0x99,
	0x7E, 0x94, 0x03, 0x9F, 0xD3, 0x47, 0x97, 0x7C, 0x99, 0x48, 0x23, 0x53,
	0xE8, 0x38, 0xAE, 0x4F, 0x0A, 0x6F, 0x83, 0x2E, 0xD1, 0x49, 0x57, 0x8C,
	0x80, 0x74, 0xB6, 0xDA, 0x2F, 0xD0, 0x38, 0x8D, 0x7B, 0x03, 0x70, 0x21,
	0x1B, 0x75, 0xF2, 0x30, 0x3C, 0xFA, 0x8F, 0xAE, 0xDD, 0xDA, 0x63, 0xAB,
	0xEB, 0x16, 0x4F, 0xC2, 0x8E, 0x11, 0x4B, 0x7E, 0xCF, 0x0B, 0xE8, 0xFF,
	0xB5, 0x77, 0x2E, 0xF4, 0xB2, 0x7B, 0x4A, 0xE0, 0x4C, 0x12, 0x25, 0x0C,
	0x70, 0x8D, 0x03, 0x29, 0xA0, 0xE1, 0x53, 0x24, 0xEC, 0x13, 0xD9, 0xEE,
	0x19, 0xBF, 0x10, 0xB3, 0x4A, 0x8C, 0x3F, 0x89, 0xA3, 0x61, 0x51, 0xDE,
	0xAC, 0x87, 0x07, 0x94, 0xF4, 0x63, 0x71, 0xEC, 0x2E, 0xE2, 0x6F, 0x5B,
	0x98, 0x81, 0xE1, 0x89, 0x5C, 0x34, 0x79, 0x6C, 0x76, 0xEF, 0x3B, 0x90,
	0x62, 0x79, 0xE6, 0xDB, 0xA4, 0x9A, 0x2F, 0x26, 0xC5, 0xD0, 0x10, 0xE1,
	0x0E, 0xDE, 0xD9, 0x10, 0x8E, 0x16, 0xFB, 0xB7, 0xF7, 0xA8, 0xF7, 0xC7,
	0xE5, 0x02, 0x07, 0x98, 0x8F, 0x36, 0x08, 0x95, 0xE7, 0xE2, 0x37, 0x96,
	0x0D, 0x36, 0x75, 0x9E, 0xFB, 0x0E, 0x72, 0xB1, 0x1D, 0x9B, 0xBC, 0x03,
	0xF9, 0x49, 0x05, 0xD8, 0x81, 0xDD, 0x05, 0xB4, 0x2A, 0xD6, 0x41, 0xE9,
	0xAC, 0x01, 0x76, 0x95, 0x0A, 0x0F, 0xD8, 0xDF, 0xD5, 0xBD, 0x12, 0x1F,
	0x35, 0x2F, 0x28, 0x17, 0x6C, 0xD2, 0x98, 0xC1, 0xA8, 0x09, 0x64, 0x77,
	0x6E, 0x47, 0x37, 0xBA, 0xCE, 0xAC, 0x59, 0x5E, 0x68, 0x9D, 0x7F, 0x72,
	0xD6, 0x89, 0xC5, 0x06, 0x41, 0x29, 0x3E, 0x59, 0x3E, 0xDD, 0x26, 0xF5,
	0x24, 0xC9, 0x11, 0xA7, 0x5A, 0xA3, 0x4C, 0x40, 0x1F, 0x46, 0xA1, 0x99,
	0xB5, 0xA7, 0x3A, 0x51, 0x6E, 0x86, 0x3B, 0x9E, 0x7D, 0x72, 0xA7, 0x12,
	0x05, 0x78, 0x59, 0xED, 0x3E, 0x51, 0x78, 0x15, 0x0B, 0x03, 0x8F, 0x8D,
	0xD0, 0x2F, 0x05, 0xB2, 0x3E, 0x7B, 0x4A, 0x1C, 0x4B, 0x73, 0x05, 0x12,
	0xFC, 0xC6, 0xEA, 0xE0, 0x50, 0x13, 0x7C, 0x43, 0x93, 0x74, 0xB3, 0xCA,
	0x74, 0xE7, 0x8E, 0x1F, 0x01, 0x08, 0xD0, 0x30, 0xD4, 0x5B, 0x71, 0x36,
	0xB4, 0x07, 0xBA, 0xC1, 0x30, 0x30, 0x5C, 0x48, 0xB7, 0x82, 0x3B, 0x98,
	0xA6, 0x7D, 0x60, 0x8A, 0xA2, 0xA3, 0x29, 0x82, 0xCC, 0xBA, 0xBD, 0x83,
	0x04, 0x1B, 0xA2, 0x83, 0x03, 0x41, 0xA1, 0xD6, 0x05, 0xF1, 0x1B, 0xC2,
	0xB6, 0xF0, 0xA8, 0x7C, 0x86, 0x3B, 0x46, 0xA8, 0x48, 0x2A, 0x88, 0xDC,
	0x76, 0x9A, 0x76, 0xBF, 0x1F, 0x6A, 0xA5, 0x3D, 0x19, 0x8F, 0xEB, 0x38,
	0xF3, 0x64, 0xDE, 0xC8, 0x2B, 0x0D, 0x0A, 0x28, 0xFF, 0xF7, 0xDB, 0xE2,
	0x15, 0x42, 0xD4, 0x22, 0xD0, 0x27, 0x5D, 0xE1, 0x79, 0xFE, 0x18, 0xE7,
	0x70, 0x88, 0xAD, 0x4E, 0xE6, 0xD9, 0x8B, 0x3A, 0xC6, 0xDD, 0x27, 0x51,
	0x6E, 0xFF, 0xBC, 0x64, 0xF5, 0x33, 0x43, 0x4F
};

static const unsigned char TA0_RSA_E[] = {
	0x01, 0x00, 0x01
};

static const unsigned char TA1_DN[] = {
	0x30, 0x4F, 0x31, 0x0B, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13,
	0x02, 0x55, 0x53, 0x31, 0x29, 0x30, 0x27, 0x06, 0x03, 0x55, 0x04, 0x0A,
	0x13, 0x20, 0x49, 0x6E, 0x74, 0x65, 0x72, 0x6E, 0x65, 0x74, 0x20, 0x53,
	0x65, 0x63, 0x75, 0x72, 0x69, 0x74, 0x79, 0x20, 0x52, 0x65, 0x73, 0x65,
	0x61, 0x72, 0x63, 0x68, 0x20, 0x47, 0x72, 0x6F, 0x75, 0x70, 0x31, 0x15,
	0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x03, 0x13, 0x0C, 0x49, 0x53, 0x52,
	0x47, 0x20, 0x52, 0x6F, 0x6F, 0x74, 0x20, 0x58, 0x32
};

static const unsigned char TA1_EC_Q[] = {
	0x04, 0xCD, 0x9B, 0xD5, 0x9F, 0x80, 0x83, 0x0A, 0xEC, 0x09, 0x4A, 0xF3,
	0x16, 0x4A, 0x3E, 0x5C, 0xCF, 0x77, 0xAC, 0xDE, 0x67, 0x05, 0x0D, 0x1D,
	0x07, 0xB6, 0xDC, 0x16, 0xFB, 0x5A, 0x8B, 0x14, 0xDB, 0xE2, 0x71, 0x60,
	0xC4, 0xBA, 0x45, 0x95, 0x11, 0x89, 0x8E, 0xEA, 0x06, 0xDF, 0xF7, 0x2A,
	0x16, 0x1C, 0xA4, 0xB9, 0xC5, 0xC5, 0x32, 0xE0, 0x03, 0xE0, 0x1E, 0x82,
	0x18, 0x38, 0x8B, 0xD7, 0x45, 0xD8, 0x0A, 0x6A, 0x6E, 0xE6, 0x00, 0x77,
	0xFB, 0x02, 0x51, 0x7D, 0x22, 0xD8, 0x0A, 0x6E, 0x9A, 0x5B, 0x77, 0xDF,
	0xF0, 0xFA, 0x41, 0xEC, 0x39, 0xDC, 0x75, 0xCA, 0x68, 0x07, 0x0C, 0x1F,
	0xEA
};

static const unsigned char TA2_DN[] = {
	0x30, 0x2E, 0x31, 0x0B, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13,
	0x02, 0x55, 0x53, 0x31, 0x0D, 0x30, 0x0B, 0x06, 0x03, 0x55, 0x04, 0x0A,
	0x13, 0x04, 0x49, 0x53, 0x52, 0x47, 0x31, 0x10, 0x30, 0x0E, 0x06, 0x03,
	0x55, 0x04, 0x03, 0x13, 0x07, 0x52, 0x6F, 0x6F, 0x74, 0x20, 0x59, 0x52
};

static const unsigned char TA2_RSA_N[] = {
	0xDB, 0xC6, 0x26, 0x73, 0x7B, 0xF0, 0x24, 0xC9, 0x75, 0x62, 0xF7, 0xF9,
	0xE1, 0x9F, 0xB0, 0xB3, 0x79, 0x4E, 0xB3, 0x41, 0x26, 0xCF, 0x95, 0x1F,
	0xD8, 0x51, 0x5E, 0xA4, 0x5B, 0xC3, 0x1B, 0xBD, 0xB0, 0x63, 0x62, 0x07,
	0x40, 0x43, 0xD5, 0xF7, 0x0E, 0xC5, 0xB4, 0x94, 0x40, 0x22, 0x48, 0x33,
	0x5C, 0x44, 0xD7, 0x70, 0xDB, 0xFB, 0x90, 0xB0, 0xD7, 0x0D, 0x2C, 0xD0,
	0x40, 0x58, 0xB2, 0xFB, 0x88, 0x3F, 0xFE, 0xA3, 0xA0, 0x5D, 0x30, 0xF1,
	0xCB, 0x88, 0x99, 0xB8, 0x11, 0xD4, 0xE1, 0xA0, 0x61, 0xB4, 0x90, 0xE0,
	0xEA, 0x73, 0x23, 0xE0, 0xC6, 0xF1, 0x21, 0xAE, 0x4E, 0x57, 0x04, 0xF3,
	0xBD, 0xCE, 0x09, 0x2F, 0xA4, 0x87, 0x7B, 0x2B, 0x96, 0x8E, 0xAF, 0x97,
	0x8D, 0xCC, 0xE4, 0xE2, 0x60, 0xE0, 0x07, 0xA8, 0xD6, 0xC7, 0xC7, 0xA7,
	0xA9, 0x13, 0x24, 0x3A, 0x08, 0x88, 0x50, 0x4D, 0x24, 0x06, 0x3E, 0x38,
	0xA7, 0xD7, 0xFC, 0x55, 0x2F, 0x60, 0xAB, 0xA1, 0x8D, 0x3F, 0xA7, 0xA3,
	0x8F, 0x65, 0x9A, 0xA9, 0xAE, 0xA5, 0x20, 0x48, 0xE4, 0xF9, 0x01, 0x42,
	0x2A, 0xAB, 0x10, 0x6B, 0x56, 0x53, 0x9B, 0xB1, 0x53, 0xF7, 0x10, 0x58,
	0x71, 0xAE, 0xF2, 0x34, 0xA3, 0x14, 0x1C, 0xE7, 0x66, 0xAB, 0xDB, 0x34,
	0xF2, 0xCC, 0x5C, 0xC2, 0xC5, 0xC4, 0x26, 0xF7, 0x59, 0x37, 0xEB, 0x24,
	0x15, 0xD7, 0x8E, 0xAB, 0xD6, 0x1B, 0xEB, 0xF8, 0x6E, 0x3C, 0xF1, 0x8E,
	0x37, 0x80, 0xB4, 0xE9, 0x54, 0xEE, 0xA6, 0xAB, 0x44, 0x3B, 0xCD, 0x3B,
	0x20, 0x2E, 0x41, 0x82, 0xE5, 0x9F, 0xDD, 0x38, 0x33, 0xE7, 0xDA, 0x2B,
	0x1F, 0x21, 0x9C, 0xB0, 0xA9, 0x27, 0x5E, 0x59, 0xA9, 0xA1, 0x20, 0x70,
	0xD9, 0x58, 0xFB, 0xD3, 0x0C, 0x59, 0xC0, 0xB9, 0xCA, 0xF2, 0xF6, 0x03,
	0x68, 0xF7, 0x97, 0xDF, 0xB6, 0x6E, 0xE8, 0x20, 0x65, 0x7F, 0x9D, 0x38,
	0x4F, 0x75, 0xCD, 0x89, 0x88, 0x75, 0xAC, 0x13, 0xBD, 0x26, 0x6E, 0x56,
	0xF9, 0x5B, 0x46, 0xB0, 0x25, 0x2F, 0x12, 0x01, 0xEA, 0x9C, 0x0C, 0x06,
	0x39, 0xDE, 0x5C, 0x28, 0xD8, 0x43, 0xCF, 0xB7, 0x04, 0x20, 0xA3, 0xB2,
	0xC6, 0xD2, 0x36, 0x96, 0x54, 0xDE, 0x14, 0xDC, 0x04, 0x37, 0x61, 0x7C,
	0x09, 0x44, 0x0E, 0x56, 0x2B, 0xEA, 0x91, 0x1A, 0xB6, 0x73, 0x1D, 0x98,
	0x34, 0xF9, 0x06, 0xA9, 0xCA, 0x0B, 0xDD, 0x9B, 0x77, 0x41, 0x21, 0x33,
	0x57, 0xDB, 0x2C, 0x78, 0xA8, 0x2D, 0xC7, 0x0B, 0x0A, 0xE8, 0x9E, 0xBD,
	0x3F, 0x19, 0x90, 0xF8, 0x59, 0xAE, 0xAE, 0xCC, 0x8A, 0x2E, 0xE0, 0x35,
	0x70, 0x1C, 0x50, 0x40, 0x11, 0xF3, 0xE9, 0x73, 0x61, 0xA9, 0x7E, 0xF7,
	0x34, 0xE0, 0xEC, 0x2E, 0x43, 0x00, 0xBC, 0x95, 0x39, 0xE1, 0xBF, 0x0A,
	0xA7, 0xD1, 0x00, 0xC9, 0xF5, 0x29, 0x21, 0xC2, 0x47, 0x43, 0x52, 0x03,
	0xA3, 0xFC, 0xB6, 0x7F, 0xE6, 0x19, 0x19, 0x67, 0x09, 0xCB, 0x79, 0xAE,
	0xD5, 0x42, 0x2E, 0x75, 0x72, 0x49, 0x5A, 0x54, 0xE8, 0x7D, 0x6A, 0x1A,
	0x0D, 0xC3, 0x81, 0x33, 0xAE, 0xB2, 0x47, 0xFC, 0x79, 0xA8, 0x53, 0x32,
	0x26, 0x1B, 0x23, 0x97, 0xB3, 0x3C, 0x99, 0x8E, 0xE5, 0xEA, 0xED, 0x6A,
	0x5B, 0x24, 0x43, 0x5B, 0xAD, 0xA7, 0xBE, 0x3E, 0x78, 0x3C, 0xBD, 0xD8,
	0xF2, 0x38, 0x7E, 0xD1, 0xCA, 0x4D, 0xBA, 0xBD, 0x21, 0x68, 0x47, 0xE1,
	0x86, 0x4A, 0x87, 0x75, 0xA7, 0x24, 0x42, 0x2D, 0xFA, 0x84, 0x2F, 0x95,
	0x86, 0x5B, 0x63, 0xCB, 0x69, 0x12, 0xBA, 0x0A, 0xAC, 0x50, 0x7A, 0x3C,
	0x51, 0xB3, 0xAC, 0x92, 0x03, 0x47, 0x2B, 0x6C, 0xE0, 0x7A, 0xAF, 0xB8,
	0x7E, 0x76, 0x44, 0x58, 0xF6, 0xCE, 0xFF, 0xC1
};

static const unsigned char TA2_RSA_E[] = {
	0x01, 0x00, 0x01
};

static const br_x509_trust_anchor TAs[3] = {
	{
		{ (unsigned char *)TA0_DN, sizeof TA0_DN },
		BR_X509_TA_CA,
		{
			BR_KEYTYPE_RSA,
			{ .rsa = {
				(unsigned char *)TA0_RSA_N, sizeof TA0_RSA_N,
				(unsigned char *)TA0_RSA_E, sizeof TA0_RSA_E,
			} }
		}
	},
	{
		{ (unsigned char *)TA1_DN, sizeof TA1_DN },
		BR_X509_TA_CA,
		{
			BR_KEYTYPE_EC,
			{ .ec = {
				BR_EC_secp384r1,
				(unsigned char *)TA1_EC_Q, sizeof TA1_EC_Q,
			} }
		}
	},
	{
		{ (unsigned char *)TA2_DN, sizeof TA2_DN },
		BR_X509_TA_CA,
		{
			BR_KEYTYPE_RSA,
			{ .rsa = {
				(unsigned char *)TA2_RSA_N, sizeof TA2_RSA_N,
				(unsigned char *)TA2_RSA_E, sizeof TA2_RSA_E,
			} }
		}
	}
};

#define TAs_NUM   3

#pragma GCC diagnostic pop

//
// The date
//
// BearSSL is built without a clock of its own and asks Time_Check about
// every certificate instead.
//
// The console's clock is local time with no word on the zone, and it is set
// by hand: a day either way is let through. A console with a flat clock
// battery says it is the year 2000. Then, and with any clock that is behind
// the day this file was compiled, the date is not known and the only thing
// left to turn down is a certificate that had run out before the build.
// Signatures, the chain and the name are checked all the same.
//

#define CLOCK_FLOOR 1704067200LL // 2024-01-01, nothing earlier is believed
#define EPOCH_DAYS 719528 // 1970-01-01 in BearSSL's count, days since the year 0

static uint32_t nowdays, nowsecs;
static uint32_t builddays;
static int clockdead;

// days since January 1st of the year 0 (days_from_civil, by Howard Hinnant)
static uint32_t Days_FromDate(int year, int month, int day)
{
	uint32_t y, era, yoe, doy, doe;

	y = (uint32_t)(month <= 2 ? year - 1 : year);
	era = y/400;
	yoe = y - era*400;
	doy = (uint32_t)((153*(month + (month > 2 ? -3 : 9)) + 2)/5 + day - 1);
	doe = yoe*365 + yoe/4 - yoe/100 + doy;
	return era*146097 + doe + 60;
}

// __DATE__ is "Oct  2 2026": month, day with a space in front if short, year.
// 0 if it is anything else.
static uint32_t Days_FromText(const char *date)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	int year = 0, month, day, i;

	if (strlen(date) != 11 || date[3] != ' ' || date[6] != ' ')
		return 0;

	for (month = 0; month < 12; month++)
	{
		if (!strncmp(date, months + month*3, 3))
			break;
	}
	if (month == 12)
		return 0;

	if (date[4] != ' ' && (date[4] < '0' || date[4] > '3'))
		return 0;
	if (date[5] < '0' || date[5] > '9')
		return 0;
	day = (date[4] == ' ' ? 0 : date[4] - '0')*10 + (date[5] - '0');

	for (i = 7; i < 11; i++)
	{
		if (date[i] < '0' || date[i] > '9')
			return 0;
		year = year*10 + (date[i] - '0');
	}
	if (day < 1 || day > 31 || year < 2024)
		return 0;

	return Days_FromDate(year, month + 1, day);
}

static void Time_Start(void)
{
	const time_t now = time(NULL);
	const long long seconds = (long long)now;

	builddays = Days_FromText(__DATE__);
	nowdays = nowsecs = 0;
	clockdead = (seconds < CLOCK_FLOOR);

	if (!clockdead)
	{
		nowdays = (uint32_t)(seconds/86400) + EPOCH_DAYS;
		nowsecs = (uint32_t)(seconds%86400);
		clockdead = (nowdays + 1 < builddays);
	}
}

// BearSSL's question: -1 too early for this certificate, 1 too late, 0 fine
static int Time_Check(void *context, uint32_t fromdays, uint32_t fromsecs, uint32_t todays, uint32_t tosecs)
{
	(void)context;

	if (clockdead)
		return (builddays > todays + 1) ? 1 : 0;

	if (nowdays + 1 < fromdays || (nowdays + 1 == fromdays && nowsecs < fromsecs))
		return -1;
	if (nowdays > todays + 1 || (nowdays == todays + 1 && nowsecs > tosecs))
		return 1;
	return 0;
}

//
// The answer
//
// A status line, header lines, an empty line and then the body up to the
// end of the connection. HTTP/1.0 is asked for, so nothing should come in
// chunks; a server that sends them anyway is read all the same.
//

enum
{
	CHUNK_SIZE, // the line with the next chunk's length
	CHUNK_DATA,
	CHUNK_DATAEND, // the line break after a chunk
	CHUNK_TRAILER // after the last chunk, up to an empty line
};

static struct
{
	int status; // 0 until the status line is in
	int inbody;
	int chunked;
	int done; // the body is known to be all there (length reached, last chunk)
	long long length; // what Content-Length promises, -1 if nothing does
	long long got; // body bytes seen, stored or not (without the chunks' own lines)

	char line[1100]; // long enough for a Location
	size_t linelen;

	// I_WiiHttpsGet: the body is kept here
	char *out;
	size_t outsize;
	size_t stored;

	// a download: the body goes here instead, and only a 200's
	I_WiiHttpSink sink;
	void *sinkctx;
	char location[1100];

	int chunkpart;
	unsigned long long chunkleft;
	char chunkline[40];
	size_t chunklinelen;
} http;

// One line of the head. 0 to go on, -1 if this is not HTTP.
static int Http_Line(void)
{
	char *line = http.line;
	char *p;

	if (!http.status)
	{
		// "HTTP/1.1 200 OK"
		p = strchr(line, ' ');
		if (strncmp(line, "HTTP/", 5) || !p
			|| p[1] < '1' || p[1] > '9' || p[2] < '0' || p[2] > '9' || p[3] < '0' || p[3] > '9')
		{
			Http_Fail("not an HTTP answer");
			return -1;
		}
		http.status = (p[1] - '0')*100 + (p[2] - '0')*10 + (p[3] - '0');
		return 0;
	}

	if (!line[0]) // the empty line: the head is over
	{
		if (http.status < 200)
		{
			http.status = 0; // "100 Continue" and its kind: the real answer follows
			http.chunked = 0;
			http.length = -1;
			http.location[0] = '\0';
			return 0;
		}
		http.inbody = 1;
		http.chunkpart = CHUNK_SIZE;
		return 0;
	}

	// where a redirect goes: as it is written, case and all
	if (!strncasecmp(line, "location:", 9))
	{
		size_t n;

		for (p = line + 9; *p == ' ' || *p == '\t'; p++)
			;
		n = strlen(p);
		if (n > sizeof (http.location) - 1)
			n = sizeof (http.location) - 1;
		memcpy(http.location, p, n);
		http.location[n] = '\0';
		return 0;
	}

	for (p = line; *p; p++)
	{
		if (*p >= 'A' && *p <= 'Z')
			*p = (char)(*p - 'A' + 'a');
	}

	if (!strncmp(line, "content-length:", 15))
	{
		long long n = 0;

		for (p = line + 15; *p == ' ' || *p == '\t'; p++)
			;
		if (*p >= '0' && *p <= '9')
		{
			for (; *p >= '0' && *p <= '9' && n < 0x7FFFFFFF; p++)
				n = n*10 + (*p - '0');
			http.length = n;
		}
	}
	else if (!strncmp(line, "transfer-encoding:", 18) && strstr(line + 18, "chunked"))
		http.chunked = 1;

	return 0;
}

// Body bytes, whole or out of the chunks. 0 to go on, 1 when nothing more
// is needed, -1 when they could not be put anywhere.
static int Http_Body(const unsigned char *data, size_t n)
{
	size_t room;

	if (http.sink)
	{
		if (n && http.sink(http.sinkctx, data, n) != 0)
		{
			Http_Fail("could not write what came");
			return -1;
		}
		http.got += (long long)n;
		return 0;
	}

	room = (http.out && http.outsize) ? http.outsize - 1 - http.stored : 0;
	if (room)
	{
		const size_t keep = (n < room) ? n : room;

		memcpy(http.out + http.stored, data, keep);
		http.stored += keep;
		http.out[http.stored] = '\0';
	}
	http.got += (long long)n;

	return (n > room) ? 1 : 0;
}

static int Http_Hex(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int Http_Chunks(const unsigned char *data, size_t len)
{
	size_t i = 0;

	while (i < len)
	{
		if (http.chunkpart == CHUNK_DATA)
		{
			size_t n = len - i;
			int r;

			if ((unsigned long long)n > http.chunkleft)
				n = (size_t)http.chunkleft;
			r = Http_Body(data + i, n);
			i += n;
			http.chunkleft -= n;
			if (r)
				return r;
			if (!http.chunkleft)
				http.chunkpart = CHUNK_DATAEND;
			continue;
		}

		// the other parts are lines
		{
			const char c = (char)data[i++];
			unsigned long long n = 0;
			const char *p;

			if (c != '\n')
			{
				if (http.chunklinelen < sizeof (http.chunkline) - 1)
					http.chunkline[http.chunklinelen++] = c;
				continue;
			}
			if (http.chunklinelen && http.chunkline[http.chunklinelen - 1] == '\r')
				http.chunklinelen--;
			http.chunkline[http.chunklinelen] = '\0';
			http.chunklinelen = 0;

			if (http.chunkpart == CHUNK_DATAEND)
			{
				http.chunkpart = CHUNK_SIZE;
				continue;
			}
			if (http.chunkpart == CHUNK_TRAILER)
			{
				if (!http.chunkline[0])
				{
					http.done = 1;
					return 1;
				}
				continue;
			}

			// the length in hex, maybe followed by ";something"
			for (p = http.chunkline; Http_Hex(*p) >= 0; p++)
			{
				if (n > 0xFFFFFFFFull)
				{
					Http_Fail("a chunk too long");
					return -1;
				}
				n = n*16 + (unsigned)Http_Hex(*p);
			}
			if (p == http.chunkline)
			{
				Http_Fail("chunks gone wrong");
				return -1;
			}
			if (!n)
				http.chunkpart = CHUNK_TRAILER;
			else
			{
				http.chunkleft = n;
				http.chunkpart = CHUNK_DATA;
			}
		}
	}
	return 0;
}

/**	\brief Take the next piece of the answer, wherever it was cut

	\return	0 to go on, 1 when nothing more is needed (all of it is here,
		or more than fits, or the head of a download that is not a 200),
		-1 if this is not HTTP
*/
static int Http_Feed(const unsigned char *data, size_t len)
{
	size_t i = 0, rest;

	while (i < len && !http.inbody)
	{
		const char c = (char)data[i++];

		if (c != '\n')
		{
			// a line that is too long loses its end, nothing read here is that far in
			if (http.linelen < sizeof (http.line) - 1)
				http.line[http.linelen++] = c;
			continue;
		}

		if (http.linelen && http.line[http.linelen - 1] == '\r')
			http.linelen--;
		http.line[http.linelen] = '\0';
		http.linelen = 0;

		if (Http_Line() < 0)
			return -1;
	}

	if (!http.inbody)
		return 0;

	// a redirect or an error: the head says all there is to know
	if (http.sink && http.status != 200)
		return 1;

	if (http.chunked)
		return Http_Chunks(data + i, len - i);

	rest = len - i;
	if (http.length >= 0 && (long long)rest > http.length - http.got)
		rest = (size_t)(http.length - http.got);
	if (rest)
	{
		const int r = Http_Body(data + i, rest);

		if (r)
			return r;
	}
	if (http.length >= 0 && http.got >= http.length)
	{
		http.done = 1;
		return 1;
	}
	return 0;
}

// The connection is over. Was that all right?
static int Http_End(void)
{
	if (!http.inbody)
	{
		Http_Fail("connection closed by the server");
		return -1;
	}
	if (http.sink && http.status != 200)
		return http.status; // only the head was wanted
	if ((http.length >= 0 && http.got < http.length) || (http.chunked && !http.done))
	{
		Http_Fail("answer cut short");
		return -1;
	}
	return http.status;
}

//
// TLS
//

static br_ssl_client_context sc;
static br_x509_minimal_context xc;
static unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];

static char request[1536];

static int Tls_Start(const char *host)
{
	br_ssl_client_init_full(&sc, &xc, TAs, TAs_NUM);
	br_ssl_engine_set_versions(&sc.eng, BR_TLS12, BR_TLS12);
	br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof (iobuf), 1);

	Time_Start();
	br_x509_minimal_set_time_callback(&xc, NULL, Time_Check);

	// Before the reset, not after: the reset looks for a seed, and built
	// the way the console's BearSSL is it finds none but this one (error 8).
	Seed_Give(&sc.eng);

	// the name is sent to the server and has to be the one on its certificate
	if (!br_ssl_client_reset(&sc, host, 0))
	{
		Http_Fail("TLS failed: BearSSL error %d", br_ssl_engine_last_error(&sc.eng));
		return -1;
	}
	return 0;
}

/**	\brief Shake hands, send the request, read the answer

	BearSSL's engine is asked what it wants next and gets it, until the
	answer is complete or something gives.

	\return	the HTTP status, or -1 with the reason written
*/
static int Tls_Run(size_t reqlen, uint64_t deadline)
{
	br_ssl_engine_context *eng = &sc.eng;
	size_t reqsent = 0;
	int handshake = 1;

	for (;;)
	{
		const unsigned state = br_ssl_engine_current_state(eng);
		unsigned char *buf;
		size_t len;
		int n;

		if (state == BR_SSL_CLOSED)
		{
			const int problem = br_ssl_engine_last_error(eng);

			if (problem == BR_ERR_X509_EXPIRED)
				Http_Fail("TLS failed: BearSSL error %d (the certificate's dates: is the console's clock right?)", problem);
			else if (problem != BR_ERR_OK)
				Http_Fail("TLS failed: BearSSL error %d", problem);
			else
				return Http_End(); // the server said goodbye
			return -1;
		}

		if (state & BR_SSL_SENDREC)
		{
			buf = br_ssl_engine_sendrec_buf(eng, &len);
			n = Sock_Send(buf, len, deadline);
			if (n < 0)
			{
				// all that is sent after the request is our goodbye
				if (http.inbody && n == SOCK_ERROR)
					return Http_End();
				if (n == SOCK_TIMEOUT)
					Http_Fail("timed out");
				else
					Http_Fail("connection lost (%d)", sockerror);
				return -1;
			}
			br_ssl_engine_sendrec_ack(eng, (size_t)n);
			continue;
		}

		if (state & BR_SSL_RECVAPP)
		{
			buf = br_ssl_engine_recvapp_buf(eng, &len);
			n = Http_Feed(buf, len);
			br_ssl_engine_recvapp_ack(eng, len);
			if (n < 0)
				return -1;
			if (n > 0)
				return http.status;
			continue;
		}

		if ((state & BR_SSL_SENDAPP) && reqsent < reqlen)
		{
			handshake = 0;
			buf = br_ssl_engine_sendapp_buf(eng, &len);
			if (len > reqlen - reqsent)
				len = reqlen - reqsent;
			memcpy(buf, request + reqsent, len);
			br_ssl_engine_sendapp_ack(eng, len);
			reqsent += len;
			if (reqsent == reqlen)
				br_ssl_engine_flush(eng, 0);
			continue;
		}

		if (state & BR_SSL_RECVREC)
		{
			buf = br_ssl_engine_recvrec_buf(eng, &len);
			n = Sock_Recv(buf, len, deadline);
			if (n == SOCK_TIMEOUT)
			{
				Http_Fail("timed out");
				return -1;
			}
			if (n <= 0)
			{
				// Servers hang up without the goodbye TLS asks for. With
				// the body under way that is the end of it and no error.
				if (http.inbody)
					return Http_End();
				if (n == SOCK_CLOSED)
					Http_Fail("connection closed by the server");
				else
					Http_Fail("connection lost (%d)", sockerror);
				return -1;
			}

			// when the server's packets come in is the best the console
			// has for a seed, and the key is only made after the first ones
			if (handshake)
				Seed_Give(eng);

			br_ssl_engine_recvrec_ack(eng, (size_t)n);
			continue;
		}

		Http_Fail("TLS failed: nothing left to do");
		return -1;
	}
}

// Says goodbye if that goes out at once. Nobody waits for an answer.
static void Tls_Stop(void)
{
	br_ssl_engine_context *eng = &sc.eng;
	unsigned char *buf;
	size_t len;

	if (!(br_ssl_engine_current_state(eng) & BR_SSL_SENDAPP))
		return; // never got as far as talking, or it is over already

	br_ssl_engine_close(eng);
	if (br_ssl_engine_current_state(eng) & BR_SSL_SENDREC)
	{
		buf = br_ssl_engine_sendrec_buf(eng, &len);
		Sock_Send(buf, len, 0);
	}
}

int I_WiiHttpsGet(const char *host, const char *path, char *out, size_t outsize, size_t *outlen,
                  unsigned timeoutsecs, char *err, size_t errsize)
{
	uint64_t deadline;
	int reqlen, result;

	errtext = err;
	errtextsize = errsize;
	if (err && errsize)
		err[0] = '\0';
	if (outlen)
		*outlen = 0;
	if (out && outsize)
		out[0] = '\0';

	if (!host || !host[0] || !path || path[0] != '/')
	{
		Http_Fail("bad request");
		return -1;
	}

	reqlen = snprintf(request, sizeof (request),
		"GET %s HTTP/1.0\r\n"
		"Host: %s\r\n"
		"User-Agent: SRB2Kart-Wii/1.6\r\n"
		"Accept: */*\r\n"
		"Connection: close\r\n"
		"\r\n", path, host);
	if (reqlen < 0 || (size_t)reqlen >= sizeof (request))
	{
		Http_Fail("request too long");
		return -1;
	}

	memset(&http, 0, sizeof (http));
	http.length = -1;
	http.out = out;
	http.outsize = outsize;

	if (!timeoutsecs)
		timeoutsecs = 1;
	deadline = Sock_Now() + (uint64_t)timeoutsecs*1000;

	Seed_Start();

	result = -1;
	if (Sock_Open(host, HTTPS_PORT, deadline) == 0 && Tls_Start(host) == 0)
	{
		result = Tls_Run((size_t)reqlen, deadline);
		if (result > 0)
			Tls_Stop();
	}
	Sock_Close();

	if (outlen)
		*outlen = http.stored;
	return result;
}

//
// A download
//
// One file from one URL, a slice at a time: I_WiiHttpStep does what fits
// in the time it is given and comes back, the game draws a frame, and it is
// called again. Only finding the host and connecting to it wait for as long
// as they take, once per connection.
//
// Plain HTTP or HTTPS, whatever the URL says, and redirects are followed
// (a server's files are often moved from http:// to https:// or to another
// host). Over HTTPS the server's certificate is NOT checked: these are a
// game server's addons from whatever host its owner picked, signed for by
// every kind of authority, and the game checks each file it gets against
// the MD5 the game server gave for it before it uses it. That check, not the
// certificate, is what keeps a wrong file out. TLS here only gets the file
// through a server that will not talk without it.
//

#define CONNECT_MS 20000 // finding the host and connecting
#define SILENCE_MS 30000 // a connection that brings nothing for this long has failed
#define MOST_REDIRECTS 5

// how the pumps below come back
#define PUMP_AGAIN 0 // the time was up, call again
#define PUMP_DONE 1 // a whole answer is in (any status)
#define PUMP_FAIL (-1)

static struct
{
	int active;
	int result; // 0 still going, 1 done, -1 failed
	int connected;
	int tls;
	int handshake;
	int redirects;
	char host[256];
	unsigned port;
	char path[1100];
	size_t reqlen, reqsent;
	uint64_t heard; // when bytes last came in
	char *err;
	size_t errsize;
} dl;

// Any certificate, only its key is taken. See above for why that is enough.
static struct
{
	const br_x509_class *vtable;
	br_x509_decoder_context dc;
	int first;
} xany;

static void Xany_StartChain(const br_x509_class **ctx, const char *server_name)
{
	(void)ctx;
	(void)server_name;
	xany.first = 1;
	br_x509_decoder_init(&xany.dc, NULL, NULL);
}

static void Xany_StartCert(const br_x509_class **ctx, uint32_t length)
{
	(void)ctx;
	(void)length;
}

static void Xany_Append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
	(void)ctx;
	if (xany.first) // the server's own certificate comes first
		br_x509_decoder_push(&xany.dc, buf, len);
}

static void Xany_EndCert(const br_x509_class **ctx)
{
	(void)ctx;
	xany.first = 0;
}

static unsigned Xany_EndChain(const br_x509_class **ctx)
{
	const int problem = br_x509_decoder_last_error(&xany.dc);

	(void)ctx;
	if (problem)
		return (unsigned)problem;
	return br_x509_decoder_get_pkey(&xany.dc) ? 0 : BR_ERR_X509_EMPTY_CHAIN;
}

static const br_x509_pkey *Xany_GetPkey(const br_x509_class *const *ctx, unsigned *usages)
{
	(void)ctx;
	if (usages)
		*usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
	return br_x509_decoder_get_pkey(&xany.dc);
}

static const br_x509_class xany_vtable = {
	sizeof (xany),
	Xany_StartChain,
	Xany_StartCert,
	Xany_Append,
	Xany_EndCert,
	Xany_EndChain,
	Xany_GetPkey
};

static int Tls_StartAny(const char *host)
{
	br_ssl_client_init_full(&sc, &xc, TAs, TAs_NUM);
	xany.vtable = &xany_vtable;
	br_ssl_engine_set_x509(&sc.eng, &xany.vtable);
	br_ssl_engine_set_versions(&sc.eng, BR_TLS10, BR_TLS12);
	br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof (iobuf), 1);

	Seed_Give(&sc.eng); // before the reset, see Tls_Start

	if (!br_ssl_client_reset(&sc, host, 0))
	{
		Http_Fail("TLS failed: BearSSL error %d", br_ssl_engine_last_error(&sc.eng));
		return -1;
	}
	return 0;
}

/**	\brief Split a URL into what the request needs

	http:// or https://, or nothing, which is taken for http:// the way
	curl does (some servers give their address that way). No user names,
	no IPv6 addresses.
*/
static int Url_Parse(const char *url, int *tls, char *host, size_t hostsize, unsigned *port,
                     char *path, size_t pathsize)
{
	const char *p = url, *hostend, *colon;
	size_t n;

	*tls = 0;
	if (!strncasecmp(p, "https://", 8))
	{
		*tls = 1;
		p += 8;
	}
	else if (!strncasecmp(p, "http://", 7))
		p += 7;
	else if (strstr(p, "://"))
		return -1; // ftp:// and its like

	hostend = p + strcspn(p, "/?#");
	colon = memchr(p, ':', (size_t)(hostend - p));
	if (memchr(p, '@', (size_t)(hostend - p)))
		return -1;

	n = (size_t)((colon ? colon : hostend) - p);
	if (!n || n >= hostsize)
		return -1;
	memcpy(host, p, n);
	host[n] = '\0';

	*port = *tls ? 443 : 80;
	if (colon && colon + 1 < hostend)
	{
		unsigned v = 0;
		const char *q;

		for (q = colon + 1; q < hostend; q++)
		{
			if (*q < '0' || *q > '9')
				return -1;
			v = v*10 + (unsigned)(*q - '0');
			if (v > 65535)
				return -1;
		}
		if (v)
			*port = v;
	}

	// the path, without a #fragment
	n = strcspn(hostend, "#");
	if (*hostend != '/')
	{
		if (n + 2 > pathsize)
			return -1;
		path[0] = '/';
		memcpy(path + 1, hostend, n);
		path[n + 1] = '\0';
	}
	else
	{
		if (n + 1 > pathsize)
			return -1;
		memcpy(path, hostend, n);
		path[n] = '\0';
	}
	return 0;
}

// Where a redirect goes: a whole URL, one without its scheme, a path on
// the same host, or a name next to the one asked for.
static int Url_Follow(const char *where)
{
	static char url[1400];
	const char *scheme = dl.tls ? "https" : "http";

	if (strstr(where, "://"))
		snprintf(url, sizeof (url), "%s", where);
	else if (where[0] == '/' && where[1] == '/')
		snprintf(url, sizeof (url), "%s:%s", scheme, where);
	else if (where[0] == '/')
		snprintf(url, sizeof (url), "%s://%s:%u%s", scheme, dl.host, dl.port, where);
	else
	{
		const char *slash = strrchr(dl.path, '/');
		const int dirlen = slash ? (int)(slash - dl.path) + 1 : 1;

		snprintf(url, sizeof (url), "%s://%s:%u%.*s%s", scheme, dl.host, dl.port,
			dirlen, slash ? dl.path : "/", where);
	}
	return Url_Parse(url, &dl.tls, dl.host, sizeof (dl.host), &dl.port, dl.path, sizeof (dl.path));
}

static int Dl_Request(void)
{
	char hostline[300];
	int len;

	if (dl.port == (dl.tls ? 443u : 80u))
		snprintf(hostline, sizeof (hostline), "%s", dl.host);
	else
		snprintf(hostline, sizeof (hostline), "%s:%u", dl.host, dl.port);

	len = snprintf(request, sizeof (request),
		"GET %s HTTP/1.0\r\n"
		"Host: %s\r\n"
		"User-Agent: SRB2Kart/v1.6\r\n" // what the game's curl says, some servers look
		"Accept: */*\r\n"
		"Connection: close\r\n"
		"\r\n", dl.path, hostline);
	if (len < 0 || (size_t)len >= sizeof (request))
	{
		Http_Fail("request too long");
		return -1;
	}
	dl.reqlen = (size_t)len;
	dl.reqsent = 0;
	return 0;
}

// a new answer, the same place for its body
static void Http_Again(void)
{
	const I_WiiHttpSink sink = http.sink;
	void *const sinkctx = http.sinkctx;

	memset(&http, 0, sizeof (http));
	http.length = -1;
	http.sink = sink;
	http.sinkctx = sinkctx;
}

static int Plain_Pump(uint64_t deadline)
{
	while (dl.reqsent < dl.reqlen)
	{
		const int n = Sock_Send((const unsigned char *)request + dl.reqsent, dl.reqlen - dl.reqsent, deadline);

		if (n == SOCK_TIMEOUT)
			return PUMP_AGAIN;
		if (n < 0)
		{
			Http_Fail("connection lost (%d)", sockerror);
			return PUMP_FAIL;
		}
		dl.reqsent += (size_t)n;
	}

	for (;;)
	{
		int n, r;

		if (Sock_Now() >= deadline)
			return PUMP_AGAIN;

		n = Sock_Recv(iobuf, sizeof (iobuf), deadline);
		if (n == SOCK_TIMEOUT)
			return PUMP_AGAIN;
		if (n == SOCK_CLOSED)
			return (Http_End() > 0) ? PUMP_DONE : PUMP_FAIL;
		if (n < 0)
		{
			// a server that ends its answer by cutting the line
			if (http.inbody && http.length < 0 && !http.chunked)
				return (Http_End() > 0) ? PUMP_DONE : PUMP_FAIL;
			Http_Fail("connection lost (%d)", sockerror);
			return PUMP_FAIL;
		}

		dl.heard = Sock_Now();
		r = Http_Feed(iobuf, (size_t)n);
		if (r < 0)
			return PUMP_FAIL;
		if (r > 0)
			return PUMP_DONE;
	}
}

// Tls_Run a slice at a time
static int Tls_Pump(uint64_t deadline)
{
	br_ssl_engine_context *eng = &sc.eng;

	for (;;)
	{
		const unsigned state = br_ssl_engine_current_state(eng);
		unsigned char *buf;
		size_t len;
		int n;

		if (state == BR_SSL_CLOSED)
		{
			const int problem = br_ssl_engine_last_error(eng);

			if (problem != BR_ERR_OK)
			{
				Http_Fail("TLS failed: BearSSL error %d", problem);
				return PUMP_FAIL;
			}
			return (Http_End() > 0) ? PUMP_DONE : PUMP_FAIL;
		}

		if (Sock_Now() >= deadline)
			return PUMP_AGAIN;

		if (state & BR_SSL_SENDREC)
		{
			buf = br_ssl_engine_sendrec_buf(eng, &len);
			n = Sock_Send(buf, len, deadline);
			if (n == SOCK_TIMEOUT)
				return PUMP_AGAIN;
			if (n < 0)
			{
				if (http.inbody && n == SOCK_ERROR)
					return (Http_End() > 0) ? PUMP_DONE : PUMP_FAIL;
				Http_Fail("connection lost (%d)", sockerror);
				return PUMP_FAIL;
			}
			br_ssl_engine_sendrec_ack(eng, (size_t)n);
			continue;
		}

		if (state & BR_SSL_RECVAPP)
		{
			buf = br_ssl_engine_recvapp_buf(eng, &len);
			n = Http_Feed(buf, len);
			br_ssl_engine_recvapp_ack(eng, len);
			if (n < 0)
				return PUMP_FAIL;
			if (n > 0)
				return PUMP_DONE;
			continue;
		}

		if ((state & BR_SSL_SENDAPP) && dl.reqsent < dl.reqlen)
		{
			dl.handshake = 0;
			buf = br_ssl_engine_sendapp_buf(eng, &len);
			if (len > dl.reqlen - dl.reqsent)
				len = dl.reqlen - dl.reqsent;
			memcpy(buf, request + dl.reqsent, len);
			br_ssl_engine_sendapp_ack(eng, len);
			dl.reqsent += len;
			if (dl.reqsent == dl.reqlen)
				br_ssl_engine_flush(eng, 0);
			continue;
		}

		if (state & BR_SSL_RECVREC)
		{
			buf = br_ssl_engine_recvrec_buf(eng, &len);
			n = Sock_Recv(buf, len, deadline);
			if (n == SOCK_TIMEOUT)
				return PUMP_AGAIN;
			if (n <= 0)
			{
				// servers hang up without TLS's goodbye, see Tls_Run
				if (http.inbody)
					return (Http_End() > 0) ? PUMP_DONE : PUMP_FAIL;
				if (n == SOCK_CLOSED)
					Http_Fail("connection closed by the server");
				else
					Http_Fail("connection lost (%d)", sockerror);
				return PUMP_FAIL;
			}
			if (dl.handshake)
				Seed_Give(eng);
			dl.heard = Sock_Now();
			br_ssl_engine_recvrec_ack(eng, (size_t)n);
			continue;
		}

		Http_Fail("TLS failed: nothing left to do");
		return PUMP_FAIL;
	}
}

static int Dl_Fail(void)
{
	Sock_Close();
	dl.connected = 0;
	dl.result = -1;
	return -1;
}

int I_WiiHttpBegin(const char *url, I_WiiHttpSink sink, void *sinkctx, char *err, size_t errsize)
{
	I_WiiHttpEnd();

	memset(&dl, 0, sizeof (dl));
	dl.err = errtext = err;
	dl.errsize = errtextsize = errsize;
	if (err && errsize)
		err[0] = '\0';

	memset(&http, 0, sizeof (http));
	http.length = -1;
	http.sink = sink;
	http.sinkctx = sinkctx;

	if (!url || Url_Parse(url, &dl.tls, dl.host, sizeof (dl.host), &dl.port, dl.path, sizeof (dl.path)) < 0)
	{
		Http_Fail("not a URL this can fetch");
		return -1;
	}
	dl.active = 1;
	return 0;
}

int I_WiiHttpStep(unsigned budgetms)
{
	uint64_t now, deadline;
	int r;

	if (!dl.active)
		return -1;
	if (dl.result)
		return dl.result;

	errtext = dl.err;
	errtextsize = dl.errsize;
	now = Sock_Now();
	deadline = now + budgetms;

	if (!dl.connected)
	{
		Seed_Start();
		Http_Again();
		if (Dl_Request() < 0 || Sock_Open(dl.host, dl.port, now + CONNECT_MS) < 0)
			return Dl_Fail();
		dl.connected = 1;
		if (dl.tls && Tls_StartAny(dl.host) < 0)
			return Dl_Fail();
		dl.handshake = 1;
		dl.heard = Sock_Now();
		return 0; // that was this slice and more
	}

	r = dl.tls ? Tls_Pump(deadline) : Plain_Pump(deadline);
	if (r == PUMP_AGAIN)
	{
		if (Sock_Now() - dl.heard > SILENCE_MS)
		{
			Http_Fail("timed out, nothing came for %u s", SILENCE_MS/1000);
			return Dl_Fail();
		}
		return 0;
	}
	if (r == PUMP_FAIL)
		return Dl_Fail();

	// a whole answer
	if (dl.tls)
		Tls_Stop();
	Sock_Close();
	dl.connected = 0;

	if (http.status == 200)
	{
		dl.result = 1;
		return 1;
	}
	if ((http.status == 301 || http.status == 302 || http.status == 303
		|| http.status == 307 || http.status == 308) && http.location[0])
	{
		if (++dl.redirects > MOST_REDIRECTS)
		{
			Http_Fail("too many redirects");
			return Dl_Fail();
		}
		if (Url_Follow(http.location) < 0)
		{
			Http_Fail("a redirect this cannot follow (%.200s)", http.location);
			return Dl_Fail();
		}
		return 0;
	}
	Http_Fail("HTTP %d", http.status);
	return Dl_Fail();
}

void I_WiiHttpProgress(long long *got, long long *length)
{
	const int body = dl.active && http.inbody && http.status == 200;

	if (got)
		*got = body ? http.got : 0;
	if (length)
		*length = body ? http.length : -1;
}

const char *I_WiiHttpWhere(int *tls)
{
	if (tls)
		*tls = dl.tls;
	return dl.host;
}

void I_WiiHttpEnd(void)
{
	if (dl.active && dl.connected)
	{
		if (dl.tls)
			Tls_Stop();
		Sock_Close();
	}
	dl.connected = 0;
	dl.active = 0;
	http.sink = NULL;
	http.sinkctx = NULL;
}
