// hands.h: driver_q3s's two hand devices on Meta's hand tracking (task 33, docs/design/prd-33-hand-tracking.md).
// Included by driver_q3s.cpp inside its anonymous namespace, after Log().
//
// The bridge gives the hand region on request ('H', q3s_headregion.h); the tracker fills it while hands are on. Each
// hand becomes a SteamVR controller with the input profile q3s_hand: its pose is Meta's wrist (root) pose, a pinch
// is /input/trigger, and /input/skeleton/<side> carries a 31-bone OpenVR hand skeleton built on SteamVR's own
// reference hand (resources/skeletons/vr_glove_<side>_skeleton.glb, read at run time), retargeted from Meta's hand
// (33.3, option 3): each Meta bone's rotation relative to the wrist, against Meta's rest skeleton (the base's
// defaultfbx_restSkeletons.msgpack, from the bridge on 'S'), is turned into SteamVR's frame and put onto the matching
// bone of SteamVR's bind pose; SteamVR's bone lengths are kept. driver_q3s.handSkeleton selects the method: "retarget"
// (the default), "angles" (option 1: each of Meta's joint angles turns its axis, from the rest skeleton's "joints",
// after SteamVR's bind rotation of the matching bone) or "open" (the open pose).
//
// Frames: Meta's hand bones lie along x, flex about z and spread about y; its rest skeleton (in the base's
// /system/etc/handtracking) has the left hand's fingers along +x with the index side at -z and the thumb at +y, and
// the right hand mirrored (every translation negated). SteamVR's reference hand has the fingers along +z with the
// index side at +y on both hands. So SteamVR's root frame in Meta's wrist frame is, as columns X, Y, Z:
//   left  (-y, -z, +x)    right  (-y, +z, -x)
// The wrist pose is taken in Meta's tracking space, as the head's (to confirm with a hand in view, prd-33 H1).
//
// Pointer: SteamVR's laser follows the device pose's -z, so the device pose is a pointer pose, not the wrist. With
// driver_q3s.handPointer "aim" (the default) it runs from an estimated shoulder (17 cm to the side and 25 cm below the
// head, turned with the head's heading) through the knuckles (8 cm along the fingers from the wrist), steadier than
// the wrist, as Meta's own aim pose does; with "hand" it points along the fingers. The skeleton's root bone carries
// the wrist relative to that pose, so the hand stays where it is.

// Needs <cmath>, <cstdlib>, <cstring>, <mutex>, <vector>, <sys/mman.h> and q3s_headregion.h, included by driver_q3s.cpp.

namespace hands {

constexpr int kBones = 31;
constexpr const char *kSkeletonDir = "/opt/steamvr/resources/skeletons/";
constexpr float kPinchOn = 0.8f, kPinchOff = 0.6f;
constexpr float kShoulderSide = 0.17f, kShoulderDown = 0.25f, kKnuckles = 0.08f;

// The head in driver space, for the aim pose: position and its heading on the floor plane.
struct Head {
	float p[3];
	float fwd[2];   // x, z of the unit forward direction (-z of the head) on the floor plane
	bool valid;
};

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

// A small MessagePack reader, enough for Meta's rest skeleton file.
struct MsgReader {
	const uint8_t *p, *e;
	bool ok = true;
	uint8_t Byte()
	{
		if (p >= e) {
			ok = false;
			return 0;
		}
		return *p++;
	}
	uint64_t Be(int n)
	{
		uint64_t v = 0;
		for (int i = 0; i < n; i++)
			v = v << 8 | Byte();
		return v;
	}
	long Count(uint8_t fix_lo, uint8_t fix_hi, uint8_t w16, uint8_t w32)
	{
		const uint8_t b = Byte();
		if (b >= fix_lo && b <= fix_hi)
			return b & 0x0f;
		if (b == w16)
			return (long)Be(2);
		if (b == w32)
			return (long)Be(4);
		ok = false;
		return -1;
	}
	long Array() { return Count(0x90, 0x9f, 0xdc, 0xdd); }
	long Map() { return Count(0x80, 0x8f, 0xde, 0xdf); }
	bool Key(char *out, size_t size)
	{
		const uint8_t b = Byte();
		size_t n = (b >= 0xa0 && b <= 0xbf) ? (b & 0x1f) : b == 0xd9 ? Be(1) : b == 0xda ? Be(2) : b == 0xdb ? Be(4) : (ok = false, 0);
		if (!ok || n > (size_t)(e - p))
			return ok = false;
		const size_t c = n < size - 1 ? n : size - 1;
		memcpy(out, p, c);
		out[c] = 0;
		p += n;
		return true;
	}
	double Num()
	{
		const uint8_t b = Byte();
		if (b <= 0x7f)
			return b;
		if (b >= 0xe0)
			return (int)b - 256;
		if (b == 0xca) {
			const uint32_t v = (uint32_t)Be(4);
			float f;
			memcpy(&f, &v, 4);
			return f;
		}
		if (b == 0xcb) {
			const uint64_t v = Be(8);
			double d;
			memcpy(&d, &v, 8);
			return d;
		}
		if (b >= 0xcc && b <= 0xcf)
			return (double)Be(1 << (b - 0xcc));
		if (b >= 0xd0 && b <= 0xd3) {
			const int n = 1 << (b - 0xd0);
			const uint64_t v = Be(n);
			const int shift = 64 - 8 * n;
			return (double)((int64_t)(v << shift) >> shift);
		}
		ok = false;
		return 0;
	}
	void Skip(int depth = 0)
	{
		if (depth > 16) {
			ok = false;
			return;
		}
		const uint8_t b = Byte();
		size_t n = 0;
		if (b <= 0x7f || b >= 0xe0 || b == 0xc0 || b == 0xc2 || b == 0xc3)
			return;
		if (b >= 0x80 && b <= 0x8f) {
			for (int i = 0; i < 2 * (b & 0x0f) && ok; i++)
				Skip(depth + 1);
			return;
		}
		if (b >= 0x90 && b <= 0x9f) {
			for (int i = 0; i < (b & 0x0f) && ok; i++)
				Skip(depth + 1);
			return;
		}
		if (b >= 0xa0 && b <= 0xbf)
			n = b & 0x1f;
		else if (b == 0xc4 || b == 0xd9)
			n = Be(1);
		else if (b == 0xc5 || b == 0xda)
			n = Be(2);
		else if (b == 0xc6 || b == 0xdb)
			n = Be(4);
		else if (b == 0xc7)
			n = Be(1) + 1;
		else if (b == 0xc8)
			n = Be(2) + 1;
		else if (b == 0xc9)
			n = Be(4) + 1;
		else if (b == 0xca)
			n = 4;
		else if (b == 0xcb)
			n = 8;
		else if (b >= 0xcc && b <= 0xcf)
			n = (size_t)1 << (b - 0xcc);
		else if (b >= 0xd0 && b <= 0xd3)
			n = (size_t)1 << (b - 0xd0);
		else if (b >= 0xd4 && b <= 0xd8)
			n = ((size_t)1 << (b - 0xd4)) + 1;
		else if (b == 0xdc || b == 0xdd || b == 0xde || b == 0xdf) {
			const long c = (long)Be(b == 0xdc || b == 0xde ? 2 : 4) * (b >= 0xde ? 2 : 1);
			for (long i = 0; i < c && ok; i++)
				Skip(depth + 1);
			return;
		} else {
			ok = false;
			return;
		}
		if (n > (size_t)(e - p)) {
			ok = false;
			return;
		}
		p += n;
	}
};

constexpr int kMetaBones = 19;
// Meta's rest hand: per bone the rotation relative to its parent (x, y, z, w); the left hand is entry 0, the right 1.
constexpr int kJoints = 22;
struct MetaRest {
	float r[kMetaBones][4];
	float axis[kJoints][3];   // the joint angles' axes, in the bone frames
	bool ok = false, have_axes = false;
};

inline bool ParseRestSkeletons(const uint8_t *d, size_t n, MetaRest out[2])
{
	MsgReader m{ d, d + n };
	if (m.Array() < 2)
		return false;
	for (int k = 0; k < 2 && m.ok; k++) {
		const long entries = m.Map();
		for (long i = 0; i < entries && m.ok; i++) {
			char key[16];
			if (!m.Key(key, sizeof(key)))
				return false;
			if (!strcmp(key, "joints")) {
				if (m.Array() != kJoints)
					return false;
				for (int j = 0; j < kJoints && m.ok; j++) {
					if (m.Array() != 3)
						return false;
					for (int c = 0; c < 3; c++)
						out[k].axis[j][c] = (float)m.Num();
				}
				out[k].have_axes = m.ok;
				continue;
			}
			if (strcmp(key, "bones")) {
				m.Skip();
				continue;
			}
			if (m.Array() != kMetaBones)
				return false;
			for (int b = 0; b < kMetaBones && m.ok; b++) {
				const long fields = m.Map();
				for (long f = 0; f < fields && m.ok; f++) {
					char fk[8];
					if (!m.Key(fk, sizeof(fk)))
						return false;
					if (!strcmp(fk, "r")) {
						if (m.Array() != 4)
							return false;
						for (int c = 0; c < 4; c++)
							out[k].r[b][c] = (float)m.Num();
					} else {
						m.Skip();
					}
				}
			}
			out[k].ok = m.ok;
		}
	}
	return m.ok && out[0].ok && out[1].ok;
}

// Bone trees: Meta's 19 bones (wrist, forearm stub, thumb 0-3, index 1-3, middle 1-3, ring 1-3, little 0-3) and
// OpenVR's first 26 (root, wrist, thumb 0-2 and end, then per finger metacarpal, 0-2 and end).
constexpr int kMetaParent[kMetaBones] = { -1, 0, 0, 2, 3, 4, 0, 6, 7, 0, 9, 10, 0, 12, 13, 0, 15, 16, 17 };
constexpr int kOvrParent[26] = { -1, 0, 1, 2, 3, 4, 1, 6, 7, 8, 9, 1, 11, 12, 13, 14, 1, 16, 17, 18, 19, 1, 21, 22, 23, 24 };
// The Meta bone whose change drives each OpenVR bone (-1: the parent's change); the thumb's first OpenVR bone takes
// Meta's thumb metacarpal, and the index, middle and ring metacarpals have no Meta counterpart.
constexpr int kDrive[26] = { -1, -1, 3, 4, 5, -1, -1, 6, 7, 8, -1, -1, 9, 10, 11, -1, -1, 12, 13, 14, -1, 15, 16, 17, 18, -1 };
constexpr int kAuxOf[5] = { 4, 9, 14, 19, 24 };   // OpenVR's aux bones 26-30: the distal joints in root space
// Option 1: the OpenVR bone each of Meta's 22 joint angles turns (-1: not used; 0 and 1 are the wrist, which the
// wrist pose already carries). Thumb 2-5 to thumb 0, 0, 1, 2; per finger spread and first flexion to the proximal
// joint, then the middle and distal joints.
constexpr int kJointOvrBone[kJoints] = { -1, -1, 2, 2, 3, 4, 7, 7, 8, 9, 12, 12, 13, 14, 17, 17, 18, 19, 22, 22, 23, 24 };

inline void QInv(const float q[4], float o[4])
{
	o[0] = -q[0];
	o[1] = -q[1];
	o[2] = -q[2];
	o[3] = q[3];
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
			for (int b = 0; b < 26; b++) {
				const int p = kOvrParent[b];
				if (p < 0)
					memcpy(bind_world_[b], reference_[b].q, sizeof(bind_world_[b]));
				else
					QMul(bind_world_[p], reference_[b].q, bind_world_[b]);
			}
		char mode[32] = {};
		EVRSettingsError serr = VRSettingsError_None;
		char pointer[16] = {};
		EVRSettingsError perr = VRSettingsError_None;
		VRSettings()->GetString("driver_q3s", "handPointer", pointer, sizeof(pointer), &perr);
		aim_ = !(perr == VRSettingsError_None && !strcmp(pointer, "hand"));
		VRSettings()->GetString("driver_q3s", "handSkeleton", mode, sizeof(mode), &serr);
		mode_ = serr != VRSettingsError_None ? kRetarget : !strcmp(mode, "open") ? kOpen : !strcmp(mode, "angles") ? kAngles : kRetarget;
		Log("q3s: %s hand skeleton mode %s, pointer %s\n", left_ ? "left" : "right", mode_ == kOpen ? "open" : mode_ == kAngles ? "angles" : "retarget",
		    aim_ ? "aim" : "hand");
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

	// Meta's rest skeleton of this hand: its bone rotations relative to the wrist, the reference of the retarget.
	void SetMetaRest(const MetaRest &m)
	{
		if (m.have_axes) {
			memcpy(joint_axis_, m.axis, sizeof(joint_axis_));
			have_axes_ = true;
		}
		for (int b = 0; b < kMetaBones; b++) {
			const int p = kMetaParent[b];
			if (p < 0)
				memcpy(meta_rest_world_[b], m.r[b], sizeof(meta_rest_world_[b]));
			else
				QMul(meta_rest_world_[p], m.r[b], meta_rest_world_[b]);
		}
		have_meta_rest_ = true;
	}

	// One hand record of Meta's HandTrackingState (Q3S_HAND_SIZE bytes), or nullptr when the region is gone.
	void Update(const uint8_t *h, double origin_height, const Head &head)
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
		// Without a hand the tracker keeps the rest pose with status 4 (every hand-less record). The finger confidence,
		// the time and the pinch are no test: with a hand in view (status 1, the wrist moving) they read -0.0, about 0 and
		// sometimes -1, so the earlier check (time != 0, confidence >= 0) also passed for status 4 records with a
		// confidence of -0.0, and a pinch test would drop real frames.
		const bool tracked = h && status != 4 && qn > 0.5f && qn < 1.5f;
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
				float wrist[4], dev_q[4], dev_p[3];
				QMul(q, steam_in_meta_, wrist);
				PointerPose(wrist, p, head, dev_q, dev_p);
				// The wrist relative to the device pose, for the skeleton's root bone.
				float inv[4], rel[3];
				QInv(dev_q, inv);
				QMul(inv, wrist, root_q_);
				for (int i = 0; i < 3; i++)
					rel[i] = p[i] - dev_p[i];
				QRot(inv, rel, root_p_);
				pose_.qRotation.x = dev_q[0];
				pose_.qRotation.y = dev_q[1];
				pose_.qRotation.z = dev_q[2];
				pose_.qRotation.w = dev_q[3];
				for (int i = 0; i < 3; i++)
					pose_.vecPosition[i] = dev_p[i];
			}
			pose = pose_;
		}
		VRServerDriverHost()->TrackedDevicePoseUpdated(id_, pose, sizeof(pose));
		const float v = tracked && pinch > 0 ? std::fmin(pinch, 1.0f) : 0.0f;
		pinched_ = pinched_ ? v > kPinchOff : v > kPinchOn;
		VRDriverInput()->UpdateScalarComponent(trigger_value_, v, 0);
		VRDriverInput()->UpdateBooleanComponent(trigger_click_, pinched_, 0);
		if (have_reference_ && tracked)
			UpdateSkeleton(h);
	}

private:
	// The device pose: -z along the pointing direction, y up as far as it goes.
	void PointerPose(const float wrist[4], const float p[3], const Head &head, float q[4], float pos[3]) const
	{
		const float fz[3] = { 0, 0, 1 };
		float fingers[3];
		QRot(wrist, fz, fingers);
		if (!aim_ || !head.valid) {
			const float turn[4] = { 0, 1, 0, 0 };   // 180 degrees about y: -z along the fingers
			QMul(wrist, turn, q);
			memcpy(pos, p, 3 * sizeof(float));
			return;
		}
		const float side = left_ ? -kShoulderSide : kShoulderSide;
		// The head's right on the floor plane (x, z): (-fwd.z, fwd.x); facing -z gives +x.
		const float right[2] = { -head.fwd[1], head.fwd[0] };
		const float shoulder[3] = { head.p[0] + right[0] * side, head.p[1] - kShoulderDown, head.p[2] + right[1] * side };
		float dir[3], n = 0;
		for (int i = 0; i < 3; i++) {
			pos[i] = p[i] + fingers[i] * kKnuckles;
			dir[i] = pos[i] - shoulder[i];
			n += dir[i] * dir[i];
		}
		n = std::sqrt(n);
		if (n < 1e-4f) {
			const float turn[4] = { 0, 1, 0, 0 };
			QMul(wrist, turn, q);
			return;
		}
		float z[3] = { -dir[0] / n, -dir[1] / n, -dir[2] / n }, x[3], y[3];
		const float up[3] = { 0, 1, 0 };
		x[0] = up[1] * z[2] - up[2] * z[1];
		x[1] = up[2] * z[0] - up[0] * z[2];
		x[2] = up[0] * z[1] - up[1] * z[0];
		float xn = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
		if (xn < 1e-4f) {   // pointing straight up or down: take x from the heading
			x[0] = -head.fwd[1];
			x[1] = 0;
			x[2] = head.fwd[0];
			xn = 1;
		}
		for (float &c : x)
			c /= xn;
		y[0] = z[1] * x[2] - z[2] * x[1];
		y[1] = z[2] * x[0] - z[0] * x[2];
		y[2] = z[0] * x[1] - z[1] * x[0];
		QFromColumns(x, y, z, q);
	}

	void UpdateSkeleton(const uint8_t *h)
	{
		VRBoneTransform_t bones[kBones];
		for (int i = 0; i < kBones; i++) {
			const Xf &x = reference_[i];
			bones[i].position = { x.p[0], x.p[1], x.p[2], 1.0f };
			bones[i].orientation = { x.q[3], x.q[0], x.q[1], x.q[2] };
		}
		if (have_meta_rest_ && mode_ == kRetarget)
			Retarget(h, bones);
		else if (have_axes_ && mode_ == kAngles)
			Angles(h, bones);
		// The root bone and the aux bones (both relative to the device) move with the wrist's offset from the pointer.
		ApplyRoot(bones[0]);
		for (int a = 26; a < kBones; a++)
			ApplyRoot(bones[a]);
		VRDriverInput()->UpdateSkeletonComponent(skeleton_, VRSkeletalMotionRange_WithoutController, bones, kBones);
		VRDriverInput()->UpdateSkeletonComponent(skeleton_, VRSkeletalMotionRange_WithController, bones, kBones);
	}

	// Option 3: per bone, D = (Meta's rotation now) x (Meta's rest rotation)^-1, both relative to the wrist, turned into
	// SteamVR's root frame (q^-1 D q, q = SteamVR's root in Meta's wrist frame) and put before SteamVR's bind rotation
	// relative to the root; bones without a Meta counterpart take their parent's change. Then parent-relative rotations,
	// SteamVR's bone offsets, and the aux bones as the distal joints in root space.
	void Retarget(const uint8_t *h, VRBoneTransform_t bones[kBones])
	{
		float now[kMetaBones][4], local[4];
		for (int b = 0; b < kMetaBones; b++) {
			memcpy(local, h + Q3S_HAND_BONE_ROTATIONS + 16 * b, sizeof(local));
			const int p = kMetaParent[b];
			if (p < 0)
				memcpy(now[b], local, sizeof(local));
			else
				QMul(now[p], local, now[b]);
		}
		float qi[4], world[26][4], change[26][4], pos[26][3];
		QInv(steam_in_meta_, qi);
		for (int b = 0; b < 26; b++) {
			const int p = kOvrParent[b], m = kDrive[b];
			if (m >= 0) {
				float rest_inv[4], d[4], t[4];
				QInv(meta_rest_world_[m], rest_inv);
				QMul(now[m], rest_inv, d);
				QMul(qi, d, t);
				QMul(t, steam_in_meta_, change[b]);
			} else if (p >= 0) {
				memcpy(change[b], change[p], sizeof(change[b]));
			} else {
				change[b][0] = change[b][1] = change[b][2] = 0;
				change[b][3] = 1;
			}
			QMul(change[b], bind_world_[b], world[b]);
			if (p < 0) {
				memcpy(pos[b], reference_[b].p, sizeof(pos[b]));
				memcpy(local, world[b], sizeof(local));
			} else {
				float pi[4], off[3];
				QInv(world[p], pi);
				QMul(pi, world[b], local);
				QRot(world[p], reference_[b].p, off);
				for (int c = 0; c < 3; c++)
					pos[b][c] = pos[p][c] + off[c];
			}
			bones[b].orientation = { local[3], local[0], local[1], local[2] };
		}
		for (int a = 0; a < 5; a++) {
			const int j = kAuxOf[a];
			bones[26 + a].position = { pos[j][0], pos[j][1], pos[j][2], 1.0f };
			bones[26 + a].orientation = { world[j][3], world[j][0], world[j][1], world[j][2] };
		}
	}

	// Option 1: SteamVR's bind rotation of each bone, then each joint angle about its axis (Meta's rest pose is angle 0);
	// the aux bones from the resulting chain.
	void Angles(const uint8_t *h, VRBoneTransform_t bones[kBones])
	{
		float ang[kJoints], local[26][4];
		memcpy(ang, h + Q3S_HAND_JOINT_ANGLES, sizeof(ang));
		for (int b = 0; b < 26; b++)
			memcpy(local[b], reference_[b].q, sizeof(local[b]));
		for (int j = 0; j < kJoints; j++) {
			const int b = kJointOvrBone[j];
			if (b < 0 || !std::isfinite(ang[j]) || ang[j] == 0)
				continue;
			const float *a = joint_axis_[j];
			const float n = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
			if (n < 1e-6f)
				continue;
			const float s = std::sin(ang[j] / 2) / n, turn[4] = { a[0] * s, a[1] * s, a[2] * s, std::cos(ang[j] / 2) };
			float o[4];
			QMul(local[b], turn, o);
			memcpy(local[b], o, sizeof(o));
		}
		float world[26][4], pos[26][3];
		for (int b = 0; b < 26; b++) {
			const int p = kOvrParent[b];
			if (p < 0) {
				memcpy(world[b], local[b], sizeof(world[b]));
				memcpy(pos[b], reference_[b].p, sizeof(pos[b]));
			} else {
				float off[3];
				QMul(world[p], local[b], world[b]);
				QRot(world[p], reference_[b].p, off);
				for (int c = 0; c < 3; c++)
					pos[b][c] = pos[p][c] + off[c];
			}
			bones[b].orientation = { local[b][3], local[b][0], local[b][1], local[b][2] };
		}
		for (int a = 0; a < 5; a++) {
			const int j = kAuxOf[a];
			bones[26 + a].position = { pos[j][0], pos[j][1], pos[j][2], 1.0f };
			bones[26 + a].orientation = { world[j][3], world[j][0], world[j][1], world[j][2] };
		}
	}

	void ApplyRoot(VRBoneTransform_t &b) const
	{
		const float bq[4] = { b.orientation.x, b.orientation.y, b.orientation.z, b.orientation.w }, bp[3] = { b.position.v[0], b.position.v[1], b.position.v[2] };
		float q[4], p[3];
		QMul(root_q_, bq, q);
		QRot(root_q_, bp, p);
		b.orientation = { q[3], q[0], q[1], q[2] };
		b.position = { p[0] + root_p_[0], p[1] + root_p_[1], p[2] + root_p_[2], 1.0f };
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
	float bind_world_[26][4] = {}, meta_rest_world_[kMetaBones][4] = {}, joint_axis_[kJoints][3] = {};
	enum Mode { kRetarget, kAngles, kOpen } mode_ = kRetarget;
	bool aim_ = true;
	float root_q_[4] = { 0, 0, 0, 1 }, root_p_[3] = {};   // the wrist relative to the device pose
	bool have_reference_ = false, have_meta_rest_ = false, have_axes_ = false, tracked_ = false, pinched_ = false;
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

	// Meta's rest hand skeletons (the bridge's answer to 'S'): read once, then given to both devices.
	void AttachSkeleton(int fd, uint32_t size)
	{
		std::vector<uint8_t> d(size);
		size_t got = 0;
		while (got < size) {
			const ssize_t n = pread(fd, d.data() + got, size - got, (off_t)got);
			if (n <= 0)
				break;
			got += (size_t)n;
		}
		close(fd);
		MetaRest rest[2];
		if (got != size || !ParseRestSkeletons(d.data(), size, rest)) {
			Log("q3s: Meta's rest hand skeleton: could not read it (%zu of %u bytes); the hands keep the open pose\n", got, size);
			return;
		}
		std::lock_guard<std::mutex> l(mu_);
		left_.SetMetaRest(rest[0]);
		right_.SetMetaRest(rest[1]);
		Log("q3s: Meta's rest hand skeleton from the bridge (%u bytes); hand skeletons follow Meta's hands\n", size);
	}

	void Frame(double origin_height)
	{
		// The head in driver space (SteamVR's raw pose minus the driver's raise of the origin), for the aim pose.
		Head head = {};
		TrackedDevicePose_t hp = {};
		VRServerDriverHost()->GetRawTrackedDevicePoses(0, &hp, 1);
		if (hp.bPoseIsValid) {
			const HmdMatrix34_t &m = hp.mDeviceToAbsoluteTracking;
			head.p[0] = m.m[0][3];
			head.p[1] = m.m[1][3] - (float)origin_height;
			head.p[2] = m.m[2][3];
			const float fx = -m.m[0][2], fz = -m.m[2][2], fn = std::sqrt(fx * fx + fz * fz);
			if (fn > 1e-3f) {
				head.fwd[0] = fx / fn;
				head.fwd[1] = fz / fn;
				head.valid = true;
			}
		}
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
			left_.Update(state_, origin_height, head);
			right_.Update(state_ + Q3S_HAND_SIZE, origin_height, head);
		} else {
			left_.Update(nullptr, origin_height, head);
			right_.Update(nullptr, origin_height, head);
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
