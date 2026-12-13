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
// the first state the pose is fixed (head 1.6 m above the floor, looking ahead); when states stop, the last pose
// stays, marked out of range, until the bridge is back.
//
// vrcompositor 2.17.10 selects its direct-mode display by the size from GetWindowBounds (or a display named
// "Valve Corporation"), so the window bounds must be the panel's mode size.
//
// The OpenVR driver interface is C++ only.
#include <openvr_driver.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "q3s_headregion.h"

using namespace vr;

namespace {

// The panel as scanned out: 1920 pixels across, 3664 down. Each eye gets one half (1920x1832 on the panel),
// which the user sees rotated: 1832 wide and 1920 high.
constexpr uint32_t kPanelWidth = 1920;
constexpr uint32_t kPanelHeight = 3664;
constexpr uint32_t kEyePanelHeight = kPanelHeight / 2;
constexpr float kRefreshHz = 90.0f;

// Lens: Meta's model for the Quest 3S (device code 0x112, "panther"), as firmware v71 builds it: the HMD
// configuration in libvrapiimpl.so (VrDriver.apk, function 0x51ed54) and the runtime's mesh builder in
// libvrruntimeservice.so (function 0x652420). Our evaluation equals the runtime's mesh in every vertex of both eyes
// within 5e-6 tangent units (prd-31, check L1).
//   For a point P on an eye's panel (metres from the eye panel's centre, x right and y up, as the user sees it):
//   tan = (P + lensToScreen) / kMetersPerTan * CatmullRom10(r2), r2 = |(P + lensToScreen) / kMetersPerTan|^2
//   lensToScreen = (-+(kLensX - iad/2), kLensY) for the left and right eye, iad the IPD stop (58, 63, 68 mm).
//   Colour: the screen-space radial correction of Meta's display engine and runtime (vendor.display.cac_*, the
//   runtime's POST_PROCESS_CAC): red is shown from c + (P - c) / 1.006, blue from c + (P - c) / 0.990, around the
//   lens axis c.
namespace lens {
constexpr float kK[11] = { 1.0f, 1.0374f, 1.081f, 1.133f, 1.197f, 1.2754f, 1.3771f, 1.5133f, 1.7018f, 1.9732f, 2.3f };
constexpr float kMetersPerTan = 0.0389f;              // MetersPerTanAngleAtCenter; MaxR 1
constexpr float kEyeWidth = 0.06018085f, kEyeHeight = 0.063072f;   // one eye's panel area, 1832 x 1920 pixels
constexpr float kLensX = 0.03170042f, kLensY = -0.0012483f;
constexpr float kScaleRed = 1.006f, kScaleBlue = 0.990f;
constexpr uint32_t kTextureWidth = 1680, kTextureHeight = 1760;   // Meta's recommended eye buffer
constexpr int32_t kMeshResolution = 193;   // vrcompositor's sampling of ComputeDistortion: under 0.3 texture pixels
// Field of view per IPD stop, degrees: up, down, outer (away from the nose), inner.
struct Fov { float iad, up, down, outer, inner; };
constexpr Fov kStops[3] = { { 0.058f, 48, 50, 52, 42 }, { 0.063f, 48, 50, 49, 45 }, { 0.068f, 48, 50, 43, 45 } };
// Until task 32 reads the IPD slider, the middle stop.
constexpr const Fov &kStop = kStops[1];

float CatmullRom10(float r2)
{
	const float f = 10.0f * r2;
	const int k = f < 0 ? 0 : f > 10 ? 10 : (int)f;
	const float t = f - (float)k;
	float p0, m0, p1, m1;
	if (k == 0) { p0 = 1.0f; m0 = kK[1] - kK[0]; p1 = kK[1]; m1 = 0.5f * (kK[2] - kK[0]); }
	else if (k <= 8) { p0 = kK[k]; m0 = 0.5f * (kK[k + 1] - kK[k - 1]); p1 = kK[k + 1]; m1 = 0.5f * (kK[k + 2] - kK[k]); }
	else if (k == 9) { p0 = kK[9]; m0 = 0.5f * (kK[10] - kK[8]); p1 = kK[10]; m1 = kK[10] - kK[9]; }
	else { p0 = kK[10]; m0 = kK[10] - kK[9]; p1 = p0 + m0; m1 = m0; }   // beyond the table: straight on
	const float omt = 1.0f - t;
	return (p0 * (1.0f + 2.0f * t) + m0 * t) * omt * omt + (p1 * (1.0f + 2.0f * omt) - m1 * omt) * t * t;
}

// The eye's projection: tangents of left, right, top (negative) and bottom.
void Projection(EVREye eye, float *left, float *right, float *top, float *bottom)
{
	const float outer = std::tan(kStop.outer * (float)M_PI / 180.0f), inner = std::tan(kStop.inner * (float)M_PI / 180.0f);
	*left = -(eye == Eye_Left ? outer : inner);
	*right = eye == Eye_Left ? inner : outer;
	*top = -std::tan(kStop.up * (float)M_PI / 180.0f);
	*bottom = std::tan(kStop.down * (float)M_PI / 180.0f);
}

// Panel point (px, py) to the eye texture's coordinates (0..1, origin top left), through the lens.
void ToTexture(EVREye eye, float px, float py, float out[2])
{
	const float lx = (eye == Eye_Left ? -1.0f : 1.0f) * (kLensX - 0.5f * kStop.iad);
	const float x = (px + lx) / kMetersPerTan, y = (py + kLensY) / kMetersPerTan;
	const float s = CatmullRom10(x * x + y * y);
	float l, r, t, b;
	Projection(eye, &l, &r, &t, &b);
	out[0] = (x * s - l) / (r - l);
	out[1] = (-y * s - t) / (b - t);
}
}  // namespace lens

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
constexpr double kOriginHeight = 1.6;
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

	// (u, v) runs over the eye's viewport on the panel: u along its 1920-pixel width, v along its 1832-pixel
	// height. The eye image is rotated by 270 degrees there, so the user's horizontal axis runs along v, reversed,
	// and the vertical axis (downward) along u.
	DistortionCoordinates_t ComputeDistortion(EVREye eye, float u, float v) override
	{
		const float px = (0.5f - v) * lens::kEyeWidth, py = (0.5f - u) * lens::kEyeHeight;
		// The lens axis on the panel, the centre of the colour correction
		const float cx = -(eye == Eye_Left ? -1.0f : 1.0f) * (lens::kLensX - 0.5f * lens::kStop.iad), cy = -lens::kLensY;
		DistortionCoordinates_t c;
		lens::ToTexture(eye, px, py, c.rfGreen);
		lens::ToTexture(eye, cx + (px - cx) / lens::kScaleRed, cy + (py - cy) / lens::kScaleRed, c.rfRed);
		lens::ToTexture(eye, cx + (px - cx) / lens::kScaleBlue, cy + (py - cy) / lens::kScaleBlue, c.rfBlue);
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
		// unless a proximity sensor says that the headset is worn. The pose is fixed, so report the sensor,
		// held at "worn" until the Quest's own proximity sensor is read (as driver_cv does for the Frame).
		VRProperties()->SetBoolProperty(c, Prop_ContainsProximitySensor_Bool, true);
		if (VRDriverInput()->CreateBooleanComponent(c, "/proximity", &proximity_) == VRInputError_None)
			VRDriverInput()->UpdateBooleanComponent(proximity_, true, 0.0);
		else
			Log("q3s: could not create the /proximity input\n");
		VRProperties()->SetBoolProperty(c, Prop_WillDriftInYaw_Bool, false);
		Log("q3s: HMD activated as device %u, display %ux%u at %.0f Hz\n", id_, kPanelWidth, kPanelHeight, kRefreshHz);
		running_ = true;
		thread_ = std::thread([this] { TrackingThread(); });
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

	// The fixed pose before the first tracked state.
	DriverPose_t GetPose() override
	{
		DriverPose_t p = {};
		p.poseIsValid = true;
		p.result = TrackingResult_Running_OK;
		p.deviceIsConnected = true;
		p.qWorldFromDriverRotation.w = 1.0;
		p.qDriverFromHeadRotation.w = 1.0;
		p.qRotation.w = 1.0;
		p.vecPosition[1] = 1.6;
		return p;
	}

	// Called on each vrserver frame: only the fixed pose, until the tracking thread has a state.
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
		VRProperties()->SetFloatProperty(c, Prop_SecondsFromVsyncToPhotons_Float, (float)t.mean);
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
	}

	static double Now(clockid_t clock)
	{
		timespec t;
		clock_gettime(clock, &t);
		return t.tv_sec + t.tv_nsec * 1e-9;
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
		p.vecWorldFromDriverTranslation[1] = kOriginHeight;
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
		// Statistics, logged after 10 s and then once a minute: states reported, states skipped, mean age.
		uint64_t pushed = 0, skipped = 0;
		double age_sum = 0, report_at = 0, report_start = 0;
		while (running_) {
			if (sock < 0) {
				sock = Connect(&map, &data, &msg);
				if (sock < 0) {
					for (int i = 0; i < 10 && running_; i++)
						usleep(100 * 1000);
					continue;
				}
				Log("q3s: head region from the bridge: %u bytes, data at %u, clock %d\n", msg.map_size, msg.data_offset, msg.clock_id);
				last_seq = 0;
				last_time = 0;
				last_new = report_start = Now(msg.clock_id);
				report_at = report_start + 10;
				pushed = skipped = 0;
				age_sum = 0;
			}
			// The bridge never writes after the first message: input or a hang-up means it is gone.
			pollfd pf = { sock, POLLIN, 0 };
			if (poll(&pf, 1, 0) == 1) {
				Log("q3s: the bridge closed its connection; head region released\n");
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
	}

	std::atomic<bool> running_{false}, tracked_{false};
	std::thread thread_;
	timing::Panel panel_ = {};       // the last panel timing given to SteamVR (vrserver's thread only)
	double next_timing_ = 0, next_timing_log_ = 0;
	bool timing_failed_ = false;
	uint32_t id_ = k_unTrackedDeviceIndexInvalid;
	VRInputComponentHandle_t proximity_ = k_ulInvalidInputComponentHandle;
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
		return VRInitError_None;
	}

	void Cleanup() override { VR_CLEANUP_SERVER_DRIVER_CONTEXT(); }
	const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }

	void RunFrame() override
	{
		hmd_.UpdatePose();
		hmd_.UpdateTiming();
		VREvent_t event;
		while (VRServerDriverHost()->PollNextEvent(&event, sizeof(event))) {
		}
	}

	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}

private:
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
