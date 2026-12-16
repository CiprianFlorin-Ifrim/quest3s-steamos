// q3s-vidc-shim: lets ordinary V4L2 clients (FFmpeg's v4l2m2m codecs, GStreamer's v4l2 elements) use Meta's msm_vidc
// video decoder and encoder on the Quest 3S (task 71, docs/design/prd-71-video-decoding.md). Loaded with LD_PRELOAD.
//
// Meta's downstream driver accepts only DMABUF buffers that the client allocates (V4L2_MEMORY_DMABUF); it refuses
// MMAP buffers ("Cannot allocate memory"), which is what generic clients ask for. With buffers from a DMA-BUF heap
// the hardware decodes 1080p60 H.264 at over 1000 frames a second with almost no CPU (probe, prd-71). This library
// turns the MMAP model into that one for file descriptors of the msm_vidc driver only (VIDIOC_QUERYCAP driver name
// "msm_vidc_driver"); everything else passes through unchanged:
//   VIDIOC_REQBUFS (MMAP)   REQBUFS with DMABUF, and one heap buffer per buffer and plane, sized from G_FMT
//   VIDIOC_QUERYBUF         answered here: memory MMAP, each plane's length and a mem_offset cookie
//   mmap(cookie)            maps that plane's heap buffer
//   VIDIOC_QBUF / DQBUF     converted to DMABUF with the plane's descriptor, and back to MMAP for the client
//   VIDIOC_EXPBUF           a duplicate of the plane's heap buffer descriptor
//   VIDIOC_ENUM_FMT         without Q12C (Qualcomm's compressed UBWC layout, listed first; FFmpeg took it for
//                           yuv420p and gave invalid frames), so clients pick NV12
//   VIDIOC_TRY_FMT / S_FMT  a capture format the driver cannot give (it substitutes Q12C silently) is refused, so a
//                           client falls back to the list; a new decoder's capture format starts as NV12
//   resolution change       the driver flags a capture buffer LAST after its source change event even when the size
//                           did not change, then waits; clients such as FFmpeg reconfigure only on a new size and
//                           stalled after the first frame. A LAST buffer outside a drain (no DEC_CMD_STOP) whose new
//                           size still fits the client's buffers is requeued here with DEC_CMD_START, and the client
//                           gets EAGAIN; a new size reaches the client as before
// The heap is /dev/dma_heap/system, or Q3S_VIDC_HEAP.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_FDS 8
#define MAX_BUFS 32
#define MAX_PLANES 4
#define COOKIE_BASE 0x40000000ULL   // mem_offset cookies (32-bit): 1 GiB + (((slot * 2 + queue) * MAX_BUFS + index) * MAX_PLANES + plane) pages

struct plane { int fd; uint32_t len; };
struct queue { int count, nplanes; struct plane p[MAX_BUFS][MAX_PLANES]; };
struct vfd { int fd; int is_vidc, draining, src_change; struct queue q[2]; struct v4l2_pix_format_mplane seen; };   // q[0] OUTPUT (bitstream for a decoder), q[1] CAPTURE; seen: the capture format the client got last

static struct vfd fds[MAX_FDS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int (*real_ioctl)(int, unsigned long, ...);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static int (*real_close)(int);
static long page;
static int debug;   // Q3S_VIDC_DEBUG=1: one line on stderr per decision of the shim
#define DBG(...) do { if (debug) fprintf(stderr, "q3s-vidc: " __VA_ARGS__); } while (0)

static void init(void)
{
	if (real_ioctl) return;
	real_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
	real_mmap = (void *(*)(void *, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
	real_close = (int (*)(int))dlsym(RTLD_NEXT, "close");
	page = sysconf(_SC_PAGESIZE);
	const char *d = getenv("Q3S_VIDC_DEBUG");
	debug = d && *d == '1';
}

static int qindex(uint32_t type)
{
	return type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || type == V4L2_BUF_TYPE_VIDEO_OUTPUT ? 0 : 1;
}

// The slot for this fd: known, or checked once with QUERYCAP (msm_vidc only). With lock held.
static struct vfd *slot(int fd)
{
	for (int i = 0; i < MAX_FDS; i++) if (fds[i].fd == fd + 1) return fds[i].is_vidc ? &fds[i] : NULL;
	struct v4l2_capability cap;
	memset(&cap, 0, sizeof(cap));
	if (real_ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) return NULL;   // not a V4L2 device: not remembered
	for (int i = 0; i < MAX_FDS; i++)
		if (!fds[i].fd) {
			memset(&fds[i], 0, sizeof(fds[i]));
			fds[i].fd = fd + 1;   // 0 means free
			fds[i].is_vidc = !strcmp((const char *)cap.driver, "msm_vidc_driver");
			if (fds[i].is_vidc) {   // the capture queue's default format Q12C (compressed) becomes NV12
				struct v4l2_format f;
				memset(&f, 0, sizeof(f));
				f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
				if (real_ioctl(fd, VIDIOC_G_FMT, &f) == 0 && f.fmt.pix_mp.pixelformat == v4l2_fourcc('Q', '1', '2', 'C')) {
					f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
					real_ioctl(fd, VIDIOC_S_FMT, &f);
				}
			}
			return fds[i].is_vidc ? &fds[i] : NULL;
		}
	return NULL;
}

static void free_queue(struct queue *q)
{
	for (int b = 0; b < q->count; b++)
		for (int p = 0; p < q->nplanes; p++) if (q->p[b][p].fd > 0) real_close(q->p[b][p].fd);
	memset(q, 0, sizeof(*q));
}

static int heap_alloc(size_t len)
{
	const char *name = getenv("Q3S_VIDC_HEAP");
	int heap = open(name ? name : "/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (heap < 0) return -1;
	struct dma_heap_allocation_data a = { .len = len, .fd_flags = O_RDWR | O_CLOEXEC };
	const int r = real_ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a);
	real_close(heap);
	return r < 0 ? -1 : (int)a.fd;
}

static uint64_t cookie(struct vfd *v, int qi, int b, int p)
{
	return COOKIE_BASE + (((uint64_t)((v - fds) * 2 + qi) * MAX_BUFS + (uint64_t)b) * MAX_PLANES + (uint64_t)p) * (uint64_t)page;
}

// The bytes a buffer of plane p needs. For the decoder's NV12 or NV21 frames also the size from the bitstream queue's
// resolution (128-byte stride, height in 32 rows, msm_vidc's layout): until the driver reads the stream header its capture
// format can still be its small default (384 wide, 147456 bytes), and buffers allocated then are too small for the frames.
static uint32_t plane_need(int fd, const struct v4l2_format *f, int p)
{
	if (!V4L2_TYPE_IS_MULTIPLANAR(f->type)) return f->fmt.pix.sizeimage;
	uint32_t need = f->fmt.pix_mp.plane_fmt[p].sizeimage;
	const uint32_t pf = f->fmt.pix_mp.pixelformat;
	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || p != 0 || f->fmt.pix_mp.num_planes != 1 ||
	    (pf != V4L2_PIX_FMT_NV12 && pf != V4L2_PIX_FMT_NV21)) return need;
	struct v4l2_format o;
	memset(&o, 0, sizeof(o));
	o.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (real_ioctl(fd, VIDIOC_G_FMT, &o) < 0) return need;
	const uint64_t stride = (o.fmt.pix_mp.width + 127u) & ~127u;
	const uint64_t rows = ((o.fmt.pix_mp.height + 31u) & ~31u) + (((o.fmt.pix_mp.height + 1u) / 2u + 15u) & ~15u);
	const uint64_t est = (stride * rows + 4095u) & ~4095u;
	return est > need && est < (1u << 30) ? (uint32_t)est : need;
}

// msm_vidc reports its capture format as 384x256 (stride 384) until it has read the stream header, also after S_FMT on
// the bitstream queue. GStreamer reads the format in that window and keeps the stride. So while the driver shows a
// format smaller than the bitstream queue's, the shim reports the layout the driver gives after the header.
static void fix_capture_fmt(int fd, struct v4l2_format *f)
{
	const uint32_t pf = f->fmt.pix_mp.pixelformat;
	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || f->fmt.pix_mp.num_planes != 1 ||
	    (pf != V4L2_PIX_FMT_NV12 && pf != V4L2_PIX_FMT_NV21)) return;
	struct v4l2_format o;
	memset(&o, 0, sizeof(o));
	o.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (real_ioctl(fd, VIDIOC_G_FMT, &o) < 0 || !o.fmt.pix_mp.width || !o.fmt.pix_mp.height) return;
	if (f->fmt.pix_mp.width >= o.fmt.pix_mp.width && f->fmt.pix_mp.height >= o.fmt.pix_mp.height) return;
	f->fmt.pix_mp.width = o.fmt.pix_mp.width;
	f->fmt.pix_mp.height = o.fmt.pix_mp.height;
	f->fmt.pix_mp.plane_fmt[0].bytesperline = (o.fmt.pix_mp.width + 127u) & ~127u;
	f->fmt.pix_mp.plane_fmt[0].sizeimage = plane_need(fd, f, 0);
}

static int do_reqbufs(int fd, struct vfd *v, struct v4l2_requestbuffers *rb)
{
	const int qi = qindex(rb->type);
	struct queue *q = &v->q[qi];
	struct v4l2_requestbuffers r = *rb;
	r.memory = V4L2_MEMORY_DMABUF;
	if (r.count > MAX_BUFS) r.count = MAX_BUFS;
	free_queue(q);
	const int ret = real_ioctl(fd, VIDIOC_REQBUFS, &r);
	if (ret < 0) return ret;
	rb->count = r.count;
	rb->capabilities = r.capabilities | V4L2_BUF_CAP_SUPPORTS_MMAP;
	if (!r.count) return 0;
	struct v4l2_format f;
	memset(&f, 0, sizeof(f));
	f.type = rb->type;
	if (real_ioctl(fd, VIDIOC_G_FMT, &f) < 0) return -1;
	const int mplane = rb->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || rb->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	q->nplanes = mplane ? f.fmt.pix_mp.num_planes : 1;
	if (q->nplanes < 1 || q->nplanes > MAX_PLANES) { errno = EINVAL; return -1; }
	q->count = (int)r.count;
	for (int b = 0; b < q->count; b++)
		for (int p = 0; p < q->nplanes; p++) {
			const uint32_t len = plane_need(fd, &f, p);
			q->p[b][p].len = len;
			q->p[b][p].fd = heap_alloc(len);
			if (q->p[b][p].fd < 0) { free_queue(q); errno = ENOMEM; return -1; }
		}
	return 0;
}

// The client's buffer (MMAP) as the driver's (DMABUF): each plane's m.fd and length. planes: room for the copy.
static int to_dmabuf(struct vfd *v, const struct v4l2_buffer *in, struct v4l2_buffer *out, struct v4l2_plane *planes)
{
	const int qi = qindex(in->type);
	struct queue *q = &v->q[qi];
	if (in->index >= (uint32_t)q->count) { errno = EINVAL; return -1; }
	*out = *in;
	out->memory = V4L2_MEMORY_DMABUF;
	if (V4L2_TYPE_IS_MULTIPLANAR(in->type)) {
		for (int p = 0; p < q->nplanes && p < (int)in->length; p++) {
			planes[p] = in->m.planes[p];
			planes[p].m.fd = q->p[in->index][p].fd;
			planes[p].length = q->p[in->index][p].len;
		}
		out->m.planes = planes;
		out->length = (uint32_t)q->nplanes;
	} else {
		out->m.fd = q->p[in->index][0].fd;
		out->length = q->p[in->index][0].len;
	}
	return 0;
}

// The driver's answer (DMABUF) back into the client's buffer (MMAP): bytesused, flags, and the cookies.
static void to_mmap(struct vfd *v, const struct v4l2_buffer *drv, struct v4l2_buffer *client)
{
	const int qi = qindex(drv->type);
	struct v4l2_plane *cp = client->m.planes;
	const uint32_t clen = client->length;
	*client = *drv;
	client->memory = V4L2_MEMORY_MMAP;
	if (V4L2_TYPE_IS_MULTIPLANAR(drv->type)) {
		client->m.planes = cp;
		client->length = clen;
		for (uint32_t p = 0; p < drv->length && p < clen; p++) {
			cp[p] = drv->m.planes[p];
			cp[p].m.mem_offset = (uint32_t)cookie(v, qi, (int)drv->index, (int)p);
		}
	} else {
		client->m.offset = (uint32_t)cookie(v, qi, (int)drv->index, 0);
	}
}

// A capture buffer smaller than the driver's current frame: msm_vidc does not check the size and the decoder writes past
// the buffer (an IOMMU fault that leaves the video firmware down until a reboot). So the shim checks before each QBUF.
static int too_small(int fd, const struct queue *q, const struct v4l2_buffer *d)
{
	struct v4l2_format f;
	memset(&f, 0, sizeof(f));
	f.type = d->type;
	if (real_ioctl(fd, VIDIOC_G_FMT, &f) < 0) return 1;
	const int n = V4L2_TYPE_IS_MULTIPLANAR(d->type) ? f.fmt.pix_mp.num_planes : 1;
	for (int p = 0; p < q->nplanes && p < n; p++)
		if (q->p[d->index][p].len < plane_need(fd, &f, p)) return 1;
	return 0;
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	init();
	if (req != VIDIOC_REQBUFS && req != VIDIOC_QUERYBUF && req != VIDIOC_QBUF && req != VIDIOC_DQBUF &&
	    req != VIDIOC_EXPBUF && req != VIDIOC_PREPARE_BUF && req != VIDIOC_ENUM_FMT && req != VIDIOC_TRY_FMT &&
	    req != VIDIOC_S_FMT && req != VIDIOC_G_FMT && req != VIDIOC_DECODER_CMD && req != VIDIOC_DQEVENT)
		return real_ioctl(fd, req, arg);
	pthread_mutex_lock(&lock);
	struct vfd *v = slot(fd);
	pthread_mutex_unlock(&lock);
	if (!v) return real_ioctl(fd, req, arg);

	if (req == VIDIOC_ENUM_FMT) {   // the driver's list without Q12C
		struct v4l2_fmtdesc *fd_ = arg, f = *fd_;
		uint32_t want = fd_->index, seen = 0;
		for (f.index = 0; real_ioctl(fd, VIDIOC_ENUM_FMT, &f) == 0; f.index++) {
			if (f.pixelformat == v4l2_fourcc('Q', '1', '2', 'C')) continue;
			if (seen++ == want) { *fd_ = f; fd_->index = want; return 0; }
		}
		errno = EINVAL;
		return -1;
	}
	if (req == VIDIOC_DECODER_CMD) {   // remember whether the client drains (STOP) or runs (START)
		const struct v4l2_decoder_cmd *c = arg;
		// In a resolution change msm_vidc accepts START (else EBUSY) only after the firmware's last-flag buffer, which
		// the driver hands over after it records the flag. Clients send START at the SOURCE_CHANGE event, often before
		// that buffer (FFmpeg, GStreamer). Such a START is reported as done, and the shim sends it when the LAST buffer
		// comes (DQBUF below). A blocking retry here stalls FFmpeg: its one thread cannot queue the buffers the firmware
		// needs to return the LAST buffer.
		int r = real_ioctl(fd, req, arg);
		if (r < 0 && errno == EBUSY && c->cmd == V4L2_DEC_CMD_START && v->src_change) {
			DBG("START deferred to the LAST buffer\n");
			return 0;
		}
		DBG("DECODER_CMD %u (after event %d): %d %s\n", c->cmd, v->src_change, r, r < 0 ? strerror(errno) : "");
		if (r == 0 && c->cmd == V4L2_DEC_CMD_STOP) v->draining = 1;
		if (r == 0 && c->cmd == V4L2_DEC_CMD_START) v->draining = v->src_change = 0;
		return r;
	}
	if (req == VIDIOC_TRY_FMT || req == VIDIOC_S_FMT) {   // a capture format the driver cannot give: refused
		struct v4l2_format *f = arg;
		if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			const uint32_t want = f->fmt.pix_mp.pixelformat;
			struct v4l2_fmtdesc d;
			memset(&d, 0, sizeof(d));
			d.type = f->type;
			int ok = 0;
			for (d.index = 0; !ok && real_ioctl(fd, VIDIOC_ENUM_FMT, &d) == 0; d.index++) ok = d.pixelformat == want && want != v4l2_fourcc('Q', '1', '2', 'C');
			if (!ok) { errno = EINVAL; return -1; }
		}
		const int r = real_ioctl(fd, req, arg);
		if (r == 0) fix_capture_fmt(fd, f);
		if (r == 0 && req == VIDIOC_S_FMT && f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) v->seen = f->fmt.pix_mp;
		if (r == 0 && f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
			DBG("%s capture: %ux%u stride %u size %u\n", req == VIDIOC_S_FMT ? "S_FMT" : "TRY_FMT", f->fmt.pix_mp.width, f->fmt.pix_mp.height,
			    f->fmt.pix_mp.plane_fmt[0].bytesperline, f->fmt.pix_mp.plane_fmt[0].sizeimage);
		return r;
	}
	if (req == VIDIOC_DQEVENT) {
		const int r = real_ioctl(fd, req, arg);
		if (r == 0 && ((struct v4l2_event *)arg)->type == V4L2_EVENT_SOURCE_CHANGE) v->src_change = 1;
		if (r == 0) DBG("event %u\n", ((struct v4l2_event *)arg)->type);
		return r;
	}
	if (req == VIDIOC_G_FMT) {
		struct v4l2_format *f = arg;
		const int r = real_ioctl(fd, req, arg);
		if (r == 0) fix_capture_fmt(fd, f);
		if (r == 0 && f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			v->seen = f->fmt.pix_mp;
			DBG("G_FMT capture: %ux%u stride %u size %u\n", f->fmt.pix_mp.width, f->fmt.pix_mp.height, f->fmt.pix_mp.plane_fmt[0].bytesperline,
			    f->fmt.pix_mp.plane_fmt[0].sizeimage);
		}
		return r;
	}
	if (req == VIDIOC_REQBUFS) {
		struct v4l2_requestbuffers *rb = arg;
		if (rb->memory != V4L2_MEMORY_MMAP) return real_ioctl(fd, req, arg);
		pthread_mutex_lock(&lock);
		const int r = do_reqbufs(fd, v, rb);
		pthread_mutex_unlock(&lock);
		return r;
	}
	struct v4l2_buffer *b = arg;
	if (req == VIDIOC_EXPBUF) {
		struct v4l2_exportbuffer *e = arg;
		struct queue *q = &v->q[qindex(e->type)];
		if (e->index >= (uint32_t)q->count || e->plane >= (uint32_t)q->nplanes) { errno = EINVAL; return -1; }   // GStreamer probes with index and plane -1
		e->fd = fcntl(q->p[e->index][e->plane].fd, (e->flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
		return e->fd < 0 ? -1 : 0;
	}
	if (b->memory != V4L2_MEMORY_MMAP) return real_ioctl(fd, req, arg);
	struct queue *q = &v->q[qindex(b->type)];
	if (req == VIDIOC_QUERYBUF) {   // answered from the driver's own QUERYBUF, with MMAP cookies
		struct v4l2_plane planes[MAX_PLANES];
		struct v4l2_buffer d;
		if (to_dmabuf(v, b, &d, planes) < 0) return -1;
		if (real_ioctl(fd, VIDIOC_QUERYBUF, &d) < 0) return -1;
		to_mmap(v, &d, b);
		if (V4L2_TYPE_IS_MULTIPLANAR(b->type)) {
			for (int p = 0; p < q->nplanes && p < (int)b->length; p++) b->m.planes[p].length = q->p[b->index][p].len;
		} else {
			b->length = q->p[b->index][0].len;
		}
		return 0;
	}
	struct v4l2_plane planes[MAX_PLANES];
	struct v4l2_buffer d;
	if (req == VIDIOC_DQBUF) {
		d = *b;
		d.memory = V4L2_MEMORY_DMABUF;
		if (V4L2_TYPE_IS_MULTIPLANAR(b->type)) {
			memset(planes, 0, sizeof(planes));
			d.m.planes = planes;
			d.length = (uint32_t)(q->nplanes ? q->nplanes : (int)b->length);
		}
		if (real_ioctl(fd, VIDIOC_DQBUF, &d) < 0) return -1;
		if (d.flags & V4L2_BUF_FLAG_LAST)
			DBG("LAST on queue %d, index %u, bytes %u, draining %d\n", qindex(d.type), d.index,
			    V4L2_TYPE_IS_MULTIPLANAR(d.type) ? planes[0].bytesused : d.bytesused, v->draining);
		if (qindex(d.type) == 1 && (d.flags & V4L2_BUF_FLAG_LAST) && !v->draining && V4L2_TYPE_IS_MULTIPLANAR(d.type)) {
			struct v4l2_format f;
			memset(&f, 0, sizeof(f));
			f.type = d.type;
			// Absorbed only when the client's view stays right: the same layout as the format it got last, and buffers
			// big enough. Any other change reaches the client as the LAST buffer, and the client reconfigures (GStreamer).
			const struct v4l2_pix_format_mplane *s = &v->seen;
			if (real_ioctl(fd, VIDIOC_G_FMT, &f) == 0 && f.fmt.pix_mp.width == s->width && f.fmt.pix_mp.height == s->height &&
			    f.fmt.pix_mp.pixelformat == s->pixelformat && f.fmt.pix_mp.plane_fmt[0].bytesperline == s->plane_fmt[0].bytesperline &&
			    plane_need(fd, &f, 0) <= q->p[d.index][0].len) {
				struct v4l2_buffer r = d;   // the same buffer back to the driver, empty
				struct v4l2_plane rp[MAX_PLANES];
				for (uint32_t p = 0; p < d.length && p < MAX_PLANES; p++) { rp[p] = planes[p]; rp[p].bytesused = 0; }
				r.m.planes = rp;
				r.flags = 0;
				struct v4l2_decoder_cmd start;
				memset(&start, 0, sizeof(start));
				start.cmd = V4L2_DEC_CMD_START;
				if (real_ioctl(fd, VIDIOC_QBUF, &r) == 0) {   // the buffer is the driver's again: never back to the client
					const int sr = real_ioctl(fd, VIDIOC_DECODER_CMD, &start);
					DBG("LAST absorbed: START %d\n", sr);
					v->src_change = 0;
					errno = EAGAIN;
					return -1;
				}
			}
		}
		if (d.flags & V4L2_BUF_FLAG_LAST) DBG("LAST to the client\n");
		to_mmap(v, &d, b);
		return 0;
	}
	if (to_dmabuf(v, b, &d, planes) < 0) return -1;   // QBUF, PREPARE_BUF
	if (qindex(b->type) == 1 && too_small(fd, q, &d)) { errno = EINVAL; return -1; }
	const int r = real_ioctl(fd, req, &d);
	if (r == 0) to_mmap(v, &d, b);
	return r;
}

static void *map_cookie(void *addr, size_t len, int prot, int flags, int fd, off_t off, int *handled)
{
	*handled = 0;
	if ((uint64_t)off < COOKIE_BASE || (uint64_t)off >= COOKIE_BASE + (uint64_t)MAX_FDS * 2 * MAX_BUFS * MAX_PLANES * (uint64_t)page) return NULL;
	const uint64_t c = ((uint64_t)off - COOKIE_BASE) / (uint64_t)page;
	const int p = (int)(c % MAX_PLANES), b = (int)(c / MAX_PLANES % MAX_BUFS), sq = (int)(c / MAX_PLANES / MAX_BUFS);
	const int s = sq / 2, qi = sq % 2;
	pthread_mutex_lock(&lock);
	const int ok = s < MAX_FDS && fds[s].fd == fd + 1 && fds[s].is_vidc && b < fds[s].q[qi].count && p < fds[s].q[qi].nplanes;
	const int dfd = ok ? fds[s].q[qi].p[b][p].fd : -1;
	pthread_mutex_unlock(&lock);
	if (!ok) return NULL;
	*handled = 1;
	return real_mmap(addr, len, prot, flags, dfd, 0);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	init();
	int handled;
	void *m = map_cookie(addr, len, prot, flags, fd, off, &handled);
	return handled ? m : real_mmap(addr, len, prot, flags, fd, off);
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) __attribute__((alias("mmap")));

int close(int fd)
{
	init();
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_FDS; i++)
		if (fds[i].fd == fd + 1) {
			free_queue(&fds[i].q[0]);
			free_queue(&fds[i].q[1]);
			fds[i].fd = 0;
		}
	pthread_mutex_unlock(&lock);
	return real_close(fd);
}
