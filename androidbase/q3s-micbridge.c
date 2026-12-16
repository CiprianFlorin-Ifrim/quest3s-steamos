// q3s-micbridge: the Quest 3S microphones for SteamOS (task 16.4.6, docs/design/prd-16-audio.md). It runs in the Android
// base as a client of Meta's audio HAL, as Android's audioserver records there, over the stable AOSP interface
// android.hardware.audio@7.0, and records only while something in SteamOS records.
//
//   pipes:  in the base /mnt/q3s-audio, in SteamOS /run/q3s-audio (q3s-androidbase binds it); q3s-microphones (user
//           steamos) and this program (Android's system) are the same uid 1000. q3s-microphones writes '1' into
//           "mic-control" when its PipeWire source starts and '0' when it stops; this program then opens or closes the
//           HAL's input stream and writes the sound into "mic" (48 kHz, S16LE, stereo), 20 ms at a time, at the
//           microphones' own pace; q3s-microphones drives the PipeWire graph from it.
//   HAL:    IDevicesFactory::openDevice("primary") (code 1), IDevice::openInputStream (10) from AUDIO_DEVICE_IN_BUILTIN_MIC,
//           PCM 16-bit, stereo, 48 kHz, with one
//           RecordTrackMetadata track (source AUDIO_SOURCE_MIC; the HAL refuses an input without a track), then
//           IStreamIn::prepareForReading (23): READ (0) with a byte count through the command queue, NOT_FULL to
//           start a read, NOT_EMPTY when the data and a ReadStatus are there. Closing the stream (19) releases the
//           microphones: the codec drops the dmic regulator and Meta's sensor lock app switches them off (TrustZone).
//           Meta's audio policy lists its "primary input" as 32-bit, but a 32-bit stream read nothing from the capture
//           graph (AGM "graph_read: size_requested 1536 size_read 0") and the HAL answered at once with silence; 16-bit
//           records at the microphones' pace.
//   timing: blocks of 960 frames (20 ms), Android's usual record period: with 192-frame (4 ms) reads the capture graph
//           returned nothing (AGM graph_read: size_read 0) and the HAL gave silence. This program and the HAL's reader thread (prepareForReading's thread id) run at
//           SCHED_FIFO 3, as AudioFlinger's fast capture; needs CAP_SYS_NICE.
//   pace:   the sound goes on at most at real time: if the HAL answers faster than the microphones record (a 32-bit
//           stream gave silence about 40 times faster than real time), this program waits once
//           it is more than AHEAD_MS ahead of the clock; a capture that paces itself never waits.
//   safety: with no '1' the microphones stay closed. If nobody reads the pipe for 1 s (q3s-microphones gone) the
//           stream is closed and the pipe emptied, so the microphones never stay on by themselves.
// Usage: q3s-micbridge
#define _GNU_SOURCE
#include "q3s-hidl.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define FACTORY "android.hardware.audio@7.0::IDevicesFactory"
#define DEVICE "android.hardware.audio@7.0::IDevice"
#define STREAM_IN "android.hardware.audio@7.0::IStreamIn"
#define MIC_PIPE "/mnt/q3s-audio/mic"
#define CONTROL_PIPE "/mnt/q3s-audio/mic-control"
#define RATE 48000
#define FRAME 4                   // 16-bit stereo
#define CHUNK (960 * FRAME)       // 20 ms, Android's record period
#define UNREAD_MS 1000            // nobody read the pipe this long: close
#define RT_PRIORITY 3
#define AHEAD_MS 20               // at most this far ahead of real time

enum { FACTORY_OPEN_DEVICE = 1, DEVICE_OPEN_INPUT_STREAM = 10, STREAM_CLOSE = 19, STREAM_IN_PREPARE_FOR_READING = 23 };
enum { EF_NOT_EMPTY = 1, EF_NOT_FULL = 2 };

struct grantor { uint32_t flags, fd_index, offset, pad; uint64_t extent; };
struct mq_desc { uint64_t grantors; uint32_t ngrantors; uint8_t owns, pad[3]; uint64_t handle; uint32_t quantum, flags; };
struct device_address { struct hidl_str type; uint8_t d, pad[7]; struct hidl_str id; };
struct audio_config {
	struct hidl_str format; uint32_t rate, pad0; struct hidl_str mask;
	uint8_t offload_d, pad1[7]; uint8_t offload[120];
	uint64_t frame_count;
};
struct hvec { uint64_t ptr; uint32_t size; uint8_t owns, pad[3]; };
struct mq { uint8_t *base; size_t map_len; _Atomic uint64_t *rp, *wp; uint8_t *data; uint64_t size; _Atomic uint32_t *ef; uint32_t quantum; };

static struct hidl_conn conn = { .cb_descriptor = "q3s.micbridge" };
static uint32_t stream;   // IStreamIn handle, 0 when closed
static struct mq cmdq, dataq, statq;

static void logf_(const char *msg) { fprintf(stderr, "q3s-micbridge: %s\n", msg); }

static void realtime(pid_t tid, const char *what)
{
	struct sched_param sp = { .sched_priority = RT_PRIORITY };
	if (sched_setscheduler(tid, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) < 0)
		fprintf(stderr, "q3s-micbridge: SCHED_FIFO for %s (tid %d): %s\n", what, (int)tid, strerror(errno));
}

static int map_mq(const struct mq_desc *d, struct mq *q)
{
	if (!d || d->ngrantors < 3 || !d->handle) return -1;
	const struct grantor *g = (const struct grantor *)(uintptr_t)d->grantors;
	const struct hidl_native_handle *h = (const void *)(uintptr_t)d->handle;
	uint64_t end = 0;
	for (uint32_t i = 0; i < d->ngrantors; i++) if (g[i].offset + g[i].extent > end) end = g[i].offset + g[i].extent;
	q->map_len = (end + 4095) & ~(size_t)4095;
	q->base = mmap(NULL, q->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, h->data[0], 0);   // before the reply is freed
	if (q->base == MAP_FAILED) { q->base = NULL; return -1; }
	q->rp = (_Atomic uint64_t *)(q->base + g[0].offset);
	q->wp = (_Atomic uint64_t *)(q->base + g[1].offset);
	q->data = q->base + g[2].offset;
	q->size = g[2].extent;
	q->ef = d->ngrantors >= 4 ? (_Atomic uint32_t *)(q->base + g[3].offset) : NULL;
	q->quantum = d->quantum;
	return q->size && q->quantum ? 0 : -1;
}

static void unmap_mq(struct mq *q)
{
	if (q->base) munmap(q->base, q->map_len);
	memset(q, 0, sizeof(*q));
}

static size_t mq_write(struct mq *q, const void *buf, size_t n)
{
	uint64_t w = atomic_load(q->wp), r = atomic_load(q->rp);
	size_t room = q->size - (w - r);
	if (n > room) n = room;
	n -= n % q->quantum;
	for (size_t i = 0; i < n; i++) q->data[(w + i) % q->size] = ((const uint8_t *)buf)[i];
	atomic_store(q->wp, w + n);
	return n;
}

static size_t mq_read(struct mq *q, void *buf, size_t n)
{
	uint64_t w = atomic_load(q->wp), r = atomic_load(q->rp);
	if (n > w - r) n = w - r;
	for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = q->data[(r + i) % q->size];
	atomic_store(q->rp, r + n);
	return n;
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

static uint32_t reply_binder(const struct binder_transaction_data *r)
{
	const struct flat_binder_object *o = hidl_reply_object(r, 0, sizeof(*o));
	return o && o->hdr.type == BINDER_TYPE_HANDLE ? o->handle : 0;
}

static int32_t reply_result(const struct binder_transaction_data *r)   // the Result after the status
{
	int32_t v = -1;
	if (r->data_size >= 8) memcpy(&v, (const uint8_t *)(uintptr_t)r->data.ptr.buffer + 4, 4);
	return v;
}

static void release_handle(uint32_t h)
{
	struct __attribute__((packed)) { uint32_t c1, h1, c2, h2; } refs = { BC_RELEASE, h, BC_DECREFS, h };
	hidl_write(&conn, &refs, sizeof(refs));
}

static void close_stream(void)
{
	if (stream) {
		struct hidl_parcel p = { 0 };
		hidl_token(&p, STREAM_IN);
		hidl_call(&conn, stream, STREAM_CLOSE, &p, 0, NULL, NULL);
		release_handle(stream);
		logf_("microphone stream closed");
	}
	stream = 0;
	unmap_mq(&cmdq);
	unmap_mq(&dataq);
	unmap_mq(&statq);
}

// Open the microphone stream and its queues; 0 on success.
static int open_stream(void)
{
	struct binder_transaction_data r;
	uint32_t factory = hidl_get_service(&conn, FACTORY, "default");
	if (!factory) return -1;
	struct hidl_parcel p = { 0 };
	hidl_token(&p, FACTORY);
	hidl_string(&p, "primary");
	int st = hidl_call_keep(&conn, factory, FACTORY_OPEN_DEVICE, &p, &r);
	uint32_t dev = st == 0 && reply_result(&r) == 0 ? reply_binder(&r) : 0;
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	release_handle(factory);
	if (!dev) { logf_("openDevice(primary) failed"); return -1; }

	static const char type[] = "AUDIO_DEVICE_IN_BUILTIN_MIC", empty[] = "", fmt[] = "AUDIO_FORMAT_PCM_16_BIT",
		mask[] = "AUDIO_CHANNEL_IN_STEREO", source[] = "AUDIO_SOURCE_MIC";
	static struct device_address addr;
	static struct audio_config cfg;
	static struct hvec flagv, tracks;
	static uint8_t track[104];   // RecordTrackMetadata: source @0, gain @0x10, destination @0x18 (unspecified), channelMask @0x48, tags @0x58
	addr = (struct device_address){ { (uintptr_t)type, sizeof(type) - 1, 0, { 0 } }, 0, { 0 }, { (uintptr_t)empty, 0, 0, { 0 } } };
	memset(&cfg, 0, sizeof(cfg));
	cfg.format = (struct hidl_str){ (uintptr_t)fmt, sizeof(fmt) - 1, 0, { 0 } };
	cfg.rate = RATE;
	cfg.mask = (struct hidl_str){ (uintptr_t)mask, sizeof(mask) - 1, 0, { 0 } };
	flagv = (struct hvec){ 0, 0, 0, { 0 } };
	memset(track, 0, sizeof(track));
	const struct hidl_str hs = { (uintptr_t)source, sizeof(source) - 1, 0, { 0 } }, hm = { (uintptr_t)mask, sizeof(mask) - 1, 0, { 0 } };
	const float gain = 1.0f;
	memcpy(track, &hs, sizeof(hs));
	memcpy(track + 0x10, &gain, sizeof(gain));
	memcpy(track + 0x48, &hm, sizeof(hm));
	tracks = (struct hvec){ (uintptr_t)track, 1, 0, { 0 } };
	memset(&p, 0, sizeof(p));
	hidl_token(&p, DEVICE);
	hidl_i32(&p, 2);   // ioHandle
	size_t a = hidl_buffer(&p, &addr, sizeof(addr));
	hidl_embedded_buffer(&p, type, sizeof(type), a, 0);
	hidl_embedded_buffer(&p, empty, 1, a, 0x18);   // address.id: the union's first member, discriminator 0
	size_t c = hidl_buffer(&p, &cfg, sizeof(cfg));
	hidl_embedded_buffer(&p, fmt, sizeof(fmt), c, 0);
	hidl_embedded_buffer(&p, mask, sizeof(mask), c, 0x18);
	size_t fv = hidl_buffer(&p, &flagv, sizeof(flagv));
	hidl_embedded_buffer(&p, NULL, 0, fv, 0);
	size_t tv = hidl_buffer(&p, &tracks, sizeof(tracks));
	size_t ta = hidl_embedded_buffer(&p, track, sizeof(track), tv, 0);
	hidl_embedded_buffer(&p, source, sizeof(source), ta, 0);
	hidl_embedded_buffer(&p, mask, sizeof(mask), ta, 0x48);
	hidl_embedded_buffer(&p, NULL, 0, ta, 0x58);
	st = hidl_call_keep(&conn, dev, DEVICE_OPEN_INPUT_STREAM, &p, &r);
	stream = st == 0 && reply_result(&r) == 0 ? reply_binder(&r) : 0;
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	release_handle(dev);   // the stream keeps the device open in the HAL
	if (!stream) { logf_("openInputStream(builtin mic) failed"); return -1; }

	memset(&p, 0, sizeof(p));
	hidl_token(&p, STREAM_IN);
	uint32_t frame = FRAME, frames = CHUNK / FRAME;
	hidl_put(&p, &frame, 4);
	hidl_put(&p, &frames, 4);
	st = hidl_call_keep(&conn, stream, STREAM_IN_PREPARE_FOR_READING, &p, &r);
	int nq = 0;
	if (st == 0 && reply_result(&r) == 0) {
		for (size_t k = 0; nq < 3; k++) {   // commandMQ, dataMQ, statusMQ, in this order
			const struct binder_buffer_object *b = hidl_reply_object(&r, k, sizeof(*b));
			if (!b) break;
			if (b->hdr.type != BINDER_TYPE_PTR || b->length != sizeof(struct mq_desc)) continue;
			if (map_mq((const void *)(uintptr_t)b->buffer, nq == 0 ? &cmdq : nq == 1 ? &dataq : &statq) < 0) break;
			nq++;
		}
	}
	int32_t reader = 0;   // threadId: the reply's last field, after the three queue descriptors
	if (nq == 3 && r.data_size >= 12) memcpy(&reader, (const uint8_t *)(uintptr_t)r.data.ptr.buffer + r.data_size - 4, 4);
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	if (nq != 3 || !dataq.ef || statq.quantum > 64) { logf_("prepareForReading failed"); close_stream(); return -1; }
	if (reader > 0) realtime(reader, "the HAL's reader thread");
	fprintf(stderr, "q3s-micbridge: microphone stream open (builtin mic, 48 kHz, 16-bit stereo, reader thread %d)\n", (int)reader);
	return 0;
}

// Read one block from the microphones; its size, or -1 when the HAL does not answer.
static ssize_t read_block(uint8_t *buf, size_t max)
{
	struct { int32_t cmd, pad; uint64_t bytes; } rp = { 0, 0, max };   // ReadParameters: READ, byte count
	if (mq_write(&cmdq, &rp, sizeof(rp)) != sizeof(rp)) return -1;
	flag_wake(dataq.ef, EF_NOT_FULL);
	if (!flag_wait(dataq.ef, EF_NOT_EMPTY, 1000)) return -1;
	uint8_t status[64];
	if (mq_read(&statq, status, statq.quantum) != statq.quantum) return -1;
	int32_t res;
	uint64_t n;
	memcpy(&res, status, 4);
	memcpy(&n, status + 8, 8);
	if (res != 0 || n > max) return -1;
	return (ssize_t)mq_read(&dataq, buf, (size_t)n);
}

static int open_pipe(const char *path)
{
	if (mkfifo(path, 0600) < 0 && errno != EEXIST) return -1;
	return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);   // read and write: no hang-up when the other side closes it
}

static int pipe_fill(int fd)
{
	int n = 0;
	return ioctl(fd, FIONREAD, &n) < 0 ? 0 : n;
}

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

// The last of the control bytes waiting ('1' record, '0' stop), or -1 when none waits.
static int control(int fd)
{
	char b[64];
	int want = -1;
	ssize_t n;
	while ((n = read(fd, b, sizeof(b))) > 0)
		for (ssize_t i = 0; i < n; i++) if (b[i] == '0' || b[i] == '1') want = b[i] == '1';
	return want;
}

int main(void)
{
	if (hidl_open(&conn) < 0) { perror("q3s-micbridge: hwbinder"); return 1; }
	const int data = open_pipe(MIC_PIPE), ctl = open_pipe(CONTROL_PIPE);
	if (data < 0 || ctl < 0) { perror("q3s-micbridge: " MIC_PIPE); return 1; }
	realtime(0, "the bridge");
	static uint8_t buf[CHUNK], junk[4096];
	int want = 0;
	long full_since = 0, started_us = 0;
	uint64_t frames = 0;
	logf_("waiting for q3s-microphones (" CONTROL_PIPE ")");
	for (;;) {
		const int c = control(ctl);
		if (c >= 0 && c != want) {
			want = c;
			if (!want) close_stream();
		}
		if (!want) {
			while (read(data, junk, sizeof(junk)) > 0) {}   // nothing old for the next start
			struct pollfd pf = { ctl, POLLIN, 0 };
			poll(&pf, 1, -1);
			continue;
		}
		if (!stream) {
			if (open_stream() < 0) {
				struct pollfd pf = { ctl, POLLIN, 0 };
				poll(&pf, 1, 2000);   // the HAL not there yet: try again, or stop on '0'
				continue;
			}
			started_us = now_ms() * 1000L;
			frames = 0;
		}
		const ssize_t n = read_block(buf, sizeof(buf));
		if (n < 0) {
			logf_("the HAL stopped answering; opening the stream again");
			close_stream();
			continue;
		}
		frames += (uint64_t)n / FRAME;
		const long ahead_us = (long)(frames * 1000000ULL / RATE) - (now_ms() * 1000L - started_us);
		if (ahead_us > AHEAD_MS * 1000L) usleep((useconds_t)(ahead_us - AHEAD_MS * 1000L));
		if (n > 0 && write(data, buf, (size_t)n) != n) {   // a full pipe: nobody reads it
			const long now = now_ms();
			if (!full_since) full_since = now;
			if (now - full_since >= UNREAD_MS) {
				logf_("nobody reads the microphones; closing");
				close_stream();
				want = 0;
				full_since = 0;
			}
		} else if (pipe_fill(data) < 32768) {
			full_since = 0;
		}
	}
}
