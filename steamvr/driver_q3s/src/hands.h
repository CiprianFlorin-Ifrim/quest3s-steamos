// hands.h: driver_q3s's two hand devices on Meta's hand tracking (task 33, docs/design/prd-33-hand-tracking.md).
// Included by driver_q3s.cpp inside its anonymous namespace, after Log().
//
// The bridge gives the hand region on request ('H', q3s_headregion.h); the tracker fills it while hands are on. Each
// hand becomes a SteamVR controller with the input profile q3s_hand: its pose is Meta's wrist (root) pose, a pinch
// is /input/trigger, and /input/skeleton/<side> carries a 31-bone OpenVR hand skeleton built on SteamVR's own
// reference hand (resources/skeletons/vr_glove_<side>_skeleton.glb, read at run time). Until the skeleton follows
// Meta's joint angles (33.3, the user's choice), it is the reference hand's open pose.
//
// Frames: Meta's hand bones lie along x, flex about z and spread about y; its rest skeleton (in the base's
// /system/etc/handtracking) has the left hand's fingers along +x with the index side at -z and the thumb at +y, and
// the right hand mirrored (every translation negated). SteamVR's reference hand has the fingers along +z with the
// index side at +y on both hands. So SteamVR's root frame in Meta's wrist frame is, as columns X, Y, Z:
//   left  (-y, -z, +x)    right  (-y, +z, -x)
// The wrist pose is taken in Meta's tracking space, as the head's (to confirm with a hand in view, prd-33 H1).

// Needs <cmath>, <cstdlib>, <cstring>, <mutex>, <vector>, <sys/mman.h> and q3s_headregion.h, included by driver_q3s.cpp.

namespace hands {

constexpr int kBones = 31;
constexpr const char *kSkeletonDir = "/opt/steamvr/resources/skeletons/";
constexpr float kPinchOn = 0.8f, kPinchOff = 0.6f;

struct Xf {
	float p[3];
	float q[4];   // x, y, z, w
};

inline void QMul(const float a[4], const float b[4], float o[4])
{
	const float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
	const float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
	const float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
	const float w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
	o[0] = x;
	o[1] = y;
	o[2] = z;
	o[3] = w;
}

inline void QRot(const float q[4], const float v[3], float o[3])
{
	const float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]), tz = 2 * (q[0] * v[1] - q[1] * v[0]);
	o[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
	o[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
	o[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

// A quaternion from a rotation matrix given by its columns (proper rotations only).
inline void QFromColumns(const float x[3], const float y[3], const float z[3], float q[4])
{
	const float m00 = x[0], m11 = y[1], m22 = z[2], tr = m00 + m11 + m22;
	if (tr > 0) {
		const float s = std::sqrt(tr + 1) * 2;
		q[3] = s / 4;
		q[0] = (y[2] - z[1]) / s;
		q[1] = (z[0] - x[2]) / s;
		q[2] = (x[1] - y[0]) / s;
	} else if (m00 > m11 && m00 > m22) {
		const float s = std::sqrt(1 + m00 - m11 - m22) * 2;
		q[3] = (y[2] - z[1]) / s;
		q[0] = s / 4;
		q[1] = (y[0] + x[1]) / s;
		q[2] = (z[0] + x[2]) / s;
	} else if (m11 > m22) {
		const float s = std::sqrt(1 + m11 - m00 - m22) * 2;
		q[3] = (z[0] - x[2]) / s;
		q[0] = (y[0] + x[1]) / s;
		q[1] = s / 4;
		q[2] = (z[1] + y[2]) / s;
	} else {
		const float s = std::sqrt(1 + m22 - m00 - m11) * 2;
		q[3] = (x[1] - y[0]) / s;
		q[0] = (z[0] + x[2]) / s;
		q[1] = (z[1] + y[2]) / s;
		q[2] = s / 4;
	}
}

// Reads floats after "key":[ in [b, e); returns the count read.
inline int ReadFloats(const char *b, const char *e, const char *key, float *out, int n)
{
	const size_t kl = strlen(key);
	for (const char *p = b; p + kl < e; p++) {
		if (memcmp(p, key, kl))
			continue;
		const char *s = (const char *)memchr(p + kl, '[', (size_t)(e - p - kl));
		if (!s)
			return 0;
		s++;
		int i = 0;
		for (; i < n && s < e; i++) {
			char *end = nullptr;
			out[i] = strtof(s, &end);
			if (end == s)
				break;
			s = end;
			while (s < e && (*s == ',' || *s == ' ' || *s == '\n' || *s == '\r' || *s == '\t'))
				s++;
		}
		return i;
	}
	return 0;
}

// SteamVR's reference hand skeleton: nodes 1 to 31 of the glb's scene (node 0 is the scene root) are OpenVR's 31
// hand bones in order, parent relative; the file stores lengths in hundredths of a metre.
inline bool LoadReference(bool left, Xf out[kBones])
{
	char path[256];
	snprintf(path, sizeof(path), "%svr_glove_%s_skeleton.glb", kSkeletonDir, left ? "left" : "right");
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	std::vector<char> d;
	char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		d.insert(d.end(), buf, buf + n);
	fclose(f);
	uint32_t magic = 0, json_len = 0, json_type = 0;
	if (d.size() < 20)
		return false;
	memcpy(&magic, d.data(), 4);
	memcpy(&json_len, d.data() + 12, 4);
	memcpy(&json_type, d.data() + 16, 4);
	if (magic != 0x46546c67u || json_type != 0x4e4f534au || 20 + (size_t)json_len > d.size())
		return false;
	const char *j = d.data() + 20, *je = j + json_len;
	// The top-level "nodes" array of objects (the scene's "nodes" is an array of indices).
	const char *nodes = nullptr;
	for (const char *p = j; p + 8 < je && !nodes; p++) {
		if (memcmp(p, "\"nodes\"", 7))
			continue;
		const char *a = (const char *)memchr(p + 7, '[', (size_t)(je - p - 7));
		const char *b = a ? a + 1 : je;
		while (b < je && (*b == ' ' || *b == '\n' || *b == '\r' || *b == '\t'))
			b++;
		if (b < je && *b == '{')
			nodes = a;
	}
	if (!nodes)
		return false;
	int index = -1, depth = 0;
	const char *obj = nullptr;
	for (const char *p = nodes + 1; p < je; p++) {
		if (*p == '{') {
			if (depth++ == 0) {
				obj = p;
				index++;
			}
		} else if (*p == '}') {
			if (--depth == 0 && index >= 1 && index <= kBones) {
				Xf &x = out[index - 1];
				x.p[0] = x.p[1] = x.p[2] = 0;
				x.q[0] = x.q[1] = x.q[2] = 0;
				x.q[3] = 1;
				ReadFloats(obj, p, "\"translation\"", x.p, 3);
				ReadFloats(obj, p, "\"rotation\"", x.q, 4);
				for (float &v : x.p)
					v *= 100.0f;
			}
		} else if (*p == ']' && depth == 0) {
			break;
		}
	}
	return index >= kBones;
}

class HandDevice : public ITrackedDeviceServerDriver {
public:
	explicit HandDevice(bool left) : left_(left)
	{
		pose_ = {};
		pose_.qWorldFromDriverRotation.w = pose_.qDriverFromHeadRotation.w = pose_.qRotation.w = 1.0;
		pose_.deviceIsConnected = true;
		pose_.result = TrackingResult_Running_OutOfRange;
		const float x[3] = { 0, -1, 0 }, y[3] = { 0, 0, left ? -1.0f : 1.0f }, z[3] = { left ? 1.0f : -1.0f, 0, 0 };
		QFromColumns(x, y, z, steam_in_meta_);
	}

	EVRInitError Activate(uint32_t id) override
	{
		id_ = id;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id);
		VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, left_ ? "Quest 3S hand (left)" : "Quest 3S hand (right)");
		VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "quest3s-steamos");
		VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "q3s");
		VRProperties()->SetStringProperty(c, Prop_SerialNumber_String, left_ ? "q3s-hand-left" : "q3s-hand-right");
		VRProperties()->SetInt32Property(c, Prop_ControllerRoleHint_Int32, left_ ? TrackedControllerRole_LeftHand : TrackedControllerRole_RightHand);
		VRProperties()->SetStringProperty(c, Prop_ControllerType_String, "q3s_hand");
		VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, "{q3s}/input/q3s_hand_profile.json");
		VRDriverInput()->CreateScalarComponent(c, "/input/trigger/value", &trigger_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
		VRDriverInput()->CreateBooleanComponent(c, "/input/trigger/click", &trigger_click_);
		VRDriverInput()->CreateScalarComponent(c, "/input/grip/value", &grip_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
		VRDriverInput()->CreateBooleanComponent(c, "/input/grip/click", &grip_click_);
		have_reference_ = LoadReference(left_, reference_);
		if (have_reference_)
			VRDriverInput()->CreateSkeletonComponent(c, left_ ? "/input/skeleton/left" : "/input/skeleton/right",
			                                         left_ ? "/skeleton/hand/left" : "/skeleton/hand/right", "/pose/raw",
			                                         VRSkeletalTracking_Partial, nullptr, 0, &skeleton_);
		Log("q3s: %s hand device %u, reference skeleton %s\n", left_ ? "left" : "right", id, have_reference_ ? "loaded" : "missing");
		return VRInitError_None;
	}

	void Deactivate() override { id_ = k_unTrackedDeviceIndexInvalid; }
	void EnterStandby() override {}
	void *GetComponent(const char *) override { return nullptr; }
	void DebugRequest(const char *, char *response, uint32_t size) override
	{
		if (size)
			response[0] = 0;
	}

	DriverPose_t GetPose() override
	{
		std::lock_guard<std::mutex> l(mu_);
		return pose_;
	}

	// One hand record of Meta's HandTrackingState (Q3S_HAND_SIZE bytes), or nullptr when the region is gone.
	void Update(const uint8_t *h, double origin_height)
	{
		if (id_ == k_unTrackedDeviceIndexInvalid)
			return;
		uint32_t status = 0;
		double t = 0;
		float q[4] = { 0, 0, 0, 1 }, p[3] = {}, pinch = -1, conf0 = -1;
		if (h) {
			memcpy(&status, h + Q3S_HAND_STATUS, 4);
			memcpy(&t, h + Q3S_HAND_TIME, 8);
			memcpy(q, h + Q3S_HAND_ROOT_ROTATION, sizeof(q));
			memcpy(p, h + Q3S_HAND_ROOT_POSITION, sizeof(p));
			memcpy(&pinch, h + Q3S_HAND_PINCH_CONFIDENCE, 4);
			memcpy(&conf0, h + Q3S_HAND_FINGER_CONFIDENCES, 4);
		}
		const float qn = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
		// Without a hand the tracker keeps the rest pose with time 0 and confidences -1 (status 4).
		const bool tracked = h && t != 0 && (conf0 >= 0 || pinch >= 0) && qn > 0.5f && qn < 1.5f;
		if (tracked != tracked_ || (h && status != status_)) {
			Log("q3s: %s hand %s (status %u, time %.3f, confidence %.2f, pinch %.2f, root %.3f %.3f %.3f)\n", left_ ? "left" : "right",
			    tracked ? "tracked" : "not tracked", status, t, conf0, pinch, p[0], p[1], p[2]);
			tracked_ = tracked;
			status_ = status;
		}
		DriverPose_t pose;
		{
			std::lock_guard<std::mutex> l(mu_);
			pose_.vecWorldFromDriverTranslation[1] = origin_height;
			pose_.poseIsValid = tracked;
			pose_.result = tracked ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
			if (tracked) {
				float d[4];
				QMul(q, steam_in_meta_, d);
				pose_.qRotation.x = d[0];
				pose_.qRotation.y = d[1];
				pose_.qRotation.z = d[2];
				pose_.qRotation.w = d[3];
				for (int i = 0; i < 3; i++)
					pose_.vecPosition[i] = p[i];
			}
			pose = pose_;
		}
		VRServerDriverHost()->TrackedDevicePoseUpdated(id_, pose, sizeof(pose));
		const float v = tracked && pinch > 0 ? std::fmin(pinch, 1.0f) : 0.0f;
		pinched_ = pinched_ ? v > kPinchOff : v > kPinchOn;
		VRDriverInput()->UpdateScalarComponent(trigger_value_, v, 0);
		VRDriverInput()->UpdateBooleanComponent(trigger_click_, pinched_, 0);
		if (have_reference_ && tracked)
			UpdateSkeleton();
	}

private:
	void UpdateSkeleton()
	{
		VRBoneTransform_t bones[kBones];
		for (int i = 0; i < kBones; i++) {
			const Xf &x = reference_[i];
			bones[i].position = { x.p[0], x.p[1], x.p[2], 1.0f };
			bones[i].orientation = { x.q[3], x.q[0], x.q[1], x.q[2] };
		}
		VRDriverInput()->UpdateSkeletonComponent(skeleton_, VRSkeletalMotionRange_WithoutController, bones, kBones);
		VRDriverInput()->UpdateSkeletonComponent(skeleton_, VRSkeletalMotionRange_WithController, bones, kBones);
	}

	const bool left_;
	uint32_t id_ = k_unTrackedDeviceIndexInvalid;
	std::mutex mu_;
	DriverPose_t pose_;
	float steam_in_meta_[4];
	VRInputComponentHandle_t trigger_value_ = k_ulInvalidInputComponentHandle, trigger_click_ = k_ulInvalidInputComponentHandle;
	VRInputComponentHandle_t grip_value_ = k_ulInvalidInputComponentHandle, grip_click_ = k_ulInvalidInputComponentHandle;
	VRInputComponentHandle_t skeleton_ = k_ulInvalidInputComponentHandle;
	Xf reference_[kBones];
	bool have_reference_ = false, tracked_ = false, pinched_ = false;
	uint32_t status_ = 0;
};

// The hand region from the bridge (attached and released by the tracking thread) and the two devices (added and
// updated on vrserver's frame).
class Hands {
public:
	void Attach(int fd, const q3s_region_msg &m)
	{
		std::lock_guard<std::mutex> l(mu_);
		Release();
		void *map = mmap(nullptr, m.map_size, PROT_READ, MAP_SHARED, fd, 0);
		close(fd);
		if (map == MAP_FAILED) {
			Log("q3s: hand region: mmap failed\n");
			return;
		}
		map_ = (const uint8_t *)map;
		map_size_ = m.map_size;
		data_ = map_ + m.data_offset;
		Log("q3s: hand region from the bridge: %u bytes, data at %u\n", m.map_size, m.data_offset);
	}

	void Detach()
	{
		std::lock_guard<std::mutex> l(mu_);
		Release();
	}

	void Frame(double origin_height)
	{
		std::lock_guard<std::mutex> l(mu_);
		if (data_ && !added_) {
			added_ = true;
			VRServerDriverHost()->TrackedDeviceAdded("q3s-hand-left", TrackedDeviceClass_Controller, &left_);
			VRServerDriverHost()->TrackedDeviceAdded("q3s-hand-right", TrackedDeviceClass_Controller, &right_);
		}
		if (!added_)
			return;
		if (data_) {
			q3s_read_latest(data_ + Q3S_HAND_SEQ_OFFSET, Q3S_HAND_STATE_OFFSET - Q3S_HAND_SEQ_OFFSET, Q3S_HAND_STATE_SIZE, state_);
			left_.Update(state_, origin_height);
			right_.Update(state_ + Q3S_HAND_SIZE, origin_height);
		} else {
			left_.Update(nullptr, origin_height);
			right_.Update(nullptr, origin_height);
		}
	}

private:
	void Release()
	{
		if (map_)
			munmap((void *)map_, map_size_);
		map_ = data_ = nullptr;
	}

	std::mutex mu_;
	const uint8_t *map_ = nullptr, *data_ = nullptr;
	uint32_t map_size_ = 0;
	bool added_ = false;
	uint8_t state_[Q3S_HAND_STATE_SIZE];
	HandDevice left_{ true }, right_{ false };
};

}  // namespace hands
