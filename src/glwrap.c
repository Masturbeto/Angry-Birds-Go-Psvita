/*
 * GL wrappers to save GPU memory on the Vita.
 *
 * Big textures (>= TEX_LIMIT on a side) are uploaded at half resolution.
 * If the game later uploads mip levels for that texture, every level is shifted
 * down by one (level 1, which is already half size, replaces our downscaled
 * level 0, and so on), so quality is the best the game provides at that size.
 */
#include <vitaGL.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "util.h"

#define TEX_MAX 1024  /* largest side kept on the GPU (big RGBA ones are stored as DXT instead) */
#define MAX_TEX_ID 16384

static uint8_t shifted[MAX_TEX_ID]; /* number of mip levels dropped for this texture */
static unsigned downscaled_count = 0;
static uint8_t dxt_mode[MAX_TEX_ID]; /* 0 = plain, 1 = stored as DXT1, 2 = stored as DXT5 */
static unsigned dxt_count = 0;
static unsigned long long dxt_saved = 0;
extern void stb_compress_dxt_block(unsigned char *dest, const unsigned char *src_rgba, int alpha, int mode);


/* ------------------------------------------------ DXT disk cache -- */
/* Compressing to DXT on the Vita CPU is slow (over a second for a 1024x1024
 * texture). Every result is saved in ux0:data/abgo/texcache, keyed by a hash
 * of the source pixels, so later loads read it back instead. */
#include <stdio.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#define TEXCACHE_DIR "ux0:data/abgo/texcache"
#define TEXCACHE_MIN 8192   /* smaller results are cheap to recompute */
static int texcache_ready = 0;
static unsigned tc_hits = 0, tc_miss = 0;
static unsigned long long tc_us_hit = 0, tc_us_miss = 0;

static uint64_t fast_hash(const void *p, size_t n, uint64_t seed) {
	const uint32_t *w = p;
	uint64_t a = seed ^ 0x9E3779B97F4A7C15ULL, b = n * 0xC2B2AE3D27D4EB4FULL;
	size_t i, nw = n / 4;
	for (i = 0; i + 1 < nw; i += 2) {
		a = (a ^ w[i]) * 0x100000001B3ULL;
		b = (b ^ w[i + 1]) * 0x100000001B3ULL;
	}
	for (i *= 4; i < n; i++) a = (a ^ ((const uint8_t *)p)[i]) * 0x100000001B3ULL;
	a ^= b * 0x9E3779B97F4A7C15ULL;
	a ^= a >> 29;
	return a ? a : 1;
}
static void texcache_path(char *out, uint64_t key) {
	snprintf(out, 96, TEXCACHE_DIR "/%X/%016llX.dxt", (unsigned)(key >> 60), (unsigned long long)key);
}
static void texcache_init(void) {
	if (texcache_ready) return;
	texcache_ready = 1;
	sceIoMkdir(TEXCACHE_DIR, 0777);
	char d[64];
	for (int i = 0; i < 16; i++) { snprintf(d, sizeof(d), TEXCACHE_DIR "/%X", i); sceIoMkdir(d, 0777); }
}
static void *texcache_get(uint64_t key, int size) {
	texcache_init();
	char path[96];
	texcache_path(path, key);
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	void *d = malloc(size);
	int ok = d && fread(d, 1, size, f) == (size_t)size && fgetc(f) == EOF;
	fclose(f);
	if (!ok) { free(d); return NULL; }
	return d;
}
static void texcache_put(uint64_t key, const void *d, int size) {
	char path[96];
	texcache_path(path, key);
	FILE *f = fopen(path, "wb");
	if (!f) return;
	int ok = fwrite(d, 1, size, f) == (size_t)size;
	fclose(f);
	if (!ok) sceIoRemove(path);
}
static void texcache_stats(int hit, uint64_t t0) {
	uint64_t dt = sceKernelGetProcessTimeWide() - t0;
	if (hit) { tc_hits++; tc_us_hit += dt; } else { tc_miss++; tc_us_miss += dt; }
	unsigned n = tc_hits + tc_miss;
	if (n <= 3 || n % 50 == 0)
		L("cache texturas: %u leidas (%u ms), %u convertidas (%u ms)", tc_hits, (unsigned)(tc_us_hit / 1000),
		  tc_miss, (unsigned)(tc_us_miss / 1000));
}

/* RGBA8/RGB8 -> DXT1 (mode 1) or DXT5 (mode 2). Handles sizes that are not a
 * multiple of 4 (small mip levels) by clamping reads at the edge. */
static void *rgba_to_dxt(const uint8_t *src, int w, int h, int bpp, int mode, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4, bs = mode == 1 ? 8 : 16;
	uint8_t *dst = malloc(bw * bh * bs);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int by = 0; by < bh; by++)
		for (int bx = 0; bx < bw; bx++) {
			for (int y = 0; y < 4; y++) {
				int sy = by * 4 + y; if (sy >= h) sy = h - 1;
				for (int x = 0; x < 4; x++) {
					int sx = bx * 4 + x; if (sx >= w) sx = w - 1;
					const uint8_t *s = src + (sy * w + sx) * bpp;
					uint8_t *d = px + (y * 4 + x) * 4;
					d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = bpp == 4 ? s[3] : 255;
				}
			}
			stb_compress_dxt_block(dst + (by * bw + bx) * bs, px, mode == 2, 0);
		}
	*out_size = bw * bh * bs;
	return dst;
}

static int has_alpha(const uint8_t *p, int w, int h) {
	for (int i = 0, n = w * h; i < n; i++) if (p[i * 4 + 3] != 255) return 1;
	return 0;
}

/* Expand packed 16-bit texels to RGBA8 so they can be compressed too. */
static uint8_t *expand16(const uint16_t *s, int w, int h, GLenum type) {
	uint8_t *d = malloc((size_t)w * h * 4);
	if (!d) return NULL;
	for (int i = 0, n = w * h; i < n; i++) {
		uint16_t v = s[i];
		uint8_t *o = d + i * 4;
		if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
			o[0] = ((v >> 12) & 15) * 17; o[1] = ((v >> 8) & 15) * 17; o[2] = ((v >> 4) & 15) * 17; o[3] = (v & 15) * 17;
		} else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
			int r = (v >> 11) & 31, g = (v >> 6) & 31, b = (v >> 1) & 31;
			o[0] = (r << 3) | (r >> 2); o[1] = (g << 3) | (g >> 2); o[2] = (b << 3) | (b >> 2); o[3] = (v & 1) ? 255 : 0;
		} else { /* 5_6_5 */
			int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
			o[0] = (r << 3) | (r >> 2); o[1] = (g << 2) | (g >> 4); o[2] = (b << 3) | (b >> 2); o[3] = 255;
		}
	}
	return d;
}
static int is16(GLenum fmt, GLenum type) {
	return (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1) ? fmt == GL_RGBA :
	       (type == GL_UNSIGNED_SHORT_5_6_5 ? fmt == GL_RGB : 0);
}

static int bytes_per_pixel(GLenum fmt, GLenum type);
/* Census of big textures that stay uncompressed, to know what else eats memory. */
static unsigned plain_logged = 0;
static unsigned long long plain_bytes = 0;
static void note_plain(int id, int level, GLint ifmt, int w, int h, GLenum fmt, GLenum type, const void *data) {
	int bpp = bytes_per_pixel(fmt, type);
	unsigned sz = (unsigned)w * h * (bpp < 0 ? 2 : (bpp ? bpp : 4));
	if (level == 0) plain_bytes += sz;
	if (level == 0 && sz >= 128 * 1024 && plain_logged < 60) {
		plain_logged++;
		L("textura sin comprimir %d: %dx%d ifmt 0x%X fmt 0x%X tipo 0x%X %s | total sin comprimir %u KB", id, w, h, ifmt, fmt,
		  type, data ? "con datos" : "SIN datos (render target?)", (unsigned)(plain_bytes / 1024));
	}
}

static int dxt_eligible(GLint ifmt, GLenum fmt, GLenum type) {
	return type == GL_UNSIGNED_BYTE && (fmt == GL_RGBA || fmt == GL_RGB) && (GLenum)ifmt == fmt;
}

static int upload_dxt(GLenum target, GLint level, int mode, int w, int h, int bpp, const void *px) {
	int bs = mode == 1 ? 8 : 16, size = ((w + 3) / 4) * ((h + 3) / 4) * bs;
	void *d = NULL;
	uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
	if (size >= TEXCACHE_MIN) {
		uint32_t hdr[4] = { (uint32_t)w, (uint32_t)h, (uint32_t)bpp, (uint32_t)mode };
		key = fast_hash(px, (size_t)w * h * bpp, fast_hash(hdr, sizeof(hdr), 0x41424731));
		d = texcache_get(key, size);
	}
	if (d) texcache_stats(1, t0);
	else {
		d = rgba_to_dxt(px, w, h, bpp, mode, &size);
		if (!d) return 0;
		if (key) { texcache_put(key, d, size); texcache_stats(0, t0); }
	}
	glCompressedTexImage2D(target, level, mode == 1 ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
	                       w, h, 0, size, d);
	free(d);
	long long plain = (long long)w * h * 4;   /* vitaGL stores RGB as RGBA too */
	if (plain > size) dxt_saved += plain - size;
	return 1;
}

static int bound_tex_is_dxt(void) {
	GLint id = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
	return id > 0 && id < MAX_TEX_ID && dxt_mode[id];
}

static int bytes_per_pixel(GLenum fmt, GLenum type) {
	if (type == GL_UNSIGNED_BYTE) {
		switch (fmt) {
		case GL_RGBA: return 4;
		case GL_RGB: return 3;
		case GL_LUMINANCE_ALPHA: return 2;
		case GL_LUMINANCE: case GL_ALPHA: return 1;
		}
		return 0;
	}
	if (type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1)
		return -2; /* packed 16-bit: nearest sampling */
	return 0;
}

static void *downscale(const void *src, int w, int h, int bpp) {
	int nw = w / 2, nh = h / 2;
	if (bpp < 0) {
		uint16_t *d = malloc(nw * nh * 2);
		if (!d) return NULL;
		const uint16_t *s = src;
		for (int y = 0; y < nh; y++)
			for (int x = 0; x < nw; x++)
				d[y * nw + x] = s[(y * 2) * w + x * 2];
		return d;
	}
	uint8_t *d = malloc(nw * nh * bpp);
	if (!d) return NULL;
	const uint8_t *s = src;
	int stride = w * bpp;
	for (int y = 0; y < nh; y++) {
		const uint8_t *r0 = s + (y * 2) * stride, *r1 = r0 + stride;
		uint8_t *o = d + y * nw * bpp;
		for (int x = 0; x < nw; x++)
			for (int c = 0; c < bpp; c++) {
				int i = x * 2 * bpp + c;
				o[x * bpp + c] = (r0[i] + r0[i + bpp] + r1[i] + r1[i + bpp] + 2) >> 2;
			}
	}
	return d;
}

void glTexImage2D_impl(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                       GLint border, GLenum fmt, GLenum type, const void *data) {
	/* Empty 16-bit RGBA textures are render targets (the game draws its HUD
	 * into one). vitaGL cannot render into 4444/5551 surfaces, so give them
	 * a plain RGBA8 storage instead. */
	if (!data && fmt == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) {
		/* same for 565 render targets (the game's glow/blur passes) */
		static unsigned n565 = 0;
		if (n565++ < 10) L("render target %dx%d RGB565 -> RGB8", (int)w, (int)h);
		type = GL_UNSIGNED_BYTE;
		ifmt = GL_RGB;
	}
	if (!data && fmt == GL_RGBA && (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1)) {
		static unsigned n = 0;
		if (n++ < 10) L("render target %dx%d de 16 bits -> RGBA8", (int)w, (int)h);
		type = GL_UNSIGNED_BYTE;
		ifmt = GL_RGBA;
	}
	if (target == GL_TEXTURE_2D) {
		GLint id = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
		if (id > 0 && id < MAX_TEX_ID) {
			int bpp = bytes_per_pixel(fmt, type);
			if (level == 0) {
				shifted[id] = 0;
				dxt_mode[id] = 0;
				int cw = w, ch = h, k = 0;
				void *cur = (void *)data, *owned = NULL;
				if (data && bpp && (w > TEX_MAX || h > TEX_MAX)) {
					while ((cw > TEX_MAX || ch > TEX_MAX) && cw >= 2 && ch >= 2 && !(cw & 1) && !(ch & 1)) {
						void *small = downscale(cur, cw, ch, bpp);
						if (!small) break;
						free(owned);
						owned = cur = small;
						cw /= 2; ch /= 2; k++;
					}
					if (k && downscaled_count++ < 30)
						L("textura %d reducida %dx%d -> %dx%d", (int)id, (int)w, (int)h, cw, ch);
				}
				/* 16-bit textures: expand and compress as well */
				/* 16-bit textures with alpha up to 512x512 are the game's effects and
				 * particles: DXT5 made them blocky/noisy, keep them native */
				int fx16 = (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1) && cw <= 512 && ch <= 512;
				if (data && is16(fmt, type) && !fx16 && cw >= 64 && ch >= 64 && !(cw & 3) && !(ch & 3)) {
					uint8_t *rgba = expand16(cur, cw, ch, type);
					if (rgba) {
						int mode = type == GL_UNSIGNED_SHORT_5_6_5 ? 1 : 2;
						int ok = upload_dxt(target, 0, mode, cw, ch, 4, rgba);
						free(rgba);
						if (ok) {
							dxt_mode[id] = mode | 0x80;   /* 0x80: source is 16-bit */
							shifted[id] = k;
							free(owned);
							dxt_count++;
							if (dxt_count <= 5 || dxt_count % 25 == 0)
								L("texturas ->DXT: %u (ultima %d %dx%d de 16 bits), ahorro total %u KB", dxt_count, (int)id, cw, ch,
								  (unsigned)(dxt_saved / 1024));
							return;
						}
					}
				}
				/* big RGBA/RGB textures: store compressed (4-8x less memory) */
				if (data && dxt_eligible(ifmt, fmt, type) && cw >= 128 && ch >= 128 && !(cw & 3) && !(ch & 3)) {
					int mode = (bpp == 3 || !has_alpha(cur, cw, ch)) ? 1 : 2;
					if (upload_dxt(target, 0, mode, cw, ch, bpp, cur)) {
						dxt_mode[id] = mode;
						shifted[id] = k;
						free(owned);
						dxt_count++;
						if (dxt_count <= 5 || dxt_count % 25 == 0)
							L("texturas RGBA->DXT: %u (ultima %d %dx%d DXT%d), ahorro total %u KB",
							  dxt_count, (int)id, cw, ch, mode == 1 ? 1 : 5, (unsigned)(dxt_saved / 1024));
						return;
					}
				}
				note_plain(id, 0, ifmt, cw, ch, fmt, type, cur);
				if (k) {
					glTexImage2D(target, 0, ifmt, cw, ch, border, fmt, type, cur);
					free(owned);
					shifted[id] = k;
					return;
				}
			} else if (shifted[id] || dxt_mode[id]) {
				/* drop mip levels that are still bigger than what we kept */
				if (level < shifted[id]) return;
				GLint lvl = level - shifted[id];
				if (dxt_mode[id]) {
					int mode = dxt_mode[id] & 0x7F;
					if (data && (dxt_mode[id] & 0x80) && is16(fmt, type)) {
						uint8_t *rgba = expand16(data, w, h, type);
						if (rgba) { upload_dxt(target, lvl, mode, w, h, 4, rgba); free(rgba); }
					} else if (data && dxt_eligible(ifmt, fmt, type))
						upload_dxt(target, lvl, mode, w, h, bpp, data);
					return;
				}
				glTexImage2D(target, lvl, ifmt, w, h, border, fmt, type, data);
				return;
			}
		}
	}
	glTexImage2D(target, level, ifmt, w, h, border, fmt, type, data);
}

/* Partial updates and mipmap generation cannot work on a texture we stored
 * as DXT; skip them (and say so in the log). */
static void tex_sub_image(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *data) {
	if (target == GL_TEXTURE_2D) {
		GLint id = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
		static unsigned n = 0;
		if (n++ < 40)
			L("glTexSubImage2D tex %d nivel %d en (%d,%d) %dx%d fmt 0x%X tipo 0x%X%s%s", (int)id, (int)level, (int)x, (int)y,
			  (int)w, (int)h, fmt, type, (id > 0 && id < MAX_TEX_ID && shifted[id]) ? " [REDUCIDA]" : "",
			  (id > 0 && id < MAX_TEX_ID && dxt_mode[id]) ? " [DXT, ignorado]" : "");
		if (id > 0 && id < MAX_TEX_ID && dxt_mode[id]) return;
	}
	glTexSubImage2D(target, level, x, y, w, h, fmt, type, data);
}
static void generate_mipmap(GLenum target) {
	if (target == GL_TEXTURE_2D && bound_tex_is_dxt()) return;
	glGenerateMipmap(target);
}

/* ------------------------------------------------ GPU memory accounting -- */
/* Logs what (besides textures) eats vitaGL memory, to find the VRAM hog. */
static unsigned long long buf_bytes = 0, ctex_bytes = 0, rb_bytes = 0;
static unsigned buf_calls = 0, ctex_calls = 0;

static void report(const char *what, unsigned size) {
	static unsigned long long last_total = 0;
	unsigned long long total = buf_bytes + ctex_bytes + rb_bytes;
	if (size >= 4 * 1024 * 1024 || total - last_total >= 8 * 1024 * 1024) {
		L("GPU: %s de %u KB | acumulado buffers %u KB (%u), comprimidas %u KB (%u), renderbuffers %u KB | VRAM libre %u KB RAM libre %u KB",
		  what, size / 1024, (unsigned)(buf_bytes / 1024), buf_calls, (unsigned)(ctex_bytes / 1024), ctex_calls,
		  (unsigned)(rb_bytes / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024));
		last_total = total;
	}
}

/* The game re-specifies dynamic buffers with glBufferData many times per frame.
 * vitaGL allocates fresh GPU memory each time and frees the old block later,
 * which exhausts every pool during a race. If the buffer already has enough
 * storage, update it in place instead of reallocating. */
/* vitaGL does not answer glGetIntegerv(GL_*_BUFFER_BINDING) (always 0), so the
 * render thread's buffer bindings are tracked here. */
static GLuint r_abuf = 0, r_ebuf = 0;
static void bind_buffer_tracked(GLenum target, GLuint buf);

/* vitaGL names buffers with memory addresses (e.g. 0x84B4B328), not 1,2,3...,
 * so capacities live in a small open-addressing hash table keyed by name. */
#define BUF_HASH_SIZE 16384 /* power of two */
typedef struct { GLuint name; GLsizeiptr cap, used; } buf_slot;
static buf_slot buf_table[BUF_HASH_SIZE];
static unsigned long long buf_reused = 0;

static unsigned buf_hash(GLuint n) { n ^= n >> 16; n *= 0x45d9f3b; n ^= n >> 16; return n & (BUF_HASH_SIZE - 1); }

static buf_slot *buf_find(GLuint name, int create) {
	unsigned h = buf_hash(name);
	buf_slot *tomb = NULL;
	for (unsigned i = 0; i < BUF_HASH_SIZE; i++) {
		buf_slot *s = &buf_table[(h + i) & (BUF_HASH_SIZE - 1)];
		if (s->name == name) return s;
		if (s->name == 0) return create ? (tomb ? tomb : s) : NULL;
		if (s->name == 0xFFFFFFFFu && !tomb) tomb = s;
	}
	return create ? tomb : NULL;
}

static void ib_forget(GLuint id);
static void forget_buffers(GLsizei n, const GLuint *ids) {
	for (GLsizei i = 0; ids && i < n; i++) {
		ib_forget(ids[i]);
		buf_slot *s = buf_find(ids[i], 0);
		if (s) { s->name = 0xFFFFFFFFu; s->cap = 0; } /* tombstone */
		if (ids[i] == r_abuf) r_abuf = 0;
		if (ids[i] == r_ebuf) r_ebuf = 0;
	}
}

static void buf_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data);
static void ib_store(GLenum target, GLuint id, GLintptr off, GLsizeiptr size, const void *data, int realloc_all);
static unsigned long long bd_null = 0, bd_new = 0, bd_grow = 0, bd_noid = 0;

void glBufferData_impl(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	GLuint id = (target == GL_ARRAY_BUFFER) ? r_abuf : r_ebuf;
	buf_slot *slot = id ? buf_find(id, 0) : NULL;
	if (slot && size > 0 && slot->cap >= size) {
		/* Enough storage already: update in place. A NULL "orphan" call needs
		 * nothing at all, the game fills it with glBufferSubData right after. */
		slot->used = size;
		if (data)
			buf_subdata(target, 0, size, data);
		else
			bd_null++;
		if ((buf_reused++ % 20000) == 0)
			L("buffers reutilizados: %llu (huerfanos NULL %llu)", buf_reused, bd_null);
		return;
	}
	if (!id) { if (bd_noid < 5) L("glBufferData sin buffer vinculado: target 0x%X tam %d data %p", target, (int)size, data); bd_noid++; }
	else if (!slot) bd_new++;
	else bd_grow++;
	if (((bd_new + bd_grow + bd_noid) % 5000) == 1)
		L("glBufferData realoca: nuevos %llu, crecen %llu, sin id %llu, reutilizados %llu",
		  bd_new, bd_grow, bd_noid, buf_reused);
	buf_bytes += size; buf_calls++;
	glBufferData(target, size, data, usage);
	if (id) {
		buf_slot *s = slot ? slot : buf_find(id, 1);
		if (s) { s->name = id; s->cap = size; s->used = size; }
		ib_store(target, id, 0, size, data, 1);
	}
	report("glBufferData", size);
}

/* ------------------------------------------------------- ETC1 -> DXT1 -- */
/* The Vita GPU has no ETC1, so vitaGL expands it to uncompressed RGBA (8x the
 * memory). We transcode each 4x4 block to DXT1, which the GPU supports and which
 * has exactly the same size (8 bytes per block). */
extern void stb_compress_dxt_block(unsigned char *dest, const unsigned char *src_rgba, int alpha, int mode);

static const int etc1_mod[8][4] = {
	{ 2, 8, -2, -8 }, { 5, 17, -5, -17 }, { 9, 29, -9, -29 }, { 13, 42, -13, -42 },
	{ 18, 60, -18, -60 }, { 24, 80, -24, -80 }, { 33, 106, -33, -106 }, { 47, 183, -47, -183 },
};

static inline uint8_t clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* Decodes one 8-byte ETC1 block into 16 RGBA pixels (row-major 4x4). */
static void etc1_decode_block(const uint8_t *b, uint8_t out[64]) {
	uint32_t hi = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
	uint32_t lo = (b[4] << 24) | (b[5] << 16) | (b[6] << 8) | b[7];
	int diff = (hi >> 1) & 1, flip = hi & 1;
	int r[2], g[2], bl[2];
	if (diff) {
		int r1 = (hi >> 27) & 31, g1 = (hi >> 19) & 31, b1 = (hi >> 11) & 31;
		int dr = (hi >> 24) & 7, dg = (hi >> 16) & 7, db = (hi >> 8) & 7;
		if (dr & 4) dr -= 8;
		if (dg & 4) dg -= 8;
		if (db & 4) db -= 8;
		int r2 = r1 + dr, g2 = g1 + dg, b2 = b1 + db;
		r[0] = (r1 << 3) | (r1 >> 2); g[0] = (g1 << 3) | (g1 >> 2); bl[0] = (b1 << 3) | (b1 >> 2);
		r[1] = ((r2 & 31) << 3) | ((r2 & 31) >> 2); g[1] = ((g2 & 31) << 3) | ((g2 & 31) >> 2); bl[1] = ((b2 & 31) << 3) | ((b2 & 31) >> 2);
	} else {
		r[0] = ((hi >> 28) & 15) * 17; r[1] = ((hi >> 24) & 15) * 17;
		g[0] = ((hi >> 20) & 15) * 17; g[1] = ((hi >> 16) & 15) * 17;
		bl[0] = ((hi >> 12) & 15) * 17; bl[1] = ((hi >> 8) & 15) * 17;
	}
	int table[2] = { (hi >> 5) & 7, (hi >> 2) & 7 };
	for (int x = 0; x < 4; x++) {
		for (int y = 0; y < 4; y++) {
			int sub = flip ? (y >= 2) : (x >= 2);
			int bit = x * 4 + y;
			int idx = ((lo >> bit) & 1) | (((lo >> (bit + 16)) & 1) << 1);
			int m = etc1_mod[table[sub]][idx];
			uint8_t *p = out + (y * 4 + x) * 4;
			p[0] = clamp255(r[sub] + m);
			p[1] = clamp255(g[sub] + m);
			p[2] = clamp255(bl[sub] + m);
			p[3] = 255;
		}
	}
}

static void *etc1_to_dxt1(const uint8_t *src, int w, int h, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4;
	int size = bw * bh * 8;
	uint8_t *dst = malloc(size);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int i = 0; i < bw * bh; i++) {
		etc1_decode_block(src + i * 8, px);
		stb_compress_dxt_block(dst + i * 8, px, 0, 0);
	}
	*out_size = size;
	return dst;
}

static unsigned etc1_converted = 0;

/* ---- ATC (Qualcomm) -> DXT -------------------------------------------- */
/* vitaGL advertises GL_AMD_compressed_ATC_texture but decodes it wrong
 * (crash/ability particles came out as noisy squares or vanished). Decode
 * each 4x4 block to RGBA and re-encode it as DXT1 (RGB) or DXT5 (RGBA). */
#define ATC_RGB 0x8C92
#define ATC_RGBA_EXPLICIT 0x8C93
#define ATC_RGBA_INTERP 0x87EE
static void atc_color(const uint8_t *b, uint8_t out[64]) {
	unsigned c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
	uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
	int p[4][3];
	int r0 = (c0 >> 10) & 31, g0 = (c0 >> 5) & 31, b0 = c0 & 31;
	int r1 = (c1 >> 11) & 31, g1 = (c1 >> 5) & 63, b1 = c1 & 31;
	int C0[3] = { (r0 << 3) | (r0 >> 2), (g0 << 3) | (g0 >> 2), (b0 << 3) | (b0 >> 2) };
	int C1[3] = { (r1 << 3) | (r1 >> 2), (g1 << 2) | (g1 >> 4), (b1 << 3) | (b1 >> 2) };
	for (int k = 0; k < 3; k++) {
		if (!(c0 & 0x8000)) {
			p[0][k] = C0[k]; p[3][k] = C1[k];
			p[1][k] = (5 * C0[k] + 3 * C1[k]) / 8; p[2][k] = (3 * C0[k] + 5 * C1[k]) / 8;
		} else {
			p[0][k] = 0; p[2][k] = C0[k]; p[3][k] = C1[k];
			int v = C0[k] - C1[k] / 4; p[1][k] = v < 0 ? 0 : v;
		}
	}
	for (int i = 0; i < 16; i++) {
		int s = (idx >> (2 * i)) & 3;
		out[i * 4 + 0] = p[s][0]; out[i * 4 + 1] = p[s][1]; out[i * 4 + 2] = p[s][2]; out[i * 4 + 3] = 255;
	}
}
static void atc_alpha_interp(const uint8_t *b, uint8_t out[64]) {
	int a0 = b[0], a1 = b[1], a[8];
	a[0] = a0; a[1] = a1;
	if (a0 > a1) for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a0 + i * a1) / 7;
	else { for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a0 + i * a1) / 5; a[6] = 0; a[7] = 255; }
	uint64_t bits = 0;
	for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
	for (int i = 0; i < 16; i++) out[i * 4 + 3] = a[(bits >> (3 * i)) & 7];
}
static void atc_alpha_explicit(const uint8_t *b, uint8_t out[64]) {
	for (int i = 0; i < 16; i++) { int v = (b[i / 2] >> ((i & 1) * 4)) & 15; out[i * 4 + 3] = v * 17; }
}
static void *atc_to_dxt(const uint8_t *src, GLenum fmt, int w, int h, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4, in_bs = fmt == ATC_RGB ? 8 : 16, out_bs = fmt == ATC_RGB ? 8 : 16;
	uint8_t *dst = malloc((size_t)bw * bh * out_bs);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int i = 0; i < bw * bh; i++) {
		const uint8_t *b = src + (size_t)i * in_bs;
		if (fmt == ATC_RGB) atc_color(b, px);
		else {
			atc_color(b + 8, px);
			if (fmt == ATC_RGBA_INTERP) atc_alpha_interp(b, px); else atc_alpha_explicit(b, px);
		}
		stb_compress_dxt_block(dst + (size_t)i * out_bs, px, fmt != ATC_RGB, 0);
	}
	*out_size = bw * bh * out_bs;
	return dst;
}
static unsigned atc_converted = 0;

void glCompressedTexImage2D_impl(GLenum target, GLint level, GLenum ifmt, GLsizei w, GLsizei h,
                                 GLint border, GLsizei size, const void *data) {
	if (target == GL_TEXTURE_2D && level == 0) {
		/* a reused texture name must not keep the flags of its previous owner */
		GLint id = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
		if (id > 0 && id < MAX_TEX_ID) { dxt_mode[id] = 0; shifted[id] = 0; }
	}
	ctex_bytes += size; ctex_calls++;
	if ((ifmt == ATC_RGB || ifmt == ATC_RGBA_EXPLICIT || ifmt == ATC_RGBA_INTERP) && data) {
		int osize = ((w + 3) / 4) * ((h + 3) / 4) * (ifmt == ATC_RGB ? 8 : 16);
		void *dxt = NULL;
		uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
		if (osize >= TEXCACHE_MIN) {
			uint32_t hdr[3] = { (uint32_t)w, (uint32_t)h, (uint32_t)ifmt };
			key = fast_hash(data, size, fast_hash(hdr, sizeof(hdr), 0x41544331));
			dxt = texcache_get(key, osize);
		}
		if (dxt) texcache_stats(1, t0);
		else {
			dxt = atc_to_dxt(data, ifmt, w, h, &osize);
			if (dxt && key) { texcache_put(key, dxt, osize); texcache_stats(0, t0); }
		}
		if (dxt) {
			glCompressedTexImage2D(target, level, ifmt == ATC_RGB ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
			                       w, h, border, osize, dxt);
			free(dxt);
			if (atc_converted++ < 5) L("textura ATC 0x%X %dx%d nivel %d convertida a DXT", ifmt, (int)w, (int)h, (int)level);
			return;
		}
	}
	if (ifmt == GL_ETC1_RGB8_OES && data) {
		int nsize = ((w + 3) / 4) * ((h + 3) / 4) * 8;
		void *dxt = NULL;
		uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
		if (nsize >= TEXCACHE_MIN) {
			uint32_t hdr[3] = { (uint32_t)w, (uint32_t)h, 0x45544331 };
			key = fast_hash(data, nsize, fast_hash(hdr, sizeof(hdr), 0x41424731));
			dxt = texcache_get(key, nsize);
		}
		if (dxt) texcache_stats(1, t0);
		else {
			dxt = etc1_to_dxt1(data, w, h, &nsize);
			if (dxt && key) { texcache_put(key, dxt, nsize); texcache_stats(0, t0); }
		}
		if (dxt) {
			glCompressedTexImage2D(target, level, GL_COMPRESSED_RGB_S3TC_DXT1_EXT, w, h, border, nsize, dxt);
			free(dxt);
			if (etc1_converted++ < 5) L("textura ETC1 %dx%d nivel %d convertida a DXT1", (int)w, (int)h, (int)level);
			report("glCompressedTexImage2D(ETC1->DXT1)", size);
			return;
		}
	}
	if (ctex_calls <= 5) L("textura comprimida formato 0x%X %dx%d nivel %d", ifmt, (int)w, (int)h, (int)level);
	glCompressedTexImage2D(target, level, ifmt, w, h, border, size, data);
	report("glCompressedTexImage2D", size);
}

void glRenderbufferStorage_impl(GLenum target, GLenum ifmt, GLsizei w, GLsizei h) {
	rb_bytes += (unsigned long long)w * h * 4;
	L("renderbuffer 0x%X %dx%d", ifmt, (int)w, (int)h);
	glRenderbufferStorage(target, ifmt, w, h);
	report("glRenderbufferStorage", w * h * 4);
}

/* ===================================================================== */
/* Worker-thread GL: Exient uploads textures/buffers from a loader thread.
 * On Android that thread owns a shared EGL context; vitaGL has one global,
 * non-thread-safe context. So GL resource calls made from any thread other
 * than the render thread are queued (with copies of their data) and replayed
 * in order by the render thread right before each frame. Texture/buffer
 * bindings are emulated per worker thread so they never disturb the renderer.
 * ===================================================================== */
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>

typedef enum {
	C_TEXIMAGE, C_CTEXIMAGE, C_TEXSUB, C_TEXPARAMI, C_TEXPARAMF, C_GENMIP, C_PIXELSTORE,
	C_BUFDATA, C_BUFSUB, C_DELTEX, C_DELBUF
} cmd_type;

typedef struct gl_cmd {
	struct gl_cmd *next;
	cmd_type type;
	GLuint obj;                 /* texture or buffer bound by the worker */
	GLenum target, e1, e2, e3;
	GLint i1, i2, i3, i4, i5, i6;
	GLfloat f;
	void *data;                 /* owned copy */
	GLsizeiptr size;
} gl_cmd;

static SceUID render_thid = -1;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static gl_cmd *q_head = NULL, *q_tail = NULL;
static __thread GLuint w_tex2d = 0, w_abuf = 0, w_ebuf = 0;
static unsigned queued_total = 0;

static int on_render_thread(void) { return render_thid < 0 || sceKernelGetThreadId() == render_thid; }

void gl_threads_init(void) { render_thid = sceKernelGetThreadId(); }

static void note_worker(const char *fn) {
	static const char *seen[32]; static int n = 0;
	for (int i = 0; i < n; i++) if (seen[i] == fn) return;
	if (n < 32) { seen[n++] = fn; L("GL desde hilo secundario: %s (se ejecuta en el hilo de render)", fn); }
}

static void enqueue(gl_cmd *c) {
	c->next = NULL;
	pthread_mutex_lock(&q_lock);
	if (q_tail) q_tail->next = c; else q_head = c;
	q_tail = c;
	queued_total++;
	pthread_mutex_unlock(&q_lock);
}

static gl_cmd *new_cmd(cmd_type t) { gl_cmd *c = calloc(1, sizeof(gl_cmd)); c->type = t; return c; }
static void *dup_data(const void *p, size_t n) {
	if (!p || !n) return NULL;
	void *d = malloc(n);
	if (d) memcpy(d, p, n);
	return d;
}
static size_t image_bytes(GLsizei w, GLsizei h, GLenum fmt, GLenum type) {
	int bpp = bytes_per_pixel(fmt, type);
	if (bpp < 0) bpp = 2;
	if (!bpp) bpp = 4;
	size_t row = ((size_t)w * bpp + 3) & ~3;
	return row * h;
}

/* Runs on the render thread: replay queued worker commands. */
void gl_process_queue(void) {
	pthread_mutex_lock(&q_lock);
	gl_cmd *c = q_head;
	q_head = q_tail = NULL;
	pthread_mutex_unlock(&q_lock);
	if (!c) return;
	GLint saved_tex = 0, saved_ab = 0, saved_eb = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex);
	saved_ab = r_abuf;
	saved_eb = r_ebuf;
	while (c) {
		gl_cmd *n = c->next;
		switch (c->type) {
		case C_TEXIMAGE:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glTexImage2D_impl(c->target, c->i1, c->i2, c->i3, c->i4, c->i5, c->e1, c->e2, c->data);
			break;
		case C_CTEXIMAGE:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glCompressedTexImage2D_impl(c->target, c->i1, c->e1, c->i3, c->i4, c->i5, c->size, c->data);
			break;
		case C_TEXSUB:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			tex_sub_image(c->target, c->i1, c->i2, c->i3, c->i4, c->i5, c->e1, c->e2, c->data);
			break;
		case C_TEXPARAMI:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glTexParameteri(c->target, c->e1, c->i1);
			break;
		case C_TEXPARAMF:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glTexParameterf(c->target, c->e1, c->f);
			break;
		case C_GENMIP:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			generate_mipmap(c->target);
			break;
		case C_PIXELSTORE:
			glPixelStorei(c->e1, c->i1);
			break;
		case C_BUFDATA:
			bind_buffer_tracked(c->target, c->obj);
			glBufferData_impl(c->target, c->size, c->data, c->e1);
			break;
		case C_BUFSUB:
			bind_buffer_tracked(c->target, c->obj);
			buf_subdata(c->target, c->i1, c->size, c->data);
			break;
		case C_DELTEX:
			glDeleteTextures(c->i1, c->data);
			break;
		case C_DELBUF:
			forget_buffers(c->i1, c->data);
			glDeleteBuffers(c->i1, c->data);
			break;
		}
		free(c->data);
		free(c);
		c = n;
	}
	glBindTexture(GL_TEXTURE_2D, saved_tex);
	bind_buffer_tracked(GL_ARRAY_BUFFER, saved_ab);
	bind_buffer_tracked(GL_ELEMENT_ARRAY_BUFFER, saved_eb);
}

/* ---- wrappers given to the game (render thread passes straight through) -- */

void glBindTexture_w(GLenum target, GLuint tex) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { glBindTexture(target, tex); return; }
	note_worker("glBindTexture");
	w_tex2d = tex;
}
void glTexImage2D_w(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *data) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexImage2D_impl(target, level, ifmt, w, h, border, fmt, type, data); return; }
	note_worker("glTexImage2D");
	gl_cmd *c = new_cmd(C_TEXIMAGE);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->i2 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
	c->e1 = fmt; c->e2 = type; c->data = dup_data(data, image_bytes(w, h, fmt, type));
	enqueue(c);
}
void glCompressedTexImage2D_w(GLenum target, GLint level, GLenum ifmt, GLsizei w, GLsizei h, GLint border, GLsizei size, const void *data) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { glCompressedTexImage2D_impl(target, level, ifmt, w, h, border, size, data); return; }
	note_worker("glCompressedTexImage2D");
	gl_cmd *c = new_cmd(C_CTEXIMAGE);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->e1 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
	c->size = size; c->data = dup_data(data, size);
	enqueue(c);
}
void glTexSubImage2D_w(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *data) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { tex_sub_image(target, level, x, y, w, h, fmt, type, data); return; }
	note_worker("glTexSubImage2D");
	gl_cmd *c = new_cmd(C_TEXSUB);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->i2 = x; c->i3 = y; c->i4 = w; c->i5 = h;
	c->e1 = fmt; c->e2 = type; c->data = dup_data(data, image_bytes(w, h, fmt, type));
	enqueue(c);
}
void glTexParameteri_w(GLenum target, GLenum pname, GLint param) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexParameteri(target, pname, param); return; }
	note_worker("glTexParameteri");
	gl_cmd *c = new_cmd(C_TEXPARAMI); c->obj = w_tex2d; c->target = target; c->e1 = pname; c->i1 = param; enqueue(c);
}
void glTexParameterf_w(GLenum target, GLenum pname, GLfloat param) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexParameterf(target, pname, param); return; }
	note_worker("glTexParameterf");
	gl_cmd *c = new_cmd(C_TEXPARAMF); c->obj = w_tex2d; c->target = target; c->e1 = pname; c->f = param; enqueue(c);
}
void glGenerateMipmap_w(GLenum target) {
	if (on_render_thread() || target != GL_TEXTURE_2D) { generate_mipmap(target); return; }
	note_worker("glGenerateMipmap");
	gl_cmd *c = new_cmd(C_GENMIP); c->obj = w_tex2d; c->target = target; enqueue(c);
}
void glPixelStorei_w(GLenum pname, GLint param) {
	if (on_render_thread()) { glPixelStorei(pname, param); return; }
	note_worker("glPixelStorei");
	gl_cmd *c = new_cmd(C_PIXELSTORE); c->e1 = pname; c->i1 = param; enqueue(c);
}
static void bind_buffer_tracked(GLenum target, GLuint buf) {
	static int bind_log = 0;
	if (bind_log < 15) { bind_log++; L("glBindBuffer(0x%X, %u)", target, buf); }
	if (target == GL_ARRAY_BUFFER) r_abuf = buf; else if (target == GL_ELEMENT_ARRAY_BUFFER) r_ebuf = buf;
	glBindBuffer(target, buf);
}

void glBindBuffer_w(GLenum target, GLuint buf) {
	if (on_render_thread()) { bind_buffer_tracked(target, buf); return; }
	note_worker("glBindBuffer");
	if (target == GL_ARRAY_BUFFER) w_abuf = buf; else w_ebuf = buf;
}
void glBufferData_w(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	if (on_render_thread()) { glBufferData_impl(target, size, data, usage); return; }
	note_worker("glBufferData");
	gl_cmd *c = new_cmd(C_BUFDATA);
	c->obj = (target == GL_ARRAY_BUFFER) ? w_abuf : w_ebuf; c->target = target; c->size = size; c->e1 = usage;
	c->data = dup_data(data, size);
	enqueue(c);
}
void glBufferSubData_w(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
	if (on_render_thread()) { buf_subdata(target, off, size, data); return; }
	note_worker("glBufferSubData");
	gl_cmd *c = new_cmd(C_BUFSUB);
	c->obj = (target == GL_ARRAY_BUFFER) ? w_abuf : w_ebuf; c->target = target; c->i1 = off; c->size = size;
	c->data = dup_data(data, size);
	enqueue(c);
}
void glDeleteTextures_w(GLsizei n, const GLuint *ids) {
	if (on_render_thread()) { glDeleteTextures(n, ids); return; }
	note_worker("glDeleteTextures");
	gl_cmd *c = new_cmd(C_DELTEX); c->i1 = n; c->data = dup_data(ids, n * sizeof(GLuint)); enqueue(c);
}
void glDeleteBuffers_w(GLsizei n, const GLuint *ids) {
	if (on_render_thread()) { forget_buffers(n, ids); glDeleteBuffers(n, ids); return; }
	note_worker("glDeleteBuffers");
	gl_cmd *c = new_cmd(C_DELBUF); c->i1 = n; c->data = dup_data(ids, n * sizeof(GLuint)); enqueue(c);
}

/* ------------------------------------------------------------------------- */
/* Shader cache (program level). The runtime compiler (SharK) is slow, which  */
/* freezes the game the first time each effect appears. After a successful   */
/* link we save vitaGL's program binary to the memory card, keyed by a hash   */
/* of both shader sources and the attribute bindings. On later runs the       */
/* shaders of a cached program are not compiled at all: glLinkProgram loads   */
/* the binary with glProgramBinary instead.                                   */
/* ------------------------------------------------------------------------- */
#include <stdio.h>
#include <psp2/io/stat.h>

#define SHADER_CACHE_DIR "ux0:data/abgo/shaders"
#define SH_SLOTS 4096
#define PR_SLOTS 2048
#define KH_SLOTS 8192
#define FNV_BASIS 0xCBF29CE484222325ULL

typedef struct { GLuint name; uint64_t hash; uint8_t pending, compiled; } sh_slot;
typedef struct { GLuint name; GLuint vs, fs; uint64_t attr; } pr_slot;
static sh_slot sh_table[SH_SLOTS];
static pr_slot pr_table[PR_SLOTS];
static uint64_t kh_table[KH_SLOTS];
static int kh_ready = 0;
static unsigned c_hits = 0, c_saved = 0, c_deferred = 0, c_compiled = 0;

static uint64_t fnv1a(uint64_t h, const void *p, size_t n) {
	const uint8_t *b = p;
	while (n--) { h ^= *b++; h *= 0x100000001B3ULL; }
	return h;
}

static sh_slot *sh_find(GLuint name, int create) {
	if (!name) return NULL;
	unsigned i = (name * 2654435761u) & (SH_SLOTS - 1);
	for (unsigned n = 0; n < SH_SLOTS; n++, i = (i + 1) & (SH_SLOTS - 1)) {
		if (sh_table[i].name == name) return &sh_table[i];
		if (sh_table[i].name == 0) {
			if (!create) return NULL;
			memset(&sh_table[i], 0, sizeof(sh_slot));
			sh_table[i].name = name;
			return &sh_table[i];
		}
	}
	return NULL;
}

static pr_slot *pr_find(GLuint name, int create) {
	if (!name) return NULL;
	unsigned i = (name * 2654435761u) & (PR_SLOTS - 1);
	for (unsigned n = 0; n < PR_SLOTS; n++, i = (i + 1) & (PR_SLOTS - 1)) {
		if (pr_table[i].name == name) return &pr_table[i];
		if (pr_table[i].name == 0) {
			if (!create) return NULL;
			memset(&pr_table[i], 0, sizeof(pr_slot));
			pr_table[i].name = name;
			pr_table[i].attr = FNV_BASIS;
			return &pr_table[i];
		}
	}
	return NULL;
}

/* Set of shader hashes that belong to a cached program (index.bin). */
static int kh_has(uint64_t h) {
	unsigned i = (unsigned)(h ^ (h >> 32)) & (KH_SLOTS - 1);
	for (unsigned n = 0; n < KH_SLOTS; n++, i = (i + 1) & (KH_SLOTS - 1)) {
		if (kh_table[i] == h) return 1;
		if (kh_table[i] == 0) return 0;
	}
	return 0;
}
static int kh_insert(uint64_t h) {
	unsigned i = (unsigned)(h ^ (h >> 32)) & (KH_SLOTS - 1);
	for (unsigned n = 0; n < KH_SLOTS; n++, i = (i + 1) & (KH_SLOTS - 1)) {
		if (kh_table[i] == h) return 0;
		if (kh_table[i] == 0) { kh_table[i] = h; return 1; }
	}
	return 0;
}
static void kh_init(void) {
	if (kh_ready) return;
	kh_ready = 1;
	sceIoMkdir(SHADER_CACHE_DIR, 0777);
	FILE *f = fopen(SHADER_CACHE_DIR "/index.bin", "rb");
	if (!f) return;
	uint64_t h; unsigned n = 0;
	while (fread(&h, 8, 1, f) == 1) if (h && kh_insert(h)) n++;
	fclose(f);
	loader_log("shaders: indice de cache con %u shaders", n);
}
static void kh_add(uint64_t h) {
	if (!h || !kh_insert(h)) return;
	FILE *f = fopen(SHADER_CACHE_DIR "/index.bin", "ab");
	if (f) { fwrite(&h, 8, 1, f); fclose(f); }
}

/* vitaGL keeps its shader table static. We read its address from the       */
/* MOVW/MOVT pair at the start of vglGetShaderBinary, so we can check that a  */
/* shader really has a compiled GXP before asking vitaGL to serialize it      */
/* (serializing one without a GXP crashes inside memcpy).                     */
static void **vgl_shaders = NULL;
static int vgl_shaders_tried = 0;
static uint32_t thumb_imm16(const uint16_t *p) {
	uint16_t a = p[0], b = p[1];
	return ((a & 0xF) << 12) | (((a >> 10) & 1) << 11) | (((b >> 12) & 7) << 8) | (b & 0xFF);
}
static void find_vgl_shaders(void) {
	vgl_shaders_tried = 1;
	const uint16_t *p = (const uint16_t *)((uintptr_t)&vglGetShaderBinary & ~1u);
	uint32_t lo = 0, hi = 0; int rd = -1, got_lo = 0, got_hi = 0;
	for (int i = 0; i < 24; i++) {
		uint16_t a = p[i];
		if ((a & 0xFBF0) == 0xF240 && !got_lo) { lo = thumb_imm16(&p[i]); rd = (p[i + 1] >> 8) & 0xF; got_lo = 1; i++; }
		else if ((a & 0xFBF0) == 0xF2C0 && got_lo && ((p[i + 1] >> 8) & 0xF) == rd) { hi = thumb_imm16(&p[i]); got_hi = 1; break; }
	}
	if (got_lo && got_hi) vgl_shaders = (void **)((hi << 16) | lo);
	loader_log("shaders: tabla interna de vitaGL en %p", (void *)vgl_shaders);
}
static int shader_has_gxp(GLuint h) {
	if (!vgl_shaders_tried) find_vgl_shaders();
	if (!vgl_shaders || h == 0 || h > 8192) return 0;
	uint8_t *s = (uint8_t *)vgl_shaders[h - 1];
	return s && *(void **)(s + 796) != NULL;
}

static void compile_now(sh_slot *s, GLuint shader) {
	if (s && s->compiled) return;   /* recompiling frees vitaGL's copy of the source */
	glCompileShader(shader);
	c_compiled++;
	if (s) { s->compiled = 1; s->pending = 0; }
}

static void shader_source_hashed(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
	uint64_t h = FNV_BASIS;
	for (GLsizei i = 0; i < count; i++) {
		if (!string[i]) continue;
		size_t n = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
		h = fnv1a(h, string[i], n);
	}
	sh_slot *s = sh_find(shader, 1);
	if (s) { s->hash = h; s->pending = 0; s->compiled = 0; }
	glShaderSource(shader, count, string, length);
}


void glShaderSource_impl(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
	shader_source_hashed(shader, count, string, length);
}

void glCompileShader_impl(GLuint shader) {
	kh_init();
	sh_slot *s = sh_find(shader, 0);
	if (s && s->hash && kh_has(s->hash)) {
		/* part of a cached program: compile only if the link misses the cache */
		s->pending = 1;
		c_deferred++;
		return;
	}
	compile_now(s, shader);
}

void glGetShaderiv_impl(GLuint shader, GLenum pname, GLint *params) {
	sh_slot *s = sh_find(shader, 0);
	if (s && s->pending) {
		if (pname == GL_COMPILE_STATUS) { *params = GL_TRUE; return; }
		if (pname == GL_INFO_LOG_LENGTH) { *params = 0; return; }
	}
	glGetShaderiv(shader, pname, params);
}

void glAttachShader_impl(GLuint prog, GLuint shader) {
	pr_slot *p = pr_find(prog, 1);
	if (p) {
		GLint type = 0;
		glGetShaderiv(shader, GL_SHADER_TYPE, &type);
		if (type == GL_VERTEX_SHADER) p->vs = shader; else p->fs = shader;
	}
	glAttachShader(prog, shader);
}

void glBindAttribLocation_impl(GLuint prog, GLuint index, const GLchar *name) {
	pr_slot *p = pr_find(prog, 1);
	if (p && name) {
		p->attr = fnv1a(p->attr, &index, sizeof(index));
		p->attr = fnv1a(p->attr, name, strlen(name) + 1);
	}
	glBindAttribLocation(prog, index, name);
}

void glDeleteProgram_impl(GLuint prog) {
	pr_slot *p = pr_find(prog, 0);
	if (p) { p->vs = p->fs = 0; p->attr = FNV_BASIS; }   /* keep slot: names get reused */
	glDeleteProgram(prog);
}

void glLinkProgram_impl(GLuint prog) {
	kh_init();
	pr_slot *p = pr_find(prog, 0);
	sh_slot *vs = p ? sh_find(p->vs, 0) : NULL;
	sh_slot *fs = p ? sh_find(p->fs, 0) : NULL;
	uint64_t key = 0;
	char path[128];
	if (vs && fs && vs->hash && fs->hash) {
		key = fnv1a(FNV_BASIS, &vs->hash, 8);
		key = fnv1a(key, &fs->hash, 8);
		key = fnv1a(key, &p->attr, 8);
		snprintf(path, sizeof(path), SHADER_CACHE_DIR "/%016llX.bin", (unsigned long long)key);
		FILE *f = fopen(path, "rb");
		if (f) {
			fseek(f, 0, SEEK_END);
			long len = ftell(f);
			fseek(f, 0, SEEK_SET);
			uint8_t *buf = len > 8 ? malloc(len) : NULL;
			int ok_read = buf && fread(buf, 1, len, f) == (size_t)len;
			fclose(f);
			if (ok_read) {
				glProgramBinary(prog, 0, buf, (GLsizei)len);
				free(buf);
				GLint ok = 0;
				glGetProgramiv(prog, GL_LINK_STATUS, &ok);
				if (ok) {
					c_hits++;
					if (c_hits <= 3 || c_hits % 25 == 0)
						loader_log("shaders: %u programas desde cache (%u guardados, %u compilados, %u diferidos)",
							c_hits, c_saved, c_compiled, c_deferred);
					return;
				}
				loader_log("shaders: binario %s rechazado, enlazando normal", path);
			} else {
				free(buf);
			}
		}
	}
	/* cache miss: compile whatever was deferred, then link normally */
	if (vs && vs->pending) compile_now(vs, p->vs);
	if (fs && fs->pending) compile_now(fs, p->fs);
	glLinkProgram(prog);
	if (!key) return;
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok || !shader_has_gxp(p->vs) || !shader_has_gxp(p->fs)) return;
	GLint blen = 0;
	glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &blen);
	if (blen <= 0 || blen > 4 * 1024 * 1024) return;
	uint8_t *buf = malloc(blen + 65536);   /* vitaGL ignores bufSize: leave room */
	if (!buf) return;
	GLsizei out = 0; GLenum fmt = 0;
	glGetProgramBinary(prog, blen + 65536, &out, &fmt, buf);
	if (out <= 0 || out > blen + 65536) out = blen;
	FILE *f = fopen(path, "wb");
	if (f) {
		int good = fwrite(buf, 1, out, f) == (size_t)out;
		fclose(f);
		if (good) {
			kh_add(vs->hash);
			kh_add(fs->hash);
			c_saved++;
			if (c_saved <= 3 || c_saved % 25 == 0)
				loader_log("shaders: %u programas guardados en cache (%u KB el ultimo)", c_saved, (unsigned)(out / 1024));
		}
	}
	free(buf);
}

typedef struct { GLuint vbo; uintptr_t off; int stride, bytes; uint8_t on; GLint size; GLenum type; GLboolean norm; GLsizei rawstride; } attr_state;
static attr_state attrs[8];
static int type_bytes(GLenum t) { return (t == GL_FLOAT || t == GL_FIXED) ? 4 : (t == GL_SHORT || t == GL_UNSIGNED_SHORT || t == GL_HALF_FLOAT_OES) ? 2 : 1; }
void glEnableVertexAttribArray_impl(GLuint i) { if (i < 8) attrs[i].on = 1; glEnableVertexAttribArray(i); }
void glDisableVertexAttribArray_impl(GLuint i) { if (i < 8) attrs[i].on = 0; glDisableVertexAttribArray(i); }
void glVertexAttribPointer_impl(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
	if (idx < 8) {
		int eb = size * type_bytes(type);
		attrs[idx].vbo = r_abuf; attrs[idx].off = (uintptr_t)ptr;
		attrs[idx].stride = stride ? stride : eb; attrs[idx].bytes = eb;
		attrs[idx].size = size; attrs[idx].type = type; attrs[idx].norm = norm; attrs[idx].rawstride = stride;
	}
	glVertexAttribPointer(idx, size, type, norm, stride, ptr);
}
typedef struct { GLuint name; uint8_t *p; GLsizeiptr size; uint32_t ver; } ib_slot;
static ib_slot *ib_find(GLuint name, int create);
static int rebase_attrs(void);
static void restore_attrs(void);
static int draw_rebased(GLenum mode, GLsizei count, GLenum type, const void *src, GLint first, int bv, uintptr_t src_off);
static unsigned big_off_failed = 0;
void glDrawElements_impl(GLenum mode, GLsizei count, GLenum type, const void *ind) {
	int bv = rebase_attrs();
	if (bv > 0) {
		/* the vertex offset no longer fits vitaGL's 16-bit attribute offset:
		 * move it into the indices (idx + bv) and draw from a CPU copy */
		const uint8_t *src = NULL;
		if (r_ebuf) { ib_slot *b = ib_find(r_ebuf, 0); if (b && b->p && (uintptr_t)ind + (uintptr_t)count * (type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 1) <= (uintptr_t)b->size) src = b->p + (uintptr_t)ind; }
		else src = ind;
		if (src && draw_rebased(mode, count, type, src, 0, bv, (uintptr_t)ind)) { restore_attrs(); return; }
		restore_attrs();
		big_off_failed++;
	}
	glDrawElements(mode, count, type, ind);
}
void glDrawArrays_impl(GLenum mode, GLint first, GLsizei count) {
	int bv = rebase_attrs();
	if (bv > 0) {
		if (draw_rebased(mode, count, 0, NULL, first, bv, 0)) { restore_attrs(); return; }
		restore_attrs();
		big_off_failed++;
	}
	glDrawArrays(mode, first, count);
}

/* ---- CPU copies of index buffers (needed by the 64 KB offset fix) ------ */
#define IB_SLOTS 16384
static ib_slot ib_table[IB_SLOTS];
static long long ib_bytes = 0;
static ib_slot *ib_find(GLuint name, int create) {
	unsigned h = buf_hash(name) & (IB_SLOTS - 1);
	for (unsigned n = 0; n < IB_SLOTS; n++, h = (h + 1) & (IB_SLOTS - 1)) {
		if (ib_table[h].name == name) return &ib_table[h];
		if (!ib_table[h].name) { if (!create) return NULL; ib_table[h].name = name; return &ib_table[h]; }
	}
	return NULL;
}
static void ib_store(GLenum target, GLuint id, GLintptr off, GLsizeiptr size, const void *data, int realloc_all) {
	if (target != GL_ELEMENT_ARRAY_BUFFER || !id) return;
	ib_slot *b = ib_find(id, 1);
	if (!b) return;
	if (realloc_all && b->size < size) {
		ib_bytes -= b->size;
		free(b->p); b->p = malloc(size); b->size = b->p ? size : 0;
		ib_bytes += b->size;
	}
	if (b->p && data && off >= 0 && off + size <= b->size) memcpy(b->p + off, data, size);
	b->ver++;
}
static void buf_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
	ib_store(target, target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf, off, size, data, 0);
	glBufferSubData(target, off, size, data);
}
/* ---- 64 KB vertex offset workaround ------------------------------------ */
/* SceGxmVertexAttribute.offset is 16 bits; vitaGL stores the GL attribute
 * offset there unchecked, so meshes that start more than 64 KB into a shared
 * vertex buffer are fetched from the wrong place (exploding spikes). Same bug
 * VitaKotor fixes with a vitaGL patch; here it is handled before the draw. */
static unsigned big_off_draws = 0, big_off_mixed = 0;
static GLuint rb_vbo = 0;
static int rebase_attrs(void) {
	uintptr_t maxoff = 0, minoff = (uintptr_t)-1;
	int stride = -1, mixed = 0;
	GLuint vbo = 0;
	for (int i = 0; i < 8; i++) {
		if (!attrs[i].on || !attrs[i].vbo) continue;
		if (stride < 0) { stride = attrs[i].stride; vbo = attrs[i].vbo; }
		else if (attrs[i].stride != stride || attrs[i].vbo != vbo) mixed = 1;
		if (attrs[i].off > maxoff) maxoff = attrs[i].off;
		if (attrs[i].off < minoff) minoff = attrs[i].off;
	}
	if (stride <= 0 || maxoff <= 0xFFFF) return 0;
	int bv = (int)(minoff / stride);
	if (mixed || bv <= 0 || maxoff - (uintptr_t)bv * stride > 0xFFFF) {
		if (big_off_mixed++ < 10) L("offset >64KB sin arreglo posible: max %u min %u stride %d mixto %d", (unsigned)maxoff, (unsigned)minoff, stride, mixed);
		return 0;
	}
	rb_vbo = vbo;
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	for (int i = 0; i < 8; i++)
		if (attrs[i].on && attrs[i].vbo)
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride,
			                      (const void *)(attrs[i].off - (uintptr_t)bv * stride));
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
	if (big_off_draws++ % 5000 == 0) L("offsets >64KB corregidos: %u dibujados (ultimo base %d vertices, offset %u)", big_off_draws, bv, (unsigned)maxoff);
	return bv;
}
static void restore_attrs(void) {
	glBindBuffer(GL_ARRAY_BUFFER, rb_vbo);
	for (int i = 0; i < 8; i++)
		if (attrs[i].on && attrs[i].vbo)
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride, (const void *)attrs[i].off);
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
}
/* Rebased index lists live in their own GL element buffers (vitaGL keeps
 * them alive while the GPU uses them) and are cached per mesh, so static
 * meshes are converted once instead of every frame. A shared CPU scratch
 * buffer was overwritten while the GPU still read it -> GPU crash. */
#define RB_SLOTS 2048
typedef struct { GLuint ebo, src; uint32_t ver; uintptr_t off; GLsizei count; GLenum type; int bv; GLint first; GLuint buf; GLenum otype; } rb_slot;
static rb_slot rb_table[RB_SLOTS];
static void *rb_tmp = NULL;
static size_t rb_tmp_cap = 0;
static unsigned rb_built = 0;
static int draw_rebased(GLenum mode, GLsizei count, GLenum type, const void *src, GLint first, int bv, uintptr_t src_off) {
	if (count <= 0) return 1;
	GLuint ebo = src ? r_ebuf : 0;
	uint32_t ver = 0;
	if (ebo) { ib_slot *ib = ib_find(ebo, 0); ver = ib ? ib->ver : 0; }
	uint32_t h = (ebo * 2654435761u) ^ ((uint32_t)src_off * 40503u) ^ ((uint32_t)count * 97u) ^ ((uint32_t)bv * 7919u) ^ (uint32_t)first ^ (uint32_t)type;
	rb_slot *e = &rb_table[(h ^ (h >> 13)) & (RB_SLOTS - 1)];
	int hit = e->buf && e->src == ebo && e->ver == ver && e->off == src_off && e->count == count && e->type == type && e->bv == bv && e->first == first;
	if (!hit) {
		uint32_t maxv = 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t v = !src ? (uint32_t)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)src)[i] :
			             type == GL_UNSIGNED_INT ? ((const uint32_t *)src)[i] : ((const uint8_t *)src)[i];
			if (v > maxv) maxv = v;
		}
		int wide = maxv + (uint32_t)bv > 0xFFFF;
		size_t need = (size_t)count * (wide ? 4 : 2);
		if (need > rb_tmp_cap) { free(rb_tmp); rb_tmp = malloc(need); rb_tmp_cap = rb_tmp ? need : 0; }
		if (!rb_tmp) return 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t v = !src ? (uint32_t)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)src)[i] :
			             type == GL_UNSIGNED_INT ? ((const uint32_t *)src)[i] : ((const uint8_t *)src)[i];
			v += (uint32_t)bv;
			if (wide) ((uint32_t *)rb_tmp)[i] = v; else ((uint16_t *)rb_tmp)[i] = (uint16_t)v;
		}
		if (!e->buf) glGenBuffers(1, &e->buf);
		if (!e->buf) return 0;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, need, rb_tmp, GL_STATIC_DRAW);
		e->src = ebo; e->ver = ver; e->off = src_off; e->count = count; e->type = type; e->bv = bv; e->first = first;
		e->otype = wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
		if (rb_built++ % 500 == 0) L("indices rebasados en cache: %u construidos", rb_built);
	} else {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
	}
	glDrawElements(mode, count, e->otype, (const void *)0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
	return 1;
}


/* the game deleted this buffer: drop our CPU copy of its indices (these
 * copies were never freed and leaked ~8 MB per race until the HUD failed) */
static void ib_forget(GLuint id) {
	ib_slot *b = ib_find(id, 0);
	if (!b) return;
	ib_bytes -= b->size;
	free(b->p); b->p = NULL; b->size = 0; b->ver++;
}
long long glwrap_ib_bytes(void) { return ib_bytes; }

/* Re-applies the game's buffer bindings and vertex attributes after the
 * loader drew something of its own (menu cursor overlay). */
void glwrap_restore_state(void) {
	for (int i = 0; i < 8; i++) {
		if (attrs[i].vbo) {
			glBindBuffer(GL_ARRAY_BUFFER, attrs[i].vbo);
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride, (const void *)attrs[i].off);
		}
		if (attrs[i].on) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i);
	}
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
}
