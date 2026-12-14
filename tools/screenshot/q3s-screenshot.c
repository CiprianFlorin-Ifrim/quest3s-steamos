// q3s-screenshot: save what the Quest 3S's panel shows now, both eyes, as a PNG.
//
// SteamVR's compositor scans out one framebuffer for the whole panel (1920 x 3664, both eyes stacked, the eye
// images rotated by 270 degrees). This reads that framebuffer through KMS, as root: the plane on the active CRTC
// (DRM_IOCTL_MODE_GETFB2 gives its buffer handle to CAP_SYS_ADMIN), exported as a dma-buf, mapped and read between
// DMA_BUF_IOCTL_SYNC start and end. It touches nothing in the compositor. The compositor writes a framebuffer only
// after the display has moved on from it, so a copy is taken whole and kept only if the same framebuffer is still on
// screen when the copy ends (else it is taken again, up to 20 times). Each eye is turned upright as the user sees
// it (lens.h, PanelPoint) and the two are placed side by side, left eye on the left, as Horizon's capture of both
// lenses shows them. Only linear XRGB8888 and ARGB8888 framebuffers are read; anything else is refused, not guessed.
//
// Usage: q3s-screenshot [output.png]   (default /home/steamos/Pictures/Screenshots/q3s-<date>-<time>.png)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>

static int die(const char *what)
{
	fprintf(stderr, "q3s-screenshot: %s: %s\n", what, strerror(errno));
	return 1;
}

// The framebuffer shown on an active CRTC: the first plane with one.
static uint32_t find_fb(int fd, uint32_t *crtc_out, uint32_t *plane_out)
{
	struct drm_mode_get_plane_res pr = { 0 };
	if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) || pr.count_planes == 0)
		return 0;
	uint32_t *ids = calloc(pr.count_planes, sizeof(*ids));
	pr.plane_id_ptr = (uintptr_t)ids;
	if (!ids || ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) {
		free(ids);
		return 0;
	}
	uint32_t fb = 0;
	for (uint32_t i = 0; i < pr.count_planes && !fb; i++) {
		struct drm_mode_get_plane p = { .plane_id = ids[i] };
		if (!ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &p) && p.fb_id && p.crtc_id) {
			fb = p.fb_id;
			*crtc_out = p.crtc_id;
			*plane_out = p.plane_id;
		}
	}
	free(ids);
	return fb;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int write_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
	uint8_t hdr[8];
	put32(hdr, len);
	memcpy(hdr + 4, type, 4);
	uLong crc = crc32(0, (const Bytef *)type, 4);
	crc = crc32(crc, data, len);
	uint8_t c[4];
	put32(c, (uint32_t)crc);
	return fwrite(hdr, 1, 8, f) != 8 || (len && fwrite(data, 1, len, f) != len) || fwrite(c, 1, 4, f) != 4;
}

// 8-bit RGB PNG, rows with filter type 0.
static int write_png(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h)
{
	const size_t row = (size_t)w * 3 + 1, raw_len = row * h;
	uint8_t *raw = malloc(raw_len);
	uLongf z_len = compressBound(raw_len);
	uint8_t *z = malloc(z_len);
	if (!raw || !z) {
		free(raw);
		free(z);
		return 1;
	}
	for (uint32_t y = 0; y < h; y++) {
		raw[y * row] = 0;
		memcpy(raw + y * row + 1, rgb + (size_t)y * w * 3, (size_t)w * 3);
	}
	int bad = compress2(z, &z_len, raw, raw_len, 6) != Z_OK;
	free(raw);
	char tmp[4200];
	if ((size_t)snprintf(tmp, sizeof(tmp), "%s.part", path) >= sizeof(tmp))
		bad = 1;   // never write to a cut-short name
	FILE *f = bad ? NULL : fopen(tmp, "wbe");
	if (!f) {
		free(z);
		return 1;
	}
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	uint8_t ihdr[13];
	put32(ihdr, w);
	put32(ihdr + 4, h);
	ihdr[8] = 8;   // bit depth
	ihdr[9] = 2;   // colour type RGB
	ihdr[10] = ihdr[11] = ihdr[12] = 0;
	bad = fwrite(sig, 1, 8, f) != 8 || write_chunk(f, "IHDR", ihdr, 13) || write_chunk(f, "IDAT", z, (uint32_t)z_len) ||
	      write_chunk(f, "IEND", NULL, 0);
	free(z);
	bad |= fclose(f) != 0;
	if (bad || rename(tmp, path)) {
		unlink(tmp);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	char path[4096];
	if (argc > 1) {
		if (strlen(argv[1]) >= sizeof(path)) {
			fprintf(stderr, "q3s-screenshot: output path too long\n");
			return 2;
		}
		snprintf(path, sizeof(path), "%s", argv[1]);
	} else {
		const char *dir = "/home/steamos/Pictures/Screenshots";
		mkdir("/home/steamos/Pictures", 0755);
		mkdir(dir, 0755);
		time_t t = time(NULL);
		struct tm tm;
		localtime_r(&t, &tm);
		char stamp[32];
		strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
		snprintf(path, sizeof(path), "%s/q3s-%s.png", dir, stamp);
	}

	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return die("/dev/dri/card0");
	// Primary planes are listed only to clients that ask for every plane; the panel image is on primary planes.
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 };
	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))
		return die("DRM_CLIENT_CAP_UNIVERSAL_PLANES");
	uint32_t crtc = 0, plane = 0, fb_id = 0;
	uint8_t *copy = NULL;
	struct drm_mode_fb_cmd2 fb;
	int tries = 0, consistent = 0;
	for (; tries < 20 && !consistent; tries++) {
	fb_id = find_fb(fd, &crtc, &plane);
	if (!fb_id) {
		fprintf(stderr, "q3s-screenshot: no plane shows a framebuffer (is SteamVR running?)\n");
		return 1;
	}
	memset(&fb, 0, sizeof(fb));
	fb.fb_id = fb_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETFB2, &fb))
		return die("GETFB2");
	if (!fb.handles[0]) {
		fprintf(stderr, "q3s-screenshot: no buffer handle (needs root)\n");
		return 1;
	}
	const uint64_t mod = (fb.flags & DRM_MODE_FB_MODIFIERS) ? fb.modifier[0] : DRM_FORMAT_MOD_LINEAR;
	if ((fb.pixel_format != DRM_FORMAT_XRGB8888 && fb.pixel_format != DRM_FORMAT_ARGB8888) ||
	    mod != DRM_FORMAT_MOD_LINEAR || fb.width != 1920 || fb.height != 3664 || fb.pitches[0] < fb.width * 4) {
		fprintf(stderr, "q3s-screenshot: framebuffer %u is %ux%u, format 0x%08x, modifier 0x%llx, pitch %u: not the "
		        "linear 1920x3664 XRGB8888 panel image this tool reads\n", fb_id, fb.width, fb.height,
		        fb.pixel_format, (unsigned long long)mod, fb.pitches[0]);
		return 1;
	}
	struct drm_prime_handle prime = { .handle = fb.handles[0], .flags = DRM_CLOEXEC };
	if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime))
		return die("PRIME_HANDLE_TO_FD");
	const size_t size = (size_t)fb.offsets[0] + (size_t)fb.pitches[0] * fb.height;
	uint8_t *map = mmap(NULL, size, PROT_READ, MAP_SHARED, prime.fd, 0);
	if (map == MAP_FAILED)
		return die("mmap");
	if (!copy && !(copy = malloc(size)))
		return die("malloc");
	// One sequential copy (the mapping is uncached; reading it column by column took 0.4 s).
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	ioctl(prime.fd, DMA_BUF_IOCTL_SYNC, &sync);
	memcpy(copy, map, size);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	ioctl(prime.fd, DMA_BUF_IOCTL_SYNC, &sync);
	munmap(map, size);
	close(prime.fd);
	struct drm_mode_get_plane after = { .plane_id = plane };
	consistent = !ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &after) && after.fb_id == fb_id;
	}
	if (!consistent)
		fprintf(stderr, "q3s-screenshot: the display moved on during every copy; the last one may show a tear\n");

	// Each eye's half of the panel, 1920 x 1832, upright as the user sees it: 1832 wide, 1920 high. lens.h's
	// PanelPoint: the user's horizontal axis runs along the half's 1832 rows, reversed, and the vertical (down) along
	// the 1920 columns. Output: left eye (top half) on the left, right eye on the right, 3664 x 1920.
	const uint32_t eye_w = 1832, eye_h = 1920, out_w = 2 * eye_w, out_h = eye_h;
	uint8_t *rgb = malloc((size_t)out_w * out_h * 3);
	if (!rgb)
		return die("malloc");
	const uint8_t *px = copy + fb.offsets[0];
	for (uint32_t eye = 0; eye < 2; eye++)
		for (uint32_t y = 0; y < eye_h; y++)
			for (uint32_t x = 0; x < eye_w; x++) {
				const uint32_t pcol = y, prow = eye * eye_w + (eye_w - 1 - x);
				const uint8_t *s = px + (size_t)prow * fb.pitches[0] + (size_t)pcol * 4;   // B G R X
				uint8_t *d = rgb + ((size_t)y * out_w + eye * eye_w + x) * 3;
				d[0] = s[2];
				d[1] = s[1];
				d[2] = s[0];
			}
	free(copy);
	close(fd);

	if (write_png(path, rgb, out_w, out_h)) {
		fprintf(stderr, "q3s-screenshot: cannot write %s\n", path);
		return 1;
	}
	free(rgb);
	if (!strncmp(path, "/home/steamos/", 14) && chown(path, 1000, 1000) != 0)
		fprintf(stderr, "q3s-screenshot: chown %s: %s\n", path, strerror(errno));
	printf("%s (%d %s)\n", path, tries, tries == 1 ? "copy" : "copies");
	return 0;
}
