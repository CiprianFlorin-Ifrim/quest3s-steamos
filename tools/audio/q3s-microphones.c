// q3s-microphones: the Quest 3S microphones as a PipeWire source that drives the graph on the microphones' own clock
// (task 16.4.6, docs/design/prd-16-audio.md), as a sound card's ALSA source does on the Steam Frame.
//
// The microphones belong to Meta's audio HAL in the Android base; q3s-micbridge there records them while this source
// runs and writes the sound into /run/q3s-audio/mic, 20 ms at a time, at the microphones' pace. This program is a
// PipeWire stream with media.class Audio/Source and the DRIVER flag: when a quantum of sound is in the pipe it starts
// a graph cycle (pw_stream_trigger_process) and hands that quantum to the graph, so PipeWire takes exactly what the
// microphones give: no clock drift, no resampling, no overflow.
//
//   control: '1' into /run/q3s-audio/mic-control when the source starts streaming (an application records), '0' when it
//            stops, so the microphones are on only while something records (Meta's sensor lock app powers them then).
//   format:  48 kHz, S16LE, stereo, as the HAL records the built-in microphones; PipeWire's adapter converts.
//   quantum: forced to 480 frames (10 ms), as the speakers; more than two quanta waiting are dropped from the front,
//            so the delay stays at most about 40 ms behind the microphones (the bridge reads 20 ms at a time).
//   pace:    a cycle for data starts at most every 8 ms, so a bridge that sends faster than real time cannot run the
//            graph faster; what it sends beyond two quanta is dropped.
//   no data: while streaming without sound from the bridge (it is starting, or gone) the graph runs on a 10 ms timer
//            and gives silence, so recording applications do not stall.
// Usage: q3s-microphones   (a user service: q3s-microphones.service)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pipewire/pipewire.h>
#include <spa/support/thread.h>
#include <spa/param/audio/format-utils.h>

#define DATA_PIPE "/run/q3s-audio/mic"
#define CONTROL_PIPE "/run/q3s-audio/mic-control"
#define RATE 48000
#define CHANNELS 2
#define FRAME (CHANNELS * 2)
#define QUANTUM 480
#define QUANTUM_BYTES (QUANTUM * FRAME)
#define PERIOD_NS (1000000000ULL * QUANTUM / RATE)
#define MAX_WAITING (2 * QUANTUM_BYTES)          // more than this waiting: the oldest is dropped
#define NO_DATA_NS (100000000ULL)                // this long without a quantum while streaming: run on the timer
#define PENDING_NS (100000000ULL)
#define MIN_GAP_NS (8000000ULL)                  // data cycles at most this often (a quantum is 10 ms)

struct impl {
	struct pw_main_loop *main;
	struct pw_context *context;
	struct pw_core *core;
	struct pw_stream *stream;
	struct spa_hook stream_listener;
	struct spa_thread_utils *thread_utils;   // the context's: real-time through module-rt (rtkit)
	struct spa_thread *clock_thread;
	int data_fd, control_fd, wake_fd;   // wake_fd: the clock thread sleeps on it while nothing records
	atomic_int quit, streaming, pending;
	_Atomic uint64_t pending_since;
	atomic_uint dropped;
};

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static int pipe_fill(int fd)
{
	int n = 0;
	return ioctl(fd, FIONREAD, &n) < 0 ? 0 : n;
}

static int open_pipe(const char *path)
{
	if (mkfifo(path, 0600) < 0 && errno != EEXIST) return -1;
	return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);   // read and write: no hang-up when the bridge closes it
}

// The graph's process for this source, in PipeWire's real-time data thread: one quantum of the microphones' sound,
// or silence when none is there.
static void on_process(void *data)
{
	struct impl *impl = data;
	// Only for a cycle this program started: PipeWire also calls process for an output stream when a buffer comes
	// back, and a quantum produced then ran the graph about 55 times faster than the microphones (silence).
	if (!atomic_exchange(&impl->pending, 0)) return;
	struct pw_buffer *b = pw_stream_dequeue_buffer(impl->stream);
	if (!b) return;
	struct spa_data *d = &b->buffer->datas[0];
	if (!d->data) { pw_stream_queue_buffer(impl->stream, b); return; }
	uint32_t want = QUANTUM_BYTES;
	if (b->requested) want = SPA_MIN((uint32_t)(b->requested * FRAME), want);
	want = SPA_MIN(want, d->maxsize);
	want -= want % FRAME;
	ssize_t got = 0;
	if (pipe_fill(impl->data_fd) >= (int)want) got = read(impl->data_fd, d->data, want);
	if (got < (ssize_t)want) memset((uint8_t *)d->data + (got > 0 ? got : 0), 0, want - (got > 0 ? (size_t)got : 0));
	d->chunk->offset = 0;
	d->chunk->stride = FRAME;
	d->chunk->size = want;
	pw_stream_queue_buffer(impl->stream, b);
}

static void trigger(struct impl *impl, uint64_t now)
{
	if (atomic_load(&impl->pending) && now - atomic_load(&impl->pending_since) < PENDING_NS) return;
	atomic_store(&impl->pending_since, now);
	atomic_store(&impl->pending, 1);
	pw_stream_trigger_process(impl->stream);
}

// The clock: a quantum in the pipe starts a cycle; without data for NO_DATA_NS a 10 ms timer does (silence).
static void *clock_main(void *data)
{
	struct impl *impl = data;
	uint64_t last_data = 0, last_cycle = 0, next = now_ns() + PERIOD_NS, report_at = now_ns();
	unsigned reported = 0;
	uint8_t junk[QUANTUM_BYTES];
	while (!atomic_load(&impl->quit)) {
		const int streaming = atomic_load(&impl->streaming);
		uint64_t now = now_ns();
		const int clocked = streaming && now - last_data < NO_DATA_NS;
		// Not recording: no timer and no data pipe (a 100 ms timer woke the thread 10 times a second for nothing); the state callback wakes it.
		int timeout = !streaming ? -1 : clocked ? 20 : next > now ? (int)((next - now) / 1000000ULL) + 1 : 0;
		struct pollfd pfd[2] = { { .fd = streaming ? impl->data_fd : -1, .events = POLLIN }, { .fd = impl->wake_fd, .events = POLLIN } };
		if (poll(pfd, 2, timeout) > 0 && (pfd[1].revents & POLLIN)) {
			uint64_t n;
			if (read(impl->wake_fd, &n, sizeof(n)) < 0) { }
		}
		now = now_ns();
		if (!streaming) { next = now + PERIOD_NS; continue; }
		int fill = pipe_fill(impl->data_fd);
		while (fill > MAX_WAITING + QUANTUM_BYTES) {   // the graph fell behind: drop the oldest, keep the delay short
			if (read(impl->data_fd, junk, sizeof(junk)) <= 0) break;
			atomic_fetch_add(&impl->dropped, 1);
			fill = pipe_fill(impl->data_fd);
		}
		if (fill >= QUANTUM_BYTES) {
			last_data = now;
			if (now - last_cycle >= MIN_GAP_NS) {
				last_cycle = now;
				trigger(impl, now);
			} else {
				const struct timespec gap = { 0, (long)(MIN_GAP_NS - (now - last_cycle)) };
				nanosleep(&gap, NULL);   // the pipe stays readable: wait out the gap instead of spinning
			}
			next = now + PERIOD_NS;
		} else if (now - last_data >= NO_DATA_NS && now >= next) {
			next += PERIOD_NS;
			if (next < now) next = now + PERIOD_NS;
			trigger(impl, now);
		}
		if (now - report_at >= 10000000000ULL) {
			const unsigned dropped = atomic_load(&impl->dropped);
			if (dropped != reported) fprintf(stderr, "q3s-microphones: %u quanta dropped (the graph fell behind)\n", dropped - reported);
			reported = dropped;
			report_at = now;
		}
	}
	return NULL;
}

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
	struct impl *impl = data;
	(void)old;
	const int streaming = state == PW_STREAM_STATE_STREAMING;
	if (streaming != atomic_load(&impl->streaming)) {
		const char c = streaming ? '1' : '0';
		if (write(impl->control_fd, &c, 1) != 1) fprintf(stderr, "q3s-microphones: " CONTROL_PIPE ": %s\n", strerror(errno));
		fprintf(stderr, "q3s-microphones: %s\n", streaming ? "recording: microphones on" : "not recording: microphones off");
	}
	atomic_store(&impl->streaming, streaming);
	if (streaming && write(impl->wake_fd, &(uint64_t){ 1 }, sizeof(uint64_t)) < 0) { }
	if (state == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "q3s-microphones: stream error: %s\n", error ? error : "unknown");
		pw_main_loop_quit(impl->main);
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state_changed,
	.process = on_process,
};

static struct impl impl_;

static void on_signal(void *data, int sig)
{
	(void)sig;
	pw_main_loop_quit(((struct impl *)data)->main);
}

int main(int argc, char *argv[])
{
	struct impl *impl = &impl_;
	pw_init(&argc, &argv);
	impl->data_fd = open_pipe(DATA_PIPE);
	impl->control_fd = open_pipe(CONTROL_PIPE);
	if (impl->data_fd < 0 || impl->control_fd < 0) { perror("q3s-microphones: " DATA_PIPE); return 1; }
	impl->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (impl->wake_fd < 0) { perror("q3s-microphones: eventfd"); return 1; }
	const char off = '0';   // whatever a crashed run left: microphones off until a recording starts
	if (write(impl->control_fd, &off, 1) != 1) fprintf(stderr, "q3s-microphones: " CONTROL_PIPE ": %s\n", strerror(errno));
	impl->main = pw_main_loop_new(NULL);
	struct pw_loop *loop = pw_main_loop_get_loop(impl->main);
	pw_loop_add_signal(loop, SIGINT, on_signal, impl);
	pw_loop_add_signal(loop, SIGTERM, on_signal, impl);
	impl->context = pw_context_new(loop, NULL, 0);
	if (!impl->context) { perror("q3s-microphones: pw_context_new"); return 1; }
	impl->core = pw_context_connect(impl->context, NULL, 0);
	if (!impl->core) { perror("q3s-microphones: connect to PipeWire"); return 1; }
	impl->stream = pw_stream_new(impl->core, "q3s-microphones", pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CLASS, "Audio/Source",
		PW_KEY_NODE_NAME, "q3s_microphones",
		PW_KEY_NODE_DESCRIPTION, "Quest 3S Microphones",
		PW_KEY_NODE_FORCE_QUANTUM, "480",
		PW_KEY_NODE_RATE, "1/48000",
		PW_KEY_PRIORITY_DRIVER, "1100",
		PW_KEY_PRIORITY_SESSION, "1100",
		NULL));
	if (!impl->stream) { perror("q3s-microphones: pw_stream_new"); return 1; }
	pw_stream_add_listener(impl->stream, &impl->stream_listener, &stream_events, impl);
	uint8_t buf[1024];
	struct spa_pod_builder bld = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_audio_info_raw info = { .format = SPA_AUDIO_FORMAT_S16_LE, .rate = RATE, .channels = CHANNELS,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR } };
	const struct spa_pod *params[1] = { spa_format_audio_raw_build(&bld, SPA_PARAM_EnumFormat, &info) };
	if (pw_stream_connect(impl->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) < 0) {
		fprintf(stderr, "q3s-microphones: pw_stream_connect failed\n");
		return 1;
	}
	impl->thread_utils = pw_context_get_object(impl->context, SPA_TYPE_INTERFACE_ThreadUtils);
	if (!impl->thread_utils) { fprintf(stderr, "q3s-microphones: no thread utils in the context\n"); return 1; }
	impl->clock_thread = spa_thread_utils_create(impl->thread_utils, NULL, clock_main, impl);
	if (!impl->clock_thread) { fprintf(stderr, "q3s-microphones: no clock thread\n"); return 1; }
	int rt = -1;
	for (int i = 0; i < 20 && (rt = spa_thread_utils_acquire_rt(impl->thread_utils, impl->clock_thread, 70)) < 0; i++) usleep(10000);
	if (rt < 0) fprintf(stderr, "q3s-microphones: no real-time priority for the clock thread: %s\n", strerror(-rt));
	fprintf(stderr, "q3s-microphones: source q3s_microphones ready (48 kHz, S16LE, stereo, quantum %d)\n", QUANTUM);
	pw_main_loop_run(impl->main);
	atomic_store(&impl->quit, 1);
	if (write(impl->wake_fd, &(uint64_t){ 1 }, sizeof(uint64_t)) < 0) { }
	if (atomic_load(&impl->streaming) && write(impl->control_fd, &off, 1) != 1) { }
	spa_thread_utils_join(impl->thread_utils, impl->clock_thread, NULL);
	pw_stream_destroy(impl->stream);
	pw_core_disconnect(impl->core);
	pw_context_destroy(impl->context);
	pw_main_loop_destroy(impl->main);
	pw_deinit();
	return 0;
}
