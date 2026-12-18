/*
 * UDPFS client for the EE, over the lwIP sockets Apollo already uses.
 *
 * Port of the IOP client of the UDPFS Assault module (net_udpfs_client.c,
 * Okeanos, AFL 2.0), itself derived from the UDPFS/UDPRDMA protocol of
 * Neutrino (ps2max32, AFL 3.0). The protocol layer is the same; the SMAP FIFO
 * and the IOP receive handler are replaced by blocking UDP sockets, so no IOP
 * module is needed and the network stack of http.c (DEV9 + NETMAN + SMAP +
 * ps2ip) is shared with the online database.
 *
 * Requests are serialized (one at a time) and use static buffers.
 * Server addresses are in host byte order: IP 192.168.1.30 = 0xC0A8011E.
 */

#ifndef UDPFS_CLIENT_H
#define UDPFS_CLIENT_H

#include <stdint.h>

#define UDPFS_PORT        0xF5F6

/* Size of a path buffer, terminating NUL included (paths up to 255 chars). */
#define UDPFS_MAX_PATH    256

/* Network error / no usable reply (as opposed to -errno from the server). */
#define UDPFS_E_NET  (-1000)

/* FIO open flags understood by the server. */
#define UDPFS_O_RDONLY  0x0001
#define UDPFS_O_WRONLY  0x0002
#define UDPFS_O_RDWR    0x0003
#define UDPFS_O_ACCMODE 0x0003
#define UDPFS_O_APPEND  0x0100
#define UDPFS_O_CREAT   0x0200
#define UDPFS_O_TRUNC   0x0400

/* Server modes in a stat. */
#define UDPFS_S_IFDIR   0x1000
#define UDPFS_S_IFREG   0x2000

typedef struct {
    uint32_t mode;
    uint32_t attr;
    uint32_t size;
    uint32_t hisize;
    uint8_t  ctime[8];
    uint8_t  atime[8];
    uint8_t  mtime[8];
} udpfs_stat_t;

/* Fixed server IP (0 = look the server up with a broadcast DISCOVERY).
 * Call before udpfs_client_init. */
void udpfs_client_set_server_ip(uint32_t ip);

/* Creates the socket and looks the server up (DISCOVERY/INFORM, up to ~3 s).
 * Returns 0 if the server answered, -1 if not: the client stays usable and
 * retries the discovery on the next request (at most every few seconds).
 * Needs the network to be up (network_up() in http.c). */
int udpfs_client_init(void);

/* Closes the socket and forgets the session. */
void udpfs_client_shutdown(void);

/* 1 if a server session is established. */
int udpfs_client_is_ready(void);

/* Milliseconds from a clock that keeps running (wraps around) */
uint32_t udpfs_client_ticks_ms(void);

/* Server address in use (host order), 0 if unknown. */
uint32_t udpfs_client_server_ip(void);

/* Stat of a path. 0 = exists, <0 = -errno from the server or UDPFS_E_NET.
 * The Go server (udpfsd) answers -EIO for a path that is not open: the
 * caller falls back to OPEN/DOPEN + CLOSE. */
int udpfs_client_getstat(const char *path, udpfs_stat_t *st);

/* OPEN / DOPEN (is_dir=1). Returns the server handle (>= 0), -errno if the
 * server refused, or UDPFS_E_NET. st (optional) receives the OPEN_REPLY stat. */
int udpfs_client_open_ex(const char *path, int flags, int is_dir, udpfs_stat_t *st);

/* BREAD: 'count' 512-byte sectors from 'sector' into 'buffer' (any alignment).
 * Returns the bytes read (fewer at end of file), -1 if the server does not
 * answer, -2 if it answers with an error (handle no longer valid after a
 * server restart: the caller reopens the file). */
int udpfs_client_bread(int handle, uint32_t sector, uint32_t count, void *buffer);

/* Next directory entry: 1 = entry, 0 = end, -errno, UDPFS_E_NET. */
int udpfs_client_dread(int handle, char *name, int name_size, udpfs_stat_t *st);

/* Server file cursor (whence 0/1/2). Returns 0 (new position in *pos),
 * -1 if the server refused, UDPFS_E_NET. */
int udpfs_client_lseek(int handle, int64_t offset, int whence, uint64_t *pos);

/* Writes 'size' bytes at the SERVER cursor. Returns the bytes written
 * (possibly fewer), -errno from the server, or UDPFS_E_NET. */
int udpfs_client_write(int handle, const void *data, uint32_t size);

/* MKDIR / REMOVE / RMDIR: 0, -errno from the server, or UDPFS_E_NET. */
int udpfs_client_mkdir(const char *path);
int udpfs_client_remove(const char *path);
int udpfs_client_rmdir(const char *path);

/* CLOSE: 0, -errno from the server, or UDPFS_E_NET if it does not answer. */
int udpfs_client_close(int handle);

#ifdef UDPFS_HOST
/* Host tests: local port of the client and discovery port of the server. */
void udpfs_client_test_ports(uint16_t local_port, uint16_t disc_port);
#endif

#endif /* UDPFS_CLIENT_H */
