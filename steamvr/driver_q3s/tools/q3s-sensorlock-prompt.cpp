// q3s-sensorlock-prompt: Horizon's sensor lock prompt in SteamVR on the Quest 3S (task 16.4.4,
// docs/design/prd-16-audio.md).
//
// While Meta's sensor lock is engaged the cameras and microphones are off in TrustZone until the user presses the power
// button, and SteamVR has no head tracking. Horizon then shows, on black, a small grey power symbol in a blue ring and
// below it "Press the power button to enable cameras and microphones" (VrLockscreen's SensorLockActivity, its only
// English text). This program shows the same, drawn here (no image of Meta's is used), in front of a black backdrop,
// while /run/q3s-sensorlock/state (written by the Android base's q3s-sensorlockstate) reads "engaged", and hides both
// as soon as it does not. SteamVR's compositor draws overlays only while the headset has a valid pose (with none it
// draws its untracked background only), so driver_q3s reports a fixed pose while the lock is engaged; and an overlay
// fixed to the headset (SetOverlayTransformTrackedDeviceRelative) was not drawn, so both are placed in standing space
// in front of the headset's pose, which the fixed pose keeps still. SteamVR opens its dashboard at that pose; the
// overlays are nearer than it (0.8 and 0.9 m), so they are drawn over it, and the user sees only the prompt.
//
// After the lock opens and head tracking starts, driver_q3s asks for a recenter by renaming a file into the runtime folder (q3s-recenter); this program then resets SteamVR's zero pose itself (IVRChaperone::ResetZeroPose), which recenters at once: the driver's own way, a held recenter input that SteamVR's quickrecenter long press needs, showed SteamVR's hold indicator for a second.
//
// Run as the session user while SteamVR runs (q3s-sensorlock-prompt.service). OpenVR's client library is SteamVR's own,
// opened at run time; cairo draws the panel into a PNG in the user's runtime folder.
#include <cairo/cairo.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <cmath>

#include <openvr.h>

namespace {

constexpr const char *kStateDir = "/run/q3s-sensorlock";
constexpr const char *kStateFile = "/run/q3s-sensorlock/state";
constexpr int kWidth = 1024, kHeight = 512;        // the overlay's pixels
constexpr float kWidthMetres = 0.4f;              // at kDistance: about 28 degrees wide, the text about 15
constexpr float kDistance = 0.8f;                 // metres in front of the eyes: nearer than the dashboard
constexpr float kBackdropDistance = 0.9f, kBackdropWidth = 6.0f;   // black, behind the panel, over the view
constexpr const char *kLine1 = "Press the power button to enable";
constexpr const char *kLine2 = "cameras and microphones";

volatile sig_atomic_t g_stop = 0;

void Log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("q3s-sensorlock-prompt: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

bool Engaged()
{
	char buf[32] = "";
	const int fd = open(kStateFile, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	const ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	return n >= 7 && !strncmp(buf, "engaged", 7);
}

void CenteredText(cairo_t *cr, const char *text, double y)
{
	cairo_text_extents_t e;
	cairo_text_extents(cr, text, &e);
	cairo_move_to(cr, kWidth / 2.0 - (e.width / 2 + e.x_bearing), y);
	cairo_show_text(cr, text);
}

// The panel as a PNG file for SetOverlayFromFile (SetOverlayRaw has an upper bound on the data it takes, and a
// 1024 x 512 panel was over it: nothing was drawn). Returns false when it cannot be written.
bool DrawPanel(const char *path)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, kWidth, kHeight);
	cairo_t *cr = cairo_create(s);
	// Horizon's black, as a rounded panel over SteamVR's untracked scene.
	const double r = 48, m = 8;
	cairo_new_sub_path(cr);
	cairo_arc(cr, kWidth - m - r, m + r, r, -M_PI / 2, 0);
	cairo_arc(cr, kWidth - m - r, kHeight - m - r, r, 0, M_PI / 2);
	cairo_arc(cr, m + r, kHeight - m - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, m + r, m + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.94);
	cairo_fill(cr);
	// The power symbol in a blue ring.
	const double cx = kWidth / 2.0, cy = 190, ring = 56;
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, 7);
	cairo_set_source_rgb(cr, 0.10, 0.30, 0.78);
	cairo_arc(cr, cx, cy, ring, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_set_line_width(cr, 6);
	cairo_set_source_rgb(cr, 0.58, 0.58, 0.60);
	cairo_new_sub_path(cr);
	cairo_arc(cr, cx, cy + 3, 27, -M_PI / 2 + 0.75, 3 * M_PI / 2 - 0.75);
	cairo_stroke(cr);
	cairo_move_to(cr, cx, cy - 34);
	cairo_line_to(cr, cx, cy - 4);
	cairo_stroke(cr);
	// The text, in two lines as on Horizon.
	cairo_select_font_face(cr, "Noto Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 44);
	cairo_set_source_rgb(cr, 0.72, 0.72, 0.74);
	CenteredText(cr, kLine1, 330);
	CenteredText(cr, kLine2, 388);
	cairo_destroy(cr);
	cairo_surface_flush(s);

	const cairo_status_t st = cairo_surface_write_to_png(s, path);
	cairo_surface_destroy(s);
	if (st != CAIRO_STATUS_SUCCESS) {
		Log("%s: %s\n", path, cairo_status_to_string(st));
		return false;
	}
	return true;
}

// A transform kDistance in front of the pose (3 x 4, row major), as pose * translate(0, 0, -distance).
vr::HmdMatrix34_t InFront(const vr::HmdMatrix34_t &pose, float distance)
{
	vr::HmdMatrix34_t m = pose;
	for (int r = 0; r < 3; r++)
		m.m[r][3] = pose.m[r][3] - pose.m[r][2] * distance;
	return m;
}

// A small black PNG for the backdrop.
bool DrawBackdrop(const char *path)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
	cairo_t *cr = cairo_create(s);
	cairo_set_source_rgb(cr, 0, 0, 0);
	cairo_paint(cr);
	cairo_destroy(cr);
	const cairo_status_t st = cairo_surface_write_to_png(s, path);
	cairo_surface_destroy(s);
	return st == CAIRO_STATUS_SUCCESS;
}

struct OpenVR {
	void *lib = nullptr;
	uint32_t (*init)(vr::EVRInitError *, vr::EVRApplicationType, const char *) = nullptr;
	void *(*get)(const char *, vr::EVRInitError *) = nullptr;
	void (*shut)() = nullptr;
	const char *(*sym)(vr::EVRInitError) = nullptr;
	vr::IVRSystem *system = nullptr;
	vr::IVROverlay *overlay = nullptr;
	vr::IVRChaperone *chaperone = nullptr;

	bool Open()
	{
		lib = dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so", RTLD_NOW);
		if (!lib) {
			Log("%s\n", dlerror());
			return false;
		}
		init = reinterpret_cast<decltype(init)>(dlsym(lib, "VR_InitInternal2"));
		get = reinterpret_cast<decltype(get)>(dlsym(lib, "VR_GetGenericInterface"));
		shut = reinterpret_cast<decltype(shut)>(dlsym(lib, "VR_ShutdownInternal"));
		sym = reinterpret_cast<decltype(sym)>(dlsym(lib, "VR_GetVRInitErrorAsSymbol"));
		if (!init || !get || !shut || !sym) {
			Log("libopenvr_api.so lacks an entry point\n");
			return false;
		}
		vr::EVRInitError e = vr::VRInitError_None;
		init(&e, vr::VRApplication_Overlay, nullptr);
		if (e != vr::VRInitError_None) {
			Log("VR_Init: %s\n", sym(e));
			return false;
		}
		system = static_cast<vr::IVRSystem *>(get(vr::IVRSystem_Version, &e));
		overlay = static_cast<vr::IVROverlay *>(get(vr::IVROverlay_Version, &e));
		chaperone = static_cast<vr::IVRChaperone *>(get(vr::IVRChaperone_Version, &e));
		if (!system || !overlay) {
			Log("no system or overlay interface: %s\n", sym(e));
			return false;
		}
		return true;
	}
};

}   // namespace

int main()
{
	signal(SIGTERM, [](int) { g_stop = 1; });
	signal(SIGINT, [](int) { g_stop = 1; });
	OpenVR vr;
	if (!vr.Open())
		return 1;
	vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid, back = vr::k_ulOverlayHandleInvalid;
	if (vr.overlay->CreateOverlay("q3s.sensorlock.prompt", "Cameras and microphones", &h) != vr::VROverlayError_None ||
	    vr.overlay->CreateOverlay("q3s.sensorlock.backdrop", "Cameras and microphones (backdrop)", &back) != vr::VROverlayError_None) {
		Log("CreateOverlay failed\n");
		return 1;
	}
	// The PNGs go into the session user's runtime folder (XDG_RUNTIME_DIR, RAM), written once at start.
	const char *rt = getenv("XDG_RUNTIME_DIR");
	char png[256], png_back[256];
	snprintf(png, sizeof(png), "%s/q3s-sensorlock-prompt.png", rt && rt[0] ? rt : "/tmp");
	snprintf(png_back, sizeof(png_back), "%s/q3s-sensorlock-backdrop.png", rt && rt[0] ? rt : "/tmp");
	if (!DrawPanel(png) || !DrawBackdrop(png_back))
		return 1;
	vr::EVROverlayError fe = vr.overlay->SetOverlayFromFile(h, png);
	if (fe == vr::VROverlayError_None)
		fe = vr.overlay->SetOverlayFromFile(back, png_back);
	if (fe != vr::VROverlayError_None)
		Log("SetOverlayFromFile: %s\n", vr.overlay->GetOverlayErrorNameFromEnum(fe));
	vr.overlay->SetOverlayWidthInMeters(h, kWidthMetres);
	vr.overlay->SetOverlayWidthInMeters(back, kBackdropWidth);
	// The same sort order: SteamVR then draws them back to front by distance, the panel over the backdrop.
	vr.overlay->SetOverlaySortOrder(back, 100);
	vr.overlay->SetOverlaySortOrder(h, 100);

	const int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	int watch = -1, watch_rt = -1;
	char recenter[256];
	snprintf(recenter, sizeof(recenter), "%s/q3s-recenter", rt && rt[0] ? rt : "/tmp");
	bool shown = false;
	while (!g_stop) {
		if (watch < 0 && in >= 0)
			watch = inotify_add_watch(in, kStateDir, IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE_SELF);
		if (watch_rt < 0 && in >= 0 && rt && rt[0])
			watch_rt = inotify_add_watch(in, rt, IN_MOVED_TO);
		if (access(recenter, F_OK) == 0 && unlink(recenter) == 0) {   // driver_q3s asks for the recenter after the lock
			if (vr.chaperone) {
				vr.chaperone->ResetZeroPose(vr::TrackingUniverseStanding);
				Log("recenter: zero pose reset\n");
			} else {
				Log("recenter: no chaperone interface\n");
			}
		}
		const bool want = Engaged();
		if (want) {   // in front of the headset's pose, which stays still while the lock is engaged
			vr::TrackedDevicePose_t pose;
			vr.system->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &pose, 1);
			if (pose.bPoseIsValid) {
				const vr::HmdMatrix34_t mp = InFront(pose.mDeviceToAbsoluteTracking, kDistance);
				const vr::HmdMatrix34_t mb = InFront(pose.mDeviceToAbsoluteTracking, kBackdropDistance);
				vr.overlay->SetOverlayTransformAbsolute(h, vr::TrackingUniverseStanding, &mp);
				vr.overlay->SetOverlayTransformAbsolute(back, vr::TrackingUniverseStanding, &mb);
			}
		}
		if (want != shown) {
			if (want) {
				vr.overlay->ShowOverlay(back);
				vr.overlay->ShowOverlay(h);
			} else {
				vr.overlay->HideOverlay(h);
				vr.overlay->HideOverlay(back);
			}
			shown = want;
			Log("sensor lock %s: prompt %s\n", want ? "engaged" : "not engaged", want ? "shown" : "hidden");
		}
		vr::VREvent_t ev;
		while (vr.system->PollNextEvent(&ev, sizeof(ev)))
			if (ev.eventType == vr::VREvent_Quit) {
				vr.system->AcknowledgeQuit_Exiting();
				g_stop = 1;
			}
		while (vr.overlay->PollNextOverlayEvent(h, &ev, sizeof(ev)))
			if (ev.eventType == vr::VREvent_ImageFailed)
				Log("SteamVR could not load the prompt image\n");
		pollfd pf = { in, POLLIN, 0 };
		if (poll(&pf, in >= 0 ? 1 : 0, 500) > 0) {   // 500 ms also bounds the wait for SteamVR's quit event and the placement
			char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			ssize_t n;
			while ((n = read(in, buf, sizeof(buf))) > 0)
				for (char *q = buf; q < buf + n; q += sizeof(struct inotify_event) + ((struct inotify_event *)q)->len)
					if (((struct inotify_event *)q)->mask & (IN_DELETE_SELF | IN_IGNORED))
						watch = -1;
		}
	}
	vr.overlay->DestroyOverlay(h);
	vr.overlay->DestroyOverlay(back);
	vr.shut();
	return 0;
}
