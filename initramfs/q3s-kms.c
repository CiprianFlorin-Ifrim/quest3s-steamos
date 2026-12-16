// q3s-kms: display test and bring-up tool for the Quest 3S panel (msm_drm, SDE). It uses only the kernel's DRM
// ioctls and uapi headers: no libdrm, no other library. It runs in SteamOS and in the initramfs.
//
// Usage: q3s-kms [-t secs] [-m hz] [-p plane[,plane]] [-v] <command> [arg]
//   report          Show connectors, modes, CRTCs, planes, driver limits and the backlight. Changes nothing.
//   grab <file.ppm> [step]
//                   Read the framebuffers that the planes of the panel's CRTC scan out, whichever program owns
//                   them, and write the composed picture as a PPM image, taking every step-th pixel (default 4).
//                   Needs root (DRM_IOCTL_MODE_GETFB2 returns buffer handles to CAP_SYS_ADMIN). Changes nothing.
//                   It reads the buffer the planes point at; when a program redraws every frame, a grab can catch
//                   a buffer that the GPU is already rewriting, so take two.
//   props           Print every property value of every connector, CRTC and plane, one per line, for diffs.
//                   Blob properties print their length and a checksum. Changes nothing.
//   show            Light the panel with a test pattern on two half-width planes (left and right half).
//   single          The same pattern on one 1920-wide plane. On the Quest 3S panel the driver accepts it, but only a
//                   strip at one edge shows the frame: this panel needs one plane per layer mixer (show).
//   flip            A moving band with page flips; prints the flip timing every second.
//   vsync           The same as flip, with a CRTC sequence event queued for every frame (as Mesa's display code
//                   does), which turns vblank interrupts on. Compares the flip-event, sequence-event and SDE
//                   hardware vsync times (/sys/class/drm/card0-sde-crtc-0/vsync_event).
//   mode <hz>       The same as show, in the 1920x3664 mode with this refresh rate (120, 90, 80 or 72).
//   cycle <n>       Turn the panel on and off n times (on for -t seconds, default 2).
//   backlight <n>   Show the pattern and set the backlight to n (or "ramp": max to 0 and back), then restore it.
//   splash <file>   The boot logo: show a whole-panel XRGB8888 image (1920x3664, from tools/bootlogo; "-" reads it
//                   from stdin) and leave it on for the next program. It takes over from the bootloader's splash as
//                   mesa/patches/0006 does, drops DRM master and keeps the device open (closing it would turn the
//                   screen off), and exits when another program has replaced its picture, or after -t seconds
//                   (default 120).
// Options:
//   -t secs   How long to hold the picture (default 30; 0 = until Ctrl+C).
//   -m hz     The refresh rate for show, single, flip, cycle and backlight (default: the panel's preferred mode).
//   -p list   Use these plane ids instead of searching for planes the driver accepts.
//   -v        Print every rejected plane layout.
//   -H heap   Allocate the framebuffers from /dev/dma_heap/<heap> (Turnip on KGSL exports from "system"), fill
//             them with the CPU under DMA_BUF_IOCTL_SYNC, and import them into msm_drm (PRIME), as the Vulkan
//             display WSI does with GPU memory. Without -H they are msm_drm dumb buffers.
// The picture is held until the timeout or Ctrl+C, then the panel is turned off. When a commit fails, the tool
// repeats it as a TEST_ONLY commit with DRM debug logging on and prints the kernel's log for it.
#define _GNU_SOURCE
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PANEL_W 1920
#define PANEL_H 3664
#define MAXPROPS 160
#define MAXPLANES 64
#define MAXMODES 64
#define U64(p) ((uint64_t)(uintptr_t)(p))

static volatile sig_atomic_t stop;
static int verbose, heap_mode, bringup_first;
static const char *heap_name = "system";

static void on_signal(int sig) { (void)sig; stop = 1; }

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r == -1 ? -errno : 0;
}

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void die(const char *what, int err)
{
	fprintf(stderr, "q3s-kms: %s: %s\n", what, strerror(err < 0 ? -err : err));
	exit(1);
}

// ---- properties ----

struct props {
	uint32_t n, id[MAXPROPS];
	uint64_t val[MAXPROPS];
	char name[MAXPROPS][DRM_PROP_NAME_LEN];
};

static int get_props(int fd, uint32_t obj, uint32_t type, struct props *p)
{
	struct drm_mode_obj_get_properties g = { .obj_id = obj, .obj_type = type, .count_props = MAXPROPS,
						 .props_ptr = U64(p->id), .prop_values_ptr = U64(p->val) };
	if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &g)) return -1;
	p->n = g.count_props < MAXPROPS ? g.count_props : MAXPROPS;
	for (uint32_t i = 0; i < p->n; i++) {
		struct drm_mode_get_property gp = { .prop_id = p->id[i] };
		p->name[i][0] = 0;
		if (!xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp)) memcpy(p->name[i], gp.name, DRM_PROP_NAME_LEN);
		p->name[i][DRM_PROP_NAME_LEN - 1] = 0;
	}
	return 0;
}

static int pidx(const struct props *p, const char *name)
{
	for (uint32_t i = 0; i < p->n; i++)
		if (!strcmp(p->name[i], name)) return (int)i;
	return -1;
}

static uint32_t pid(const struct props *p, const char *name, const char *obj)
{
	int i = pidx(p, name);
	if (i < 0) { fprintf(stderr, "q3s-kms: %s has no property %s\n", obj, name); exit(1); }
	return p->id[i];
}

static char *get_blob(int fd, uint32_t id, uint32_t *len)
{
	struct drm_mode_get_blob b = { .blob_id = id };
	if (!id || xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &b) || !b.length) return NULL;
	char *data = calloc(1, b.length + 1);
	b.data = U64(data);
	if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &b)) { free(data); return NULL; }
	*len = b.length;
	return data;
}

// ---- device ----

struct plane {
	uint32_t id, crtc, fb, possible;
	int type, xr24;
	struct props p;
};

struct dev {
	int fd;
	uint32_t conn, enc, crtc;
	int crtc_idx;
	struct drm_mode_modeinfo modes[MAXMODES];
	int nmodes;
	struct props kp, cp;
	struct plane pl[MAXPLANES];
	int npl;
};

static struct dev D;

static const char *conn_type(uint32_t t)
{
	switch (t) {
	case DRM_MODE_CONNECTOR_DSI: return "DSI";
	case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
	case DRM_MODE_CONNECTOR_VIRTUAL: return "Virtual";
	case DRM_MODE_CONNECTOR_WRITEBACK: return "Writeback";
	default: return "other";
	}
}

static void print_caps_blob(int fd, const struct props *p, const char *who)
{
	int i = pidx(p, "capabilities");
	uint32_t len;
	char *s = i < 0 ? NULL : get_blob(fd, (uint32_t)p->val[i], &len);
	if (!s) return;
	printf("  %s driver limits:\n", who);
	for (char *line = strtok(s, "\n"); line; line = strtok(NULL, "\n")) {
		if (strstr(line, "formats") || !*line) continue;
		printf("    %.150s\n", line);
	}
	free(s);
}

static int discover(struct dev *d, int print)
{
	uint32_t crtcs[16], conns[16], encs[16];
	struct drm_mode_card_res r = { 0 };
	int e = xioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &r);
	if (e) die("GETRESOURCES", e);
	if (r.count_crtcs > 16 || r.count_connectors > 16 || r.count_encoders > 16) die("too many objects", EOVERFLOW);
	r.count_fbs = 0;
	r.crtc_id_ptr = U64(crtcs); r.connector_id_ptr = U64(conns); r.encoder_id_ptr = U64(encs);
	if ((e = xioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &r))) die("GETRESOURCES", e);

	d->conn = 0;
	for (uint32_t i = 0; i < r.count_connectors; i++) {
		struct drm_mode_modeinfo modes[MAXMODES];
		struct drm_mode_get_connector c = { .connector_id = conns[i] };
		if ((e = xioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c))) die("GETCONNECTOR", e);
		uint32_t n = c.count_modes < MAXMODES ? c.count_modes : MAXMODES;
		c.count_modes = n; c.count_props = 0; c.count_encoders = 0;
		c.modes_ptr = U64(modes);
		if ((e = xioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c))) die("GETCONNECTOR", e);
		int panel = 0;
		for (uint32_t k = 0; k < n; k++)
			if (modes[k].hdisplay == PANEL_W && modes[k].vdisplay == PANEL_H) panel = 1;
		if (print)
			printf("connector %u: %s-%u, %s, encoder %u, %u modes%s\n", c.connector_id, conn_type(c.connector_type),
			       c.connector_type_id, c.connection == 1 ? "connected" : c.connection == 2 ? "disconnected" : "unknown",
			       c.encoder_id, n, panel ? "  <- the panel" : "");
		if (panel && c.connection == 1 && !d->conn) {
			d->conn = c.connector_id;
			d->enc = c.encoder_id;
			d->nmodes = (int)n;
			memcpy(d->modes, modes, n * sizeof(modes[0]));
			if (print)
				for (uint32_t k = 0; k < n; k++)
					printf("  mode %s: %ux%u at %u Hz, clock %u kHz, htotal %u, vtotal %u%s\n", modes[k].name,
					       modes[k].hdisplay, modes[k].vdisplay, modes[k].vrefresh, modes[k].clock, modes[k].htotal,
					       modes[k].vtotal, modes[k].type & DRM_MODE_TYPE_PREFERRED ? ", preferred" : "");
		}
	}
	if (!d->conn) { fprintf(stderr, "q3s-kms: no connected connector with a %ux%u mode\n", PANEL_W, PANEL_H); exit(1); }
	if (get_props(d->fd, d->conn, DRM_MODE_OBJECT_CONNECTOR, &d->kp)) die("connector properties", errno);

	// The CRTC: the one the panel's encoder drives now, else the first one the encoder can drive.
	d->crtc = 0;
	uint32_t possible = 0;
	for (uint32_t i = 0; i < r.count_encoders; i++) {
		struct drm_mode_get_encoder en = { .encoder_id = encs[i] };
		if (xioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &en)) continue;
		if (print) printf("encoder %u: type %u, crtc %u, possible crtcs 0x%x\n", en.encoder_id, en.encoder_type, en.crtc_id, en.possible_crtcs);
		if (en.encoder_id == d->enc) { d->crtc = en.crtc_id; possible = en.possible_crtcs; }
	}
	if (!d->crtc && !d->enc) possible = (1u << r.count_crtcs) - 1;
	for (uint32_t i = 0; i < r.count_crtcs && !d->crtc; i++)
		if (possible & (1u << i)) d->crtc = crtcs[i];
	d->crtc_idx = -1;
	for (uint32_t i = 0; i < r.count_crtcs; i++)
		if (crtcs[i] == d->crtc) d->crtc_idx = (int)i;
	if (d->crtc_idx < 0) { fprintf(stderr, "q3s-kms: no CRTC for the panel\n"); exit(1); }
	if (get_props(d->fd, d->crtc, DRM_MODE_OBJECT_CRTC, &d->cp)) die("CRTC properties", errno);
	if (print) {
		for (uint32_t i = 0; i < r.count_crtcs; i++) {
			struct drm_mode_crtc c = { .crtc_id = crtcs[i] };
			if (xioctl(d->fd, DRM_IOCTL_MODE_GETCRTC, &c)) continue;
			printf("crtc %u: %s, fb %u%s%s\n", c.crtc_id, c.mode_valid ? "on" : "off", c.fb_id, c.mode_valid ? ", mode " : "",
			       c.mode_valid ? c.mode.name : "");
		}
		printf("panel: connector %u, encoder %u, crtc %u (index %d)\n", d->conn, d->enc, d->crtc, d->crtc_idx);
		print_caps_blob(d->fd, &d->cp, "crtc");
	}

	uint32_t ids[MAXPLANES];
	struct drm_mode_get_plane_res pr = { .count_planes = MAXPLANES, .plane_id_ptr = U64(ids) };
	if ((e = xioctl(d->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr))) die("GETPLANERESOURCES", e);
	d->npl = pr.count_planes < MAXPLANES ? (int)pr.count_planes : MAXPLANES;
	for (int i = 0; i < d->npl; i++) {
		struct plane *p = &d->pl[i];
		uint32_t fmts[256];
		struct drm_mode_get_plane gp = { .plane_id = ids[i], .count_format_types = 256, .format_type_ptr = U64(fmts) };
		if ((e = xioctl(d->fd, DRM_IOCTL_MODE_GETPLANE, &gp))) die("GETPLANE", e);
		p->id = gp.plane_id; p->crtc = gp.crtc_id; p->fb = gp.fb_id; p->possible = gp.possible_crtcs;
		p->xr24 = 0;
		for (uint32_t k = 0; k < gp.count_format_types && k < 256; k++)
			if (fmts[k] == DRM_FORMAT_XRGB8888) p->xr24 = 1;
		get_props(d->fd, p->id, DRM_MODE_OBJECT_PLANE, &p->p);
		int t = pidx(&p->p, "type");
		p->type = t < 0 ? -1 : (int)p->p.val[t];
		if (print) {
			int z = pidx(&p->p, "zpos");
			printf("plane %u: %s, crtc %u, fb %u, possible crtcs 0x%x, XR24 %s, zpos %s\n", p->id,
			       p->type == 1 ? "primary" : p->type == 0 ? "overlay" : p->type == 2 ? "cursor" : "?", p->crtc, p->fb,
			       p->possible, p->xr24 ? "yes" : "no", z < 0 ? "-" : (p->p.val[z] ? "set" : "0"));
		}
	}
	if (print && d->npl) print_caps_blob(d->fd, &d->pl[0].p, "plane (first)");
	return 0;
}

// ---- atomic requests ----

struct ent { uint32_t obj, prop; uint64_t val; };
struct req { int n; struct ent e[512]; };

static void radd(struct req *r, uint32_t obj, uint32_t prop, uint64_t val)
{
	if (r->n >= 512) { fprintf(stderr, "q3s-kms: request too large\n"); exit(1); }
	r->e[r->n++] = (struct ent){ obj, prop, val };
}

static int rcommit(int fd, const struct req *r, uint32_t flags, uint64_t user_data)
{
	uint32_t objs[64], cnt[64], props[512];
	uint64_t vals[512];
	int no = 0, np = 0;
	for (int i = 0; i < r->n; i++) {
		int k;
		for (k = 0; k < no && objs[k] != r->e[i].obj; k++) ;
		if (k == no) { if (no == 64) return -E2BIG; objs[no] = r->e[i].obj; cnt[no++] = 0; }
	}
	for (int k = 0; k < no; k++)
		for (int i = 0; i < r->n; i++)
			if (r->e[i].obj == objs[k]) { props[np] = r->e[i].prop; vals[np++] = r->e[i].val; cnt[k]++; }
	struct drm_mode_atomic a = { .flags = flags, .count_objs = (uint32_t)no, .objs_ptr = U64(objs),
				     .count_props_ptr = U64(cnt), .props_ptr = U64(props), .prop_values_ptr = U64(vals),
				     .user_data = user_data };
	return xioctl(fd, DRM_IOCTL_MODE_ATOMIC, &a);
}

// ---- kernel log ----

static int kmsg_open(void)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0) lseek(fd, 0, SEEK_END);
	return fd;
}

// all = 1: every line except object refcount noise. all = 0: only warnings and errors, and underrun / timeout lines.
static int kmsg_print(int kfd, int all, int max)
{
	char buf[4096];
	int shown = 0;
	if (kfd < 0) return 0;
	for (;;) {
		ssize_t n = read(kfd, buf, sizeof(buf) - 1);
		if (n < 0 && errno == EPIPE) continue;
		if (n <= 0) break;
		buf[n] = 0;
		char *msg = strchr(buf, ';');
		if (!msg) continue;
		*msg++ = 0;
		char *nl = strchr(msg, '\n');
		if (nl) *nl = 0;
		int pri = atoi(buf) & 7;
		if (strstr(msg, "drm_mode_object") || strstr(msg, "systemd")) continue;
		if (!all && pri > 4 && !strcasestr(msg, "underrun") && !strcasestr(msg, "overflow") && !strcasestr(msg, "timeout")) continue;
		if (shown++ < max) printf("    | %.220s\n", msg);
	}
	if (shown > max) printf("    | ... %d more lines\n", shown - max);
	return shown;
}

static void write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return;
	if (write(fd, s, strlen(s)) < 0) { /* best effort */ }
	close(fd);
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return 0;
}

// Repeat a failed commit as TEST_ONLY with DRM debug logging on, and print what the kernel logged.
static void explain(int fd, const struct req *r, uint32_t flags)
{
	char old[32] = "0";
	read_file("/sys/module/drm/parameters/debug", old, sizeof(old));
	int kfd = kmsg_open();
	write_file("/sys/module/drm/parameters/debug", "0x16");
	int e = rcommit(fd, r, flags | DRM_MODE_ATOMIC_TEST_ONLY, 0);
	write_file("/sys/module/drm/parameters/debug", old);
	printf("  kernel log for a TEST_ONLY repeat (%s), drm.debug=0x16:\n", e ? strerror(-e) : "accepted this time");
	if (!kmsg_print(kfd, 1, 60)) printf("    | (nothing)\n");
	if (kfd >= 0) close(kfd);
}

// ---- buffers and pattern ----

struct fb { uint32_t w, h, pitch, handle, id; uint64_t size; uint32_t *px; };

static int fb_create(int fd, struct fb *f, uint32_t w, uint32_t h)
{
	struct drm_mode_create_dumb c = { .width = w, .height = h, .bpp = 32 };
	int e = xioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c);
	if (e) return e;
	struct drm_mode_map_dumb m = { .handle = c.handle };
	if ((e = xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m))) return e;
	void *px = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
	if (px == MAP_FAILED) return -errno;
	struct drm_mode_fb_cmd2 a = { .width = w, .height = h, .pixel_format = DRM_FORMAT_XRGB8888 };
	a.handles[0] = c.handle; a.pitches[0] = c.pitch;
	if ((e = xioctl(fd, DRM_IOCTL_MODE_ADDFB2, &a))) return e;
	*f = (struct fb){ w, h, c.pitch, c.handle, a.fb_id, c.size, px };
	return 0;
}

static void draw_pattern(uint32_t *px, uint32_t stride, uint32_t w, uint32_t h);

// A framebuffer on a dma-buf from /dev/dma_heap/system, drawn by the CPU with cache maintenance, imported by PRIME.
static int fb_create_heap(int fd, struct fb *f, uint32_t w, uint32_t h)
{
	uint32_t pitch = w * 4;
	uint64_t size = (uint64_t)pitch * h;
	char hpath[128];
	snprintf(hpath, sizeof(hpath), "/dev/dma_heap/%s", heap_name);
	int hfd = open(hpath, O_RDONLY | O_CLOEXEC);
	if (hfd < 0) return -errno;
	struct dma_heap_allocation_data a = { .len = size, .fd_flags = O_RDWR | O_CLOEXEC };
	int e = xioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &a);
	close(hfd);
	if (e) return e;
	void *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, (int)a.fd, 0);
	if (px == MAP_FAILED) return -errno;
	// Import first: the heap's DMA_BUF_IOCTL_SYNC maintains the caches only for devices already attached.
	struct drm_prime_handle ph = { .fd = (int)a.fd };
	if ((e = xioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph))) return e;
	struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
	if ((e = xioctl((int)a.fd, DMA_BUF_IOCTL_SYNC, &sync))) return e;
	draw_pattern(px, w, w, h);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
	if ((e = xioctl((int)a.fd, DMA_BUF_IOCTL_SYNC, &sync))) return e;
	struct drm_mode_fb_cmd2 c = { .width = w, .height = h, .pixel_format = DRM_FORMAT_XRGB8888 };
	c.handles[0] = ph.handle; c.pitches[0] = pitch;
	if ((e = xioctl(fd, DRM_IOCTL_MODE_ADDFB2, &c))) return e;
	close((int)a.fd);
	*f = (struct fb){ w, h, pitch, ph.handle, c.fb_id, size, px };
	printf("framebuffer on a %s dma-buf, drawn by the CPU, imported by PRIME\n", hpath);
	return 0;
}

static void fb_destroy(int fd, struct fb *f)
{
	if (!f->id) return;
	munmap(f->px, f->size);
	xioctl(fd, DRM_IOCTL_MODE_RMFB, &f->id);
	struct drm_mode_destroy_dumb dd = { .handle = f->handle };
	xioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
	f->id = 0;
}

// Eight colour bars across the width, an 8-pixel white border and a white diagonal from the top-left corner.
static void draw_pattern(uint32_t *px, uint32_t stride, uint32_t w, uint32_t h)
{
	static const uint32_t bars[8] = { 0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00, 0xFF00FF, 0xFF0000, 0x0000FF, 0x404040 };
	uint32_t *row = malloc(w * 4), *white = malloc(w * 4);
	for (uint32_t x = 0; x < w; x++) {
		row[x] = (x < 8 || x >= w - 8) ? 0xFFFFFF : bars[x * 8 / w];
		white[x] = 0xFFFFFF;
	}
	for (uint32_t y = 0; y < h; y++) memcpy(px + (size_t)y * stride, (y < 8 || y >= h - 8) ? white : row, w * 4);
	for (uint32_t y = 0; y < h; y++) {
		uint32_t x = (uint32_t)((uint64_t)y * (w - 8) / (h - 1));
		for (uint32_t k = 0; k < 8; k++) px[(size_t)y * stride + x + k] = 0xFFFFFF;
	}
	free(row);
	free(white);
}

// ---- layouts ----

struct layout { int n; struct plane *p[2]; };

static void add_plane(struct req *r, struct plane *p, uint32_t crtc, uint32_t fb, uint32_t sx, uint32_t sw, uint32_t dx, uint32_t dw)
{
	const char *o = "plane";
	radd(r, p->id, pid(&p->p, "FB_ID", o), fb);
	radd(r, p->id, pid(&p->p, "CRTC_ID", o), crtc);
	radd(r, p->id, pid(&p->p, "SRC_X", o), (uint64_t)sx << 16);
	radd(r, p->id, pid(&p->p, "SRC_Y", o), 0);
	radd(r, p->id, pid(&p->p, "SRC_W", o), (uint64_t)sw << 16);
	radd(r, p->id, pid(&p->p, "SRC_H", o), (uint64_t)PANEL_H << 16);
	radd(r, p->id, pid(&p->p, "CRTC_X", o), dx);
	radd(r, p->id, pid(&p->p, "CRTC_Y", o), 0);
	radd(r, p->id, pid(&p->p, "CRTC_W", o), dw);
	radd(r, p->id, pid(&p->p, "CRTC_H", o), PANEL_H);
	int z = pidx(&p->p, "zpos");
	if (z >= 0) radd(r, p->id, p->p.id[z], 0);
}

static void add_layout_planes(struct req *r, const struct layout *l, uint32_t fb)
{
	if (l->n == 1) add_plane(r, l->p[0], D.crtc, fb, 0, PANEL_W, 0, PANEL_W);
	else {
		add_plane(r, l->p[0], D.crtc, fb, 0, PANEL_W / 2, 0, PANEL_W / 2);
		add_plane(r, l->p[1], D.crtc, fb, PANEL_W / 2, PANEL_W / 2, PANEL_W / 2, PANEL_W / 2);
	}
}

static int in_layout(const struct layout *l, const struct plane *p)
{
	for (int i = 0; i < l->n; i++)
		if (l->p[i] == p) return 1;
	return 0;
}

static void build_on(struct req *r, const struct layout *l, uint32_t mode_blob, uint32_t fb)
{
	r->n = 0;
	radd(r, D.conn, pid(&D.kp, "CRTC_ID", "connector"), D.crtc);
	radd(r, D.crtc, pid(&D.cp, "MODE_ID", "crtc"), mode_blob);
	radd(r, D.crtc, pid(&D.cp, "ACTIVE", "crtc"), 1);
	add_layout_planes(r, l, fb);
	for (int i = 0; i < D.npl; i++) {   // planes left on this CRTC (the splash planes, an earlier layout) go off
		struct plane *p = &D.pl[i];
		if (p->crtc == D.crtc && !in_layout(l, p)) {
			radd(r, p->id, pid(&p->p, "FB_ID", "plane"), 0);
			radd(r, p->id, pid(&p->p, "CRTC_ID", "plane"), 0);
		}
	}
}

static void build_off(struct req *r)
{
	r->n = 0;
	radd(r, D.conn, pid(&D.kp, "CRTC_ID", "connector"), 0);
	radd(r, D.crtc, pid(&D.cp, "MODE_ID", "crtc"), 0);
	radd(r, D.crtc, pid(&D.cp, "ACTIVE", "crtc"), 0);
	for (int i = 0; i < D.npl; i++) {
		struct plane *p = &D.pl[i];
		if (p->crtc == D.crtc) {
			radd(r, p->id, pid(&p->p, "FB_ID", "plane"), 0);
			radd(r, p->id, pid(&p->p, "CRTC_ID", "plane"), 0);
		}
	}
}

static void track_on(const struct layout *l)
{
	for (int i = 0; i < D.npl; i++) {
		struct plane *p = &D.pl[i];
		if (in_layout(l, p)) p->crtc = D.crtc;
		else if (p->crtc == D.crtc) p->crtc = 0;
	}
}

static void track_off(void)
{
	for (int i = 0; i < D.npl; i++)
		if (D.pl[i].crtc == D.crtc) D.pl[i].crtc = 0;
}

static struct plane *plane_by_id(uint32_t id)
{
	for (int i = 0; i < D.npl; i++)
		if (D.pl[i].id == id) return &D.pl[i];
	return NULL;
}

static int usable(const struct plane *p)
{
	return p->xr24 && (p->possible & (1u << D.crtc_idx)) && (p->crtc == 0 || p->crtc == D.crtc);
}

// Find planes the driver accepts for a modeset with this buffer: n = 1 (full width) or 2 (left and right half).
static int find_layout(int n, const char *force, uint32_t blob, uint32_t fb, struct layout *out)
{
	struct req r;
	if (force) {
		out->n = 0;
		char *s = strdup(force);
		for (char *t = strtok(s, ","); t && out->n < 2; t = strtok(NULL, ",")) {
			struct plane *p = plane_by_id((uint32_t)strtoul(t, NULL, 10));
			if (!p) { fprintf(stderr, "q3s-kms: no plane %s\n", t); exit(1); }
			out->p[out->n++] = p;
		}
		free(s);
		if (out->n != n) { fprintf(stderr, "q3s-kms: -p needs %d plane id(s) here\n", n); exit(1); }
		build_on(&r, out, blob, fb);
		int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
		if (!e) return 0;
		printf("planes %s rejected: %s\n", force, strerror(-e));
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
		return -1;
	}
	struct plane *cand[MAXPLANES];
	int nc = 0, tried = 0;
	struct layout first = { 0 };
	for (int i = 0; i < D.npl; i++)
		if (usable(&D.pl[i])) cand[nc++] = &D.pl[i];
	for (int i = 0; i < nc; i++) {
		for (int j = (n == 1 ? i : i + 1); j < (n == 1 ? i + 1 : nc); j++) {
			struct layout l = { .n = n, .p = { cand[i], n == 2 ? cand[j] : NULL } };
			if (!tried++) first = l;
			build_on(&r, &l, blob, fb);
			int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
			if (!e) { *out = l; return tried; }
			if (verbose) {
				if (n == 1) printf("  plane %u: %s\n", l.p[0]->id, strerror(-e));
				else printf("  planes %u + %u: %s\n", l.p[0]->id, l.p[1]->id, strerror(-e));
			}
		}
	}
	printf("the driver accepted no %s layout (%d tried, %d usable planes)\n", n == 1 ? "one-plane" : "two-plane", tried, nc);
	if (tried) {
		build_on(&r, &first, blob, fb);
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
	}
	return -1;
}

static void print_layout(const struct layout *l)
{
	if (l->n == 1) printf("plane %u, full width (src 0..%u)\n", l->p[0]->id, PANEL_W);
	else printf("plane %u left (src 0..%u), plane %u right (src %u..%u)\n", l->p[0]->id, PANEL_W / 2, l->p[1]->id, PANEL_W / 2, PANEL_W);
}

// ---- panel on / off ----

static uint32_t mode_blob;
static int panel_on, cur_mode;

static int pick_mode(int hz)
{
	for (int i = 0; i < D.nmodes; i++) {
		struct drm_mode_modeinfo *m = &D.modes[i];
		if (m->hdisplay != PANEL_W || m->vdisplay != PANEL_H) continue;
		if (hz ? (int)m->vrefresh == hz : (m->type & DRM_MODE_TYPE_PREFERRED) != 0) return i;
	}
	if (hz) { fprintf(stderr, "q3s-kms: the panel has no %d Hz mode\n", hz); exit(1); }
	for (int i = 0; i < D.nmodes; i++)
		if (D.modes[i].hdisplay == PANEL_W && D.modes[i].vdisplay == PANEL_H) return i;
	return 0;
}

static void set_mode_blob(int hz)
{
	int mi = cur_mode = pick_mode(hz);
	struct drm_mode_create_blob b = { .data = U64(&D.modes[mi]), .length = sizeof(D.modes[mi]) };
	int e = xioctl(D.fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &b);
	if (e) die("CREATEPROPBLOB", e);
	mode_blob = b.blob_id;
	printf("mode %s: %u Hz, clock %u kHz, htotal %u, vtotal %u\n", D.modes[mi].name, D.modes[mi].vrefresh, D.modes[mi].clock,
	       D.modes[mi].htotal, D.modes[mi].vtotal);
}

static int do_on(const struct layout *l, uint32_t fb)
{
	struct req r;
	build_on(&r, l, mode_blob, fb);
	double t0 = now_ms();
	int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
	if (e) {
		printf("panel on: commit failed: %s\n", strerror(-e));
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
		return e;
	}
	track_on(l);
	panel_on = 1;
	printf("panel on: commit took %.0f ms\n", now_ms() - t0);
	return 0;
}

// Bring the CRTC up with the mode and no planes (black), as a display server can before its first frame,
// so that the first commit with planes is a plain flip. Prints how long the blocking commit took.
static int do_bringup(void)
{
	struct req r;
	r.n = 0;
	radd(&r, D.conn, pid(&D.kp, "CRTC_ID", "connector"), D.crtc);
	radd(&r, D.crtc, pid(&D.cp, "MODE_ID", "crtc"), mode_blob);
	radd(&r, D.crtc, pid(&D.cp, "ACTIVE", "crtc"), 1);
	for (int i = 0; i < D.npl; i++) {
		struct plane *p = &D.pl[i];
		if (p->crtc == D.crtc) {
			radd(&r, p->id, pid(&p->p, "FB_ID", "plane"), 0);
			radd(&r, p->id, pid(&p->p, "CRTC_ID", "plane"), 0);
		}
	}
	double t0 = now_ms();
	int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
	if (e) {
		printf("bring-up without planes: commit failed: %s\n", strerror(-e));
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
		return e;
	}
	track_off();
	printf("bring-up without planes: commit took %.0f ms\n", now_ms() - t0);
	return 0;
}

static int do_off(void)
{
	struct req r;
	build_off(&r);
	double t0 = now_ms();
	int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
	if (e) {
		printf("panel off: commit failed: %s\n", strerror(-e));
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
		return e;
	}
	track_off();
	panel_on = 0;
	printf("panel off: commit took %.0f ms\n", now_ms() - t0);
	return 0;
}

// ---- splash ----

// Qualcomm's SDE driver, as Meta ships it, keeps the bootloader's splash setup (timing engine, panel, compression)
// through the first commit on the CRTC and reports the CRTC and the splash planes as off; a display brought up in that
// commit stays dark, and a commit that turns the CRTC off changes nothing. So, when the CRTC is on: a commit in its
// current mode with every plane on it off (this ends the splash state), then the CRTC off. The next commit then goes
// through the driver's full power-on (prd-30, mesa/patches/0006).
static int splash_take_over(void)
{
	struct drm_mode_crtc c = { .crtc_id = D.crtc };
	int e = xioctl(D.fd, DRM_IOCTL_MODE_GETCRTC, &c);
	if (e) { printf("splash: GETCRTC: %s\n", strerror(-e)); return e; }
	if (!c.mode_valid) { printf("splash: the CRTC is off, no take-over needed\n"); return 0; }
	struct drm_mode_create_blob b = { .data = U64(&c.mode), .length = sizeof(c.mode) };
	if ((e = xioctl(D.fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &b))) { printf("splash: CREATEPROPBLOB: %s\n", strerror(-e)); return e; }
	struct req r;
	r.n = 0;
	radd(&r, D.conn, pid(&D.kp, "CRTC_ID", "connector"), D.crtc);
	radd(&r, D.crtc, pid(&D.cp, "MODE_ID", "crtc"), b.blob_id);
	radd(&r, D.crtc, pid(&D.cp, "ACTIVE", "crtc"), 1);
	for (int i = 0; i < D.npl; i++) {
		struct plane *p = &D.pl[i];
		if (p->crtc == D.crtc) {
			radd(&r, p->id, pid(&p->p, "FB_ID", "plane"), 0);
			radd(&r, p->id, pid(&p->p, "CRTC_ID", "plane"), 0);
		}
	}
	double t0 = now_ms();
	e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET, 0);
	if (e) {
		printf("splash: take-over commit in %s failed: %s\n", c.mode.name, strerror(-e));
		explain(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET);
	} else {
		track_off();
		printf("splash: took over the CRTC in %s (%.0f ms)\n", c.mode.name, now_ms() - t0);
		r.n = 0;
		radd(&r, D.crtc, pid(&D.cp, "ACTIVE", "crtc"), 0);
		t0 = now_ms();
		if ((e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_ALLOW_MODESET, 0))) printf("splash: CRTC off failed: %s\n", strerror(-e));
		else printf("splash: CRTC off (%.0f ms)\n", now_ms() - t0);
	}
	xioctl(D.fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &(struct drm_mode_destroy_blob){ b.blob_id });
	return e;
}

// The framebuffer that plane id scans out now, or 0.
static uint32_t plane_fb(uint32_t id)
{
	struct drm_mode_get_plane g = { .plane_id = id };
	return xioctl(D.fd, DRM_IOCTL_MODE_GETPLANE, &g) ? 0 : g.fb_id;
}

// The name of a SteamVR process that is running (vrstartup, vrserver or vrcompositor), or NULL. procfd: /proc opened at the start: the splash starts in the ramdisk, and after the switch to systemd its own "/proc" path is an empty folder of the old root (the mount moved to the new root), while the descriptor keeps the mount.
static const char *steamvr_running(int procfd)
{
	static const char *const names[] = { "vrstartup", "vrserver", "vrcompositor" };
	const int dfd = procfd < 0 ? -1 : openat(procfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *pd = dfd < 0 ? NULL : fdopendir(dfd);
	if (!pd && dfd >= 0) close(dfd);
	struct dirent *de;
	const char *found = NULL;
	while (!found && pd && (de = readdir(pd))) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
		char path[300], comm[32] = "";
		snprintf(path, sizeof(path), "%s/comm", de->d_name);
		const int fd = openat(procfd, path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) continue;
		const ssize_t n = read(fd, comm, sizeof(comm) - 1);
		close(fd);
		if (n <= 0) continue;
		comm[n] = 0;
		comm[strcspn(comm, "\n")] = 0;
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
			if (!strcmp(comm, names[i])) found = names[i];
	}
	if (pd) closedir(pd);
	return found;
}

static int cmd_splash(const char *path, int hz, const char *force, double secs)
{
	const int procfd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);   // before the switch to systemd (steamvr_running)
	int in = strcmp(path, "-") ? open(path, O_RDONLY | O_CLOEXEC) : 0;
	if (in < 0) { printf("splash: %s: %s\n", path, strerror(errno)); return 1; }
	struct fb f = { 0 };
	int e = fb_create(D.fd, &f, PANEL_W, PANEL_H);
	if (e) { printf("splash: framebuffer: %s\n", strerror(-e)); return 1; }
	double t0 = now_ms();
	for (uint32_t y = 0; y < PANEL_H; y++) {
		uint8_t *row = (uint8_t *)f.px + (size_t)y * f.pitch;
		size_t got = 0;
		while (got < PANEL_W * 4) {
			ssize_t n = read(in, row + got, PANEL_W * 4 - got);
			if (n <= 0) { printf("splash: %s ends at row %u\n", path, y); fb_destroy(D.fd, &f); return 1; }
			got += (size_t)n;
		}
	}
	if (in) close(in);
	printf("splash: image read in %.0f ms\n", now_ms() - t0);

	t0 = now_ms();
	splash_take_over();
	discover(&D, 0);   // the planes' state after the take-over
	set_mode_blob(hz);
	struct layout l;
	if (find_layout(2, force, mode_blob, f.id, &l) < 0 || do_on(&l, f.id)) { fb_destroy(D.fd, &f); return 1; }
	print_layout(&l);
	printf("splash: logo on the panel %.0f ms after the start of the take-over\n", now_ms() - t0);

	// Let the next program (SteamVR's compositor) become master; keep the device open meanwhile.
	if ((e = xioctl(D.fd, DRM_IOCTL_DROP_MASTER, NULL))) printf("splash: DROP_MASTER: %s\n", strerror(-e));
	panel_on = 0;   // never turn the panel off on the way out
	double end = secs > 0 ? now_ms() + secs * 1000 : 0;
	// Leave as soon as SteamVR starts, before its compositor sets up the panel, with the CRTC off: the compositor's first swapchain failed on the splash's active CRTC (vkCreateSwapchainKHR -3), it crashed on the missing window, and the restart cost about 12 s at every boot. vrstartup runs about 1.5 s before the compositor touches the panel.
	while (!stop) {
		int ours = 0;
		for (int i = 0; i < l.n; i++) ours |= plane_fb(l.p[i]->id) == f.id;
		if (!ours) { printf("splash: another program has taken the panel\n"); break; }
		const char *vr = steamvr_running(procfd);
		if (vr) {   // and the CRTC off: from the splash's active 90 Hz the compositor's 120 Hz went through the driver's seamless path ("seamless upon active changed") and its swapchain failed; from off it gets a full modeset, as at its second start
			printf("splash: %s is running: leaving the panel to SteamVR\n", vr);
			const int m = xioctl(D.fd, DRM_IOCTL_SET_MASTER, NULL);
			if (m) printf("splash: SET_MASTER: %s (the panel stays on)\n", strerror(-m));
			else {
				do_off();
				xioctl(D.fd, DRM_IOCTL_DROP_MASTER, NULL);
			}
			break;
		}
		if (end && now_ms() > end) { printf("splash: timeout after %.0f s\n", secs); break; }
		struct timespec ts = { 0, 50 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	return 0;
}

// Wait for secs seconds (0 = until a signal), then print the kernel warnings logged since kfd was opened.
static void hold(double secs, int kfd)
{
	if (secs > 0) printf("holding %.0f s (Ctrl+C to stop)\n", secs);
	else printf("holding until Ctrl+C\n");
	fflush(stdout);
	double end = now_ms() + secs * 1e3;
	while (!stop && (secs <= 0 || now_ms() < end)) {
		struct timespec ts = { 0, 100 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	if (kfd >= 0 && kmsg_print(kfd, 0, 30)) printf("  (kernel warnings above were logged while the picture was up)\n");
}

// ---- commands ----

static void print_holders(void)
{
	DIR *pd = opendir("/proc");
	struct dirent *de;
	printf("processes with /dev/dri open:");
	int any = 0;
	while (pd && (de = readdir(pd))) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9' || atoi(de->d_name) == getpid()) continue;
		char path[600], link[300], comm[64] = "?";
		snprintf(path, sizeof(path), "/proc/%s/fd", de->d_name);
		DIR *fd = opendir(path);
		struct dirent *fe;
		while (fd && (fe = readdir(fd))) {
			snprintf(path, sizeof(path), "/proc/%s/fd/%s", de->d_name, fe->d_name);
			ssize_t n = readlink(path, link, sizeof(link) - 1);
			if (n <= 0) continue;
			link[n] = 0;
			if (strncmp(link, "/dev/dri/", 9)) continue;
			snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
			read_file(path, comm, sizeof(comm));
			comm[strcspn(comm, "\n")] = 0;
			printf(" %s(%s)", de->d_name, comm);
			any = 1;
			break;
		}
		if (fd) closedir(fd);
	}
	if (pd) closedir(pd);
	printf("%s\n", any ? "" : " none");
}

static char bl_dir[300];

static int backlight_find(void)
{
	DIR *d = opendir("/sys/class/backlight");
	struct dirent *de;
	while (d && (de = readdir(d)))
		if (de->d_name[0] != '.') { snprintf(bl_dir, sizeof(bl_dir), "/sys/class/backlight/%s", de->d_name); break; }
	if (d) closedir(d);
	return bl_dir[0] ? 0 : -1;
}

static long bl_read(const char *what)
{
	char path[400], buf[32];
	snprintf(path, sizeof(path), "%s/%s", bl_dir, what);
	return read_file(path, buf, sizeof(buf)) ? -1 : atol(buf);
}

static void bl_write(long v)
{
	char path[400], buf[32];
	snprintf(path, sizeof(path), "%s/brightness", bl_dir);
	snprintf(buf, sizeof(buf), "%ld", v);
	write_file(path, buf);
}

static void dump_obj(const char *kind, uint32_t id, uint32_t type)
{
	static struct props p;
	if (get_props(D.fd, id, type, &p)) return;
	for (uint32_t i = 0; i < p.n; i++) {
		struct drm_mode_get_property gp = { .prop_id = p.id[i] };
		xioctl(D.fd, DRM_IOCTL_MODE_GETPROPERTY, &gp);
		if ((gp.flags & DRM_MODE_PROP_BLOB) && p.val[i]) {
			uint32_t len = 0, sum = 0;
			char *b = get_blob(D.fd, (uint32_t)p.val[i], &len);
			for (uint32_t k = 0; b && k < len; k++) sum = sum * 31 + (uint8_t)b[k];
			free(b);
			printf("%s %u %s = blob len %u sum %08x\n", kind, id, p.name[i], len, sum);
		} else {
			printf("%s %u %s = %llu\n", kind, id, p.name[i], (unsigned long long)p.val[i]);
		}
	}
}

static void cmd_props(void)
{
	uint32_t crtcs[16], conns[16], encs[16], planes[MAXPLANES];
	struct drm_mode_card_res r = { 0 };
	if (xioctl(D.fd, DRM_IOCTL_MODE_GETRESOURCES, &r)) return;
	r.count_fbs = 0;
	r.crtc_id_ptr = U64(crtcs); r.connector_id_ptr = U64(conns); r.encoder_id_ptr = U64(encs);
	if (xioctl(D.fd, DRM_IOCTL_MODE_GETRESOURCES, &r)) return;
	for (uint32_t i = 0; i < r.count_connectors; i++) dump_obj("connector", conns[i], DRM_MODE_OBJECT_CONNECTOR);
	for (uint32_t i = 0; i < r.count_crtcs; i++) dump_obj("crtc", crtcs[i], DRM_MODE_OBJECT_CRTC);
	struct drm_mode_get_plane_res pr = { .count_planes = MAXPLANES, .plane_id_ptr = U64(planes) };
	if (xioctl(D.fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) return;
	for (uint32_t i = 0; i < pr.count_planes && i < MAXPLANES; i++) dump_obj("plane", planes[i], DRM_MODE_OBJECT_PLANE);
}

static uint64_t prop_value(const struct props *p, const char *name)
{
	int i = pidx(p, name);
	return i < 0 ? 0 : p->val[i];
}

static int cmd_grab(const char *path, int step)
{
	discover(&D, 0);
	if (step < 1) step = 1;
	const uint32_t W = PANEL_W, H = PANEL_H;
	uint32_t *img = calloc((size_t)W * H, 4);
	int used = 0;
	for (int i = 0; i < D.npl; i++) {
		struct plane *pl = &D.pl[i];
		if (pl->crtc != D.crtc || !pl->fb) continue;
		struct drm_mode_fb_cmd2 fb = { .fb_id = pl->fb };
		int e = xioctl(D.fd, DRM_IOCTL_MODE_GETFB2, &fb);
		if (e || !fb.handles[0]) { printf("plane %u: fb %u not readable (%s)\n", pl->id, pl->fb, e ? strerror(-e) : "no handle"); continue; }
		uint64_t mod = (fb.flags & DRM_MODE_FB_MODIFIERS) ? fb.modifier[0] : DRM_FORMAT_MOD_LINEAR;
		int bgr = fb.pixel_format == DRM_FORMAT_XRGB8888 || fb.pixel_format == DRM_FORMAT_ARGB8888;
		int rgb = fb.pixel_format == DRM_FORMAT_XBGR8888 || fb.pixel_format == DRM_FORMAT_ABGR8888;
		struct drm_gem_close gc = { .handle = fb.handles[0] };
		if ((!bgr && !rgb) || mod != DRM_FORMAT_MOD_LINEAR) {
			printf("plane %u: format %.4s modifier 0x%llx not supported\n", pl->id, (char *)&fb.pixel_format, (unsigned long long)mod);
			xioctl(D.fd, DRM_IOCTL_GEM_CLOSE, &gc);
			continue;
		}
		struct drm_prime_handle ph = { .handle = fb.handles[0], .flags = DRM_CLOEXEC };
		e = xioctl(D.fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph);
		xioctl(D.fd, DRM_IOCTL_GEM_CLOSE, &gc);
		if (e) { printf("plane %u: export failed (%s)\n", pl->id, strerror(-e)); continue; }
		off_t size = lseek(ph.fd, 0, SEEK_END);
		uint8_t *map = size > 0 ? mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, ph.fd, 0) : MAP_FAILED;
		if (map == MAP_FAILED) { printf("plane %u: mmap failed\n", pl->id); close(ph.fd); continue; }
		struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
		xioctl(ph.fd, DMA_BUF_IOCTL_SYNC, &sync);
		struct props pp;
		get_props(D.fd, pl->id, DRM_MODE_OBJECT_PLANE, &pp);
		uint32_t sx = prop_value(&pp, "SRC_X") >> 16, sy = prop_value(&pp, "SRC_Y") >> 16;
		uint32_t sw = prop_value(&pp, "SRC_W") >> 16, sh = prop_value(&pp, "SRC_H") >> 16;
		int32_t cx = (int32_t)prop_value(&pp, "CRTC_X"), cy = (int32_t)prop_value(&pp, "CRTC_Y");
		uint32_t cw = prop_value(&pp, "CRTC_W"), ch = prop_value(&pp, "CRTC_H");
		printf("plane %u: fb %u %ux%u %.4s pitch %u, src %ux%u+%u+%u -> crtc %ux%u+%d+%d\n", pl->id, pl->fb, fb.width, fb.height,
		       (char *)&fb.pixel_format, fb.pitches[0], sw, sh, sx, sy, cw, ch, cx, cy);
		for (uint32_t y = 0; cw && ch && y < ch; y++) {
			int32_t dy = cy + (int32_t)y;
			if (dy < 0 || dy >= (int32_t)H) continue;
			uint32_t fy = sy + (uint32_t)((uint64_t)y * sh / ch);
			if (fy >= fb.height) continue;
			const uint8_t *row = map + fb.offsets[0] + (size_t)fy * fb.pitches[0];
			for (uint32_t x = 0; x < cw; x++) {
				int32_t dx = cx + (int32_t)x;
				if (dx < 0 || dx >= (int32_t)W) continue;
				uint32_t fx = sx + (uint32_t)((uint64_t)x * sw / cw);
				if (fx >= fb.width || (size_t)fb.offsets[0] + (size_t)fy * fb.pitches[0] + fx * 4 + 4 > (size_t)size) continue;
				const uint8_t *px = row + fx * 4;
				img[(size_t)dy * W + dx] = bgr ? (px[2] << 16 | px[1] << 8 | px[0]) : (px[0] << 16 | px[1] << 8 | px[2]);
			}
		}
		sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
		xioctl(ph.fd, DMA_BUF_IOCTL_SYNC, &sync);
		munmap(map, (size_t)size);
		close(ph.fd);
		used++;
	}
	if (!used) { printf("no readable plane on crtc %u\n", D.crtc); free(img); return 1; }
	FILE *f = fopen(path, "wb");
	if (!f) { perror(path); free(img); return 1; }
	uint32_t ow = W / step, oh = H / step;
	fprintf(f, "P6\n%u %u\n255\n", ow, oh);
	for (uint32_t y = 0; y < oh; y++)
		for (uint32_t x = 0; x < ow; x++) {
			uint32_t v = img[(size_t)y * step * W + (size_t)x * step];
			uint8_t rgb3[3] = { (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
			fwrite(rgb3, 1, 3, f);
		}
	fclose(f);
	free(img);
	printf("wrote %s: %ux%u from %d plane(s)\n", path, ow, oh, used);
	return 0;
}

static void cmd_report(void)
{
	char name[64] = "", date[64] = "", desc[128] = "";
	struct drm_version v = { .name_len = sizeof(name) - 1, .name = name, .date_len = sizeof(date) - 1, .date = date,
				 .desc_len = sizeof(desc) - 1, .desc = desc };
	if (!xioctl(D.fd, DRM_IOCTL_VERSION, &v)) printf("driver %s %d.%d.%d (%s)\n", name, v.version_major, v.version_minor, v.version_patchlevel, desc);
	print_holders();
	discover(&D, 1);
	if (!backlight_find()) printf("backlight %s: brightness %ld of %ld, actual %ld, bl_power %ld\n", bl_dir, bl_read("brightness"),
				      bl_read("max_brightness"), bl_read("actual_brightness"), bl_read("bl_power"));
}

struct flipstat { int frames, late; double min, max, sum, last; };

static int vsync_mode;

static int queue_sequence(void)
{
	struct drm_crtc_queue_sequence q = { .crtc_id = D.crtc, .flags = DRM_CRTC_SEQUENCE_RELATIVE, .sequence = 1 };
	return xioctl(D.fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &q);
}

// SDE's hardware vsync time in ns (Meta's sysfs node: "VSYNC=<ns>"), or 0.
static double sde_vsync_ms(void)
{
	char buf[128];
	unsigned long long ns = 0;
	if (read_file("/sys/class/drm/card0-sde-crtc-0/vsync_event", buf, sizeof(buf)) == 0)
		sscanf(buf, "VSYNC=%llu", &ns);
	return ns / 1e6;
}

struct offstat { int n; double sum, min, max; };

static void off_add(struct offstat *o, double v)
{
	if (!o->n || v < o->min) o->min = v;
	if (!o->n || v > o->max) o->max = v;
	o->sum += v;
	o->n++;
}

static void cmd_flip(const struct layout *l, struct fb *fbs, const uint32_t *base, double secs, int kfd)
{
	const uint32_t band = 48, step = 16;
	const char *o = "plane";
	uint32_t pos[3] = { 0, 0, 0 }, x = 0;
	int cur = 0, nfb = 3;
	double period = 1e3 / D.modes[cur_mode].vrefresh;
	struct flipstat all = { 0, 0, 1e9, 0, 0, 0 }, sec = all;
	double t_end = now_ms() + secs * 1e3, t_sec = now_ms(), draw_max = 0;
	int events = 0, flip_ts = 0;
	struct flipstat seq_all = all;
	struct offstat flip_seq = { 0 }, seq_hw = { 0 }, flip_seq_s = { 0 }, seq_hw_s = { 0 };
	double last_seq = 0;
	printf("flipping between %d buffers, band %u px moving %u px per frame, expected interval %.2f ms\n", nfb, band, step, period);
	if (vsync_mode) {
		int e = queue_sequence();
		if (e) { printf("CRTC sequence event refused: %s\n", strerror(-e)); return; }
		printf("vblank events on (CRTC_QUEUE_SEQUENCE for every frame)\n");
	}
	fflush(stdout);
	while (!stop && (secs <= 0 || now_ms() < t_end)) {
		int next = (cur + 1) % nfb;
		struct fb *f = &fbs[next];
		uint32_t stride = f->pitch / 4;
		double t0 = now_ms();
		for (uint32_t y = 0; y < PANEL_H; y++) {   // restore the old band, draw the new one
			memcpy(f->px + (size_t)y * stride + pos[next], base + (size_t)y * PANEL_W + pos[next], band * 4);
			uint32_t *p = f->px + (size_t)y * stride + x;
			for (uint32_t k = 0; k < band; k++) p[k] = 0x000000;
		}
		pos[next] = x;
		x = (x + step) % (PANEL_W - band);
		double dt = now_ms() - t0;
		if (dt > draw_max) draw_max = dt;
		struct req r = { 0 };
		for (int i = 0; i < l->n; i++) radd(&r, l->p[i]->id, pid(&l->p[i]->p, "FB_ID", o), f->id);
		int e = rcommit(D.fd, &r, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, (uint64_t)next);
		if (e) { printf("flip commit failed: %s\n", strerror(-e)); explain(D.fd, &r, 0); return; }
		struct pollfd pfd = { .fd = D.fd, .events = POLLIN };
		int got = 0;
		while (!got && !stop) {
			int pr = poll(&pfd, 1, 1000);
			if (pr == 0) { printf("no flip event within 1 s\n"); return; }
			if (pr < 0) continue;
			char ev[1024];
			ssize_t n = read(D.fd, ev, sizeof(ev));
			for (ssize_t off = 0; n > 0 && off + (ssize_t)sizeof(struct drm_event) <= n;) {
				struct drm_event *h = (struct drm_event *)(ev + off);
				if (h->type == DRM_EVENT_CRTC_SEQUENCE) {
					struct drm_event_crtc_sequence *cs = (struct drm_event_crtc_sequence *)h;
					double t = cs->time_ns / 1e6, hw = sde_vsync_ms();
					if (seq_all.last > 0) {
						double d = t - seq_all.last;
						seq_all.sum += d; seq_all.frames++;
						if (d < seq_all.min) seq_all.min = d;
						if (d > seq_all.max) seq_all.max = d;
						if (d > period * 1.5) seq_all.late++;
					}
					seq_all.last = last_seq = t;
					if (hw > 0) { off_add(&seq_hw, t - hw); off_add(&seq_hw_s, t - hw); }
					int e = queue_sequence();
					if (e) { printf("CRTC sequence event refused: %s\n", strerror(-e)); return; }
				}
				if (h->type == DRM_EVENT_FLIP_COMPLETE) {
					struct drm_event_vblank *vb = (struct drm_event_vblank *)h;
					double t = vb->tv_sec * 1e3 + vb->tv_usec / 1e3;
					if (t > 0) flip_ts++;
					if (t > 0 && last_seq > 0) { off_add(&flip_seq, t - last_seq); off_add(&flip_seq_s, t - last_seq); }
					if (!events++) printf("first flip event: sequence %u, timestamp %u.%06u s%s\n", vb->sequence, vb->tv_sec, vb->tv_usec,
							      t > 0 ? "" : " (no timestamp: using the time the event arrived)");
					if (t <= 0) t = now_ms();
					for (struct flipstat *s = &all; s; s = (s == &all ? &sec : NULL)) {
						if (s->last > 0) {
							double d = t - s->last;
							s->sum += d; s->frames++;
							if (d < s->min) s->min = d;
							if (d > s->max) s->max = d;
							if (d > period * 1.5) s->late++;
						}
						s->last = t;
					}
					got = 1;
				}
				off += h->length ? h->length : n;
			}
		}
		cur = next;
		if (now_ms() - t_sec >= 1000) {
			if (sec.frames) printf("  %d flips, interval avg %.2f ms (min %.2f, max %.2f), %d late, draw max %.1f ms\n", sec.frames,
					       sec.sum / sec.frames, sec.min, sec.max, sec.late, draw_max);
			if (vsync_mode && flip_seq_s.n)
				printf("    flip event minus sequence event: avg %.3f ms (min %.3f, max %.3f)\n", flip_seq_s.sum / flip_seq_s.n, flip_seq_s.min, flip_seq_s.max);
			if (vsync_mode && seq_hw_s.n)
				printf("    sequence event minus SDE vsync: avg %.3f ms (min %.3f, max %.3f)\n", seq_hw_s.sum / seq_hw_s.n, seq_hw_s.min, seq_hw_s.max);
			flip_seq_s = (struct offstat){ 0 };
			seq_hw_s = (struct offstat){ 0 };
			fflush(stdout);
			double last = sec.last;
			sec = (struct flipstat){ 0, 0, 1e9, 0, 0, last };
			t_sec = now_ms();
			draw_max = 0;
		}
	}
	printf("%d flip events received, %d with a timestamp\n", events, flip_ts);
	if (vsync_mode && seq_all.frames)
		printf("sequence events: %d intervals, avg %.3f ms (min %.3f, max %.3f), %d late\n", seq_all.frames,
		       seq_all.sum / seq_all.frames, seq_all.min, seq_all.max, seq_all.late);
	if (vsync_mode && flip_seq.n)
		printf("flip event minus sequence event: avg %.3f ms (min %.3f, max %.3f) over %d\n", flip_seq.sum / flip_seq.n, flip_seq.min, flip_seq.max, flip_seq.n);
	if (vsync_mode && seq_hw.n)
		printf("sequence event minus SDE vsync: avg %.3f ms (min %.3f, max %.3f) over %d\n", seq_hw.sum / seq_hw.n, seq_hw.min, seq_hw.max, seq_hw.n);
	if (all.frames)
		printf("total: %d flips, interval avg %.2f ms (%.1f Hz), min %.2f, max %.2f, %d late (over 1.5 frames)\n", all.frames,
		       all.sum / all.frames, 1e3 / (all.sum / all.frames), all.min, all.max, all.late);
	if (kfd >= 0 && kmsg_print(kfd, 0, 30)) printf("  (kernel warnings above were logged during the flips)\n");
}

static void usage(void)
{
	fprintf(stderr, "usage: q3s-kms [-t secs] [-m hz] [-p plane[,plane]] [-v] [-B] report|props|grab <file> [step]|show|single|flip|vsync|mode <hz>|cycle <n>|backlight <n|ramp>\n");
	exit(2);
}

int main(int argc, char **argv)
{
	double secs = -1;
	int hz = 0, c;
	const char *force = NULL;
	while ((c = getopt(argc, argv, "t:m:p:vBH:h")) != -1) {
		switch (c) {
		case 't': secs = atof(optarg); break;
		case 'm': hz = atoi(optarg); break;
		case 'p': force = optarg; break;
		case 'v': verbose = 1; break;
		case 'B': bringup_first = 1; break;
		case 'H': heap_mode = 1; heap_name = optarg; break;
		default: usage();
		}
	}
	if (optind >= argc) usage();
	const char *cmd = argv[optind], *arg = optind + 1 < argc ? argv[optind + 1] : NULL;
	setvbuf(stdout, NULL, _IOLBF, 0);

	D.fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (D.fd < 0) die("/dev/dri/card0", errno);
	struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	int e = xioctl(D.fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
	if (e) die("client cap universal planes", e);
	cap.capability = DRM_CLIENT_CAP_ATOMIC;
	if ((e = xioctl(D.fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))) die("client cap atomic", e);

	if (!strcmp(cmd, "report")) { cmd_report(); return 0; }
	if (!strcmp(cmd, "props")) { cmd_props(); return 0; }
	if (!strcmp(cmd, "grab")) { if (!arg) usage(); return cmd_grab(arg, optind + 2 < argc ? atoi(argv[optind + 2]) : 4); }
	if (!strcmp(cmd, "splash")) {
		if (!arg) usage();
		if ((e = xioctl(D.fd, DRM_IOCTL_SET_MASTER, NULL))) { printf("SET_MASTER: %s\n", strerror(-e)); print_holders(); return 1; }
		struct sigaction sa = { .sa_handler = on_signal };
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		discover(&D, 0);
		printf("panel: connector %u, crtc %u\n", D.conn, D.crtc);
		int rc = cmd_splash(arg, hz, force, secs < 0 ? 120 : secs);
		close(D.fd);
		return rc;
	}

	int n_planes = 2;
	long bl_target = -1;
	int ramp = 0, cycles = 0;
	if (!strcmp(cmd, "show")) ;
	else if (!strcmp(cmd, "single")) n_planes = 1;
	else if (!strcmp(cmd, "flip")) ;
	else if (!strcmp(cmd, "vsync")) vsync_mode = 1;
	else if (!strcmp(cmd, "mode")) { if (!arg) usage(); hz = atoi(arg); }
	else if (!strcmp(cmd, "cycle")) { if (!arg) usage(); cycles = atoi(arg); if (secs < 0) secs = 2; }
	else if (!strcmp(cmd, "backlight")) {
		if (!arg) usage();
		if (backlight_find()) { fprintf(stderr, "q3s-kms: no backlight device\n"); return 1; }
		if (!strcmp(arg, "ramp")) ramp = 1;
		else {
			bl_target = atol(arg);
			long max = bl_read("max_brightness");
			if (bl_target < 0 || bl_target > max) { fprintf(stderr, "q3s-kms: brightness must be 0..%ld\n", max); return 1; }
		}
	} else usage();
	if (secs < 0) secs = 30;

	if ((e = xioctl(D.fd, DRM_IOCTL_SET_MASTER, NULL))) { printf("SET_MASTER: %s\n", strerror(-e)); print_holders(); return 1; }
	struct sigaction sa = { .sa_handler = on_signal };
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	discover(&D, 0);
	printf("panel: connector %u, crtc %u\n", D.conn, D.crtc);
	set_mode_blob(hz);

	int nfb = (!strcmp(cmd, "flip") || vsync_mode) ? 3 : 1;
	struct fb fbs[3] = { 0 };
	uint32_t *base = NULL;
	double t0 = now_ms();
	for (int i = 0; i < nfb; i++) {
		if (heap_mode) {
			if ((e = fb_create_heap(D.fd, &fbs[i], PANEL_W, PANEL_H))) die("heap framebuffer", e);
		} else {
			if ((e = fb_create(D.fd, &fbs[i], PANEL_W, PANEL_H))) die("framebuffer", e);
			draw_pattern(fbs[i].px, fbs[i].pitch / 4, PANEL_W, PANEL_H);
		}
	}
	if (nfb > 1) { base = malloc((size_t)PANEL_W * PANEL_H * 4); draw_pattern(base, PANEL_W, PANEL_W, PANEL_H); }
	printf("%d framebuffer(s) %ux%u XR24, pitch %u, drawn in %.0f ms\n", nfb, PANEL_W, PANEL_H, fbs[0].pitch, now_ms() - t0);

	struct layout l;
	t0 = now_ms();
	int tried = find_layout(n_planes, force, mode_blob, fbs[0].id, &l);
	int rc = 1;
	if (tried < 0) goto out;
	printf("layout (%d tried, %.0f ms): ", tried, now_ms() - t0);
	print_layout(&l);

	int kfd = kmsg_open();
	if (cycles) {
		int ok = 0;
		for (int i = 1; i <= cycles && !stop; i++) {
			printf("cycle %d of %d\n", i, cycles);
			if (do_on(&l, fbs[0].id)) break;
			hold(secs, kfd);
			if (do_off()) break;
			ok++;
			struct timespec ts = { 1, 0 };
			if (i < cycles) nanosleep(&ts, NULL);
		}
		printf("%d of %d cycles completed\n", ok, cycles);
		rc = ok == cycles ? 0 : 1;
		goto out_kfd;
	}
	if (bringup_first && do_bringup()) goto out_kfd;
	if (do_on(&l, fbs[0].id)) goto out_kfd;
	if (!strcmp(cmd, "flip") || vsync_mode) cmd_flip(&l, fbs, base, secs, kfd);
	else if (bl_target >= 0 || ramp) {
		long orig = bl_read("brightness"), max = bl_read("max_brightness");
		printf("backlight %s: brightness %ld of %ld\n", bl_dir, orig, max);
		struct timespec half = { 0, 500 * 1000 * 1000 };
		nanosleep(&half, NULL);
		if (ramp) {
			for (int dir = 0; dir < 2 && !stop; dir++)
				for (long v = dir ? 0 : max; dir ? v <= max : v >= 0; v += dir ? max / 8 : -(max / 8)) {
					if (stop) break;
					bl_write(v);
					printf("  brightness %ld, reads back %ld, actual %ld\n", v, bl_read("brightness"), bl_read("actual_brightness"));
					struct timespec ts = { 1, 0 };
					nanosleep(&ts, NULL);
				}
		} else {
			bl_write(bl_target);
			printf("  brightness set to %ld, reads back %ld, actual %ld\n", bl_target, bl_read("brightness"), bl_read("actual_brightness"));
			hold(secs, kfd);
		}
		bl_write(orig);
		printf("  brightness restored to %ld\n", bl_read("brightness"));
	} else hold(secs, kfd);
	rc = 0;
out_kfd:
	if (kfd >= 0) close(kfd);
out:
	if (panel_on) do_off();
	for (int i = 0; i < nfb; i++) fb_destroy(D.fd, &fbs[i]);
	free(base);
	if (mode_blob) xioctl(D.fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &(struct drm_mode_destroy_blob){ mode_blob });
	close(D.fd);
	return rc;
}
