/* fss_move.h: reads the world move Frame Space Settings is applying on this Steam Frame right now. For other tools that
 * combine the headset's poses with something that does not move with them, such as QuestLHSync (the headset's camera
 * view of lighthouse base stations): they can take the move out again, or apply it to their own devices too.
 *
 * Plain C99 / C++, Linux, no dependencies; copy this file into your project (MIT, see the end of the file).
 *
 * The move M is what the Frame Space Settings driver applies inside vrserver to every tracked device pose (HMD,
 * controllers, any other device), in SteamVR's raw tracking space, metres and radians, +Y up:
 *
 *     moved = R_y(yaw) * raw + t
 *
 * so  raw = R_y(-yaw) * (moved - t).  A pose's rotation q becomes q_y(yaw) * q.  Everything SteamVR (and anything
 * that streams the Frame's poses on, such as Steam Link to a PC) reports for the Frame's own devices has M in it.
 *
 *     FssMove m;
 *     FssMoveReader r;
 *     fss_move_open( &r );                 // any time; cheap to call again until it succeeds
 *     if ( fss_move_read( &r, &m ) ) ...   // m.yaw, m.t: the move applied now (0 and 0,0,0 when there is none)
 *     fss_move_close( &r );
 *
 * fss_move_read returns 0 when Frame Space Settings is not installed or SteamVR is not running with its driver; the
 * move is then the identity. Read it as often as you like (a few atomic loads; no syscalls once open).
 *
 * The shared memory is created by the driver (owner only, 0600): read it as the same user that runs SteamVR. Never
 * write to it.
 */
#ifndef FSS_MOVE_H
#define FSS_MOVE_H

#include <fcntl.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FSS_MOVE_SHM_NAME "/frame-space-settings-offset"
#define FSS_MOVE_MAGIC 0x46535331u   /* "FSS1" */
#define FSS_MOVE_STALE_NS 2000000000ull /* the driver ignores a move whose heartbeat is older than this */
#define FSS_MOVE_DRIVER_STALE_NS 1000000000ull

typedef struct FssMove
{
	double yaw;  /* radians about +Y */
	double t[3]; /* metres, after the rotation */
} FssMove;

/* The start of the shared memory, as far as a reader needs it (the driver's OffsetShm, src/driver/offset_shm.h). */
typedef struct FssMoveShm
{
	uint32_t magic;
	uint32_t version;
	uint32_t seq; /* seqlock: odd while the writer writes */
	uint32_t enabled;
	double yaw;
	double t[3];
	uint64_t heartbeat; /* CLOCK_MONOTONIC ns of the app's last write */
	uint64_t posesSeen;
	uint64_t posesMoved;
	uint32_t devicesSeenMask;
	uint32_t driverVersion; /* 2 and later: driverBeat is there */
	uint64_t driverBeat;    /* CLOCK_MONOTONIC ns, refreshed every server frame while the driver's hook is in */
} FssMoveShm;

typedef struct FssMoveReader
{
	const volatile FssMoveShm *shm;
	size_t size;
	ino_t ino; /* the mapped object: SteamVR's next start makes a new one */
} FssMoveReader;

static inline uint64_t fss_move_now_ns( void )
{
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void fss_move_close( FssMoveReader *r )
{
	if ( r->shm )
		munmap( (void *)r->shm, r->size );
	r->shm = NULL;
	r->size = 0;
	r->ino = 0;
}

/* Maps the shared memory read-only. 1 on success (or when already open), 0 when it is not there. */
static inline int fss_move_open( FssMoveReader *r )
{
	if ( r->shm )
		return 1;
	const int fd = shm_open( FSS_MOVE_SHM_NAME, O_RDONLY | O_CLOEXEC, 0 );
	if ( fd < 0 )
		return 0;
	struct stat st;
	if ( fstat( fd, &st ) == 0 && (size_t)st.st_size >= offsetof( FssMoveShm, driverVersion ) )
	{
		const size_t size = (size_t)st.st_size < sizeof( FssMoveShm ) ? (size_t)st.st_size : sizeof( FssMoveShm );
		void *p = mmap( NULL, size, PROT_READ, MAP_SHARED, fd, 0 );
		if ( p != MAP_FAILED )
		{
			r->shm = (const volatile FssMoveShm *)p;
			r->size = size;
			r->ino = st.st_ino;
		}
	}
	close( fd );
	return r->shm != NULL;
}

/* The move the driver applies to poses right now -> *m. 1 when Frame Space Settings' driver is running (even when the
 * move is the identity), 0 when it is not (then *m is the identity too). */
static inline int fss_move_read( FssMoveReader *r, FssMove *m )
{
	memset( m, 0, sizeof *m );
	if ( !r->shm )
		return 0;
	const volatile FssMoveShm *s = r->shm;
	if ( s->magic != FSS_MOVE_MAGIC )
		return 0;
	const uint64_t now = fss_move_now_ns();
	if ( r->size >= sizeof( FssMoveShm ) && s->driverVersion >= 2 )
	{
		const uint64_t beat = __atomic_load_n( &s->driverBeat, __ATOMIC_ACQUIRE );
		if ( !beat || now - beat > FSS_MOVE_DRIVER_STALE_NS )
			return 0; /* SteamVR is not running, or the driver did not hook */
	}
	for ( int tries = 0; tries < 8; tries++ )
	{
		const uint32_t a = __atomic_load_n( &s->seq, __ATOMIC_ACQUIRE );
		if ( a & 1 )
			continue;
		const uint32_t enabled = s->enabled;
		FssMove v = { s->yaw, { s->t[0], s->t[1], s->t[2] } };
		const uint64_t hb = s->heartbeat;
		__atomic_thread_fence( __ATOMIC_ACQUIRE );
		if ( __atomic_load_n( &s->seq, __ATOMIC_RELAXED ) != a )
			continue;
		/* The same test the driver makes before it applies the move. */
		if ( enabled && now - hb <= FSS_MOVE_STALE_NS && isfinite( v.yaw ) && isfinite( v.t[0] ) && isfinite( v.t[1] ) &&
			 isfinite( v.t[2] ) )
			*m = v;
		return 1;
	}
	return 1; /* the writer kept writing: report the identity this time */
}

/* raw = M^-1(moved), for a position. */
static inline void fss_move_unapply( const FssMove *m, const double moved[3], double raw[3] )
{
	const double c = cos( m->yaw ), s = sin( m->yaw );
	const double x = moved[0] - m->t[0], y = moved[1] - m->t[1], z = moved[2] - m->t[2];
	raw[0] = c * x - s * z; /* R_y(-yaw) */
	raw[1] = y;
	raw[2] = s * x + c * z;
}

#endif /* FSS_MOVE_H */

/* MIT License, Copyright (c) 2026 KRHa0024. Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following
 * conditions: The above copyright notice and this permission notice shall be included in all copies or substantial
 * portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED. */
