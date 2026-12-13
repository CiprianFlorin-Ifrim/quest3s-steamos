// q3s-standins: small native stand-ins for the Android and Meta services that Meta's sensors and tracking
// services wait for, where the real service must not run here or needs the Java framework. One process, one
// binder thread pool. Each stand-in answers only with fixed, harmless values and writes nothing anywhere.
//
//   vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot/default
//       Meta's maintenance-boot HAL writes thresholds and flags into the misc partition. The stand-in reports
//       "not enabled, not booted for maintenance" and zero thresholds, and ignores every setter.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system.
// Usage: q3s-standins
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Platform parts of libbinder_ndk that the NDK headers do not declare (LL-NDK and APEX symbols).
static binder_status_t (*sm_add)(AIBinder *, const char *);
static void (*mark_vintf)(AIBinder *);
static bool (*pool_max)(uint32_t);
static void (*pool_start)(void);
static void (*pool_join)(void);

static void bind_platform(void)
{
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	if (!h) { fprintf(stderr, "q3s-standins: %s\n", dlerror()); exit(1); }
	sm_add = (binder_status_t (*)(AIBinder *, const char *))dlsym(h, "AServiceManager_addService");
	mark_vintf = (void (*)(AIBinder *))dlsym(h, "AIBinder_markVintfStability");
	pool_max = (bool (*)(uint32_t))dlsym(h, "ABinderProcess_setThreadPoolMaxThreadCount");
	pool_start = (void (*)(void))dlsym(h, "ABinderProcess_startThreadPool");
	pool_join = (void (*)(void))dlsym(h, "ABinderProcess_joinThreadPool");
	if (!sm_add || !mark_vintf || !pool_max || !pool_start || !pool_join) { fprintf(stderr, "q3s-standins: libbinder_ndk lacks a platform symbol\n"); exit(1); }
}

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

// The reply of a successful AIDL call: the status header, then the result.
static binder_status_t reply_ok(AParcel *out)
{
	AStatus *st = AStatus_newOk();
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

#define AIDL_GET_INTERFACE_HASH 16777214
#define AIDL_GET_INTERFACE_VERSION 16777215

// ---- vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot (V1) ----

static const char kMaintenanceDescriptor[] = "vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot";
static const char kMaintenanceHash[] = "6fcd31cf7c81c6f9c5c1a52222730a090f1e7c80";

enum {
	MB_GET_USER_ENABLE = 1, MB_SET_USER_ENABLE, MB_GET_CHARGING_THRESHOLD, MB_SET_CHARGING_THRESHOLD,
	MB_GET_LAST_BOOT_THRESHOLD, MB_SET_LAST_BOOT_THRESHOLD, MB_GET_BATTERY_THRESHOLD, MB_SET_BATTERY_THRESHOLD,
	MB_GET_BOOTED_FOR_MAINTENANCE, MB_SET_BOOTED_FOR_MAINTENANCE,
};

static binder_status_t maintenance_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	binder_status_t r;
	switch (code) {
	case MB_GET_USER_ENABLE:
	case MB_GET_BOOTED_FOR_MAINTENANCE:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeBool(out, false);
	case MB_GET_BATTERY_THRESHOLD:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeInt32(out, 0);
	case MB_GET_CHARGING_THRESHOLD:
	case MB_GET_LAST_BOOT_THRESHOLD:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeInt64(out, 0);
	case MB_SET_USER_ENABLE:
	case MB_SET_CHARGING_THRESHOLD:
	case MB_SET_LAST_BOOT_THRESHOLD:
	case MB_SET_BATTERY_THRESHOLD:
	case MB_SET_BOOTED_FOR_MAINTENANCE:
		fprintf(stderr, "q3s-standins: IMaintenanceBoot setter %u ignored\n", code);
		return reply_ok(out);
	case AIDL_GET_INTERFACE_VERSION:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeInt32(out, 1);
	case AIDL_GET_INTERFACE_HASH:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeString(out, kMaintenanceHash, (int32_t)strlen(kMaintenanceHash));
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

static void add_service(const char *descriptor, AIBinder_Class_onTransact tx, const char *instance, bool vintf)
{
	AIBinder_Class *cls = AIBinder_Class_define(descriptor, on_create, on_destroy, tx);
	AIBinder *binder = AIBinder_new(cls, NULL);
	if (vintf) mark_vintf(binder);
	binder_status_t r = sm_add(binder, instance);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-standins: could not register %s: %d\n", instance, r); exit(1); }
	printf("q3s-standins: registered %s\n", instance);
	fflush(stdout);
}

int main(void)
{
	bind_platform();
	pool_max(4);
	add_service(kMaintenanceDescriptor, maintenance_tx, "vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot/default", true);
	pool_start();
	pool_join();
	return 0;
}
