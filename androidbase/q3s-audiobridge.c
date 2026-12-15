// q3s-audiobridge: the Quest 3S speakers for SteamOS (task 16.3, docs/design/prd-16-audio.md). It runs in the
// Android base as a client of Meta's audio HAL, as Android's audioserver is, over the stable AOSP interface
// android.hardware.audio@7.0, and plays what SteamOS's PipeWire writes into a pipe (module-pipe-tunnel, sink
// "Quest 3S Speakers", 48 kHz, S32LE, stereo). The HAL does Meta's routing, calibration and amplifier setup.
//
//   pipe:   /mnt/q3s-audio/speaker in the base, SteamOS's /run/q3s-audio/speaker (q3s-androidbase binds it); PipeWire
//           (user steamos) and this program (Android's system) are the same uid 1000. The pipe holds 32 KiB (85 ms):
//           the tunnel matches its rate to the pipe's fill level, so this program only reads at the speakers' pace.
//   HAL:    IDevicesFactory::openDevice("primary") (code 1), IDevice::openOutputStream (9) to the bus device
//           "bus1_default" (AUDIO_DEVICE_OUT_BUS, PCM 32-bit, flags FAST and PRIMARY), as Meta's audio policy opens it
//           for Horizon's default output (vendor/etc/audio_policy_configuration.xml, mixport_bus1); Horizon never uses
//           AUDIO_DEVICE_OUT_SPEAKER, and a stream to it is taken in real time but stays silent (task 16.5.1).
//           IStreamOut::prepareForWriting (23): PCM through the data queue, WRITE (0) through the command queue, the
//           data queue's event flag word (NOT_EMPTY 1, NOT_FULL 2), a WriteStatus (32 bytes) back per write.
//           Codes and sizes from the HIDL proxies of Meta's v71 build (DeviceAddress 40 bytes, AudioConfig 176).
//   idle:   after 2 s without data the stream goes to standby (code 9), which powers the amplifiers down; the next
//           write wakes it. If the HAL goes away, the stream is opened again when it is back.
// Usage: q3s-audiobridge
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include "q3s-hidl.h"

#define FACTORY "android.hardware.audio@7.0::IDevicesFactory"
#define DEVICE "android.hardware.audio@7.0::IDevice"
#define STREAM_OUT "android.hardware.audio@7.0::IStreamOut"
#define SPEAKER_PIPE "/mnt/q3s-audio/speaker"
#define RATE 48000
#define FRAME 8                   // 32-bit stereo
#define CHUNK (RATE / 50 * FRAME) // 20 ms
#define IDLE_MS 2000

enum { FACTORY_OPEN_DEVICE = 1, DEVICE_OPEN_OUTPUT_STREAM = 9, STREAM_STANDBY = 9, STREAM_CLOSE = 19,
	STREAM_OUT_PREPARE_FOR_WRITING = 23 };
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

static struct hidl_conn conn = { .cb_descriptor = "q3s.audiobridge" };
static uint32_t stream;   // IStreamOut handle, 0 when closed
static struct mq cmdq, dataq, statq;

static void logf_(const char *msg) { fprintf(stderr, "q3s-audiobridge: %s\n", msg); }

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
		hidl_token(&p, STREAM_OUT);
		hidl_call(&conn, stream, STREAM_CLOSE, &p, 0, NULL, NULL);
		release_handle(stream);
	}
	stream = 0;
	unmap_mq(&cmdq);
	unmap_mq(&dataq);
	unmap_mq(&statq);
}

// Open the speaker stream and its queues; 0 on success.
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

	static const char type[] = "AUDIO_DEVICE_OUT_BUS", bus[] = "bus1_default", fmt[] = "AUDIO_FORMAT_PCM_32_BIT",
		mask[] = "AUDIO_CHANNEL_OUT_STEREO", flag0[] = "AUDIO_OUTPUT_FLAG_FAST", flag1[] = "AUDIO_OUTPUT_FLAG_PRIMARY";
	static struct device_address addr;
	static struct audio_config cfg;
	static struct hidl_str flags[2];
	static struct hvec flagv, tracks;
	addr = (struct device_address){ { (uintptr_t)type, sizeof(type) - 1, 0, { 0 } }, 0, { 0 }, { (uintptr_t)bus, sizeof(bus) - 1, 0, { 0 } } };
	memset(&cfg, 0, sizeof(cfg));
	cfg.format = (struct hidl_str){ (uintptr_t)fmt, sizeof(fmt) - 1, 0, { 0 } };
	cfg.rate = RATE;
	cfg.mask = (struct hidl_str){ (uintptr_t)mask, sizeof(mask) - 1, 0, { 0 } };
	flags[0] = (struct hidl_str){ (uintptr_t)flag0, sizeof(flag0) - 1, 0, { 0 } };
	flags[1] = (struct hidl_str){ (uintptr_t)flag1, sizeof(flag1) - 1, 0, { 0 } };
	flagv = (struct hvec){ (uintptr_t)flags, 2, 0, { 0 } };
	tracks = (struct hvec){ 0, 0, 0, { 0 } };
	memset(&p, 0, sizeof(p));
	hidl_token(&p, DEVICE);
	hidl_i32(&p, 1);   // ioHandle
	size_t a = hidl_buffer(&p, &addr, sizeof(addr));
	hidl_embedded_buffer(&p, type, sizeof(type), a, 0);
	hidl_embedded_buffer(&p, bus, sizeof(bus), a, 0x18);   // address.id: the union's first member, discriminator 0
	size_t c = hidl_buffer(&p, &cfg, sizeof(cfg));
	hidl_embedded_buffer(&p, fmt, sizeof(fmt), c, 0);
	hidl_embedded_buffer(&p, mask, sizeof(mask), c, 0x18);
	size_t fv = hidl_buffer(&p, &flagv, sizeof(flagv));
	size_t fa = hidl_embedded_buffer(&p, flags, sizeof(flags), fv, 0);
	hidl_embedded_buffer(&p, flag0, sizeof(flag0), fa, 0);
	hidl_embedded_buffer(&p, flag1, sizeof(flag1), fa, sizeof(struct hidl_str));
	size_t tv = hidl_buffer(&p, &tracks, sizeof(tracks));
	hidl_embedded_buffer(&p, NULL, 0, tv, 0);
	st = hidl_call_keep(&conn, dev, DEVICE_OPEN_OUTPUT_STREAM, &p, &r);
	stream = st == 0 && reply_result(&r) == 0 ? reply_binder(&r) : 0;
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	release_handle(dev);   // the stream keeps the device open in the HAL
	if (!stream) { logf_("openOutputStream(bus1_default) failed"); return -1; }

	memset(&p, 0, sizeof(p));
	hidl_token(&p, STREAM_OUT);
	uint32_t frame = FRAME, frames = CHUNK / FRAME;
	hidl_put(&p, &frame, 4);
	hidl_put(&p, &frames, 4);
	st = hidl_call_keep(&conn, stream, STREAM_OUT_PREPARE_FOR_WRITING, &p, &r);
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
	if (r.data.ptr.buffer) hidl_free_buffer(&conn, r.data.ptr.buffer);
	if (nq != 3 || !dataq.ef || statq.quantum > 64) { logf_("prepareForWriting failed"); close_stream(); return -1; }
	logf_("speaker stream open (bus1_default, 48 kHz, 32-bit stereo)");
	return 0;
}

// Write one block of whole frames; -1 when the HAL does not answer (the stream is then opened again).
static int write_block(const uint8_t *buf, size_t n)
{
	while (n > 0) {
		size_t w = mq_write(&dataq, buf, n);
		int32_t cmd = 0;   // WriteCommand::WRITE
		if (mq_write(&cmdq, &cmd, sizeof(cmd)) != sizeof(cmd)) return -1;
		flag_wake(dataq.ef, EF_NOT_EMPTY);
		if (!flag_wait(dataq.ef, EF_NOT_FULL, 1000)) return -1;
		uint8_t status[64];
		if (mq_read(&statq, status, statq.quantum) != statq.quantum) return -1;
		int32_t res;
		memcpy(&res, status, 4);
		if (res != 0) return -1;
		buf += w;
		n -= w;
	}
	return 0;
}

static void standby(void)
{
	struct hidl_parcel p = { 0 };
	hidl_token(&p, STREAM_OUT);
	hidl_call(&conn, stream, STREAM_STANDBY, &p, 0, NULL, NULL);
}

static int open_pipe(void)
{
	if (mkfifo(SPEAKER_PIPE, 0600) < 0 && errno != EEXIST) return -1;
	int fd = open(SPEAKER_PIPE, O_RDWR | O_NONBLOCK | O_CLOEXEC);   // read and write: no hang-up when PipeWire closes it
	if (fd >= 0) fcntl(fd, F_SETPIPE_SZ, 32768);
	return fd;
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	if (hidl_open(&conn) < 0) { perror("q3s-audiobridge: hwbinder"); return 1; }
	int fd = open_pipe();
	if (fd < 0) { perror("q3s-audiobridge: " SPEAKER_PIPE); return 1; }
	static uint8_t buf[CHUNK + FRAME];
	size_t have = 0;
	int idle = 1;
	for (;;) {
		if (!stream && open_stream() < 0) { sleep(2); continue; }
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, IDLE_MS);
		if (pr < 0 && errno == EINTR) continue;
		if (pr == 0) {   // nothing for 2 s: let the amplifiers power down
			if (!idle) { standby(); idle = 1; }
			continue;
		}
		ssize_t n = read(fd, buf + have, CHUNK - have);
		if (n <= 0) continue;
		have += (size_t)n;
		size_t whole = have - have % FRAME;
		idle = 0;
		if (write_block(buf, whole) < 0) {
			logf_("the HAL stopped answering; opening the stream again");
			close_stream();
			have = 0;
			continue;
		}
		memmove(buf, buf + whole, have - whole);
		have -= whole;
	}
}
