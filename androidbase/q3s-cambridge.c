// q3s-cambridge: the Quest 3S colour cameras for SteamOS (task 49.2a, docs/design/prd-49-passthrough.md). It runs in
// the Android base as a client of Meta's camera stream service (HIDL vendor.oculus.hardware.sensors@1.0, through
// q3s-hidl.h) and hands the frames of the colour pair (cameras 4 and 5, camera system "color", purpose
// "passthrough") to one SteamOS client (q3s-passthrough) at a time over the abstract socket @q3s-camera:
//   - the client connects (SOCK_SEQPACKET; uid 0 or 1000 only): the stream is started (prepared on the first one);
//   - first message: struct q3s_cam_config, with the buffers' file descriptors (SCM_RIGHTS: camera 0's buffers, then
//     camera 1's); each is a Qualcomm gralloc buffer, NV12 (Y plane, then interleaved Cb Cr), stride = width;
//   - then one struct q3s_cam_frame per FrameSet (every 20 ms at 50 Hz mains): which buffer holds each camera's
//     frame, its exposure, gain and boot-clock timestamps;
//   - the client hangs up: the stream stops; it stays prepared for the next client.
// The service sends the next FrameSet only after the previous one came back (one outstanding FrameSet per client), so
// each goes back at once. The service fills each camera's buffers in turn (9 of them), so a buffer is refilled about
// 9 frames (180 ms at 50 Hz) after its message: the client has that long to read a frame.
// Protocol of the service (verified with a probe, prd-49): ICameraProvider::getStreamByPurpose 7; ICameraStream
// getMetadata 1 (the buffer pool), prepareStream 3 (our one-element FrameSet queue and ashmem event flag, read bit 1,
// write bit 2; the service's queue for returns), streamControl 6 (START 0, STOP 1); ISensorClient
// getSensorClientInfo 1 is answered with this program's name.
// Usage: q3s-cambridge
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include "q3s-hidl.h"
#include "q3s_camera.h"

#define SENSORS "vendor.oculus.hardware.sensors@1.0::"
#define PROVIDER SENSORS "ICameraProvider"
#define STREAM SENSORS "ICameraStream"
#define CLIENT SENSORS "ISensorClient"
#define FRAMESET_SIZE 904
#define READ_BIT (1u << 0)    // we wake it on our flag after reading a FrameSet
#define WRITE_BIT (1u << 1)   // the service wakes it on our flag after writing one
#define ASHMEM_SET_NAME _IOW(0x77, 1, char[256])
#define ASHMEM_SET_SIZE _IOW(0x77, 3, size_t)

enum { PROVIDER_GET_STREAM_BY_PURPOSE = 7, STREAM_GET_METADATA = 1, STREAM_PREPARE = 3, STREAM_CONTROL = 6 };

struct grantor { uint32_t flags, fd_index, offset, pad; uint64_t extent; };
struct mq_desc { uint64_t grantors; uint32_t ngrantors; uint8_t owns, pad[3]; uint64_t handle; uint32_t quantum, flags; };
struct fmq_config { uint64_t handle; uint8_t owns, pad[7]; uint32_t read_bit, write_bit; };

static struct hidl_conn conn = { .cb_descriptor = CLIENT };

// The running stream: our queue and flag, the service's queue and flag, the buffer pool.
static struct {
	uint32_t handle;
	uint8_t *q;                    // our queue: read position, write position, one FrameSet
	_Atomic uint32_t *flag;
	uint8_t *sq; size_t sq_len; uint64_t sq_size; struct grantor sg[3];
	_Atomic uint32_t *sflag; uint32_t sbit;
	struct q3s_cam_config cfg;
	int fds[2 * Q3S_CAM_MAX_BUFFERS];
	int nfds;
} cam;

static void logf_(const char *msg) { fprintf(stderr, "q3s-cambridge: %s\n", msg); }

static int ashmem(const char *name, size_t size)
{
	int fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
	char n[256] = { 0 };
	strncpy(n, name, sizeof(n) - 1);
	if (fd >= 0 && (ioctl(fd, ASHMEM_SET_NAME, n) < 0 || ioctl(fd, ASHMEM_SET_SIZE, size) < 0)) { close(fd); fd = -1; }
	return fd;
}

static void flag_wake(_Atomic uint32_t *w, uint32_t bits)   // Android's EventFlag::wake
{
	uint32_t old = atomic_fetch_or(w, bits);
	if (~old & bits) syscall(__NR_futex, w, FUTEX_WAKE_BITSET, INT_MAX, NULL, NULL, bits);
}

static int flag_wait(_Atomic uint32_t *w, uint32_t bits, int ms)   // Android's EventFlag::wait
{
	struct timespec dl;
	clock_gettime(CLOCK_MONOTONIC, &dl);
	dl.tv_sec += ms / 1000;
	dl.tv_nsec += (ms % 1000) * 1000000L;
	if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
	for (;;) {
		uint32_t old = atomic_fetch_and(w, ~bits);
		if (old & bits) return 1;
		if (syscall(__NR_futex, w, FUTEX_WAIT_BITSET, old, &dl, NULL, bits) < 0 && errno == ETIMEDOUT) return 0;
	}
}

static int on_reply(void *ctx, uint32_t code, const uint8_t *data, size_t len, struct hidl_parcel *reply)
{
	(void)ctx; (void)data; (void)len;
	static const char name[] = "q3s-cambridge";
	static struct hidl_str info;
	if (code != 1) return -1;   // getSensorClientInfo -> (Result OK, SensorClientInfo { hidl_string name })
	hidl_i32(reply, 0);
	info = (struct hidl_str){ (uint64_t)(uintptr_t)name, sizeof(name) - 1, 0, { 0 } };
	size_t parent = hidl_buffer(reply, &info, sizeof(info));
	hidl_embedded_buffer(reply, name, sizeof(name), parent, offsetof(struct hidl_str, ptr));
	return 0;
}

static void release_handle(uint32_t h)
{
	struct __attribute__((packed)) { uint32_t c1, h1, c2, h2; } refs = { BC_RELEASE, h, BC_DECREFS, h };
	hidl_write(&conn, &refs, sizeof(refs));
}

static int stream_control(int32_t cmd)
{
	struct hidl_parcel p = { 0 };
	hidl_token(&p, STREAM);
	hidl_local_binder(&p);
	hidl_i32(&p, cmd);
	return hidl_call(&conn, cam.handle, STREAM_CONTROL, &p, 0, NULL, NULL);
}

static void close_camera(void)
{
	if (cam.handle) { stream_control(1); release_handle(cam.handle); }   // STOP
	if (cam.q) munmap(cam.q, 4096);
	if (cam.flag) munmap((void *)cam.flag, 4096);
	if (cam.sq) munmap(cam.sq, cam.sq_len);
	if (cam.sflag) munmap((void *)cam.sflag, 4096);
	for (int i = 0; i < cam.nfds; i++) close(cam.fds[i]);
	memset(&cam, 0, sizeof(cam));
}

// Get the colour stream, its buffer pool and our queues, and start it; 0 on success. The service registers its
// client per process and refuses a second prepareStream, so the stream is prepared once per process and kept for
// later clients, which only start and stop it.
static int prepared;

static int open_camera(void)
{
	if (prepared) {
		if (stream_control(0) != 0) { logf_("streamControl START failed"); return -1; }
		logf_("colour stream started again");
		return 0;
	}
	struct binder_transaction_data r;
	// Meta's sensors HAL registers the provider; it can still be starting when a client connects (it starts with the
	// sensor lock's camera services), so wait for it for up to 10 s instead of exiting at once.
	uint32_t prov = 0;
	for (int i = 0; i < 100 && !(prov = hidl_get_service(&conn, PROVIDER, "default")); i++) usleep(100 * 1000);
	if (!prov) { logf_("no camera provider after 10 s"); return -1; }
	struct hidl_parcel p = { 0 };
	hidl_token(&p, PROVIDER);
	hidl_string(&p, "color");         // camera system
	hidl_string(&p, "passthrough");   // purpose
	uint8_t out[64];
	size_t n = sizeof(out);
	int st = hidl_call(&conn, prov, PROVIDER_GET_STREAM_BY_PURPOSE, &p, 0, out, &n);
	release_handle(prov);
	struct flat_binder_object fo = { 0 };
	if (st == 0 && n >= 4 + sizeof(fo)) memcpy(&fo, out + 4, sizeof(fo));
	if (fo.hdr.type != BINDER_TYPE_HANDLE) { logf_("no colour passthrough stream"); return -1; }
	cam.handle = fo.handle;

	// Our queue (one FrameSet: read and write positions, then the data) and our event flag (one word), in ashmem.
	int qfd = ashmem("q3s-cambridge-queue", 4096), efd = ashmem("q3s-cambridge-flag", 4096);
	if (qfd < 0 || efd < 0) { logf_("ashmem"); goto fail; }
	cam.q = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, qfd, 0);
	cam.flag = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, efd, 0);
	if (cam.q == MAP_FAILED || cam.flag == MAP_FAILED) { cam.q = NULL; cam.flag = NULL; logf_("mmap"); goto fail; }
	memset(cam.q, 0, 4096);
	*cam.flag = 0;
	static struct grantor gr[3] = { { 0, 0, 0, 0, 8 }, { 0, 0, 8, 0, 8 }, { 0, 0, 16, 0, FRAMESET_SIZE } };
	static struct hidl_native_handle qh = { 12, 1, 0, { 0 } }, eh = { 12, 1, 0, { 0 } };
	static struct mq_desc desc;
	static struct fmq_config cfg;
	qh.data[0] = qfd;
	eh.data[0] = efd;
	desc = (struct mq_desc){ (uint64_t)(uintptr_t)gr, 3, 0, { 0 }, (uint64_t)(uintptr_t)&qh, FRAMESET_SIZE, 1 };
	cfg = (struct fmq_config){ (uint64_t)(uintptr_t)&eh, 0, { 0 }, READ_BIT, WRITE_BIT };
	memset(&p, 0, sizeof(p));
	hidl_token(&p, STREAM);
	hidl_local_binder(&p);
	size_t d = hidl_buffer(&p, &desc, sizeof(desc));
	hidl_embedded_buffer(&p, gr, sizeof(gr), d, offsetof(struct mq_desc, grantors));
	hidl_embedded_native_handle(&p, &qh, d, offsetof(struct mq_desc, handle));
	size_t f = hidl_buffer(&p, &cfg, sizeof(cfg));
	hidl_embedded_native_handle(&p, &eh, f, offsetof(struct fmq_config, handle));
	st = hidl_call_keep(&conn, cam.handle, STREAM_PREPARE, &p, &r);
	close(qfd);
	close(efd);
	if (st != 0 || !r.data.ptr.buffer) { if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer); logf_("prepareStream failed"); goto fail; }
	// The service's queue (our returns) and flag: map them before the reply buffer goes (it closes their descriptors).
	const struct mq_desc *sd = NULL;
	const struct fmq_config *sc = NULL;
	for (size_t k = 0;; k++) {
		const struct binder_buffer_object *b = hidl_reply_object(&r, k, sizeof(*b));
		if (!b) break;
		if (b->hdr.type != BINDER_TYPE_PTR) continue;
		if (b->length == sizeof(struct mq_desc) && !sd) sd = (const void *)(uintptr_t)b->buffer;
		else if (b->length == sizeof(struct fmq_config) && !sc) sc = (const void *)(uintptr_t)b->buffer;
	}
	if (sd && sd->ngrantors >= 3 && sd->handle) {
		memcpy(cam.sg, (const void *)(uintptr_t)sd->grantors, sizeof(cam.sg));
		const struct hidl_native_handle *h = (const void *)(uintptr_t)sd->handle;
		uint64_t end = 0;
		for (int i = 0; i < 3; i++) if (cam.sg[i].offset + cam.sg[i].extent > end) end = cam.sg[i].offset + cam.sg[i].extent;
		cam.sq_len = (end + 4095) & ~(size_t)4095;
		cam.sq = mmap(NULL, cam.sq_len, PROT_READ | PROT_WRITE, MAP_SHARED, h->data[0], 0);
		if (cam.sq == MAP_FAILED) cam.sq = NULL;
		cam.sq_size = cam.sg[2].extent;
	}
	if (sc && sc->handle) {
		const struct hidl_native_handle *h = (const void *)(uintptr_t)sc->handle;
		cam.sflag = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, h->data[0], 0);
		if (cam.sflag == MAP_FAILED) cam.sflag = NULL;
		cam.sbit = sc->write_bit;
	}
	hidl_free_buffer(&conn, r.data.ptr.buffer);
	if (!cam.sq || cam.sq_size < FRAMESET_SIZE || !cam.sflag) { logf_("the service's queue is not usable"); goto fail; }

	// The buffer pool: per camera {u32 id, u32 count, hidl_vec<ImageBufferHandle>}; each ImageBufferHandle is an
	// ashmem handle and a gralloc handle (2 fds, then ints: magic "msmg", flags, width, height, unaligned width,
	// unaligned height, format, ..., size at int 13).
	memset(&p, 0, sizeof(p));
	hidl_token(&p, STREAM);
	hidl_local_binder(&p);
	st = hidl_call_keep(&conn, cam.handle, STREAM_GET_METADATA, &p, &r);
	const struct binder_buffer_object *top = st == 0 ? hidl_reply_object(&r, 0, sizeof(*top)) : NULL;
	if (top && top->hdr.type == BINDER_TYPE_PTR && top->length >= 16) {
		const uint8_t *t = (const uint8_t *)(uintptr_t)top->buffer;
		uint64_t camv;
		uint32_t ncam;
		memcpy(&camv, t, 8);
		memcpy(&ncam, t + 8, 4);
		cam.cfg.version = Q3S_CAM_VERSION;
		cam.cfg.ncams = ncam < 2 ? ncam : 2;
		for (uint32_t ci = 0; ci < cam.cfg.ncams; ci++) {
			const uint8_t *e = (const uint8_t *)(uintptr_t)camv + 24 * ci;
			uint32_t id, nb;
			uint64_t bv;
			memcpy(&id, e, 4);
			memcpy(&bv, e + 8, 8);
			memcpy(&nb, e + 16, 4);
			if (nb > Q3S_CAM_MAX_BUFFERS) nb = Q3S_CAM_MAX_BUFFERS;
			cam.cfg.camera_id[ci] = id;
			cam.cfg.nbuffers = nb;
			for (uint32_t bi = 0; bi < nb; bi++) {
				uint64_t gh;
				memcpy(&gh, (const uint8_t *)(uintptr_t)bv + 32 * bi + 16, 8);
				const int32_t *h = (const int32_t *)(uintptr_t)gh;   // version, numFds, numInts, fds, ints
				if (!h || h[1] < 1 || h[2] < 14) continue;
				int fd = fcntl(h[3], F_DUPFD_CLOEXEC, 0);
				if (fd < 0) continue;
				cam.fds[cam.nfds++] = fd;
				const int32_t *ints = h + 3 + h[1];
				cam.cfg.width = (uint32_t)ints[2];
				cam.cfg.height = (uint32_t)ints[3];
				cam.cfg.visible_width = (uint32_t)ints[4];
				cam.cfg.visible_height = (uint32_t)ints[5];
				cam.cfg.format = (uint32_t)ints[6];
				cam.cfg.size = (uint32_t)ints[13];
			}
		}
	}
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	if (cam.cfg.ncams != 2 || cam.nfds != 2 * (int)cam.cfg.nbuffers || !cam.cfg.size) { logf_("the buffer pool is not usable"); goto fail; }
	if (stream_control(0) != 0) { logf_("streamControl START failed"); goto fail; }   // START
	char msg[160];
	snprintf(msg, sizeof(msg), "colour stream started: cameras %u and %u, %u buffers each, %ux%u (%ux%u visible), format 0x%x",
	         cam.cfg.camera_id[0], cam.cfg.camera_id[1], cam.cfg.nbuffers, cam.cfg.width, cam.cfg.height,
	         cam.cfg.visible_width, cam.cfg.visible_height, cam.cfg.format);
	logf_(msg);
	prepared = 1;
	return 0;
fail:
	close_camera();
	return -1;
}

// Give a FrameSet back to the service through its queue.
static void give_back(const uint8_t *fs)
{
	_Atomic uint64_t *rp = (_Atomic uint64_t *)(cam.sq + cam.sg[0].offset), *wp = (_Atomic uint64_t *)(cam.sq + cam.sg[1].offset);
	uint64_t w = atomic_load(wp);
	if (w - atomic_load(rp) + FRAMESET_SIZE > cam.sq_size) return;
	memcpy(cam.sq + cam.sg[2].offset + (w % cam.sq_size), fs, FRAMESET_SIZE);
	atomic_store(wp, w + FRAMESET_SIZE);
	flag_wake(cam.sflag, cam.sbit);
}

// The FrameSet's entries (0x58 bytes each from +0x10): camera id, buffer index, two u32, exposure, gain, a double,
// four u64 times in ns. Only the second (+0x38) is on the kernel's boot clock (the capture time); the first (+0x30)
// is on another clock, 23 s behind on the measured boot, and the last two are the delivery times.
static void frame_message(const uint8_t *fs, struct q3s_cam_frame *m)
{
	memset(m, 0, sizeof(*m));
	memcpy(&m->sequence, fs, 8);
	for (int e = 0; e < 2; e++) {
		const uint8_t *en = fs + 0x10 + 0x58 * e;
		uint32_t id, bi;
		memcpy(&id, en, 4);
		memcpy(&bi, en + 4, 4);
		int slot = id == cam.cfg.camera_id[0] ? 0 : id == cam.cfg.camera_id[1] ? 1 : -1;
		if (slot < 0) continue;
		m->buffer[slot] = bi;
		memcpy(&m->exposure_s[slot], en + 0x18, 8);
		memcpy(&m->gain[slot], en + 0x20, 8);
		memcpy(&m->timestamp_ns[slot], en + 0x38, 8);
	}
}

static int send_config(int c)
{
	char ctl[CMSG_SPACE(sizeof(int) * 2 * Q3S_CAM_MAX_BUFFERS)];
	memset(ctl, 0, sizeof(ctl));
	struct iovec iov = { &cam.cfg, sizeof(cam.cfg) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)cam.nfds) };
	struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)cam.nfds);
	memcpy(CMSG_DATA(cm), cam.fds, sizeof(int) * (size_t)cam.nfds);
	return sendmsg(c, &mh, MSG_NOSIGNAL) == (ssize_t)sizeof(cam.cfg) ? 0 : -1;
}

// Serve one client until it hangs up; the stream stays prepared for the next client. A stream that cannot start or
// goes silent ends the process: the supervisor starts it again, and the new process gets a new registration.
static void serve(int c)
{
	if (open_camera() < 0) { close(c); close_camera(); exit(1); }
	if (send_config(c) < 0) { stream_control(1); return; }
	_Atomic uint64_t *rp = (_Atomic uint64_t *)cam.q, *wp = (_Atomic uint64_t *)(cam.q + 8);
	int quiet_ms = 0;
	for (;;) {
		struct pollfd pfd = { .fd = c, .events = POLLIN };
		if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
			char b;
			if (recv(c, &b, 1, MSG_DONTWAIT) <= 0) break;   // the client went away
		}
		if (atomic_load(wp) - atomic_load(rp) < FRAMESET_SIZE && !flag_wait(cam.flag, WRITE_BIT, 100)) {
			if ((quiet_ms += 100) >= 3000) { logf_("no frames for 3 s; restarting"); close(c); close_camera(); exit(1); }
			continue;
		}
		if (atomic_load(wp) - atomic_load(rp) < FRAMESET_SIZE) continue;
		quiet_ms = 0;
		uint8_t fs[FRAMESET_SIZE];
		memcpy(fs, cam.q + 16, FRAMESET_SIZE);
		atomic_store(rp, atomic_load(rp) + FRAMESET_SIZE);
		flag_wake(cam.flag, READ_BIT);
		struct q3s_cam_frame m;
		frame_message(fs, &m);
		int sent = send(c, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT) >= 0 || errno == EAGAIN;
		give_back(fs);
		if (!sent) break;
	}
	stream_control(1);   // STOP
	logf_("colour stream stopped");
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	conn.on_call_reply = on_reply;
	if (hidl_open(&conn) < 0) { perror("q3s-cambridge: hwbinder"); return 1; }
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	memcpy(a.sun_path + 1, Q3S_CAMERA_SOCKET, strlen(Q3S_CAMERA_SOCKET));
	socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(Q3S_CAMERA_SOCKET));
	if (s < 0 || bind(s, (struct sockaddr *)&a, alen) < 0 || listen(s, 2) < 0) { perror("q3s-cambridge: @" Q3S_CAMERA_SOCKET); return 1; }
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) continue;
		struct ucred cr;
		socklen_t cl = sizeof(cr);
		if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || (cr.uid != 0 && cr.uid != 1000)) { close(c); continue; }
		serve(c);
		close(c);
	}
}
