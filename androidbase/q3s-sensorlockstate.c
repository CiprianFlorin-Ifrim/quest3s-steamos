// q3s-sensorlockstate: tells SteamOS the state of Meta's sensor lock (task 16.4, docs/design/prd-16-audio.md).
//
// Meta's sensor lock app in TrustZone keeps the cameras and the microphones off while the lock is engaged. Horizon
// starts every boot engaged; a press of the power button reaches the app through its own secure pin and disengages
// it, and Horizon's lock screen asks for that press ("Press the power button to enable cameras and microphones").
// SteamOS needs the state for the same prompt and to keep that press from also acting as a power key press.
//
// The state comes from Meta's sensor lock service only through its dump (the standard binder dump transaction, the
// one "dumpsys vendor.oculus.hardware.sensorlock.ISensorLock/default" uses), which prints "Current state: ENGAGED",
// "DISENGAGED" or "DISABLED" and changes nothing. No ISensorLock method is called: engage, disengage, enable and
// disable are not direct RPMB state setters: engage/disengage make the service recheck secure inputs, while
// enable/disable persist a SensorLockData record through /misc. Only the TA changes its runtime state in RPMB.
// /dev/sensorlock is not read either: Meta's driver has one wait flag for all readers, so a second reader could make
// Meta's service miss a change.
//
// The state is written to /mnt/q3s-sensorlock/state (SteamOS's /run/q3s-sensorlock/state) as one word, "engaged",
// "disengaged", "disabled" or "unknown" (no service, or a dump without a state), replaced atomically on each change.
// It asks every 250 ms while the state is not disengaged (the prompt and the power key wait on it) and every second
// otherwise; each dump is one binder call and one read-only command to the app.
//
// Once the lock is disengaged or disabled, it sets the property q3s.sensorlock.open to 1: q3s-standins then lets Meta's
// VR power state go from unmounted to mounted (on the way to RUNNING while engaged, Meta's sensors HAL aborts), and
// q3s-cambridge starts (q3s-tracking.conf). It sets it too
// when Meta's module did not load (q3s.module.sensorlock failed or timeout): without the app nothing switches the
// sensors off, as before the TrustZone port. The property is never cleared.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system.
// Usage: q3s-sensorlockstate
#define _GNU_SOURCE   // pipe2
#include <android/binder_ibinder.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#define SERVICE "vendor.oculus.hardware.sensorlock.ISensorLock/default"
#define STATE_DIR "/mnt/q3s-sensorlock"
#define STATE_FILE STATE_DIR "/state"

// A platform part of libbinder_ndk that the NDK headers do not declare.
static AIBinder *(*sm_check)(const char *);

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// One dump of the service; returns the state word, or NULL when the dump failed or had no state.
static const char *dump_state(AIBinder *svc)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) return NULL;
	const binder_status_t r = AIBinder_dump(svc, p[1], NULL, 0);
	close(p[1]);
	char buf[512];
	size_t n = 0;
	ssize_t got;
	while (n < sizeof(buf) - 1 && (got = read(p[0], buf + n, sizeof(buf) - 1 - n)) > 0) n += (size_t)got;
	close(p[0]);
	buf[n] = 0;
	if (r != STATUS_OK) return NULL;
	const char *s = strstr(buf, "Current state: ");
	if (!s) return NULL;
	s += strlen("Current state: ");
	if (!strncmp(s, "DISENGAGED", 10)) return "disengaged";
	if (!strncmp(s, "ENGAGED", 7)) return "engaged";
	if (!strncmp(s, "DISABLED", 8)) return "disabled";
	return NULL;
}

static void publish(const char *state)
{
	char tmp[] = STATE_DIR "/.state.XXXXXX";
	const int fd = mkstemp(tmp);
	if (fd < 0) { fprintf(stderr, "q3s-sensorlockstate: %s: %s\n", tmp, strerror(errno)); return; }
	const size_t len = strlen(state);
	const int ok = write(fd, state, len) == (ssize_t)len && write(fd, "\n", 1) == 1 && fchmod(fd, 0644) == 0;
	close(fd);
	if (!ok || rename(tmp, STATE_FILE) < 0) { fprintf(stderr, "q3s-sensorlockstate: %s: %s\n", STATE_FILE, strerror(errno)); unlink(tmp); }
}

int main(void)
{
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	if (!h) { fprintf(stderr, "q3s-sensorlockstate: %s\n", dlerror()); return 1; }
	sm_check = (AIBinder *(*)(const char *))dlsym(h, "AServiceManager_checkService");
	if (!sm_check) { fprintf(stderr, "q3s-sensorlockstate: libbinder_ndk lacks AServiceManager_checkService\n"); return 1; }

	const char *last = NULL;
	AIBinder *svc = NULL;
	int open_set = 0;
	for (;;) {
		if (!svc) svc = sm_check(SERVICE);
		const char *state = svc ? dump_state(svc) : NULL;
		if (svc && !state && !AIBinder_isAlive(svc)) { AIBinder_decStrong(svc); svc = NULL; }
		if (!state) state = "unknown";
		if (state != last) {
			publish(state);
			fprintf(stderr, "q3s-sensorlockstate: sensor lock %s\n", state);
			last = state;
		}
		if (!open_set) {
			char mod[PROP_VALUE_MAX] = "";
			__system_property_get("q3s.module.sensorlock", mod);
			const int no_app = !strcmp(mod, "failed") || !strcmp(mod, "timeout");
			if (!strcmp(state, "disengaged") || !strcmp(state, "disabled") || no_app) {
				if (__system_property_set("q3s.sensorlock.open", "1") == 0) {
					fprintf(stderr, "q3s-sensorlockstate: camera services may start (%s)\n", no_app ? "no sensor lock app" : state);
					open_set = 1;
				}
			}
		}
		sleep_ms(strcmp(state, "disengaged") ? 250 : 1000);
	}
}
