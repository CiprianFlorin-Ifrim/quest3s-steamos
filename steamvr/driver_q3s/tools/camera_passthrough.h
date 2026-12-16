// camera_passthrough.h: SteamVR's internal camera passthrough interface "IVRCameraPassthroughInternal_001", as read
// from the SteamVR 2.17.10 binaries of the Steam Frame image (task 49.2d, docs/design/prd-49-passthrough.md).
//
// Not in Valve's OpenVR SDK. The declaration below is ours: slot order, arguments and layouts come from the client
// side in vrclient.so (class CVRCameraPassthroughInternal), the Frame's writer (XRService) and the compositor's reader.
// The writer (q3s-passthrough here, XRService on the Frame) is an OpenVR client of type VRApplication_RoomView that
// sets up shared camera frames (dma-bufs) and publishes each frame pair with its metadata; vrcompositor reads them
// from the shared state "VR_CameraPassthroughState" for the room view.
#ifndef Q3S_CAMERA_PASSTHROUGH_H
#define Q3S_CAMERA_PASSTHROUGH_H

#include "openvr.h"
#include <cstddef>
#include <cstdint>

namespace q3s {

static const char *const kCameraPassthroughVersion = "IVRCameraPassthroughInternal_001";

// Results of the interface's calls.
enum PassthroughResult : int {
	PT_Ok = 0,
	PT_BadArgument = 1,
	PT_NoGraphicsDevice = 2,   // SetGraphicsDevice not called, or not Vulkan
	PT_NotSetUp = 3,           // the camera type has no shared frames
	PT_SetupFailed = 4,
};

// Camera types: each has its own region in the shared state. The Frame's XRService uses 1 for the colour pair.
// vrcompositor starts its tracked camera only when type 0 has shared frames too (0x15f938: type 0 ready, or type 1
// ready and the room view byte set, and the second test runs only after the start succeeded).
enum PassthroughCameraType : int {
	PT_CameraTracking = 0,
	PT_CameraPassthrough = 1,
};

static const uint32_t kPassthroughMaxBuffers = 16;   // per camera
static const uint32_t kPassthroughCameras = 2;

// Buffer status words (GetFrameStatuses): written by both sides under the state's mutex.
enum PassthroughBufferStatus : uint32_t {
	PT_BufferFree = 0,
	PT_BufferPublished = 1,   // PublishFrame: the newest frame of its camera
	PT_BufferInUse = 2,       // the compositor holds it; the writer must not touch it
};

// SetGraphicsDevice's argument: the writer's Vulkan device (type 2 = vr::TextureType_Vulkan).
struct PassthroughGraphicsDevice {
	uint32_t type;
	uint32_t pad;
	const vr::VRVulkanDevice_t *device;
};

// SetupSharedCameraFrames' description (0x38 bytes); the shared state keeps it for the reader.
struct PassthroughSetup {
	uint32_t buffer_count;     // per camera, 1 to 16
	uint32_t width, height;    // image size in pixels
	uint8_t flag;              // 1 in XRService's call
	uint8_t pad[3];
	uint8_t zero[0x1c];
	uint32_t zero2c;
	uint32_t lut_width, lut_height;   // spline distortion lookup size: 101 x 101 in XRService
};
static_assert(sizeof(PassthroughSetup) == 0x38, "PassthroughSetup layout");

// Per-frame metadata of one camera (0xf8 bytes), written with SetFrameMetadata before PublishFrame.
struct PassthroughFrameMeta {
	double time;                  // 0x00 frame time (s)
	double time2;                 // 0x08 a second time (XRService: per camera)
	float intrinsics[4];          // 0x10 fx, fy, cx, cy (pixels)
	float kb[4];                  // 0x20 Kannala-Brandt k1..k4; all |k| < 1e-10 means no distortion
	float m30[12];                // 0x30 3x4, row major: the reader inverts it as a rigid transform
	float m60[12];                // 0x60 3x4, per camera
	float m90[12];                // 0x90 3x4, the reader keeps camera 0's (a pose shared by the pair)
	uint8_t flag_c0;              // 0xc0 0 for the passthrough type in XRService
	uint8_t pad_c1[3];
	uint32_t transfer;            // 0xc4 transfer function
	float gamma;                  // 0xc8 1/2.2 for the sRGB case, else 1
	float valid[4];               // 0xcc the image area the room view samples: u min, v min, u max, v max, normalised
	                              // to the image size; vrcompositor's reprojection shader draws black outside it
	                              // (CTrackedCamera copies it to the uniforms _m15/_m16; zeros: a black room view)
	float gain;                   // 0xdc sensor gain normalised to 0..1
	uint8_t has_lut;              // 0xe0 a spline lookup image is set
	uint8_t pad_e1[3];
	float lut_sampling_scale[2];  // 0xe4
	float lut_shift_scale[2];     // 0xec
	uint8_t pad_f4[4];
};
static_assert(sizeof(PassthroughFrameMeta) == 0xf8, "PassthroughFrameMeta layout");

// State bytes +2..+6 (GetQuality reads them, SetQuality writes them). vrcompositor copies them into its tracked
// camera in its per-frame update (0x15fd08); GetQuality returns whether +2 is set, and the compositor asks for camera frames
// (consumer flag) only when +4 is set (0x15fd50 to 0x15f938). Checked live: neither byte alone starts the frames.
struct PassthroughQuality {
	uint8_t enabled;              // state +2
	uint8_t unknown3;             // state +3
	uint8_t compositor_room_view; // state +4
	uint8_t unknown5;             // state +5
	uint8_t unknown6;             // state +6
	uint8_t pad[3];
};

// Spline distortion image of one eye (GetSplineImage), in the writer's Vulkan device.
struct PassthroughSplineImage {
	uint64_t a, b;
	uint32_t c, d, e, f;
	uint8_t g, h, i;
	uint8_t pad[5];
};

class IVRCameraPassthroughInternal {
public:
	virtual int SetGraphicsDevice(const PassthroughGraphicsDevice *device) = 0;                               // 0
	virtual int SetupSharedCameraFrames(int type, const PassthroughSetup *setup,
	                                    const vr::DmabufAttributes_t *buffers /* [2][16] */) = 0;              // 1
	virtual int IsConsumerActive(int type, bool *active) = 0;                                                  // 2
	virtual int GetFrameStatuses(int type, uint32_t camera, uint32_t *status, uint32_t bytes) = 0;           // 3
	virtual int PublishFrame(int type, uint32_t camera, uint32_t buffer) = 0;                                 // 4
	virtual int SetFrameMetadata(int type, uint32_t camera, uint32_t buffer, const PassthroughFrameMeta *) = 0; // 5
	virtual int GetSplineImage(int type, uint32_t eye, PassthroughSplineImage *image) = 0;                    // 6
	virtual int GetStateByte0(bool *value) = 0;                                                                // 7
	virtual void SetStateByte0(bool value) = 0;                                                                // 8
	virtual bool GetQuality(PassthroughQuality *quality) = 0;                                                  // 9
	virtual void SetQuality(const PassthroughQuality *quality) = 0;                                            // 10
	virtual bool GetStateByte1() = 0;                                                                          // 11
	virtual void SetStateByte1(bool value) = 0;                                                                // 12
	virtual int GetQualityLevel(uint32_t *level) = 0;                                                          // 13
	virtual void ReleaseSharedFrames() = 0;                                                                    // 14
	virtual void Reserved15() = 0;                                                                             // 15
	virtual void GetEntries(double *time, uint32_t *count, void *entries, size_t bytes) = 0;                  // 16
};

}  // namespace q3s

#endif
