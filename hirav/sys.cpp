// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// sys.cpp -- hirav/hv_sys.h over Hira-V's calls, for the game's C library
// (Hira-V; not part of OpenLara). The game is hosted, built against newlib's
// headers, and cannot include libu; this unit is built freestanding, as the
// app is, and gives it plain C calls. As DXX-Rebirth's (DXX-Rebirth/hirav/sys.cpp).
#include "libu.hpp"
#include "hv_sys.h"

using namespace u;

extern "C" {

int hv_open(const char *path, unsigned flags) { return open(ustr(path), flags); }
int hv_read(int fd, void *buf, unsigned n) { return read(fd, buf, n); }
int hv_write(int fd, const void *buf, unsigned n) { return write(fd, buf, n); }
int64_t hv_seek(int fd, int64_t off, int whence) { return lseek(fd, off, u32(whence)); }
int hv_close(int fd) { return close(fd); }
int hv_mkdir(const char *path) { return mkdir(ustr(path)); }
int hv_unlink(const char *path) { return unlink(ustr(path)); }
int hv_rename(const char *from, const char *to) { return rename(ustr(from), ustr(to)); }

// FAT's date and time to seconds since 1970 (local, as the volume keeps them)
static int64_t fat_time(u16 d, u16 t)
{
	if (!d)
		return 0;
	const i32 y = 1980 + (d >> 9), m = (d >> 5) & 15, day = d & 31;
	// days from civil (Howard Hinnant's algorithm)
	const i32 yy = y - (m <= 2);
	const i32 era = yy / 400;
	const u32 yoe = u32(yy - era * 400);
	const u32 doy = u32((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1);
	const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	const int64_t days = int64_t(era) * 146097 + int64_t(doe) - 719468;
	return days * 86400 + (t >> 11) * 3600 + ((t >> 5) & 63) * 60 + (t & 31) * 2;
}

int hv_stat_path(const char *path, hv_stat *out)
{
	usys::Stat st{};
	const i32 r = stat(ustr(path), &st);
	if (r < 0)
		return r;
	out->is_dir = (st.attr & usys::ATTR_DIR) != 0;
	out->size = out->is_dir ? 0 : st.size;
	out->read_only = (st.attr & usys::ATTR_RDONLY) != 0;
	out->mtime = fat_time(st.fdate, st.ftime);
	return 0;
}

int hv_readdir(int fd, char *name, unsigned cap, int *is_dir)
{
	for (;;)
	{
		usys::Stat st{};
		ustr n;
		const i32 r = readdir(fd, &st, n);
		if (r <= 0)
			return r;
		if (n == ustr(".") || n == ustr(".."))
			continue;
		if (!cap)
			return -1;
		name[n.copy_to(name, cap - 1)] = 0;
		*is_dir = (st.attr & usys::ATTR_DIR) != 0;
		return 1;
	}
}

uint64_t hv_time_us(void)
{
	const Clock c = clock();
	return c.per_us ? c.ticks / c.per_us : 0;
}

// Seconds since 1970 in local time; 0 if the clock is not set.
int64_t hv_time_local(void)
{
	usys::TimeInfo t{};
	if (time_get(&t) < 0 || !t.set)
		return 0;
	return int64_t(i32(t.utc) + t.offset_s);
}

void hv_log(const char *line) { Line().s(line).out(); }

[[noreturn]] void hv_exit(int code) { exit(code); }

}  // extern "C"
