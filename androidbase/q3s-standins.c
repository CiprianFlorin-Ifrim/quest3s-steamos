// q3s-standins: small native stand-ins for the Android and Meta services that Meta's sensors and tracking
// services wait for, where the real service must not run here or needs the Java framework. One process, one
// binder thread pool. Each stand-in answers only with fixed, harmless values and writes nothing anywhere.
//
//   vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot/default
//       Meta's maintenance-boot HAL writes thresholds and flags into the misc partition. The stand-in reports
//       "not enabled, not booted for maintenance" and zero thresholds, and ignores every setter.
//   permission (android.os.IPermissionController)
//       Android's system server answers it. trackingservice names its clients through it. As in Android, uid 0
//       and system (1000) hold every permission and nothing else does; no UID has a package (native clients).
//   appops (com.android.internal.app.IAppOpsService)
//       As in Android's AppOpsService defaults for root and system: allowed for uid 0 and 1000, ignored for
//       every other UID. Watches are accepted; nothing changes, so no callback ever fires.
//   oculus.internal.power.IVrPowerManager/default
//       Meta's VR power manager (system server). Its state machine as far as it applies here (mounted, waiting for
//       sleep, then on a wake from the bridge standby and mounted again); each client is told the current state when
//       it registers and every change after that. Locks are accepted. Idle notices (trackingservice's activity
//       monitor: notifyDeviceIdle when the headset lies still, notifyDeviceNotIdle when it moves again) are how
//       Horizon tells on the Quest 3S that the headset was taken off or put on (the MCU's proximity is not armed
//       on this device). They are passed to the bridge (q3s-trackbridge, abstract socket @q3s-activity), which
//       reports presence to the SteamVR driver.
//   vrfocus (oculus.internal.IVrFocusService)
//       Meta's VR focus service (system server). trackingservice gives its shared memory only to the client that
//       has VR focus. Focus is reported for one process only: our bridge (/postinstall/q3s-trackbridge).
//   settingsproxy (oculus.internal.ISettingsProxy)
//       Meta's settings proxy (system server). trackingservice asks for it at start and waits 5 s for it when it is
//       missing (libbinder's getService) before it acts on the power state. The current user is 0 (Android's first
//       user; our bridge, uid 1000, is in it); user switch listeners are accepted and never called; the screen
//       brightness reads 0 and a new one is ignored (SteamOS owns the backlight).
//   TelemetryService (oculus.internal.telemetry.ITelemetryService)
//       Meta's telemetry service (its telemetry daemon, which must not run here). trackingservice's power steps ask
//       libinsights whether an event is "in verification", and libinsights looks the service up each time it has
//       no list, which cost 5 s per step when it was missing. The verification list is empty, no event is allowed,
//       and every event, exposure and session call is accepted and dropped.
//   OVRRemoteService (oculus.internal.remote.IRemoteService)
//       Meta's controller service (system server). No supported or paired devices yet, callbacks accepted,
//       an event descriptor that never fires. Pairing, unpairing and update checks are refused; OTA, Wi-Fi
//       and debug calls are ignored. It has no firmware path at all.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system.
// Usage: q3s-standins
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdbool.h>
#include <stddef.h>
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

// ---- helpers ----

static bool str_alloc(void *data, int32_t len, char **buf)
{
	char **out = data;
	if (len < 0) { *out = NULL; *buf = NULL; return true; }
	*out = malloc((size_t)len + 1);
	*buf = *out;
	return *out != NULL;
}

// Read a String16 from the parcel as UTF-8; the caller frees it. NULL for a null string.
static char *read_string(const AParcel *in)
{
	char *s = NULL;
	if (AParcel_readString(in, &s, str_alloc) != STATUS_OK) { free(s); return NULL; }
	return s;
}

static bool privileged(int32_t uid) { return uid == 0 || uid == 1000; }

static binder_status_t reply_int(AParcel *out, int32_t v)
{
	binder_status_t r = reply_ok(out);
	return r ? r : AParcel_writeInt32(out, v);
}

static binder_status_t reply_bool(AParcel *out, bool v)
{
	binder_status_t r = reply_ok(out);
	return r ? r : AParcel_writeBool(out, v);
}

// ---- android.os.IPermissionController (libbinder) ----

enum { PC_CHECK_PERMISSION = 1, PC_NOTE_OP, PC_GET_PACKAGES_FOR_UID, PC_IS_RUNTIME_PERMISSION, PC_GET_PACKAGE_UID };

static binder_status_t permission_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	int32_t pid = 0, uid = 0;
	char *name = NULL;
	binder_status_t r;
	switch (code) {
	case PC_CHECK_PERMISSION:
		name = read_string(in);
		AParcel_readInt32(in, &pid);
		AParcel_readInt32(in, &uid);
		printf("q3s-standins: checkPermission %s pid %d uid %d -> %s\n", name ? name : "?", pid, uid, privileged(uid) ? "granted" : "denied");
		free(name);
		return reply_int(out, privileged(uid));
	case PC_NOTE_OP:
		name = read_string(in);
		AParcel_readInt32(in, &uid);
		free(name);
		return reply_int(out, privileged(uid) ? 0 : 1);   // MODE_ALLOWED : MODE_IGNORED
	case PC_GET_PACKAGES_FOR_UID:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeInt32(out, 0);                // no packages: the caller is a native client
	case PC_IS_RUNTIME_PERMISSION:
		return reply_int(out, 0);
	case PC_GET_PACKAGE_UID:
		return reply_int(out, -1);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- com.android.internal.app.IAppOpsService (libpermission's client side) ----

enum { AO_CHECK = 1, AO_NOTE, AO_START, AO_FINISH, AO_START_WATCHING, AO_STOP_WATCHING, AO_PERMISSION_TO_OP,
	AO_CHECK_AUDIO, AO_SHOULD_COLLECT_NOTES, AO_SET_CAMERA_AUDIO_RESTRICTION, AO_START_WATCHING_FLAGS };

// noteOperation and startOperation return a SyncNotedAppOp: the client reads an int32, a byte and an int32.
static binder_status_t reply_noted(AParcel *out, int32_t mode)
{
	binder_status_t r = reply_ok(out);
	if (!r) r = AParcel_writeInt32(out, 1);
	if (!r) r = AParcel_writeByte(out, (int8_t)mode);
	if (!r) r = AParcel_writeInt32(out, mode);
	return r;
}

static binder_status_t appops_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	int32_t op = 0, uid = 0;
	char *pkg = NULL;
	AIBinder *token = NULL;
	switch (code) {
	case AO_CHECK:
	case AO_NOTE:
	case AO_START:
		if (code == AO_START) AParcel_readStrongBinder(in, &token);
		AParcel_readInt32(in, &op);
		AParcel_readInt32(in, &uid);
		pkg = read_string(in);
		if (token) AIBinder_decStrong(token);
		printf("q3s-standins: appops %s op %d uid %d %s -> %s\n", code == AO_CHECK ? "check" : code == AO_NOTE ? "note" : "start",
		       op, uid, pkg ? pkg : "?", privileged(uid) ? "allowed" : "ignored");
		free(pkg);
		if (code == AO_CHECK) return reply_int(out, privileged(uid) ? 0 : 1);
		return reply_noted(out, privileged(uid) ? 0 : 1);
	case AO_CHECK_AUDIO:
		AParcel_readInt32(in, &op);
		AParcel_readInt32(in, &uid);   // usage
		AParcel_readInt32(in, &uid);
		return reply_int(out, privileged(uid) ? 0 : 1);
	case AO_PERMISSION_TO_OP:
		return reply_int(out, -1);
	case AO_SHOULD_COLLECT_NOTES:
		return reply_bool(out, false);
	case AO_FINISH:
	case AO_START_WATCHING:
	case AO_STOP_WATCHING:
	case AO_SET_CAMERA_AUDIO_RESTRICTION:
	case AO_START_WATCHING_FLAGS:
		return reply_ok(out);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- oculus.internal.power.IVrPowerManager (codes from BpVrPowerManager in trackingservice) ----

enum { PM_REGISTER_CLIENT = 1, PM_UNREGISTER_CLIENT, PM_NOTIFY_ALMOST_IDLE, PM_NOTIFY_IDLE, PM_NOTIFY_NOT_IDLE,
	PM_ACQUIRE_LOCK, PM_RELEASE_LOCK, PM_IS_LOCKED };
// VrpmStateMachine's states (oculus-system-services.jar), which clients get as they are in onStateChange.
enum { PM_STATE_MOUNTED = 1, PM_STATE_UNMOUNTED = 2, PM_STATE_STANDBY = 3, PM_STATE_WAITING_FOR_SLEEP = 4 };
static const char kPowerHash[] = "9737006028ac69ec5357f7238058cd765c5b26c4";
static AIBinder_Class *power_client_class;

static binder_status_t no_tx(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) { (void)b; (void)c; (void)i; (void)o; return STATUS_UNKNOWN_TRANSACTION; }

static binder_status_t power_notify(AIBinder *client, int32_t state)
{
	AParcel *in = NULL, *out = NULL;
	binder_status_t r = AIBinder_prepareTransaction(client, &in);
	if (r != STATUS_OK) return r;
	AParcel_writeInt32(in, state);
	r = AIBinder_transact(client, 1, &in, &out, FLAG_ONEWAY);   // onStateChange(int), one way
	if (out) AParcel_delete(out);
	printf("q3s-standins: IVrPowerManagerClient.onStateChange(%d): %d\n", state, r);
	fflush(stdout);
	return r;
}

// The registered clients, kept as Meta's VrPowerManagerService keeps them (ClientList), and its state machine, as far as
// it applies here: HEADSET_MOUNTED at start; an idle notice while mounted goes to WAITING_FOR_SLEEP_MSG; a wake goes
// through STANDBY back to HEADSET_MOUNTED. Each change goes to every client, as onEnterState does. trackingservice
// maps these to its own power states (mounted RUNNING, standby STANDBY; it ignores WAITING_FOR_SLEEP_MSG) and builds
// its activity monitor again on RUNNING: after one idle notice the monitor reports nothing more until then, so without
// the cycle the headset could go to standby only once.
// Unlike Horizon, it does not stay in STANDBY: there trackingservice stops head tracking after about 3 minutes, and
// Horizon's wake comes from the MCU while the system sleeps, which does not happen here (the SoC does not suspend).
// The wake is the head pose: the SteamVR driver sees it move and the bridge reports it on the abstract socket
// @q3s-vrpm, so tracking must keep running while SteamVR is in standby.
#define MAX_POWER_CLIENTS 16
static pthread_mutex_t power_lock = PTHREAD_MUTEX_INITIALIZER;
static AIBinder *power_clients[MAX_POWER_CLIENTS];
static int power_state = PM_STATE_MOUNTED;

static void power_keep(AIBinder *client)
{
	pthread_mutex_lock(&power_lock);
	for (int i = 0; i < MAX_POWER_CLIENTS; i++)
		if (!power_clients[i]) { AIBinder_incStrong(client); power_clients[i] = client; break; }
	pthread_mutex_unlock(&power_lock);
}

// With power_lock held. A client whose process died is dropped.
static void power_enter(int32_t state, const char *why)
{
	if (power_state == state) return;
	printf("q3s-standins: VrPowerManager state %d -> %d (%s)\n", power_state, state, why);
	fflush(stdout);
	power_state = state;
	for (int i = 0; i < MAX_POWER_CLIENTS; i++) {
		if (!power_clients[i]) continue;
		if (power_notify(power_clients[i], state) == STATUS_DEAD_OBJECT) {
			AIBinder_decStrong(power_clients[i]);
			power_clients[i] = NULL;
		}
	}
}

// The bridge's wake notices: one byte '1', from root or system only (SCM_CREDENTIALS).
static void *power_wake_listener(void *arg)
{
	(void)arg;
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	static const char name[] = "q3s-vrpm";
	memcpy(a.sun_path + 1, name, sizeof(name) - 1);
	const int on = 1;
	if (s < 0 || setsockopt(s, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) < 0 ||
	    bind(s, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof(name) - 1)) < 0) {
		printf("q3s-standins: socket @%s: %s; the headset cannot wake from standby\n", name, strerror(errno));
		fflush(stdout);
		if (s >= 0) close(s);
		return NULL;
	}
	for (;;) {
		char c;
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(struct ucred))]; } u;
		struct iovec v = { &c, 1 };
		struct msghdr msg = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
		if (recvmsg(s, &msg, 0) != 1) continue;
		const struct ucred *cr = NULL;
		for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h))
			if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS) cr = (const struct ucred *)CMSG_DATA(h);
		if (!cr || (cr->uid != 0 && cr->uid != 1000) || c != '1') {
			printf("q3s-standins: ignored a wake notice (pid %d, uid %d)\n", cr ? cr->pid : -1, cr ? (int)cr->uid : -1);
			fflush(stdout);
			continue;
		}
		pthread_mutex_lock(&power_lock);
		// Clients do not handle WAITING_FOR_SLEEP_MSG (they stay RUNNING), so HEADSET_MOUNTED alone would be "the same
		// state" to them and their activity monitor would not be built again: go through STANDBY first.
		if (power_state == PM_STATE_WAITING_FOR_SLEEP) power_enter(PM_STATE_STANDBY, "wake while waiting for sleep");
		power_enter(PM_STATE_MOUNTED, "wake");
		pthread_mutex_unlock(&power_lock);
	}
}

// A new client gets the current state, as ClientList.registerClient does.
static void *power_announce(void *arg)
{
	AIBinder *client = arg;
	usleep(200 * 1000);   // after the registerClient reply
	pthread_mutex_lock(&power_lock);
	const int state = power_state;
	pthread_mutex_unlock(&power_lock);
	power_notify(client, state);
	AIBinder_decStrong(client);
	return NULL;
}


// An idle notice to the bridge: one byte, '0' idle, '1' active. Datagrams, so a bridge that is not (yet) running
// loses nothing but this notice; the bridge assumes active until told.
static void activity_send(int active)
{
	static int sock = -1;
	if (sock < 0) sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) return;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	static const char name[] = "q3s-activity";   // abstract: sun_path[0] = 0
	memcpy(a.sun_path + 1, name, sizeof(name) - 1);
	const char c = active ? '1' : '0';
	if (sendto(sock, &c, 1, MSG_NOSIGNAL, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof(name) - 1)) != 1)
		printf("q3s-standins: activity notice not delivered to the bridge\n");
}

static binder_status_t power_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	AIBinder *client = NULL;
	switch (code) {
	case PM_REGISTER_CLIENT:
		if (AParcel_readStrongBinder(in, &client) != STATUS_OK || !client) return reply_ok(out);
		if (!AIBinder_associateClass(client, power_client_class)) { AIBinder_decStrong(client); return reply_ok(out); }
		power_keep(client);
		{
			pthread_t t;
			if (pthread_create(&t, NULL, power_announce, client) == 0) pthread_detach(t);
			else AIBinder_decStrong(client);
		}
		printf("q3s-standins: IVrPowerManager client registered\n");
		return reply_ok(out);
	case PM_IS_LOCKED:
		return reply_bool(out, false);
	case PM_NOTIFY_ALMOST_IDLE:
		printf("q3s-standins: IVrPowerManager.notifyDeviceAlmostIdle\n");
		fflush(stdout);
		return reply_ok(out);
	case PM_NOTIFY_IDLE:
	case PM_NOTIFY_NOT_IDLE:
		printf("q3s-standins: IVrPowerManager.notifyDevice%s\n", code == PM_NOTIFY_IDLE ? "Idle" : "NotIdle");
		fflush(stdout);
		activity_send(code == PM_NOTIFY_NOT_IDLE);
		if (code == PM_NOTIFY_IDLE) {   // Horizon acts on it only while mounted
			pthread_mutex_lock(&power_lock);
			if (power_state == PM_STATE_MOUNTED) power_enter(PM_STATE_WAITING_FOR_SLEEP, "device idle");
			pthread_mutex_unlock(&power_lock);
		}
		return reply_ok(out);
	case PM_UNREGISTER_CLIENT:
	case PM_ACQUIRE_LOCK:
	case PM_RELEASE_LOCK:
		return reply_ok(out);
	case AIDL_GET_INTERFACE_VERSION:
		return reply_int(out, 1);
	case AIDL_GET_INTERFACE_HASH: {
		binder_status_t r = reply_ok(out);
		return r ? r : AParcel_writeString(out, kPowerHash, (int32_t)strlen(kPowerHash));
	}
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- oculus.internal.remote.IRemoteService (codes from BpRemoteService in libremoteservice.so) ----

enum {
	RS_GET_SUPPORTED = 1, RS_GET_SUPPORTED_CONTROLLERS, RS_GET_ALL_SUPPORTED, RS_GET_TYPE_DESCRIPTION,
	RS_GET_PAIRED_STATUS, RS_SET_BUILD_FINGERPRINT, RS_SET_OTA_REQUIRED, RS_SET_OTA_FAILED, RS_SET_WIFI_REQUESTED,
	RS_SET_WIFI_ENABLED, RS_SET_WIFI_CONNECTED, RS_SET_CHARGING, RS_REQUEST_EXTENDED, RS_UNPAIR, RS_SCAN_AND_PAIR,
	RS_SCAN_AND_PAIR_BY_ID, RS_SCAN_AND_PAIR_FILTERED, RS_REGISTER_STATUS_CB, RS_UNREGISTER_STATUS_CB,
	RS_SET_POWERSTATE_CB, RS_DEBUG, RS_VERIFY_CONNECTABLE, RS_UPDATE_TRACKING_STATUS, RS_UPDATE_BRIGHTNESS,
	RS_GET_EVENT_FD, RS_CHECK_FOR_UPDATE,
};

static binder_status_t remote_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	binder_status_t r;
	switch (code) {
	case RS_GET_SUPPORTED:
	case RS_GET_SUPPORTED_CONTROLLERS:
	case RS_GET_ALL_SUPPORTED:
	case RS_VERIFY_CONNECTABLE:
		return reply_int(out, 0);                         // an empty vector<int>
	case RS_GET_TYPE_DESCRIPTION:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeString(out, "", 0);
	case RS_GET_PAIRED_STATUS:
		return reply_int(out, 0);                         // a null RemoteStatus: nothing paired
	case RS_UNPAIR:
	case RS_CHECK_FOR_UPDATE:
		printf("q3s-standins: OVRRemoteService call %u refused\n", code);
		return reply_bool(out, false);
	case RS_SCAN_AND_PAIR:
	case RS_SCAN_AND_PAIR_BY_ID:
	case RS_SCAN_AND_PAIR_FILTERED:
		printf("q3s-standins: OVRRemoteService pairing call %u refused\n", code);
		return reply_int(out, -1);
	case RS_GET_EVENT_FD: {
		int fd = eventfd(0, EFD_CLOEXEC);
		if ((r = reply_ok(out))) { close(fd); return r; }
		r = AParcel_writeParcelFileDescriptor(out, fd);
		close(fd);
		return r;
	}
	case RS_SET_BUILD_FINGERPRINT:
	case RS_SET_OTA_REQUIRED:
	case RS_SET_OTA_FAILED:
	case RS_SET_WIFI_REQUESTED:
	case RS_SET_WIFI_ENABLED:
	case RS_SET_WIFI_CONNECTED:
	case RS_SET_CHARGING:
	case RS_REQUEST_EXTENDED:
	case RS_REGISTER_STATUS_CB:
	case RS_UNREGISTER_STATUS_CB:
	case RS_SET_POWERSTATE_CB:
	case RS_DEBUG:
	case RS_UPDATE_TRACKING_STATUS:
	case RS_UPDATE_BRIGHTNESS:
		return reply_ok(out);
	case AIDL_GET_INTERFACE_VERSION:
		return reply_int(out, 1);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- oculus.internal.IVrFocusService (codes from BpVrFocusService in libvrfocus_interface-cpp.so) ----

enum { VF_GET_CLIENT_FOCUS_STATUS = 1, VF_REGISTER_FOCUS_LISTENER, VF_UNREGISTER_FOCUS_LISTENER,
	VF_REGISTER_TOP_ACTIVITY_LISTENER, VF_UNREGISTER_TOP_ACTIVITY_LISTENER, VF_SET_APP_STATE, VF_GET_IMMERSIVE_APP,
	VF_GET_TOP_ACTIVITY, VF_GET_FOREGROUND_APPS, VF_GRANT_TRACKING_ACCESS, VF_REVOKE_TRACKING_ACCESS };
static const char kFocusedProgram[] = "/postinstall/q3s-trackbridge";

// True when the process is our bridge, by its command line.
static bool is_bridge(int32_t pid)
{
	char path[64], cmd[256];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
	close(fd);
	if (n <= 0) return false;
	cmd[n] = 0;
	return strcmp(cmd, kFocusedProgram) == 0;
}

// A structured parcelable: its size in bytes first, then the fields.
static binder_status_t write_client_status(AParcel *out, int32_t pid, bool focused)
{
	binder_status_t r = AParcel_writeInt32(out, 1);   // not null
	int32_t start = AParcel_getDataPosition(out);
	if (!r) r = AParcel_writeInt32(out, 0);
	if (!r) r = AParcel_writeInt32(out, pid);
	if (!r) r = AParcel_writeBool(out, focused);
	if (r) return r;
	int32_t end = AParcel_getDataPosition(out);
	AParcel_setDataPosition(out, start);
	AParcel_writeInt32(out, end - start);
	AParcel_setDataPosition(out, end);
	return STATUS_OK;
}

static binder_status_t focus_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	binder_status_t r;
	int32_t type = 0, n = 0;
	switch (code) {
	case VF_GET_CLIENT_FOCUS_STATUS: {
		AParcel_readInt32(in, &type);
		AParcel_readInt32(in, &n);
		if (n < 0 || n > 64) n = 0;
		int32_t pids[64];
		for (int32_t i = 0; i < n; i++) AParcel_readInt32(in, &pids[i]);
		if ((r = reply_ok(out))) return r;
		if ((r = AParcel_writeInt32(out, n))) return r;
		for (int32_t i = 0; i < n; i++) {
			bool focused = is_bridge(pids[i]);
			printf("q3s-standins: focus type %d pid %d -> %s\n", type, pids[i], focused ? "focused" : "not focused");
			if ((r = write_client_status(out, pids[i], focused))) return r;
		}
		fflush(stdout);
		return STATUS_OK;
	}
	case VF_REGISTER_FOCUS_LISTENER:
	case VF_UNREGISTER_FOCUS_LISTENER:
	case VF_REGISTER_TOP_ACTIVITY_LISTENER:
	case VF_UNREGISTER_TOP_ACTIVITY_LISTENER:
		return reply_bool(out, true);
	case VF_SET_APP_STATE:
	case VF_GRANT_TRACKING_ACCESS:
	case VF_REVOKE_TRACKING_ACCESS:
		return reply_ok(out);
	case VF_GET_IMMERSIVE_APP: {
		// ImmersiveApp: size, package (String16), two int32, bool; empty.
		if ((r = reply_ok(out)) || (r = AParcel_writeInt32(out, 1))) return r;
		int32_t start = AParcel_getDataPosition(out);
		AParcel_writeInt32(out, 0);
		AParcel_writeString(out, "", 0);
		AParcel_writeInt32(out, 0);
		AParcel_writeInt32(out, 0);
		AParcel_writeBool(out, false);
		int32_t end = AParcel_getDataPosition(out);
		AParcel_setDataPosition(out, start);
		AParcel_writeInt32(out, end - start);
		AParcel_setDataPosition(out, end);
		return STATUS_OK;
	}
	case VF_GET_TOP_ACTIVITY:
		if ((r = reply_ok(out))) return r;
		return AParcel_writeString(out, "", 0);
	case VF_GET_FOREGROUND_APPS:
		return reply_int(out, 0);   // an empty vector<String16>
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- oculus.internal.ISettingsProxy (codes from BpSettingsProxy in Meta's libfaceeyetrackingservice.so) ----

enum { SP_GET_CURRENT_USER_ID = 1, SP_REGISTER_USER_SWITCH_LISTENER, SP_UNREGISTER_USER_SWITCH_LISTENER,
	SP_GET_SCREEN_BRIGHTNESS, SP_SET_SCREEN_BRIGHTNESS };

static binder_status_t settings_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	switch (code) {
	case SP_GET_CURRENT_USER_ID:
		return reply_int(out, 0);
	case SP_GET_SCREEN_BRIGHTNESS:
		return reply_int(out, 0);
	case SP_REGISTER_USER_SWITCH_LISTENER:
	case SP_UNREGISTER_USER_SWITCH_LISTENER:
		return reply_ok(out);
	case SP_SET_SCREEN_BRIGHTNESS:
		fprintf(stderr, "q3s-standins: ISettingsProxy.setScreenBrightness ignored\n");
		return reply_ok(out);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- oculus.internal.telemetry.ITelemetryService (codes from BpTelemetryService in telemetryservice-aidl-cpp.so) ----

enum { TS_REPORT_EVENTS = 1, TS_LOG_EXPOSURE, TS_START_SESSION, TS_STOP_SESSION, TS_SET_DESTINATION, TS_SET_SUBSESSION,
	TS_CLEAR_SUBSESSION, TS_IS_EVENT_ALLOWED, TS_SET_APP_OVERRIDE_STRING, TS_SET_APP_OVERRIDE_INT,
	TS_GET_VERIFICATION_LIST };

static binder_status_t telemetry_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	switch (code) {
	case TS_REPORT_EVENTS:   // one way: dropped
	case TS_LOG_EXPOSURE:
	case TS_START_SESSION:
	case TS_STOP_SESSION:
	case TS_SET_DESTINATION:
	case TS_SET_SUBSESSION:
	case TS_CLEAR_SUBSESSION:
		return STATUS_OK;
	case TS_IS_EVENT_ALLOWED:
		return reply_bool(out, false);
	case TS_SET_APP_OVERRIDE_STRING:
	case TS_SET_APP_OVERRIDE_INT:
		return reply_ok(out);
	case TS_GET_VERIFICATION_LIST:
		return reply_int(out, 0);   // an empty vector<String16>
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
	power_client_class = AIBinder_Class_define("oculus.internal.power.IVrPowerManagerClient", on_create, on_destroy, no_tx);
	add_service(kMaintenanceDescriptor, maintenance_tx, "vendor.oculus.hardware.maintenanceboot.IMaintenanceBoot/default", true);
	add_service("android.os.IPermissionController", permission_tx, "permission", false);
	add_service("com.android.internal.app.IAppOpsService", appops_tx, "appops", false);
	add_service("oculus.internal.power.IVrPowerManager", power_tx, "oculus.internal.power.IVrPowerManager/default", false);
	add_service("oculus.internal.remote.IRemoteService", remote_tx, "OVRRemoteService", false);
	add_service("oculus.internal.IVrFocusService", focus_tx, "vrfocus", false);
	add_service("oculus.internal.ISettingsProxy", settings_tx, "settingsproxy", false);
	add_service("oculus.internal.telemetry.ITelemetryService", telemetry_tx, "TelemetryService", false);
	pthread_t pl;
	if (pthread_create(&pl, NULL, power_wake_listener, NULL) == 0) pthread_detach(pl);
	pool_start();
	pool_join();
	return 0;
}
