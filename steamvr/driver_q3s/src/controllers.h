// controllers.h: driver_q3s's two Touch Plus controllers on Meta's controller tracking (task 17.2,
// docs/design/prd-17-controllers.md). Included by driver_q3s.cpp inside its anonymous namespace, after Log().
//
// Untested by design: the user has no Touch Plus controllers (the 3S's firmware refuses the Touch Pro controllers they
// have, prd-17), so this part was built from the region layout read out of Meta's OS SDK and checked only to stay off
// without controllers.
//
// The bridge gives the CONTROLLER region (type 3, 14208 data bytes) on request ('C', q3s_headregion.h). Its layout
// (prd-17), offsets from the data start:
//   0x000 + 0x318 x slot   input blocks (button, axis and touch groups, not mapped yet: no controller to compare)
//   0x950 + 0x114 x slot   device records: u32 sequence, u32 sequence copy, then two 0x80-byte copies (Meta's seqlock
//                          rule); a copy holds the u64 device id at 0 (0 or all 0xff: no device), 8 bytes at 8, a u32
//                          at 0x10 and four 20-byte strings at 0x14, 0x28, 0x3c and 0x50
//   0xc90 + 0xe48 x slot   pose blocks: u32 sequence, u32 copy, then two 0x78-byte buffers, each a
//                          ControllerTrackingStateV6 (0x68 bytes) and a u32 status at 0x68 (0: good)
// ControllerTrackingStateV6: 0x00 u8 valid, 0x04 u32 flags, 0x08 f32[4] orientation (x, y, z, w), 0x18 f32[3]
// position, 0x24 angular velocity, 0x30 linear velocity, 0x3c angular acceleration, 0x48 linear acceleration, 0x58 i64
// time (ns, the region's clock).
//
// Each controller is a SteamVR controller with Valve's own Oculus Touch input profile ({oculus}/input/touch_profile.json,
// controller type oculus_touch), so games' Touch bindings apply as they are, and the Touch Plus render model
// (oculus_quest_plus_controller_<side>). The devices are added once the region arrives and stay off until a slot lists
// a device. Which slot is which hand is not known yet: a record that names a side in its strings ("left"/"right")
// decides, otherwise the first listed slot is the left hand and the second the right. Each new record is logged with
// its fields, so the first test with a controller shows the real layout. Not done until then: buttons, axes, touch
// (the input groups are not mapped) and haptics (no write path into Meta's stack is known).

// Needs <cctype>, <cmath>, <cstring>, <ctime>, <mutex>, <sys/mman.h> and q3s_headregion.h, included by driver_q3s.cpp.

namespace controllers {

constexpr uint32_t kRegionType = 3;
constexpr uint32_t kDataSize = Q3S_CONTROLLER_DATA_SIZE;
constexpr int kSlots = 3;
constexpr uint32_t kRecordBase = 0x950, kRecordStride = 0x114, kRecordSize = 0x80;
constexpr uint32_t kPoseBase = 0xc90, kPoseStride = 0xe48, kPoseSize = 0x78;
constexpr uint32_t kStateStatus = 0x68;

struct Record {
	uint64_t id = 0;
	char text[4][21] = {};
	bool listed = false;
	int side = -1;   // 0 left, 1 right, -1 not named in the record
};

inline Record ReadRecord(const uint8_t *data, int slot)
{
	uint8_t raw[kRecordSize];
	q3s_read_latest(data + kRecordBase + kRecordStride * slot, 8, kRecordSize, raw);
	Record r;
	memcpy(&r.id, raw, 8);
	r.listed = r.id != 0 && r.id != ~0ull;
	for (int i = 0; i < 4; i++) {
		for (int c = 0; c < 20; c++) {
			const uint8_t ch = raw[0x14 + 20 * i + c];
			r.text[i][c] = ch >= 32 && ch < 127 ? (char)ch : (ch ? '.' : 0);
		}
		char low[21];
		for (int c = 0; c < 21; c++)
			low[c] = (char)tolower((unsigned char)r.text[i][c]);
		if (strstr(low, "left"))
			r.side = 0;
		else if (strstr(low, "right"))
			r.side = 1;
	}
	return r;
}

class TouchDevice : public ITrackedDeviceServerDriver {
public:
	explicit TouchDevice(bool left) : left_(left)
	{
		pose_ = {};
		pose_.qWorldFromDriverRotation.w = pose_.qDriverFromHeadRotation.w = pose_.qRotation.w = 1.0;
		pose_.deviceIsConnected = false;
		pose_.result = TrackingResult_Uninitialized;
	}

	EVRInitError Activate(uint32_t id) override
	{
		id_ = id;
		const PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(id);
		VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, left_ ? "Meta Quest Touch Plus (Left)" : "Meta Quest Touch Plus (Right)");
		VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "quest3s-steamos");
		VRProperties()->SetStringProperty(c, Prop_TrackingSystemName_String, "q3s");
		VRProperties()->SetStringProperty(c, Prop_SerialNumber_String, left_ ? "q3s-touch-left" : "q3s-touch-right");
		VRProperties()->SetStringProperty(c, Prop_RenderModelName_String,
		                                  left_ ? "oculus_quest_plus_controller_left" : "oculus_quest_plus_controller_right");
		VRProperties()->SetInt32Property(c, Prop_ControllerRoleHint_Int32, left_ ? TrackedControllerRole_LeftHand : TrackedControllerRole_RightHand);
		VRProperties()->SetStringProperty(c, Prop_ControllerType_String, "oculus_touch");
		VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, "{oculus}/input/touch_profile.json");
		VRProperties()->SetInt32Property(c, Prop_DeviceClass_Int32, TrackedDeviceClass_Controller);
		// The profile's inputs, created so bindings resolve; they stay at rest until the input groups are mapped.
		VRDriverInput()->CreateScalarComponent(c, "/input/joystick/x", &h_[0], VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
		VRDriverInput()->CreateScalarComponent(c, "/input/joystick/y", &h_[1], VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
		VRDriverInput()->CreateBooleanComponent(c, "/input/joystick/click", &h_[2]);
		VRDriverInput()->CreateBooleanComponent(c, "/input/joystick/touch", &h_[3]);
		VRDriverInput()->CreateScalarComponent(c, "/input/trigger/value", &h_[4], VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
		VRDriverInput()->CreateBooleanComponent(c, "/input/trigger/touch", &h_[5]);
		VRDriverInput()->CreateScalarComponent(c, "/input/grip/value", &h_[6], VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
		VRDriverInput()->CreateBooleanComponent(c, "/input/grip/touch", &h_[7]);
		VRDriverInput()->CreateBooleanComponent(c, left_ ? "/input/x/click" : "/input/a/click", &h_[8]);
		VRDriverInput()->CreateBooleanComponent(c, left_ ? "/input/x/touch" : "/input/a/touch", &h_[9]);
		VRDriverInput()->CreateBooleanComponent(c, left_ ? "/input/y/click" : "/input/b/click", &h_[10]);
		VRDriverInput()->CreateBooleanComponent(c, left_ ? "/input/y/touch" : "/input/b/touch", &h_[11]);
		VRDriverInput()->CreateBooleanComponent(c, "/input/system/click", &h_[12]);
		VRDriverInput()->CreateBooleanComponent(c, "/input/system/touch", &h_[13]);
		VRDriverInput()->CreateBooleanComponent(c, "/input/thumbrest/touch", &h_[14]);
		VRDriverInput()->CreateHapticComponent(c, "/output/haptic", &haptic_);
		Log("q3s: %s Touch Plus device %u (Valve's Oculus Touch profile), off until a controller is listed\n", left_ ? "left" : "right", id);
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

	// One pose buffer of this controller's slot (kPoseSize bytes), or nullptr when no controller is listed for it.
	void Update(const uint8_t *s, double origin_height, double now_s)
	{
		if (id_ == k_unTrackedDeviceIndexInvalid)
			return;
		const bool connected = s != nullptr;
		uint8_t valid = 0;
		uint32_t status = 1;
		int64_t t = 0;
		float q[4] = { 0, 0, 0, 1 }, p[3] = {}, av[3] = {}, lv[3] = {};
		if (s) {
			valid = s[0];
			memcpy(&status, s + kStateStatus, 4);
			memcpy(q, s + 0x08, sizeof(q));
			memcpy(p, s + 0x18, sizeof(p));
			memcpy(av, s + 0x24, sizeof(av));
			memcpy(lv, s + 0x30, sizeof(lv));
			memcpy(&t, s + 0x58, 8);
		}
		// Meta's own check (checkControllerTrackingStateValidV6): the valid byte, a non-zero quaternion, a time >= 0.
		const float qn = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
		const bool tracked = connected && valid && status == 0 && qn > 1e-10f && t >= 0;
		if (connected != connected_ || tracked != tracked_) {
			Log("q3s: %s controller %s, %s (status %u)\n", left_ ? "left" : "right", connected ? "listed" : "not listed",
			    tracked ? "tracked" : "not tracked", status);
			connected_ = connected;
			tracked_ = tracked;
		}
		DriverPose_t pose;
		{
			std::lock_guard<std::mutex> l(mu_);
			pose_.deviceIsConnected = connected;
			pose_.poseIsValid = tracked;
			pose_.result = !connected ? TrackingResult_Uninitialized : tracked ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
			pose_.vecWorldFromDriverTranslation[1] = origin_height;
			if (tracked) {
				const float n = std::sqrt(qn);
				pose_.qRotation.x = q[0] / n;
				pose_.qRotation.y = q[1] / n;
				pose_.qRotation.z = q[2] / n;
				pose_.qRotation.w = q[3] / n;
				for (int i = 0; i < 3; i++) {
					pose_.vecPosition[i] = p[i];
					pose_.vecVelocity[i] = lv[i];
					pose_.vecAngularVelocity[i] = av[i];
				}
				const double age = now_s - (double)t * 1e-9;
				pose_.poseTimeOffset = age > 0 && age < 0.5 ? -age : 0;
			}
			pose = pose_;
		}
		VRServerDriverHost()->TrackedDevicePoseUpdated(id_, pose, sizeof(pose));
	}

private:
	const bool left_;
	uint32_t id_ = k_unTrackedDeviceIndexInvalid;
	std::mutex mu_;
	DriverPose_t pose_;
	VRInputComponentHandle_t h_[15] = {};
	VRInputComponentHandle_t haptic_ = k_ulInvalidInputComponentHandle;
	bool connected_ = false, tracked_ = false;
};

// The controller region from the bridge (attached and released by the tracking thread) and the two devices (added and
// updated on vrserver's frame).
class Controllers {
public:
	void Attach(int fd, const q3s_region_msg &m)
	{
		std::lock_guard<std::mutex> l(mu_);
		Release();
		void *map = mmap(nullptr, m.map_size, PROT_READ, MAP_SHARED, fd, 0);
		close(fd);
		if (map == MAP_FAILED) {
			Log("q3s: controller region: mmap failed\n");
			return;
		}
		map_ = (const uint8_t *)map;
		map_size_ = m.map_size;
		data_ = map_ + m.data_offset;
		clock_ = (clockid_t)m.clock_id;
		Log("q3s: controller region from the bridge: %u bytes, data at %u\n", m.map_size, m.data_offset);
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
			VRServerDriverHost()->TrackedDeviceAdded("q3s-touch-left", TrackedDeviceClass_Controller, &left_);
			VRServerDriverHost()->TrackedDeviceAdded("q3s-touch-right", TrackedDeviceClass_Controller, &right_);
		}
		if (!added_)
			return;
		int slot_of[2] = { -1, -1 };
		if (data_) {
			Record r[kSlots];
			for (int k = 0; k < kSlots; k++) {
				r[k] = ReadRecord(data_, k);
				if (r[k].listed && r[k].id != seen_[k]) {
					Log("q3s: controller slot %d: id %016llx, side %s, text [%s] [%s] [%s] [%s]\n", k, (unsigned long long)r[k].id,
					    r[k].side == 0 ? "left" : r[k].side == 1 ? "right" : "not named", r[k].text[0], r[k].text[1], r[k].text[2], r[k].text[3]);
				}
				seen_[k] = r[k].listed ? r[k].id : 0;
			}
			for (int k = 0; k < kSlots; k++)
				if (r[k].listed && r[k].side >= 0 && slot_of[r[k].side] < 0)
					slot_of[r[k].side] = k;
			for (int k = 0; k < kSlots; k++) {
				if (!r[k].listed || r[k].side >= 0 || slot_of[0] == k || slot_of[1] == k)
					continue;
				if (slot_of[0] < 0)
					slot_of[0] = k;
				else if (slot_of[1] < 0)
					slot_of[1] = k;
			}
		}
		timespec ts = {};
		clock_gettime(clock_, &ts);
		const double now_s = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
		uint8_t buf[kPoseSize];
		TouchDevice *dev[2] = { &left_, &right_ };
		for (int side = 0; side < 2; side++) {
			if (data_ && slot_of[side] >= 0) {
				q3s_read_latest(data_ + kPoseBase + kPoseStride * slot_of[side], 8, kPoseSize, buf);
				dev[side]->Update(buf, origin_height, now_s);
			} else {
				dev[side]->Update(nullptr, origin_height, now_s);
			}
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
	clockid_t clock_ = CLOCK_MONOTONIC;
	bool added_ = false;
	uint64_t seen_[kSlots] = {};
	TouchDevice left_{ true }, right_{ false };
};

}  // namespace controllers
