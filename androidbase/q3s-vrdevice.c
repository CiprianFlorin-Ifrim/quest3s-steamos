// q3s-vrdevice: the thread policy part of Meta's VR device manager ("vrdevice", oculus.internal.IVrDeviceManagerService).
//
// On the headset, Meta's vrdevicemanagerserver (user system, capability SYS_NICE) serves this interface. Its
// setThreadPolicy call gives a client thread one of seven scheduling policies; Meta's tracking engines ask for it
// for every worker thread and stop (abort) when the call fails. The real server cannot run here: at start it waits
// for the thermal, power, clock and display composer HALs, and on SteamOS the Linux kernel and SteamOS own CPU
// clocks, thermal control and the display. So this program serves only setThreadPolicy (code 1), with the same
// rules as Meta's server, read from its binary:
//
//   policy  0 BACKGROUND, 1 COMPUTE, 2 NORMAL, 3 ELEVATED, 4 ISOCHRONOUS, 5 LATENCY_CRITICAL, 6 GRAPHICS_CRITICAL
//   level   0 to 2; it changes nothing, except GRAPHICS_CRITICAL level 2: real-time priority (max - 8)
//   values  /system/etc/threadpolicy.conf when it names the policy (ELEVATED: SCHED_FIFO 47), else Meta's own
//           thread priority table (/vendor/etc/thread_priority.cfg), read through Meta's libosutils
//           (OVR::OS::Thread::PriorityFixture), the same table its tracking threads use for their own priorities
//   apply   CPU affinity if the entry has one, then sched_setattr with SCHED_FLAG_RESET_ON_FORK, as Meta's server
//           and libosutils do. Task profiles (cgroups) are not applied: the base has no Android cgroup setup.
//   access  any thread for a caller that holds com.oculus.permission.SET_THREAD_POLICY (as in the permission
//           stand-in: uid 0 and system), otherwise only a thread of the calling process
//
// Every other code of the interface is refused (unknown transaction) and logged. The reply status is always OK,
// as in Meta's server, which logs a refused or failed request and does not return an error.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk and libosutils), as user system with only the
// capability SYS_NICE (supervisor line: native q3s-vrdevice system system caps=SYS_NICE /postinstall/q3s-vrdevice).
// Usage: q3s-vrdevice
#define _GNU_SOURCE
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define DESCRIPTOR "oculus.internal.IVrDeviceManagerService"
#define INSTANCE "vrdevice"
#define TX_SET_THREAD_POLICY 1
#define THREAD_POLICY_CONF "/system/etc/threadpolicy.conf"
#define NPOLICY 7

static const char *const kPolicyNames[NPOLICY] = {
	"BACKGROUND", "COMPUTE", "NORMAL", "ELEVATED", "ISOCHRONOUS", "LATENCY_CRITICAL", "GRAPHICS_CRITICAL",
};

// OVR::OS::Thread::Priority in Meta's libosutils (0x88 bytes): policy 0 real time, 1 normal, 2 batch; value is the
// real-time priority, or 100 to 140 for nice -20 to 20; an empty CPU set means "no affinity".
struct os_priority {
	int32_t policy;
	int32_t value;
	cpu_set_t affinity;
};
_Static_assert(sizeof(struct os_priority) == 0x88, "OVR::OS::Thread::Priority is 0x88 bytes");

// What one policy does: kernel policy, nice, real-time priority, affinity.
struct entry {
	bool set;
	int kpolicy;
	int nice;
	int rtprio;
	bool has_affinity;
	cpu_set_t affinity;
	char source[48];
};
static struct entry table[NPOLICY];

// struct sched_attr of the kernel (version 0, 48 bytes)
struct sched_attr {
	uint32_t size, sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime, sched_deadline, sched_period;
};
#define SCHED_FLAG_RESET_ON_FORK 0x01

static binder_status_t (*sm_add)(AIBinder *, const char *);
static bool (*pool_max)(uint32_t);
static void (*pool_start)(void);
static void (*pool_join)(void);

static void bind_platform(void)
{
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	if (!h) { fprintf(stderr, "q3s-vrdevice: %s\n", dlerror()); exit(1); }
	sm_add = (binder_status_t (*)(AIBinder *, const char *))dlsym(h, "AServiceManager_addService");
	pool_max = (bool (*)(uint32_t))dlsym(h, "ABinderProcess_setThreadPoolMaxThreadCount");
	pool_start = (void (*)(void))dlsym(h, "ABinderProcess_startThreadPool");
	pool_join = (void (*)(void))dlsym(h, "ABinderProcess_joinThreadPool");
	if (!sm_add || !pool_max || !pool_start || !pool_join) { fprintf(stderr, "q3s-vrdevice: libbinder_ndk lacks a platform symbol\n"); exit(1); }
}

// ---- the policy table ----

// Policies from Meta's libosutils table. ELEVATED has no entry there (its getter would abort); it comes from
// threadpolicy.conf.
static void load_fixture(void)
{
	static const char *const getters[NPOLICY] = {
		"_ZNK3OVR2OS6Thread15PriorityFixture21getBackgroundPriorityEv",
		"_ZNK3OVR2OS6Thread15PriorityFixture18getComputePriorityEv",
		"_ZNK3OVR2OS6Thread15PriorityFixture17getNormalPriorityEv",
		NULL,
		"_ZNK3OVR2OS6Thread15PriorityFixture22getIsochronousPriorityEv",
		"_ZNK3OVR2OS6Thread15PriorityFixture26getLatencyCriticalPriorityEv",
		"_ZNK3OVR2OS6Thread15PriorityFixture27getGraphicsCriticalPriorityEv",
	};
	void *h = dlopen("libosutils.so", RTLD_NOW);
	if (!h) { fprintf(stderr, "q3s-vrdevice: %s\n", dlerror()); return; }
	void *(*instance)(void) = (void *(*)(void))dlsym(h, "_ZN3OVR2OS6Thread15PriorityFixture8instanceEv");
	if (!instance) { fprintf(stderr, "q3s-vrdevice: libosutils has no PriorityFixture\n"); return; }
	const void *fixture = instance();
	for (int p = 0; p < NPOLICY; p++) {
		if (!getters[p]) continue;
		struct os_priority (*get)(const void *) = (struct os_priority (*)(const void *))dlsym(h, getters[p]);
		if (!get) continue;
		struct os_priority o = get(fixture);
		struct entry *e = &table[p];
		memset(e, 0, sizeof(*e));
		if (o.policy == 0) { e->kpolicy = SCHED_FIFO; e->rtprio = o.value; }
		else if (o.policy == 1) { e->kpolicy = SCHED_OTHER; e->nice = o.value - 120; }
		else if (o.policy == 2) e->kpolicy = SCHED_BATCH;
		else { fprintf(stderr, "q3s-vrdevice: %s: unknown libosutils policy %d\n", kPolicyNames[p], o.policy); continue; }
		e->affinity = o.affinity;
		e->has_affinity = CPU_COUNT(&o.affinity) > 0;
		e->set = true;
		snprintf(e->source, sizeof(e->source), "thread_priority.cfg");
	}
}

// Value of "key" inside one JSON object body [b, end): a string (into str) or an integer (into num).
static bool json_field(const char *b, const char *end, const char *key, char *str, size_t n, int *num)
{
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	for (const char *p = b; (p = strstr(p, pat)) && p < end; p++) {
		const char *v = p + strlen(pat);
		while (v < end && isspace((unsigned char)*v)) v++;
		if (v >= end || *v != ':') continue;
		for (v++; v < end && isspace((unsigned char)*v); v++) {}
		if (str && *v == '"') {
			const char *q = memchr(v + 1, '"', (size_t)(end - v - 1));
			if (!q || (size_t)(q - v - 1) >= n) return false;
			memcpy(str, v + 1, (size_t)(q - v - 1));
			str[q - v - 1] = 0;
			return true;
		}
		if (num && (*v == '-' || isdigit((unsigned char)*v))) { *num = atoi(v); return true; }
		return false;
	}
	return false;
}

// Policies named in threadpolicy.conf: {"THREAD_POLICIES": {"NAME": {"policy": "SCHED_x", "rtprio"|"nice": n,
// "taskprofile": [...]}}}. Meta's file has no nested objects inside one policy.
static void load_conf(void)
{
	FILE *f = fopen(THREAD_POLICY_CONF, "r");
	if (!f) { fprintf(stderr, "q3s-vrdevice: %s: %s\n", THREAD_POLICY_CONF, strerror(errno)); return; }
	char buf[8192];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	for (int p = 0; p < NPOLICY; p++) {
		char pat[64];
		snprintf(pat, sizeof(pat), "\"%s\"", kPolicyNames[p]);
		const char *k = strstr(buf, pat);
		if (!k) continue;
		const char *b = strchr(k + strlen(pat), '{'), *end = b ? strchr(b, '}') : NULL;
		if (!b || !end) continue;
		char pol[32];
		int v = 0;
		struct entry e = { 0 };
		if (!json_field(b, end, "policy", pol, sizeof(pol), NULL)) continue;
		if (!strcmp(pol, "SCHED_FIFO")) e.kpolicy = SCHED_FIFO;
		else if (!strcmp(pol, "SCHED_RR")) e.kpolicy = SCHED_RR;
		else if (!strcmp(pol, "SCHED_OTHER")) e.kpolicy = SCHED_OTHER;
		else if (!strcmp(pol, "SCHED_BATCH")) e.kpolicy = SCHED_BATCH;
		else if (!strcmp(pol, "SCHED_IDLE")) e.kpolicy = SCHED_IDLE;
		else { fprintf(stderr, "q3s-vrdevice: %s: unknown scheduling policy %s\n", kPolicyNames[p], pol); continue; }
		if (json_field(b, end, "rtprio", NULL, 0, &v)) e.rtprio = v;
		if (json_field(b, end, "nice", NULL, 0, &v)) e.nice = v;
		e.set = true;
		snprintf(e.source, sizeof(e.source), "threadpolicy.conf%s", strstr(b, "\"taskprofile\"") && strstr(b, "\"taskprofile\"") < end ? " (task profile not applied)" : "");
		table[p] = e;
	}
}

static void print_table(void)
{
	static const char *const kpol[] = { "SCHED_OTHER", "SCHED_FIFO", "SCHED_RR", "SCHED_BATCH", "?", "SCHED_IDLE" };
	for (int p = 0; p < NPOLICY; p++) {
		const struct entry *e = &table[p];
		if (!e->set) { printf("q3s-vrdevice: %-17s not configured\n", kPolicyNames[p]); continue; }
		char cpus[64] = "";
		for (int c = 0, o = 0; c < 64 && e->has_affinity; c++)
			if (CPU_ISSET(c, &e->affinity)) o += snprintf(cpus + o, sizeof(cpus) - (size_t)o, "%s%d", o ? "," : " cpus ", c);
		printf("q3s-vrdevice: %-17s %s nice %d rtprio %d%s, from %s\n", kPolicyNames[p], e->kpolicy >= 0 && e->kpolicy <= 5 ? kpol[e->kpolicy] : "?",
		       e->nice, e->rtprio, cpus, e->source);
	}
}

// ---- setThreadPolicy ----

static bool owns_thread(int32_t pid, int32_t tid)
{
	if (pid == tid) return true;
	char path[64];
	struct stat st;
	snprintf(path, sizeof(path), "/proc/%d/task/%d", pid, tid);
	return stat(path, &st) == 0;
}

static void set_thread_policy(int32_t policy, int32_t level, int32_t tid)
{
	int32_t pid = AIBinder_getCallingPid(), uid = (int32_t)AIBinder_getCallingUid();
	if (policy < 0 || policy >= NPOLICY || level < 0 || level > 2) { fprintf(stderr, "q3s-vrdevice: pid %d: policy %d or level %d out of range\n", pid, policy, level); return; }
	if (tid <= 0) { fprintf(stderr, "q3s-vrdevice: pid %d: invalid thread %d\n", pid, tid); return; }
	if (uid != 0 && uid != 1000 && !owns_thread(pid, tid)) { fprintf(stderr, "q3s-vrdevice: denied: pid %d (uid %d) does not own thread %d\n", pid, uid, tid); return; }
	const struct entry *e = &table[policy];
	if (!e->set) { fprintf(stderr, "q3s-vrdevice: pid %d thread %d: %s is not configured\n", pid, tid, kPolicyNames[policy]); return; }
	if (e->has_affinity && sched_setaffinity(tid, sizeof(e->affinity), &e->affinity) < 0)
		fprintf(stderr, "q3s-vrdevice: thread %d: affinity: %s\n", tid, strerror(errno));
	struct sched_attr a = { .size = sizeof(a), .sched_policy = (uint32_t)e->kpolicy, .sched_flags = SCHED_FLAG_RESET_ON_FORK };
	if (e->kpolicy == SCHED_FIFO || e->kpolicy == SCHED_RR) {
		a.sched_priority = (uint32_t)e->rtprio;
		if (policy == 6 && level == 2) a.sched_priority = (uint32_t)(sched_get_priority_max(e->kpolicy) - 8);
	} else if (e->kpolicy == SCHED_OTHER || e->kpolicy == SCHED_BATCH) {
		a.sched_nice = e->nice;
	}
	if (syscall(SYS_sched_setattr, tid, &a, 0) < 0)
		fprintf(stderr, "q3s-vrdevice: pid %d thread %d to %s: %s\n", pid, tid, kPolicyNames[policy], strerror(errno));
	else
		printf("q3s-vrdevice: pid %d thread %d: %s level %d\n", pid, tid, kPolicyNames[policy], level);
	fflush(stdout);
}

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

static binder_status_t vrdevice_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	if (code != TX_SET_THREAD_POLICY) {
		fprintf(stderr, "q3s-vrdevice: pid %d: code %u is not served\n", AIBinder_getCallingPid(), code);
		return STATUS_UNKNOWN_TRANSACTION;
	}
	int32_t policy = -1, level = -1, tid = 0;
	if (AParcel_readInt32(in, &policy) != STATUS_OK || AParcel_readInt32(in, &level) != STATUS_OK || AParcel_readInt32(in, &tid) != STATUS_OK)
		return STATUS_BAD_VALUE;
	set_thread_policy(policy, level, tid);
	AStatus *st = AStatus_newOk();
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

int main(void)
{
	bind_platform();
	load_fixture();
	load_conf();
	print_table();
	fflush(stdout);
	pool_max(2);
	AIBinder_Class *cls = AIBinder_Class_define(DESCRIPTOR, on_create, on_destroy, vrdevice_tx);
	AIBinder *svc = AIBinder_new(cls, NULL);
	binder_status_t r = sm_add(svc, INSTANCE);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-vrdevice: cannot register %s: %d\n", INSTANCE, r); return 1; }
	printf("q3s-vrdevice: registered %s\n", INSTANCE);
	fflush(stdout);
	pool_start();
	pool_join();
	return 0;
}
