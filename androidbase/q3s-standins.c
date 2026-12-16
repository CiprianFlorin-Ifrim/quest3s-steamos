// q3s-standins: small native stand-ins for the Android and Meta services that Meta's sensors and tracking
// services wait for, where the real service must not run here or needs the Java framework. One process, one
// binder thread pool. Each stand-in answers only with fixed, harmless values and writes nothing anywhere, except the
// preferences service, which keeps its values in /data/vendor/q3s as Horizon's keeps them in /data.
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
//       Meta's VR power manager (system server). Its state machine as far as it applies here (standby until Meta's
//       sensor lock opens, then mounted, waiting for sleep, and on a wake from the bridge standby and mounted again);
//       each client is told the current state when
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
//   runtimeipchelper (oculus.internal.IRuntimeIpcHelper)
//       Meta's RuntimeIPC helper, a service of Horizon's Java system server. Meta's RuntimeIPC broker (runtimeipcbroker) polls the current user through it from its start and waited for it when it was missing. getCurrentUserId answers 0 (as ISettingsProxy), startService (Horizon starts an app's service for a RuntimeIPC server; there are no apps here) is accepted and does nothing. Codes from BpRuntimeIpcHelper in libruntimeipchelper_interface-cpp.so.
//   package_native (android.content.pm.IPackageManagerNative)
//       Android's package manager for native callers (system server). Meta's RuntimeIPC broker looks it up for every client that connects (trackingservice, mrsystemservice), to log the client package's version name, and libbinder waits 5 s for a missing service before the broker goes on without it. trackingservice connects again at each power step from sleep, so head tracking started 5.6 s after the sensor lock's press (and 5.6 s late at every boot). Only Meta's added getVersionNameForPackage (code 14, from BpPackageManagerNative in Meta's libbinder.so) is answered, with an empty name: what the broker holds when the lookup fails. No package is known (native clients), so every other call is refused as unknown.
//   PreferencesService (vros.preferences.IPreferencesService)
//       Meta's preferences service (Horizon's system services), read through the OS SDK's preferences manager by
//       trackingfidelityservice (the mains frequency for the cameras, task 63) and trackingservice (travel mode).
//       Typed values, kept across boots in /data/vendor/q3s/preferences (SteamOS's /var/lib/q3s/android), so the
//       last measured mains frequency is there before the cameras start, as on Horizon; listeners are told of
//       changes. The user's own frequency (ro.q3s.mains_frequency_user, from SteamOS's /etc/q3s/mains-frequency)
//       sets electric_grid_line_frequency, Horizon's user setting.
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
#include <sys/system_properties.h>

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
// maps these to its own power states (VrPowerMonitor::StatusCallback::onStateChange in libsensorclientutils.so: its
// state = 3 - ours, so mounted RUNNING, unmounted STANDBY, standby SLEEP after a delay of 60 s; it ignores
// WAITING_FOR_SLEEP_MSG) and builds
// its activity monitor again on RUNNING: after one idle notice the monitor reports nothing more until then, so without
// the cycle the headset could go to standby only once.
// While Meta's sensor lock is engaged (task 16.4) it holds UNMOUNTED and goes to HEADSET_MOUNTED only once the lock opens
// (q3s.sensorlock.open, set by q3s-sensorlockstate): on the way to RUNNING Meta's sensors HAL starts the cameras,
// which TrustZone keeps off while engaged, and it aborts ("syncboss_camera_v2_init() failed during empty mode
// transition"). So the camera services can run before the power button press, and the press only starts the
// cameras, instead of every service starting cold after it. UNMOUNTED, not STANDBY: with STANDBY trackingservice went to
// SLEEP a minute after its start, and the press then had to wake its IMU part again (0.6 s) before RUNNING (0.4 s);
// with UNMOUNTED it waits in STANDBY with the IMU and its RuntimeIPC connections up, and the press only starts RUNNING.
// Unlike Horizon, it does not stay in STANDBY: there trackingservice stops head tracking after about 3 minutes, and
// Horizon's wake comes from the MCU while the system sleeps, which does not happen here (the SoC does not suspend).
// The wake is the head pose: the SteamVR driver sees it move and the bridge reports it on the abstract socket
// @q3s-vrpm, so tracking must keep running while SteamVR is in standby.
#define MAX_POWER_CLIENTS 16
static pthread_mutex_t power_lock = PTHREAD_MUTEX_INITIALIZER;
static AIBinder *power_clients[MAX_POWER_CLIENTS];
static int power_state = PM_STATE_UNMOUNTED;   // until the sensor lock opens
static int lock_open;                          // q3s.sensorlock.open seen, with power_lock held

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
		if (lock_open) {
			if (power_state == PM_STATE_WAITING_FOR_SLEEP) power_enter(PM_STATE_STANDBY, "wake while waiting for sleep");
			power_enter(PM_STATE_MOUNTED, "wake");
		}
		pthread_mutex_unlock(&power_lock);
	}
}

// HEADSET_MOUNTED once Meta's sensor lock is open: q3s-sensorlockstate sets q3s.sensorlock.open to 1 then (or when the
// lock is disabled or its module did not load). Woken by any property change (the supervisor writes properties with
// bionic's own writer, which wakes waiters on the global serial), at most 100 ms apart; it was a 100 ms poll, up to
// 100 ms of the time from the press to head tracking.
static bool lock_open_now(void)
{
	char v[PROP_VALUE_MAX] = "";
	__system_property_get("q3s.sensorlock.open", v);
	return !strcmp(v, "1");
}

static void *power_lock_watch(void *arg)
{
	(void)arg;
	const struct timespec cap = { 0, 100 * 1000 * 1000 };
	uint32_t serial = 0;   // the first wait returns at once with the current serial
	while (!lock_open_now()) __system_property_wait(NULL, serial, &serial, &cap);
	pthread_mutex_lock(&power_lock);
	lock_open = 1;
	power_enter(PM_STATE_MOUNTED, "sensor lock open");
	pthread_mutex_unlock(&power_lock);
	return NULL;
}

// A new client gets the current state, as ClientList.registerClient does.
// While the sensor lock is engaged it is told again 15 s later, through STANDBY: trackingservice's power monitor
// (BasePowerMonitor in libsensorclientutils.so) wakes to STANDBY by itself when it starts (temporarilyWake) and
// schedules SLEEP 120 s later, and it ignores a request for the state it holds ("Ignoring same state transition"), so
// unmounted alone, told before or after that wake, left the scheduled SLEEP in place (image 97: SLEEP 2 min after the
// start). STANDBY asks for SLEEP, which cancels the scheduled one and schedules its own 60 s later; unmounted right
// after it cancels that and keeps STANDBY. One way calls to one client arrive in order.
static void *power_announce(void *arg)
{
	AIBinder *client = arg;
	usleep(200 * 1000);   // after the registerClient reply
	pthread_mutex_lock(&power_lock);
	const int state = power_state;
	pthread_mutex_unlock(&power_lock);
	power_notify(client, state);
	if (state == PM_STATE_UNMOUNTED) {
		sleep(15);   // after the monitor's own wake (2 s at boot on image 97)
		pthread_mutex_lock(&power_lock);
		if (power_state == PM_STATE_UNMOUNTED && power_notify(client, PM_STATE_STANDBY) == STATUS_OK)
			power_notify(client, PM_STATE_UNMOUNTED);
		pthread_mutex_unlock(&power_lock);
	}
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

// ---- oculus.internal.IRuntimeIpcHelper (codes from BpRuntimeIpcHelper in libruntimeipchelper_interface-cpp.so) ----

enum { RIH_START_SERVICE = 1, RIH_GET_CURRENT_USER_ID };

static binder_status_t runtimeipc_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	switch (code) {
	case RIH_START_SERVICE:   // startService(package, service, bool): no apps here
		return reply_ok(out);
	case RIH_GET_CURRENT_USER_ID:
		return reply_int(out, 0);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- android.content.pm.IPackageManagerNative (Meta's code 14, from BpPackageManagerNative in Meta's libbinder.so) ----

enum { PMN_GET_VERSION_NAME_FOR_PACKAGE = 14 };

static binder_status_t package_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	binder_status_t r;
	switch (code) {
	case PMN_GET_VERSION_NAME_FOR_PACKAGE:   // getVersionNameForPackage(String16): unknown, empty
		if ((r = reply_ok(out))) return r;
		return AParcel_writeString(out, "", 0);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// ---- vros.preferences.IPreferencesService (codes from BpPreferencesService in Meta's libossdk.oculus.so) ----

enum {
	PS_SET_INTEGER = 1, PS_SET_DOUBLE, PS_SET_STRING, PS_SET_LONG, PS_SET_BOOLEAN, PS_SET_FLOAT,
	PS_GET_INTEGER, PS_GET_DOUBLE, PS_GET_STRING, PS_GET_LONG, PS_GET_BOOLEAN, PS_GET_FLOAT,
	PS_SET_INTEGER_CURRENT, PS_SET_DOUBLE_CURRENT, PS_SET_STRING_CURRENT, PS_SET_LONG_CURRENT, PS_SET_BOOLEAN_CURRENT, PS_SET_FLOAT_CURRENT,
	PS_GET_INTEGER_CURRENT, PS_GET_DOUBLE_CURRENT, PS_GET_STRING_CURRENT, PS_GET_LONG_CURRENT, PS_GET_BOOLEAN_CURRENT, PS_GET_FLOAT_CURRENT,
	PS_GET_TYPE,
	PS_SET_INTEGER_USER, PS_SET_DOUBLE_USER, PS_SET_STRING_USER, PS_SET_LONG_USER, PS_SET_BOOLEAN_USER, PS_SET_FLOAT_USER,
	PS_GET_INTEGER_USER, PS_GET_DOUBLE_USER, PS_GET_STRING_USER, PS_GET_LONG_USER, PS_GET_BOOLEAN_USER, PS_GET_FLOAT_USER,
	PS_RESET, PS_REGISTER_LISTENER, PS_UNREGISTER_LISTENER, PS_PROFILE,
};
// The value types in the order the calls name them in each group (integer, double, string, long, boolean, float).
enum { PT_INTEGER, PT_DOUBLE, PT_STRING, PT_LONG, PT_BOOLEAN, PT_FLOAT };
static const char *const kPrefTypeName[] = { "integer", "double", "string", "long", "boolean", "float" };

#define MAX_PREFS 64
#define MAX_PREF_LISTENERS 16
#define MAX_LISTENER_KEYS 16
struct pref { char *key; int type; int64_t i; double d; char *s; };   // i holds integer, long and boolean
struct pref_listener { AIBinder *binder; char *keys[MAX_LISTENER_KEYS]; int nkeys; };   // no keys: every key
static pthread_mutex_t pref_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pref prefs[MAX_PREFS];
static struct pref_listener pref_listeners[MAX_PREF_LISTENERS];
static AIBinder_Class *pref_listener_class;

#define PREFS_FILE "/data/vendor/q3s/preferences"

// Keep the values in the file, one per line: type, key, value (tab separated), written to a new file and renamed,
// so a crash leaves the old or the new list. Strings with tabs or line breaks are not kept. With pref_lock held.
static void prefs_save(void)
{
	FILE *f = fopen(PREFS_FILE ".new", "we");
	if (!f) { fprintf(stderr, "q3s-standins: %s: %s\n", PREFS_FILE ".new", strerror(errno)); return; }
	for (int i = 0; i < MAX_PREFS; i++) {
		const struct pref *p = &prefs[i];
		if (!p->key || strpbrk(p->key, "\t\n")) continue;
		if (p->type == PT_STRING) { if (!strpbrk(p->s, "\t\n")) fprintf(f, "%d\t%s\t%s\n", p->type, p->key, p->s); }
		else if (p->type == PT_DOUBLE || p->type == PT_FLOAT) fprintf(f, "%d\t%s\t%.17g\n", p->type, p->key, p->d);
		else fprintf(f, "%d\t%s\t%lld\n", p->type, p->key, (long long)p->i);
	}
	if (fflush(f) || fsync(fileno(f)) || fclose(f) || rename(PREFS_FILE ".new", PREFS_FILE))
		fprintf(stderr, "q3s-standins: %s not written: %s\n", PREFS_FILE, strerror(errno));
}

static struct pref *pref_find(const char *key)   // with pref_lock held
{
	for (int i = 0; i < MAX_PREFS; i++)
		if (prefs[i].key && !strcmp(prefs[i].key, key)) return &prefs[i];
	return NULL;
}

// Tell the listeners of a key that it changed: onChanged(vector<String16>), code 1, one way. With pref_lock held;
// a listener whose process died is dropped.
static void pref_notify(const char *key)
{
	for (int i = 0; i < MAX_PREF_LISTENERS; i++) {
		struct pref_listener *l = &pref_listeners[i];
		if (!l->binder) continue;
		bool wants = l->nkeys == 0;
		for (int k = 0; k < l->nkeys && !wants; k++) wants = !strcmp(l->keys[k], key);
		if (!wants) continue;
		AParcel *in = NULL, *out = NULL;
		if (AIBinder_prepareTransaction(l->binder, &in) != STATUS_OK) continue;
		AParcel_writeInt32(in, 1);
		AParcel_writeString(in, key, (int32_t)strlen(key));
		binder_status_t r = AIBinder_transact(l->binder, 1, &in, &out, FLAG_ONEWAY);
		if (out) AParcel_delete(out);
		if (r == STATUS_DEAD_OBJECT) {
			AIBinder_decStrong(l->binder);
			for (int k = 0; k < l->nkeys; k++) free(l->keys[k]);
			memset(l, 0, sizeof(*l));
		}
	}
}

// Store a value (with pref_lock held) and tell the listeners when it changed.
static void pref_store(const char *key, int type, int64_t i, double d, const char *str)
{
	struct pref *p = pref_find(key);
	if (!p) {
		for (int k = 0; k < MAX_PREFS && !p; k++)
			if (!prefs[k].key) p = &prefs[k];
		if (!p) { fprintf(stderr, "q3s-standins: preferences full, %s dropped\n", key); return; }
		p->key = strdup(key);
		p->type = -1;
	}
	bool changed = p->type != type || p->i != i || p->d != d || (type == PT_STRING && (!p->s || strcmp(p->s, str ? str : "")));
	free(p->s);
	p->s = type == PT_STRING ? strdup(str ? str : "") : NULL;
	p->type = type;
	p->i = i;
	p->d = d;
	if (changed) {
		pref_notify(key);
		prefs_save();
	}
}

// A failed read or call: an AIDL exception, as a client sees a refusal. The callers fall back to their defaults.
static binder_status_t pref_fail(AParcel *out, binder_exception_t ex)
{
	AStatus *st = AStatus_fromExceptionCode(ex);
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

static binder_status_t pref_get(AParcel *out, const char *key, int type)
{
	pthread_mutex_lock(&pref_lock);
	struct pref *p = key ? pref_find(key) : NULL;
	binder_status_t r;
	bool numeric = p && p->type != PT_STRING && type != PT_STRING;
	if (!p || (!numeric && p->type != type)) {
		pthread_mutex_unlock(&pref_lock);
		printf("q3s-standins: preference %s (%s) not set\n", key ? key : "?", kPrefTypeName[type]);
		fflush(stdout);
		return pref_fail(out, EX_ILLEGAL_ARGUMENT);
	}
	double d = (p->type == PT_DOUBLE || p->type == PT_FLOAT) ? p->d : (double)p->i;
	int64_t i = (p->type == PT_DOUBLE || p->type == PT_FLOAT) ? (int64_t)p->d : p->i;
	char *str = p->s ? strdup(p->s) : NULL;
	pthread_mutex_unlock(&pref_lock);
	printf("q3s-standins: preference %s read as %s\n", key, kPrefTypeName[type]);
	fflush(stdout);
	if ((r = reply_ok(out))) { free(str); return r; }
	switch (type) {
	case PT_INTEGER: r = AParcel_writeInt32(out, (int32_t)i); break;
	case PT_LONG: r = AParcel_writeInt64(out, i); break;
	case PT_BOOLEAN: r = AParcel_writeBool(out, i != 0); break;
	case PT_DOUBLE: r = AParcel_writeDouble(out, d); break;
	case PT_FLOAT: r = AParcel_writeFloat(out, (float)d); break;
	default: r = AParcel_writeString(out, str, (int32_t)strlen(str)); break;
	}
	free(str);
	return r;
}

// A set call: the value of the call's type, then the user id for the per-user calls (ignored: one user).
static binder_status_t pref_set(const AParcel *in, AParcel *out, const char *key, int type)
{
	int32_t i32 = 0;
	int64_t i64 = 0;
	bool b = false;
	double d = 0;
	float f = 0;
	char *str = NULL;
	switch (type) {
	case PT_INTEGER: AParcel_readInt32(in, &i32); i64 = i32; break;
	case PT_LONG: AParcel_readInt64(in, &i64); break;
	case PT_BOOLEAN: AParcel_readBool(in, &b); i64 = b; break;
	case PT_DOUBLE: AParcel_readDouble(in, &d); break;
	case PT_FLOAT: AParcel_readFloat(in, &f); d = f; break;
	default: str = read_string(in); break;
	}
	if (!key) { free(str); return pref_fail(out, EX_ILLEGAL_ARGUMENT); }
	printf("q3s-standins: preference %s set (%s)\n", key, kPrefTypeName[type]);
	fflush(stdout);
	pthread_mutex_lock(&pref_lock);
	pref_store(key, type, i64, d, str);
	pthread_mutex_unlock(&pref_lock);
	free(str);
	return reply_ok(out);
}

static binder_status_t prefs_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	binder_status_t r;
	if (code >= PS_SET_INTEGER && code <= PS_GET_FLOAT_USER && code != PS_GET_TYPE) {
		// Three groups of six setters and six getters (plain, Current, User), each in the order of the value types.
		unsigned int g = code < PS_GET_TYPE ? code - PS_SET_INTEGER : code - PS_SET_INTEGER - 1;
		unsigned int in_group = g % 12;
		char *key = read_string(in);
		if (in_group < 6) r = pref_set(in, out, key, (int)in_group);
		else r = pref_get(out, key, (int)in_group - 6);
		free(key);
		return r;
	}
	switch (code) {
	case PS_GET_TYPE: {   // the type numbering of Meta's service is not known: refused, and logged to learn who asks
		char *key = read_string(in);
		printf("q3s-standins: preference type of %s asked, refused\n", key ? key : "?");
		fflush(stdout);
		free(key);
		return pref_fail(out, EX_UNSUPPORTED_OPERATION);
	}
	case PS_RESET: {
		char *key = read_string(in);
		pthread_mutex_lock(&pref_lock);
		struct pref *p = key ? pref_find(key) : NULL;
		if (p) {
			free(p->key);
			free(p->s);
			memset(p, 0, sizeof(*p));
			pref_notify(key);
			prefs_save();
		}
		pthread_mutex_unlock(&pref_lock);
		free(key);
		return reply_ok(out);
	}
	case PS_REGISTER_LISTENER: {   // (IPreferencesListener, vector<String16> keys, bool)
		AIBinder *l = NULL;
		int32_t n = 0;
		if (AParcel_readStrongBinder(in, &l) != STATUS_OK || !l) return pref_fail(out, EX_NULL_POINTER);
		if (!AIBinder_associateClass(l, pref_listener_class)) { AIBinder_decStrong(l); return pref_fail(out, EX_ILLEGAL_ARGUMENT); }
		AParcel_readInt32(in, &n);
		pthread_mutex_lock(&pref_lock);
		struct pref_listener *slot = NULL;
		for (int i = 0; i < MAX_PREF_LISTENERS && !slot; i++)
			if (!pref_listeners[i].binder) slot = &pref_listeners[i];
		if (slot) {
			slot->binder = l;
			for (int32_t k = 0; k < n; k++) {
				char *key = read_string(in);
				if (key && slot->nkeys < MAX_LISTENER_KEYS) slot->keys[slot->nkeys++] = key;
				else free(key);
			}
			printf("q3s-standins: preferences listener for %d keys%s%s\n", slot->nkeys, slot->nkeys ? ", first " : "",
			       slot->nkeys ? slot->keys[0] : "");
		} else {
			AIBinder_decStrong(l);
			printf("q3s-standins: preferences listener refused, list full\n");
		}
		fflush(stdout);
		pthread_mutex_unlock(&pref_lock);
		return reply_ok(out);
	}
	case PS_UNREGISTER_LISTENER: {
		AIBinder *l = NULL;
		if (AParcel_readStrongBinder(in, &l) != STATUS_OK || !l) return reply_ok(out);
		pthread_mutex_lock(&pref_lock);
		for (int i = 0; i < MAX_PREF_LISTENERS; i++) {
			struct pref_listener *pl = &pref_listeners[i];
			if (!pl->binder || pl->binder != l) continue;
			AIBinder_decStrong(pl->binder);
			for (int k = 0; k < pl->nkeys; k++) free(pl->keys[k]);
			memset(pl, 0, sizeof(*pl));
		}
		pthread_mutex_unlock(&pref_lock);
		AIBinder_decStrong(l);
		return reply_ok(out);
	}
	case PS_PROFILE:   // a debugging call of Meta's service
		return reply_ok(out);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

// The values kept from earlier boots, then the user's mains frequency (q3s-androidbase, through the supervisor's
// property) as Horizon's user setting. Before the service is registered: no listeners yet.
static void prefs_load(void)
{
	FILE *f = fopen(PREFS_FILE, "re");
	char line[512];
	int n = 0;
	pthread_mutex_lock(&pref_lock);
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
		if (!t2) continue;
		*t1 = *t2 = 0;
		int type = atoi(line);
		const char *key = t1 + 1, *v = t2 + 1;
		if (type < PT_INTEGER || type > PT_FLOAT || !*key) continue;
		pref_store(key, type, (type == PT_DOUBLE || type == PT_FLOAT || type == PT_STRING) ? 0 : strtoll(v, NULL, 10),
			   (type == PT_DOUBLE || type == PT_FLOAT) ? strtod(v, NULL) : 0, type == PT_STRING ? v : NULL);
		n++;
	}
	if (f) fclose(f);
	char hz[PROP_VALUE_MAX] = "";
	__system_property_get("ro.q3s.mains_frequency_user", hz);
	if (atoi(hz) == 50 || atoi(hz) == 60) {
		pref_store("electric_grid_line_frequency", PT_INTEGER, atoi(hz), 0, NULL);
	} else {   // the user setting belongs to SteamOS's file: gone there, gone here
		struct pref *u = pref_find("electric_grid_line_frequency");
		if (u) { free(u->key); free(u->s); memset(u, 0, sizeof(*u)); prefs_save(); }
	}
	// Horizon's value for a key that trackingservice reads at start before anyone sets it: travel mode off (on
	// Horizon it is a user switch for moving vehicles).
	if (!pref_find("travel_mode")) pref_store("travel_mode", PT_BOOLEAN, 0, 0, NULL);
	pthread_mutex_unlock(&pref_lock);
	printf("q3s-standins: preferences: %d kept from earlier boots, user mains frequency %s\n", n, hz[0] ? hz : "not set");
	fflush(stdout);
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
	add_service("oculus.internal.IRuntimeIpcHelper", runtimeipc_tx, "runtimeipchelper", false);
	add_service("android.content.pm.IPackageManagerNative", package_tx, "package_native", false);
	pref_listener_class = AIBinder_Class_define("vros.preferences.IPreferencesListener", on_create, on_destroy, no_tx);
	prefs_load();
	add_service("vros.preferences.IPreferencesService", prefs_tx, "PreferencesService", false);
	pthread_t pl;
	if (pthread_create(&pl, NULL, power_wake_listener, NULL) == 0) pthread_detach(pl);
	pthread_t pw;
	if (pthread_create(&pw, NULL, power_lock_watch, NULL) == 0) pthread_detach(pw);
	pool_start();
	pool_join();
	return 0;
}
