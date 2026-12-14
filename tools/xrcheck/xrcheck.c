// xrcheck: ask the active OpenXR runtime (SteamVR's vrclient.so on the headset) for its instance extensions, without an
// OpenXR loader: the runtime is loaded directly and reached through the loader-runtime interface
// (xrNegotiateLoaderRuntimeInterface), as a loader does. Used to check what SteamVR offers apps on the Quest 3S, such as
// Meta's foveation (XR_FB_foveation and its Vulkan and configuration extensions).
// Usage: xrcheck <runtime library>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "usage: xrcheck <runtime library>\n"); return 2; }
	void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!h) { fprintf(stderr, "xrcheck: %s\n", dlerror()); return 1; }
	PFN_xrNegotiateLoaderRuntimeInterface negotiate = (PFN_xrNegotiateLoaderRuntimeInterface)dlsym(h, "xrNegotiateLoaderRuntimeInterface");
	if (!negotiate) { fprintf(stderr, "xrcheck: no xrNegotiateLoaderRuntimeInterface\n"); return 1; }
	XrNegotiateLoaderInfo li = { XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof(li),
		1, XR_CURRENT_LOADER_RUNTIME_VERSION, XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 1, 0x3ff) };
	XrNegotiateRuntimeRequest rr = { XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION, sizeof(rr), 0, 0, NULL };
	XrResult r = negotiate(&li, &rr);
	if (r != XR_SUCCESS || !rr.getInstanceProcAddr) { fprintf(stderr, "xrcheck: negotiation failed: %d\n", r); return 1; }
	PFN_xrGetInstanceProcAddr gipa = rr.getInstanceProcAddr;
	PFN_xrEnumerateInstanceExtensionProperties enumerate = NULL;
	gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction *)&enumerate);
	if (!enumerate) { fprintf(stderr, "xrcheck: no xrEnumerateInstanceExtensionProperties\n"); return 1; }
	uint32_t n = 0;
	if (enumerate(NULL, 0, &n, NULL) != XR_SUCCESS || n == 0) { fprintf(stderr, "xrcheck: no extensions\n"); return 1; }
	XrExtensionProperties *p = calloc(n, sizeof(*p));
	for (uint32_t i = 0; i < n; i++) p[i].type = XR_TYPE_EXTENSION_PROPERTIES;
	enumerate(NULL, n, &n, p);
	printf("runtime API %u.%u, %u instance extensions:\n", XR_VERSION_MAJOR(rr.runtimeApiVersion), XR_VERSION_MINOR(rr.runtimeApiVersion), n);
	for (uint32_t i = 0; i < n; i++) printf("  %s %u\n", p[i].extensionName, p[i].extensionVersion);
	free(p);
	return 0;
}
