// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
#ifndef HIRAV_HV_SYS_H
#define HIRAV_HV_SYS_H
// hv_sys.h -- the files, clock and console the game's C library stands on
// (Hira-V; not part of OpenLara). Plain C calls, implemented by hirav/sys.cpp
// (freestanding, over libu: the game's own units are hosted, against newlib's
// headers, and cannot include libu). As DXX-Rebirth's (DXX-Rebirth/hirav/hv_sys.h).
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// open flags (Hira-V's, which are Linux's values)
#define HV_O_RDONLY    0x00000u
#define HV_O_WRONLY    0x00001u
#define HV_O_RDWR      0x00002u
#define HV_O_CREAT     0x00040u
#define HV_O_TRUNC     0x00200u
#define HV_O_APPEND    0x00400u
#define HV_O_DIRECTORY 0x10000u   // for hv_readdir

#define HV_SEEK_SET 0
#define HV_SEEK_CUR 1
#define HV_SEEK_END 2

typedef struct hv_stat {
	uint32_t size;      // bytes; 0 for a directory
	int      is_dir;
	int      read_only;
	int64_t  mtime;     // seconds since 1970; 0 if not known
} hv_stat;

int      hv_open(const char *path, unsigned flags);          // fd | negative
int      hv_read(int fd, void *buf, unsigned n);             // bytes | negative
int      hv_write(int fd, const void *buf, unsigned n);
int64_t  hv_seek(int fd, int64_t off, int whence);           // new offset | negative
int      hv_close(int fd);
int      hv_stat_path(const char *path, hv_stat *st);        // 0 | negative
// the next entry of a directory opened with HV_O_DIRECTORY: 1 (name, NUL-
// terminated, and *is_dir), 0 at the end, negative on an error. Never "." or "..".
int      hv_readdir(int fd, char *name, unsigned cap, int *is_dir);
int      hv_mkdir(const char *path);
int      hv_unlink(const char *path);
int      hv_rename(const char *from, const char *to);

uint64_t hv_time_us(void);              // a monotonic clock
int64_t  hv_time_local(void);           // seconds since 1970, local; 0 if not set
void     hv_log(const char *line);      // one line to the console (no newline)
__attribute__((noreturn)) void hv_exit(int code);

#ifdef __cplusplus
}
#endif

#endif
