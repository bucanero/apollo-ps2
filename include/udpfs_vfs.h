#ifndef __UDPFS_VFS_H__
#define __UDPFS_VFS_H__

#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>

/*
 * "udpfs:/" paths: files on a UDPFS server (see source/udpfs_vfs.c).
 * udpfs:/PS2/SAVEDATA/ is /PS2/SAVEDATA/ in the server's shared folder.
 */
#define UDPFS_VFS_PREFIX	"udpfs:"
#define UDPFS_PATH		"udpfs:/"

/* 1 if 'path' is a udpfs: path */
int udpfs_vfs_is_path(const char* path);

/*
 * Brings the network up (if needed) and finds the server. The server IP is
 * read from mc0:/SYS-CONF/UDPFSCONFIG.DAT (then mc1:) ("192.168.1.30"); if
 * the file is missing, the server is looked up with a broadcast.
 * Returns 1 if the server answered.
 */
int udpfs_vfs_connect(void);

/* 1 if a server session is established (nothing is sent) */
int udpfs_vfs_connected(void);

/* The same operations as libc, for udpfs: paths and descriptors. They are called
 * from the --wrap functions (see ramcache.c and udpfs_vfs.c). */
FILE* udpfs_vfs_fopen(const char* path, const char* mode);
int udpfs_vfs_stat(const char* path, struct stat* st);
int udpfs_vfs_remove(const char* path);
int udpfs_vfs_mkdir(const char* path);

int udpfs_vfs_open(const char* path, int flags);
int udpfs_vfs_is_fd(int fd);
ssize_t udpfs_vfs_read(int fd, void* buf, size_t n);
ssize_t udpfs_vfs_write(int fd, const void* buf, size_t n);
off_t udpfs_vfs_lseek(int fd, off_t off, int whence);
int udpfs_vfs_close(int fd);

#endif
