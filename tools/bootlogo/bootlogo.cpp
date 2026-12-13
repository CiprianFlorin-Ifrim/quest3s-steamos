// bootlogo: the Steam Frame's boot logo for the Quest 3S panel, pre-distorted through Meta's lens model.
//
// The Frame makes its boot logo with SteamVR's vrcalib (deckard-boot-images, predistort_images.sh): the logo over its
// background, shown as a flat image 4.0 m wide, 2.0 m in front of the eyes, seen through the lenses
// ("/withimagepose 1 0 0 0 0 1 0 0 0 0 1 -2.0 4.0 0.0625", bilinear sampling, the colour of pixel (0, 0) outside the
// image). This tool does the same for the Quest 3S with the driver's own lens code (steamvr/driver_q3s/src/lens.h):
// for each panel pixel, lens::Distort gives the eye texture coordinates that SteamVR's distortion would sample for
// red, green and blue; lens::Projection turns them into a ray from the eye, which meets the image plane.
//
// Input: the composed image (logo over background) as raw RGBA, 8 bits per channel. Output: the whole panel,
// kPanelWidth x kPanelHeight, as raw XRGB8888 (bytes B, G, R, X), as q3s-kms splash scans it out.
// Usage: bootlogo <in.rgba> <width> <height> <out.xrgb>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "lens.h"

namespace {

constexpr float kDistance = 2.0f;   // metres from the eyes to the image plane, as the Frame's image pose
constexpr float kWidth = 4.0f;      // the image's width there, metres

struct Image {
	int w = 0, h = 0;
	std::vector<uint8_t> px;   // RGBA
};

// Channel c of the image at (x, y) in pixels (pixel centres at .5), bilinear; outside the image, the background
// colour (pixel 0, 0).
float Sample(const Image &im, float x, float y, int c)
{
	const float fx = x - 0.5f, fy = y - 0.5f;
	const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
	if (x0 < 0 || y0 < 0 || x0 + 1 >= im.w || y0 + 1 >= im.h)
		return im.px[c];
	const float tx = fx - (float)x0, ty = fy - (float)y0;
	auto at = [&](int xx, int yy) { return (float)im.px[((size_t)yy * im.w + xx) * 4 + c]; };
	const float top = at(x0, y0) * (1 - tx) + at(x0 + 1, y0) * tx;
	const float bottom = at(x0, y0 + 1) * (1 - tx) + at(x0 + 1, y0 + 1) * tx;
	return top * (1 - ty) + bottom * ty;
}

// Eye texture coordinates (0..1, origin top left) to the image's pixel coordinates, through the ray from the eye.
void ToImage(const Image &im, int eye, const float tex[2], float *x, float *y)
{
	float l, r, t, b;
	lens::Projection(eye, &l, &r, &t, &b);
	const float tan_x = l + tex[0] * (r - l);   // right positive
	const float tan_y = t + tex[1] * (b - t);   // down positive
	const float eye_x = (eye == lens::kLeftEye ? -0.5f : 0.5f) * lens::kStop.iad;
	const float hit_x = eye_x + kDistance * tan_x, hit_y = kDistance * tan_y;   // metres on the plane, y down
	const float height = kWidth * (float)im.h / (float)im.w;
	*x = (hit_x / kWidth + 0.5f) * (float)im.w;
	*y = (hit_y / height + 0.5f) * (float)im.h;
}

uint8_t Byte(float v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : std::lround(v));
}

}  // namespace

int main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: bootlogo <in.rgba> <width> <height> <out.xrgb>\n");
		return 2;
	}
	Image im;
	im.w = atoi(argv[2]);
	im.h = atoi(argv[3]);
	if (im.w < 2 || im.h < 2) {
		fprintf(stderr, "bootlogo: bad size %dx%d\n", im.w, im.h);
		return 2;
	}
	im.px.resize((size_t)im.w * im.h * 4);
	FILE *in = fopen(argv[1], "rb");
	if (!in || fread(im.px.data(), 1, im.px.size(), in) != im.px.size()) {
		fprintf(stderr, "bootlogo: cannot read %zu bytes from %s\n", im.px.size(), argv[1]);
		return 1;
	}
	fclose(in);

	std::vector<uint8_t> out((size_t)kPanelWidth * kPanelHeight * 4);
	for (uint32_t py = 0; py < kPanelHeight; py++) {
		// Left eye on the upper half of the panel, right eye on the lower half (the driver's GetEyeOutputViewport).
		const int eye = py < kEyePanelHeight ? lens::kLeftEye : lens::kRightEye;
		const float v = ((float)(py % kEyePanelHeight) + 0.5f) / (float)kEyePanelHeight;
		for (uint32_t px = 0; px < kPanelWidth; px++) {
			const float u = ((float)px + 0.5f) / (float)kPanelWidth;
			float red[2], green[2], blue[2], x, y;
			lens::Distort(eye, u, v, red, green, blue);
			uint8_t *o = &out[((size_t)py * kPanelWidth + px) * 4];
			ToImage(im, eye, red, &x, &y);
			o[2] = Byte(Sample(im, x, y, 0));
			ToImage(im, eye, green, &x, &y);
			o[1] = Byte(Sample(im, x, y, 1));
			ToImage(im, eye, blue, &x, &y);
			o[0] = Byte(Sample(im, x, y, 2));
			o[3] = 0xff;
		}
	}

	FILE *f = fopen(argv[4], "wb");
	if (!f || fwrite(out.data(), 1, out.size(), f) != out.size() || fclose(f) != 0) {
		fprintf(stderr, "bootlogo: cannot write %s\n", argv[4]);
		return 1;
	}
	printf("bootlogo: %ux%u panel image from a %dx%d image, %.1f m wide at %.1f m, IPD %.1f mm\n", kPanelWidth,
	       kPanelHeight, im.w, im.h, kWidth, kDistance, lens::kStop.iad * 1000.0f);
	return 0;
}
