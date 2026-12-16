// q3s-passthrough: the colour camera pair for SteamVR's room view on the Quest 3S (task 49.2e,
// docs/design/prd-49-passthrough.md). It does on the Quest 3S what XRService does on the Steam Frame.
//
// Frames come from q3s-cambridge in the Android base (abstract socket @q3s-camera, include/q3s_camera.h): Meta's
// gralloc buffers, NV21. SteamVR's compositor imports NV12 only, so each frame is copied into one of our own NV12
// dma-bufs (system dma-heap) with the chroma bytes swapped. The frames go to SteamVR through its internal interface
// IVRCameraPassthroughInternal_001 (camera_passthrough.h): set up once, then for each frame pair, while the
// compositor wants frames, write each camera's metadata and publish. Intrinsics and extrinsics come from Meta's
// factory calibration on /persist (read only); its Fisheye62 distortion is fitted to the four Kannala-Brandt terms
// that the frame metadata carries.
//
// The cameras run only while the room view is on. Run as the session user while SteamVR runs
// (q3s-passthrough.service). OpenVR's client library is SteamVR's own, opened at run time.
// Options (environment, for alignment checks): Q3S_PT_CAMERA_GL=1 gives the camera frame in OpenGL axes (y up,
// z back) instead of Meta's (y down, z forward); Q3S_PT_UNIVERSE=standing|seated|raw (default raw);
// Q3S_PT_GAMMA=<value> sets the metadata gamma (default 1/2.2, as XRService for sRGB-like frames); Q3S_PT_GAIN=<0..1> fixes the gain field, which sets
// the strength of the compositor's filter pass (0 turns the pass off; default: from the frame's gain, as XRService).
#include "camera_passthrough.h"
#include "openvr.h"
#include "q3s_camera.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

const uint32_t kFourccNV12 = 0x3231564e;
// Our NV12 buffers per camera, as XRService sets up: the compositor holds at most one and one is the newest
// published frame, so two are always free to write.
const uint32_t kOurBuffers = 4;
const char *const kCalibration = "/persist/calibration/camera_calibration.json";
volatile sig_atomic_t g_stop = 0;

void Log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("q3s-passthrough: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fflush(stderr);
}

double Now(clockid_t clock)
{
	timespec ts;
	clock_gettime(clock, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// ---- Calibration -------------------------------------------------------------------------------------------------

struct CameraCalibration {
	bool ok = false;
	int width = 0, height = 0;
	double device_from_camera[16] = {};   // row major, metres
	double f = 0, cx = 0, cy = 0;         // PinholeSymmetric
	double fisheye[8] = {};               // Fisheye62: k0..k5 radial, p0, p1 tangential
	float kb[4] = {};                     // fitted Kannala-Brandt k1..k4
};

// Reads the numbers of the JSON array that follows "key" at or after from; returns the position after it or npos.
size_t ReadArray(const std::string &s, size_t from, const char *key, double *out, size_t count)
{
	size_t k = s.find(std::string("\"") + key + "\"", from);
	if (k == std::string::npos)
		return k;
	size_t a = s.find('[', k);
	size_t b = a == std::string::npos ? a : s.find(']', a);
	if (b == std::string::npos)
		return b;
	const char *p = s.c_str() + a + 1;
	size_t n = 0;
	while (n < count && p < s.c_str() + b) {
		char *end;
		double v = strtod(p, &end);
		if (end == p) {
			p++;
			continue;
		}
		out[n++] = v;
		p = end;
	}
	return n == count ? b + 1 : std::string::npos;
}

// The Fisheye62 radial term theta_d(theta) / theta - 1 is a polynomial in theta^2 of degree 6; the frame metadata
// carries degree 4 (Kannala-Brandt). Least squares over the image's field of view, on theta_d.
void FitKannalaBrandt(CameraCalibration &c)
{
	const double *k = c.fisheye;
	auto thetad = [k](double t) {
		double t2 = t * t, p = 1, s = 0;
		for (int i = 0; i < 6; i++) {
			p *= t2;
			s += k[i] * p;
		}
		return t * (1 + s);
	};
	// The widest angle: the image corner farthest from the centre, through theta_d = r / f (Newton on theta).
	double rmax = 0;
	const double xs[2] = {0.0, c.width - 1.0}, ys[2] = {0.0, c.height - 1.0};
	for (double x : xs)
		for (double y : ys)
			rmax = std::max(rmax, std::hypot(x - c.cx, y - c.cy));
	double target = rmax / c.f, t = target;
	for (int i = 0; i < 30; i++) {
		double h = 1e-6, d = (thetad(t + h) - thetad(t - h)) / (2 * h);
		if (d <= 0)
			break;
		t -= (thetad(t) - target) / d;
	}
	const double tmax = std::min(std::max(t, 0.1), 1.55);
	// Normal equations for theta_d - theta = sum c_j theta^(2j+1), j = 1..4.
	double A[4][5] = {};
	const int N = 400;
	for (int n = 1; n <= N; n++) {
		double th = tmax * n / N, b[4], p = th;
		for (int j = 0; j < 4; j++) {
			p *= th * th;
			b[j] = p;
		}
		double y = thetad(th) - th;
		for (int i = 0; i < 4; i++) {
			for (int j = 0; j < 4; j++)
				A[i][j] += b[i] * b[j];
			A[i][4] += b[i] * y;
		}
	}
	for (int i = 0; i < 4; i++) {   // Gauss-Jordan with partial pivoting
		int p = i;
		for (int r = i + 1; r < 4; r++)
			if (std::fabs(A[r][i]) > std::fabs(A[p][i]))
				p = r;
		for (int col = 0; col < 5; col++)
			std::swap(A[i][col], A[p][col]);
		for (int r = 0; r < 4; r++) {
			if (r == i || A[i][i] == 0)
				continue;
			double m = A[r][i] / A[i][i];
			for (int col = 0; col < 5; col++)
				A[r][col] -= m * A[i][col];
		}
	}
	double worst = 0;
	for (int j = 0; j < 4; j++)
		c.kb[j] = A[j][j] != 0 ? (float)(A[j][4] / A[j][j]) : 0.0f;
	for (int n = 1; n <= N; n++) {
		double th = tmax * n / N, p = th, s = th;
		for (int j = 0; j < 4; j++) {
			p *= th * th;
			s += c.kb[j] * p;
		}
		worst = std::max(worst, std::fabs(s - thetad(th)) * c.f);
	}
	Log("camera fit: field of view to %.1f deg, Kannala-Brandt error at most %.2f px (tangential terms left out)\n",
	    tmax * 180 / M_PI, worst);
}

bool LoadCalibration(const char *id, CameraCalibration &c)
{
	FILE *f = fopen(kCalibration, "r");
	if (!f) {
		Log("cannot read %s: %s\n", kCalibration, strerror(errno));
		return false;
	}
	std::string s;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof buf, f)) > 0)
		s.append(buf, n);
	fclose(f);
	size_t at = s.find(std::string("\"Id\": \"") + id + "\"");
	if (at == std::string::npos) {
		Log("camera %s is not in the calibration\n", id);
		return false;
	}
	double size[2], proj[3];
	size_t p = ReadArray(s, at, "ImageSize", size, 2);
	if (p != std::string::npos)
		p = ReadArray(s, at, "DeviceFromCamera", c.device_from_camera, 16);
	size_t pr = p == std::string::npos ? p : s.find("\"Projection\"", at);
	if (pr != std::string::npos)
		pr = ReadArray(s, pr, "Coefficients", proj, 3);
	size_t di = pr == std::string::npos ? pr : s.find("\"Distortion\"", at);
	if (di != std::string::npos)
		di = ReadArray(s, di, "Coefficients", c.fisheye, 8);
	if (di == std::string::npos || s.find("PinholeSymmetric", at) == std::string::npos ||
	    s.find("Fisheye62", at) == std::string::npos) {
		Log("camera %s: calibration not in the expected form\n", id);
		return false;
	}
	c.width = (int)size[0];
	c.height = (int)size[1];
	c.f = proj[0];
	c.cx = proj[1];
	c.cy = proj[2];
	FitKannalaBrandt(c);
	c.ok = true;
	return true;
}

// ---- Camera frames from q3s-cambridge ----------------------------------------------------------------------------

struct CameraSource {
	int sock = -1;
	q3s_cam_config cfg = {};
	std::vector<int> fds;          // camera 0's buffers, then camera 1's
	std::vector<uint8_t *> maps;

	bool Connect()
	{
		sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
		sockaddr_un a = {};
		a.sun_family = AF_UNIX;
		const size_t len = strlen(Q3S_CAMERA_SOCKET);
		memcpy(a.sun_path + 1, Q3S_CAMERA_SOCKET, len);
		if (sock < 0 || connect(sock, (sockaddr *)&a, offsetof(sockaddr_un, sun_path) + 1 + len) < 0) {
			Close();
			return false;
		}
		char control[CMSG_SPACE(sizeof(int) * 2 * Q3S_CAM_MAX_BUFFERS)];
		iovec iov = {&cfg, sizeof cfg};
		msghdr m = {};
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = control;
		m.msg_controllen = sizeof control;
		pollfd pf = {sock, POLLIN, 0};
		if (poll(&pf, 1, 5000) != 1 || recvmsg(sock, &m, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof cfg) {
			Log("no configuration from q3s-cambridge\n");
			Close();
			return false;
		}
		for (cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
				for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++)
					fds.push_back(((int *)CMSG_DATA(c))[i]);
		if (cfg.version != Q3S_CAM_VERSION || cfg.ncams != 2 || cfg.nbuffers == 0 ||
		    cfg.nbuffers > Q3S_CAM_MAX_BUFFERS || fds.size() != 2 * cfg.nbuffers) {
			Log("unexpected configuration (version %u, %u cameras, %u buffers, %zu fds)\n", cfg.version, cfg.ncams,
			    cfg.nbuffers, fds.size());
			Close();
			return false;
		}
		for (int fd : fds) {
			void *p = mmap(nullptr, cfg.size, PROT_READ, MAP_SHARED, fd, 0);
			if (p == MAP_FAILED) {
				Log("cannot map a camera buffer: %s\n", strerror(errno));
				Close();
				return false;
			}
			maps.push_back((uint8_t *)p);
		}
		return true;
	}

	void Close()
	{
		for (uint8_t *p : maps)
			munmap(p, cfg.size);
		maps.clear();
		for (int fd : fds)
			close(fd);
		fds.clear();
		if (sock >= 0)
			close(sock);
		sock = -1;
	}
};

// ---- Our NV12 buffers ---------------------------------------------------------------------------------------------

struct Nv12Buffer {
	int fd = -1;
	uint8_t *map = nullptr;
	size_t size = 0;
};

bool AllocNv12(size_t size, Nv12Buffer &b)
{
	int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (heap < 0) {
		Log("cannot open the system dma-heap: %s\n", strerror(errno));
		return false;
	}
	dma_heap_allocation_data a = {};
	a.len = size;
	a.fd_flags = O_RDWR | O_CLOEXEC;
	int r = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a);
	close(heap);
	if (r < 0) {
		Log("dma-heap allocation of %zu bytes failed: %s\n", size, strerror(errno));
		return false;
	}
	b.fd = (int)a.fd;
	b.size = size;
	void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, b.fd, 0);
	if (p == MAP_FAILED) {
		Log("cannot map our buffer: %s\n", strerror(errno));
		close(b.fd);
		b.fd = -1;
		return false;
	}
	b.map = (uint8_t *)p;
	return true;
}

void DmaSync(int fd, uint64_t flags)
{
	dma_buf_sync s = {flags};
	while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {
	}
}

// NV21 (Meta) to NV12 (ours): the luma as is, the interleaved chroma with each byte pair swapped.
void ConvertNv21ToNv12(const uint8_t *src, uint8_t *dst, size_t luma, size_t chroma)
{
	memcpy(dst, src, luma);
	const uint16_t *s = (const uint16_t *)(src + luma);
	uint16_t *d = (uint16_t *)(dst + luma);
	for (size_t i = 0; i < chroma / 2; i++)
		d[i] = (uint16_t)((s[i] >> 8) | (s[i] << 8));
}

// ---- Vulkan device for SetGraphicsDevice --------------------------------------------------------------------------

struct VulkanDevice {
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t family = 0;

	bool Create()
	{
		VkApplicationInfo app = {};
		app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		app.pApplicationName = "q3s-passthrough";
		app.apiVersion = VK_API_VERSION_1_1;
		VkInstanceCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		ici.pApplicationInfo = &app;
		if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
			Log("vkCreateInstance failed\n");
			return false;
		}
		uint32_t n = 1;
		VkResult r = vkEnumeratePhysicalDevices(instance, &n, &physical);
		if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
			Log("no Vulkan device\n");
			return false;
		}
		uint32_t nf = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &nf, nullptr);
		std::vector<VkQueueFamilyProperties> fam(nf);
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &nf, fam.data());
		family = UINT32_MAX;
		for (uint32_t i = 0; i < nf && family == UINT32_MAX; i++)
			if (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
				family = i;
		if (family == UINT32_MAX) {
			Log("no graphics queue\n");
			return false;
		}
		uint32_t ne = 0;
		vkEnumerateDeviceExtensionProperties(physical, nullptr, &ne, nullptr);
		std::vector<VkExtensionProperties> have(ne);
		vkEnumerateDeviceExtensionProperties(physical, nullptr, &ne, have.data());
		const char *wanted[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
		                        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
		std::vector<const char *> ext;
		for (const char *w : wanted)
			for (const VkExtensionProperties &h : have)
				if (!strcmp(w, h.extensionName)) {
					ext.push_back(w);
					break;
				}
		const float prio = 1.0f;
		VkDeviceQueueCreateInfo q = {};
		q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		q.queueFamilyIndex = family;
		q.queueCount = 1;
		q.pQueuePriorities = &prio;
		VkDeviceCreateInfo dci = {};
		dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		dci.queueCreateInfoCount = 1;
		dci.pQueueCreateInfos = &q;
		dci.enabledExtensionCount = (uint32_t)ext.size();
		dci.ppEnabledExtensionNames = ext.data();
		if (vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) {
			Log("vkCreateDevice failed\n");
			return false;
		}
		vkGetDeviceQueue(device, family, 0, &queue);
		Log("Vulkan device ready (%zu of %zu extensions)\n", ext.size(), sizeof wanted / sizeof *wanted);
		return true;
	}

	void Destroy()
	{
		if (device)
			vkDestroyDevice(device, nullptr);
		if (instance)
			vkDestroyInstance(instance, nullptr);
		device = VK_NULL_HANDLE;
		instance = VK_NULL_HANDLE;
	}
};

// ---- OpenVR -------------------------------------------------------------------------------------------------------

struct OpenVR {
	void *lib = nullptr;
	uint32_t (*init)(vr::EVRInitError *, vr::EVRApplicationType, const char *) = nullptr;
	void *(*get)(const char *, vr::EVRInitError *) = nullptr;
	void (*shut)() = nullptr;
	const char *(*sym)(vr::EVRInitError) = nullptr;
	vr::IVRSystem *system = nullptr;
	q3s::IVRCameraPassthroughInternal *pt = nullptr;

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
		init(&e, vr::VRApplication_RoomView, nullptr);   // as XRService: the type reserved for the room view process
		if (e != vr::VRInitError_None) {
			Log("VR_Init: %s\n", sym(e));
			return false;
		}
		// The compositor connection, which the dma-buf imports need, opens with the compositor interface.
		if (!get(vr::IVRCompositor_Version, &e))
			Log("no compositor interface: %s\n", sym(e));
		system = static_cast<vr::IVRSystem *>(get(vr::IVRSystem_Version, &e));
		pt = static_cast<q3s::IVRCameraPassthroughInternal *>(get(q3s::kCameraPassthroughVersion, &e));
		if (!system || !pt) {
			Log("no %s interface: %s\n", system ? q3s::kCameraPassthroughVersion : "system", sym(e));
			return false;
		}
		return true;
	}
};

// ---- Frame metadata -------------------------------------------------------------------------------------------

void Mat34FromRowMajor4x4(const double *m, float out[12])
{
	for (int i = 0; i < 12; i++)
		out[i] = (float)m[i];
}

void Mul34(const float a[12], const float b[12], float out[12])
{
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 4; c++) {
			float s = c == 3 ? a[r * 4 + 3] : 0.0f;
			for (int k = 0; k < 3; k++)
				s += a[r * 4 + k] * b[k * 4 + c];
			out[r * 4 + c] = s;
		}
}

}  // namespace

int main()
{
	signal(SIGTERM, [](int) { g_stop = 1; });
	signal(SIGINT, [](int) { g_stop = 1; });
	signal(SIGPIPE, SIG_IGN);
	const bool camera_gl = getenv("Q3S_PT_CAMERA_GL") && atoi(getenv("Q3S_PT_CAMERA_GL")) == 1;
	const char *uni = getenv("Q3S_PT_UNIVERSE");
	const vr::ETrackingUniverseOrigin origin = !uni || !strcmp(uni, "raw") ? vr::TrackingUniverseRawAndUncalibrated
	                                           : !strcmp(uni, "seated")   ? vr::TrackingUniverseSeated
	                                                                      : vr::TrackingUniverseStanding;
	// XRService writes 1/2.2 for gamma-encoded (sRGB-like) frames, a per-frame value for a custom curve and 1 for
	// linear ones (0xf2fe50); the ISP's NV21 output is gamma-encoded, so 1/2.2.
	const float gamma = getenv("Q3S_PT_GAMMA") ? (float)atof(getenv("Q3S_PT_GAMMA")) : 1.0f / 2.2f;
	const float fixed_gain = getenv("Q3S_PT_GAIN") ? (float)atof(getenv("Q3S_PT_GAIN")) : -1.0f;

	CameraSource cam;
	while (!g_stop && !cam.Connect())
		usleep(250000);   // q3s-cambridge starts once Meta's sensor lock opens; a connect attempt costs nothing
	if (g_stop)
		return 0;
	const q3s_cam_config &cfg = cam.cfg;
	Log("camera pair %u and %u: %u buffers of %ux%u (visible %ux%u)\n", cfg.camera_id[0], cfg.camera_id[1],
	    cfg.nbuffers, cfg.width, cfg.height, cfg.visible_width, cfg.visible_height);

	CameraCalibration cal[2];
	for (int i = 0; i < 2; i++) {
		char id[16];
		snprintf(id, sizeof id, "%u", cfg.camera_id[i]);
		if (!LoadCalibration(id, cal[i]))
			return 1;
	}

	const size_t luma = (size_t)cfg.width * cfg.height, chroma = luma / 2;
	if (luma + chroma > cfg.size) {
		Log("camera buffers smaller than NV12 needs (%u < %zu)\n", cfg.size, luma + chroma);
		return 1;
	}
	std::vector<Nv12Buffer> ours(2 * kOurBuffers);
	for (Nv12Buffer &b : ours)
		if (!AllocNv12(luma + chroma, b))
			return 1;

	VulkanDevice vk;
	OpenVR ovr;
	if (!vk.Create() || !ovr.Open())
		return 1;
	vr::VRVulkanDevice_t vkdev = {vk.instance, vk.device, vk.physical, vk.queue, vk.family};
	q3s::PassthroughGraphicsDevice gd = {vr::TextureType_Vulkan, 0, &vkdev};
	int r = ovr.pt->SetGraphicsDevice(&gd);
	if (r != q3s::PT_Ok) {
		Log("SetGraphicsDevice: %d\n", r);
		return 1;
	}
	q3s::PassthroughSetup setup = {};
	setup.buffer_count = kOurBuffers;
	setup.width = cfg.visible_width;
	setup.height = cfg.visible_height;
	setup.flag = 1;
	setup.lut_width = 101;
	setup.lut_height = 101;
	static vr::DmabufAttributes_t attrs[q3s::kPassthroughCameras][q3s::kPassthroughMaxBuffers];
	memset(attrs, 0, sizeof attrs);
	for (uint32_t c = 0; c < 2; c++)
		for (uint32_t i = 0; i < kOurBuffers; i++) {
			vr::DmabufAttributes_t &a = attrs[c][i];
			a.unWidth = cfg.visible_width;
			a.unHeight = cfg.visible_height;
			a.unDepth = 1;
			a.unMipLevels = 1;
			a.unArrayLayers = 1;
			a.unSampleCount = 1;
			a.unFormat = kFourccNV12;
			a.ulModifier = 0;   // DRM_FORMAT_MOD_LINEAR
			a.unPlaneCount = 2;
			a.plane[0] = {0, cfg.width, ours[c * kOurBuffers + i].fd};
			a.plane[1] = {(uint32_t)luma, cfg.width, ours[c * kOurBuffers + i].fd};
		}
	r = ovr.pt->SetupSharedCameraFrames(q3s::PT_CameraPassthrough, &setup, &attrs[0][0]);
	if (r != q3s::PT_Ok) {
		Log("SetupSharedCameraFrames: %d\n", r);
		return 1;
	}
	Log("shared camera frames set up (%u per camera, NV12 %ux%u, stride %u)\n", kOurBuffers, cfg.visible_width,
	    cfg.visible_height, cfg.width);
	// vrcompositor starts its tracked camera only when camera type 0 has shared frames as well, and then asks for
	// type 1's frames only when the state's room view bytes are set (camera_passthrough.h). Type 0 gets the same
	// buffers and is never published; the compositor does not read it here.
	r = ovr.pt->SetupSharedCameraFrames(q3s::PT_CameraTracking, &setup, &attrs[0][0]);
	if (r != q3s::PT_Ok)
		Log("SetupSharedCameraFrames (type 0): %d\n", r);
	q3s::PassthroughQuality room_view = {};
	room_view.enabled = 1;
	room_view.compositor_room_view = 1;
	ovr.pt->SetQuality(&room_view);

	float head_from_camera[2][12];
	for (int c = 0; c < 2; c++) {
		Mat34FromRowMajor4x4(cal[c].device_from_camera, head_from_camera[c]);
		if (camera_gl)
			for (int row = 0; row < 3; row++) {   // camera axes y and z flipped: OpenCV to OpenGL
				head_from_camera[c][row * 4 + 1] = -head_from_camera[c][row * 4 + 1];
				head_from_camera[c][row * 4 + 2] = -head_from_camera[c][row * 4 + 2];
			}
	}

	// The cameras run only while the compositor wants frames (the room view is on): the stream starts when it asks
	// and stops 2 s after it stops asking. Our buffers stay set up in SteamVR throughout.
	const q3s_cam_config geom = cam.cfg;
	cam.Close();
	uint64_t published = 0, skipped_busy = 0, skipped_stale = 0, total = 0;
	uint32_t next_buffer = 0;
	bool was_active = false;
	double last_active = 0, next_connect = 0, last_report = Now(CLOCK_MONOTONIC);
	while (!g_stop) {
		vr::VREvent_t ev;
		while (ovr.system->PollNextEvent(&ev, sizeof ev))
			if (ev.eventType == vr::VREvent_Quit) {
				ovr.system->AcknowledgeQuit_Exiting();
				g_stop = 1;
			}
		bool active = false;
		if (ovr.pt->IsConsumerActive(q3s::PT_CameraPassthrough, &active) != q3s::PT_Ok)
			active = false;
		if (active != was_active) {
			Log("the compositor %s the camera frames\n", active ? "wants" : "no longer wants");
			was_active = active;
		}
		const double t = Now(CLOCK_MONOTONIC);
		if (active)
			last_active = t;
		if (t - last_report > 60) {
			if (published || skipped_busy || skipped_stale)
				Log("last minute: %llu frame pairs published, %llu skipped (no free buffer), %llu stale\n",
				    (unsigned long long)published, (unsigned long long)skipped_busy, (unsigned long long)skipped_stale);
			published = skipped_busy = skipped_stale = 0;
			last_report = t;
		}
		if (cam.sock >= 0 && !active && t - last_active > 2.0) {
			cam.Close();
			Log("camera stream stopped\n");
		}
		if (cam.sock < 0) {
			if (active && t >= next_connect) {
				if (!cam.Connect()) {
					next_connect = t + 2;
				} else if (cam.cfg.nbuffers != geom.nbuffers || cam.cfg.width != geom.width ||
				           cam.cfg.height != geom.height || cam.cfg.size != geom.size) {
					Log("the camera buffers changed; starting again\n");
					break;
				} else {
					Log("camera stream started\n");
				}
			}
			if (cam.sock < 0) {
				usleep(100000);
				continue;
			}
		}
		pollfd pf = {cam.sock, POLLIN, 0};
		int pr = poll(&pf, 1, 200);
		if (pr == 0 || (pr < 0 && errno == EINTR))
			continue;
		q3s_cam_frame fr;
		if (pr < 0 || recv(cam.sock, &fr, sizeof fr, 0) != (ssize_t)sizeof fr) {
			Log("camera stream ended\n");
			cam.Close();
			next_connect = t + 2;
			continue;
		}
		if (!active)
			continue;
		// One of our buffers that is free for both cameras, in turn: not held by the compositor, not the newest frame.
		uint32_t st[2][q3s::kPassthroughMaxBuffers] = {};
		bool ok = fr.buffer[0] < geom.nbuffers && fr.buffer[1] < geom.nbuffers;
		for (uint32_t c = 0; c < 2 && ok; c++)
			ok = ovr.pt->GetFrameStatuses(q3s::PT_CameraPassthrough, c, st[c], sizeof st[c]) == q3s::PT_Ok;
		uint32_t b = kOurBuffers;
		for (uint32_t k = 0; ok && k < kOurBuffers && b == kOurBuffers; k++) {
			const uint32_t i = (next_buffer + k) % kOurBuffers;
			if (st[0][i] == q3s::PT_BufferFree && st[1][i] == q3s::PT_BufferFree)
				b = i;
		}
		if (b == kOurBuffers) {
			skipped_busy++;
			continue;
		}
		// SteamVR's system time is CLOCK_MONOTONIC_RAW in seconds (checked against IVRSystem::GetTimeSinceLastVsync);
		// Meta's frame times are on the boot clock.
		const double now = Now(CLOCK_MONOTONIC_RAW);
		const double raw_minus_boot = now - Now(CLOCK_BOOTTIME);
		q3s::PassthroughFrameMeta meta[2] = {};
		float universe_from_head[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
		const double t0 = fr.timestamp_ns[0] * 1e-9 + fr.exposure_s[0] * 0.5 + raw_minus_boot;
		// The first message after a stream start can name a frame from the previous session (seen: 23 s old).
		if (now - t0 > 0.5) {
			skipped_stale++;
			continue;
		}
		vr::TrackedDevicePose_t pose;
		ovr.system->GetDeviceToAbsoluteTrackingPose(origin, (float)(t0 - now), &pose, 1);
		if (pose.bPoseIsValid)
			memcpy(universe_from_head, &pose.mDeviceToAbsoluteTracking, sizeof universe_from_head);
		next_buffer = (b + 1) % kOurBuffers;
		for (uint32_t c = 0; c < 2; c++) {
			const uint32_t i = fr.buffer[c];   // Meta's buffer holding this camera's frame
			const uint8_t *src = cam.maps[c * geom.nbuffers + i];
			Nv12Buffer &dst = ours[c * kOurBuffers + b];
			DmaSync(cam.fds[c * geom.nbuffers + i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
			DmaSync(dst.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
			ConvertNv21ToNv12(src, dst.map, luma, chroma);
			DmaSync(dst.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
			DmaSync(cam.fds[c * geom.nbuffers + i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
			q3s::PassthroughFrameMeta &m = meta[c];
			m.time = fr.timestamp_ns[c] * 1e-9 + fr.exposure_s[c] * 0.5 + raw_minus_boot;
			m.time2 = m.time;
			m.intrinsics[0] = m.intrinsics[1] = (float)cal[c].f;
			m.intrinsics[2] = (float)cal[c].cx;
			m.intrinsics[3] = (float)cal[c].cy;
			memcpy(m.kb, cal[c].kb, sizeof m.kb);
			memcpy(m.m60, head_from_camera[c], sizeof m.m60);
			memcpy(m.m90, universe_from_head, sizeof m.m90);
			Mul34(universe_from_head, head_from_camera[c], m.m30);
			m.gamma = gamma;
			m.valid[0] = m.valid[1] = 0.0f;   // the whole image (the shader draws black outside this area)
			m.valid[2] = m.valid[3] = 1.0f;
			// XRService's mapping for a linear gain (Meta's HAL reports linear gain, 1 to 255): 0.5 at gain 1, down
			// to 0 at gain 4 and above, so the filter pass is weaker as the image gets noisier and off at high gain.
			m.gain = fixed_gain >= 0 ? std::min(fixed_gain, 1.0f)
			                          : (float)(0.5 * (1.0 - (std::min(std::max(fr.gain[c], 1.0), 4.0) - 1.0) / 3.0));
			ovr.pt->SetFrameMetadata(q3s::PT_CameraPassthrough, c, b, &m);
		}
		int pr0 = ovr.pt->PublishFrame(q3s::PT_CameraPassthrough, 0, b);
		int pr1 = ovr.pt->PublishFrame(q3s::PT_CameraPassthrough, 1, b);
		if (total++ == 0)
			Log("first frame pair published (buffer %u, results %d %d, %.1f ms after capture)\n", b, pr0, pr1,
			    (now - meta[0].time) * 1e3);
		published++;
	}
	const q3s::PassthroughQuality off = {};
	ovr.pt->SetQuality(&off);
	ovr.shut();
	vk.Destroy();
	for (Nv12Buffer &b : ours) {
		munmap(b.map, b.size);
		close(b.fd);
	}
	cam.Close();
	return 0;
}
