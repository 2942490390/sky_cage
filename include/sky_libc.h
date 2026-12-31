/*
 * sky_libc.h - libc 声明适配层
 *   __APPLE__ 或 Linux 宿主单测：使用真实系统头文件；
 *   -DSKY_CROSS_IOS（Linux 交叉编译 iOS Mach-O，-nostdlib）：声明符号供 lld 动态查找。
 */
#ifndef SKY_LIBC_H
#define SKY_LIBC_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "sky_mach.h"

#if SKY_HAS_APPLE_SDK || !defined(SKY_CROSS_IOS)
#  include <stdio.h>
#  include <stdlib.h>
#  include <string.h>
#  include <unistd.h>
#  include <time.h>
#  if SKY_TARGET_APPLE
#    include <sys/time.h>
#  endif
#  include <fcntl.h>
#  include <sys/stat.h>
#else
typedef struct __sky_FILE FILE;
#  define EOF (-1)
#  define SEEK_SET 0
#  define SEEK_END 2
extern FILE *fopen(const char *, const char *);
extern char *fgets(char *, int, FILE *);
extern char *strchr(const char *, int);
extern char *strrchr(const char *, int);
extern char *strstr(const char *, const char *);
extern int   vsnprintf(char *, size_t, const char *, va_list);
extern int   fclose(FILE *);
extern size_t fread(void *, size_t, size_t, FILE *);
extern size_t fwrite(const void *, size_t, size_t, FILE *);
extern int   fprintf(FILE *, const char *, ...);
extern int   fflush(FILE *);
extern int   fseek(FILE *, long, int);
extern long  ftell(FILE *);
extern void  rewind(FILE *);
extern int   remove(const char *);
extern int   snprintf(char *, size_t, const char *, ...);
extern int   sscanf(const char *, const char *, ...);
extern double atof(const char *);
extern int   atoi(const char *);
extern unsigned long strtoul(const char *, char **, int);
extern size_t strlen(const char *);
extern char *strcpy(char *, const char *);
extern int   strcmp(const char *, const char *);
extern int   strncmp(const char *, const char *, size_t);
extern void *memset(void *, int, size_t);
extern void *memcpy(void *, const void *, size_t);
extern int   memcmp(const void *, const void *, size_t);
extern void *malloc(size_t);
extern void  free(void *);
extern float sqrtf(float);
extern float cosf(float);
extern float sinf(float);
extern unsigned int sleep(unsigned int);
extern int   usleep(unsigned int);
extern long  time(long *);
extern char *getenv(const char *);
#endif

#endif /* SKY_LIBC_H */
