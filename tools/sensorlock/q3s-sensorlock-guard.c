// q3s-sensorlock-guard: keeps the power button press that disengages Meta's sensor lock from also acting as a power
// key press in SteamOS (task 16.4, docs/design/prd-16-audio.md).
//
// Horizon starts every boot with the sensor lock engaged (cameras and microphones off in TrustZone) and asks for a
// press of the power button, which reaches Meta's sensor lock app through its own secure pin. On Horizon that press
// only disengages the lock. On SteamOS the same press also reaches Linux's power key device, where logind (power
// off) or steamos-powerbuttond (Steam's sleep and power menu) would act on it.
//
// The base's q3s-sensorlockstate writes the state to /run/q3s-sensorlock/state. While it reads "engaged", this
// service holds the power key device exclusively (EVIOCGRAB) and drops its events, so no other reader gets them; the
// secure pin is not affected. When the state leaves "engaged", it lets go once the key is up. For any other state,
// or when the state file is missing (the base is not running), the key is left alone. The device is the one Valve's
// rules tag STEAMOS_POWER_BUTTON (udev's database), the one steamos-powerbuttond uses.
//
// Usage: q3s-sensorlock-guard
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define STATE_DIR "/run/q3s-sensorlock"
#define STATE_FILE STATE_DIR "/state"

static int engaged(void)
{
	char buf[32] = "";
	const int fd = open(STATE_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	const ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	return n >= 7 && !strncmp(buf, "engaged", 7);
}

// The input device that udev tagged STEAMOS_POWER_BUTTON, opened, or -1.
static int open_power_key(void)
{
	DIR *d = opendir("/dev/input");
	if (!d) return -1;
	struct dirent *e;
	int fd = -1;
	while (fd < 0 && (e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5)) continue;
		char path[16 + sizeof(e->d_name)], db[64], line[256];
		struct stat st;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		if (stat(path, &st) < 0 || !S_ISCHR(st.st_mode)) continue;
		snprintf(db, sizeof(db), "/run/udev/data/c%u:%u", major(st.st_rdev), minor(st.st_rdev));
		FILE *f = fopen(db, "re");
		if (!f) continue;
		int tagged = 0;
		while (fgets(line, sizeof(line), f)) if (!strncmp(line, "E:STEAMOS_POWER_BUTTON=1", 24)) tagged = 1;
		fclose(f);
		if (tagged) fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	}
	closedir(d);
	return fd;
}

static int key_down(int fd)
{
	unsigned char keys[KEY_MAX / 8 + 1] = { 0 };
	if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0) return 0;
	return (keys[KEY_POWER / 8] >> (KEY_POWER % 8)) & 1;
}

int main(void)
{
	const int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (in < 0) { perror("q3s-sensorlock-guard: inotify"); return 1; }
	int watch = -1, key = -1, held = 0;

	for (;;) {
		if (watch < 0) watch = inotify_add_watch(in, STATE_DIR, IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE | IN_DELETE_SELF);
		const int want = engaged();
		if (want && !held) {
			if (key < 0) key = open_power_key();
			if (key >= 0 && ioctl(key, EVIOCGRAB, 1) == 0) {
				held = 1;
				fprintf(stderr, "q3s-sensorlock-guard: sensor lock engaged: power key held\n");
			} else if (key >= 0) {
				fprintf(stderr, "q3s-sensorlock-guard: EVIOCGRAB: %s\n", strerror(errno));
				close(key);
				key = -1;
			}
		} else if (!want && held && !key_down(key)) {
			ioctl(key, EVIOCGRAB, 0);
			close(key);
			key = -1;
			held = 0;
			fprintf(stderr, "q3s-sensorlock-guard: sensor lock not engaged: power key released\n");
		}

		struct pollfd p[2] = { { in, POLLIN, 0 }, { key, POLLIN, 0 } };
		// Without the folder (the base not started) or the device (not yet tagged), look again every second.
		const int timeout = (watch < 0 || (want && !held)) ? 1000 : -1;
		if (poll(p, key >= 0 ? 2 : 1, timeout) < 0 && errno != EINTR) { perror("q3s-sensorlock-guard: poll"); return 1; }
		if (p[0].revents & POLLIN) {
			char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			ssize_t n;
			while ((n = read(in, buf, sizeof(buf))) > 0)
				for (char *q = buf; q < buf + n; q += sizeof(struct inotify_event) + ((struct inotify_event *)q)->len)
					if (((struct inotify_event *)q)->mask & (IN_DELETE_SELF | IN_IGNORED)) watch = -1;
		}
		if (key >= 0 && (p[1].revents & POLLIN)) {   // drop the held key's events
			struct input_event ev[16];
			while (read(key, ev, sizeof(ev)) > 0) {}
		}
		if (key >= 0 && (p[1].revents & (POLLERR | POLLHUP))) { close(key); key = -1; held = 0; }
	}
}
