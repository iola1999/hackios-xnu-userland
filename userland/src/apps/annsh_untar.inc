/*
 * annsh "untar ARCHIVE DIR" and "mkdir -p"; included by annsh.c, whose out() prints the lines.
 *
 * tools/k90auto/push-tree.py sends a directory tree as one ustar archive in pieces of at most
 * 15 MiB ("pull"), then "untar" unpacks it into DIR (made with mkdir -p) and removes ARCHIVE
 * whether or not the unpacking succeeded. Every host command costs a round trip of about a
 * second, so one archive replaces the five commands each file needed when copied one by one.
 *
 * Only what the host writes is accepted: POSIX ustar directory and regular-file entries (Python
 * tarfile.USTAR_FORMAT), each directory before what it holds. A name is relative and made of
 * plain components (no empty, "." or ".." one). Links, devices, pax or GNU extension headers, a
 * bad header checksum or an archive that ends early stop the unpacking with a line naming the
 * entry. An existing directory is kept only when lstat says it is one, so a symbolic link in
 * its place is refused. A file is written under UNTAR_PART in its directory and renamed over
 * the old one, so a process reading the old file never sees a partly written one. Mode, numeric
 * owner and mtime come from the header; directory mtimes are set after the last entry, once
 * nothing more is created in them.
 *
 * The last line gives the counts, the archive's size and its CRC-32 (the polynomial of zlib's
 * crc32), which the host compares with the archive it sent.
 */
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define UNTAR_BLOCK 512
#define UNTAR_PART ".annsh-untar.part"

/* mkdir -p: PATH and each missing parent, mode 0755. */
static int
make_dirs(const char *path)
{
	char partial[1024];

	for (const char *p = path + 1; ; p++) {
		if (*p != '/' && *p != '\0')
			continue;
		if (p - path >= (long)sizeof(partial) - 1)
			break;
		memcpy(partial, path, p - path);
		partial[p - path] = '\0';
		if (partial[0] != '\0' && mkdir(partial, 0755) != 0 && errno != EEXIST) {
			out("mkdir %s: %s", partial, strerror(errno));
			return 1;
		}
		if (*p == '\0')
			return 0;
	}
	out("mkdir: %s: path too long", path);
	return 1;
}

static uint32_t
untar_crc(uint32_t crc, const unsigned char *data, size_t n)
{
#if defined(__ARM_FEATURE_CRC32) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	crc = ~crc;
	while (n >= sizeof(uint64_t)) {
		uint64_t word;
		memcpy(&word, data, sizeof(word));
		crc = __crc32d(crc, word);
		data += sizeof(word);
		n -= sizeof(word);
	}
	while (n-- > 0)
		crc = __crc32b(crc, *data++);
#else
	static uint32_t table[256];

	if (table[1] == 0) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;

			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	}
	crc = ~crc;
	while (n-- > 0)
		crc = table[(crc ^ *data++) & 0xff] ^ (crc >> 8);
#endif
	return ~crc;
}

struct untar_in {
	int fd;
	uint64_t at;            /* bytes read so far */
	uint32_t crc;           /* of those bytes */
};

static unsigned char untar_buffer[1 << 16];

/* N bytes of the archive: 1, 0 when it ends first, -1 on a read error (errno). */
static int
untar_read(struct untar_in *in, unsigned char *buffer, size_t n)
{
	size_t got = 0;

	while (got < n) {
		ssize_t k = read(in->fd, buffer + got, n - got);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			return k < 0 ? -1 : 0;
		got += (size_t)k;
	}
	in->crc = untar_crc(in->crc, buffer, n);
	in->at += n;
	return 1;
}

static int
untar_write(int fd, const unsigned char *data, size_t n)
{
	while (n > 0) {
		ssize_t k = write(fd, data, n);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0) {
			if (k == 0)
				errno = EIO;
			return -1;
		}
		data += k;
		n -= (size_t)k;
	}
	return 0;
}

/* An octal header field ended by NUL or blanks; -1 for an empty field or GNU base-256. */
static int
untar_octal(const unsigned char *field, size_t width, uint64_t *value)
{
	uint64_t v = 0;
	size_t i = 0;

	while (i < width && field[i] == ' ')
		i++;
	if (i == width || field[i] < '0' || field[i] > '7')
		return -1;
	for (; i < width && field[i] >= '0' && field[i] <= '7'; i++)
		v = v << 3 | (uint64_t)(field[i] - '0');
	for (; i < width; i++)
		if (field[i] != ' ' && field[i] != '\0')
			return -1;
	*value = v;
	return 0;
}

/* The ustar magic and the header checksum, the sum of its bytes with the checksum field as blanks. */
static int
untar_header_ok(const unsigned char *h)
{
	uint64_t want, sum = 0;

	if (memcmp(h + 257, "ustar", 5) != 0 || untar_octal(h + 148, 8, &want) != 0)
		return 0;
	for (int i = 0; i < UNTAR_BLOCK; i++)
		sum += i >= 148 && i < 156 ? ' ' : h[i];
	return sum == want;
}

/* The entry's name, prefix and name fields joined, into NAME; whether it is relative and made of
 * plain components. One trailing '/' is dropped from a directory's name. */
static int
untar_name(const unsigned char *h, int directory, char *name, size_t size)
{
	char base[101], prefix[156];
	size_t n;

	memcpy(base, h, 100);
	base[100] = '\0';
	memcpy(prefix, h + 345, 155);
	prefix[155] = '\0';
	snprintf(name, size, "%s%s%s", prefix, prefix[0] ? "/" : "", base);
	n = strlen(name);
	if (directory && n > 0 && name[n - 1] == '/')
		name[--n] = '\0';
	if (n == 0 || name[0] == '/')
		return 0;
	for (const char *p = name; ; ) {
		const char *slash = strchr(p, '/');
		size_t len = slash ? (size_t)(slash - p) : strlen(p);

		if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.'))
			return 0;
		if (slash == NULL)
			return 1;
		p = slash + 1;
	}
}

static int
untar_dir(const char *name, const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	struct stat st;

	if (mkdir(path, 0700) != 0 && errno != EEXIST) {
		out("untar: %s: mkdir: %s", name, strerror(errno));
		return 1;
	}
	if (lstat(path, &st) != 0) {
		out("untar: %s: %s", name, strerror(errno));
		return 1;
	}
	if (!S_ISDIR(st.st_mode)) {
		out("untar: %s: exists and is not a directory", name);
		return 1;
	}
	if (lchown(path, uid, gid) != 0 || chmod(path, mode) != 0) {
		out("untar: %s: owner or mode: %s", name, strerror(errno));
		return 1;
	}
	return 0;
}

/* SIZE bytes of the archive, and the padding to the next block, into PATH by way of PART. */
static int
untar_file(struct untar_in *in, const char *name, const char *path, const char *part, uint64_t size,
    mode_t mode, uid_t uid, gid_t gid, time_t mtime)
{
	struct timeval times[2] = { { mtime, 0 }, { mtime, 0 } };
	size_t pad = (size_t)((UNTAR_BLOCK - size % UNTAR_BLOCK) % UNTAR_BLOCK);
	const char *what = NULL;
	int fd, got = 1;

	unlink(part);
	fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0) {
		out("untar: %s: %s: %s", name, part, strerror(errno));
		return 1;
	}
	for (uint64_t left = size; left > 0 && got > 0; ) {
		size_t n = left < sizeof(untar_buffer) ? (size_t)left : sizeof(untar_buffer);

		got = untar_read(in, untar_buffer, n);
		if (got > 0 && untar_write(fd, untar_buffer, n) != 0) {
			out("untar: %s: write: %s", name, strerror(errno));
			goto fail;
		}
		left -= n;
	}
	if (got > 0)
		got = untar_read(in, untar_buffer, pad);
	if (got <= 0) {
		out("untar: %s: %s", name, got < 0 ? strerror(errno) : "the archive ends inside this file");
		goto fail;
	}
	if (fchown(fd, uid, gid) != 0)
		what = "chown";
	else if (fchmod(fd, mode) != 0)
		what = "chmod";
	else if (futimes(fd, times) != 0)
		what = "mtime";
	if (what != NULL) {
		out("untar: %s: %s: %s", name, what, strerror(errno));
		goto fail;
	}
	got = close(fd);
	fd = -1;
	if (got != 0 || rename(part, path) != 0) {
		out("untar: %s: %s", name, strerror(errno));
		goto fail;
	}
	return 0;
fail:
	if (fd >= 0)
		close(fd);
	unlink(part);
	return 1;
}

struct untar_dir_time {
	char *path;
	time_t mtime;
};

static int
do_untar(const char *archive, const char *dir)
{
	unsigned char h[UNTAR_BLOCK];
	char name[260], path[1024], part[1024];
	struct untar_in in = { -1, 0, 0 };
	struct untar_dir_time *dirs = NULL;
	size_t ndirs = 0;
	unsigned long files = 0;
	uint64_t bytes = 0;
	int status = 1, got;

	in.fd = open(archive, O_RDONLY);
	if (in.fd < 0) {
		out("untar %s: %s", archive, strerror(errno));
		goto done;
	}
	if (make_dirs(dir) != 0)
		goto done;
	for (;;) {
		uint64_t mode, uid, gid, size, mtime, at = in.at;
		char type;
		int plain = 0;

		got = untar_read(&in, h, sizeof(h));
		if (got <= 0) {
			out("untar %s: %s at byte %llu", archive, got < 0 ? strerror(errno) : "no end-of-archive block",
			    (unsigned long long)at);
			goto done;
		}
		for (int i = 0; i < UNTAR_BLOCK && !plain; i++)
			plain = h[i] != 0;
		if (!plain)
			break;
		if (!untar_header_ok(h) || untar_octal(h + 100, 8, &mode) != 0 || untar_octal(h + 108, 8, &uid) != 0 ||
		    untar_octal(h + 116, 8, &gid) != 0 || untar_octal(h + 124, 12, &size) != 0 ||
		    untar_octal(h + 136, 12, &mtime) != 0) {
			out("untar %s: no valid ustar header at byte %llu", archive, (unsigned long long)at);
			goto done;
		}
		type = (char)h[156];
		plain = untar_name(h, type == '5', name, sizeof(name));
		if (type != '0' && type != '\0' && type != '5') {
			out("untar: %s: entry type '%c' is neither a file nor a directory", name,
			    type > ' ' && type < 0x7f ? type : '?');
			goto done;
		}
		if (!plain) {
			out("untar: refused name '%s' at byte %llu: absolute, or with an empty, . or .. component", name,
			    (unsigned long long)at);
			goto done;
		}
		if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) {
			out("untar: %s: path too long", name);
			goto done;
		}
		if (type == '5') {
			struct untar_dir_time *more = realloc(dirs, (ndirs + 1) * sizeof(*dirs));

			if (more == NULL || (more[ndirs].path = strdup(path)) == NULL) {
				dirs = more != NULL ? more : dirs;
				out("untar: %s: out of memory", name);
				goto done;
			}
			dirs = more;
			dirs[ndirs++].mtime = (time_t)mtime;
			if (size != 0) {
				out("untar: %s: a directory entry with %llu bytes of data", name, (unsigned long long)size);
				goto done;
			}
			if (untar_dir(name, path, (mode_t)(mode & 07777), (uid_t)uid, (gid_t)gid) != 0)
				goto done;
		} else {
			const char *slash = strrchr(path, '/');

			if (snprintf(part, sizeof(part), "%.*s/%s", (int)(slash - path), path, UNTAR_PART) >= (int)sizeof(part)) {
				out("untar: %s: path too long", name);
				goto done;
			}
			if (untar_file(&in, name, path, part, size, (mode_t)(mode & 07777), (uid_t)uid, (gid_t)gid,
			    (time_t)mtime) != 0)
				goto done;
			files++;
			bytes += size;
		}
	}
	/* After the end block comes the padding of tarfile's 10 KiB record; the host's CRC covers it. */
	for (;;) {
		ssize_t k = read(in.fd, untar_buffer, sizeof(untar_buffer));

		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			out("untar %s: %s", archive, strerror(errno));
			goto done;
		}
		if (k == 0)
			break;
		in.crc = untar_crc(in.crc, untar_buffer, (size_t)k);
		in.at += (uint64_t)k;
	}
	for (size_t i = ndirs; i-- > 0; ) {
		struct timeval times[2] = { { dirs[i].mtime, 0 }, { dirs[i].mtime, 0 } };

		if (utimes(dirs[i].path, times) != 0) {
			out("untar: %s: mtime: %s", dirs[i].path, strerror(errno));
			goto done;
		}
	}
	out("untar: %lu files, %zu directories, %llu bytes from a %llu-byte archive, crc32 %08x, into %s", files,
	    ndirs, (unsigned long long)bytes, (unsigned long long)in.at, in.crc, dir);
	status = 0;
done:
	if (in.fd >= 0)
		close(in.fd);
	if (unlink(archive) != 0 && errno != ENOENT)
		out("untar: rm %s: %s", archive, strerror(errno));
	for (size_t i = 0; i < ndirs; i++)
		free(dirs[i].path);
	free(dirs);
	return status;
}
