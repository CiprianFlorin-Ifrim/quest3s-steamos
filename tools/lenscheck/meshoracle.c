// meshoracle: call Meta's runtime mesh builder in libvrruntimeservice.so (firmware v71, VrDriver.apk, function
// 0x652420) for the Quest 3S (device code 0x112) inside the running Android base, and save the distortion mesh it
// returns (prd-31, check L1). The function is internal, so it runs only on the library whose build ID matches v71.
// The library comes from the headset's own firmware at run time; nothing from Meta is in the repository.
// Usage, as user system inside the base (tools/lenscheck/run.sh does this): meshoracle <libvrruntimeservice.so> <out>
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const uint8_t kBuildId[20] = { 0x79,0xb4,0xc2,0xad,0xc9,0x7c,0x74,0x6a,0x76,0x2a,0x62,0xfe,0x67,0xae,0xde,0xfd,0xbd,0x97,0xac,0x64 };
static uintptr_t base;
static int check_id(struct dl_phdr_info *i, size_t s, void *d)
{
	(void)s; (void)d;
	if (!i->dlpi_name || !strstr(i->dlpi_name, "libvrruntimeservice")) return 0;
	for (int k = 0; k < i->dlpi_phnum; k++) {
		if (i->dlpi_phdr[k].p_type != PT_NOTE) continue;
		const uint8_t *p = (const uint8_t *)(i->dlpi_addr + i->dlpi_phdr[k].p_vaddr), *e = p + i->dlpi_phdr[k].p_memsz;
		while (p + 12 <= e) {
			const Elf64_Nhdr *n = (const Elf64_Nhdr *)p;
			const uint8_t *desc = p + 12 + ((n->n_namesz + 3) & ~3u);
			if (n->n_type == NT_GNU_BUILD_ID && n->n_descsz == 20 && !memcmp(desc, kBuildId, 20)) { base = i->dlpi_addr; return 1; }
			p = desc + ((n->n_descsz + 3) & ~3u);
		}
	}
	return 0;
}
// Meta's function returns a C++ object through x8; a return type above 16 bytes makes the compiler pass x8.
typedef struct { void *data; int32_t size; int32_t pad; uint64_t spare[2]; } Buffer;
int main(int argc, char **argv)
{
	if (!getenv("Q3S_ORACLE_ENV")) {
		setenv("LD_LIBRARY_PATH", "/apex/com.android.i18n/lib64:/system_ext/lib64", 1);
		setenv("Q3S_ORACLE_ENV", "1", 1);
		execv("/proc/self/exe", argv);
		return 1;
	}
	const char *lib = argc > 1 ? argv[1] : "libvrruntimeservice.so", *out = argc > 2 ? argv[2] : "mesh.bin";
	void *h = dlopen(lib, RTLD_NOW);
	if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
	dl_iterate_phdr(check_id, NULL);
	if (!base) { printf("build ID does not match v71\n"); return 1; }
	Buffer (*build)(int, int, int, void *) = (Buffer (*)(int, int, int, void *))(base + 0x652420);
	Buffer b = build(0x112, 0, 0, NULL);
	printf("buffer %p, %d bytes\n", b.data, b.size);
	if (!b.data || b.size <= 0) return 1;
	FILE *f = fopen(out, "wb");
	fwrite(b.data, 1, (size_t)b.size, f);
	fclose(f);
	const uint8_t *p = b.data;
	for (int o = 0; o < 0x80 && o < b.size; o += 4) { uint32_t u; float x; memcpy(&u, p + o, 4); memcpy(&x, p + o, 4); printf("+0x%02x 0x%08x %d %.7g\n", o, u, (int)u, x); }
	return 0;
}
