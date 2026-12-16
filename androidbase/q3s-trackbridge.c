// q3s-trackbridge: a tracking client of Meta's trackingservice, through its memory broker, and the hand-off of the
// head tracking region to SteamVR's driver.
//
// It registers its own ITrackingServiceClient binder, asks IMemoryBrokerService for the file descriptor of the
// HEAD_TRACKER region (getSharedMemoryFileDescriptor, code 1, with the region type as a byte) and checks it.
// Interface details come from Meta's NDK library memorybrokerservice-aidl-V2-ndk_platform.so: the reply is a status
// header, a non-null marker, then a MemoryAllocation (size, ParcelFileDescriptor, total size, data size, data
// offset). Region types from trackingservice: CONTROLLER 3, HAND_TRACKER 6, HEAD_TRACKER 7. The broker gives the
// region only to the client with VR focus, which q3s-standins gives to this program by name.
//
// Then it serves the descriptor to driver_q3s over an abstract Unix socket, as include/q3s_headregion.h describes
// (with the region layout). The driver maps the region itself, so no program copies poses. When Meta's tracker
// dies, the region goes with it: the bridge exits, the supervisor starts it again, and the driver's connection
// closes, so it connects again for the new region.
//
// It also tells the driver whether the headset is worn. Meta's sensors HAL reads the proximity sensor (through
// SyncBoss) and reports PROX_ON and PROX_OFF to callbacks registered on vendor.oculus.hardware.sensors_java@1.0::
// IPowerstate/default (HIDL), as Meta's framework does (oculus.internal.MountEventNotifier). The bridge registers one
// over hwbinder (q3s-hidl.h) and sends each change to the connected drivers (q3s_presence_msg). IPowerstate methods:
// 1 registerPowerstateCallback, 2 unregisterPowerstateCallback, 3 isMounted, 4 setBackoff, 5 setEnabled; the
// callback's method 1 is notifyPowerstateEvent(int32), one way. A new callback first gets the current state. The
// HAL passes events on only after a client calls setEnabled(true), which the bridge does first.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system.
// Usage: q3s-trackbridge                 serve the region
//        q3s-trackbridge --print <s>     print the newest state twice a second for <s> seconds (check T3), then exit
//        q3s-trackbridge --probe <type>  ask for any region (CONTROLLER 3, HAND_TRACKER 6, ...), print its sizes and the
//                                        first bytes of its data, then exit (to learn a region before using it)
//        q3s-trackbridge --fidelity <feature> <level> [s]  ask Meta's tracking fidelity service for a feature at a
//                                        fidelity level (setFeatureFidelity), hold it for <s> seconds, then exit
//        q3s-trackbridge --powerstate <s>  print isMounted and the powerstate events for <s> seconds, then exit
//        q3s-trackbridge --probe-env     dump the tracking environment's shared memory (read only), then exit
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "q3s_headregion.h"
#include "q3s-hidl.h"

#define BROKER_NAME "oculus.internal.tracking.IMemoryBrokerService/default"
#define BROKER_DESCRIPTOR "oculus.internal.tracking.IMemoryBrokerService"
#define CLIENT_DESCRIPTOR "oculus.internal.tracking.ITrackingServiceClient"
#define BROKER_GET_SHARED_MEMORY_FD 1
#define FIDELITY_NAME "oculus.internal.ITrackingFidelityService/default"
#define FIDELITY_DESCRIPTOR "oculus.internal.ITrackingFidelityService"
#define FIDELITY_SET_FEATURE_FIDELITY 1   // setFeatureFidelity(int feature, int fidelity) -> bool, from libossdk's proxy
#define REGION_HEAD_TRACKER 7
#define REGION_CONTROLLER 3
#define REGION_HAND_TRACKER 6
#define HAND_SKELETON_FILE "/system/etc/handtracking/runtime/common/defaultfbx_restSkeletons.msgpack"
#define FEATURE_HANDS 1
#define FEATURE_CONSTELLATION 10   // controller tracking (constellation), from the fidelity service's catalog
#define FIDELITY_OFF 0
#define FIDELITY_HIGH 5
#define ASHMEM_GET_SIZE _IO(0x77, 4)   // the broker's regions are ashmem: fstat gives no size
#define MAX_PEERS 8
#define POWERSTATE_FQNAME "vendor.oculus.hardware.sensors_java@1.0::IPowerstate"
#define POWERSTATE_CALLBACK "vendor.oculus.hardware.sensors_java@1.0::IPowerstateCallback"
#define POWERSTATE_REGISTER 1
#define POWERSTATE_IS_MOUNTED 3
#define POWERSTATE_SET_ENABLED 5
#define POWERSTATE_NOTIFY 1   // IPowerstateCallback::notifyPowerstateEvent
#define POWERSTATE_PROX_ON 2
#define POWERSTATE_PROX_OFF 3

static AIBinder *(*sm_wait)(const char *);
static AIBinder *(*sm_check)(const char *);   // does not wait for the service
static void room_memory(void);

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

// ITrackingServiceClient has no methods of its own; it only names the client to the broker.
static binder_status_t no_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b; (void)code; (void)in; (void)out;
	return STATUS_UNKNOWN_TRANSACTION;
}

static void on_broker_death(void *cookie)
{
	(void)cookie;
	fprintf(stderr, "q3s-trackbridge: trackingservice died; exiting so that the region is asked for again\n");
	_exit(1);
}

static double clock_s(clockid_t id)
{
	struct timespec t;
	clock_gettime(id, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

// Ask the broker for one region. Returns the descriptor, or -1. fields: total size, data size, data offset.
static int get_region(AIBinder *broker, AIBinder *client, int8_t type, int32_t fields[3])
{
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(broker, &in) != STATUS_OK) return -1;
	AParcel_writeStrongBinder(in, client);
	AParcel_writeByte(in, type);
	binder_status_t r = AIBinder_transact(broker, BROKER_GET_SHARED_MEMORY_FD, &in, &out, 0);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: transact failed: %d\n", r); return -1; }
	AStatus *st = NULL;
	int fd = -1;
	if (AParcel_readStatusHeader(out, &st) != STATUS_OK || !AStatus_isOk(st)) {
		fprintf(stderr, "q3s-trackbridge: broker refused region %d: %s\n", type, st ? AStatus_getDescription(st) : "?");
		goto done;
	}
	int32_t present = 0, psize = 0;
	AParcel_readInt32(out, &present);
	if (!present) { fprintf(stderr, "q3s-trackbridge: no allocation returned\n"); goto done; }
	AParcel_readInt32(out, &psize);
	if (AParcel_readParcelFileDescriptor(out, &fd) != STATUS_OK) fd = -1;
	for (int i = 0; i < 3; i++) AParcel_readInt32(out, &fields[i]);
	printf("q3s-trackbridge: region %d: total %d, data %d at offset %d\n", type, fields[0], fields[1], fields[2]);
done:
	if (st) AStatus_delete(st);
	AParcel_delete(out);
	return fd;
}

static float qlen2(const uint8_t *p)
{
	float q[4];
	memcpy(q, p, sizeof(q));
	return q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
}

static void print_state(int round, uint32_t seq, int32_t status, const uint8_t *e)
{
	float q[4], p[3];
	int64_t t;
	memcpy(q, e + Q3S_HTS_ORIENTATION, 16);
	memcpy(p, e + Q3S_HTS_POSITION, 12);
	memcpy(&t, e + Q3S_HTS_TIME, 8);
	printf("round %d: seq %u, status %d, valid %d, t %.6f s, q (%.5f %.5f %.5f %.5f) |q|^2 %.5f, p (%.4f %.4f %.4f) m\n",
	       round, seq, status, e[Q3S_HTS_VALID], t * 1e-9, q[0], q[1], q[2], q[3], qlen2(e + Q3S_HTS_ORIENTATION), p[0], p[1], p[2]);
	fflush(stdout);
}

// The clock of the state times: the one that the newest state's time is closest to (Meta calls it the tracking
// clock). Both are read around the state; the newest state is at most a few milliseconds old.
static int state_clock(const uint8_t *data)
{
	uint8_t s[Q3S_HTS_SIZE];
	int64_t t;
	q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, s);
	memcpy(&t, s + Q3S_HTS_TIME, 8);
	double mono = clock_s(CLOCK_MONOTONIC) - t * 1e-9, boot = clock_s(CLOCK_BOOTTIME) - t * 1e-9;
	printf("q3s-trackbridge: newest state is %.3f ms behind CLOCK_MONOTONIC, %.3f ms behind CLOCK_BOOTTIME\n", mono * 1e3, boot * 1e3);
	return (mono >= -0.001 && mono < 0.1) ? CLOCK_MONOTONIC : (boot >= -0.001 && boot < 0.1) ? CLOCK_BOOTTIME : -1;
}

static int print_mode(const uint8_t *data, double seconds)
{
	double start = clock_s(CLOCK_MONOTONIC), end = start + seconds;
	uint32_t first = 0;
	int round = 0;
	while (clock_s(CLOCK_MONOTONIC) < end) {
		uint8_t state[Q3S_HTS_SIZE];
		int32_t status = 0;
		uint32_t seq = q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, state);
		q3s_read_latest(data + Q3S_HEAD_STATUS_OFFSET, 8, sizeof(status), &status);
		if (round == 0) first = seq;
		print_state(round++, seq, status, state);
		usleep(500 * 1000);
	}
	uint8_t state[Q3S_HTS_SIZE];
	uint32_t last = q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, state);
	double dt = clock_s(CLOCK_MONOTONIC) - start;
	printf("q3s-trackbridge: %u state updates in %.1f s (%.0f Hz)\n", last - first, dt, (last - first) / dt);
	return 0;
}

// Powerstate events, from Meta's framework (PowerstateEventNotifier); 9 and 10 are not named there.
static const char *powerstate_name(int32_t e)
{
	static const char *const names[] = { "SYSTEM_UP", "SYSTEM_DOWN", "PROX_ON", "PROX_OFF", "GENERIC_WAKE", "BUTTONS",
		"IMU_MOTION", "HMD_CONNECT", "PAIRING", "?", "?", "HMD_DISCONNECT", "STANDBY", "PAIRED", "UNPAIRED" };
	return e >= 0 && e < (int32_t)(sizeof(names) / sizeof(names[0])) ? names[e] : "?";
}

static struct hidl_conn ps_conn = { .fd = -1 };
// Presence, as Horizon decides it on the Quest 3S (VrPowerManagerService): the proximity state from Meta's sensor
// service (PROX_ON / PROX_OFF; on this device only the PROX_ON every client gets at registration, the MCU's
// proximity is not armed), and the activity monitor's idle notices (the headset lies still: taken off; it moves
// again: put on), which reach q3s-standins as IVrPowerManager calls and come here on @q3s-activity. Worn unless
// proximity says off or the headset is idle.
static int ps_prox = -1;          // -1 until the sensor service says, then 0 or 1
static int ps_active = 1;         // 0 after notifyDeviceIdle, 1 after notifyDeviceNotIdle (and until told)
static int ps_activity_known;     // an idle notice has arrived
static int ps_worn = -1;          // what the drivers were last told; -1 before anything is known
static int ps_peers[MAX_PEERS];   // the drivers to tell (serve's connections)
static int ps_npeers;

static int send_presence(int peer)
{
	struct q3s_presence_msg m = { Q3S_PRESENCE_MAGIC, (uint32_t)ps_worn, 0 };
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	m.time = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
	return send(peer, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)sizeof(m) ? 0 : -1;
}

// Recompute presence from both sources and tell the drivers if it changed (as Meta's MountEventNotifier, changes
// only). Nothing is said before either source is known.
static void update_presence(const char *why)
{
	if (ps_prox < 0 && !ps_activity_known) return;
	const int worn = ps_prox == 0 ? 0 : ps_active;
	if (worn == ps_worn) return;
	ps_worn = worn;
	printf("q3s-trackbridge: the headset is %s (%s)\n", worn ? "worn" : "not worn", why);
	fflush(stdout);
	for (int i = 0; i < ps_npeers; i++) send_presence(ps_peers[i]);
}

// The tracker's floor estimate (task 45, q3s_headregion.h): Meta's tracking environment region, mapped once by
// serve(). The drivers get the floor at connect and each time it becomes valid or invalid or moves by 1 cm or more.
static const uint8_t *env_map;
static int fl_valid = -1;   // what the drivers were last told; -1 before the first read
static float fl_floor;

static int send_floor(int peer)
{
	struct q3s_floor_msg m = { Q3S_FLOOR_MAGIC, (uint32_t)(fl_valid > 0), fl_valid > 0 ? fl_floor : 0.0f, 0, 0 };
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	m.time = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
	return send(peer, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)sizeof(m) ? 0 : -1;
}

static void check_floor(void)
{
	if (!env_map) return;
	float f;
	q3s_read_latest(env_map, Q3S_ENV_FLOOR_OFFSET, sizeof(f), &f);
	// Below where tracking started, by 10 cm to 3 m: the region holds 0 before the tracker first fills it.
	const int valid = isfinite(f) && f > -3.0f && f < -0.1f;
	if (valid == fl_valid && (!valid || fabsf(f - fl_floor) < 0.01f)) return;
	fl_valid = valid;
	if (valid) fl_floor = f;
	if (valid) printf("q3s-trackbridge: floor at %.3f m in tracking space\n", fl_floor);
	else printf("q3s-trackbridge: no floor estimate (the headset is not worn yet)\n");
	fflush(stdout);
	for (int i = 0; i < ps_npeers; i++) send_floor(ps_peers[i]);
}

// The drivers may also report motion on their connection (one byte '1'), see serve().
// The activity socket, for q3s-standins' idle notices: one byte per datagram, '0' idle, '1' active. Only root and
// system (uid 0, 1000) are listened to, so no other process can make the headset look taken off.
// The wake to q3s-standins' VR power manager (abstract socket @q3s-vrpm): it moves from standby back to mounted,
// so trackingservice runs its activity monitor again (it reports nothing more after one idle notice until then).
static void wake_send(void)
{
	static int sock = -1;
	if (sock < 0) sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) return;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	static const char name[] = "q3s-vrpm";
	memcpy(a.sun_path + 1, name, sizeof(name) - 1);
	const char c = '1';
	if (sendto(sock, &c, 1, MSG_NOSIGNAL, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof(name) - 1)) != 1)
		fprintf(stderr, "q3s-trackbridge: wake notice not delivered to the power manager: %s\n", strerror(errno));
}

static int activity_open(void)
{
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	static const char name[] = "q3s-activity";
	memcpy(a.sun_path + 1, name, sizeof(name) - 1);
	const int on = 1;
	if (s < 0 || setsockopt(s, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) < 0 ||
	    bind(s, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof(name) - 1)) < 0) {
		fprintf(stderr, "q3s-trackbridge: socket @%s: %s; idle notices are not used\n", name, strerror(errno));
		if (s >= 0) close(s);
		return -1;
	}
	return s;
}

static void activity_read(int s)
{
	for (;;) {
		char c;
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(struct ucred))]; } u;
		struct iovec v = { &c, 1 };
		struct msghdr msg = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
		if (recvmsg(s, &msg, MSG_DONTWAIT) != 1) return;
		const struct ucred *cr = NULL;
		for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h))
			if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS) cr = (const struct ucred *)CMSG_DATA(h);
		if (!cr || (cr->uid != 0 && cr->uid != 1000) || (c != '0' && c != '1')) {
			fprintf(stderr, "q3s-trackbridge: ignored an activity notice (pid %d, uid %d)\n", cr ? cr->pid : -1, cr ? (int)cr->uid : -1);
			continue;
		}
		ps_active = c == '1';
		ps_activity_known = 1;
		update_presence(ps_active ? "moving again" : "lying still");
	}
}

static int on_powerstate(void *ctx, uint32_t code, const uint8_t *data, size_t len)
{
	(void)ctx;
	int32_t e;
	if (code != POWERSTATE_NOTIFY || len < 4) return -1;
	memcpy(&e, data, 4);
	printf("q3s-trackbridge: powerstate event %d (%s)\n", e, powerstate_name(e));
	if (e != POWERSTATE_PROX_ON && e != POWERSTATE_PROX_OFF) return 0;
	ps_prox = e == POWERSTATE_PROX_ON;
	update_presence("proximity");
	return 0;
}

static void on_powerstate_death(void *ctx, uint64_t cookie)
{
	(void)ctx; (void)cookie;
	fprintf(stderr, "q3s-trackbridge: the sensors HAL died; exiting so that the callback is registered again\n");
	_exit(1);
}

// Register the powerstate callback. Returns the hwbinder descriptor to poll, or -1 (then nobody is told about
// presence, and the driver keeps the headset worn).
static int powerstate_start(void)
{
	ps_conn.cb_descriptor = POWERSTATE_CALLBACK;
	ps_conn.on_call = on_powerstate;
	ps_conn.on_death = on_powerstate_death;
	if (hidl_open(&ps_conn) < 0) { fprintf(stderr, "q3s-trackbridge: /dev/hwbinder: %s\n", strerror(errno)); return -1; }
	uint32_t ps = 0;
	for (int attempt = 0; attempt < 10 && !ps; attempt++) {
		ps = hidl_get_service(&ps_conn, POWERSTATE_FQNAME, "default");
		if (!ps) sleep(1);
	}
	if (!ps) { fprintf(stderr, "q3s-trackbridge: no %s/default\n", POWERSTATE_FQNAME); return -1; }
	struct hidl_parcel p = { 0 };
	hidl_token(&p, POWERSTATE_FQNAME);
	uint8_t out[16];
	size_t n = sizeof(out);
	int32_t mounted = -1;
	if (hidl_call(&ps_conn, ps, POWERSTATE_IS_MOUNTED, &p, 0, out, &n) == 0 && n >= 8) memcpy(&mounted, out + 4, 4);
	printf("q3s-trackbridge: IPowerstate isMounted: %d\n", mounted);
	// The HAL's reader thread drops every SyncBoss powerstate event, and keeps isMounted at its start value,
	// until a client enables them (setEnabled sets that one flag, nothing more; seen in the HAL's code).
	memset(&p, 0, sizeof(p));
	hidl_token(&p, POWERSTATE_FQNAME);
	hidl_i32(&p, 1);
	int r = hidl_call(&ps_conn, ps, POWERSTATE_SET_ENABLED, &p, 0, NULL, NULL);
	if (r < 0) { fprintf(stderr, "q3s-trackbridge: IPowerstate setEnabled failed: %d\n", r); return -1; }
	memset(&p, 0, sizeof(p));
	hidl_token(&p, POWERSTATE_FQNAME);
	hidl_local_binder(&p);
	r = hidl_call(&ps_conn, ps, POWERSTATE_REGISTER, &p, 0, NULL, NULL);
	if (r < 0) { fprintf(stderr, "q3s-trackbridge: registerPowerstateCallback failed: %d\n", r); return -1; }
	hidl_link_to_death(&ps_conn, ps, 1);
	printf("q3s-trackbridge: powerstate callback registered\n");
	struct pollfd pf = { ps_conn.fd, POLLIN, 0 };
	if (poll(&pf, 1, 500) == 1) hidl_run(&ps_conn, NULL);   // the current state, which the sensor service sends at once
	return ps_conn.fd;
}

static int powerstate_mode(double seconds)
{
	int fd = powerstate_start();
	if (fd < 0) return 1;
	double end = clock_s(CLOCK_MONOTONIC) + seconds;
	for (double now; (now = clock_s(CLOCK_MONOTONIC)) < end;) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, (int)((end - now) * 1000) + 1) == 1) hidl_run(&ps_conn, NULL);
	}
	return 0;
}

static int send_region(int peer, int fd, const struct q3s_region_msg *m)
{
	struct iovec iov = { (void *)m, sizeof(*m) };
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct msghdr msg = { 0 };
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);
	struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return sendmsg(peer, &msg, MSG_NOSIGNAL) == (ssize_t)sizeof(*m) ? 0 : -1;
}

static const uint8_t *env_open(int *psize);
static int set_fidelity(AIBinder *svc, int feature, int level);

// Hands on while at least one connected driver asked for them ('H'), off otherwise (fid: the fidelity service).
static void update_hands(AIBinder *fid, int *held, const int *want, int npeers)
{
	int any = 0;
	for (int i = 0; i < npeers; i++) any |= want[i];
	if (!fid || any == *held) return;
	if (set_fidelity(fid, FEATURE_HANDS, any ? FIDELITY_HIGH : FIDELITY_OFF) != 0) return;   // tried again next round
	*held = any;
	printf("q3s-trackbridge: hands %s\n", any ? "on (a driver asked)" : "off");
}

// Controller tracking only while a controller is listed (task 33.5.1). Meta's tracker asks for constellation (controller
// tracking) at level 5 on its own, and with hands on the fidelity service then picks the shared camera mode
// handsAndControllersFlood (cameras 23 Hz); with constellation at 0 it picks the hands-only mode lowLightHandsDoubleFlood
// (28 Hz), as Horizon runs without controllers. A slot of the controller region lists a controller when its record's id
// is neither 0 nor all ones (the record layout of steamvr/driver_q3s/src/controllers.h).
#define CTRL_RECORD_BASE 0x950u
#define CTRL_RECORD_STRIDE 0x114u
#define CTRL_RECORD_SIZE 0x80u
#define CTRL_SLOTS 3
static void update_constellation(AIBinder *fid, int *held, const uint8_t *cdata)
{
	if (!fid || !cdata) return;
	int listed = 0;
	for (int k = 0; k < CTRL_SLOTS; k++) {
		uint8_t raw[CTRL_RECORD_SIZE];
		uint64_t id;
		q3s_read_latest(cdata + CTRL_RECORD_BASE + CTRL_RECORD_STRIDE * k, 8, CTRL_RECORD_SIZE, raw);
		memcpy(&id, raw, sizeof(id));
		if (id != 0 && id != ~0ull) listed = 1;
	}
	const int level = listed ? FIDELITY_HIGH : FIDELITY_OFF;
	if (level == *held) return;
	if (set_fidelity(fid, FEATURE_CONSTELLATION, level) != 0) return;   // tried again next round
	*held = level;
	printf("q3s-trackbridge: controller tracking %s\n", listed ? "on (a controller is listed)" : "off (no controller listed)");
	fflush(stdout);
}

// fd/m: the head region; hfd/hm: the hand region (hfd -1 when the tracker gave none); fid: the fidelity service or NULL.
static int serve(int fd, const struct q3s_region_msg *m, int hfd, const struct q3s_region_msg *hm, int cfd,
                 const struct q3s_region_msg *cm, AIBinder *fid)
{
	int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	memcpy(a.sun_path + 1, Q3S_REGION_SOCKET, strlen(Q3S_REGION_SOCKET));
	socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(Q3S_REGION_SOCKET));
	if (ls < 0 || bind(ls, (struct sockaddr *)&a, alen) < 0 || listen(ls, 4) < 0) {
		fprintf(stderr, "q3s-trackbridge: socket @%s: %s\n", Q3S_REGION_SOCKET, strerror(errno));
		return 1;
	}
	printf("q3s-trackbridge: serving the head region on @%s\n", Q3S_REGION_SOCKET);
	fflush(stdout);
	int hb = powerstate_start();
	int act = activity_open();
	int env_size = 0;
	env_map = env_open(&env_size);
	printf("q3s-trackbridge: %s\n", env_map ? "reading the tracker's floor estimate" : "no tracking environment region; no floor");
	// pf[0]: new drivers; pf[1]: hwbinder, pf[2]: idle notices (each ignored when -1); pf[3...]: the drivers.
	enum { kFirstPeer = 3 };
	struct pollfd pf[kFirstPeer + MAX_PEERS];
	int npeers = 0;
	int want_hands[MAX_PEERS] = { 0 };
	int hands_held = 1;   // unknown after an earlier bridge (the setting outlives its caller): turn it off first
	update_hands(fid, &hands_held, want_hands, 0);
	int constellation_held = -1;   // unknown: set at the first round
	const uint8_t *cdata = NULL;
	if (cfd >= 0) {
		void *cmap = mmap(NULL, cm->map_size, PROT_READ, MAP_SHARED, cfd, 0);
		if (cmap != MAP_FAILED) cdata = (const uint8_t *)cmap + cm->data_offset;
		else fprintf(stderr, "q3s-trackbridge: controller region not mapped: %s\n", strerror(errno));
	}
	for (;;) {
		pf[0] = (struct pollfd){ ls, POLLIN, 0 };
		pf[1] = (struct pollfd){ hb, POLLIN, 0 };
		pf[2] = (struct pollfd){ act, POLLIN, 0 };
		if (poll(pf, (nfds_t)(kFirstPeer + npeers), 500) < 0) { if (errno == EINTR) continue; return 1; }
		for (int i = kFirstPeer + npeers - 1; i >= kFirstPeer; i--) {
			if (!(pf[i].revents & (POLLHUP | POLLERR | POLLIN))) continue;
			char b[16];
			ssize_t n = (pf[i].revents & POLLIN) ? recv(pf[i].fd, b, sizeof(b), MSG_DONTWAIT) : 0;
			if (n > 0) {
				// A driver that uses hands asks for them; it gets the hand region in reply (an older driver, which
				// never asks, takes any message it does not know for a lost connection).
				if (memchr(b, Q3S_HAND_REQUEST, (size_t)n) && !want_hands[i - kFirstPeer] && hfd >= 0 &&
				    send_region(pf[i].fd, hfd, hm) == 0)
					want_hands[i - kFirstPeer] = 1;
				// The controller region (task 17.2), for a driver with controller devices.
				if (memchr(b, Q3S_CONTROLLER_REQUEST, (size_t)n) && cfd >= 0)
					send_region(pf[i].fd, cfd, cm);
				// Meta's rest hand skeletons, read only, for the driver's hand skeleton (task 33.3).
				if (memchr(b, Q3S_SKELETON_REQUEST, (size_t)n)) {
					int sfd = open(HAND_SKELETON_FILE, O_RDONLY | O_CLOEXEC);
					struct stat sst;
					if (sfd >= 0 && fstat(sfd, &sst) == 0 && sst.st_size > 0) {
						struct q3s_region_msg sm = { Q3S_REGION_MAGIC, Q3S_REGION_VERSION, Q3S_SKELETON_TYPE, (uint32_t)sst.st_size, 0,
							(uint32_t)sst.st_size, 0, 0 };
						send_region(pf[i].fd, sfd, &sm);
					} else {
						fprintf(stderr, "q3s-trackbridge: no hand skeleton file %s\n", HAND_SKELETON_FILE);
					}
					if (sfd >= 0) close(sfd);
				}
				// A driver saw the headset move while it counted as not worn (the head pose: picked up). Meta's
				// activity monitor reports no motion after its idle notice here, so this is the way back to worn.
				if (memchr(b, '1', (size_t)n)) {
					ps_active = 1;
					ps_activity_known = 1;
					update_presence("moving again, head pose");
					wake_send();
				}
				continue;
			}
			close(pf[i].fd);
			pf[i] = pf[kFirstPeer + --npeers];
			want_hands[i - kFirstPeer] = want_hands[npeers];
			want_hands[npeers] = 0;
			printf("q3s-trackbridge: a client left (%d connected)\n", npeers);
		}
		ps_npeers = npeers;
		for (int i = 0; i < npeers; i++) ps_peers[i] = pf[kFirstPeer + i].fd;
		update_hands(fid, &hands_held, want_hands, npeers);
		update_constellation(fid, &constellation_held, cdata);
		check_floor();
		// Room memory every 30 s until this room's anchor is persisted (task 45.1d).
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		static time_t room_at;
		if (now.tv_sec >= room_at) { room_at = now.tv_sec + 30; room_memory(); }
		if (pf[1].revents & POLLIN) hidl_run(&ps_conn, NULL);
		if (pf[2].revents & POLLIN) activity_read(act);
		if (!(pf[0].revents & POLLIN)) continue;
		int p = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
		if (p < 0) continue;
		struct ucred cr;
		socklen_t cl = sizeof(cr);
		if (getsockopt(p, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || (cr.uid != 0 && cr.uid != 1000)) {
			fprintf(stderr, "q3s-trackbridge: refused a client (pid %d, uid %d)\n", cr.pid, (int)cr.uid);
			close(p);
			continue;
		}
		if (npeers == MAX_PEERS || send_region(p, fd, m) < 0) {
			fprintf(stderr, "q3s-trackbridge: could not serve pid %d: %s\n", cr.pid, npeers == MAX_PEERS ? "too many clients" : strerror(errno));
			close(p);
			continue;
		}
		want_hands[npeers] = 0;
		pf[kFirstPeer + npeers++] = (struct pollfd){ p, POLLIN, 0 };
		ps_peers[npeers - 1] = p;
		ps_npeers = npeers;
		if (ps_worn >= 0) send_presence(p);
		if (fl_valid >= 0) send_floor(p);
		printf("q3s-trackbridge: gave the head region to pid %d, uid %d (%d connected)\n", cr.pid, (int)cr.uid, npeers);
		fflush(stdout);
	}
}

// Room memory (task 45.1d, prd-45): Meta's tracker keeps a map across boots only once a client persists an anchor in it
// (the map context is then promoted from transient to persistent; its store, /vision/insideout, is kept by
// q3s-androidbase). On Horizon a Java service does that over Meta's runtime IPC; here the bridge uses the tracking
// console that trackingservice's binder dump offers (dumpsys TrackingService TrackingConsole ...): "do placeAnchor"
// answers "Anchor Handle: <n>" only while the tracker tracks on a map (else "Cannot place anchors."), then
// "do persistAnchor <n>" answers "Anchor UUID: <uuid>". Only a parsed number is ever passed: a word there aborts
// trackingservice (stoul). The uuid goes to /data/vendor/q3s/room-anchor; while that file exists nothing more is done.
#define ROOM_ANCHOR_FILE "/data/vendor/q3s/room-anchor"

// One tracking console command through the binder dump; its text output in out. 0 on success.
static int tracking_console(const char *const *words, uint32_t n, char *out, size_t size)
{
	out[0] = 0;
	AIBinder *ts = sm_check ? sm_check("TrackingService") : NULL;
	if (!ts) return -1;
	int p[2];
	if (pipe(p) < 0) { AIBinder_decStrong(ts); return -1; }
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFL, O_NONBLOCK);   // a long answer is cut, never a blocked dump call
	const char *args[8] = { "TrackingConsole" };
	for (uint32_t i = 0; i < n && i < 7; i++) args[i + 1] = words[i];
	const binder_status_t st = AIBinder_dump(ts, p[1], args, n + 1);
	close(p[1]);
	size_t got = 0;
	ssize_t r;
	while (got + 1 < size && (r = read(p[0], out + got, size - 1 - got)) > 0) got += (size_t)r;
	out[got] = 0;
	close(p[0]);
	AIBinder_decStrong(ts);
	return st == STATUS_OK ? 0 : -1;
}

static void room_memory(void)
{
	static int done = -1;   // -1: not checked yet
	if (done < 0) done = access(ROOM_ANCHOR_FILE, F_OK) == 0;
	if (done) return;
	char out[512];
	const char *place[] = { "do", "placeAnchor" };
	if (tracking_console(place, 2, out, sizeof(out))) return;
	const char *h = strstr(out, "Anchor Handle:");
	if (!h) return;   // the tracker does not track on a map yet (dark room, not moved)
	h += strlen("Anchor Handle:");
	while (*h == ' ') h++;
	if (*h < '0' || *h > '9') return;
	char num[16];
	snprintf(num, sizeof(num), "%lu", strtoul(h, NULL, 10));
	const char *persist[] = { "do", "persistAnchor", num };
	if (tracking_console(persist, 3, out, sizeof(out)) || !strstr(out, "Anchor UUID:")) {
		fprintf(stderr, "q3s-trackbridge: anchor %s placed but not persisted (%.80s); no more tries this boot\n", num, out);
		done = 1;
		return;
	}
	char *u = strstr(out, "Anchor UUID:") + strlen("Anchor UUID:");
	while (*u == ' ') u++;
	u[strcspn(u, "\r\n")] = 0;
	FILE *f = fopen(ROOM_ANCHOR_FILE, "w");
	if (!f || fprintf(f, "%s\n", u) < 0 || fclose(f)) fprintf(stderr, "q3s-trackbridge: %s: %s\n", ROOM_ANCHOR_FILE, strerror(errno));
	done = 1;
	printf("q3s-trackbridge: room anchor %s persisted; the tracker keeps this room's map across boots\n", u);
}

// --probe: the sizes of one region and a hex dump of the start of its data, with the offsets of nonzero 16-byte rows.
static int probe_mode(AIBinder *broker, AIBinder *client, int type)
{
	int32_t fields[3] = { 0 };
	int fd = -1;
	for (int attempt = 0; attempt < 5 && fd < 0; attempt++) {
		fd = get_region(broker, client, (int8_t)type, fields);
		if (fd < 0) sleep(1);
	}
	if (fd < 0) return 1;
	int size = ioctl(fd, ASHMEM_GET_SIZE, 0);
	printf("q3s-trackbridge: region %d is %d bytes\n", type, size);
	if (size <= 0 || fields[2] < 0 || fields[2] + fields[1] > size) return 1;
	const uint8_t *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); return 1; }
	const uint8_t *d = m + fields[2];
	int nonzero = 0;
	for (int off = 0; off + 16 <= fields[1]; off += 16) {
		int z = 1;
		for (int i = 0; i < 16; i++) z &= d[off + i] == 0;
		if (z) continue;
		if (nonzero++ < 48) {
			printf("%06x:", off);
			for (int i = 0; i < 16; i++) printf(" %02x", d[off + i]);
			printf("\n");
		}
	}
	printf("q3s-trackbridge: %d nonzero 16-byte rows in %d data bytes\n", nonzero, fields[1]);
	return 0;
}

// --probe-env: the tracking environment's shared memory (oculus.internal.ITrackingEnvironment, service
// "TrackingEnvironment", getSharedMemory = transaction 1, from Meta's proxy in libossdk.oculus.so; 2 and 3 are the
// orientation-only mode, never called here). Maps it read only and prints its size and the nonzero 16-byte rows, to
// learn its layout (task 45: the tracker's floor estimate).
static const uint8_t *env_open(int *psize)
{
	AIBinder_Class *cls = AIBinder_Class_define("oculus.internal.ITrackingEnvironment", on_create, on_destroy, no_tx);
	AIBinder *env = sm_wait("TrackingEnvironment");
	if (!env || !AIBinder_associateClass(env, cls)) { fprintf(stderr, "q3s-trackbridge: no TrackingEnvironment\n"); return NULL; }
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(env, &in) != STATUS_OK) return NULL;
	binder_status_t r = AIBinder_transact(env, 1, &in, &out, 0);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: transact failed: %d\n", r); return NULL; }
	AStatus *st = NULL;
	const uint8_t *m = NULL;
	int fd = -1, size = 0;
	if (AParcel_readStatusHeader(out, &st) != STATUS_OK || !AStatus_isOk(st)) {
		fprintf(stderr, "q3s-trackbridge: refused: %s\n", st ? AStatus_getDescription(st) : "?");
	} else if (AParcel_readParcelFileDescriptor(out, &fd) != STATUS_OK || fd < 0) {
		fprintf(stderr, "q3s-trackbridge: no descriptor\n");
	} else {
		size = ioctl(fd, ASHMEM_GET_SIZE, 0);
		if (size <= 0) { struct stat sb; size = fstat(fd, &sb) == 0 ? (int)sb.st_size : 0; }
		if (size >= (int)(Q3S_ENV_FLOOR_OFFSET + 8)) {
			m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
			if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); m = NULL; }
		}
		close(fd);   // the mapping keeps the region
	}
	if (st) AStatus_delete(st);
	AParcel_delete(out);
	*psize = size;
	return m;
}

static int probe_env_mode(void)
{
	int size = 0;
	const uint8_t *m = env_open(&size);
	printf("q3s-trackbridge: environment region is %d bytes\n", size);
	if (!m) return 1;
	int rows = 0;
	for (int off = 0; off + 16 <= size && rows < 160; off += 16) {
		int z = 1;
		for (int i = 0; i < 16; i++) z &= m[off + i] == 0;
		if (z) continue;
		rows++;
		float f[4];
		memcpy(f, m + off, 16);
		printf("%06x:", off);
		for (int i = 0; i < 16; i++) printf(" %02x", m[off + i]);
		printf("  | %g %g %g %g\n", f[0], f[1], f[2], f[3]);
	}
	return 0;
}

// --fidelity: one setFeatureFidelity request, held while this process lives.
// setFeatureFidelity on Meta's fidelity service: 0 when it accepted, else nonzero.
static int set_fidelity(AIBinder *svc, int feature, int level)
{
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(svc, &in) != STATUS_OK) return 1;
	AParcel_writeInt32(in, feature);
	AParcel_writeInt32(in, level);
	binder_status_t r = AIBinder_transact(svc, FIDELITY_SET_FEATURE_FIDELITY, &in, &out, 0);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: transact failed: %d\n", r); return 1; }
	AStatus *st = NULL;
	bool ok = false;
	if (AParcel_readStatusHeader(out, &st) != STATUS_OK || !AStatus_isOk(st)) {
		fprintf(stderr, "q3s-trackbridge: fidelity service refused: %s\n", st ? AStatus_getDescription(st) : "?");
		return 1;
	}
	AParcel_readBool(out, &ok);
	printf("q3s-trackbridge: setFeatureFidelity(%d, %d) -> %d\n", feature, level, ok);
	AStatus_delete(st);
	AParcel_delete(out);
	return ok ? 0 : 2;
}

static int fidelity_mode(AIBinder_Class *cls, int feature, int level, int seconds)
{
	AIBinder *svc = sm_wait(FIDELITY_NAME);
	if (!svc || !AIBinder_associateClass(svc, cls)) { fprintf(stderr, "q3s-trackbridge: no fidelity service\n"); return 1; }
	int r = set_fidelity(svc, feature, level);
	if (seconds > 0) sleep((unsigned)seconds);
	return r;
}

int main(int argc, char **argv)
{
	if (argc > 3 && !strcmp(argv[1], "--fidelity")) {
		setvbuf(stdout, NULL, _IOLBF, 0);
		void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
		sm_wait = hb ? (AIBinder *(*)(const char *))dlsym(hb, "AServiceManager_waitForService") : NULL;
		if (!sm_wait) return 1;
		AIBinder_Class *cls = AIBinder_Class_define(FIDELITY_DESCRIPTOR, on_create, on_destroy, no_tx);
		return fidelity_mode(cls, atoi(argv[2]), atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 0);
	}
	if (argc > 2 && !strcmp(argv[1], "--powerstate")) {
		setvbuf(stdout, NULL, _IOLBF, 0);
		return powerstate_mode(atof(argv[2]));
	}
	if (argc > 1 && !strcmp(argv[1], "--probe-env")) {
		setvbuf(stdout, NULL, _IOLBF, 0);
		void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
		sm_wait = hb ? (AIBinder *(*)(const char *))dlsym(hb, "AServiceManager_waitForService") : NULL;
		if (!sm_wait) return 1;
		return probe_env_mode();
	}
	int probe_type = argc > 2 && !strcmp(argv[1], "--probe") ? atoi(argv[2]) : -1;
	double print_seconds = argc > 2 && !strcmp(argv[1], "--print") ? atof(argv[2]) : 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	sm_wait = h ? (AIBinder *(*)(const char *))dlsym(h, "AServiceManager_waitForService") : NULL;
	sm_check = h ? (AIBinder *(*)(const char *))dlsym(h, "AServiceManager_checkService") : NULL;
	void (*pool_start)(void) = h ? (void (*)(void))dlsym(h, "ABinderProcess_startThreadPool") : NULL;
	if (!sm_wait || !pool_start) { fprintf(stderr, "q3s-trackbridge: libbinder_ndk lacks a platform symbol\n"); return 1; }
	pool_start();   // a binder thread delivers the death notice

	AIBinder_Class *client_cls = AIBinder_Class_define(CLIENT_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder_Class *broker_cls = AIBinder_Class_define(BROKER_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder *client = AIBinder_new(client_cls, NULL);
	AIBinder *broker = sm_wait(BROKER_NAME);
	if (!broker || !AIBinder_associateClass(broker, broker_cls)) { fprintf(stderr, "q3s-trackbridge: no memory broker\n"); return 1; }
	AIBinder_DeathRecipient *death = AIBinder_DeathRecipient_new(on_broker_death);
	if (AIBinder_linkToDeath(broker, death, NULL) != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: cannot watch trackingservice\n"); return 1; }

	if (probe_type >= 0) return probe_mode(broker, client, probe_type);

	int32_t fields[3] = { 0 };
	int fd = -1;
	for (int attempt = 0; attempt < 30 && fd < 0; attempt++) {
		fd = get_region(broker, client, REGION_HEAD_TRACKER, fields);
		if (fd < 0) sleep(1);
	}
	if (fd < 0) return 1;
	int size = ioctl(fd, ASHMEM_GET_SIZE, 0);
	if (size <= 0) { struct stat st; size = fstat(fd, &st) == 0 ? (int)st.st_size : 0; }
	if (size <= 0 || fields[1] != (int32_t)Q3S_HEAD_DATA_SIZE || fields[2] < 0 || fields[2] + fields[1] > size) {
		fprintf(stderr, "q3s-trackbridge: unexpected head region (size %d, data %d at %d)\n", size, fields[1], fields[2]);
		return 1;
	}
	const uint8_t *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); return 1; }
	const uint8_t *data = m + fields[2];
	if (print_seconds > 0) return print_mode(data, print_seconds);

	// The tracker fills the region once it runs; wait for a valid state before naming the clock.
	uint8_t s[Q3S_HTS_SIZE];
	for (int i = 0; i < 300; i++) {
		q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, s);
		if (s[Q3S_HTS_VALID]) break;
		usleep(100 * 1000);
	}
	int clock = state_clock(data);
	if (clock < 0) { fprintf(stderr, "q3s-trackbridge: the state times follow neither CLOCK_MONOTONIC nor CLOCK_BOOTTIME\n"); return 1; }
	struct q3s_region_msg msg = { Q3S_REGION_MAGIC, Q3S_REGION_VERSION, REGION_HEAD_TRACKER, (uint32_t)size, (uint32_t)fields[2],
		(uint32_t)fields[1], clock, 0 };

	// The hand region (task 33), served next to the head's when the tracker gives it with the expected layout.
	struct q3s_region_msg hmsg = { 0 };
	int32_t hfields[3] = { 0 };
	int hfd = get_region(broker, client, REGION_HAND_TRACKER, hfields);
	int hsize = hfd >= 0 ? ioctl(hfd, ASHMEM_GET_SIZE, 0) : 0;
	if (hfd >= 0 && hsize <= 0) { struct stat st; hsize = fstat(hfd, &st) == 0 ? (int)st.st_size : 0; }
	if (hfd >= 0 && (hfields[1] != (int32_t)Q3S_HAND_DATA_SIZE || hfields[2] < 0 || hfields[2] + hfields[1] > hsize)) {
		fprintf(stderr, "q3s-trackbridge: unexpected hand region (size %d, data %d at %d); no hands\n", hsize, hfields[1], hfields[2]);
		close(hfd);
		hfd = -1;
	}
	if (hfd >= 0)
		hmsg = (struct q3s_region_msg){ Q3S_REGION_MAGIC, Q3S_REGION_VERSION, REGION_HAND_TRACKER, (uint32_t)hsize,
			(uint32_t)hfields[2], (uint32_t)hfields[1], clock, 0 };
	// The controller region (task 17.2), served on request when the tracker gives it with the expected layout.
	struct q3s_region_msg cmsg = { 0 };
	int32_t cfields[3] = { 0 };
	int cfd = get_region(broker, client, REGION_CONTROLLER, cfields);
	int csize = cfd >= 0 ? ioctl(cfd, ASHMEM_GET_SIZE, 0) : 0;
	if (cfd >= 0 && csize <= 0) { struct stat st; csize = fstat(cfd, &st) == 0 ? (int)st.st_size : 0; }
	if (cfd >= 0 && (cfields[1] != (int32_t)Q3S_CONTROLLER_DATA_SIZE || cfields[2] < 0 || cfields[2] + cfields[1] > csize)) {
		fprintf(stderr, "q3s-trackbridge: unexpected controller region (size %d, data %d at %d); no controllers\n", csize, cfields[1], cfields[2]);
		close(cfd);
		cfd = -1;
	}
	if (cfd >= 0)
		cmsg = (struct q3s_region_msg){ Q3S_REGION_MAGIC, Q3S_REGION_VERSION, REGION_CONTROLLER, (uint32_t)csize,
			(uint32_t)cfields[2], (uint32_t)cfields[1], clock, 0 };
	AIBinder_Class *fid_cls = AIBinder_Class_define(FIDELITY_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder *fid = hfd >= 0 ? sm_wait(FIDELITY_NAME) : NULL;
	if (fid && !AIBinder_associateClass(fid, fid_cls)) fid = NULL;
	if (hfd >= 0 && !fid) fprintf(stderr, "q3s-trackbridge: no fidelity service; hands stay as they are\n");
	return serve(fd, &msg, hfd, &hmsg, cfd, &cmsg, fid);
}
