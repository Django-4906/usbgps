/*
 * nmealink —— 把 NMEA 文本流灌进一个伪终端，供 mnld 从 /dev/stpgps 读取
 *
 * 用法： nmealink /path/to/nmea.txt
 *   - 创建 pty，把 slave 路径写到 /data/local/tmp/pty.name
 *   - 每秒把整个 nmea.txt 写一遍到 master（相当于 GPS 芯片持续吐数据）
 *
 * 编译： zig cc -target aarch64-linux-musl -Os -static -o nmealink nmealink.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <errno.h>

int main(int argc, char **argv)
{
	const char *src = argc > 1 ? argv[1] : "/data/local/tmp/nmea.txt";
	int m, n;
	char buf[8192];
	struct termios t;

	m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0) {
		perror("posix_openpt");
		return 1;
	}
	if (grantpt(m) || unlockpt(m)) {
		perror("grantpt/unlockpt");
		return 1;
	}
	/* 原始模式：不做回显/行缓冲/CRLF 转换 */
	if (tcgetattr(m, &t) == 0) {
		cfmakeraw(&t);
		cfsetispeed(&t, B115200);
		cfsetospeed(&t, B115200);
		tcsetattr(m, TCSANOW, &t);
	}

	char *slave = ptsname(m);
	FILE *f = fopen("/data/local/tmp/pty.name", "w");
	if (f) {
		fprintf(f, "%s\n", slave);
		fclose(f);
	}
	fprintf(stderr, "PTY master=%d slave=%s\n", m, slave);

	for (;;) {
		int fd = open(src, O_RDONLY);
		if (fd < 0) {
			sleep(1);
			continue;
		}
		while ((n = read(fd, buf, sizeof(buf))) > 0) {
			int off = 0;
			while (off < n) {
				int w = write(m, buf + off, n - off);
				if (w <= 0) {
					if (errno == EAGAIN) { usleep(20000); continue; }
					break;
				}
				off += w;
			}
			usleep(50000);
		}
		close(fd);
		sleep(1);
	}
	return 0;
}