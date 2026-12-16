// q3s_camera.h: the protocol between q3s-cambridge (Android base) and its SteamOS client (driver_q3s) on the abstract
// socket @q3s-camera (SOCK_SEQPACKET), task 49.2 (docs/design/prd-49-passthrough.md). C and C++, both ends arm64.
#ifndef Q3S_CAMERA_H
#define Q3S_CAMERA_H
#include <stdint.h>

#define Q3S_CAMERA_SOCKET "q3s-camera"
#define Q3S_CAM_VERSION 1
#define Q3S_CAM_MAX_BUFFERS 16

// First message, with SCM_RIGHTS: nbuffers file descriptors for camera 0, then nbuffers for camera 1. Each buffer is
// a Qualcomm gralloc buffer of size bytes, format 0x113 (NV12: a Y plane of width x height bytes, stride = width,
// then interleaved Cb Cr at half resolution); the image is the top-left visible_width x visible_height.
struct q3s_cam_config {
	uint32_t version;
	uint32_t ncams;             // 2: the colour pair
	uint32_t camera_id[2];      // Meta's camera ids (4 and 5)
	uint32_t nbuffers;          // per camera
	uint32_t width, height;     // allocated
	uint32_t visible_width, visible_height;
	uint32_t format;
	uint32_t size;              // bytes per buffer
};

// Then one message per frame pair. The service fills each camera's buffers in turn, so a buffer is refilled about
// nbuffers frames after its message (180 ms at 50 Hz with 9 buffers): read it well before that.
struct q3s_cam_frame {
	uint64_t sequence;
	uint32_t buffer[2];         // buffer index per camera
	double exposure_s[2];
	double gain[2];
	int64_t timestamp_ns[2];    // boot clock (CLOCK_BOOTTIME), start of exposure
};

#endif
