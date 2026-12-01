// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// compat.cpp -- the C library OpenLara calls, for Hira-V (Hira-V; not part of
// OpenLara).
//
// The game is hosted C++, compiled against newlib's HEADERS with newlib not
// linked (its code addresses its data absolutely, which a program the loader
// moves cannot have -- DXX-Rebirth, QuickNES and FrodoC64 found the same). libu has
// the heap, mem*, operator new/delete and __cxa_pure_virtual; <math.h> is
// umath's. What is left is here -- most of it DXX-Rebirth's (DXX-Rebirth/hirav/compat.cpp),
// with stdio's FILE made real, since OpenLara reads its levels, music and
// saved games through fopen:
//
//   - stdio: the console (printf, puts: hirav/sys.cpp's hv_log), and FILE over
//     Hira-V's files (fopen/fread/fwrite/fseek/ftell/fclose/feof), each FILE
//     with a read buffer of its own: the game reads a level a few bytes at a
//     time between its own buffered reads, and a call into the kernel for each
//     would cost more than the bytes.
//   - vsnprintf with what the game's formats use, sscanf.
//   - <string.h>, <ctype.h>, <stdlib.h> (strtol, strtod, qsort, rand), <time.h>.
//
// Built with -fno-builtin, so these loops stay loops rather than becoming
// calls to themselves.
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include "hv_sys.h"
#include "plat.h"

[[noreturn]] static void fatal(const char *what)
{
	hv_log(what);
	hv_exit(1);
}

extern "C" {

/*
 *  errno, assert, exit, the reentrancy structure stdout lives in
 */

static int s_errno;
int *__errno(void) { return &s_errno; }

void __assert_func(const char *file, int line, const char *func, const char *expr)
{
	char buf[192];
	snprintf(buf, sizeof buf, "openlara: assertion failed: %s (%s:%d, %s)", expr, file, line, func ? func : "");
	fatal(buf);
}

void abort(void) { fatal("openlara: abort()"); }
void exit(int code) { hv_exit(code); }

// stdout is _impure_ptr->_stdout: there must be one, though nothing here
// reads it (printf goes to the console whatever FILE it names).
static struct _reent s_reent;
struct _reent *_impure_ptr = &s_reent;

/*
 *  stdio: the console
 */

// The game's formats: %d %i %u %x %X %c %s %p %f %%, the '-' '+' ' ' '#' '0'
// flags, a width and a precision (either may be '*'), and the hh/h/l/ll/z
// length modifiers.
int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap)
{
	size_t n = 0;
	auto put = [&](char c) { if (n + 1 < cap) out[n] = c; ++n; };
	for (; *fmt; ++fmt)
	{
		if (*fmt != '%') { put(*fmt); continue; }
		++fmt;
		bool left = false, zero = false, plus = false, space = false, alt = false;
		for (;; ++fmt)
		{
			if (*fmt == '-') left = true;
			else if (*fmt == '0') zero = true;
			else if (*fmt == '+') plus = true;
			else if (*fmt == ' ') space = true;
			else if (*fmt == '#') alt = true;
			else break;
		}
		int width = 0, prec = -1;
		if (*fmt == '*') { width = va_arg(ap, int); if (width < 0) { left = true; width = -width; } ++fmt; }
		else while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
		if (*fmt == '.')
		{
			prec = 0;
			++fmt;
			if (*fmt == '*') { prec = va_arg(ap, int); ++fmt; }
			else while (isdigit((unsigned char)*fmt)) prec = prec * 10 + (*fmt++ - '0');
		}
		int lng = 0;
		while (*fmt == 'l' || *fmt == 'z' || *fmt == 'h' || *fmt == 'j' || *fmt == 't') { if (*fmt == 'l' || *fmt == 'j') ++lng; ++fmt; }
		char tmp[48];
		const char *s = tmp;
		size_t len = 0;
		const char conv = *fmt;
		if (conv == '%') { put('%'); continue; }
		if (conv == 'c') { tmp[0] = char(va_arg(ap, int)); len = 1; }
		else if (conv == 's')
		{
			s = va_arg(ap, const char *);
			if (!s) s = "(null)";
			len = strlen(s);
			if (prec >= 0 && size_t(prec) < len) len = size_t(prec);
		}
		else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'p')
		{
			unsigned long long v;
			bool neg = false;
			if (conv == 'p') { v = uintptr_t(va_arg(ap, void *)); alt = true; }
			else if (conv == 'd' || conv == 'i')
			{
				const long long x = lng >= 2 ? va_arg(ap, long long) : lng ? va_arg(ap, long) : va_arg(ap, int);
				neg = x < 0;
				v = neg ? 0ull - (unsigned long long)x : (unsigned long long)x;
			}
			else
				v = lng >= 2 ? va_arg(ap, unsigned long long) : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
			const unsigned base = (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : 10;
			const char *digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
			char rev[24];
			size_t k = 0;
			if (v || prec != 0)
				do { rev[k++] = digits[v % base]; v /= base; } while (v);
			if (neg) tmp[len++] = '-';
			else if (plus && (conv == 'd' || conv == 'i')) tmp[len++] = '+';
			else if (space && (conv == 'd' || conv == 'i')) tmp[len++] = ' ';
			if (alt && base == 16 && k) { tmp[len++] = '0'; tmp[len++] = conv == 'X' ? 'X' : 'x'; }
			for (int z = int(k); z < prec; ++z) tmp[len++] = '0';
			if (zero && !left && prec < 0) while (len + k < size_t(width)) tmp[len++] = '0';
			while (k) tmp[len++] = rev[--k];
		}
		else if (conv == 'f' || conv == 'F' || conv == 'g' || conv == 'e')
		{
			// fixed point, rounded half away from zero at the precision
			double v = va_arg(ap, double);
			if (prec < 0) prec = 6;
			if (prec > 9) prec = 9;
			if (v < 0) { tmp[len++] = '-'; v = -v; }
			else if (plus) tmp[len++] = '+';
			double scale = 1;
			for (int i = 0; i < prec; ++i) scale *= 10;
			unsigned long long fixed = (unsigned long long)(v * scale + 0.5);
			const unsigned long long ip = fixed / (unsigned long long)scale, fp = fixed % (unsigned long long)scale;
			char rev[24];
			size_t k = 0;
			unsigned long long w = ip;
			do { rev[k++] = char('0' + w % 10); w /= 10; } while (w);
			if (zero && !left) while (len + k + (prec ? prec + 1 : 0) < size_t(width)) tmp[len++] = '0';
			while (k) tmp[len++] = rev[--k];
			if (prec)
			{
				tmp[len++] = '.';
				unsigned long long d = (unsigned long long)scale / 10;
				for (int i = 0; i < prec; ++i, d /= 10) tmp[len++] = char('0' + (fp / (d ? d : 1)) % 10);
			}
		}
		else { put('%'); if (conv) put(conv); else break; continue; }
		if (!left) for (size_t i = len; i < size_t(width); ++i) put(' ');
		for (size_t i = 0; i < len; ++i) put(s[i]);
		if (left) for (size_t i = len; i < size_t(width); ++i) put(' ');
	}
	if (cap) out[n < cap ? n : cap - 1] = 0;
	return int(n);
}

int snprintf(char *out, size_t cap, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(out, cap, fmt, ap);
	va_end(ap);
	return n;
}

int sprintf(char *out, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(out, size_t(-1) / 2, fmt, ap);
	va_end(ap);
	return n;
}

// A line at a time to the console: what is printed is kept until its newline.
static char s_line[256];
static size_t s_line_len;

static void console_put(const char *s, size_t n)
{
	for (size_t i = 0; i < n; ++i)
	{
		if (s[i] == '\n' || s_line_len + 1 >= sizeof s_line)
		{
			s_line[s_line_len] = 0;
			if (s_line_len)
				hv_log(s_line);
			s_line_len = 0;
			if (s[i] == '\n')
				continue;
		}
		s_line[s_line_len++] = s[i];
	}
}

int vprintf(const char *fmt, va_list ap)
{
	char buf[512];
	const int n = vsnprintf(buf, sizeof buf, fmt, ap);
	console_put(buf, strlen(buf));
	return n;
}

int printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

int fprintf(FILE *f, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char buf[512];
	const int n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	fputs(buf, f);
	return n;
}

/*
 *  stdio's files, over Hira-V's (hirav/sys.cpp). stdout and stderr are the
 *  console whatever the FILE: newlib's, never opened here.
 */
struct HvFile {
	int      fd;
	int      eof;
	int64_t  pos;        // where the next read or write is, in the file
	int64_t  buf_at;     // the file offset of buf[0]
	uint32_t buf_len;    // valid bytes in buf
	char     name[40];   // the path's end, for the stall watch
	unsigned char buf[16384];
};

static bool is_console(FILE *f) { return f == stdout || f == stderr; }

static FILE *fopen_(const char *path, const char *mode);
FILE *fopen(const char *path, const char *mode)
{
	plat_doing("opening a file", path);
	FILE *f = fopen_(path, mode);
	plat_done();
	return f;
}
static FILE *fopen_(const char *path, const char *mode)
{
	unsigned flags = HV_O_RDONLY;
	if (mode[0] == 'w') flags = HV_O_WRONLY | HV_O_CREAT | HV_O_TRUNC;
	else if (mode[0] == 'a') flags = HV_O_WRONLY | HV_O_CREAT | HV_O_APPEND;
	if (strchr(mode, '+')) flags = (flags & ~(HV_O_WRONLY)) | HV_O_RDWR;
	const int fd = hv_open(path, flags);
	if (fd < 0) { s_errno = ENOENT; return nullptr; }
	HvFile *h = static_cast<HvFile *>(malloc(sizeof(HvFile)));
	if (!h) { hv_close(fd); s_errno = ENOMEM; return nullptr; }
	h->fd = fd;
	h->eof = 0;
	h->pos = mode[0] == 'a' ? hv_seek(fd, 0, HV_SEEK_END) : 0;
	h->buf_at = 0;
	h->buf_len = 0;
	const size_t pl = strlen(path);
	strncpy(h->name, pl < sizeof h->name ? path : path + pl - (sizeof h->name - 1), sizeof h->name - 1);
	h->name[sizeof h->name - 1] = 0;
	return reinterpret_cast<FILE *>(h);
}

int fclose(FILE *f)
{
	if (!f || is_console(f)) return 0;
	HvFile *h = reinterpret_cast<HvFile *>(f);
	const int r = hv_close(h->fd);
	free(h);
	return r < 0 ? EOF : 0;
}

size_t fread(void *out, size_t size, size_t count, FILE *f)
{
	if (!f || is_console(f) || !size) return 0;
	HvFile *h = reinterpret_cast<HvFile *>(f);
	unsigned char *d = static_cast<unsigned char *>(out);
	size_t want = size * count, got = 0;
	while (want)
	{
		// from the buffer, what of it the position is in
		if (h->pos >= h->buf_at && h->pos < h->buf_at + int64_t(h->buf_len))
		{
			const size_t off = size_t(h->pos - h->buf_at);
			size_t n = h->buf_len - off;
			if (n > want) n = want;
			memcpy(d, h->buf + off, n);
			d += n; got += n; want -= n; h->pos += int64_t(n);
			continue;
		}
		if (hv_seek(h->fd, h->pos, HV_SEEK_SET) < 0) break;
		// a big read straight into the caller's memory; a small one through the buffer
		if (want >= sizeof h->buf)
		{
			const size_t n = want & ~size_t(sizeof h->buf - 1);
			plat_doing("reading a file", h->name);
			const int r = hv_read(h->fd, d, unsigned(n));
			plat_done();
			if (r <= 0) { h->eof = 1; break; }
			d += r; got += size_t(r); want -= size_t(r); h->pos += r;
			if (size_t(r) < n) { h->eof = 1; break; }
			continue;
		}
		plat_doing("reading a file", h->name);
		const int r = hv_read(h->fd, h->buf, sizeof h->buf);
		plat_done();
		if (r <= 0) { h->eof = 1; h->buf_len = 0; break; }
		h->buf_at = h->pos;
		h->buf_len = uint32_t(r);
	}
	return got / size;
}

size_t fwrite(const void *data, size_t size, size_t count, FILE *f)
{
	if (!f || !size) return 0;
	// exactly size * count bytes: fwrite's data is not a string (no NUL to stop at, or one inside)
	if (is_console(f)) { console_put(static_cast<const char *>(data), size * count); return count; }
	HvFile *h = reinterpret_cast<HvFile *>(f);
	h->buf_len = 0;                       // what was read ahead may be what is written over
	if (hv_seek(h->fd, h->pos, HV_SEEK_SET) < 0) return 0;
	const int r = hv_write(h->fd, data, unsigned(size * count));
	if (r <= 0) return 0;
	h->pos += r;
	return size_t(r) / size;
}

int fseek(FILE *f, long off, int whence)
{
	if (!f || is_console(f)) return -1;
	HvFile *h = reinterpret_cast<HvFile *>(f);
	int64_t to = off;
	if (whence == SEEK_CUR) to += h->pos;
	else if (whence == SEEK_END)
	{
		const int64_t end = hv_seek(h->fd, 0, HV_SEEK_END);
		if (end < 0) return -1;
		to += end;
	}
	if (to < 0) return -1;
	h->pos = to;
	h->eof = 0;
	return 0;
}

long ftell(FILE *f)
{
	if (!f || is_console(f)) return -1;
	return long(reinterpret_cast<HvFile *>(f)->pos);
}

int feof(FILE *f) { return !f || is_console(f) ? 0 : reinterpret_cast<HvFile *>(f)->eof; }
void rewind(FILE *f) { fseek(f, 0, SEEK_SET); }

int puts(const char *s) { console_put(s, strlen(s)); console_put("\n", 1); return 0; }
int fputs(const char *s, FILE *f)
{
	if (f && !is_console(f)) return fwrite(s, 1, strlen(s), f) ? 0 : EOF;
	console_put(s, strlen(s));
	return 0;
}
int putchar(int c) { const char ch = char(c); console_put(&ch, 1); return c; }
int fgetc(FILE *f) { unsigned char ch; return fread(&ch, 1, 1, f) == 1 ? ch : EOF; }
int getc(FILE *f) { return fgetc(f); }
int fputc(int c, FILE *f) { const char ch = char(c); if (f && !is_console(f)) fwrite(&ch, 1, 1, f); else console_put(&ch, 1); return c; }
int fflush(FILE *) { return 0; }
void setbuf(FILE *, char *) { }

/*
 *  <string.h>
 */

size_t strlen(const char *s) { const char *p = s; while (*p) ++p; return size_t(p - s); }
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) { } return r; }
char *stpcpy(char *d, const char *s) { while ((*d = *s++)) ++d; return d; }
char *strncpy(char *d, const char *s, size_t n)
{
	size_t i = 0;
	for (; i < n && s[i]; ++i) d[i] = s[i];
	for (; i < n; ++i) d[i] = 0;
	return d;
}
char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }
char *strncat(char *d, const char *s, size_t n)
{
	char *p = d + strlen(d);
	while (n-- && *s) *p++ = *s++;
	*p = 0;
	return d;
}
int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) { ++a; ++b; }
	return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n)
{
	for (; n; --n, ++a, ++b)
	{
		if (*a != *b || !*a) return (unsigned char)*a - (unsigned char)*b;
	}
	return 0;
}
int tolower(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }
int toupper(int c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; }
int strcasecmp(const char *a, const char *b)
{
	while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
	return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}
int strncasecmp(const char *a, const char *b, size_t n)
{
	for (; n; --n, ++a, ++b)
	{
		const int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
		if (ca != cb || !ca) return ca - cb;
	}
	return 0;
}
char *strchr(const char *s, int c)
{
	for (;; ++s)
	{
		if (*s == char(c)) return const_cast<char *>(s);
		if (!*s) return nullptr;
	}
}
char *strrchr(const char *s, int c)
{
	const char *r = nullptr;
	for (;; ++s)
	{
		if (*s == char(c)) r = s;
		if (!*s) return const_cast<char *>(r);
	}
}
char *strstr(const char *h, const char *n)
{
	const size_t k = strlen(n);
	for (; *h; ++h)
		if (!strncmp(h, n, k)) return const_cast<char *>(h);
	return k ? nullptr : const_cast<char *>(h);
}
char *strtok(char *s, const char *delim)
{
	static char *next;
	if (!s) s = next;
	if (!s) return nullptr;
	while (*s && strchr(delim, *s)) ++s;
	if (!*s) { next = nullptr; return nullptr; }
	char *e = s;
	while (*e && !strchr(delim, *e)) ++e;
	if (*e) { *e = 0; next = e + 1; }
	else next = nullptr;
	return s;
}
char *strerror(int) { return const_cast<char *>("error"); }

/*
 *  <ctype.h>
 */

int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isprint(int c) { return c >= 0x20 && c < 0x7f; }
int ispunct(int c) { return isprint(c) && !isalnum(c) && c != ' '; }

/*
 *  <stdlib.h>
 */

unsigned long strtoul(const char *s, char **end, int base)
{
	const char *p = s;
	while (isspace((unsigned char)*p)) ++p;
	bool neg = false;
	if (*p == '-' || *p == '+') neg = *p++ == '-';
	if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && isxdigit((unsigned char)p[2])) { p += 2; base = 16; }
	else if (base == 0) base = p[0] == '0' ? 8 : 10;
	unsigned long v = 0;
	const char *start = p;
	for (;; ++p)
	{
		const int c = (unsigned char)*p;
		const int d = isdigit(c) ? c - '0' : (c >= 'a' && c <= 'z') ? c - 'a' + 10 : (c >= 'A' && c <= 'Z') ? c - 'A' + 10 : 99;
		if (d >= base) break;
		v = v * unsigned(base) + unsigned(d);
	}
	if (end) *end = const_cast<char *>(p == start ? s : p);
	return neg ? 0ul - v : v;
}

long strtol(const char *s, char **end, int base) { return long(strtoul(s, end, base)); }
int atoi(const char *s) { return int(strtol(s, nullptr, 10)); }
long atol(const char *s) { return strtol(s, nullptr, 10); }

// Decimal, with a fraction and an exponent. Exact -- correctly rounded --
// whenever the digits fit 2^53 and the power of ten is within 10^+-22 (both
// then exact doubles, and one multiply or divide of exact values rounds
// once), which every number the game reads is.
double strtod(const char *s, char **end)
{
	const char *p = s;
	while (isspace((unsigned char)*p)) ++p;
	bool neg = false;
	if (*p == '-' || *p == '+') neg = *p++ == '-';
	uint64_t m = 0;
	int exp10 = 0, digits = 0;
	bool any = false;
	for (; isdigit((unsigned char)*p); ++p, any = true)
	{
		if (m < (1ull << 53) / 10) m = m * 10 + uint64_t(*p - '0');
		else ++exp10;
		++digits;
	}
	if (*p == '.')
	{
		++p;
		for (; isdigit((unsigned char)*p); ++p, any = true)
			if (m < (1ull << 53) / 10) { m = m * 10 + uint64_t(*p - '0'); --exp10; }
	}
	if (!any) { if (end) *end = const_cast<char *>(s); return 0; }
	if (*p == 'e' || *p == 'E')
	{
		const char *q = p + 1;
		bool eneg = false;
		if (*q == '-' || *q == '+') eneg = *q++ == '-';
		if (isdigit((unsigned char)*q))
		{
			int e = 0;
			for (; isdigit((unsigned char)*q); ++q) if (e < 1000) e = e * 10 + (*q - '0');
			exp10 += eneg ? -e : e;
			p = q;
		}
	}
	if (end) *end = const_cast<char *>(p);
	double v = double(m);
	double ten = 1;
	int e = exp10 < 0 ? -exp10 : exp10;
	if (e <= 22)
	{
		for (int i = 0; i < e; ++i) ten *= 10;
		v = exp10 < 0 ? v / ten : v * ten;
	}
	else
	{
		for (; e > 0; --e) v = exp10 < 0 ? v / 10 : v * 10;
	}
	return neg ? -v : v;
}

double atof(const char *s) { return strtod(s, nullptr); }

div_t div(int n, int d) { return div_t{n / d, n % d}; }

/*
 *  sscanf: %d %i %u %x %s %c and literal characters; whitespace in the format
 *  skips any whitespace
 */
int vsscanf(const char *str, const char *fmt, va_list ap)
{
	int got = 0;
	const char *s = str;
	for (; *fmt; ++fmt)
	{
		if (isspace((unsigned char)*fmt)) { while (isspace((unsigned char)*s)) ++s; continue; }
		if (*fmt != '%') { if (*s != *fmt) break; ++s; continue; }
		++fmt;
		int width = 0;
		while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
		while (*fmt == 'h' || *fmt == 'l') ++fmt;
		const char conv = *fmt;
		if (conv == '%') { if (*s != '%') break; ++s; continue; }
		if (conv == 'c') { if (!*s) break; *va_arg(ap, char *) = *s++; ++got; continue; }
		while (isspace((unsigned char)*s)) ++s;
		if (!*s) break;
		if (conv == 's')
		{
			char *d = va_arg(ap, char *);
			int n = 0;
			while (*s && !isspace((unsigned char)*s) && (!width || n < width)) d[n++] = *s++;
			d[n] = 0;
			++got;
			continue;
		}
		char *e;
		const int base = conv == 'x' ? 16 : conv == 'i' ? 0 : 10;
		const unsigned long v = strtoul(s, &e, base);
		if (e == s) break;
		s = e;
		if (conv == 'u' || conv == 'x') *va_arg(ap, unsigned *) = unsigned(v);
		else *va_arg(ap, int *) = int(v);
		++got;
	}
	return got;
}

int sscanf(const char *str, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = vsscanf(str, fmt, ap);
	va_end(ap);
	return n;
}

/*
 *  files by descriptor and by path
 */
int close(int fd) { return hv_close(fd); }
int remove(const char *path) { return hv_unlink(path); }
int rename(const char *from, const char *to) { return hv_rename(from, to); }

/*
 *  <math.h> is umath's (umath/: musl's, in every program).
 */

/*
 *  <time.h>: the wall clock (hirav/sys.cpp's, local time; 0 if it is not set)
 */
time_t time(time_t *t)
{
	const time_t v = time_t(hv_time_local());
	if (t) *t = v;
	return v;
}

int gettimeofday(struct timeval *tv, void *)
{
	const uint64_t us = hv_time_us();
	tv->tv_sec = time_t(us / 1000000u);
	tv->tv_usec = suseconds_t(us % 1000000u);
	return 0;
}

static struct tm s_tm;

struct tm *gmtime_r(const time_t *t, struct tm *r)
{
	// days to civil (Howard Hinnant's algorithm)
	long long secs = (long long)*t;
	long long days = secs / 86400, rem = secs % 86400;
	if (rem < 0) { rem += 86400; --days; }
	r->tm_hour = int(rem / 3600);
	r->tm_min = int(rem / 60 % 60);
	r->tm_sec = int(rem % 60);
	r->tm_wday = int((days % 7 + 11) % 7);	// 1970-01-01 was a Thursday
	const long long z = days + 719468;
	const long long era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = unsigned(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	const unsigned d = doy - (153 * mp + 2) / 5 + 1;
	const unsigned m = mp < 10 ? mp + 3 : mp - 9;
	const long long y = (long long)yoe + era * 400 + (m <= 2);
	r->tm_mday = int(d);
	r->tm_mon = int(m - 1);
	r->tm_year = int(y - 1900);
	static const int before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
	const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
	r->tm_yday = before[m - 1] + int(d) - 1 + (leap && m > 2);
	r->tm_isdst = 0;
	return r;
}

struct tm *gmtime(const time_t *t) { return gmtime_r(t, &s_tm); }
// the clock is local time already
struct tm *localtime(const time_t *t) { return gmtime_r(t, &s_tm); }
struct tm *localtime_r(const time_t *t, struct tm *r) { return gmtime_r(t, r); }

static const char *const s_days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const s_months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

char *asctime(const struct tm *t)
{
	static char buf[32];
	snprintf(buf, sizeof buf, "%s %s %2d %02d:%02d:%02d %d\n", s_days[t->tm_wday % 7], s_months[t->tm_mon % 12],
	         t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, t->tm_year + 1900);
	return buf;
}

// %Y %m %d %H %M %S %y %b %a %j %%; anything else as itself
size_t strftime(char *out, size_t cap, const char *fmt, const struct tm *t)
{
	size_t n = 0;
	auto put = [&](const char *s) { for (; *s; ++s) { if (n + 1 >= cap) return; out[n++] = *s; } };
	for (; *fmt; ++fmt)
	{
		char buf[16];
		if (*fmt != '%' || !fmt[1]) { buf[0] = *fmt; buf[1] = 0; put(buf); continue; }
		switch (*++fmt)
		{
			case 'Y': snprintf(buf, sizeof buf, "%d", t->tm_year + 1900); break;
			case 'y': snprintf(buf, sizeof buf, "%02d", t->tm_year % 100); break;
			case 'm': snprintf(buf, sizeof buf, "%02d", t->tm_mon + 1); break;
			case 'd': snprintf(buf, sizeof buf, "%02d", t->tm_mday); break;
			case 'H': snprintf(buf, sizeof buf, "%02d", t->tm_hour); break;
			case 'M': snprintf(buf, sizeof buf, "%02d", t->tm_min); break;
			case 'S': snprintf(buf, sizeof buf, "%02d", t->tm_sec); break;
			case 'j': snprintf(buf, sizeof buf, "%03d", t->tm_yday + 1); break;
			case 'b': snprintf(buf, sizeof buf, "%s", s_months[t->tm_mon % 12]); break;
			case 'a': snprintf(buf, sizeof buf, "%s", s_days[t->tm_wday % 7]); break;
			case '%': snprintf(buf, sizeof buf, "%%"); break;
			default: snprintf(buf, sizeof buf, "%%%c", *fmt); break;
		}
		put(buf);
	}
	if (cap) out[n] = 0;
	return n;
}

/*
 *  qsort (an insertion sort for short runs, otherwise a median-of-three
 *  quicksort; the game sorts its little lists with it), rand
 */
static void swap_bytes(char *a, char *b, size_t n) { while (n--) { const char t = *a; *a++ = *b; *b++ = t; } }

void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
	char *a = static_cast<char *>(base);
	while (n > 12)
	{
		char *lo = a, *mid = a + (n / 2) * size, *hi = a + (n - 1) * size;
		if (cmp(mid, lo) < 0) swap_bytes(mid, lo, size);
		if (cmp(hi, lo) < 0) swap_bytes(hi, lo, size);
		if (cmp(hi, mid) < 0) swap_bytes(hi, mid, size);
		swap_bytes(mid, hi - size, size);      // the pivot, out of the way
		char *p = hi - size, *i = lo, *j = hi - size;
		for (;;)
		{
			do i += size; while (cmp(i, p) < 0);
			do j -= size; while (j > lo && cmp(p, j) < 0);
			if (i >= j) break;
			swap_bytes(i, j, size);
		}
		swap_bytes(i, p, size);
		const size_t left = size_t(i - a) / size, right = n - left - 1;
		// the smaller side by recursion, the bigger by the loop
		if (left < right) { qsort(a, left, size, cmp); a = i + size; n = right; }
		else { qsort(i + size, right, size, cmp); n = left; }
	}
	for (size_t k = 1; k < n; ++k)
		for (char *p = a + k * size; p > a && cmp(p - size, p) > 0; p -= size)
			swap_bytes(p - size, p, size);
}

static unsigned long s_rand = 1;
int rand(void) { s_rand = s_rand * 1103515245u + 12345u; return int((s_rand >> 16) & RAND_MAX); }
void srand(unsigned seed) { s_rand = seed; }

}  // extern "C"
