// q3s-speakers: the Quest 3S speakers as a PipeWire sink that drives the graph on the speakers' own clock (task 16.5,
// docs/design/prd-16-audio.md), as a sound card's ALSA sink does on the Steam Frame.
//
// The speakers belong to Meta's audio HAL in the Android base; q3s-audiobridge there hands the HAL one block of 4 ms
// at a time and, after each block, writes one byte into /run/q3s-audio/speaker-clock. This program is a PipeWire
// stream with media.class Audio/Sink and the DRIVER flag: it starts a graph cycle (pw_stream_trigger_process) when
// those ticks show room in /run/q3s-audio/speaker, and writes each cycle's sound there. PipeWire so produces exactly
// what the speakers play, at their pace: no clock drift, no resampling, no overflow, and about two quanta queued.
//
//   format:  48 kHz, S32LE, stereo (Meta's bus port); PipeWire's adapter converts and applies the sink's volume.
//   volume:  Meta's media curve for the speaker (vendor/etc/default_volume_tables.xml, META_MEDIA_SPEAKER_VOLUME_CURVE:
//            -45 dB at the lowest step up to 0 dB, linear in dB) on the percentage that Steam, SteamVR and the panel
//            show (PipeWire's cubic channelVolumes). PipeWire's audioconvert applies the cubic gain c as usual and
//            this program scales each quantum by meta(c) / c in the same pass that copies it into the pipe, so the
//            user's volume stays as PipeWire keeps it (writing softVolumes through the stream reset channelVolumes).
//   quantum: forced to 480 frames (10 ms), as the Frame forces on its speaker node; two quanta queued, about 20 ms.
//   idle:    after 3 s of digital silence nothing is written, so the bridge puts the HAL in standby 3 s later; the
//            graph keeps running on a 10 ms timer while the sink is active, and the first sound ends the idle state.
//            Without ticks for 2 s (bridge gone) the graph runs on the timer and sound that does not fit is dropped.
// Usage: q3s-speakers   (a user service: q3s-speakers.service)
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pipewire/pipewire.h>
#include <spa/support/thread.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/iter.h>

#define DATA_PIPE "/run/q3s-audio/speaker"
#define CLOCK_PIPE "/run/q3s-audio/speaker-clock"
#define RATE 48000
#define CHANNELS 2
#define FRAME (CHANNELS * 4)
#define QUANTUM 480
#define PERIOD_NS (1000000000ULL * QUANTUM / RATE)
#define TARGET (2 * QUANTUM * FRAME)            // bytes queued for the bridge
#define PIPE_LIMIT (48 * 1024)                  // never more than this in the pipe (it holds 64 KiB)
#define SILENT_NS (3000000000ULL)
#define BRIDGE_GONE_NS (2000000000ULL)
#define PENDING_NS (100000000ULL)

struct impl {
	struct pw_main_loop *main;
	struct pw_context *context;
	struct pw_core *core;
	struct pw_stream *stream;
	struct spa_hook stream_listener;
	struct spa_thread_utils *thread_utils;   // the context's: real-time through module-rt (rtkit)
	struct spa_thread *clock_thread;
	int data_fd, clock_fd, wake_fd;   // wake_fd: the clock thread sleeps on it while the sink is suspended
	atomic_int quit, streaming, pending, writing;
	atomic_uint quantum_bytes;
	_Atomic uint64_t pending_since, writing_since, last_sound;
	atomic_uint dropped;
	_Atomic float correction;   // meta(c) / c for the volume c that audioconvert applies, 1 at 100 %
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

// The graph's process for this sink, in PipeWire's real-time data thread: one quantum of the speakers' sound.
static void on_process(void *data)
{
	struct impl *impl = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(impl->stream);
	atomic_store(&impl->pending, 0);
	if (!b) return;
	struct spa_data *d = &b->buffer->datas[0];
	uint32_t off = SPA_MIN(d->chunk->offset, d->maxsize), size = SPA_MIN(d->chunk->size, d->maxsize - off);
	const uint8_t *p = (const uint8_t *)d->data + off;
	if (d->data && size) {
		atomic_store(&impl->quantum_bytes, size);
		int sound = 0;
		for (uint32_t i = 0; i + 4 <= size && !sound; i += 4) sound = *(const uint32_t *)(p + i) != 0;
		uint64_t now = now_ns();
		if (sound) atomic_store(&impl->last_sound, now);
		if (sound && !atomic_load(&impl->writing)) {
			atomic_store(&impl->writing_since, now);
			atomic_store(&impl->writing, 1);
		}
		if (atomic_load(&impl->writing) && now - atomic_load(&impl->last_sound) > SILENT_NS) atomic_store(&impl->writing, 0);
		if (atomic_load(&impl->writing)) {
			const float k = atomic_load(&impl->correction);
			if (k != 1.0f) {   // Meta's curve: scale the samples in place (the buffer is ours until it is queued)
				int32_t *q = (int32_t *)(void *)((uint8_t *)d->data + off);
				for (uint32_t i = 0; i < size / 4; i++) {
					const float x = (float)q[i] * k;
					q[i] = x >= 2147483520.0f ? INT32_MAX : x <= -2147483648.0f ? INT32_MIN : (int32_t)x;
				}
			}
			if (pipe_fill(impl->data_fd) + (int)size <= PIPE_LIMIT && write(impl->data_fd, p, size) == (ssize_t)size) { }
			else atomic_fetch_add(&impl->dropped, 1);
		}
	}
	pw_stream_queue_buffer(impl->stream, b);
}

static void trigger(struct impl *impl, uint64_t now)
{
	if (atomic_load(&impl->pending) && now - atomic_load(&impl->pending_since) < PENDING_NS) return;
	atomic_store(&impl->pending_since, now);
	atomic_store(&impl->pending, 1);
	pw_stream_trigger_process(impl->stream);
}

// The clock: while sound flows, the bridge's ticks start the cycles (room for one more quantum within TARGET);
// otherwise a 10 ms timer does.
static void *clock_main(void *data)
{
	struct impl *impl = data;
	uint64_t last_tick = 0, next = now_ns() + PERIOD_NS;
	unsigned reported = 0;
	uint64_t report_at = now_ns();
	while (!atomic_load(&impl->quit)) {
		uint64_t now = now_ns();
		int clocked = atomic_load(&impl->writing) &&
			(now - last_tick < BRIDGE_GONE_NS || now - atomic_load(&impl->writing_since) < BRIDGE_GONE_NS);
		// Suspended sink: no timer (it woke the thread 100 times a second for nothing); the state callback wakes it.
		int timeout = !atomic_load(&impl->streaming) ? -1 : clocked ? 50 : next > now ? (int)((next - now) / 1000000ULL) : 0;
		struct pollfd pfd[2] = { { .fd = impl->clock_fd, .events = POLLIN }, { .fd = impl->wake_fd, .events = POLLIN } };
		if (poll(pfd, 2, timeout) > 0) {
			if (pfd[0].revents & POLLIN) {
				uint8_t ticks[256];
				while (read(impl->clock_fd, ticks, sizeof(ticks)) > 0) { }
				last_tick = now_ns();
			}
			if (pfd[1].revents & POLLIN) {
				uint64_t n;
				if (read(impl->wake_fd, &n, sizeof(n)) < 0) { }
			}
		}
		now = now_ns();
		if (!atomic_load(&impl->streaming)) { next = now + PERIOD_NS; continue; }
		if (clocked) {
			unsigned q = atomic_load(&impl->quantum_bytes);
			if (pipe_fill(impl->data_fd) + (int)(q ? q : QUANTUM * FRAME) <= TARGET) trigger(impl, now);
			next = now + PERIOD_NS;
		} else if (now >= next) {
			next += PERIOD_NS;
			if (next < now) next = now + PERIOD_NS;
			trigger(impl, now);
		}
		if (now - report_at >= 10000000000ULL) {
			unsigned dropped = atomic_load(&impl->dropped);
			if (dropped != reported) fprintf(stderr, "q3s-speakers: %u quanta dropped (the bridge does not read)\n", dropped - reported);
			reported = dropped;
			report_at = now;
		}
	}
	return NULL;
}

// Meta's media volume curve for the speaker, linear in dB as Android interpolates it: the cubic percentage p (what the
// user sees) gives -45 dB + 45 dB * p; 0 stays mute and above 100 % PipeWire's own gain is kept.
static float meta_gain(float channel_volume)
{
	if (channel_volume <= 0.0f)
		return 0.0f;
	const float p = cbrtf(channel_volume);
	if (p >= 1.0f)
		return channel_volume;
	return powf(10.0f, (-45.0f + 45.0f * p) / 20.0f);
}

// A Props change on the sink (Steam, SteamVR or the panel through PipeWire): the correction for the new volume. The
// channels share one volume here (stereo speakers), so the first channel's value is used.
static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	struct impl *impl = data;
	if (id != SPA_PARAM_Props || !param || !spa_pod_is_object(param))
		return;
	const struct spa_pod_prop *prop;
	SPA_POD_OBJECT_FOREACH((const struct spa_pod_object *)param, prop) {
		float v[SPA_AUDIO_MAX_CHANNELS];
		if (prop->key == SPA_PROP_channelVolumes && spa_pod_copy_array(&prop->value, SPA_TYPE_Float, v, SPA_AUDIO_MAX_CHANNELS) > 0) {
			const float k = v[0] > 0.0f ? meta_gain(v[0]) / v[0] : 1.0f;
			if (k != atomic_load(&impl->correction))
				fprintf(stderr, "q3s-speakers: volume %.0f %%: %.1f dB (PipeWire's curve %.1f dB)\n", cbrtf(v[0]) * 100.0f,
					v[0] > 0.0f ? 20.0f * log10f(meta_gain(v[0])) : -INFINITY, v[0] > 0.0f ? 20.0f * log10f(v[0]) : -INFINITY);
			atomic_store(&impl->correction, k);
		}
	}
}

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
	struct impl *impl = data;
	(void)old;
	atomic_store(&impl->streaming, state == PW_STREAM_STATE_STREAMING);
	if (state == PW_STREAM_STATE_STREAMING && write(impl->wake_fd, &(uint64_t){ 1 }, sizeof(uint64_t)) < 0) { }
	if (state != PW_STREAM_STATE_STREAMING) atomic_store(&impl->writing, 0);   // paused: the bridge plays out the queue
	if (state == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "q3s-speakers: stream error: %s\n", error ? error : "unknown");
		pw_main_loop_quit(impl->main);
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state_changed,
	.param_changed = on_param_changed,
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
	atomic_store(&impl->correction, 1.0f);
	pw_init(&argc, &argv);
	impl->data_fd = open_pipe(DATA_PIPE);
	impl->clock_fd = open_pipe(CLOCK_PIPE);
	impl->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (impl->wake_fd < 0) { perror("q3s-speakers: eventfd"); return 1; }
	if (impl->data_fd < 0 || impl->clock_fd < 0) { perror("q3s-speakers: " DATA_PIPE); return 1; }
	impl->main = pw_main_loop_new(NULL);
	struct pw_loop *loop = pw_main_loop_get_loop(impl->main);
	pw_loop_add_signal(loop, SIGINT, on_signal, impl);
	pw_loop_add_signal(loop, SIGTERM, on_signal, impl);
	impl->context = pw_context_new(loop, NULL, 0);
	if (!impl->context) { perror("q3s-speakers: pw_context_new"); return 1; }
	impl->core = pw_context_connect(impl->context, NULL, 0);
	if (!impl->core) { perror("q3s-speakers: connect to PipeWire"); return 1; }
	impl->stream = pw_stream_new(impl->core, "q3s-speakers", pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CLASS, "Audio/Sink",
		PW_KEY_NODE_NAME, "q3s_speakers",
		PW_KEY_NODE_DESCRIPTION, "Quest 3S Speakers",
		PW_KEY_NODE_FORCE_QUANTUM, "480",
		PW_KEY_NODE_RATE, "1/48000",
		PW_KEY_PRIORITY_DRIVER, "1100",
		PW_KEY_PRIORITY_SESSION, "1100",
		NULL));
	if (!impl->stream) { perror("q3s-speakers: pw_stream_new"); return 1; }
	pw_stream_add_listener(impl->stream, &impl->stream_listener, &stream_events, impl);
	uint8_t buf[1024];
	struct spa_pod_builder bld = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_audio_info_raw info = { .format = SPA_AUDIO_FORMAT_S32_LE, .rate = RATE, .channels = CHANNELS,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR } };
	const struct spa_pod *params[1] = { spa_format_audio_raw_build(&bld, SPA_PARAM_EnumFormat, &info) };
	if (pw_stream_connect(impl->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) < 0) {
		fprintf(stderr, "q3s-speakers: pw_stream_connect failed\n");
		return 1;
	}
	impl->thread_utils = pw_context_get_object(impl->context, SPA_TYPE_INTERFACE_ThreadUtils);
	if (!impl->thread_utils) { fprintf(stderr, "q3s-speakers: no thread utils in the context\n"); return 1; }
	impl->clock_thread = spa_thread_utils_create(impl->thread_utils, NULL, clock_main, impl);
	if (!impl->clock_thread) { fprintf(stderr, "q3s-speakers: no clock thread\n"); return 1; }
	int rt = -1;
	for (int i = 0; i < 20 && (rt = spa_thread_utils_acquire_rt(impl->thread_utils, impl->clock_thread, 70)) < 0; i++) usleep(10000);
	if (rt < 0) fprintf(stderr, "q3s-speakers: no real-time priority for the clock thread: %s\n", strerror(-rt));
	fprintf(stderr, "q3s-speakers: sink q3s_speakers ready (48 kHz, S32LE, stereo, quantum %d)\n", QUANTUM);
	pw_main_loop_run(impl->main);
	atomic_store(&impl->quit, 1);
	if (write(impl->wake_fd, &(uint64_t){ 1 }, sizeof(uint64_t)) < 0) { }
	spa_thread_utils_join(impl->thread_utils, impl->clock_thread, NULL);
	pw_stream_destroy(impl->stream);
	pw_core_disconnect(impl->core);
	pw_context_destroy(impl->context);
	pw_main_loop_destroy(impl->main);
	pw_deinit();
	return 0;
}
