// lens.h: the Quest 3S panel and Meta's lens model, shared by the SteamVR driver (driver_q3s.cpp) and the boot
// logo tool (tools/bootlogo). Header only, with no OpenVR types: an eye is 0 (left) or 1 (right).
#pragma once

#include <cmath>
#include <cstdint>

// The panel as scanned out: 1920 pixels across, 3664 down. Each eye gets one half (1920x1832 on the panel),
// which the user sees rotated: 1832 wide and 1920 high.
constexpr uint32_t kPanelWidth = 1920;
constexpr uint32_t kPanelHeight = 3664;
constexpr uint32_t kEyePanelHeight = kPanelHeight / 2;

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
constexpr int kLeftEye = 0, kRightEye = 1;   // eye index, as OpenVR's Eye_Left and Eye_Right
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

inline float CatmullRom10(float r2)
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
inline void Projection(int eye, float *left, float *right, float *top, float *bottom)
{
	const float outer = std::tan(kStop.outer * (float)M_PI / 180.0f), inner = std::tan(kStop.inner * (float)M_PI / 180.0f);
	*left = -(eye == kLeftEye ? outer : inner);
	*right = eye == kLeftEye ? inner : outer;
	*top = -std::tan(kStop.up * (float)M_PI / 180.0f);
	*bottom = std::tan(kStop.down * (float)M_PI / 180.0f);
}

// Panel point (px, py) to the eye texture's coordinates (0..1, origin top left), through the lens.
inline void ToTexture(int eye, float px, float py, float out[2])
{
	const float lx = (eye == kLeftEye ? -1.0f : 1.0f) * (kLensX - 0.5f * kStop.iad);
	const float x = (px + lx) / kMetersPerTan, y = (py + kLensY) / kMetersPerTan;
	const float s = CatmullRom10(x * x + y * y);
	float l, r, t, b;
	Projection(eye, &l, &r, &t, &b);
	out[0] = (x * s - l) / (r - l);
	out[1] = (-y * s - t) / (b - t);
}

// The panel point (metres, as the user sees it) of the eye viewport's coordinates (u, v): u runs along the
// viewport's 1920-pixel width, v along its 1832-pixel height. The eye image is rotated by 270 degrees there, so the
// user's horizontal axis runs along v, reversed, and the vertical axis (downward) along u.
inline void PanelPoint(float u, float v, float *px, float *py)
{
	*px = (0.5f - v) * kEyeWidth;
	*py = (0.5f - u) * kEyeHeight;
}

// SteamVR's distortion for the eye viewport's coordinates (u, v): the eye texture coordinates for red, green and
// blue, with the colour correction around the lens axis.
inline void Distort(int eye, float u, float v, float red[2], float green[2], float blue[2])
{
	float px, py;
	PanelPoint(u, v, &px, &py);
	const float cx = -(eye == kLeftEye ? -1.0f : 1.0f) * (kLensX - 0.5f * kStop.iad), cy = -kLensY;
	ToTexture(eye, px, py, green);
	ToTexture(eye, cx + (px - cx) / kScaleRed, cy + (py - cy) / kScaleRed, red);
	ToTexture(eye, cx + (px - cx) / kScaleBlue, cy + (py - cy) / kScaleBlue, blue);
}
// The visible area of the eye texture: what the panel shows through the lens, for any of the three colours. Seen
// from the lens axis's texture point c, the area is star-shaped; its outline is sampled at kVisibleAngles directions
// by mapping the panel's edge through the lens (red, green and blue, the widest of them), widened by one direction on
// each side and by 1 percent so that the hidden area never covers a visible texel. radius[i] is the distance from c
// along direction 2 pi i / kVisibleAngles (x right, y down, texture units), clipped to the texture's edge;
// edge[i] is the distance to the texture's edge.
constexpr int kVisibleAngles = 512;

inline void VisibleArea(int eye, float c[2], float radius[kVisibleAngles], float edge[kVisibleAngles])
{
	const float cx = -(eye == kLeftEye ? -1.0f : 1.0f) * (kLensX - 0.5f * kStop.iad), cy = -kLensY;
	ToTexture(eye, cx, cy, c);
	float raw[kVisibleAngles];
	for (int i = 0; i < kVisibleAngles; i++) raw[i] = 0.0f;
	const int steps = 2048;   // samples along each side of the eye's panel
	for (int side = 0; side < 4; side++) {
		for (int k = 0; k <= steps; k++) {
			const float t = (float)k / steps;
			const float u = side == 0 ? t : side == 1 ? 1.0f : side == 2 ? 1.0f - t : 0.0f;
			const float v = side == 0 ? 0.0f : side == 1 ? t : side == 2 ? 1.0f : 1.0f - t;
			float rgb[3][2];
			Distort(eye, u, v, rgb[0], rgb[1], rgb[2]);
			for (int ch = 0; ch < 3; ch++) {
				const float dx = rgb[ch][0] - c[0], dy = rgb[ch][1] - c[1];
				float a = std::atan2(dy, dx);
				if (a < 0) a += 2.0f * (float)M_PI;
				const int bin = (int)(a / (2.0f * (float)M_PI) * kVisibleAngles) % kVisibleAngles;
				const float r = std::sqrt(dx * dx + dy * dy);
				if (r > raw[bin]) raw[bin] = r;
			}
		}
	}
	for (int i = 0; i < kVisibleAngles; i++) {
		const float r = std::fmax(raw[(i + kVisibleAngles - 1) % kVisibleAngles], std::fmax(raw[i], raw[(i + 1) % kVisibleAngles]));
		const float a = 2.0f * (float)M_PI * i / kVisibleAngles, dx = std::cos(a), dy = std::sin(a);
		// The texture's edge along this direction: the nearest crossing of x = 0, x = 1, y = 0 or y = 1.
		float e = 1e9f;
		if (dx > 1e-6f) e = std::fmin(e, (1.0f - c[0]) / dx);
		if (dx < -1e-6f) e = std::fmin(e, -c[0] / dx);
		if (dy > 1e-6f) e = std::fmin(e, (1.0f - c[1]) / dy);
		if (dy < -1e-6f) e = std::fmin(e, -c[1] / dy);
		edge[i] = e;
		radius[i] = std::fmin(r * 1.01f, e);
	}
}
}  // namespace lens
