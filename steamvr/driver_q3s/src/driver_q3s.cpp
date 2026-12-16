// driver_q3s: SteamVR HMD driver for the Quest 3S.
//
// It describes the panel to SteamVR so that vrcompositor drives it in direct mode through Vulkan
// (VK_KHR_display on Mesa's display code, Turnip on KGSL): one 1920x3664 display, both eyes stacked,
// each eye's image rotated by 270 degrees on the panel, with Meta's own lens model for the Quest 3S (see Lens below,
// docs/design/prd-31-lens-model.md), and the time from vsync to photons from Meta's description of the panel's
// backlight flashes (see Display timing below).
//
// Head pose: Meta's tracker (trackingservice, in the Android base) writes the head state into a shared memory
// region; q3s-trackbridge hands its file descriptor over the abstract socket @q3s-trackbridge, and a pose thread
// here maps it read only and reports every new state as soon as it is written (Meta's 800 Hz IMU rate), with its
// velocities and accelerations and its age, so that SteamVR predicts from it (include/q3s_headregion.h). Before
// the first state there is no pose (not valid, tracking uninitialized), as for a headset whose tracking is still
// starting; when states stop, the last pose stays, marked out of range, until the bridge is back.
//
// vrcompositor 2.17.10 selects its direct-mode display by the size from GetWindowBounds (or a display named
// "Valve Corporation"), so the window bounds must be the panel's mode size.
//
// The OpenVR driver interface is C++ only.
#include <openvr_driver.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lens.h"
#include "q3s_headregion.h"

using namespace vr;

static_assert(Eye_Left == lens::kLeftEye && Eye_Right == lens::kRightEye, "lens.h eye index");

// SteamVR's internal chaperone interface for drivers, IVRChaperoneServerDriver_XXX (not in Valve's SDK; read from
// vrserver and the Frame's driver_cv, docs/design/prd-45-play-space.md). Only its first method is declared: switch
// to a universe, creating it when it is new, with the flag the Frame's driver passes at start. Declared outside the
// anonymous namespace: inside it, GCC sees that nothing overrides the method and compiles the call into a call to
// __cxa_pure_virtual, which aborted vrserver (task 45.4).
class IChaperoneServerDriver {
public:
	virtual void SwitchToUniverse(uint64_t universe, bool flag) = 0;
};

namespace {

constexpr float kRefreshHz = 90.0f;

// Display timing: the time from vsync to photons, from Meta's own description of the panel (prd-31, display
// timing). Meta's kernel gives the current mode's vertical timing and the backlight flash of each eye, in lines
// from the start of the vsync pulse:
//   vsync_timing      "<vsync pulse + back porch>,<active lines>,<front porch>@<Hz>"
//   backlight_timing  "<flash length>,<slice 0 (right eye) start>,<slice 1 (left eye) start>", a start past the frame
//                     end written modulo vtotal; Meta's runtime adds vtotal to slice 1 when it is below slice 0.
// Meta's runtime puts each eye's photons at the middle of its flash. The vsync time that SteamVR gets (the DRM
// vblank timestamp, the display engine's MDP vsync) is the start of the programmable fetch, F lines before the
// vsync pulse: the kernel's programmable_fetch_get_num_lines with this SoC's constants (SDE 9.3: 60 prefill lines
// at 60 Hz, scaled to the panel's top rate of 120 Hz, and the fetch start delayed by one line).
namespace timing {
constexpr const char *kVsyncTiming = "/sys/class/drm/card0-sde-crtc-0/vsync_timing";
constexpr const char *kBacklightTiming = "/sys/class/drm/card0-sde-crtc-0/backlight_timing";
constexpr int kPrefillLines = 60 * 120 / 60;

struct Panel {
	int sync, active, porch, hz;     // vsync_timing
	int flash, slice0, slice1;       // backlight_timing
	bool operator==(const Panel &o) const { return !memcmp(this, &o, sizeof(*this)); }
};

struct Photons {
	int fetch;                       // F, lines
	double right, left, mean;        // seconds from the vsync time
};

bool ReadLine(const char *path, char *buf, size_t size)
{
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	const ssize_t n = read(fd, buf, size - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = 0;
	return true;
}

bool Read(Panel *p)
{
	char buf[64];
	*p = {};
	return ReadLine(kVsyncTiming, buf, sizeof(buf)) &&
	       sscanf(buf, "%d,%d,%d@%d", &p->sync, &p->active, &p->porch, &p->hz) == 4 &&
	       ReadLine(kBacklightTiming, buf, sizeof(buf)) &&
	       sscanf(buf, "%d,%d,%d", &p->flash, &p->slice0, &p->slice1) == 3 &&
	       p->sync > 0 && p->active > 0 && p->porch > 0 && p->hz > 0 && p->flash > 0 && p->slice0 > 0 && p->slice1 > 0;
}

Photons Compute(const Panel &p)
{
	const int vtotal = p.sync + p.active + p.porch;
	// programmable_fetch_get_num_lines: the whole front porch if it is shorter than needed, and 2 lines if the
	// vsync pulse and back porch alone cover the prefill; then one line less for the delayed fetch start.
	const int lines = p.sync >= kPrefillLines ? 2 : p.porch < kPrefillLines - p.sync ? p.porch : kPrefillLines - p.sync;
	const int slice1 = p.slice1 < p.slice0 ? p.slice1 + vtotal : p.slice1;
	const double line = 1.0 / ((double)vtotal * p.hz);
	Photons t;
	t.fetch = lines - 1;
	t.right = (t.fetch + p.slice0 + 0.5 * p.flash) * line;
	t.left = (t.fetch + slice1 + 0.5 * p.flash) * line;
	// One value for both eyes (OpenVR has no per-eye time): the mean.
	t.mean = 0.5 * (t.right + t.left);
	return t;
}
}  // namespace timing

// Meta's tracking origin is where tracking started. Until the floor comes from Meta's map (later task), driver
// space is raised by this height, so that a headset started on the head is at about standing height.
constexpr double kOriginHeight = 1.6;   // until the tracker's floor arrives (task 45)
constexpr double kFloorStep = 0.02;      // floor changes below this are left out
constexpr uint64_t kDummyUniverse = 424242;   // driver_cv's chaperone universe while it has no relocalized room map
constexpr double kStaleSeconds = 0.25;   // no new state for this long: tracking is reported out of range

void Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void Log(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (VRDriverLog())
		VRDriverLog()->Log(line);
}

#include "hands.h"
#include "controllers.h"

class Display : public IVRDisplayComponent {
public:
	void GetWindowBounds(int32_t *x, int32_t *y, uint32_t *width, uint32_t *height) override
	{
		*x = 0;
		*y = 0;
		*width = kPanelWidth;
		*height = kPanelHeight;
	}

	bool IsDisplayOnDesktop() override { return false; }
	bool IsDisplayRealDisplay() override { return true; }

	void GetRecommendedRenderTargetSize(uint32_t *width, uint32_t *height) override
	{
		*width = lens::kTextureWidth;
		*height = lens::kTextureHeight;
	}

	// Left eye in the upper half of the panel, right eye in the lower half (to be confirmed on the panel).
	void GetEyeOutputViewport(EVREye eye, uint32_t *x, uint32_t *y, uint32_t *width, uint32_t *height) override
	{
		*x = 0;
		*y = eye == Eye_Left ? 0 : kEyePanelHeight;
		*width = kPanelWidth;
		*height = kEyePanelHeight;
	}

	void GetProjectionRaw(EVREye eye, float *left, float *right, float *top, float *bottom) override
	{
		lens::Projection(eye, left, right, top, bottom);
	}

	// (u, v) runs over the eye's viewport on the panel (see lens::PanelPoint).
	DistortionCoordinates_t ComputeDistortion(EVREye eye, float u, float v) override
	{
		DistortionCoordinates_t c;
		lens::Distort(eye, u, v, c.rfRed, c.rfGreen, c.rfBlue);
		return c;
	}

	bool ComputeInverseDistortion(HmdVector2_t *, EVREye, uint32_t, float, float) override { return false; }
};

class Hmd : public ITrackedDeviceServerDriver {
public:
	EVRInitError Activate(uint32_t object_id) override
	{
		id_ = object_id;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id_);
		VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, "Quest 3S");
		VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "quest3s-steamos");
		VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "q3s");
		VRProperties()->SetStringProperty(c, Prop_SerialNumber_String, "q3s-hmd");
		VRProperties()->SetFloatProperty(c, Prop_DisplayFrequency_Float, kRefreshHz);
		VRProperties()->SetFloatProperty(c, Prop_UserIpdMeters_Float, lens::kStop.iad);
		VRProperties()->SetInt32Property(c, Prop_DistortionMeshResolution_Int32, lens::kMeshResolution);
		VRProperties()->SetFloatProperty(c, Prop_UserHeadToEyeDepthMeters_Float, 0.0f);
		// Vsync to photons from Meta's panel description (timing above), kept up to date by UpdateTiming.
		panel_ = {};
		next_timing_ = next_timing_log_ = 0;
		timing_failed_ = false;
		UpdateTiming();
		VRProperties()->SetBoolProperty(c, Prop_IsOnDesktop_Bool, false);
		VRProperties()->SetBoolProperty(c, Prop_DisplayDebugMode_Bool, false);
		// Global settings this headset needs, applied below the user's settings (as the Frame's
		// {frame_hmd}/frame_hmd_additional.vrsettings). The path is relative to the driver's resources folder.
		VRProperties()->SetStringProperty(c, Prop_AdditionalDeviceSettingsPath_String, "{q3s}/q3s_additional.vrsettings");
		// SteamVR puts the headset in standby (black panel) when it sees no motion for turnOffScreensTimeout,
		// unless a proximity sensor says that the headset is worn. Report the sensor, as driver_cv does for the
		// Frame. Its state comes from the bridge (q3s_presence_msg: Meta's sensor service and activity monitor, as
		// Horizon decides wear on the Quest 3S); until the bridge says, and whenever it is gone, the headset counts
		// as worn, so the panel never goes dark because a reader is missing.
		VRProperties()->SetBoolProperty(c, Prop_ContainsProximitySensor_Bool, true);
		if (VRDriverInput()->CreateBooleanComponent(c, "/proximity", &proximity_) == VRInputError_None)
			VRDriverInput()->UpdateBooleanComponent(proximity_, true, 0.0);
		else
			Log("q3s: could not create the /proximity input\n");
		VRProperties()->SetBoolProperty(c, Prop_WillDriftInYaw_Bool, false);
		// The panel's four modes (72, 80, 90 and 120 Hz, from Meta's panel driver), selectable in SteamVR's settings
		// per app and in general, as the Frame offers its rates (driver_cv's display_multiframerate). vrcompositor
		// lists the modes; the photon time follows the current mode (UpdateTiming).
		VRProperties()->SetBoolProperty(c, Prop_DisplaySupportsMultipleFramerates_Bool, true);
		// The room view: q3s-passthrough feeds the colour camera pair through SteamVR's passthrough interface.
		// vrcompositor copies this property into the system layer state, and SteamVR's dashboard enables its
		// Room View button (and the room view request) only when it is true.
		VRProperties()->SetBoolProperty(c, Prop_Hmd_SupportsRoomViewDirect_Bool, true);
		// Audio (task 16.5): the speakers are PipeWire's sink q3s_speakers (q3s-audiobridge through Meta's audio HAL). The
		// Frame's driver names its default playback device to SteamVR in the same way (driver_cv TryUpdateAudioProperties);
		// without it SteamVR has no HMD audio device, so its volume overlay changes nothing and its own sounds go nowhere.
		VRProperties()->SetStringProperty(c, Prop_Audio_DefaultPlaybackDeviceId_String, "q3s_speakers");
		SetHiddenAreas();
		Log("q3s: HMD activated as device %u, display %ux%u at %.0f Hz\n", id_, kPanelWidth, kPanelHeight, kRefreshHz);
		running_ = true;
		thread_ = std::thread([this] { TrackingThread(); });
		// The Action button, as Horizon OS uses the Meta button: a tap toggles the dashboard (and toggles room view on
		// a double tap, and clicks with the head-gaze laser, as the Steam Frame's headset button), a hold recenters
		// without touching the dashboard. SteamVR's binding modes cannot tell a tap from a hold on one input, so the
		// driver does (ButtonThread): /input/system gets the taps, /input/recenter follows the button while it is held
		// and SteamVR's quickrecenter long press (1 s, with its progress indicator) is bound to it (resources/input).
		VRProperties()->SetStringProperty(c, Prop_ControllerType_String, "q3s_hmd");
		VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, "{q3s}/input/q3s_hmd_profile.json");
		// The volume keys, as Valve's driver reports the Frame's: /input/volume_up and /input/volume_down, which
		// vrcompositor binds to its system actions (resources/input/vrcompositor_bindings_q3s_hmd.json) and answers by
		// changing the volume of the headset's playback device (q3s_speakers, Prop_Audio_DefaultPlaybackDeviceId).
		VRDriverInput()->CreateBooleanComponent(c, "/input/volume_up/click", &volume_up_);
		VRDriverInput()->CreateBooleanComponent(c, "/input/volume_down/click", &volume_down_);
		if (VRDriverInput()->CreateBooleanComponent(c, "/input/system/click", &system_) == VRInputError_None &&
		    VRDriverInput()->CreateBooleanComponent(c, "/input/recenter/click", &recenter_) == VRInputError_None)
			button_thread_ = std::thread([this] { ButtonThread(); });
		else
			Log("q3s: could not create the Action button's inputs\n");
		return VRInitError_None;
	}

	void Deactivate() override
	{
		StopTracking();
		id_ = k_unTrackedDeviceIndexInvalid;
	}
	void EnterStandby() override {}

	void *GetComponent(const char *name_and_version) override
	{
		if (!strcmp(name_and_version, IVRDisplayComponent_Version))
			return &display_;
		return nullptr;
	}

	void DebugRequest(const char *, char *response, uint32_t size) override
	{
		if (size)
			response[0] = 0;
	}

	// The hand devices (task 33): the tracking thread asks the bridge for the hand region and hands it over.
	void SetHands(hands::Hands *h) { hands_ = h; }
	// The Touch Plus devices (task 17.2): the tracking thread asks the bridge for the controller region ('C').
	void SetControllers(controllers::Controllers *c) { controllers_ = c; }
	double OriginHeight() const { return origin_height_.load(std::memory_order_relaxed); }

	// The headset's battery for SteamVR and Steam (task 50.3), as the Frame's driver sets it: from the charger state
	// files that q3s-charger writes in Valve's format (/run/vpower: battery_percent "%0.01f", battery_status), every 5 s
	// on vrserver's frame. Without these properties Steam shows no battery for the headset.
	void UpdateBattery()
	{
		if (id_ == k_unTrackedDeviceIndexInvalid)
			return;
		const auto now = std::chrono::steady_clock::now();
		if (now < battery_at_)
			return;
		battery_at_ = now + std::chrono::seconds(5);
		char pct[16] = {}, st[24] = {};
		FILE *f = fopen("/run/vpower/battery_percent", "r");
		if (!f)
			return;
		const bool got = fgets(pct, sizeof(pct), f) != nullptr;
		fclose(f);
		if (!got)
			return;
		if ((f = fopen("/run/vpower/battery_status", "r"))) {
			if (!fgets(st, sizeof(st), f))
				st[0] = 0;
			fclose(f);
		}
		const float level = (float)atof(pct) / 100.0f;
		const bool charging = strncmp(st, "Charging", 8) == 0;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id_);
		VRProperties()->SetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, true);
		VRProperties()->SetFloatProperty(c, Prop_DeviceBatteryPercentage_Float, level < 0 ? 0 : level > 1 ? 1 : level);
		VRProperties()->SetBoolProperty(c, Prop_DeviceIsCharging_Bool, charging);
	}

	// SteamVR's chaperone universe as the Frame's driver_cv sets it while it has no relocalized room map (always the
	// case here: Meta's maps are not kept across boots): its fixed dummy universe, so the recenter and SteamVR's room
	// setup have a universe to work in. Called once from vrserver's frame after head tracking is live: the same call
	// from Activate, as driver_cv makes it, ended in a pure virtual call in vrserver (task 45.4).
	void UpdateUniverse()
	{
		if (universe_set_ || id_ == k_unTrackedDeviceIndexInvalid || !tracked_.load(std::memory_order_relaxed))
			return;
		universe_set_ = true;
		EnsureChaperoneFile();
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id_);
		VRProperties()->SetUint64Property(c, Prop_CurrentUniverseId_Uint64, kDummyUniverse);
		EVRInitError err = VRInitError_None;
		if (auto *chap = static_cast<IChaperoneServerDriver *>(VRDriverContext()->GetGenericInterface("IVRChaperoneServerDriver_XXX", &err))) {
			chap->SwitchToUniverse(kDummyUniverse, false);
			Log("q3s: chaperone universe %llu (as the Frame without a room map)\n", (unsigned long long)kDummyUniverse);
		} else {
			Log("q3s: no chaperone server interface (%d); SteamVR keeps no universe\n", (int)err);
		}
	}

	// SteamVR keeps each universe's zero poses and play area in ~/.config/openvr/config/chaperone_info.vrchap. Without
	// that file the switch above succeeds, but Steam's client then crashed twice within 5 s (task 45.4); with a file
	// that holds the universe it runs on. So a first file is written when there is none: universe 424242, standing and
	// seated at the origin (driver space, whose height is the tracker's floor), a 2 x 2 m play area with walls. SteamVR
	// updates it from then on (recenter, room setup).
	static void EnsureChaperoneFile()
	{
		const char *home = getenv("HOME");
		if (!home)
			return;
		char path[512];
		snprintf(path, sizeof(path), "%s/.config/openvr/config/chaperone_info.vrchap", home);
		if (access(path, F_OK) == 0)
			return;
		FILE *f = fopen(path, "w");
		if (!f) {
			Log("q3s: cannot write %s: %s\n", path, strerror(errno));
			return;
		}
		fprintf(f, "{\n\t\"jsonid\" : \"chaperone_info\",\n\t\"universes\" : [\n\t\t{\n"
		           "\t\t\t\"collision_bounds\" : [\n"
		           "\t\t\t\t[ [ -1.0, 0.0, -1.0 ], [ -1.0, 2.43, -1.0 ], [ 1.0, 2.43, -1.0 ], [ 1.0, 0.0, -1.0 ] ],\n"
		           "\t\t\t\t[ [ 1.0, 0.0, -1.0 ], [ 1.0, 2.43, -1.0 ], [ 1.0, 2.43, 1.0 ], [ 1.0, 0.0, 1.0 ] ],\n"
		           "\t\t\t\t[ [ 1.0, 0.0, 1.0 ], [ 1.0, 2.43, 1.0 ], [ -1.0, 2.43, 1.0 ], [ -1.0, 0.0, 1.0 ] ],\n"
		           "\t\t\t\t[ [ -1.0, 0.0, 1.0 ], [ -1.0, 2.43, 1.0 ], [ -1.0, 2.43, -1.0 ], [ -1.0, 0.0, -1.0 ] ]\n"
		           "\t\t\t],\n\t\t\t\"play_area\" : [ 2.0, 2.0 ],\n"
		           "\t\t\t\"seated\" : { \"translation\" : [ 0.0, 0.0, 0.0 ], \"yaw\" : 0.0 },\n"
		           "\t\t\t\"standing\" : { \"translation\" : [ 0.0, 0.0, 0.0 ], \"yaw\" : 0.0 },\n"
		           "\t\t\t\"universeID\" : \"%llu\"\n\t\t}\n\t],\n\t\"version\" : 5\n}\n",
		        (unsigned long long)kDummyUniverse);
		fclose(f);
		Log("q3s: wrote a first chaperone file for universe %llu\n", (unsigned long long)kDummyUniverse);
	}

	// Before the first tracked state: connected, no pose yet. A fixed pose here would lock the world to the
	// user's head while Meta's tracking starts.
	DriverPose_t GetPose() override
	{
		DriverPose_t p = {};
		p.poseIsValid = false;
		p.result = TrackingResult_Uninitialized;
		p.deviceIsConnected = true;
		p.qWorldFromDriverRotation.w = 1.0;
		p.vecWorldFromDriverTranslation[1] = origin_height_.load(std::memory_order_relaxed);
		p.qDriverFromHeadRotation.w = 1.0;
		p.qRotation.w = 1.0;
		return p;
	}

	// Called on each vrserver frame: the untracked state, until the tracking thread has a state.
	void UpdatePose()
	{
		if (id_ != k_unTrackedDeviceIndexInvalid && !tracked_.load(std::memory_order_relaxed)) {
			DriverPose_t p = GetPose();
			VRServerDriverHost()->TrackedDevicePoseUpdated(id_, p, sizeof(p));
		}
	}

	// Called on each vrserver frame; reads the panel's timing once a second. The kernel changes it at each mode
	// change and when the panel temperature moves the backlight flashes (a few lines); SteamVR gets each change,
	// as the Frame's driver_cv does with its panel's value.
	void UpdateTiming()
	{
		const double now = Now(CLOCK_MONOTONIC);
		if (id_ == k_unTrackedDeviceIndexInvalid || now < next_timing_)
			return;
		next_timing_ = now + 1.0;
		timing::Panel p;
		const bool ok = timing::Read(&p);
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id_);
		if (!ok) {
			if (timing_failed_)
				return;
			// Until the panel's description can be read: one frame, as the flashes come at about the frame's end.
			timing_failed_ = true;
			if (panel_.hz == 0)
				VRProperties()->SetFloatProperty(c, Prop_SecondsFromVsyncToPhotons_Float, 1.0f / kRefreshHz);
			Log("q3s: cannot read or parse %s and %s; vsync to photons stays %s\n", timing::kVsyncTiming,
			    timing::kBacklightTiming, panel_.hz ? "at the last value" : "one frame");
			return;
		}
		timing_failed_ = false;
		if (p == panel_)
			return;
		// The flashes move by a few lines a second while the panel warms up: log a new mode at once, otherwise
		// at most once a minute.
		const bool mode = p.sync != panel_.sync || p.active != panel_.active || p.porch != panel_.porch || p.hz != panel_.hz;
		panel_ = p;
		const timing::Photons t = timing::Compute(p);
		// Each property change reaches every SteamVR client as an event. A new mode is sent at once; the drift of the
		// flashes (about 2.3 us a line) only when it adds up to 50 us, which moves the predicted head pose by about
		// 0.015 degrees even in a fast 300 degree-per-second turn.
		if (mode || std::fabs(t.mean - photons_sent_) >= 50e-6) {
			photons_sent_ = t.mean;
			VRProperties()->SetFloatProperty(c, Prop_SecondsFromVsyncToPhotons_Float, (float)t.mean);
		}
		if (mode || now >= next_timing_log_) {
			next_timing_log_ = now + 60.0;
			Log("q3s: vsync to photons %.3f ms (right eye %.3f, left eye %.3f); panel %d,%d,%d@%d, backlight %d,%d,%d, "
			    "fetch %d lines\n", t.mean * 1e3, t.right * 1e3, t.left * 1e3, p.sync, p.active, p.porch, p.hz, p.flash,
			    p.slice0, p.slice1, t.fetch);
		}
	}

private:
	void StopTracking()
	{
		running_ = false;
		if (thread_.joinable())
			thread_.join();
		if (button_thread_.joinable())
			button_thread_.join();
	}

	// An input device by its name (/sys/class/input/eventN/device/name), opened read only and never grabbed, so other
	// readers (the volume keys' users among them) still see every event. -1 if there is none.
	static int OpenInput(const char *want, const char *what)
	{
		for (int n = 0; n < 32; n++) {
			char path[64], name[64] = "";
			snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", n);
			FILE *f = fopen(path, "re");
			if (!f)
				continue;
			const bool match = fgets(name, sizeof(name), f) && !strncmp(name, want, strlen(want)) &&
			                   (name[strlen(want)] == '\n' || !name[strlen(want)]);
			fclose(f);
			if (!match)
				continue;
			snprintf(path, sizeof(path), "/dev/input/event%d", n);
			const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
				Log("q3s: %s: %s; %s is not available\n", path, strerror(errno), what);
			return fd;
		}
		Log("q3s: no %s input device; %s is not available\n", want, what);
		return -1;
	}

	// A screenshot of both lenses (prd-48): q3s-screenshot.socket starts the root service, which answers with the
	// file's path and shows a notification in the headset. Asked off this thread; one request at a time.
	void RequestScreenshot()
	{
		if (screenshot_busy_.exchange(true))
			return;
		// The thread touches no member: the driver may be shut down before the answer comes.
		std::thread([] {
			const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
			sockaddr_un a = {};
			a.sun_family = AF_UNIX;
			snprintf(a.sun_path, sizeof(a.sun_path), "%s", kScreenshotSocket);
			char reply[512] = "";
			if (s < 0 || connect(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0) {
				Log("q3s: screenshot: %s: %s\n", kScreenshotSocket, strerror(errno));
			} else {
				timeval tv = { 15, 0 };
				setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
				size_t got = 0;
				ssize_t n;
				while (got + 1 < sizeof(reply) && (n = read(s, reply + got, sizeof(reply) - 1 - got)) > 0)
					got += (size_t)n;
				reply[got] = 0;
				reply[strcspn(reply, "\n")] = 0;
				Log("q3s: screenshot: %s\n", got ? reply : "no answer");
			}
			if (s >= 0)
				close(s);
			screenshot_busy_ = false;
		}).detach();
	}

	// The headset's Action button: KEY_SWITCHVIDEOMODE (227, "mr_toggle" in Meta's device tree) on the gpio-keys
	// input device, and volume down (KEY_VOLUMEDOWN on pmic_resin) for the screenshot combination: Action and volume
	// down pressed together, in either order, take a screenshot; that press neither toggles the dashboard nor
	// recenters (the recenter input is dropped at once; a hold of a second or more before volume down has already
	// recentered, as SteamVR's long press fires at 1 s). The volume keys (KEY_VOLUMEUP on gpio-keys, KEY_VOLUMEDOWN on
	// pmic_resin) go to /input/volume_up and /input/volume_down; volume down pressed as part of the screenshot
	// combination does not.
	void ButtonThread()
	{
		const int fd = OpenInput("gpio-keys", "the Action button");
		if (fd < 0)
			return;
		const int vol = OpenInput("pmic_resin", "the screenshot combination (volume down)");
		Log("q3s: Action button ready (gpio-keys, key %d), volume keys ready%s\n", kActionKey,
		    vol >= 0 ? "; Action + volume down takes a screenshot" : " (volume up only)");
		double pressed_at = 0;
		bool action_down = false, vol_down = false, combo = false;
		while (running_) {
			pollfd pf[2] = { { fd, POLLIN, 0 }, { vol, POLLIN, 0 } };
			if (poll(pf, vol >= 0 ? 2 : 1, 200) < 1)
				continue;
			input_event ev;
			while (vol >= 0 && read(vol, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
				if (ev.type != EV_KEY || ev.code != KEY_VOLUMEDOWN || ev.value == 2)
					continue;
				vol_down = ev.value == 1;
				if (!vol_down || !action_down)
					VRDriverInput()->UpdateBooleanComponent(volume_down_, vol_down, 0.0);
				if (vol_down && action_down && !combo) {
					combo = true;
					VRDriverInput()->UpdateBooleanComponent(recenter_, false, 0.0);
					RequestScreenshot();
				}
			}
			while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
				if (ev.type == EV_KEY && ev.code == KEY_VOLUMEUP && ev.value != 2) {   // 2: autorepeat
					VRDriverInput()->UpdateBooleanComponent(volume_up_, ev.value == 1, 0.0);
					continue;
				}
				if (ev.type != EV_KEY || ev.code != kActionKey || ev.value == 2)
					continue;
				const double t = ev.input_event_sec + ev.input_event_usec * 1e-6;
				if (ev.value == 1) {
					pressed_at = t;
					action_down = true;
					combo = vol_down;
					if (combo)
						RequestScreenshot();
					else
						VRDriverInput()->UpdateBooleanComponent(recenter_, true, 0.0);
				} else {
					action_down = false;
					VRDriverInput()->UpdateBooleanComponent(recenter_, false, 0.0);
					if (!combo && t - pressed_at < kTapSeconds) {   // a tap: one press and release of /input/system
						VRDriverInput()->UpdateBooleanComponent(system_, true, 0.0);
						usleep(30 * 1000);
						VRDriverInput()->UpdateBooleanComponent(system_, false, 0.0);
					}
					combo = false;
				}
			}
		}
		if (vol >= 0)
			close(vol);
		close(fd);
	}

	static double Now(clockid_t clock)
	{
		timespec t;
		clock_gettime(clock, &t);
		return t.tv_sec + t.tv_nsec * 1e-9;
	}

	// The hidden area of each eye texture, from Meta's lens model (lens::VisibleArea): what no panel pixel shows, so
	// SteamVR and apps that use the mesh skip it, as Meta's runtime masks its eye buffers. Standard (hidden
	// triangles), inverse (visible triangles) and the outline.
	void SetHiddenAreas()
	{
		for (int eye = 0; eye < 2; eye++) {
			float c[2], r[lens::kVisibleAngles], e[lens::kVisibleAngles];
			lens::VisibleArea(eye, c, r, e);
			std::vector<HmdVector2_t> hidden, visible, outline;
			double hidden_area = 0;
			for (int i = 0; i < lens::kVisibleAngles; i++) {
				const int j = (i + 1) % lens::kVisibleAngles;
				const double ai = 2 * M_PI * i / lens::kVisibleAngles, aj = 2 * M_PI * j / lens::kVisibleAngles;
				const HmdVector2_t bi = { (float)(c[0] + r[i] * cos(ai)), (float)(c[1] + r[i] * sin(ai)) };
				const HmdVector2_t bj = { (float)(c[0] + r[j] * cos(aj)), (float)(c[1] + r[j] * sin(aj)) };
				const HmdVector2_t ei = { (float)(c[0] + e[i] * cos(ai)), (float)(c[1] + e[i] * sin(ai)) };
				const HmdVector2_t ej = { (float)(c[0] + e[j] * cos(aj)), (float)(c[1] + e[j] * sin(aj)) };
				outline.push_back(bi);
				visible.insert(visible.end(), { { c[0], c[1] }, bi, bj });
				if (r[i] >= e[i] && r[j] >= e[j])
					continue;   // the visible area reaches the texture's edge here
				hidden.insert(hidden.end(), { bi, ei, ej, bi, ej, bj });
				hidden_area += 0.5 * fabs((ei.v[0] - bi.v[0]) * (ej.v[1] - bi.v[1]) - (ej.v[0] - bi.v[0]) * (ei.v[1] - bi.v[1]));
				hidden_area += 0.5 * fabs((ej.v[0] - bi.v[0]) * (bj.v[1] - bi.v[1]) - (bj.v[0] - bi.v[0]) * (ej.v[1] - bi.v[1]));
			}
			const EVREye ev = eye == lens::kLeftEye ? Eye_Left : Eye_Right;
			VRHiddenArea()->SetHiddenArea(ev, k_eHiddenAreaMesh_Standard, hidden.data(), (uint32_t)hidden.size());
			VRHiddenArea()->SetHiddenArea(ev, k_eHiddenAreaMesh_Inverse, visible.data(), (uint32_t)visible.size());
			VRHiddenArea()->SetHiddenArea(ev, k_eHiddenAreaMesh_LineLoop, outline.data(), (uint32_t)outline.size());
			Log("q3s: %s eye hidden area %.1f%% of the texture (%zu triangles), lens axis at (%.3f, %.3f)\n",
			    eye == lens::kLeftEye ? "left" : "right", hidden_area * 100.0, hidden.size() / 3, c[0], c[1]);
		}
	}

	// SteamVR's /proximity, logged when it changes.
	void SetWorn(bool worn)
	{
		if (proximity_ == k_ulInvalidInputComponentHandle || worn_ == worn)
			return;
		worn_ = worn;
		VRDriverInput()->UpdateBooleanComponent(proximity_, worn, 0.0);
		Log("q3s: the headset is %s\n", worn ? "worn" : "not worn");
		ReportPower();
	}

	// Horizon's VR clock levels (tools/power/q3s-power.c, prd-46): q3s-power pins the GPU and the CPU clusters at the
	// worn levels while this driver says worn on /run/q3s-power.sock, and goes back to its idle levels when the
	// connection closes (SteamVR stops or crashes). Tracking thread only: called from SetWorn and once a second.
	void ReportPower()
	{
		if (power_sock_ >= 0) {
			pollfd pf = { power_sock_, POLLIN, 0 };
			char c;
			if (poll(&pf, 1, 0) == 1 && ((pf.revents & (POLLHUP | POLLERR)) || recv(power_sock_, &c, 1, MSG_DONTWAIT) <= 0)) {
				close(power_sock_);
				power_sock_ = -1;
			}
		}
		if (power_sock_ < 0) {
			const int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
			sockaddr_un a = {};
			a.sun_family = AF_UNIX;
			snprintf(a.sun_path, sizeof(a.sun_path), "%s", kPowerSocket);
			if (s < 0 || connect(s, (const sockaddr *)&a, sizeof(a)) < 0) {
				if (!power_failed_logged_)
					Log("q3s: clock levels: %s: %s; the governors keep the clocks\n", kPowerSocket, strerror(errno));
				power_failed_logged_ = true;
				if (s >= 0)
					close(s);
				return;
			}
			power_sock_ = s;
			power_sent_ = -1;
			power_failed_logged_ = false;
		}
		const int state = worn_ ? 1 : 0;
		if (state == power_sent_)
			return;
		const char c = state ? '1' : '0';
		if (send(power_sock_, &c, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1) {
			power_sent_ = state;
			Log("q3s: clock levels: %s\n", state ? "worn" : "idle");
		} else {
			close(power_sock_);
			power_sock_ = -1;
		}
	}

	// The tracker's floor from the bridge: SteamVR's world origin goes onto the floor, so heights are above the floor
	// as on the Frame. An estimate that goes away (the headset taken off) keeps the last floor, and changes below
	// kFloorStep are left out so the world does not creep while the estimate settles.
	void SetFloor(bool valid, float floor)
	{
		if (!valid || !(floor < -0.1f))   // the origin is where tracking started, at least desk height
			return;
		const double h = -(double)floor, cur = origin_height_.load();
		if (have_floor_ && std::fabs(h - cur) < kFloorStep)
			return;
		origin_height_.store(h);
		Log("q3s: floor from the tracker: the tracking origin is %.3f m above it (was %.3f m%s)\n", h, cur,
		    have_floor_ ? "" : ", the default");
		have_floor_ = true;
	}

	// One presence or floor message from the bridge; false when what is waiting is neither (the bridge is gone).
	bool ReadPresence(int sock, short revents)
	{
		if (!(revents & POLLIN))
			return false;
		union {
			q3s_presence_msg pm;
			q3s_floor_msg fm;
			q3s_region_msg rm;
		} u;
		iovec iov = { &u, sizeof(u) };
		union { char buf[CMSG_SPACE(sizeof(int))]; cmsghdr align; } cb;
		msghdr mh = {};
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cb.buf;
		mh.msg_controllen = sizeof(cb.buf);
		const ssize_t n = recvmsg(sock, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		int fd = -1;
		for (cmsghdr *c = n > 0 ? CMSG_FIRSTHDR(&mh) : nullptr; c; c = CMSG_NXTHDR(&mh, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
				memcpy(&fd, CMSG_DATA(c), sizeof(int));
		// The hand region, the bridge's answer to our 'H' (Hands takes the descriptor).
		if (n == (ssize_t)sizeof(u.rm) && u.rm.magic == Q3S_REGION_MAGIC && u.rm.type == 6 && fd >= 0 && hands_ &&
		    u.rm.data_size == Q3S_HAND_DATA_SIZE && (uint64_t)u.rm.data_offset + u.rm.data_size <= u.rm.map_size) {
			hands_->Attach(fd, u.rm);
			return true;
		}
		// The controller region, the bridge's answer to our 'C' (Controllers takes the descriptor).
		if (n == (ssize_t)sizeof(u.rm) && u.rm.magic == Q3S_REGION_MAGIC && u.rm.type == controllers::kRegionType && fd >= 0 &&
		    controllers_ && u.rm.data_size == controllers::kDataSize && (uint64_t)u.rm.data_offset + u.rm.data_size <= u.rm.map_size) {
			controllers_->Attach(fd, u.rm);
			return true;
		}
		// Meta's rest hand skeletons, the bridge's answer to our 'S' (Hands takes the descriptor).
		if (n == (ssize_t)sizeof(u.rm) && u.rm.magic == Q3S_REGION_MAGIC && u.rm.type == Q3S_SKELETON_TYPE && fd >= 0 && hands_ &&
		    u.rm.data_size > 0 && u.rm.data_size < (1u << 20)) {
			hands_->AttachSkeleton(fd, u.rm.data_size);
			return true;
		}
		if (fd >= 0)
			close(fd);
		if (n == (ssize_t)sizeof(u.pm) && u.pm.magic == Q3S_PRESENCE_MAGIC && u.pm.worn <= 1) {
			SetWorn(u.pm.worn == 1);
			return true;
		}
		if (n == (ssize_t)sizeof(u.fm) && u.fm.magic == Q3S_FLOOR_MAGIC) {
			SetFloor(u.fm.valid == 1, u.fm.floor);
			return true;
		}
		return false;
	}

	// Connect to the bridge and receive the region; returns the socket, or -1. Fills map, data and msg.
	static int Connect(const uint8_t **map, const uint8_t **data, q3s_region_msg *msg)
	{
		int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
		if (s < 0)
			return -1;
		sockaddr_un a = {};
		a.sun_family = AF_UNIX;
		memcpy(a.sun_path + 1, Q3S_REGION_SOCKET, strlen(Q3S_REGION_SOCKET));
		socklen_t alen = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + strlen(Q3S_REGION_SOCKET));
		ucred cr = {};
		socklen_t cl = sizeof(cr);
		if (connect(s, (sockaddr *)&a, alen) < 0 || getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || (cr.uid != 0 && cr.uid != 1000)) {
			close(s);
			return -1;
		}
		iovec iov = { msg, sizeof(*msg) };
		union { char buf[CMSG_SPACE(sizeof(int))]; cmsghdr align; } u;
		msghdr m = {};
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = u.buf;
		m.msg_controllen = sizeof(u.buf);
		pollfd pf = { s, POLLIN, 0 };
		ssize_t n = poll(&pf, 1, 2000) == 1 ? recvmsg(s, &m, MSG_CMSG_CLOEXEC) : -1;
		cmsghdr *c = n == (ssize_t)sizeof(*msg) ? CMSG_FIRSTHDR(&m) : nullptr;
		int fd = -1;
		if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
			memcpy(&fd, CMSG_DATA(c), sizeof(int));
		bool ok = fd >= 0 && msg->magic == Q3S_REGION_MAGIC && msg->version == Q3S_REGION_VERSION && msg->type == 7 &&
		          msg->data_size == Q3S_HEAD_DATA_SIZE && (uint64_t)msg->data_offset + msg->data_size <= msg->map_size &&
		          (msg->clock_id == CLOCK_MONOTONIC || msg->clock_id == CLOCK_BOOTTIME);
		void *p = ok ? mmap(nullptr, msg->map_size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
		if (fd >= 0)
			close(fd);   // the mapping keeps the region
		if (p == MAP_FAILED) {
			Log("q3s: the bridge's head region was not usable (%s)\n", ok ? strerror(errno) : "bad message");
			close(s);
			return -1;
		}
		*map = (const uint8_t *)p;
		*data = *map + msg->data_offset;
		return s;
	}

	// v rotated by the quaternion (x, y, z, w): q v q*.
	static void Rotate(const float q[4], const float v[3], double out[3])
	{
		const double x = q[0], y = q[1], z = q[2], w = q[3];
		const double tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
		out[0] = v[0] + w * tx + (y * tz - z * ty);
		out[1] = v[1] + w * ty + (z * tx - x * tz);
		out[2] = v[2] + w * tz + (x * ty - y * tx);
	}

	DriverPose_t TrackedPose(const uint8_t *st, double age, bool fresh)
	{
		float q[4], pos[3], w[3], v[3], aw[3], a[3];
		memcpy(q, st + Q3S_HTS_ORIENTATION, sizeof(q));
		memcpy(pos, st + Q3S_HTS_POSITION, sizeof(pos));
		memcpy(w, st + Q3S_HTS_ANGULAR_VELOCITY, sizeof(w));
		memcpy(v, st + Q3S_HTS_LINEAR_VELOCITY, sizeof(v));
		memcpy(aw, st + Q3S_HTS_ANGULAR_ACCELERATION, sizeof(aw));
		memcpy(a, st + Q3S_HTS_LINEAR_ACCELERATION, sizeof(a));
		DriverPose_t p = {};
		p.poseIsValid = true;
		p.deviceIsConnected = true;
		p.result = fresh ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
		p.qWorldFromDriverRotation.w = 1.0;
		p.vecWorldFromDriverTranslation[1] = origin_height_.load(std::memory_order_relaxed);
		p.qDriverFromHeadRotation.w = 1.0;
		p.qRotation.w = q[3];
		p.qRotation.x = q[0];
		p.qRotation.y = q[1];
		p.qRotation.z = q[2];
		for (int i = 0; i < 3; i++) {
			p.vecPosition[i] = pos[i];
			p.vecVelocity[i] = fresh ? v[i] : 0.0;
			p.vecAcceleration[i] = fresh ? a[i] : 0.0;
		}
		// Meta's angular rates are in the head frame; OpenVR wants them in driver space.
		if (fresh) {
			Rotate(q, w, p.vecAngularVelocity);
			Rotate(q, aw, p.vecAngularAcceleration);
		}
		p.poseTimeOffset = -age;
		return p;
	}

	void Push(const DriverPose_t &p)
	{
		if (id_ != k_unTrackedDeviceIndexInvalid)
			VRServerDriverHost()->TrackedDevicePoseUpdated(id_, p, sizeof(p));
	}

	static timespec Timespec(double seconds)
	{
		timespec t;
		t.tv_sec = (time_t)seconds;
		t.tv_nsec = (long)((seconds - (double)t.tv_sec) * 1e9);
		return t;
	}

	// Reads each state as soon as Meta's tracker has written it: the thread sleeps until the next state is due
	// (the last state's time plus the measured period, 1.25 ms at Meta's 800 Hz IMU rate) and a small margin, so
	// every state reaches SteamVR about kWakeMargin after it is written, and none is skipped.
	void TrackingThread()
	{
		constexpr double kWakeMargin = 0.0002, kRetry = 0.00025, kIdle = 0.01;
		const uint8_t *map = nullptr, *data = nullptr;
		q3s_region_msg msg = {};
		int sock = -1;
		uint32_t last_seq = 0;
		int64_t last_time = 0;
		double period = 1.0 / 800, last_new = 0;
		uint8_t st[Q3S_HTS_SIZE] = {}, last[Q3S_HTS_SIZE] = {};
		bool have_last = false, stale_reported = false;
		// Waking from "not worn": Meta's activity monitor reports idle, but in our base no suspend and resume follows,
		// so it reports no motion afterwards. While the headset counts as not worn, the pose is watched against the
		// first one seen: a turn over kWakeDegrees or a move over kWakeMetres (picked up, not a bump on the desk)
		// is told to the bridge, which decides presence for every driver.
		bool wake_ref = false, wake_sent = false;
		float ref_q[4] = {}, ref_p[3] = {};
		// Statistics, logged after 10 s and then once a minute: states reported, states skipped, mean age.
		uint64_t pushed = 0, skipped = 0;
		double age_sum = 0, report_at = 0, report_start = 0;
		while (running_) {
			timespec mono;
			clock_gettime(CLOCK_MONOTONIC, &mono);
			if (mono.tv_sec >= power_check_at_) {
				ReportPower();
				power_check_at_ = mono.tv_sec + 1;
			}
			if (sock < 0) {
				sock = Connect(&map, &data, &msg);
				if (sock < 0) {
					for (int i = 0; i < 10 && running_; i++)
						usleep(100 * 1000);
					continue;
				}
				Log("q3s: head region from the bridge: %u bytes, data at %u, clock %d\n", msg.map_size, msg.data_offset, msg.clock_id);
				if (hands_) {
					const char req[2] = { Q3S_HAND_REQUEST, Q3S_SKELETON_REQUEST };
					send(sock, req, sizeof(req), MSG_NOSIGNAL | MSG_DONTWAIT);
				}
				if (controllers_) {
					const char c = Q3S_CONTROLLER_REQUEST;
					send(sock, &c, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
				}
				last_seq = 0;
				last_time = 0;
				last_new = report_start = Now(msg.clock_id);
				report_at = report_start + 10;
				pushed = skipped = 0;
				age_sum = 0;
			}
			// After the region, the bridge writes only presence and floor messages: anything else, or a hang-up, means it
			// is gone.
			pollfd pf = { sock, POLLIN, 0 };
			if (poll(&pf, 1, 0) == 1 && ReadPresence(sock, pf.revents))
				continue;
			if (pf.revents) {
				Log("q3s: the bridge closed its connection; head region released\n");
				if (hands_)
					hands_->Detach();
				if (controllers_)
					controllers_->Detach();
				SetWorn(true);
				munmap((void *)map, msg.map_size);
				close(sock);
				sock = -1;
				if (have_last && !stale_reported) {
					Push(TrackedPose(last, Now(msg.clock_id) - last_new, false));
					stale_reported = true;
				}
				continue;
			}
			const uint32_t seq = q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, st);
			const double now = Now(msg.clock_id);
			double wake = now + kRetry;
			if (seq != last_seq && st[Q3S_HTS_VALID]) {
				int64_t t;
				memcpy(&t, st + Q3S_HTS_TIME, sizeof(t));
				const double age = now - t * 1e-9;
				Push(TrackedPose(st, age < 0 ? 0 : age, true));
				if (worn_) {
					wake_ref = wake_sent = false;
				} else if (!wake_ref) {
					memcpy(ref_q, st + Q3S_HTS_ORIENTATION, sizeof(ref_q));
					memcpy(ref_p, st + Q3S_HTS_POSITION, sizeof(ref_p));
					wake_ref = true;
				} else if (!wake_sent) {
					float q[4], pos[3];
					memcpy(q, st + Q3S_HTS_ORIENTATION, sizeof(q));
					memcpy(pos, st + Q3S_HTS_POSITION, sizeof(pos));
					const double dot = std::fabs((double)q[0] * ref_q[0] + (double)q[1] * ref_q[1] + (double)q[2] * ref_q[2] + (double)q[3] * ref_q[3]);
					const double turn = 2.0 * std::acos(std::fmin(1.0, dot)) * 180.0 / M_PI;
					const double dx = pos[0] - ref_p[0], dy = pos[1] - ref_p[1], dz = pos[2] - ref_p[2];
					const double move = std::sqrt(dx * dx + dy * dy + dz * dz);
					if (turn > kWakeDegrees || move > kWakeMetres) {
						const char c = '1';
						wake_sent = send(sock, &c, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1;
						Log("q3s: the headset moved (%.0f degrees, %.2f m) while not worn; told the bridge\n", turn, move);
					}
				}
				if (last_seq)
					skipped += seq - last_seq - 1;
				pushed++;
				age_sum += age;
				if (!tracked_.exchange(true))
					Log("q3s: head tracking live\n");
				// Measured period, smoothed; a gap (a missed state or a pause) does not count.
				const double dt = (t - last_time) * 1e-9;
				if (last_time && dt > 0.0005 && dt < 0.005)
					period += (dt - period) * 0.05;
				memcpy(last, st, sizeof(last));
				have_last = true;
				stale_reported = false;
				last_seq = seq;
				last_time = t;
				last_new = now;
				wake = t * 1e-9 + period + kWakeMargin;
			} else if (have_last && now - last_new > kStaleSeconds) {
				if (!stale_reported) {
					Push(TrackedPose(last, now - last_new, false));
					Log("q3s: no new head state for %.0f ms; pose held, out of range\n", (now - last_new) * 1e3);
					stale_reported = true;
				}
				wake = now + kIdle;
			}
			if (now >= report_at && pushed) {
				Log("q3s: head states: %.0f a second reported, %llu skipped, mean age %.2f ms\n", pushed / (now - report_start),
				    (unsigned long long)skipped, age_sum / pushed * 1e3);
				pushed = skipped = 0;
				age_sum = 0;
				report_start = now;
				report_at = now + 60;
			}
			if (wake < now || wake > now + kIdle)
				wake = now + kRetry;
			const timespec ts = Timespec(wake);
			clock_nanosleep(msg.clock_id, TIMER_ABSTIME, &ts, nullptr);
		}
		if (sock >= 0) {
			munmap((void *)map, msg.map_size);
			close(sock);
		}
		if (power_sock_ >= 0) {   // q3s-power goes back to its idle levels
			close(power_sock_);
			power_sock_ = -1;
		}
	}

	std::atomic<bool> running_{false}, tracked_{false};
	static constexpr int kActionKey = 227;   // KEY_SWITCHVIDEOMODE
	static constexpr const char *kScreenshotSocket = "/run/q3s-screenshot.sock";   // systemd/q3s-screenshot.socket
	static constexpr const char *kPowerSocket = "/run/q3s-power.sock";             // systemd/q3s-power.service
	static inline std::atomic<bool> screenshot_busy_{false};
	static constexpr double kWakeDegrees = 15.0, kWakeMetres = 0.10;   // picked up, see TrackingThread
	static constexpr double kTapSeconds = 1.0;   // shorter than SteamVR's quickrecenter long press (1 s): a tap
	VRInputComponentHandle_t system_ = k_ulInvalidInputComponentHandle, recenter_ = k_ulInvalidInputComponentHandle;
	VRInputComponentHandle_t volume_up_ = k_ulInvalidInputComponentHandle, volume_down_ = k_ulInvalidInputComponentHandle;
	std::thread button_thread_;
	std::thread thread_;
	timing::Panel panel_ = {};       // the last panel timing read (vrserver's thread only)
	double photons_sent_ = -1;       // the vsync-to-photons time last given to SteamVR, seconds
	double next_timing_ = 0, next_timing_log_ = 0;
	bool timing_failed_ = false;
	uint32_t id_ = k_unTrackedDeviceIndexInvalid;
	VRInputComponentHandle_t proximity_ = k_ulInvalidInputComponentHandle;
	bool worn_ = true;   // /proximity as last reported
	std::atomic<double> origin_height_{kOriginHeight};   // the tracking origin's height above the floor
	hands::Hands *hands_ = nullptr;
	controllers::Controllers *controllers_ = nullptr;
	std::chrono::steady_clock::time_point battery_at_{};   // next battery read (vrserver's frame thread only)
	bool universe_set_ = false;   // UpdateUniverse ran (vrserver's frame thread only)
	bool have_floor_ = false;                             // origin_height_ comes from the tracker
	int power_sock_ = -1, power_sent_ = -1;   // q3s-power link and the state last sent (tracking thread only)
	time_t power_check_at_ = 0;
	bool power_failed_logged_ = false;
	Display display_;
};

class Provider : public IServerTrackedDeviceProvider {
public:
	EVRInitError Init(IVRDriverContext *context) override
	{
		VR_INIT_SERVER_DRIVER_CONTEXT(context);
		if (!VRServerDriverHost()->TrackedDeviceAdded("q3s-hmd", TrackedDeviceClass_HMD, &hmd_)) {
			Log("q3s: TrackedDeviceAdded failed\n");
			return VRInitError_Driver_Failed;
		}
		// Hands (task 33) unless driver_q3s.enableHands is false.
		EVRSettingsError err = VRSettingsError_None;
		const bool hands_on = VRSettings()->GetBool("driver_q3s", "enableHands", &err);
		if (err != VRSettingsError_None || hands_on)
			hmd_.SetHands(&hands_);
		// Touch Plus controllers (task 17.2) unless driver_q3s.enableControllers is false.
		err = VRSettingsError_None;
		const bool controllers_on = VRSettings()->GetBool("driver_q3s", "enableControllers", &err);
		if (err != VRSettingsError_None || controllers_on)
			hmd_.SetControllers(&controllers_);
		return VRInitError_None;
	}

	void Cleanup() override { VR_CLEANUP_SERVER_DRIVER_CONTEXT(); }
	const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }

	void RunFrame() override
	{
		hmd_.UpdatePose();
		hmd_.UpdateTiming();
		hmd_.UpdateUniverse();
		hmd_.UpdateBattery();
		hands_.Frame(hmd_.OriginHeight());
		controllers_.Frame(hmd_.OriginHeight());
		VREvent_t event;
		while (VRServerDriverHost()->PollNextEvent(&event, sizeof(event))) {
		}
	}

	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}

private:
	hands::Hands hands_;
	controllers::Controllers controllers_;
	Hmd hmd_;
};

Provider g_provider;

}  // namespace

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *interface_name, int *return_code)
{
	if (!strcmp(interface_name, IServerTrackedDeviceProvider_Version))
		return &g_provider;
	if (return_code)
		*return_code = VRInitError_Init_InterfaceNotFound;
	return nullptr;
}
