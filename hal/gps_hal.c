/*
 * usbgps HAL —— 替换 /vendor/lib64/hw/gps.default.so
 *
 * 思路：MTK 的 android.hardware.gnss@2.1-impl-mediatek.so 只通过传统 GPS HAL
 *      （hw_get_module("gps") + GpsInterface）取数据。把 gps.default.so 换成
 *      这个实现后，框架拿到的定位/卫星就是「真 HAL 数据」：
 *        · 无 Xposed / 无 mock 标记
 *        · 所有 App 共享，系统定位、高德卫星页、第三方 GNSS 工具全通吃
 *
 * 数据源（由 usbgpsd 每秒原子写）：
 *   /data/vendor/gps/usbgps_loc
 *     V1 <utc_ms> <elapsed_ms> <lat> <lon> <alt> <speed_mps> <bearing> <acc> <sats> <fixq>
 *   /data/vendor/gps/usbgps_sats
 *     V1 <epoch_ms> <total> <used>
 *     <cons> <svid> <cn0x10> <elev> <azim> <used>     （cons: 1=GPS 3=GLO 4=QZSS 5=BDS 6=GAL）
 *
 * 编译：
 *   zig cc -target aarch64-linux-android -shared -fPIC -O2 \
 *          -I include -o gps.default.so hal/gps_hal.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/stat.h>

#include <hardware/hardware.h>
#include <hardware/gps.h>

#ifndef GPS_LOCATION_HAS_ALTITUDE
#define GPS_LOCATION_HAS_ALTITUDE  0x0002
#endif
#ifndef GPS_LOCATION_HAS_SPEED
#define GPS_LOCATION_HAS_SPEED     0x0004
#endif
#ifndef GPS_LOCATION_HAS_BEARING
#define GPS_LOCATION_HAS_BEARING   0x0008
#endif
#ifndef GPS_LOCATION_HAS_ACCURACY
#define GPS_LOCATION_HAS_ACCURACY  0x0010
#endif

#define LOC_PATH  "/data/vendor/gps/usbgps_loc"
#define SAT_PATH  "/data/vendor/gps/usbgps_sats"
#define LOG_PATH  "/data/vendor/gps/usbgps_hal.log"
#define STALE_MS  8000

static GpsCallbacks g_cb;
static volatile int g_running;
static volatile int g_have_cb;
static pthread_t g_thread;
static int g_thread_started;
static volatile int g_thread_alive;
static long long g_last_loc_ms;
static int g_fix_state = -1;
static unsigned long g_frames;

/* ------------------------------------------------------------------ */
/* 日志：不依赖 liblog，直接追加写文件（HAL 自己可写的 gps_data_file） */
/* ------------------------------------------------------------------ */
static void hlog(const char *fmt, ...)
{
	char buf[512];
	int n, fd;
	va_list ap;

	n = snprintf(buf, sizeof(buf), "[%ld] ", (long)time(NULL));
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 2)
		n = (int)sizeof(buf) - 2;
	buf[n++] = '\n';
	buf[n] = 0;

	fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0660);
	if (fd >= 0) {
		if (write(fd, buf, n) < 0)
			;
		close(fd);
	}
}

static long long mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static long long real_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* ------------------------------------------------------------------ */
/* 读 usbgpsd 写的数据文件                                            */
/* ------------------------------------------------------------------ */
struct locfix {
	long long utc_ms;
	double lat, lon, alt, speed, bearing;
	int acc, sats, fixq;
};

static int read_loc(struct locfix *o)
{
	char buf[512], tag[8];
	FILE *f = fopen(LOC_PATH, "r");
	int n;

	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);

	memset(o, 0, sizeof(*o));
	n = sscanf(buf, "%7s %lld %*d %lf %lf %lf %lf %lf %d %d %d",
		   tag, &o->utc_ms, &o->lat, &o->lon, &o->alt, &o->speed,
		   &o->bearing, &o->acc, &o->sats, &o->fixq);
	if (n < 10 || strcmp(tag, "V1") != 0)
		return -1;
	return 0;
}

struct svrow {
	int cons, svid, cn0x10, elev, azim, used;
};

static int read_sats(int *total, int *used, struct svrow *rows, int max)
{
	char buf[512], tag[8];
	FILE *f = fopen(SAT_PATH, "r");
	int n = 0;
	long long ts;

	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	*total = 0;
	*used = 0;
	if (sscanf(buf, "%7s %lld %d %d", tag, &ts, total, used) < 3) {
		fclose(f);
		return -1;
	}

	while (n < max && fgets(buf, sizeof(buf), f)) {
		struct svrow r;

		if (sscanf(buf, "%d %d %d %d %d %d", &r.cons, &r.svid,
			   &r.cn0x10, &r.elev, &r.azim, &r.used) == 6)
			rows[n++] = r;
	}
	fclose(f);
	return n;
}

/* ------------------------------------------------------------------ */
/* 上报                                                               */
/* ------------------------------------------------------------------ */
static void report_status(GpsStatusValue v)
{
	GpsStatus st;

	if (!g_have_cb || !g_cb.status_cb)
		return;
	memset(&st, 0, sizeof(st));
	st.size = sizeof(st);
	st.status = v;
	g_cb.status_cb(&st);
}

/*
 * MTK 的 GnssSvStatus_ext / GnssSvInfo_ext（由 gnssSvStatusCb 反汇编得到）：
 *   头部 0x18：size_t size; int num_svs; int pad; uint64 pad2;
 *   每颗 0x30：u16 svid | u8 constellation | u8 pad | f32 cn0 | f32 elev |
 *              f32 azim | u8 flags | u8 pad[3] | u32 f14 | f32 f18 |
 *              u32 f1c | u64 f20 | u64 f28
 */
struct sv_ext {
	unsigned short svid;
	unsigned char  cons;
	unsigned char  pad0;
	float cn0;
	float elev;
	float azim;
	unsigned char flags;
	unsigned char pad1[3];
	unsigned int  f14;
	float         f18;
	unsigned int  f1c;
	unsigned long long f20;
	unsigned long long f28;
};

struct svstatus_ext {
	unsigned long size;
	int num_svs;
	int pad;
	unsigned long long pad2;
	struct sv_ext list[GNSS_MAX_SVS];
};

static void report_sv(const struct svrow *rows, int n)
{
	static struct svstatus_ext sv;
	int i;

	if (!g_have_cb || !g_cb.gnss_sv_status_cb)
		return;

	memset(&sv, 0, sizeof(sv));
	sv.size = sizeof(sv);

	for (i = 0; i < n && i < GNSS_MAX_SVS; i++) {
		struct sv_ext *s = &sv.list[i];

		s->svid = (unsigned short)rows[i].svid;
		s->cons = (unsigned char)rows[i].cons;
		s->cn0 = rows[i].cn0x10 / 10.0f;
		s->elev = (float)rows[i].elev;
		s->azim = (float)rows[i].azim;
		s->flags = rows[i].used ? 5 : 1;   /* 1=有星历 4=参与解算 */
	}
	sv.num_svs = (n > GNSS_MAX_SVS) ? GNSS_MAX_SVS : n;

	{
		static int cnt;
		if ((cnt++ % 10) == 0)
			hlog("上报卫星：num_svs=%d 首颗 svid=%d cons=%d cn0=%.1f 参与=%d",
			     sv.num_svs, rows[0].svid, rows[0].cons,
			     rows[0].cn0x10 / 10.0f, rows[0].used);
	}

	g_cb.gnss_sv_status_cb((GnssSvStatus *)&sv);
}

/*
 * MTK 的 GpsLocation_ext（从 impl 的 convertToGnssLocation1_0 反汇编得到）：
 *   0x00 size_t size
 *   0x08 uint16 flags
 *   0x10 double latitude
 *   0x18 double longitude
 *   0x20 double altitude
 *   0x28 float  speed
 *   0x2c float  bearing
 *   0x30 float  accuracy(legacy)
 *   0x34 float  (保留)
 *   0x38 int64  timestamp
 *   0x40 float  horizontal_accuracy   <- 框架的 hAcc 读这里
 *   0x44 float  vertical_accuracy
 *   0x48 float  speed_accuracy
 *   0x4c float  bearing_accuracy
 */
struct gps_loc_ext {
	unsigned long size;
	unsigned short flags;
	unsigned short pad0;
	unsigned int   pad1;
	double lat;
	double lon;
	double alt;
	float  speed;
	float  bearing;
	float  acc;
	float  acc2;
	long long timestamp;
	float  hacc;
	float  vacc;
	float  sacc;
	float  bacc;
};

static void report_location(const struct locfix *fx)
{
	struct gps_loc_ext loc;

	if (!g_have_cb || !g_cb.location_cb)
		return;

	memset(&loc, 0, sizeof(loc));
	loc.size = sizeof(loc);
	loc.flags = GPS_LOCATION_HAS_LAT_LONG | GPS_LOCATION_HAS_ALTITUDE |
		    GPS_LOCATION_HAS_SPEED | GPS_LOCATION_HAS_BEARING |
		    GPS_LOCATION_HAS_ACCURACY;
	loc.lat = fx->lat;
	loc.lon = fx->lon;
	loc.alt = fx->alt;
	loc.speed = (float)fx->speed;
	loc.bearing = (float)fx->bearing;
	loc.acc = (float)fx->acc;
	loc.acc2 = (float)fx->acc;
	loc.timestamp = fx->utc_ms;
	loc.hacc = (float)fx->acc;
	loc.vacc = (float)fx->acc * 1.5f;
	loc.sacc = 1.0f;
	loc.bacc = 10.0f;

	g_cb.location_cb((GpsLocation *)&loc);
}

/* ------------------------------------------------------------------ */
/* 工作线程                                                           */
/* ------------------------------------------------------------------ */
static void thread_main(void *arg)
{
	struct svrow rows[GNSS_MAX_SVS];
	struct locfix fx;
	int total = 0, used = 0;

	(void)arg;
	g_thread_alive = 1;
	hlog("线程启动，数据源 %s / %s", LOC_PATH, SAT_PATH);

	while (g_running) {
		long long now = real_ms();
		int have_loc = 0;

		if (read_loc(&fx) == 0) {
			long long age = now - fx.utc_ms;

			if (age > -3000 && age < STALE_MS) {
				have_loc = 1;
				g_last_loc_ms = now;
				report_location(&fx);
				g_frames++;
			} else if (g_fix_state == 1) {
				hlog("定位数据过期 %lldms，转入无定位", age);
			}
		}

		if (g_fix_state != (have_loc ? 1 : 0)) {
			g_fix_state = have_loc ? 1 : 0;
			report_status(have_loc ? GPS_STATUS_SESSION_BEGIN
					       : GPS_STATUS_SESSION_END);
			hlog("状态切换：%s", have_loc ? "SESSION_BEGIN" : "SESSION_END");
		}

		{
			int n = read_sats(&total, &used, rows, GNSS_MAX_SVS);

			if (n >= 0)
				report_sv(rows, n);
		}

		if ((g_frames % 60) == 0 && g_frames)
			hlog("已上报 %lu 帧，最近卫星 可见=%d 参与=%d",
			     g_frames, total, used);

		usleep(1000000);
	}
	hlog("线程退出");
	g_thread_alive = 0;
}

static void *thread_trampoline(void *arg)
{
	thread_main(arg);
	return NULL;
}

static void start_thread(void)
{
	/* 允许 stop → start 反复：只要旧线程已退出就重新起一个 */
	if (g_thread_alive) {
		g_running = 1;
		return;
	}
	g_thread_started = 1;
	g_running = 1;
	if (g_cb.create_thread_cb) {
		g_cb.create_thread_cb("UsbGpsHal", thread_main, NULL);
	} else {
		pthread_create(&g_thread, NULL, thread_trampoline, NULL);
	}
}

/* ------------------------------------------------------------------ */
/* GpsInterface                                                       */
/* ------------------------------------------------------------------ */
static int hal_init(GpsCallbacks *callbacks)
{
	size_t sz = callbacks ? callbacks->size : 0;
	size_t copy = sizeof(GpsCallbacks);

	hlog("init: callbacks.size=%zu 本地 sizeof=%zu", sz, copy);

	/*
	 * MTK 这套实现传入的是 112 字节（AOSP 96 + 尾部追加 2 个指针）。
	 * 追加字段在末尾，前缀布局一致，所以只要 >= 本地大小就按前缀接收。
	 */
	if (!callbacks || sz < copy) {
		hlog("init: 结构体太小，拒绝");
		return -1;
	}
	memset(&g_cb, 0, sizeof(g_cb));
	memcpy(&g_cb, callbacks, copy);
	if (sz > copy)
		hlog("init: 尾部多出 %zu 字节字段，忽略", sz - copy);
	g_have_cb = 1;

	if (g_cb.set_capabilities_cb)
		g_cb.set_capabilities_cb(GPS_CAPABILITY_SCHEDULING);

	if (g_cb.set_system_info_cb) {
		GnssSystemInfo info;

		memset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		info.year_of_hw = 2026;
		g_cb.set_system_info_cb(&info);
	}
	return 0;
}

static int hal_start(void)
{
	hlog("start");
	report_status(GPS_STATUS_ENGINE_ON);
	start_thread();
	return 0;
}

static int hal_stop(void)
{
	int i;

	hlog("stop");
	g_running = 0;
	for (i = 0; i < 40 && g_thread_alive; i++)
		usleep(50000);
	g_thread_started = 0;
	if (g_fix_state == 1) {
		g_fix_state = 0;
		report_status(GPS_STATUS_SESSION_END);
	}
	report_status(GPS_STATUS_ENGINE_OFF);
	return 0;
}

static void hal_cleanup(void)
{
	hlog("cleanup");
	g_running = 0;
	g_have_cb = 0;
}

static int hal_inject_time(GpsUtcTime t, int64_t ref, int unc)
{
	(void)t; (void)ref; (void)unc;
	return 0;
}

static int hal_inject_location(double lat, double lon, float acc)
{
	hlog("inject_location %.6f,%.6f acc=%.0f（忽略，用 USB 模块的真值）",
	     lat, lon, acc);
	return 0;
}

static void hal_delete_aiding_data(GpsAidingData flags)
{
	(void)flags;
}

static int hal_set_position_mode(GpsPositionMode mode, GpsPositionRecurrence rec,
				 uint32_t min_interval, uint32_t pref_acc,
				 uint32_t pref_time)
{
	(void)mode; (void)rec; (void)min_interval; (void)pref_acc; (void)pref_time;
	return 0;
}

static const void *hal_get_extension(const char *name)
{
	if (name)
		hlog("get_extension(%s) -> NULL", name);
	return NULL;
}

static const GpsInterface g_iface = {
	.size = sizeof(GpsInterface),
	.init = hal_init,
	.start = hal_start,
	.stop = hal_stop,
	.cleanup = hal_cleanup,
	.inject_time = hal_inject_time,
	.inject_location = hal_inject_location,
	.delete_aiding_data = hal_delete_aiding_data,
	.set_position_mode = hal_set_position_mode,
	.get_extension = hal_get_extension,
};

/* ------------------------------------------------------------------ */
/* hw_module / hw_device                                              */
/* ------------------------------------------------------------------ */
static const GpsInterface *gps_get_interface(struct gps_device_t *dev)
{
	(void)dev;
	hlog("get_gps_interface -> iface(usbgps)");
	return &g_iface;
}

static int gps_device_open(const struct hw_module_t *module, const char *id,
			   struct hw_device_t **device)
{
	static struct gps_device_t dev;

	hlog("open id=%s", id ? id : "(null)");
	memset(&dev, 0, sizeof(dev));
	dev.common.tag = HARDWARE_DEVICE_TAG;
	dev.common.version = 1;
	dev.common.module = (struct hw_module_t *)module;
	dev.common.close = NULL;
	dev.get_gps_interface = gps_get_interface;
	*device = &dev.common;
	return 0;
}

static struct hw_module_methods_t gps_module_methods = {
	.open = gps_device_open,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
	.tag = HARDWARE_MODULE_TAG,
	.module_api_version = 1,
	.hal_api_version = HARDWARE_HAL_API_VERSION,
	.id = GPS_HARDWARE_MODULE_ID,
	.name = "usbgps legacy GNSS HAL",
	.author = "usbgps",
	.methods = &gps_module_methods,
};