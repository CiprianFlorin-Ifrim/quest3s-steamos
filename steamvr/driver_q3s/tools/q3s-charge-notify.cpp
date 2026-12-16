// q3s-charge-notify: a SteamVR notification when a charger is plugged in and when its charging tier changes (task 50.2.3,
// docs/design/prd-50-battery-led.md; decided with the user on 2026-12-15).
//
// q3s-charger writes the tier to /run/deckardcharger/charge_speed ("none", "slow", "normal", "fast"; a new tier only
// after it held for 4 s). This program waits for changes of that file (inotify) and shows one transient notification
// titled "Quest 3S": "Slow charger" (under 18 W), "Charging" (18 to 40 W) or "Fast charging" (40 W and more), when the
// tier becomes one of them from "none" or from another tier. Unplugging shows nothing, and neither does the tier found
// at start, so a boot with a charger in gives no notification. Steam's own notifications are not changed: their list is
// not open to other programs; this uses the public IVRNotifications interface, as q3s-notify does.
//
// Run as the session user while SteamVR runs (q3s-charge-notify.service). OpenVR's client library is SteamVR's own,
// opened at run time. Between changes it only waits in poll.
#include "openvr.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#ifndef CHARGER_DIR   // overridable at build time for a test against a scratch folder
#define CHARGER_DIR "/run/deckardcharger"
#endif

namespace {

constexpr int kShowSeconds = 4;
volatile sig_atomic_t g_stop = 0;

// The tier: 0 none (or unknown), 1 slow, 2 normal, 3 fast.
int ReadTier()
{
	char buf[16] = "";
	const int fd = open(CHARGER_DIR "/charge_speed", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	const ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	return !strncmp(buf, "slow", 4) ? 1 : !strncmp(buf, "normal", 6) ? 2 : !strncmp(buf, "fast", 4) ? 3 : 0;
}

double Now()
{
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

}   // namespace

int main()
{
	signal(SIGTERM, [](int) { g_stop = 1; });
	signal(SIGINT, [](int) { g_stop = 1; });
	void *lib = dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so", RTLD_NOW);
	if (!lib) {
		fprintf(stderr, "q3s-charge-notify: %s\n", dlerror());
		return 1;
	}
	using InitFn = uint32_t (*)(vr::EVRInitError *, vr::EVRApplicationType, const char *);
	using GetFn = void *(*)(const char *, vr::EVRInitError *);
	using ShutFn = void (*)();
	using SymFn = const char *(*)(vr::EVRInitError);
	auto init = reinterpret_cast<InitFn>(dlsym(lib, "VR_InitInternal2"));
	auto get = reinterpret_cast<GetFn>(dlsym(lib, "VR_GetGenericInterface"));
	auto shut = reinterpret_cast<ShutFn>(dlsym(lib, "VR_ShutdownInternal"));
	auto sym = reinterpret_cast<SymFn>(dlsym(lib, "VR_GetVRInitErrorAsSymbol"));
	if (!init || !get || !shut || !sym) {
		fprintf(stderr, "q3s-charge-notify: libopenvr_api.so lacks an entry point\n");
		return 1;
	}
	vr::EVRInitError e = vr::VRInitError_None;
	init(&e, vr::VRApplication_Overlay, nullptr);
	if (e != vr::VRInitError_None) {
		fprintf(stderr, "q3s-charge-notify: VR_Init: %s\n", sym(e));
		return 1;
	}
	auto *system = static_cast<vr::IVRSystem *>(get(vr::IVRSystem_Version, &e));
	auto *overlay = static_cast<vr::IVROverlay *>(get(vr::IVROverlay_Version, &e));
	auto *notes = overlay ? static_cast<vr::IVRNotifications *>(get(vr::IVRNotifications_Version, &e)) : nullptr;
	vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid;
	if (!system || !notes || overlay->CreateOverlay("quest3s.charging", "Quest 3S", &h) != vr::VROverlayError_None) {
		fprintf(stderr, "q3s-charge-notify: no notification interface or overlay\n");
		shut();
		return 1;
	}

	const int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	int watch = -1, tier = ReadTier();
	vr::VRNotificationId shown = 0;
	double remove_at = 0;
	fprintf(stderr, "q3s-charge-notify: waiting for charger changes (tier now %d)\n", tier);
	while (!g_stop) {
		if (in >= 0 && watch < 0)
			watch = inotify_add_watch(in, CHARGER_DIR, IN_MOVED_TO | IN_CLOSE_WRITE);
		const int now = ReadTier();
		if (now != tier) {
			static const char *const kText[] = { nullptr, "Slow charger", "Charging", "Fast charging" };
			if (now != 0) {
				if (shown)
					notes->RemoveNotification(shown);
				shown = 0;
				if (notes->CreateNotification(h, 0, vr::EVRNotificationType_Transient, kText[now], vr::EVRNotificationStyle_Application,
				                              nullptr, &shown) == vr::VRNotificationError_OK) {
					remove_at = Now() + kShowSeconds;
					fprintf(stderr, "q3s-charge-notify: %s\n", kText[now]);
				} else {
					shown = 0;
					fprintf(stderr, "q3s-charge-notify: notification refused\n");
				}
			}
			tier = now;
		}
		if (shown && Now() >= remove_at) {
			notes->RemoveNotification(shown);
			shown = 0;
		}
		vr::VREvent_t ev;
		while (system->PollNextEvent(&ev, sizeof(ev)))
			if (ev.eventType == vr::VREvent_Quit) {
				system->AcknowledgeQuit_Exiting();
				g_stop = 1;
			}
		// Waits for the charger's files; also wakes for SteamVR's quit event and to take a notification down.
		int timeout = watch < 0 ? 2000 : 1000;
		pollfd pf = { in, POLLIN, 0 };
		if (poll(&pf, in >= 0 ? 1 : 0, timeout) > 0) {
			char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			while (read(in, buf, sizeof(buf)) > 0) {
			}
		}
	}
	if (shown)
		notes->RemoveNotification(shown);
	overlay->DestroyOverlay(h);
	shut();
	return 0;
}
