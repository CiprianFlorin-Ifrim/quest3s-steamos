// frametiming: SteamVR's own frame pacing on the headset, once a second, from the compositor's timing API
// (IVRCompositor::GetFrameTimings and GetCumulativeStats), with the kernel's own count of committed frames
// (/sys/class/drm/card0-sde-crtc-0/measured_fps) next to it.
//
// A dropped frame is an old frame scanned out again (the panel shows it twice); a reprojected frame is one the
// compositor reprojected because the CPU or the GPU was late (VRCompositor_ReprojectionReason_*), or with motion
// smoothing; a mispresented frame came on another vsync than predicted. Any of them makes the picture stutter or
// double in head turns. The async flag only says that async reprojection mode is on; the flags column shows the
// bits seen in the second.
//
// SteamVR's cumulative stats count only while a scene application runs; GetFrameTimings also covers the
// compositor's own frames (its home environment).
//
// It runs as a background application of the running vrserver and loads the headset's own libopenvr_api.so at run
// time. Usage: frametiming [seconds]   (default 30)
#include <openvr.h>

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace vr;

namespace {

constexpr const char *kOpenVrApi = "/opt/steamvr/bin/linuxarm64/libopenvr_api.so";
constexpr const char *kMeasuredFps = "/sys/class/drm/card0-sde-crtc-0/measured_fps";
constexpr int kHistory = 128;   // frames read per second: more than the 120 Hz mode makes in one second

// The kernel's line, "fps: 89.8 duration:1000000 frame_count:90", without the newline.
void MeasuredFps(char *out, size_t size)
{
	out[0] = 0;
	FILE *f = fopen(kMeasuredFps, "r");
	if (!f)
		return;
	if (fgets(out, (int)size, f))
		out[strcspn(out, "\n")] = 0;
	fclose(f);
}

}  // namespace

int main(int argc, char **argv)
{
	const int seconds = argc > 1 ? atoi(argv[1]) : 30;
	void *lib = dlopen(kOpenVrApi, RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		fprintf(stderr, "frametiming: %s\n", dlerror());
		return 1;
	}
	auto init = (uint32_t (*)(EVRInitError *, EVRApplicationType, const char *))dlsym(lib, "VR_InitInternal2");
	auto shutdown = (void (*)())dlsym(lib, "VR_ShutdownInternal");
	auto get_interface = (void *(*)(const char *, EVRInitError *))dlsym(lib, "VR_GetGenericInterface");
	if (!init || !shutdown || !get_interface) {
		fprintf(stderr, "frametiming: %s lacks the OpenVR entry points\n", kOpenVrApi);
		return 1;
	}
	EVRInitError err = VRInitError_None;
	init(&err, VRApplication_Background, nullptr);
	if (err != VRInitError_None) {
		fprintf(stderr, "frametiming: VR_Init failed (%d); is SteamVR running?\n", (int)err);
		return 1;
	}
	auto *compositor = (IVRCompositor *)get_interface(IVRCompositor_Version, &err);
	if (!compositor) {
		fprintf(stderr, "frametiming: no %s (%d)\n", IVRCompositor_Version, (int)err);
		shutdown();
		return 1;
	}

	Compositor_CumulativeStats first = {}, last = {};
	compositor->GetCumulativeStats(&first, sizeof(first));
	last = first;
	uint32_t last_index = 0;
	uint64_t frames = 0, mispresented = 0, dropped = 0, reprojected = 0;
	printf("sec frames mispresented dropped reprojected flags | compositor gpu ms avg max | total gpu ms max | kernel\n");
	for (int s = 1; s <= seconds; s++) {
		sleep(1);
		Compositor_FrameTiming t[kHistory];
		for (auto &f : t)
			f.m_nSize = sizeof(f);
		const uint32_t n = compositor->GetFrameTimings(t, kHistory);
		uint32_t nf = 0, nmis = 0, ndrop = 0, nrep = 0, flags = 0;
		float gsum = 0, gmax = 0, tmax = 0;
		for (uint32_t i = 0; i < n; i++) {   // oldest to newest
			if (last_index && t[i].m_nFrameIndex <= last_index)
				continue;
			nf++;
			nmis += t[i].m_nNumMisPresented;
			ndrop += t[i].m_nNumDroppedFrames;
			nrep += (t[i].m_nReprojectionFlags & (VRCompositor_ReprojectionReason_Cpu | VRCompositor_ReprojectionReason_Gpu |
			                                       VRCompositor_ReprojectionMotion)) != 0;
			flags |= t[i].m_nReprojectionFlags;
			gsum += t[i].m_flCompositorRenderGpuMs;
			gmax = std::max(gmax, t[i].m_flCompositorRenderGpuMs);
			tmax = std::max(tmax, t[i].m_flTotalRenderGpuMs);
		}
		if (n)
			last_index = t[n - 1].m_nFrameIndex;
		Compositor_CumulativeStats c = {};
		compositor->GetCumulativeStats(&c, sizeof(c));
		char kernel[96];
		MeasuredFps(kernel, sizeof(kernel));
		printf("%3d %6u %12u %7u %11u 0x%03x | %10.2f %6.2f | %16.2f | %s  (cumulative +%u presents, +%u dropped, +%u reprojected)\n",
		       s, nf, nmis, ndrop, nrep, flags, nf ? gsum / nf : 0.0f, gmax, tmax, kernel, c.m_nNumFramePresents - last.m_nNumFramePresents,
		       c.m_nNumDroppedFrames - last.m_nNumDroppedFrames, c.m_nNumReprojectedFrames - last.m_nNumReprojectedFrames);
		last = c;
		frames += nf;
		mispresented += nmis;
		dropped += ndrop;
		reprojected += nrep;
	}
	printf("total over %d s: %llu frames, %llu mispresented, %llu dropped, %llu reprojected; cumulative stats: %u presents, %u dropped, %u reprojected\n",
	       seconds, (unsigned long long)frames, (unsigned long long)mispresented, (unsigned long long)dropped,
	       (unsigned long long)reprojected, last.m_nNumFramePresents - first.m_nNumFramePresents,
	       last.m_nNumDroppedFrames - first.m_nNumDroppedFrames, last.m_nNumReprojectedFrames - first.m_nNumReprojectedFrames);
	shutdown();
	return 0;
}
