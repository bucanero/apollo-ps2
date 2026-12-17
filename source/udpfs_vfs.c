/*
 * udpfs:/ files for Apollo
 *
 * A UDPFS server (udpfsd, udpfs_server.py) as one more storage, "udpfs:/".
 * The network client (udpfs_client.c) runs on the EE over the same lwIP stack
 * the online database uses, so it needs no IOP module and can't conflict with
 * DEV9/SMAP, the "mass:" device or the IOP RAM that the USB stack and the
 * disc driver already use.
 *
 * Like ramcache.c, the libc calls on these paths are intercepted at link time
 * (-Wl,--wrap=..., see CMakeLists.txt); every other path goes to the real
 * call. fopencookie() gives a normal FILE*, so apollo-lib, libzip's memory
 * sources, curl and the app's helpers need no changes. open()/read()/write()/
 * lseek()/close() get descriptors from UDPFS_FD_BASE up, and
 * opendir()/readdir()/closedir() return our own DIR.
 *
 * The behaviour on a lost connection comes from the UDPFS Assault IOP driver
 * (udpfs.c), where it was tested on hardware:
 *  - reads: a handle that the server forgot (restart) is reopened by path and
 *    the read repeated;
 *  - writes are sent in groups of up to 32 KiB; if the network fails the group
 *    is repeated every 250 ms (about 10 s) after repositioning the server
 *    cursor, and the file is reopened by path if the handle was lost;
 *  - closing a file open for writing is retried: the server keeps it locked
 *    until the CLOSE arrives;
 *  - GETSTAT: udpfsd answers -EIO for a path that is not open, so existence is
 *    checked with OPEN + CLOSE (file), then DOPEN + CLOSE (directory).
 * rename is not supported by the server (and not used by Apollo).
 *
 * Reads are served through a read-ahead buffer that grows while the access is
 * sequential (4 KiB .. 32 KiB): stdio asks for 1-4 KiB at a time, and one
 * network round trip per call would be slow. Writes are collected in a 32 KiB
 * buffer for the same reason, flushed on seek, read, close and when full.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <dirent.h>

#ifndef UDPFS_HOST
#include "saves.h"
#else
#define LOG(...) do { } while (0)
#endif
#include "udpfs_client.h"
#include "udpfs_vfs.h"

#ifndef UDPFS_HOST
int network_up(void);
int init_loading_screen(const char* msg);
void stop_loading_screen(void);
#endif

#define UDPFS_FD_BASE		0x5000
#define MAX_SLOTS			12
#define RA_MIN				4096
#define RA_MAX				32768
#define WBUF_SIZE			32768
#define RETRY_MS			250			// pause between repeated attempts
#define WRITE_BUDGET_MS		10000		// how long a write (or an open for writing) waits for the server
#define CLOSE_BUDGET_MS		5000
#define DOWN_WINDOW_MS		15000		// after a failure, the next operations fail at once for this long

typedef struct
{
	int in_use;
	int handle;				// server handle
	int flags;				// UDPFS_O_* sent to the server (never APPEND: see slot_open)
	int append;				// opened with O_APPEND: every write goes to the end of the file
	uint32_t pos;			// logical position (lseek is local)
	uint32_t size;			// 0 = unknown
	int64_t srv_pos;		// server cursor, -1 = unknown
	char path[UDPFS_MAX_PATH];

	uint8_t* rbuf;			// read-ahead buffer (RA_MAX)
	uint32_t rstart;		// file offset of rbuf[0] (a multiple of 512)
	int rn;					// valid bytes in rbuf, -1 = empty
	uint32_t rreq;			// bytes requested for it (rn < rreq: end of file)
	uint32_t ra;			// next read-ahead size
	uint32_t last_end;		// where the last read ended

	uint8_t* wbuf;			// write buffer (WBUF_SIZE)
	uint32_t wlen;
	uint32_t wpos;
} slot_t;

typedef struct udir
{
	struct udir* next;
	int handle;
	struct dirent ent;
} udir_t;

static slot_t slots[MAX_SLOTS];
static udir_t* dir_list;			// open folders (allocated one by one)

// ---------------------------------------------------------------- helpers

int udpfs_vfs_is_path(const char* path)
{
	return path && strncmp(path, UDPFS_VFS_PREFIX, sizeof(UDPFS_VFS_PREFIX) - 1) == 0;
}

// "udpfs:/PS2/SAVEDATA/" -> "/PS2/SAVEDATA" (no trailing slash; "/" stays)
static int to_server_path(const char* name, char* out)
{
	size_t n;

	name += sizeof(UDPFS_VFS_PREFIX) - 1;
	while (name[0] == '/' && name[1] == '/')
		name++;

	if (strlen(name) + 2 > UDPFS_MAX_PATH)
	{
		errno = ENAMETOOLONG;
		return -1;
	}

	out[0] = 0;
	if (name[0] != '/')
		strcpy(out, "/");
	strcat(out, name);

	n = strlen(out);
	while (n > 1 && out[n - 1] == '/')
		out[--n] = 0;

	return 0;
}

// server result -> errno
// Network state. When the server stops answering, the first operation waits
// (WRITE_BUDGET_MS), the following ones fail at once: a copy of many files
// must not wait for each one in turn.
static int g_down;
static uint32_t g_down_until;

static int net_is_down(void)
{
	return g_down && (int32_t) (udpfs_client_ticks_ms() - g_down_until) < 0;
}

static void net_mark_down(void)
{
	g_down = 1;
	g_down_until = udpfs_client_ticks_ms() + DOWN_WINDOW_MS;
}

static void net_mark_up(void)
{
	g_down = 0;
}

static int fail(int r)
{
	if (r == UDPFS_E_NET || r == -1)
		errno = EIO;
	else if (r < 0 && r > -200)
		errno = -r;
	else
		errno = EIO;

	return -1;
}

static void retry_pause(void)
{
	usleep(RETRY_MS * 1000);
}

// PS2 time (JST): 0, sec, min, hour, day, month, year(16 bits) -> seconds since 1970 (UTC)
static time_t ps2_time(const uint8_t* t)
{
	int year = t[6] | (t[7] << 8), mon = t[5], day = t[4];
	long y, era, yoe, doy, doe, days;

	if (year < 1970 || mon < 1 || mon > 12 || day < 1)
		return 0;

	y = year - (mon <= 2);
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = y - era * 400;
	doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	days = era * 146097 + doe - 719468;

	return (time_t) (days * 86400 + t[3] * 3600 + t[2] * 60 + t[1] - 9 * 3600);
}

static void fill_stat(struct stat* st, const udpfs_stat_t* s)
{
	int is_dir = (s->mode & UDPFS_S_IFDIR) != 0;

	memset(st, 0, sizeof(struct stat));
	st->st_mode = is_dir ? (S_IFDIR | 0777) : (S_IFREG | 0666);
	st->st_nlink = 1;
	st->st_size = is_dir ? 0 : (off_t) s->size;
	st->st_mtime = ps2_time(s->mtime);
	st->st_atime = ps2_time(s->atime);
	st->st_ctime = ps2_time(s->ctime);
	if (!st->st_atime)
		st->st_atime = st->st_mtime;
	if (!st->st_ctime)
		st->st_ctime = st->st_mtime;
}

// ---------------------------------------------------------------- connection

#ifndef UDPFS_HOST
static uint32_t parse_ip(const char* s)
{
	unsigned a, b, c, d;

	if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
		return 0;

	return (a << 24) | (b << 16) | (c << 8) | d;
}

// UDPFSCONFIG.DAT: the server IP, in SYS-CONF of memory card 1, then 2. 0 = look it up by broadcast.
static uint32_t read_config_ip(void)
{
	static const char* const paths[] = {
		"mc0:/SYS-CONF/UDPFSCONFIG.DAT",
		"mc1:/SYS-CONF/UDPFSCONFIG.DAT",
	};

	for (int i = 0; i < 2; i++)
	{
		char line[64];
		FILE* f = fopen(paths[i], "r");
		uint32_t ip = 0;

		if (f == NULL)
			continue;

		if (fgets(line, sizeof(line), f))
			ip = parse_ip(line);
		fclose(f);

		LOG("UDPFS config %s: %s", paths[i], ip ? "ok" : "no valid IP");
		if (ip)
			return ip;
	}

	LOG("UDPFS config not found in SYS-CONF: broadcast");
	return 0;
}

int udpfs_vfs_connect(void)
{
	int own_screen, ok;

	// a new copy/export (or a reconnect) shouldn't fail at once because an
	// earlier operation marked the network down
	if (udpfs_client_is_ready())
	{
		net_mark_up();
		return 1;
	}

	if (network_up() != 1)
		return 0;

	own_screen = init_loading_screen("Looking for the UDPFS server...");

	udpfs_client_set_server_ip(read_config_ip());
	ok = (udpfs_client_init() == 0);

	if (own_screen)
		stop_loading_screen();

	if (ok)
		net_mark_up();

	LOG("UDPFS server %s", ok ? "found" : "not found");
	return ok;
}
#endif

int udpfs_vfs_connected(void)
{
	return udpfs_client_is_ready();
}

// ---------------------------------------------------------------- slots

static slot_t* slot_alloc(void)
{
	for (int i = 0; i < MAX_SLOTS; i++)
		if (!slots[i].in_use)
		{
			memset(&slots[i], 0, sizeof(slot_t));
			slots[i].in_use = 1;
			slots[i].rn = -1;
			slots[i].srv_pos = 0;
			slots[i].ra = RA_MIN;
			return &slots[i];
		}

	errno = EMFILE;
	return NULL;
}

static void slot_free(slot_t* s)
{
	free(s->rbuf);
	free(s->wbuf);
	memset(s, 0, sizeof(slot_t));
}

static int is_write(const slot_t* s)
{
	return (s->flags & UDPFS_O_ACCMODE) != UDPFS_O_RDONLY;
}

// Reopens the file after a server restart (the old handle is gone). A file
// being read must be the same size; a file being written may differ (the last
// group may not have reached the server).
static int slot_reopen(slot_t* s)
{
	udpfs_stat_t st;
	int h = udpfs_client_open_ex(s->path, s->flags & ~(UDPFS_O_CREAT | UDPFS_O_TRUNC), 0, &st);

	if (h < 0)
		return -1;

	// (s->size 0 = unknown or empty at open; 0xFFFFFFFF = 4 GiB or more: not compared)
	if (!is_write(s) && s->size && s->size != 0xFFFFFFFFu && (st.hisize || st.size != s->size))
	{
		udpfs_client_close(h);
		return -1;
	}

	s->handle = h;
	s->srv_pos = 0;
	return 0;
}

// BREAD, reopening once if the server answers that the handle is not valid
static int slot_bread(slot_t* s, uint32_t sector, uint32_t count, void* buf)
{
	int n;

	if (net_is_down())
	{
		errno = EIO;
		return -1;
	}

	n = udpfs_client_bread(s->handle, sector, count, buf);

	s->srv_pos = -1;	// BREAD doesn't say where the server cursor ends up
	if (n < 0)
		LOG("UDPFS read: error %d at sector %u (%s)", n, (unsigned) sector, s->path);
	if (n == -1)
		net_mark_down();
	else if (n >= 0)
		net_mark_up();
	if (n == -2 && slot_reopen(s) == 0)
	{
		n = udpfs_client_bread(s->handle, sector, count, buf);
		s->srv_pos = -1;	// slot_reopen() left it at 0
	}

	if (n < 0)
		errno = EIO;

	return n;
}

// ---------------------------------------------------------------- read

/*
 * Up to 'size' bytes from 'pos' into 'out'; returns the bytes read (0 at the
 * end of the file), -1 on error with nothing read. Whole sectors go straight
 * to the caller's buffer; the rest through the read-ahead buffer.
 */
static int slot_read_at(slot_t* s, uint32_t pos, uint8_t* out, int size)
{
	int total = 0;

	while (total < size)
	{
		int left = size - total;

		// from the read-ahead buffer
		if (s->rn >= 0 && pos >= s->rstart && pos < s->rstart + (uint32_t) s->rn)
		{
			uint32_t off = pos - s->rstart;
			int take = s->rn - (int) off;

			if (take > left)
				take = left;
			memcpy(out + total, s->rbuf + off, take);
			total += take;
			pos += take;
			continue;
		}

		// past the end of a buffer that came back short = end of file
		if (s->rn >= 0 && (uint32_t) s->rn < s->rreq && pos >= s->rstart + (uint32_t) s->rn)
			break;

		if ((pos & 511) == 0 && left >= 512)
		{
			// sectors straight to the caller
			int mid = left & ~511, n;

			if (mid > 65536)
				mid = 65536;
			if ((n = slot_bread(s, pos >> 9, mid >> 9, out + total)) < 0)
				return total ? total : -1;
			total += n;
			pos += n;
			if (n < mid)
				break;
			continue;
		}

		// fill the read-ahead buffer from the sector of 'pos'
		{
			uint32_t want = (pos == s->last_end && pos) ? s->ra * 2 : RA_MIN;
			int n;

			if (want > RA_MAX)
				want = RA_MAX;
			if (s->rbuf == NULL && (s->rbuf = malloc(RA_MAX)) == NULL)
			{
				errno = ENOMEM;
				return total ? total : -1;
			}

			s->rn = -1;		// the buffer is being replaced
			if ((n = slot_bread(s, pos >> 9, want >> 9, s->rbuf)) < 0)
				return total ? total : -1;

			s->rstart = pos & ~511u;
			s->rn = n;
			s->rreq = want;
			s->ra = want;
		}
	}

	s->last_end = pos;
	return total;
}

// ---------------------------------------------------------------- write

// One attempt: puts the server cursor where the file position is, then writes.
// Returns the bytes written (> 0), 0, UDPFS_E_NET if the network failed, or
// -EIO if the server refused (it no longer knows the handle).
static int write_once(slot_t* s, uint32_t pos, const uint8_t* buf, int left)
{
	uint64_t p;
	int r;

	if (s->srv_pos != (int64_t) pos)
		r = udpfs_client_lseek(s->handle, (int64_t) pos, 0, &p);
	else
		r = 0, p = pos;

	if (r != 0)
		return (r == UDPFS_E_NET) ? UDPFS_E_NET : -EIO;
	s->srv_pos = (int64_t) p;

	// The cursor is only known if the whole write was acknowledged: after a partial
	// result the last group may have been written anyway (its WRITE_DONE got lost)
	r = udpfs_client_write(s->handle, buf, (uint32_t) left);
	s->srv_pos = (r == left) ? (int64_t) p + r : -1;

	return r;
}

// Writes everything, repeating on network errors. Returns the bytes written
// (fewer if the retries ran out), or -1 (errno set) if nothing was.
static int write_all(slot_t* s, uint32_t pos, const uint8_t* buf, int size)
{
	int total = 0, reopens = 0, need_reopen = 0, r = 0;
	uint32_t since = udpfs_client_ticks_ms();		// last time something got through

	if (net_is_down())
	{
		errno = EIO;
		return -1;
	}

	while (total < size)
	{
		if (need_reopen)
		{
			if (slot_reopen(s) == 0)
				need_reopen = 0;
			else if (udpfs_client_ticks_ms() - since > WRITE_BUDGET_MS)
			{
				r = UDPFS_E_NET;
				break;
			}
			else
			{
				retry_pause();
				continue;
			}
		}

		r = write_once(s, pos + total, buf + total, size - total);
		if (r > 0)
		{
			total += r;
			since = udpfs_client_ticks_ms();
			net_mark_up();
			continue;
		}
		if (r == 0)
			break;

		if (r == UDPFS_E_NET)
		{
			LOG("UDPFS write: no reply, waiting (%s)", s->path);
			if (udpfs_client_ticks_ms() - since > WRITE_BUDGET_MS)
				break;
			retry_pause();
		}
		else if (r == -EIO || r == -EINVAL)
		{
			if (reopens++ >= 3)
				break;
			need_reopen = 1;
		}
		else
			break;		// a real server error (disk full, ...)
	}

	if (r == UDPFS_E_NET)
		net_mark_down();

	if (total > 0)
		return total;

	return fail(r == 0 ? -EIO : r);
}

static int slot_flush(slot_t* s)
{
	int n;

	if (!s->wlen)
		return 0;

	n = write_all(s, s->wpos, s->wbuf, (int) s->wlen);
	if (n != (int) s->wlen)
	{
		// keep the rest: a later flush (or the close) tries again and reports the error
		if (n > 0)
		{
			memmove(s->wbuf, s->wbuf + n, s->wlen - (uint32_t) n);
			s->wpos += (uint32_t) n;
			s->wlen -= (uint32_t) n;
		}
		if (n >= 0)
			errno = EIO;
		return -1;
	}

	s->wlen = 0;
	return 0;
}

static ssize_t slot_write(slot_t* s, const uint8_t* buf, size_t n)
{
	if (!is_write(s))
	{
		errno = EBADF;
		return -1;
	}
	if (n == 0)
		return 0;

	s->rn = -1;			// the read buffer may now be stale

	// O_APPEND is done here, not by the server: the end of the file is found once
	// (at open) and the data is written at that fixed offset, so a repeated group
	// can't be added twice
	if (s->append)
		s->pos = s->size;

	// continues the buffered data?
	if (s->wlen && s->pos != s->wpos + s->wlen && slot_flush(s) != 0)
		return -1;

	if (n >= WBUF_SIZE)
	{
		int w;

		if (slot_flush(s) != 0)
			return -1;
		if ((w = write_all(s, s->pos, buf, (int) n)) <= 0)
			return -1;
		s->pos += w;
		if (s->pos > s->size)
			s->size = s->pos;
		return w;
	}

	if (s->wbuf == NULL && (s->wbuf = malloc(WBUF_SIZE)) == NULL)
	{
		errno = ENOMEM;
		return -1;
	}

	if (s->wlen + n > WBUF_SIZE && slot_flush(s) != 0)
		return -1;

	if (s->wlen == 0)
		s->wpos = s->pos;
	memcpy(s->wbuf + s->wlen, buf, n);
	s->wlen += (uint32_t) n;
	s->pos += (uint32_t) n;
	if (s->pos > s->size)
		s->size = s->pos;

	if (s->wlen >= WBUF_SIZE && slot_flush(s) != 0)
		return -1;

	return (ssize_t) n;
}

// ---------------------------------------------------------------- open / close / seek

static int flags_from_fopen(const char* mode)
{
	int plus = (strchr(mode, '+') != NULL);

	switch (mode[0])
	{
	case 'r': return plus ? UDPFS_O_RDWR : UDPFS_O_RDONLY;
	case 'w': return (plus ? UDPFS_O_RDWR : UDPFS_O_WRONLY) | UDPFS_O_CREAT | UDPFS_O_TRUNC;
	case 'a': return (plus ? UDPFS_O_RDWR : UDPFS_O_WRONLY) | UDPFS_O_CREAT | UDPFS_O_APPEND;
	}
	return UDPFS_O_RDONLY;
}

static int flags_from_posix(int f)
{
	int u;

	switch (f & O_ACCMODE)
	{
	case O_WRONLY: u = UDPFS_O_WRONLY; break;
	case O_RDWR: u = UDPFS_O_RDWR; break;
	default: u = UDPFS_O_RDONLY; break;
	}
	if (f & O_CREAT) u |= UDPFS_O_CREAT;
	if (f & O_TRUNC) u |= UDPFS_O_TRUNC;
	if (f & O_APPEND) u |= UDPFS_O_APPEND;
	return u;
}

static int slot_close(slot_t* s);

static slot_t* slot_open(const char* name, int flags)
{
	char path[UDPFS_MAX_PATH];
	udpfs_stat_t st;
	slot_t* s;
	int h;

	if (to_server_path(name, path) != 0)
		return NULL;

	int append = (flags & UDPFS_O_APPEND) != 0;

	flags &= ~UDPFS_O_APPEND;
	if (net_is_down())
	{
		errno = EIO;
		return NULL;
	}

	h = udpfs_client_open_ex(path, flags, 0, &st);

	// A network error is not "can't open": opening for writing creates or
	// truncates the file, so wait for the server before giving up. Reading fails at once.
	if (h == UDPFS_E_NET && (flags & UDPFS_O_ACCMODE) != UDPFS_O_RDONLY)
	{
		uint32_t t0 = udpfs_client_ticks_ms();

		while (h == UDPFS_E_NET && udpfs_client_ticks_ms() - t0 < WRITE_BUDGET_MS)
		{
			retry_pause();
			h = udpfs_client_open_ex(path, flags, 0, &st);
		}
	}

	if (h == UDPFS_E_NET)
		net_mark_down();
	else
		net_mark_up();

	if (h < 0)
	{
		fail(h);
		return NULL;
	}

	if ((s = slot_alloc()) == NULL)
	{
		udpfs_client_close(h);
		return NULL;
	}

	s->handle = h;
	s->flags = flags;
	s->append = append;
	s->size = (st.hisize == 0) ? st.size : 0xFFFFFFFFu;
	s->srv_pos = 0;
	strcpy(s->path, path);

	if (append)
	{
		if (st.hisize)		// the end of the file is beyond 4 GiB
		{
			slot_close(s);
			errno = EFBIG;
			return NULL;
		}
		s->pos = s->size;
	}

	return s;
}

static int slot_close(slot_t* s)
{
	int r = slot_flush(s), c;

	// The server must see the CLOSE before the next OPEN of the same file (it
	// refuses a read open on a file still open for writing)
	uint32_t t0 = udpfs_client_ticks_ms();

	for (;;)
	{
		c = udpfs_client_close(s->handle);
		if (c != UDPFS_E_NET || !is_write(s) || r != 0 || net_is_down() ||
			udpfs_client_ticks_ms() - t0 > CLOSE_BUDGET_MS)
			break;
		retry_pause();
	}
	if (c == UDPFS_E_NET)
		net_mark_down();

	// a file open for writing that the server never saw closed stays locked there
	if (r == 0 && c != 0 && is_write(s))
		r = fail(c);

	slot_free(s);
	return r;
}

static off_t slot_seek(slot_t* s, long long off, int whence)
{
	long long np;

	switch (whence)
	{
	case SEEK_SET: np = off; break;
	case SEEK_CUR: np = (long long) s->pos + off; break;
	case SEEK_END:
		if (s->wlen && slot_flush(s) != 0)
			return -1;
		if (s->size == 0)
		{
			udpfs_stat_t st;

			if (udpfs_client_getstat(s->path, &st) == 0)
				s->size = st.size;
		}
		np = (long long) s->size + off;
		break;
	default:
		errno = EINVAL;
		return -1;
	}

	if (np < 0 || np > 0x7FFFFFFFLL)
	{
		errno = EINVAL;
		return -1;
	}

	s->pos = (uint32_t) np;
	return (off_t) np;
}

// ---------------------------------------------------------------- FILE* (fopencookie)

static ssize_t ck_read(void* c, char* buf, size_t n)
{
	slot_t* s = c;
	int r;

	if (s->wlen && slot_flush(s) != 0)
		return -1;

	r = slot_read_at(s, s->pos, (uint8_t*) buf, (int) n);
	if (r > 0)
		s->pos += r;

	return r;
}

static ssize_t ck_write(void* c, const char* buf, size_t n)
{
	return slot_write(c, (const uint8_t*) buf, n);
}

#ifdef __LARGE64_FILES
static int ck_seek(void* c, _off64_t* off, int whence)
#else
static int ck_seek(void* c, off_t* off, int whence)
#endif
{
	off_t r = slot_seek(c, *off, whence);

	if (r < 0)
		return -1;

	*off = r;
	return 0;
}

static int ck_close(void* c)
{
	return slot_close(c);
}

FILE* udpfs_vfs_fopen(const char* path, const char* mode)
{
	cookie_io_functions_t io = { ck_read, ck_write, ck_seek, ck_close };
	slot_t* s = slot_open(path, flags_from_fopen(mode));
	FILE* fp;

	if (!s)
		return NULL;

	if ((fp = fopencookie(s, mode, io)) == NULL)
		slot_close(s);

	return fp;
}

// ---------------------------------------------------------------- descriptors

int udpfs_vfs_open(const char* path, int flags)
{
	slot_t* s = slot_open(path, flags_from_posix(flags));

	return s ? UDPFS_FD_BASE + (int) (s - slots) : -1;
}

int udpfs_vfs_is_fd(int fd)
{
	return fd >= UDPFS_FD_BASE && fd < UDPFS_FD_BASE + MAX_SLOTS;
}

static slot_t* fd_slot(int fd)
{
	slot_t* s = udpfs_vfs_is_fd(fd) ? &slots[fd - UDPFS_FD_BASE] : NULL;

	if (!s || !s->in_use)
	{
		errno = EBADF;
		return NULL;
	}
	return s;
}

ssize_t udpfs_vfs_read(int fd, void* buf, size_t n)
{
	slot_t* s = fd_slot(fd);

	return s ? ck_read(s, buf, n) : -1;
}

ssize_t udpfs_vfs_write(int fd, const void* buf, size_t n)
{
	slot_t* s = fd_slot(fd);

	return s ? slot_write(s, buf, n) : -1;
}

off_t udpfs_vfs_lseek(int fd, off_t off, int whence)
{
	slot_t* s = fd_slot(fd);

	return s ? slot_seek(s, off, whence) : -1;
}

int udpfs_vfs_close(int fd)
{
	slot_t* s = fd_slot(fd);

	return s ? (slot_close(s) == 0 ? 0 : -1) : -1;
}

// ---------------------------------------------------------------- stat / remove / mkdir

static int getstat_server(const char* path, udpfs_stat_t* st)
{
	int r = udpfs_client_getstat(path, st), h;

	if (r == 0)
		return 0;

	// udpfsd answers -EIO to a GETSTAT of a path that is not open: OPEN + CLOSE
	// (file), then DOPEN + CLOSE (directory). If both fail it is not there.
	if (r == -EIO)
	{
		if ((h = udpfs_client_open_ex(path, UDPFS_O_RDONLY, 0, st)) >= 0)
		{
			udpfs_client_close(h);
			if (!(st->mode & UDPFS_S_IFDIR))
				st->mode |= UDPFS_S_IFREG;
			return 0;
		}
		if (h != UDPFS_E_NET && (h = udpfs_client_open_ex(path, UDPFS_O_RDONLY, 1, st)) >= 0)
		{
			udpfs_client_close(h);
			st->mode |= UDPFS_S_IFDIR;
			return 0;
		}
		return (h == UDPFS_E_NET) ? UDPFS_E_NET : -ENOENT;
	}

	return r;
}

int udpfs_vfs_stat(const char* name, struct stat* out)
{
	char path[UDPFS_MAX_PATH];
	udpfs_stat_t st;
	int r;

	if (to_server_path(name, path) != 0)
		return -1;

	if (strcmp(path, "/") == 0)		// the root is answered locally
	{
		memset(out, 0, sizeof(*out));
		out->st_mode = S_IFDIR | 0777;
		return 0;
	}

	for (int i = 0; i < MAX_SLOTS; i++)
		if (slots[i].in_use && is_write(&slots[i]) && strcmp(slots[i].path, path) == 0)
		{
			memset(out, 0, sizeof(*out));
			out->st_mode = S_IFREG | 0666;
			out->st_nlink = 1;
			out->st_size = (slots[i].size == 0xFFFFFFFFu) ? 0 : (off_t) slots[i].size;
			return 0;
		}

	if ((r = getstat_server(path, &st)) != 0)
		return fail(r);

	fill_stat(out, &st);
	return 0;
}

int udpfs_vfs_remove(const char* name)
{
	char path[UDPFS_MAX_PATH];
	int r;

	if (to_server_path(name, path) != 0)
		return -1;

	if ((r = udpfs_client_remove(path)) == 0)
		return 0;

	// remove() also removes an empty directory
	if (r != UDPFS_E_NET && r != -ENOENT && udpfs_client_rmdir(path) == 0)
		return 0;

	return fail(r);
}

int udpfs_vfs_mkdir(const char* name)
{
	char path[UDPFS_MAX_PATH];
	int r;

	if (to_server_path(name, path) != 0)
		return -1;

	return ((r = udpfs_client_mkdir(path)) == 0) ? 0 : fail(r);
}

// ---------------------------------------------------------------- directories

static DIR* udpfs_opendir(const char* name)
{
	char path[UDPFS_MAX_PATH];
	udpfs_stat_t st;
	int h;

	if (to_server_path(name, path) != 0)
		return NULL;

	udir_t* u = calloc(1, sizeof(udir_t));

	if (!u)
	{
		errno = ENOMEM;
		return NULL;
	}

	if ((h = udpfs_client_open_ex(path, UDPFS_O_RDONLY, 1, &st)) < 0)
	{
		free(u);
		fail(h);
		return NULL;
	}

	u->handle = h;
	u->next = dir_list;
	dir_list = u;
	return (DIR*) u;
}

static udir_t* is_udir(DIR* d)
{
	for (udir_t* u = dir_list; u; u = u->next)
		if ((DIR*) u == d)
			return u;

	return NULL;
}

static struct dirent* udpfs_readdir(udir_t* u)
{
	char name[UDPFS_MAX_PATH];
	udpfs_stat_t st;
	int r = udpfs_client_dread(u->handle, name, sizeof(name), &st);

	if (r <= 0)
	{
		if (r < 0)
			fail(r);
		return NULL;
	}

	memset(&u->ent, 0, sizeof(u->ent));
	snprintf(u->ent.d_name, sizeof(u->ent.d_name), "%s", name);
	u->ent.d_type = (st.mode & UDPFS_S_IFDIR) ? DT_DIR : DT_REG;

	return &u->ent;
}

static int udpfs_closedir(udir_t* u)
{
	udir_t** pp = &dir_list;

	udpfs_client_close(u->handle);
	while (*pp && *pp != u)
		pp = &(*pp)->next;
	if (*pp)
		*pp = u->next;
	free(u);
	return 0;
}

#ifdef UDPFS_HOST
// host tests
DIR* udpfs_test_opendir(const char* path) { return udpfs_opendir(path); }
struct dirent* udpfs_test_readdir(DIR* d) { udir_t* u = is_udir(d); return u ? udpfs_readdir(u) : NULL; }
int udpfs_test_closedir(DIR* d) { udir_t* u = is_udir(d); return u ? udpfs_closedir(u) : -1; }
#endif

// ---------------------------------------------------------------- --wrap: calls that only we handle
// (fopen, stat, remove, unlink, chmod, mkdir, open, read, lseek and close are wrapped
// in ramcache.c, which sends udpfs: paths here)

#ifndef UDPFS_HOST
DIR* __real_opendir(const char* path);
struct dirent* __real_readdir(DIR* d);
int __real_closedir(DIR* d);
int __real_rmdir(const char* path);
ssize_t __real_write(int fd, const void* buf, size_t n);

DIR* __wrap_opendir(const char* path)
{
	return udpfs_vfs_is_path(path) ? udpfs_opendir(path) : __real_opendir(path);
}

struct dirent* __wrap_readdir(DIR* d)
{
	udir_t* u = is_udir(d);

	return u ? udpfs_readdir(u) : __real_readdir(d);
}

int __wrap_closedir(DIR* d)
{
	udir_t* u = is_udir(d);

	return u ? udpfs_closedir(u) : __real_closedir(d);
}

int __wrap_rmdir(const char* path)
{
	char p[UDPFS_MAX_PATH];
	int r;

	if (!udpfs_vfs_is_path(path))
		return __real_rmdir(path);

	if (to_server_path(path, p) != 0)
		return -1;

	return ((r = udpfs_client_rmdir(p)) == 0) ? 0 : fail(r);
}

ssize_t __wrap_write(int fd, const void* buf, size_t n)
{
	return udpfs_vfs_is_fd(fd) ? udpfs_vfs_write(fd, buf, n) : __real_write(fd, buf, n);
}
#endif
