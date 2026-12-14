// q3s-notify: show a SteamVR notification in the headset, titled "Quest 3S", for a few seconds.
// Usage: q3s-notify <text> [seconds, default 4]   (run as the session user while SteamVR runs)
//
// An overlay application (IVROverlay creates the notification's owner, whose name is the title) posting one transient
// notification (IVRNotifications). OpenVR's client library is SteamVR's own (/opt/steamvr/bin/linuxarm64), opened at
// run time; only the OpenVR header (BSD licence) is used at build time, for the interface types.
#include "openvr.h"
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: q3s-notify <text> [seconds]\n");
		return 2;
	}
	const int seconds = argc > 2 ? atoi(argv[2]) : 4;
	void *lib = dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so", RTLD_NOW);
	if (!lib) {
		fprintf(stderr, "q3s-notify: %s\n", dlerror());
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
		fprintf(stderr, "q3s-notify: libopenvr_api.so lacks an entry point\n");
		return 1;
	}
	vr::EVRInitError e = vr::VRInitError_None;
	init(&e, vr::VRApplication_Overlay, nullptr);
	if (e != vr::VRInitError_None) {
		fprintf(stderr, "q3s-notify: VR_Init: %s\n", sym(e));
		return 1;
	}
	auto *overlay = static_cast<vr::IVROverlay *>(get(vr::IVROverlay_Version, &e));
	auto *notes = overlay ? static_cast<vr::IVRNotifications *>(get(vr::IVRNotifications_Version, &e)) : nullptr;
	int rc = 1;
	vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid;
	if (!notes) {
		fprintf(stderr, "q3s-notify: no overlay or notification interface: %s\n", sym(e));
	} else if (overlay->CreateOverlay("quest3s.notify", "Quest 3S", &h) != vr::VROverlayError_None) {
		fprintf(stderr, "q3s-notify: cannot create the overlay\n");
	} else {
		vr::VRNotificationId id = 0;
		const vr::EVRNotificationError ne = notes->CreateNotification(h, 0, vr::EVRNotificationType_Transient, argv[1],
		                                                              vr::EVRNotificationStyle_Application, nullptr, &id);
		if (ne != vr::VRNotificationError_OK) {
			fprintf(stderr, "q3s-notify: notification refused (%d)\n", (int)ne);
		} else {
			sleep(seconds > 0 && seconds < 30 ? seconds : 4);   // the notification lives as long as its overlay
			notes->RemoveNotification(id);
			rc = 0;
		}
		overlay->DestroyOverlay(h);
	}
	shut();
	return rc;
}
