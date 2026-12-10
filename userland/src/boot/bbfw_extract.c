/*
 * bbfw_extract ZIP DIR: the baseband firmware images of ZIP as files in DIR.
 *
 * init runs it before launchd (src/boot/init_mount.inc, baseband_images) with the system volume's
 * /usr/standalone/update/Mav25.Release.bbfw and /private/var/annibale/baseband/Mav25, where the
 * links of the boot volume's firmware folder lead (userland/mkbbfw.py). Every file of the zip but
 * Info.plist and Options.plist is an image; the boot volume has those two as files. BBUpdater opens
 * every image before it boots the modem, and one missing image ends the boot with "Miss images for
 * bootupInternal".
 *
 * An image is in place when DIR has a regular file of its name with the size the zip's central
 * directory gives: one lstat per image at every boot. The others are inflated into DIR/.NAME.partial,
 * checked against the zip's size and CRC-32, flushed to the flash (F_FULLFSYNC) and only then renamed
 * to NAME, so a name of DIR never holds part of an image. A power cut leaves at most a .partial file,
 * which the next boot writes over. Nothing is written unless the data volume has the missing images'
 * size plus RESERVE free; the next boot tries again. Files are 0644 and directories 0755, owned by
 * root, as tools/k90auto/push-tree.py wrote them.
 *
 * Exit status: 0 when every image is in place, 1 when one could not be written, 2 when the zip
 * cannot be read. A dynamic program, for the zlib of the shared cache: init itself is static.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>

#define RESERVE         (256ull << 20)  /* free space the data volume keeps after the images */
#define CHUNK           (1u << 20)

struct image {
	const char     *name;           /* in the central directory, not terminated */
	unsigned        name_len, method, flags;
	uint32_t        crc, packed, size, header;
	int             in_place;
};

static unsigned char in_buf[CHUNK], out_buf[4 * CHUNK];

static uint32_t
le16(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
le32(const unsigned char *p)
{
	return le16(p) | le16(p + 2) << 16;
}

/* The central directory, read whole; NULL when the zip is not one this program reads. */
static unsigned char *
central_directory(int zip, uint32_t *size)
{
	static unsigned char tail[65535 + 22];  /* the end record and its comment */
	struct stat st;
	off_t from;
	ssize_t n;

	if (fstat(zip, &st) != 0) {
		return NULL;
	}
	from = st.st_size > (off_t)sizeof(tail) ? st.st_size - (off_t)sizeof(tail) : 0;
	n = pread(zip, tail, sizeof(tail), from);
	for (ssize_t at = n - 22; at >= 0; at--) {
		uint32_t offset;
		unsigned char *cd;

		if (le32(tail + at) != 0x06054b50) {
			continue;
		}
		*size = le32(tail + at + 12);
		offset = le32(tail + at + 16);
		if (le16(tail + at + 10) == 0xffff || offset == 0xffffffff) {
			return NULL;            /* zip64: not what Apple ships */
		}
		cd = malloc(*size ? *size : 1);
		if (cd != NULL && pread(zip, cd, *size, offset) == (ssize_t)*size) {
			return cd;
		}
		free(cd);
		return NULL;
	}
	return NULL;
}

static int
write_all(int fd, const unsigned char *p, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, p, len);

		if (n <= 0) {
			return 0;
		}
		p += n;
		len -= (size_t)n;
	}
	return 1;
}

/* The data of IMAGE, inflated (or copied when stored) into OUT; NULL or what went wrong. */
static const char *
inflate_image(int zip, const struct image *image, int out)
{
	unsigned char local[30];
	off_t at;
	uint32_t left = image->packed, crc = (uint32_t)crc32(0, Z_NULL, 0);
	uint64_t total = 0;
	z_stream z;
	int ret = Z_OK;

	if (pread(zip, local, sizeof(local), image->header) != (ssize_t)sizeof(local) || le32(local) != 0x04034b50) {
		return "no local header";
	}
	at = (off_t)image->header + 30 + le16(local + 26) + le16(local + 28);
	memset(&z, 0, sizeof(z));
	if (image->method == 8 && inflateInit2(&z, -MAX_WBITS) != Z_OK) {
		return "inflateInit2 failed";
	}
	while (ret != Z_STREAM_END) {
		size_t produced;

		if (z.avail_in == 0 && left > 0) {
			ssize_t n = pread(zip, in_buf, left < CHUNK ? left : CHUNK, at);

			if (n <= 0) {
				ret = Z_ERRNO;
				break;
			}
			at += n;
			left -= (uint32_t)n;
			z.next_in = in_buf;
			z.avail_in = (uInt)n;
		}
		if (image->method == 0) {
			produced = z.avail_in;
			memcpy(out_buf, z.next_in, produced);
			z.avail_in = 0;
			ret = left == 0 ? Z_STREAM_END : Z_OK;
		} else {
			z.next_out = out_buf;
			z.avail_out = sizeof(out_buf);
			ret = inflate(&z, Z_NO_FLUSH);
			if (ret != Z_OK && ret != Z_STREAM_END) {
				break;  /* a corrupt stream, or one that ends before its end (Z_BUF_ERROR) */
			}
			produced = sizeof(out_buf) - z.avail_out;
		}
		crc = (uint32_t)crc32(crc, out_buf, (uInt)produced);
		total += produced;
		if (!write_all(out, out_buf, produced)) {
			ret = Z_ERRNO;
			break;
		}
	}
	if (image->method == 8) {
		inflateEnd(&z);
	}
	if (ret == Z_ERRNO) {
		return strerror(errno);
	}
	if (ret != Z_STREAM_END) {
		return "corrupt deflate data";
	}
	if (total != image->size || crc != image->crc) {
		return "size or CRC-32 differs from the zip's";
	}
	return NULL;
}

/* DIR/.NAME.partial, checked and flushed, renamed to DIR/NAME; NULL or what went wrong. */
static const char *
write_image(int zip, const struct image *image, const char *dir)
{
	char path[1024], partial[1024];
	const char *failed;
	int out;

	snprintf(path, sizeof(path), "%s/%.*s", dir, (int)image->name_len, image->name);
	snprintf(partial, sizeof(partial), "%s/.%.*s.partial", dir, (int)image->name_len, image->name);
	out = open(partial, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
	if (out < 0) {
		return strerror(errno);
	}
	failed = inflate_image(zip, image, out);
	if (failed == NULL && (fchmod(out, 0644) != 0 || (fcntl(out, F_FULLFSYNC) != 0 && fsync(out) != 0))) {
		failed = strerror(errno);
	}
	(void)fchown(out, 0, 0);        /* root's already when init runs it; a host test is not root */
	close(out);
	if (failed == NULL && rename(partial, path) != 0) {
		failed = strerror(errno);
	}
	if (failed != NULL) {
		unlink(partial);
	}
	return failed;
}

/* mkdir -p DIR: the directories made are 0755 and root's. */
static int
make_dir(const char *dir)
{
	char path[1024];
	size_t len = strlen(dir);

	if (len == 0 || len >= sizeof(path)) {
		return 0;
	}
	memcpy(path, dir, len + 1);
	for (size_t i = 1; i <= len; i++) {
		if (path[i] != '/' && path[i] != 0) {
			continue;
		}
		path[i] = 0;
		if (mkdir(path, 0755) == 0) {
			chmod(path, 0755);
			(void)chown(path, 0, 0);
		} else if (errno != EEXIST) {
			return 0;
		}
		path[i] = dir[i];
	}
	return 1;
}

static long
elapsed_ms(const struct timeval *since)
{
	struct timeval now;

	gettimeofday(&now, NULL);
	return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_usec - since->tv_usec) / 1000;
}

int
main(int argc, char **argv)
{
	struct image images[64];
	struct timeval start;
	struct statfs fs;
	struct stat st;
	unsigned char *cd;
	uint32_t cd_size;
	uint64_t missing_bytes = 0, written_bytes = 0;
	unsigned total = 0, missing = 0, written = 0;
	const char *name;
	int zip, ok = 1, fd;

	if (argc != 3) {
		fprintf(stderr, "usage: bbfw_extract ZIP DIR\n");
		return 2;
	}
	gettimeofday(&start, NULL);
	name = strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1];
	zip = open(argv[1], O_RDONLY);
	cd = zip >= 0 ? central_directory(zip, &cd_size) : NULL;
	if (cd == NULL) {
		printf("bbfw: %s: %s\n", argv[1], zip < 0 ? strerror(errno) : "not a zip this program reads");
		return 2;
	}
	for (uint32_t at = 0; at + 46 <= cd_size && le32(cd + at) == 0x02014b50;) {
		struct image e = {
			.name = (const char *)cd + at + 46, .name_len = le16(cd + at + 28), .method = le16(cd + at + 10),
			.flags = le16(cd + at + 8), .crc = le32(cd + at + 16), .packed = le32(cd + at + 20),
			.size = le32(cd + at + 24), .header = le32(cd + at + 42),
		};
		char path[1024];

		at += 46 + e.name_len + le16(cd + at + 30) + le16(cd + at + 32);
		if (at > cd_size || e.name_len == 0 || e.name[0] == '.' || memchr(e.name, '/', e.name_len) != NULL ||
		    (e.name_len == 10 && memcmp(e.name, "Info.plist", 10) == 0) ||
		    (e.name_len == 13 && memcmp(e.name, "Options.plist", 13) == 0)) {
			continue;       /* the plists, a directory, or a name that is not one of a flat folder */
		}
		if (total == sizeof(images) / sizeof(images[0]) || (e.method != 0 && e.method != 8) || (e.flags & 1) ||
		    e.size == 0xffffffff || e.packed == 0xffffffff) {
			printf("bbfw: %.*s: an entry this program does not read\n", (int)e.name_len, e.name);
			return 2;
		}
		snprintf(path, sizeof(path), "%s/%.*s", argv[2], (int)e.name_len, e.name);
		e.in_place = lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG && st.st_size == (off_t)e.size;
		if (!e.in_place) {
			missing++;
			missing_bytes += e.size;
		}
		images[total++] = e;
	}
	if (missing > 0 && !make_dir(argv[2])) {
		printf("bbfw: %s: %s\n", argv[2], strerror(errno));
		return 1;
	}
	if (missing > 0 && statfs(argv[2], &fs) == 0 &&
	    (uint64_t)fs.f_bavail * fs.f_bsize < missing_bytes + RESERVE) {
		printf("bbfw: %s: %u images need %llu bytes and %llu more kept free; %llu bytes are free: nothing written\n",
		    argv[2], missing, (unsigned long long)missing_bytes, RESERVE,
		    (unsigned long long)fs.f_bavail * fs.f_bsize);
		return 1;
	}
	for (unsigned i = 0; ok && i < total; i++) {
		const char *failed;

		if (images[i].in_place) {
			continue;
		}
		failed = write_image(zip, &images[i], argv[2]);
		if (failed != NULL) {
			printf("bbfw: %.*s: %s\n", (int)images[i].name_len, images[i].name, failed);
			ok = 0;
		} else {
			written++;
			written_bytes += images[i].size;
		}
	}
	if (written > 0 && (fd = open(argv[2], O_RDONLY)) >= 0) {
		if (fcntl(fd, F_FULLFSYNC) != 0) {
			fsync(fd);
		}
		close(fd);
	}
	printf("bbfw: %s: %u images in %s, %u already in place, %u written (%llu bytes) in %ld ms\n", name, total,
	    argv[2], total - missing, written, (unsigned long long)written_bytes, elapsed_ms(&start));
	free(cd);
	close(zip);
	return ok && total > 0 ? 0 : 1;
}
