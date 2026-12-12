/*
 * 极简 ABI 声明头：不依赖任何 libc 头文件，只为把 gps.h 需要的基础类型和
 * 我们用到的那几个 bionic 函数声明出来。链接时 -nostdlib，符号在运行时
 * 由 HAL 进程里已加载的 bionic libc 解析。
 */
#pragma once
#ifndef USBGPS_HALCOMPAT_H
#define USBGPS_HALCOMPAT_H

typedef unsigned long      size_t;
typedef long               ssize_t;
typedef long               time_t;
typedef long long          int64_t;
typedef unsigned long long uint64_t;
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef unsigned int       useconds_t;

typedef __builtin_va_list va_list;

#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)

#ifndef NULL
#define NULL ((void *)0)
#endif

#define __BEGIN_DECLS
#define __END_DECLS

struct timespec {
	long tv_sec;
	long tv_nsec;
};

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

#define O_RDONLY 00000000
#define O_WRONLY 00000001
#define O_CREAT  00000100
#define O_APPEND 00002000

typedef struct __sFILE FILE;

int    snprintf(char *buf, size_t n, const char *fmt, ...);
int    vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int    sscanf(const char *s, const char *fmt, ...);
FILE  *fopen(const char *path, const char *mode);
char  *fgets(char *buf, int n, FILE *fp);
int    fclose(FILE *fp);
int    fputs(const char *s, FILE *fp);
int    fflush(FILE *fp);
int    open(const char *path, int flags, ...);
ssize_t write(int fd, const void *buf, size_t n);
int    close(int fd);
int    usleep(useconds_t usec);
int    clock_gettime(int clk, struct timespec *ts);
time_t time(time_t *t);
void  *memcpy(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    strcmp(const char *a, const char *b);

typedef unsigned long pthread_t;

int pthread_create(pthread_t *t, const void *attr,
		   void *(*fn)(void *), void *arg);

#endif
typedef unsigned char u_char;
typedef unsigned short sa_family_t;
struct sockaddr_storage { sa_family_t ss_family; char __ss_data[126]; };

