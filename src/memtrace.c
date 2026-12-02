/*
 * vitaGL memory tracer: wraps vitaGL's internal allocator (vgl_malloc & co,
 * linked with -Wl,--wrap) and keeps live bytes per call site, so the log shows
 * what is eating VRAM/RAM/PHYCONT during a race.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <pthread.h>
#include "util.h"

void *__real_vgl_malloc(size_t size, int type);
void *__real_vgl_memalign(size_t align, size_t size, int type);
void *__real_vgl_calloc(size_t n, size_t size, int type);
void *__real_vgl_realloc(void *p, size_t size);
void __real_vgl_free(void *p);
size_t vgl_malloc_usable_size(void *p);

#define SITES 256
#define LIVE (1 << 16)
#define TEXT_LO 0x81000000u
#define TEXT_HI 0x81400000u

typedef struct { uint32_t ra0, ra1; int type; long long live; unsigned count; } site_t;
typedef struct { void *p; uint32_t size; uint16_t site; } live_t;

static site_t sites[SITES];
static unsigned nsites = 0;
static live_t live[LIVE];
static pthread_mutex_t mt_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned dropped = 0;

static inline uint32_t stack_caller(uint32_t ra0) {
	uint32_t *sp = (uint32_t *)__builtin_frame_address(0);
	for (int i = 0; i < 96; i++) {
		uint32_t v = sp[i];
		if ((v & 1) && v >= TEXT_LO && v < TEXT_HI && v != ra0) return v;
	}
	return 0;
}

static unsigned site_for(uint32_t ra0, uint32_t ra1, int type) {
	for (unsigned i = 0; i < nsites; i++)
		if (sites[i].ra0 == ra0 && sites[i].ra1 == ra1 && sites[i].type == type) return i;
	if (nsites < SITES) {
		sites[nsites].ra0 = ra0; sites[nsites].ra1 = ra1; sites[nsites].type = type;
		return nsites++;
	}
	return SITES - 1;
}

static void track(void *p, int type, uint32_t ra0, uint32_t ra1) {
	if (!p || type == 4) return;   /* type 4 = newlib heap, already logged elsewhere */
	uint32_t sz = (uint32_t)vgl_malloc_usable_size(p);
	pthread_mutex_lock(&mt_lock);
	unsigned s = site_for(ra0, ra1, type);
	unsigned h = ((uint32_t)p >> 4) * 2654435761u >> 16;
	for (unsigned n = 0; n < LIVE; n++, h = (h + 1) & (LIVE - 1)) {
		if (live[h].p == NULL || live[h].p == (void *)1) {
			live[h].p = p; live[h].size = sz; live[h].site = s;
			sites[s].live += sz; sites[s].count++;
			pthread_mutex_unlock(&mt_lock);
			return;
		}
	}
	dropped++;
	pthread_mutex_unlock(&mt_lock);
}

static void untrack(void *p) {
	if (!p) return;
	pthread_mutex_lock(&mt_lock);
	unsigned h = ((uint32_t)p >> 4) * 2654435761u >> 16;
	for (unsigned n = 0; n < LIVE; n++, h = (h + 1) & (LIVE - 1)) {
		if (live[h].p == p) {
			site_t *s = &sites[live[h].site];
			s->live -= live[h].size; s->count--;
			live[h].p = (void *)1;   /* tombstone */
			break;
		}
		if (live[h].p == NULL) break;
	}
	pthread_mutex_unlock(&mt_lock);
}

#define RA0 ((uint32_t)__builtin_return_address(0))

void *__wrap_vgl_malloc(size_t size, int type) {
	void *p = __real_vgl_malloc(size, type);
	uint32_t ra = RA0;
	if (type != 4) track(p, type, ra, stack_caller(ra));
	return p;
}
void *__wrap_vgl_memalign(size_t align, size_t size, int type) {
	void *p = __real_vgl_memalign(align, size, type);
	uint32_t ra = RA0;
	if (type != 4) track(p, type, ra, stack_caller(ra));
	return p;
}
void *__wrap_vgl_calloc(size_t n, size_t size, int type) {
	void *p = __real_vgl_calloc(n, size, type);
	uint32_t ra = RA0;
	if (type != 4) track(p, type, ra, stack_caller(ra));
	return p;
}
void *__wrap_vgl_realloc(void *old, size_t size) {
	untrack(old);
	void *p = __real_vgl_realloc(old, size);
	uint32_t ra = RA0;
	track(p, 0, ra, stack_caller(ra));
	return p;
}
void __wrap_vgl_free(void *p) {
	untrack(p);
	__real_vgl_free(p);
}

void memtrace_report(unsigned frame) {
	static site_t copy[SITES];
	unsigned n;
	long long total = 0;
	pthread_mutex_lock(&mt_lock);
	n = nsites;
	memcpy(copy, sites, n * sizeof(site_t));
	pthread_mutex_unlock(&mt_lock);
	for (unsigned i = 0; i < n; i++) total += copy[i].live;
	/* selection sort, biggest first */
	for (unsigned i = 0; i < n && i < 16; i++) {
		unsigned b = i;
		for (unsigned j = i + 1; j < n; j++) if (copy[j].live > copy[b].live) b = j;
		site_t t = copy[i]; copy[i] = copy[b]; copy[b] = t;
	}
	L("memtrace frame %u: vitaGL vivo %u KB en %u sitios (perdidos %u) base %08X", frame, (unsigned)(total / 1024), n,
	  dropped, (unsigned)(uintptr_t)&memtrace_report);
	for (unsigned i = 0; i < n && i < 16 && copy[i].live > 512 * 1024; i++)
		L("  memtrace %6u KB  %5u bloques  tipo %d  en %08X / %08X", (unsigned)(copy[i].live / 1024), copy[i].count,
		  copy[i].type, (unsigned)copy[i].ra0, (unsigned)copy[i].ra1);
}
