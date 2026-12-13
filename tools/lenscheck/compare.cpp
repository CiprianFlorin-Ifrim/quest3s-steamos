// compare: driver_q3s's lens code against Meta's runtime mesh from meshoracle, every vertex of both eyes, in
// eye-texture pixels (prd-31, check L1). Build with the driver's include paths (tools/lenscheck/run.sh).
// Usage: compare <mesh file>
#include "../../steamvr/driver_q3s/src/driver_q3s.cpp"
#include <cstdio>
#include <vector>
int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "usage: compare <mesh file>\n"); return 2; }
	FILE *f = fopen(argv[1], "rb");
	if (!f) { perror(argv[1]); return 1; }
	std::vector<unsigned char> d(300000);
	size_t n = fread(d.data(), 1, d.size(), f);
	int W, H; memcpy(&W, &d[0x18], 4); memcpy(&H, &d[0x1c], 4);
	double worst = 0; int count = 0;
	for (int j = 0; j <= H; j++) for (int e = 0; e < 2; e++) for (int i = 0; i <= W; i++) {
		size_t o = 0x60 + ((size_t)(j * 2 + e) * (W + 1) + i) * 40;
		if (o + 40 > n) return 1;
		float v[10]; memcpy(v, &d[o], 40);
		EVREye eye = e ? Eye_Right : Eye_Left;
		float px = ((float)i / W - 0.5f) * lens::kEyeWidth, py = ((float)j / H - 0.5f) * lens::kEyeHeight;
		float ours[2]; lens::ToTexture(eye, px, py, ours);
		float l, r, t, b; lens::Projection(eye, &l, &r, &t, &b);
		float meta[2] = { (v[2] - l) / (r - l), (-v[3] - t) / (b - t) };
		double err = std::max(std::fabs(ours[0] - meta[0]) * lens::kTextureWidth, std::fabs(ours[1] - meta[1]) * lens::kTextureHeight);
		if (err > worst) worst = err;
		count++;
	}
	printf("%d vertices: largest difference %.6f eye-texture pixels\n", count, worst);
	return 0;
}
