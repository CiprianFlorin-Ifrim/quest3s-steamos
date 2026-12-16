// q3s-led: the Quest 3S's status LED from the charger state, as the Steam Frame's ledcontrol does from Valve's charger
// files (task 50.2.2, docs/design/prd-50-battery-led.md; the states decided with the user on 2026-12-15).
//
// Inputs: q3s-charger's files in /run/deckardcharger (charge_speed "none", "slow", "normal", "fast"; battery_status;
// battery_percent) and q3s-power's /run/q3s-power/worn ("1" while SteamVR's driver reports the headset worn). As Meta's
// sensors HAL keeps the LED off while the headset is in use, it is off while worn; while not worn:
//   charger, battery Full                   green, static
//   charger, Not charging                   red double flash (on, off, on, long pause): heat pause or a weak supply
//   charger, charging                       breathing: yellow slow, green normal, cyan fast (by charge_speed)
//   no charger, under 20 % (until 22 %)     red, static
//   otherwise                               off
// The LED is three class devices, red, green and blue, of Qualcomm's tri-LED driver. Breathing is the LED hardware's
// own pattern (the "breath" attribute: the LPG ramps 0 to 100 % and back in 2 s), so it costs no wakeups; the double
// flash is not a hardware pattern and is timed here (four changes every 2 s). Static colours use a moderate brightness.
// The LED is written only when the state changes, and a new state must hold for SETTLE_S first: the inputs are several
// files written one after the other, so a mix of old and new values would show for a moment.
//
// Usage: q3s-led
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <time.h>
#include <unistd.h>

#ifndef CHARGER_DIR   // overridable at build time for a test against scratch folders
#define CHARGER_DIR "/run/deckardcharger"
#endif
#ifndef POWER_DIR
#define POWER_DIR "/run/q3s-power"
#endif
#define LED "/sys/class/leds/"
#define STATIC_BRIGHTNESS 64   // of 255: moderate, as decided
#define LOW_BELOW 20.0         // red static without a charger under this battery level
#define LOW_CLEAR 22.0         // and off again from this level
#define SETTLE_S 0.5           // a new state is shown once it has held this long

enum state { S_OFF, S_FULL, S_NOT_CHARGING, S_SLOW, S_NORMAL, S_FAST, S_LOW };
static const char *const kNames[] = { "off", "full (green)", "not charging (red double flash)", "slow charging (yellow breathing)",
	"normal charging (green breathing)", "fast charging (cyan breathing)", "low battery (red)" };
static const char *const kColours[] = { "red", "green", "blue" };

static int read_text(const char *path, char *buf, size_t size)
{
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	const ssize_t n = read(fd, buf, size - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static void led_write(const char *colour, const char *attr, const char *value)
{
	char path[96];
	snprintf(path, sizeof(path), LED "%s/%s", colour, attr);
	const int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, value, strlen(value)) < 0) fprintf(stderr, "q3s-led: %s: %s\n", path, strerror(errno));
	if (fd >= 0) close(fd);
}

// One colour mix: each channel off, static at STATIC_BRIGHTNESS, or breathing (the hardware pattern).
enum mode { OFF, ON, BREATH };
static void led_set(enum mode r, enum mode g, enum mode b)
{
	const enum mode m[3] = { r, g, b };
	char v[8];
	snprintf(v, sizeof(v), "%d", STATIC_BRIGHTNESS);
	for (int i = 0; i < 3; i++) {   // first everything static or off, then the breathing channels together
		led_write(kColours[i], "trigger", "none");
		led_write(kColours[i], "breath", "0");
		led_write(kColours[i], "brightness", m[i] == ON ? v : "0");
	}
	for (int i = 0; i < 3; i++)
		if (m[i] == BREATH) led_write(kColours[i], "breath", "1");
}

static enum state decide(int *low_latched)
{
	char speed[16] = "", status[32] = "", percent[16] = "", worn[4] = "";
	read_text(CHARGER_DIR "/charge_speed", speed, sizeof(speed));
	read_text(CHARGER_DIR "/battery_status", status, sizeof(status));
	read_text(CHARGER_DIR "/battery_percent", percent, sizeof(percent));
	read_text(POWER_DIR "/worn", worn, sizeof(worn));
	const double level = percent[0] ? atof(percent) : 100.0;
	const int charger = speed[0] && strcmp(speed, "none");
	if (charger || level >= LOW_CLEAR) *low_latched = 0;
	else if (level < LOW_BELOW) *low_latched = 1;
	if (!strcmp(worn, "1")) return S_OFF;
	if (!charger) return *low_latched ? S_LOW : S_OFF;
	if (!strcmp(status, "Full")) return S_FULL;
	if (!strcmp(status, "Not charging")) return S_NOT_CHARGING;
	if (!strcmp(speed, "slow")) return S_SLOW;
	if (!strcmp(speed, "fast")) return S_FAST;
	return S_NORMAL;
}

static void show(enum state s)
{
	switch (s) {
	case S_FULL: led_set(OFF, ON, OFF); break;
	case S_SLOW: led_set(BREATH, BREATH, OFF); break;
	case S_NORMAL: led_set(OFF, BREATH, OFF); break;
	case S_FAST: led_set(OFF, BREATH, BREATH); break;
	case S_LOW: led_set(ON, OFF, OFF); break;
	default: led_set(OFF, OFF, OFF); break;   // S_OFF, and S_NOT_CHARGING starts dark (flash_step drives it)
	}
}

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(void)
{
	const int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	int wc = -1, wp = -1, low = 0, step = 0;
	enum state cur = (enum state)-1, pending = (enum state)-1;
	double next_flash = 0, pending_since = 0;
	static const int kFlashMs[4] = { 150, 150, 150, 1550 };   // on, off, on, pause
	for (;;) {
		// Renames only: both writers write a temporary file and rename it, and the closes of those files (and of q3s-power's other files) woke the loop for nothing.
		if (in >= 0 && wc < 0) wc = inotify_add_watch(in, CHARGER_DIR, IN_MOVED_TO);
		if (in >= 0 && wp < 0) wp = inotify_add_watch(in, POWER_DIR, IN_MOVED_TO);
		const enum state s = decide(&low);
		if (s != pending) {
			pending = s;
			pending_since = now_s();
		}
		const double wait = (int)cur < 0 ? 0 : pending_since + SETTLE_S - now_s();   // the first state at once
		if (s != cur && wait <= 0) {
			show(s);
			cur = s;
			step = 0;
			next_flash = now_s();
			printf("q3s-led: %s\n", kNames[s]);
			fflush(stdout);
		}
		int timeout = (wc < 0 || wp < 0) ? 2000 : -1;   // the folders not there yet: look again
		if (s != cur && wait > 0) timeout = (int)(wait * 1000) + 1;   // a new state settling
		if (cur == S_NOT_CHARGING) {
			const double t = now_s();
			if (t >= next_flash) {
				led_write("red", "brightness", step % 2 == 0 && step < 3 ? "255" : "0");
				next_flash = t + kFlashMs[step] / 1000.0;
				step = (step + 1) % 4;
			}
			timeout = (int)((next_flash - now_s()) * 1000) + 1;
			if (timeout < 1) timeout = 1;
		}
		struct pollfd pf = { in, POLLIN, 0 };
		if (poll(&pf, in >= 0 ? 1 : 0, timeout) > 0) {
			char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			while (read(in, buf, sizeof(buf)) > 0) {}
		}
	}
}
