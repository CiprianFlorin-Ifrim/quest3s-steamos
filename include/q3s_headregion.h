/* q3s_headregion.h: the hand-off of Meta's head tracking region from q3s-trackbridge (in the Android base) to
 * driver_q3s (in SteamVR's vrserver), and the layout of that region. Shared by both; C and C++.
 *
 * Hand-off: the bridge listens on the abstract Unix socket "\0q3s-trackbridge" (SOCK_SEQPACKET). It accepts only
 * peers whose uid is 0 or 1000, and sends each one message, struct q3s_region_msg, with the region's file
 * descriptor attached (SCM_RIGHTS). The connection stays open; when it closes, the region may be gone (the bridge
 * or Meta's tracker stopped), and the driver connects again for a new descriptor. The driver maps the region read
 * only. Nothing copies poses: Meta's tracker writes them into the region, and the driver reads them there.
 *
 * Presence: after the region message, the bridge sends struct q3s_presence_msg (no descriptor) each time the
 * headset is put on or taken off, as Horizon decides it on the Quest 3S: Meta's sensor service's proximity state
 * (PROX_ON and PROX_OFF) and Meta's activity monitor (idle when the headset lies still, active when it moves
 * again), and once at connect when the state is known. The driver sets SteamVR's /proximity from it. Without a presence
 * message (no sensor service, or the bridge is gone) the driver reports the headset as worn.
 *
 * Floor: the bridge also sends struct q3s_floor_msg (no descriptor) at connect and each time the tracker's floor
 * estimate becomes valid, becomes invalid or moves by 1 cm or more. The estimate comes from Meta's tracking
 * environment region (oculus.internal.ITrackingEnvironment, 32 bytes: u32 sequence, u32 sequence copy, then
 * double-buffered u32 state[2], u32 counter[2], f32 floor[2]; read with q3s_read_latest at offset 0x18, size 4).
 * The floor is the height of the floor in tracking space (y up, the origin where tracking started): NaN until the
 * headset is worn (0 before the tracker first fills it), then for example -0.76 m when tracking started at desk height
 * (task 45, prd-45). The bridge counts a floor 10 cm to 3 m below the origin as valid.
 *
 * Hands: a driver that uses hands writes the byte 'H' to the connection. The bridge answers with a second struct
 * q3s_region_msg, type 6 (HAND_TRACKER), with the hand region's descriptor (when the tracker gives one), and asks
 * Meta's fidelity service for hands (FEATURE_HANDS at HIGH, which also switches the tracking cameras to the hands
 * mode) while at least one connected driver has asked; it turns hands off when the last of them leaves. Nothing is
 * sent unasked: a driver without hand support takes any message it does not know for a lost connection. Hand region layout (task 33, prd-33), offsets from the data start
 * (7008 bytes): u32 sequence at 0x18 and u32 index at 0x1c (read as the head's seqlock), then HandTrackingState[2],
 * 0xd78 each, from 0x20. In a state: the left hand at 0, the right at 0x248, each:
 *   0x000 u32 status; 0x008 f64 time and 0x010 f64 output time (s); 0x018 f32[4] root rotation (x, y, z, w);
 *   0x028 f32[3] root position (m); 0x034 f32[22] joint angles; 0x08c f32[19][4] bone rotations (x, y, z, w);
 *   0x1c0 f32[5] finger confidences; 0x1d4 f32[5] pinch finger occlusion; 0x1e8 f32 pinch confidence;
 *   0x1f0 u32 tracked version; 0x1f4 f32[21] landmark sigmas.
 * and at 0xc60 i8[2][21] visibility predictions (value / 100).
 * Hand skeleton: a driver that writes 'S' gets one more struct q3s_region_msg, type 0x101, with a read-only descriptor
 * of Meta's rest hand skeletons (/system/etc/handtracking/runtime/common/defaultfbx_restSkeletons.msgpack in the base,
 * MessagePack: [left, right], each {"bones": 19 x {"r": x y z w, "t": mm}, "joints", "jalimits"}); map_size and
 * data_size are its size, data_offset 0. The file stays in the base; nothing of it is copied into this project.
 * Controllers: a driver that writes 'C' gets one more struct q3s_region_msg, type 3 (CONTROLLER), with the controller
 * region's descriptor (14208 data bytes; layout in steamvr/driver_q3s/src/controllers.h and prd-17).
 *
 * Region layout, from Meta's reader libheadtracker.oculus.so (HEAD_TRACKER, 5552 bytes of data at offset 16 of
 * an ashmem region of 5568 bytes on firmware v71); offsets from the data start:
 *   0x0000  u32 sequence, u32 sequence copy        seqlock of the newest state
 *   0x0008  HeadTrackingStateV5[2], 0xa0 each       the newest state, double buffered
 *   0x0148  history (Meta's reader interpolates in it; not used here)
 *   0x15a0  u32 sequence, u32 sequence copy, i32[2] seqlock of the tracking status
 * Read rule: s = sequence copy; copy state[s & 1]; if sequence == s, done; else copy state[~sequence & 1] and
 * check again.
 *
 * HeadTrackingStateV5 (0xa0 bytes), checked against Meta's libposeprediction and live data:
 *   0x00 u8  valid
 *   0x10 f32[4] orientation quaternion (x, y, z, w), head to tracking space
 *   0x20 f32[3] position (m), tracking space: y up (the origin is where tracking started)
 *   0x2c f32[3] angular velocity (rad/s), head frame (Meta extrapolates q * exp(w dt))
 *   0x38 f32[3] linear velocity (m/s), tracking space
 *   0x44 f32[3] angular acceleration (rad/s^2), head frame
 *   0x50 f32[3] linear acceleration (m/s^2), tracking space
 *   0x60 i64 time (ns) on the clock named in the message
 *   0x80 f32[4] reference quaternion
 */
#ifndef Q3S_HEADREGION_H
#define Q3S_HEADREGION_H

#include <stdint.h>

#define Q3S_REGION_SOCKET "q3s-trackbridge" /* abstract name: a leading NUL byte, then these bytes */
#define Q3S_REGION_MAGIC 0x52533351u        /* "Q3SR" */
#define Q3S_REGION_VERSION 1u

struct q3s_region_msg {
	uint32_t magic;       /* Q3S_REGION_MAGIC */
	uint32_t version;     /* Q3S_REGION_VERSION */
	uint32_t type;        /* Meta's SharedMemoryType: 7 HEAD_TRACKER */
	uint32_t map_size;    /* bytes to map from offset 0 */
	uint32_t data_offset; /* the data start inside the mapping */
	uint32_t data_size;   /* 5552 for HEAD_TRACKER */
	int32_t clock_id;     /* the clock of the state times: CLOCK_MONOTONIC (1) or CLOCK_BOOTTIME (7) */
	uint32_t reserved;
};

#define Q3S_PRESENCE_MAGIC 0x50533351u      /* "Q3SP" */

struct q3s_presence_msg {
	uint32_t magic; /* Q3S_PRESENCE_MAGIC */
	uint32_t worn;  /* 1 when the headset is worn, 0 when it is not */
	int64_t time;   /* CLOCK_MONOTONIC (ns) when the bridge received the event */
};

#define Q3S_FLOOR_MAGIC 0x46533351u         /* "Q3SF" */
#define Q3S_ENV_FLOOR_OFFSET 0x18u

struct q3s_floor_msg {
	uint32_t magic;  /* Q3S_FLOOR_MAGIC */
	uint32_t valid;  /* 1 when floor holds the tracker's estimate */
	float floor;     /* floor height in tracking space (m), negative: below where tracking started */
	uint32_t reserved;
	int64_t time;    /* CLOCK_MONOTONIC (ns) when the bridge read it */
};

#define Q3S_HEAD_DATA_SIZE 5552u
#define Q3S_HAND_DATA_SIZE 7008u
#define Q3S_HAND_SEQ_OFFSET 0x18u      /* u32 sequence, then u32 index */
#define Q3S_HAND_STATE_OFFSET 0x20u
#define Q3S_HAND_STATE_SIZE 0xd78u
#define Q3S_HAND_SIZE 0x248u
#define Q3S_HAND_STATUS 0x000u
#define Q3S_HAND_TIME 0x008u
#define Q3S_HAND_ROOT_ROTATION 0x018u
#define Q3S_HAND_ROOT_POSITION 0x028u
#define Q3S_HAND_JOINT_ANGLES 0x034u
#define Q3S_HAND_BONE_ROTATIONS 0x08cu
#define Q3S_HAND_BONES 19
#define Q3S_HAND_FINGER_CONFIDENCES 0x1c0u
#define Q3S_HAND_PINCH_CONFIDENCE 0x1e8u
#define Q3S_HAND_VERSION 0x1f0u
#define Q3S_HAND_REQUEST 'H'           /* written by a driver that wants hands */
#define Q3S_SKELETON_REQUEST 'S'       /* written by a driver that wants Meta's rest hand skeleton file */
#define Q3S_SKELETON_TYPE 0x101u       /* the q3s_region_msg type of the answer */
#define Q3S_CONTROLLER_REQUEST 'C'     /* written by a driver that wants the controller region */
#define Q3S_CONTROLLER_DATA_SIZE 14208u
#define Q3S_HEAD_STATE_OFFSET 0x0008u
#define Q3S_HEAD_STATUS_OFFSET 0x15a0u
#define Q3S_HTS_SIZE 0xa0u

#define Q3S_HTS_VALID 0x00u
#define Q3S_HTS_ORIENTATION 0x10u
#define Q3S_HTS_POSITION 0x20u
#define Q3S_HTS_ANGULAR_VELOCITY 0x2cu
#define Q3S_HTS_LINEAR_VELOCITY 0x38u
#define Q3S_HTS_ANGULAR_ACCELERATION 0x44u
#define Q3S_HTS_LINEAR_ACCELERATION 0x50u
#define Q3S_HTS_TIME 0x60u

/* Meta's seqlock read of a double-buffered value; returns the sequence of the copy read. */
static inline uint32_t q3s_read_latest(const volatile uint8_t *base, uint32_t value_offset, uint32_t size, void *out)
{
	uint8_t *o = (uint8_t *)out;
	uint32_t s = __atomic_load_n((const uint32_t *)(base + 4), __ATOMIC_ACQUIRE);
	for (;;) {
		const volatile uint8_t *src = base + value_offset + (s & 1) * size;
		for (uint32_t i = 0; i < size; i++) o[i] = src[i];
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint32_t now = __atomic_load_n((const uint32_t *)base, __ATOMIC_ACQUIRE);
		if (now == s) return s;
		src = base + value_offset + (~now & 1) * size;
		for (uint32_t i = 0; i < size; i++) o[i] = src[i];
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		s = __atomic_load_n((const uint32_t *)base, __ATOMIC_ACQUIRE);
		if (s == now) return s;
	}
}

#endif
