// driver_q3s: SteamVR HMD driver for the Quest 3S, first stage.
//
// It describes the panel to SteamVR so that vrcompositor drives it in direct mode through Vulkan
// (VK_KHR_display on Mesa's display code, Turnip on KGSL): one 1920x3664 display, both eyes stacked,
// each eye's image rotated by 270 degrees on the panel. The pose is fixed (head 1.6 m above the floor,
// looking ahead) until tracking exists (tasks 17 and 18). The lens model is a placeholder: no distortion,
// a 90 degree field of view per eye (task 31).
//
// vrcompositor 2.17.10 selects its direct-mode display by the size from GetWindowBounds (or a display named
// "Valve Corporation"), so the window bounds must be the panel's mode size.
//
// The OpenVR driver interface is C++ only.
#include <openvr_driver.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

using namespace vr;

namespace {

// The panel as scanned out: 1920 pixels across, 3664 down. Each eye gets one half (1920x1832 on the panel),
// which the user sees rotated: 1832 wide and 1920 high.
constexpr uint32_t kPanelWidth = 1920;
constexpr uint32_t kPanelHeight = 3664;
constexpr uint32_t kEyePanelHeight = kPanelHeight / 2;
constexpr uint32_t kEyeImageWidth = kEyePanelHeight;   // 1832, as seen by the user
constexpr uint32_t kEyeImageHeight = kPanelWidth;      // 1920
constexpr float kRefreshHz = 90.0f;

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
		*width = kEyeImageWidth;
		*height = kEyeImageHeight;
	}

	// Left eye in the upper half of the panel, right eye in the lower half (to be confirmed on the panel).
	void GetEyeOutputViewport(EVREye eye, uint32_t *x, uint32_t *y, uint32_t *width, uint32_t *height) override
	{
		*x = 0;
		*y = eye == Eye_Left ? 0 : kEyePanelHeight;
		*width = kPanelWidth;
		*height = kEyePanelHeight;
	}

	// Placeholder: 90 degrees across and up and down for each eye (tangent 1). Task 31 replaces it.
	void GetProjectionRaw(EVREye, float *left, float *right, float *top, float *bottom) override
	{
		*left = -1.0f;
		*right = 1.0f;
		*top = -1.0f;
		*bottom = 1.0f;
	}

	// (u, v) runs over the eye's viewport on the panel: u along its 1920-pixel width, v along its 1832-pixel
	// height. The eye image is rotated by 270 degrees there, so its horizontal axis runs along v, reversed, and
	// its vertical axis along u. No lens distortion yet: the same coordinates for the three colours.
	DistortionCoordinates_t ComputeDistortion(EVREye, float u, float v) override
	{
		DistortionCoordinates_t c;
		const float tu = 1.0f - v, tv = u;
		c.rfRed[0] = c.rfGreen[0] = c.rfBlue[0] = tu;
		c.rfRed[1] = c.rfGreen[1] = c.rfBlue[1] = tv;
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
		VRProperties()->SetFloatProperty(c, Prop_UserIpdMeters_Float, 0.063f);
		VRProperties()->SetFloatProperty(c, Prop_UserHeadToEyeDepthMeters_Float, 0.0f);
		// The backlight flashes after the frame has been scanned out: about one frame from vsync to photons
		// (placeholder until it is measured from Meta's backlight timing, task 31).
		VRProperties()->SetFloatProperty(c, Prop_SecondsFromVsyncToPhotons_Float, 1.0f / kRefreshHz);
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
		Log("q3s: HMD activated as device %u, display %ux%u at %.0f Hz\n", id_, kPanelWidth, kPanelHeight, kRefreshHz);
		return VRInitError_None;
	}

	void Deactivate() override { id_ = k_unTrackedDeviceIndexInvalid; }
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

	void UpdatePose()
	{
		if (id_ != k_unTrackedDeviceIndexInvalid) {
			DriverPose_t p = GetPose();
			VRServerDriverHost()->TrackedDevicePoseUpdated(id_, p, sizeof(p));
		}
	}

private:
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
