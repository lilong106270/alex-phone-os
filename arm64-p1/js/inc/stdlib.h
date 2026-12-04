#ifndef QJS_STDLIB_H
#define QJS_STDLIB_H
#include <stddef.h>
#include <stdint.h>
typedef long ssize_t;
void *malloc(size_t n);
void *calloc(size_t n, size_t sz);
void *realloc(void *p, size_t n);
void free(void *p);
size_t malloc_usable_size(void *p);
void abort(void);
void exit(int code);
int atoi(const char *s);
long atol(const char *s);
long long atoll(const char *s);
double atof(const char *s);
double strtod(const char *s, char **end);
float strtof(const char *s, char **end);
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
int abs(int x);
long labs(long x);
long long llabs(long long x);
void qsort(void *base, size_t nmemb, size_t size, int (*cmp)(const void *, const void *));
#define alloca __builtin_alloca
int rand(void);
void srand(unsigned seed);
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX 2147483647
#endif
