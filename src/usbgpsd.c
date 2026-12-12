/*
 * usbgpsd.c — 用户态 USB-GPS 桥接守护进程 (Android, arm64)
 *
 * 作用：
 *   1. 用 usbfs（/dev/bus/usb/BBB/DDD）直接驱动 PL2303 USB-串口芯片，
 *      不依赖内核 usbserial 驱动（本机内核 CONFIG_USB_SERIAL 未开启）。
 *   2. 解析 NMEA-0183（GGA / RMC / GSA），得到经纬度、海拔、速度、HDOP。
 *   3. 通过 `cmd location providers set-test-provider-location gps ...`
 *      把定位结果注入 Android 系统的 gps provider（需要 root + mock 权限）。
 *
 * 编译（zig）：
 *   zig cc -target aarch64-linux-musl -Os -static -o usbgpsd usbgpsd.c
 *
 * 用法：
 *   usbgpsd [-f 前台] [-v 详细日志] [--baud N] [--log PATH]
 *           [--interval MS] [--provider gps] [--no-inject] [--readonly]
 *     --readonly  只读串口打印 NMEA，不注入（调试用）
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <strings.h>

/* ------------------------------------------------------------------ */
/* usbfs 定义（自己定义，避免依赖内核头文件）                          */
/* ------------------------------------------------------------------ */
struct usb_ctrl {
	uint8_t  bRequestType;
	uint8_t  bRequest;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
	uint32_t timeout;
	void    *data;
};

struct usb_bulk {
	uint32_t ep;
	uint32_t len;
	uint32_t timeout;
	void    *data;
};

#define IOCTL_CTRL      _IOWR('U', 0,  struct usb_ctrl)
#define IOCTL_BULK      _IOWR('U', 2,  struct usb_bulk)
#define IOCTL_CLAIM     _IOR('U', 15,  unsigned int)
#define IOCTL_RELEASE   _IOR('U', 16,  unsigned int)
#define IOCTL_CLEARHALT _IOW('U', 20,  unsigned int)

#define VENDOR_READ_TYPE   0xc0
#define VENDOR_READ_REQ    0x01
#define VENDOR_WRITE_TYPE  0x40
#define VENDOR_WRITE_REQ   0x01
#define GET_LINE_TYPE      0xa1
#define GET_LINE_REQ       0x21
#define SET_LINE_TYPE      0x21
#define SET_LINE_REQ       0x20
#define SET_CTRL_TYPE      0x21
#define SET_CTRL_REQ       0x22

#define EP_BULK_IN   0x83
#define EP_BULK_OUT  0x02

static int  g_verbose = 0;
static char g_logfile[256] = {0};
static FILE *g_logfp = NULL;

static void logmsg(const char *fmt, ...)
{
	char stamp[32];
	time_t now = time(NULL);
	struct tm tm;
	va_list ap;

	localtime_r(&now, &tm);
	strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm);

	va_start(ap, fmt);
	fprintf(stderr, "[%s] ", stamp);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);

	if (g_logfp) {
		va_start(ap, fmt);
		fprintf(g_logfp, "[%s] ", stamp);
		vfprintf(g_logfp, fmt, ap);
		fputc('\n', g_logfp);
		va_end(ap);
		fflush(g_logfp);
	}
}

/* ------------------------------------------------------------------ */
/* usbfs 基本操作                                                     */
/* ------------------------------------------------------------------ */
static int usb_ctrl(int fd, uint8_t type, uint8_t req, uint16_t val,
		    uint16_t idx, void *data, uint16_t len, uint32_t timeout)
{
	struct usb_ctrl c;
	memset(&c, 0, sizeof(c));
	c.bRequestType = type;
	c.bRequest = req;
	c.wValue = val;
	c.wIndex = idx;
	c.wLength = len;
	c.timeout = timeout;
	c.data = data;
	return ioctl(fd, IOCTL_CTRL, &c);
}

static int usb_bulk_in(int fd, void *buf, uint32_t len, uint32_t timeout)
{
	struct usb_bulk b;
	b.ep = EP_BULK_IN;
	b.len = len;
	b.timeout = timeout;
	b.data = buf;
	return ioctl(fd, IOCTL_BULK, &b);
}

/* PL2303 寄存器写：value 是寄存器/命令，index 是值 */
static int pl_vendor_write(int fd, uint16_t value, uint16_t index)
{
	uint8_t dummy = 0;
	return usb_ctrl(fd, VENDOR_WRITE_TYPE, VENDOR_WRITE_REQ,
			value, index, &dummy, 0, 100);
}

static int pl_vendor_read(int fd, uint16_t value, uint8_t *out)
{
	return usb_ctrl(fd, VENDOR_READ_TYPE, VENDOR_READ_REQ,
			value, 0, out, 1, 100);
}

/*
 * PL2303HXD 上电初始化序列（移植自 Linux drivers/usb/serial/pl2303.c
 * pl2303_startup()，HXD 分支）。
 */
static void pl2303_startup(int fd)
{
	uint8_t buf = 0;

	pl_vendor_read(fd, 0x8484, &buf);
	pl_vendor_write(fd, 0x0404, 0x0000);
	pl_vendor_read(fd, 0x8484, &buf);
	pl_vendor_read(fd, 0x8383, &buf);
	pl_vendor_read(fd, 0x8484, &buf);
	pl_vendor_write(fd, 0x0404, 0x0001);
	pl_vendor_read(fd, 0x8484, &buf);
	pl_vendor_read(fd, 0x8383, &buf);
	pl_vendor_write(fd, 0x0000, 0x0001);
	pl_vendor_write(fd, 0x0001, 0x0000);
	pl_vendor_write(fd, 0x0002, 0x0044);	/* HXD：0x44 */
}

/* 复位上下行管道，等价于 Linux pl2303_open() 里 HXD 分支 */
static void pl2303_reset_pipes(int fd)
{
	pl_vendor_write(fd, 0x0008, 0x0000);
	pl_vendor_write(fd, 0x0009, 0x0000);
}

static int pl2303_set_line(int fd, int baud, int databits, int stopbits, int parity)
{
	uint8_t req[7];
	int r;

	r = usb_ctrl(fd, GET_LINE_TYPE, GET_LINE_REQ, 0, 0, req, 7, 100);
	if (r < 0)
		memset(req, 0, sizeof(req));

	/* 波特率：115200 等标准速率用直接编码（小端 u32） */
	uint32_t b = (uint32_t)baud;
	req[0] = b & 0xff;
	req[1] = (b >> 8) & 0xff;
	req[2] = (b >> 16) & 0xff;
	req[3] = (b >> 24) & 0xff;
	req[4] = (uint8_t)stopbits;	/* 0=1bit 1=1.5bit 2=2bit */
	req[5] = (uint8_t)parity;	/* 0=none 1=odd 2=even 3=mark 4=space */
	req[6] = (uint8_t)databits;	/* 5..8 */

	r = usb_ctrl(fd, SET_LINE_TYPE, SET_LINE_REQ, 0, 0, req, 7, 200);
	return r < 0 ? -errno : 0;
}

/* DTR/RTS：0x03 = 都拉高 */
static void pl2303_set_control(int fd, uint8_t v)
{
	uint8_t dummy = 0;
	usb_ctrl(fd, SET_CTRL_TYPE, SET_CTRL_REQ, v, 0, &dummy, 0, 100);
}

/* 关闭硬件流控：寄存器 0 的 0xf0 位清零 */
static void pl2303_flow_off(int fd)
{
	uint8_t v = 0;
	if (pl_vendor_read(fd, 0x0080, &v) == 1 || v != 0) {
		v &= ~0xf0;
		pl_vendor_write(fd, 0x0000, v);
	}
}

/* ------------------------------------------------------------------ */
/* 找设备：/sys/bus/usb/devices 里匹配 VID/PID                          */
/* ------------------------------------------------------------------ */
static int read_sysfs_int(const char *dir, const char *name)
{
	char path[512], buf[64];
	int fd, n;
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return (int)strtol(buf, NULL, 10);
}

static int find_pl2303(char *out, size_t outlen, int vendor, int product)
{
	DIR *d = opendir("/sys/bus/usb/devices");
	struct dirent *e;
	int found = -1;

	if (!d)
		return -1;

	while ((e = readdir(d))) {
		char dir[512];
		char vid[8], pid[8];
		FILE *f;
		int bus, dev;

		if (e->d_name[0] == '.' || strchr(e->d_name, ':'))
			continue;

		snprintf(dir, sizeof(dir), "/sys/bus/usb/devices/%s", e->d_name);
		if (access(dir, F_OK) != 0)
			continue;

		snprintf(vid, sizeof(vid), "%04x", vendor);
		snprintf(pid, sizeof(pid), "%04x", product);

		char p[512], v[16];
		snprintf(p, sizeof(p), "%s/idVendor", dir);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (!fgets(v, sizeof(v), f)) { fclose(f); continue; }
		fclose(f);
		if (strncasecmp(v, vid, 4) != 0)
			continue;

		snprintf(p, sizeof(p), "%s/idProduct", dir);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (!fgets(v, sizeof(v), f)) { fclose(f); continue; }
		fclose(f);
		if (strncasecmp(v, pid, 4) != 0)
			continue;

		bus = read_sysfs_int(dir, "busnum");
		dev = read_sysfs_int(dir, "devnum");
		if (bus < 0 || dev < 0)
			continue;

		snprintf(out, outlen, "/dev/bus/usb/%03d/%03d", bus, dev);
		found = 0;
		break;
	}
	closedir(d);
	return found;
}

static int pl2303_open_device(int vendor, int product)
{
	char path[128];
	int fd, iface = 0;
	unsigned int ep;

	if (find_pl2303(path, sizeof(path), vendor, product) != 0)
		return -1;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		logmsg("打开 %s 失败: %s", path, strerror(errno));
		return -1;
	}

	if (ioctl(fd, IOCTL_CLAIM, &iface) < 0 && errno != EBUSY) {
		logmsg("claim interface 失败: %s", strerror(errno));
		close(fd);
		return -1;
	}

	/* 打开进程时先清 halt，保证 bulk 读写可用 */
	ep = EP_BULK_IN;
	ioctl(fd, IOCTL_CLEARHALT, &ep);
	ep = EP_BULK_OUT;
	ioctl(fd, IOCTL_CLEARHALT, &ep);

	logmsg("已打开 %s", path);
	return fd;
}

/* ------------------------------------------------------------------ */
/* NMEA 解析                                                          */
/* ------------------------------------------------------------------ */
struct fix {
	int    valid;		/* 有有效定位 */
	double lat, lon;
	double alt;
	double hdop;
	double speed_kn;
	double course;
	int    sats;
	int    fixq;		/* GGA 定位质量 / GSA 定位类型 */
	int    updated;
};

static int nmea_checksum_ok(const char *s)
{
	const char *star;
	unsigned char sum = 0;
	const char *p;

	if (s[0] != '$')
		return 0;
	star = strchr(s, '*');
	if (!star)
		return 1;	/* 没校验位就放过 */
	for (p = s + 1; p < star; p++)
		sum ^= (unsigned char)*p;

	unsigned int want = 0;
	if (sscanf(star + 1, "%2x", &want) != 1)
		return 1;
	return (sum == (unsigned char)want);
}

static double nmea_latlon(const char *val, const char *hemi)
{
	double v, deg;
	int d;
	if (!val || !*val)
		return 0.0;
	v = atof(val);
	/* ddmm.mmmm -> 度 */
	d = (int)(v / 100.0);
	deg = d + (v - d * 100.0) / 60.0;
	if (hemi && (*hemi == 'S' || *hemi == 'W'))
		deg = -deg;
	return deg;
}

/* 把一行 NMEA 拆成字段 */
static int split_fields(char *line, char *f[], int maxf)
{
	int n = 0;
	char *p = line;
	f[n++] = p;
	while (*p && n < maxf) {
		if (*p == ',') {
			*p = 0;
			f[n++] = p + 1;
		}
		p++;
	}
	return n;
}

/* ---------------- 卫星视图（GSV/GSA 汇总） ---------------- */
#define MAX_SV 96
struct svinfo {
	int cons;	/* Android GnssStatus 星座编号 1=GPS 3=GLO 5=BDS 6=GAL 4=QZSS 2=SBAS */
	int svid;
	int cn0x10;	/* 载噪比 ×10 */
	int elev, azim;
	int used;	/* 参与定位解算 */
	int stale;	/* 本轮 GSV 还没刷到 */
	long long t;	/* 最近更新时间 */
};
static struct svinfo g_sv[MAX_SV];
static int g_sv_n;

/* GSV 的 talker 前缀转星座编号 */
static int cons_of_talker(const char *line)
{
	if (line[0] != '$')
		return 0;
	const char *t = line + 1;
	if (!strncmp(t, "GP", 2)) return 1;
	if (!strncmp(t, "GL", 2)) return 3;
	if (!strncmp(t, "GB", 2) || !strncmp(t, "BD", 2)) return 5;
	if (!strncmp(t, "GA", 2)) return 6;
	if (!strncmp(t, "GQ", 2)) return 4;
	return 0;
}

static struct svinfo *sv_find(int cons, int svid, int create)
{
	int i;
	for (i = 0; i < g_sv_n; i++)
		if (g_sv[i].cons == cons && g_sv[i].svid == svid)
			return &g_sv[i];
	if (!create || g_sv_n >= MAX_SV)
		return NULL;
	memset(&g_sv[g_sv_n], 0, sizeof(g_sv[0]));
	g_sv[g_sv_n].cons = cons;
	g_sv[g_sv_n].svid = svid;
	return &g_sv[g_sv_n++];
}

static long long now_ms(void);

static void nmea_parse(char *line, struct fix *fx)
{
	char *f[24];
	int n;
	char *star;

	if (line[0] != '$')
		return;
	if (!nmea_checksum_ok(line))
		return;

	star = strchr(line, '*');
	if (star)
		*star = 0;

	n = split_fields(line, f, 24);
	if (n < 3)
		return;

	const char *id = f[0] + 3;	/* 跳过 $GN/$GP/$BD/$GL */

	if (!strcmp(id, "GGA") && n >= 10) {
		fx->fixq = atoi(f[6]);
		fx->sats = atoi(f[7]);
		fx->hdop = atof(f[8]);
		fx->alt = atof(f[9]);
		if (fx->fixq > 0) {
			fx->lat = nmea_latlon(f[2], f[3]);
			fx->lon = nmea_latlon(f[4], f[5]);
			fx->valid = 1;
			fx->updated = 1;
		} else {
			fx->valid = 0;
		}
	} else if (!strcmp(id, "RMC") && n >= 9) {
		if (f[2] && f[2][0] == 'A') {
			fx->lat = nmea_latlon(f[3], f[4]);
			fx->lon = nmea_latlon(f[5], f[6]);
			fx->speed_kn = atof(f[7]);
			fx->course = atof(f[8]);
			fx->valid = 1;
			fx->updated = 1;
		} else {
			fx->valid = 0;
		}
	} else if (!strcmp(id, "GSA") && n >= 4) {
		/* $GNGSA,A,3,26,31,,,,,,,,,,,15.04,7.28,13.16,1
		 * f[2]=定位类型 f[3..14]=参与解算的卫星号 f[18]=系统号(NMEA4.1) */
		int t = atoi(f[2]);
		int cons = 0, i;
		long long now = now_ms();

		if (t > 0)
			fx->fixq = t;

		if (n >= 19 && f[18] && f[18][0]) {
			switch (atoi(f[18])) {
			case 1: cons = 1; break;	/* GPS */
			case 2: cons = 3; break;	/* GLONASS */
			case 3: cons = 6; break;	/* Galileo */
			case 4: cons = 5; break;	/* BeiDou */
			case 5: cons = 4; break;	/* QZSS */
			}
		}
		if (!cons)
			cons = cons_of_talker(line);

		if (cons && t > 0) {
			for (i = 0; i < g_sv_n; i++)
				if (g_sv[i].cons == cons)
					g_sv[i].used = 0;
			for (i = 3; i < 15 && i < n; i++) {
				struct svinfo *sv;
				int prn;
				if (!f[i] || !f[i][0])
					continue;
				prn = atoi(f[i]);
				if (prn <= 0)
					continue;
				sv = sv_find(cons, prn, 1);
				if (sv) {
					sv->used = 1;
					sv->t = now;
				}
			}
		}
	} else if (!strcmp(id, "GSV") && n >= 4) {
		/* $GPGSV,3,1,11,05,20,120,30,... 每 4 个字段一颗星 */
		int cons = cons_of_talker(line);
		int msg = atoi(f[2]);
		int i;
		long long now = now_ms();

		if (!cons)
			return;
		if (msg == 1) {
			/* 新一轮：该星座全部标记为"待刷新"，不清表，避免把 GSA 的 used 抹掉 */
			for (i = 0; i < g_sv_n; i++)
				if (g_sv[i].cons == cons)
					g_sv[i].stale = 1;
		}
		for (i = 4; i + 3 < n; i += 4) {
			struct svinfo *sv;
			int prn;
			if (!f[i] || !f[i][0])
				continue;
			prn = atoi(f[i]);
			if (prn <= 0)
				continue;
			sv = sv_find(cons, prn, 1);
			if (!sv)
				continue;
			sv->elev = atoi(f[i + 1]);
			sv->azim = atoi(f[i + 2]);
			sv->cn0x10 = (int)(atof(f[i + 3]) * 10.0);
			sv->stale = 0;
			sv->t = now;
		}
	}
}

/* ------------------------------------------------------------------ */
/* 卫星视图落盘：给 LSPosed 模块在 App 进程里读，用来伪造 GnssStatus   */
/* ------------------------------------------------------------------ */
static char g_target[256] = "com.autonavi.amapautp,com.mr.ou.gnss";
static char g_satpath[256] = {0};

/* 单个路径落盘 */
static void dump_one(const char *path)
{
	char dir[256], tmp[340];
	struct stat st;
	FILE *fp;
	int i, n = 0, used = 0;
	long long now;
	struct timespec ts;

	/* 目录不存在就直接放弃（App 没跑过） */
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (slash)
		*slash = 0;
	if (stat(dir, &st) != 0)
		return;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	fp = fopen(tmp, "w");
	if (!fp)
		return;

	clock_gettime(CLOCK_REALTIME, &ts);
	now = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;

	/* 清理两分钟没出现过的星，防止表被旧星占满 */
	i = 0;
	while (i < g_sv_n) {
		if (now_ms() - g_sv[i].t > 120000)
			g_sv[i] = g_sv[--g_sv_n];
		else
			i++;
	}

	for (i = 0; i < g_sv_n; i++) {
		if (g_sv[i].stale || now_ms() - g_sv[i].t > 5000)
			continue;
		n++;
		if (g_sv[i].used)
			used++;
	}
	fprintf(fp, "V1 %lld %d %d\n", now, n, used);
	for (i = 0; i < g_sv_n; i++) {
		if (g_sv[i].stale || now_ms() - g_sv[i].t > 5000)
			continue;
		fprintf(fp, "%d %d %d %d %d %d\n", g_sv[i].cons, g_sv[i].svid,
			g_sv[i].cn0x10, g_sv[i].elev, g_sv[i].azim, g_sv[i].used);
	}
	fflush(fp);
	fclose(fp);

	/* 归属给 App 自己，SELinux 与权限都不会挡 */
	if (chown(tmp, st.st_uid, st.st_gid) != 0)
		;
	chmod(tmp, 0600);
	rename(tmp, path);
}

/* 按 target 列表逐个落盘（逗号分隔，最多 8 个） */
static void dump_sats(void)
{
	char path[320];
	const char *p = g_target;
	int cnt = 0;

	if (g_satpath[0]) {
		dump_one(g_satpath);
		return;
	}

	while (*p && cnt < 8) {
		const char *e = strchr(p, ',');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		while (len && *p == ' ') { p++; len--; }
		if (len > 0 && len < 120) {
			char pkg[128];
			memcpy(pkg, p, len);
			pkg[len] = 0;
			snprintf(path, sizeof(path), "/data/data/%s/files/usbgps_sats", pkg);
			dump_one(path);
			cnt++;
		}
		if (!e)
			break;
		p = e + 1;
	}

	/* 一个都没写出去时，退回到默认高德路径再试一次 */
	if (cnt == 0) {
		snprintf(path, sizeof(path), "/data/data/com.autonavi.amapautp/files/usbgps_sats");
		dump_one(path);
	}
}

/* ------------------------------------------------------------------ */
/* 系统层注入：把带全字段的定位写给 system_server 里的 hook            */
/*   文件由 root 写、chown system:system、chcon system_data_file，      */
/*   system_server(uid 1000) 直接可读。                                */
/* ------------------------------------------------------------------ */
static char g_sysfile[256] = "/data/system/usbgps/loc";
static int  g_sysready = 0;
static int  g_cmdinject = 1;

/* 给替换版 gps.default.so（HAL）看的镜像文件：gps:system + gps_data_file */
static char g_hal_loc[256]  = "/data/vendor/gps/usbgps_loc";
static char g_hal_sats[256] = "/data/vendor/gps/usbgps_sats";
static int  g_halready = 0;

static long long elapsed_ms(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	double up = 0.0;

	if (f) {
		if (fscanf(f, "%lf", &up) != 1)
			up = 0.0;
		fclose(f);
	}
	return (long long)(up * 1000.0);
}

static void run_wait(char *const argv[])
{
	pid_t pid = fork();
	int st;

	if (pid == 0) {
		execv(argv[0], argv);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, &st, 0);
}

/* 首次创建后打标签：system:system + system_data_file */
static void sysloc_label(const char *path)
{
	char *chown_argv[] = { "/system/bin/chown", "system:system",
			       (char *)path, NULL };
	char *chcon_argv[] = { "/system/bin/chcon",
			       "u:object_r:system_data_file:s0",
			       (char *)path, NULL };

	run_wait(chown_argv);
	run_wait(chcon_argv);
	chmod(path, 0600);
}

/* HAL 镜像文件的属主/标签（gnss HAL 以 system 跑、域 mtk_hal_gnss） */
static void hal_label(const char *path)
{
	if (!g_halready) {
		char *chown_argv[] = { "/system/bin/chown", "gps:system",
				       (char *)path, NULL };
		char *chcon_argv[] = { "/system/bin/chcon",
				       "u:object_r:gps_data_file:s0",
				       (char *)path, NULL };

		run_wait(chown_argv);
		run_wait(chcon_argv);
		chmod(path, 0660);
	} else {
		chown(path, 1001, 1000);   /* gps:system */
		chmod(path, 0660);
	}
}

static void write_hal_loc(const char *line)
{
	char tmp[300];
	FILE *fp;

	if (!g_hal_loc[0])
		return;
	snprintf(tmp, sizeof(tmp), "%s.tmp", g_hal_loc);
	fp = fopen(tmp, "w");
	if (!fp)
		return;
	fputs(line, fp);
	fflush(fp);
	fclose(fp);
	hal_label(tmp);
	if (rename(tmp, g_hal_loc) == 0)
		g_halready = 1;
}

static void dump_sysloc(const struct fix *f)
{
	char tmp[300], line[256];
	FILE *fp;
	struct timespec ts;
	long long now, up;
	int acc;

	if (!f->valid)
		return;

	acc = (int)(f->hdop > 0 ? f->hdop * 4.0 : 8.0);
	if (acc < 3)
		acc = 3;
	if (acc > 60)
		acc = 60;

	clock_gettime(CLOCK_REALTIME, &ts);
	now = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
	up = elapsed_ms();

	/* V1 <utc_ms> <elapsed_ms> <lat> <lon> <alt> <speed_mps> <bearing> <acc> <sats> <fixq> */
	snprintf(line, sizeof(line), "V1 %lld %lld %.7f %.7f %.2f %.3f %.2f %d %d %d\n",
		 now, up, f->lat, f->lon, f->alt,
		 f->speed_kn * 0.514444, f->course, acc, f->sats, f->fixq);

	/* 1) system_server 侧 hook 读的那份 */
	if (g_sysfile[0]) {
		snprintf(tmp, sizeof(tmp), "%s.tmp", g_sysfile);
		fp = fopen(tmp, "w");
		if (fp) {
			fputs(line, fp);
			fflush(fp);
			fclose(fp);
			if (!g_sysready) {
				sysloc_label(tmp);
			} else {
				chown(tmp, 1000, 1000);
				chmod(tmp, 0600);
			}
			if (rename(tmp, g_sysfile) == 0)
				g_sysready = 1;
		}
	}

	/* 2) 替换版 gps.default.so 读的那份 */
	write_hal_loc(line);
}

/* 卫星表镜像给 HAL（格式与 App 侧文件一致） */
static void dump_sats_hal(void)
{
	char tmp[300];
	FILE *fp;
	int i, n = 0, used = 0;
	long long now;
	struct timespec ts;

	if (!g_hal_sats[0])
		return;

	snprintf(tmp, sizeof(tmp), "%s.tmp", g_hal_sats);
	fp = fopen(tmp, "w");
	if (!fp)
		return;

	clock_gettime(CLOCK_REALTIME, &ts);
	now = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;

	for (i = 0; i < g_sv_n; i++) {
		if (g_sv[i].stale || now_ms() - g_sv[i].t > 5000)
			continue;
		n++;
		if (g_sv[i].used)
			used++;
	}
	fprintf(fp, "V1 %lld %d %d\n", now, n, used);
	for (i = 0; i < g_sv_n; i++) {
		if (g_sv[i].stale || now_ms() - g_sv[i].t > 5000)
			continue;
		fprintf(fp, "%d %d %d %d %d %d\n", g_sv[i].cons, g_sv[i].svid,
			g_sv[i].cn0x10, g_sv[i].elev, g_sv[i].azim, g_sv[i].used);
	}
	fflush(fp);
	fclose(fp);
	hal_label(tmp);
	if (rename(tmp, g_hal_sats) == 0)
		g_halready = 1;
}

/* ------------------------------------------------------------------ */
/* 注入：调用 cmd location                                            */
/* ------------------------------------------------------------------ */
static char g_provider[16] = "gps";
static int  g_inject = 1;

static int g_provider_ready = 0;

/* 用 /bin/sh 拼完整命令，避免参数个数限制 */
static void inject_location_shell(double lat, double lon, int acc)
{
	char cmd[256];
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	long long ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;

	snprintf(cmd, sizeof(cmd),
		 "/system/bin/cmd location providers set-test-provider-location %s "
		 "--location %.6f,%.6f --accuracy %d --time %lld >/dev/null 2>&1",
		 g_provider, lat, lon, acc, ms);

	pid_t pid = fork();
	if (pid != 0)
		return;
	execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
	_exit(127);
}

static void inject_setup_shell(void)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd),
		 "/system/bin/appops set --uid 0 android:mock_location allow >/dev/null 2>&1; "
		 "/system/bin/cmd location providers add-test-provider %s "
		 "--requiresSatellite --supportsAltitude --supportsSpeed --supportsBearing "
		 "--powerRequirement 1 >/dev/null 2>&1; "
		 "/system/bin/cmd location providers set-test-provider-enabled %s true "
		 ">/dev/null 2>&1",
		 g_provider, g_provider);

	pid_t pid = fork();
	if (pid == 0) {
		execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	waitpid(pid, NULL, 0);
	g_provider_ready = 1;
	logmsg("已注册 test provider: %s", g_provider);
}

/* 长时间没有定位时摘掉 mock provider，让 app 知道 GPS 丢了 */
static void inject_remove_provider(void)
{
	char cmd[256];

	snprintf(cmd, sizeof(cmd),
		 "/system/bin/cmd location providers remove-test-provider %s "
		 ">/dev/null 2>&1", g_provider);

	pid_t pid = fork();
	if (pid == 0) {
		execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	waitpid(pid, NULL, 0);
	logmsg("超过 20 秒无定位，已撤销 test provider");
}

/* ------------------------------------------------------------------ */
static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* system_server 的 pid，用来判断系统是否重启过（test provider 会随之丢失） */
static int system_server_pid(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int pid = 0;

	if (!d)
		return 0;
	while ((e = readdir(d))) {
		char path[64], comm[32];
		int fd, n;
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = (int)read(fd, comm, sizeof(comm) - 1);
		close(fd);
		if (n <= 0)
			continue;
		comm[n] = 0;
		if (strncmp(comm, "system_server", 13) == 0) {
			pid = atoi(e->d_name);
			break;
		}
	}
	closedir(d);
	return pid;
}

/* 简单 key=value 配置文件 */
static void load_conf(const char *path, int *baud, int *interval,
		      int *autobaud, int *vendor, int *product)
{
	FILE *f = fopen(path, "r");
	char line[256];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *p = strchr(line, '=');
		char *nl;
		if (!p || line[0] == '#')
			continue;
		*p++ = 0;
		nl = strpbrk(p, "\r\n");
		if (nl)
			*nl = 0;
		if (!strcasecmp(line, "baud"))
			*baud = atoi(p);
		else if (!strcasecmp(line, "interval"))
			*interval = atoi(p);
		else if (!strcasecmp(line, "autobaud"))
			*autobaud = atoi(p);
		else if (!strcasecmp(line, "provider"))
			snprintf(g_provider, sizeof(g_provider), "%s", p);
		else if (!strcasecmp(line, "vid"))
			*vendor = (int)strtol(p, NULL, 16);
		else if (!strcasecmp(line, "pid"))
			*product = (int)strtol(p, NULL, 16);
		else if (!strcasecmp(line, "log"))
			snprintf(g_logfile, sizeof(g_logfile), "%s", p);
		else if (!strcasecmp(line, "target"))
			snprintf(g_target, sizeof(g_target), "%s", p);
		else if (!strcasecmp(line, "satpath"))
			snprintf(g_satpath, sizeof(g_satpath), "%s", p);
		else if (!strcasecmp(line, "sysfile"))
			snprintf(g_sysfile, sizeof(g_sysfile), "%s", p);
		else if (!strcasecmp(line, "halloc"))
			snprintf(g_hal_loc, sizeof(g_hal_loc), "%s", p);
		else if (!strcasecmp(line, "halsats"))
			snprintf(g_hal_sats, sizeof(g_hal_sats), "%s", p);
		else if (!strcasecmp(line, "cmdinject"))
			g_cmdinject = atoi(p);
		else if (!strcasecmp(line, "verbose"))
			g_verbose = atoi(p);
	}
	fclose(f);
}

static void usage(void)
{
	fprintf(stderr,
		"usbgpsd — USB(PL2303) GPS → Android 定位注入\n"
		"  -v            详细日志（打印原始 NMEA）\n"
		"  --baud N      初始波特率，默认 115200\n"
		"  --autobaud    无数据时自动切换波特率（默认开启）\n"
		"  --no-autobaud 关闭自动切换\n"
		"  --interval MS 注入间隔，默认 1000\n"
		"  --provider P  provider 名，默认 gps\n"
		"  --vid/--pid   USB VID/PID，默认 067b/2303 (PL2303)\n"
		"  --log PATH    日志文件\n"
		"  --readonly    只读串口打印，不注入（调试）\n");
}

int main(int argc, char **argv)
{
	int baud = 115200, interval = 1000, readonly = 0, autobaud = 1;
	int fd = -1;
	struct fix fx;
	char line[1024];
	int linelen = 0;
	char buf[4096];
	long long last_inject = 0, last_data = 0, last_check = 0, last_stat = 0;
	long long last_sats = 0;
	long long last_valid = 0;
	long long n_inject = 0;
	int baud_try = 0;
	int vendor = 0x067b, product = 0x2303;
	int ss_pid = 0;
	int miss = 0;

	load_conf("/data/adb/usbgps/usbgps.conf", &baud, &interval, &autobaud,
		  &vendor, &product);

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) g_verbose = 1;
		else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
		else if (!strcmp(argv[i], "--baud") && i + 1 < argc) baud = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--provider") && i + 1 < argc) snprintf(g_provider, sizeof(g_provider), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--log") && i + 1 < argc) snprintf(g_logfile, sizeof(g_logfile), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--readonly")) readonly = 1;
		else if (!strcmp(argv[i], "--autobaud")) autobaud = 1;
		else if (!strcmp(argv[i], "--no-autobaud")) autobaud = 0;
		else if (!strcmp(argv[i], "--vid") && i + 1 < argc) vendor = (int)strtol(argv[++i], NULL, 16);
		else if (!strcmp(argv[i], "--pid") && i + 1 < argc) product = (int)strtol(argv[++i], NULL, 16);
	}

	if (readonly)
		g_inject = 0;

	if (g_logfile[0]) {
		g_logfp = fopen(g_logfile, "a");
		if (g_logfp) setvbuf(g_logfp, NULL, _IOLBF, 0);
	}

	signal(SIGCHLD, SIG_IGN);
	memset(&fx, 0, sizeof(fx));

	logmsg("usbgpsd 启动：baud=%d interval=%d autobaud=%d inject=%d",
	       baud, interval, autobaud, g_inject);

	/* 单实例锁 */
	int lockfd = open("/data/local/tmp/usbgpsd.lock", O_RDWR | O_CREAT, 0600);
	if (lockfd >= 0 && flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
		logmsg("已有实例在运行，退出");
		return 1;
	}

	/* 候选波特率表（自动切换用） */
	int bauds[] = { 115200, 9600, 38400, 57600, 230400, 460800, 4800 };
	int nbaud = (int)(sizeof(bauds) / sizeof(bauds[0]));

	baud_try = 0;
	for (int i = 0; i < nbaud; i++)
		if (bauds[i] == baud) { baud_try = i; break; }

	last_stat = now_ms();
	if (g_inject && g_cmdinject) {
		ss_pid = system_server_pid();
		inject_setup_shell();
	}

	for (;;) {
		if (fd < 0) {
			fd = pl2303_open_device(vendor, product);
			if (fd < 0) {
				if ((miss++ % 30) == 0)
					logmsg("未找到 USB-GPS(PL2303 %04x:%04x)，持续重试中",
					       vendor, product);
				sleep(2);
				continue;
			}
			miss = 0;
			pl2303_startup(fd);
			pl2303_reset_pipes(fd);
			pl2303_set_line(fd, bauds[baud_try], 8, 0, 0);
			pl2303_set_control(fd, 0x03);
			pl2303_flow_off(fd);
			logmsg("串口初始化完成，波特率 %d", bauds[baud_try]);
			last_data = now_ms();
			linelen = 0;
		}

		int n = usb_bulk_in(fd, buf, sizeof(buf), 300);
		if (n < 0) {
			int e = errno;
			if (e == ETIMEDOUT || e == EAGAIN)
				n = 0;
			else {
				logmsg("读串口失败(%s)，重新枚举设备", strerror(e));
				close(fd);
				fd = -1;
				sleep(1);
				continue;
			}
		}

		long long t = now_ms();

		/* 长时间没有数据 → 尝试下一个波特率 */
		if (n == 0 && autobaud) {
			if (t - last_data > 8000) {
				baud_try = (baud_try + 1) % nbaud;
				logmsg("8 秒无数据，切换波特率 → %d", bauds[baud_try]);
				pl2303_set_line(fd, bauds[baud_try], 8, 0, 0);
				last_data = t;
			}
		}

		for (int i = 0; i < n; i++) {
			char c = buf[i];
			if (c == '\r')
				continue;
			if (c == '\n') {
				line[linelen] = 0;
				if (linelen > 6) {
					if (g_verbose)
						logmsg("NMEA: %s", line);
					nmea_parse(line, &fx);
					last_data = now_ms();
				}
				linelen = 0;
				continue;
			}
			if (linelen < (int)sizeof(line) - 1)
				line[linelen++] = c;
			else
				linelen = 0;
		}

		/* 重新有定位：先保证 provider 在 */
		if (g_inject && g_cmdinject && fx.valid && !g_provider_ready) {
			inject_setup_shell();
			last_inject = 0;
		}

		/* 长时间无定位：撤销 provider，避免导航卡在旧坐标上 */
		if (g_inject && g_cmdinject && !fx.valid && g_provider_ready && last_valid &&
		    t - last_valid > 20000) {
			inject_remove_provider();
			g_provider_ready = 0;
		}

		/* 注入 */
		if (g_inject && fx.valid && t - last_inject >= interval) {
			int acc = (int)(fx.hdop > 0 ? fx.hdop * 4.0 : 8.0);
			if (acc < 3) acc = 3;
			if (acc > 60) acc = 60;
			if (g_cmdinject)
				inject_location_shell(fx.lat, fx.lon, acc);
			last_inject = t;
			last_valid = t;
			n_inject++;
			if (g_verbose)
				logmsg("注入 %.6f,%.6f acc=%d sats=%d%s",
				       fx.lat, fx.lon, acc, fx.sats,
				       g_cmdinject ? "" : "(系统层)");
		}

		/* 系统层注入文件：每次有效定位都刷新，system_server 侧 1Hz 读取 */
		if (g_inject && fx.valid)
			dump_sysloc(&fx);

		/* 卫星视图每秒落盘一次（给 App 侧 GnssStatus 伪造用） */
		if (t - last_sats >= 1000) {
			last_sats = t;
			dump_sats();
			dump_sats_hal();
		}

		/* 每 3 秒检查一次：系统重启（system_server 换 pid）后重新注册 provider */
		if (g_inject && g_cmdinject && t - last_check > 3000) {
			int pid = system_server_pid();
			last_check = t;
			if (pid > 0 && pid != ss_pid) {
				ss_pid = pid;
				g_provider_ready = 0;
				logmsg("system_server 变化(%d)，重新注册 provider", pid);
				inject_setup_shell();
			} else if (!g_provider_ready) {
				inject_setup_shell();
			}
		}

		/* 5 分钟一条状态日志 */
		if (t - last_stat > 300000) {
			last_stat = t;
			long long age = last_valid ? (t - last_valid) : (t - last_stat);
			logmsg("状态：fix=%d sats=%d hdop=%.1f lat=%.6f lon=%.6f 已注入=%lld 丢定位=%llds",
			       fx.valid, fx.sats, fx.hdop, fx.lat, fx.lon,
			       n_inject, age / 1000);
		}
	}

	return 0;
}