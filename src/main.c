#include <psp2/kernel/clib.h>
#include <kubridge.h>
/*
 * abgo-vita: Angry Birds Go! (Android 2.9.1) loader for PS Vita.
 *
 * Loads the original Android libraries (libgnustl_shared, libSkynestSDK, libABK)
 * with so_util, gives them a fake Java world through FalsoJNI and drives the
 * Exient engine the same way ExientGLSurfaceView does on Android.
 */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/stat.h>
#include <psp2/touch.h>
#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <psp2/apputil.h>
#include <vitaGL.h>
#include <vitashark.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <math.h>

#include "config.h"
#include "util.h"
#include "android.h"
#include "so_util.h"
#include "FalsoJNI.h"

int _newlib_heap_size_user = 248 * 1024 * 1024; /* needs ATTRIBUTE2=12 (extended memory) */
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;

extern so_default_dynlib default_dynlib[];
extern int default_dynlib_count;
void java_init(void);
void gl_threads_init(void);
void gl_process_queue(void);

static so_module gnustl_mod, skynest_mod, abk_mod;
so_module *loaded_modules[3];
int loaded_modules_count = 0;

static void load_lib(so_module *mod, const char *name, uintptr_t addr) {
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", LIB_PATH, name);
	L("Cargando %s en 0x%08X", name, (unsigned)addr);
	int r = so_file_load(mod, path, addr);
	if (r < 0)
		fatal_error("No se pudo cargar %s (0x%08X). Revisa que kubridge este instalado.", name, r);
	so_relocate(mod);
	so_resolve(mod, default_dynlib, default_dynlib_count * sizeof(so_default_dynlib), 0);
	loaded_modules[loaded_modules_count++] = mod;
}

static uintptr_t sym(so_module *mod, const char *name) {
	uintptr_t a = so_symbol(mod, name);
	if (!a) L("Simbolo no encontrado: %s", name);
	return a;
}

/* Native entry points of com.exient.ExientGLSurfaceView */
#define NATIVE(n) "Java_com_exient_ExientGLSurfaceView_" n
static void (*nContextCreated)(JNIEnv *, jclass);
static void (*nWindowSurfaceCreated)(JNIEnv *, jclass);
static void (*nInitialize)(JNIEnv *, jclass, jobject, jobject);
static void (*nSurfaceCreated)(JNIEnv *, jclass);
static void (*nSurfaceChanged)(JNIEnv *, jclass, jint, jint);
static void (*nResume)(JNIEnv *, jclass);
static void (*nWindowFocusChanged)(JNIEnv *, jclass, jboolean);
static jint (*nDrawFrame)(JNIEnv *, jclass);
static void (*nTouch)(JNIEnv *, jclass, jint, jfloat, jfloat, jint, jfloat, jint, jint);
static void (*nBack)(JNIEnv *, jclass, jboolean);   /* Android BACK key */

static void call_jni_onload(so_module *mod, const char *name) {
	int (*onload)(JavaVM *, void *) = (void *)so_symbol(mod, "JNI_OnLoad");
	if (onload) {
		L("JNI_OnLoad(%s)", name);
		int v = onload(&jvm, NULL);
		L("JNI_OnLoad(%s) = 0x%X", name, v);
	}
}

/* ------------------------------------------------------------- touch -- */
#define MAX_TOUCH 8
static int touch_active[MAX_TOUCH];
static float touch_x[MAX_TOUCH], touch_y[MAX_TOUCH];

static void handle_touch(jclass clazz) {
	SceTouchData td;
	if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0)
		return;
	float t = sceKernelGetProcessTimeWide() / 1000000.0f;
	int seen[MAX_TOUCH] = {0};
	for (int i = 0; i < (int)td.reportNum && i < MAX_TOUCH; i++) {
		int id = td.report[i].id % 4;   /* 4..7 are used by the physical buttons */
		float x = td.report[i].x * (float)SCREEN_W / 1920.0f;
		float y = td.report[i].y * (float)SCREEN_H / 1088.0f;
		seen[id] = 1;
		if (!touch_active[id]) {
			L("toque %d en (%d, %d)", id, (int)x, (int)y);
			nTouch(&jni, clazz, 0, x, y, 1, t, 0, id);
			touch_active[id] = 1;
		} else if (x != touch_x[id] || y != touch_y[id]) {
			nTouch(&jni, clazz, 2, x, y, 1, t, 1, id);
		}
		touch_x[id] = x;
		touch_y[id] = y;
	}
	for (int id = 0; id < MAX_TOUCH; id++) {
		if (touch_active[id] && !seen[id]) {
			nTouch(&jni, clazz, 1, touch_x[id], touch_y[id], 0, t, 3, id);
			touch_active[id] = 0;
		}
	}
}

/* ------------------------------------------------- physical buttons -- */
/* The game only knows touch input, so buttons press the on-screen HUD
 * controls with extra "fingers" (pointer ids 4..7). Positions are the race
 * HUD at 960x544. */
#define BTN_SLING 4
#define BTN_LEFT 5
#define BTN_RIGHT 6
#define BTN_ACTION 7
static int vbtn_down[8];
static float vbtn_x[8], vbtn_y[8];
static void vbtn(jclass clazz, int id, int want, float x, float y) {
	float t = sceKernelGetProcessTimeWide() / 1000000.0f;
	if (want && !vbtn_down[id]) {
		nTouch(&jni, clazz, 0, x, y, 1, t, 0, id);
		vbtn_down[id] = 1;
	} else if (want && vbtn_down[id] && (x != vbtn_x[id] || y != vbtn_y[id])) {
		nTouch(&jni, clazz, 2, x, y, 1, t, 1, id);
	} else if (!want && vbtn_down[id]) {
		nTouch(&jni, clazz, 1, vbtn_x[id], vbtn_y[id], 0, t, 3, id);
		vbtn_down[id] = 0;
	}
	vbtn_x[id] = x; vbtn_y[id] = y;
}
/* Two modes, chosen from the game's current screen name (see main loop):
 *  - menu: a cursor moved with the d-pad or either stick, cross taps, circle
 *    is the Android BACK key, L / R swipe pages;
 *  - race: d-pad / left stick / L / R steer, cross / square ability, circle
 *    slingshot, start pause/resume.
 * SELECT flips the mode by hand (until the next screen change) in case the
 * automatic choice is wrong. Touch works in both. */
static float cur_x = 480, cur_y = 272;
static uint64_t cur_until = 0;   /* kept for the old timeout logic: unused now */
static int race_auto = 0, mode_flip = 0;
static int name_has(const char *s, const char *w) {   /* case-insensitive strstr */
	size_t n = strlen(w);
	for (; *s; s++) if (!strncasecmp(s, w, n)) return 1;
	return 0;
}
static int cursor_visible(void) { return !(race_auto ^ mode_flip); }

static void handle_buttons(jclass clazz) {
	SceCtrlData pad;
	if (sceCtrlPeekBufferPositive(0, &pad, 1) < 0) return;
	unsigned b = pad.buttons;
	static unsigned prev_b = 0;
	unsigned pressed = b & ~prev_b;
	prev_b = b;
	uint64_t now = sceKernelGetProcessTimeWide();
	if (pressed & SCE_CTRL_SELECT) {
		mode_flip ^= 1;
		L("controles: modo %s (cambiado con SELECT)", cursor_visible() ? "menu" : "carrera");
	}
	int was_visible = cursor_visible();
	float mx = 0, my = 0;
	if (was_visible) {
		int rx = (int)pad.rx - 128, ry = (int)pad.ry - 128;
		if (rx * rx + ry * ry > 35 * 35) { mx += rx * 0.09f; my += ry * 0.09f; }
		int lx = (int)pad.lx - 128, ly = (int)pad.ly - 128;
		if (lx * lx + ly * ly > 35 * 35) { mx += lx * 0.09f; my += ly * 0.09f; }
		if (b & SCE_CTRL_LEFT) mx -= 8;
		if (b & SCE_CTRL_RIGHT) mx += 8;
		if (b & SCE_CTRL_UP) my -= 8;
		if (b & SCE_CTRL_DOWN) my += 8;
	}
	if (mx != 0 || my != 0) {
		cur_x += mx; cur_y += my;
		if (cur_x < 0) cur_x = 0; if (cur_x > SCREEN_W - 1) cur_x = SCREEN_W - 1;
		if (cur_y < 0) cur_y = 0; if (cur_y > SCREEN_H - 1) cur_y = SCREEN_H - 1;
		cur_until = now + 4000000ULL;
	}
	int cursor = cursor_visible();
	/* menu mode: L / R swipe the page (finger drags across the screen) */
	static int swipe = 0, swipe_dir = 0;
	if (cursor && !swipe && (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER))) {
		swipe_dir = (pressed & SCE_CTRL_RTRIGGER) ? -1 : 1;   /* R = next page: drag to the left */
		swipe = 1;
		cur_until = now + 4000000ULL;
	}
	if (swipe) {
		float sx = 480 - swipe_dir * 220 + swipe_dir * swipe * 44;   /* 10 steps of 44 px */
		vbtn(clazz, BTN_SLING, swipe <= 10, sx, 272);
		if (++swipe > 11) swipe = 0;
		return;
	}
	/* circle: hold to pull the slingshot back, aim with left/right, release to launch */
	static int sling = 0;
	static float sling_x = 480;
	int aim = 0;
	if (b & (SCE_CTRL_LEFT)) aim = -1;
	if (b & (SCE_CTRL_RIGHT)) aim = 1;
	if (pad.lx < 64) aim = -1;
	if (pad.lx > 192) aim = 1;
	static int back_down = 0;
	if (cursor && nBack) {
		int want = (b & SCE_CTRL_CIRCLE) != 0;
		if (want != back_down) { nBack(&jni, clazz, want ? JNI_TRUE : JNI_FALSE); back_down = want; }
		if (want) cur_until = now + 4000000ULL;
	} else if (back_down && nBack) { nBack(&jni, clazz, JNI_FALSE); back_down = 0; }
	if ((b & SCE_CTRL_CIRCLE) && !cursor && !back_down) {
		if (!sling) sling_x = 480;
		if (sling < 30) sling++;
		sling_x += aim * 6;
		if (sling_x < 200) sling_x = 200; if (sling_x > 760) sling_x = 760;
	} else sling = 0;
	vbtn(clazz, BTN_SLING, sling > 0, sling_x, 300 + sling * 7);
	/* steering (not while aiming the slingshot, not in menu/cursor mode) */
	int left = !sling && !cursor && ((b & (SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER)) || pad.lx < 64);
	int right = !sling && !cursor && ((b & (SCE_CTRL_RIGHT | SCE_CTRL_RTRIGGER)) || pad.lx > 192);
	vbtn(clazz, BTN_LEFT, left && !right, 83, 346);
	vbtn(clazz, BTN_RIGHT, right && !left, 877, 346);
	/* one finger for: cursor tap (cross while the cursor shows), pause/resume
	 * (start toggles: pause button, then the pause menu's play button), ability */
	static int pause_frames = 0, paused = 0;
	static float pause_x = 33, pause_y = 38;
	if ((pressed & SCE_CTRL_START) && !vbtn_down[BTN_ACTION] && !pause_frames) {
		pause_frames = 4;
		if (!paused) { pause_x = 33; pause_y = 38; } else { pause_x = 103; pause_y = 130; }
		paused = !paused;
	}
	if (pause_frames) { pause_frames--; vbtn(clazz, BTN_ACTION, pause_frames > 0, pause_x, pause_y); }
	else if (cursor) {
		int tap = (b & SCE_CTRL_CROSS) != 0;
		if (tap) cur_until = sceKernelGetProcessTimeWide() + 4000000ULL;
		vbtn(clazz, BTN_ACTION, tap, cur_x, cur_y);
	} else vbtn(clazz, BTN_ACTION, (b & (SCE_CTRL_CROSS | SCE_CTRL_SQUARE)) != 0, 885, 185);
}

/* draws the cursor (a small ring) over the finished frame, then puts the
 * game's GL state back */
static GLuint cur_prog = 0, cur_tex = 0, cur_vbo = 0;
static GLint cur_loc_pos = -1;
static void draw_cursor(void) {
	if (!cursor_visible()) return;
	if (!cur_prog) {
		static const char *vs_src =
			"attribute vec2 a_pos;\nattribute vec2 a_uv;\nuniform vec2 u_at;\nvarying vec2 v_uv;\n"
			"void main() { v_uv = a_uv; gl_Position = vec4(a_pos + u_at, 0.0, 1.0); }\n";
		static const char *fs_src =
			"precision mediump float;\nuniform sampler2D u_tex;\nvarying vec2 v_uv;\n"
			"void main() { vec4 c = texture2D(u_tex, v_uv); if (c.a < 0.5) discard; gl_FragColor = c; }\n";
		GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
		glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
		glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
		cur_prog = glCreateProgram();
		glAttachShader(cur_prog, vs); glAttachShader(cur_prog, fs);
		glBindAttribLocation(cur_prog, 0, "a_pos");
		glBindAttribLocation(cur_prog, 1, "a_uv");
		glLinkProgram(cur_prog);
		cur_loc_pos = glGetUniformLocation(cur_prog, "u_at");
		/* 32x32 ring: white with a dark outline and a centre dot */
		static uint8_t px[32 * 32 * 4];
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 32; x++) {
				float dx = x - 15.5f, dy = y - 15.5f, d = sqrtf(dx * dx + dy * dy);
				uint8_t *p = px + (y * 32 + x) * 4;
				int white = (d > 10 && d < 13) || d < 2.5f;
				int dark = (d >= 9 && d <= 10) || (d >= 13 && d <= 14.5f) || (d >= 2.5f && d < 3.5f);
				p[0] = p[1] = p[2] = white ? 255 : 20;
				p[3] = (white || dark) ? 255 : 0;
			}
		glGenTextures(1, &cur_tex);
		glBindTexture(GL_TEXTURE_2D, cur_tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		const float w = 32.0f / SCREEN_W, h = 32.0f / SCREEN_H;   /* half size in clip space x2 */
		const float quad[] = { -w, h, 0, 0,  w, h, 1, 0,  -w, -h, 0, 1,  w, -h, 1, 1 };
		glGenBuffers(1, &cur_vbo);
		glBindBuffer(GL_ARRAY_BUFFER, cur_vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	}
	GLint old_prog = 0, old_fb = 0, old_unit = GL_TEXTURE0, old_tex = 0, vp[4];
	glGetIntegerv(GL_CURRENT_PROGRAM, &old_prog);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fb);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &old_unit);
	glGetIntegerv(GL_VIEWPORT, vp);
	GLboolean depth = glIsEnabled(GL_DEPTH_TEST), blend = glIsEnabled(GL_BLEND), cull = glIsEnabled(GL_CULL_FACE), sc = glIsEnabled(GL_SCISSOR_TEST);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_tex);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, SCREEN_W, SCREEN_H);
	glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
	glUseProgram(cur_prog);
	glUniform2f(cur_loc_pos, cur_x / SCREEN_W * 2.0f - 1.0f, 1.0f - cur_y / SCREEN_H * 2.0f);
	glBindTexture(GL_TEXTURE_2D, cur_tex);
	glBindBuffer(GL_ARRAY_BUFFER, cur_vbo);
	for (int i = 2; i < 8; i++) glDisableVertexAttribArray(i);
	glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	/* restore */
	extern void glwrap_restore_state(void);
	glwrap_restore_state();
	glBindTexture(GL_TEXTURE_2D, old_tex);
	glActiveTexture(old_unit);
	glUseProgram(old_prog);
	glBindFramebuffer(GL_FRAMEBUFFER, old_fb);
	glViewport(vp[0], vp[1], vp[2], vp[3]);
	if (depth) glEnable(GL_DEPTH_TEST);
	if (blend) glEnable(GL_BLEND);
	if (cull) glEnable(GL_CULL_FACE);
	if (sc) glEnable(GL_SCISSOR_TEST);
}

/* ------------------------------------------------------- LiveArea sync -- */
/* The shell reads the bubble icon and LiveArea images from the copies made at
 * install time in ur0:appmeta/<TITLEID>/. Copy our app0:sce_sys versions
 * there whenever they differ, so new artwork shows up after a reboot. */
static int file_size_of(const char *p) {
	SceIoStat st;
	return sceIoGetstat(p, &st) < 0 ? -1 : (int)st.st_size;
}
static int copy_file(const char *src, const char *dst) {
	FILE *in = fopen(src, "rb");
	if (!in) return -1;
	FILE *out = fopen(dst, "wb");
	if (!out) { fclose(in); return -2; }
	char buf[16384];
	size_t n;
	int ok = 1;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
		if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
	fclose(in);
	fclose(out);
	return ok ? 0 : -3;
}
static void sync_livearea(void) {
	static const char *files[][2] = {
		{ "app0:sce_sys/icon0.png", "ur0:appmeta/ABGO00002/icon0.png" },
		{ "app0:sce_sys/livearea/contents/bg.png", "ur0:appmeta/ABGO00002/livearea/contents/bg.png" },
		{ "app0:sce_sys/livearea/contents/startup.png", "ur0:appmeta/ABGO00002/livearea/contents/startup.png" },
	};
	for (int i = 0; i < 3; i++) {
		int a = file_size_of(files[i][0]), b = file_size_of(files[i][1]);
		if (a <= 0 || a == b) continue;
		int r = copy_file(files[i][0], files[i][1]);
		L("LiveArea: %s -> %s = %d", files[i][0], files[i][1], r);
	}
}

/* ------------------------------------------------------- loading screen -- */
/* Shows app0:loading.rgb (960x544 RGB) while the game boots, instead of the
 * vitaGL logo (it is cleared on the first swap) and the black screens. */
static void show_loading_screen(void) {
	FILE *f = fopen("app0:loading.rgb", "rb");
	if (!f) return;
	uint8_t *px = malloc(960 * 544 * 3);
	int ok = px && fread(px, 1, 960 * 544 * 3, f) == 960 * 544 * 3;
	fclose(f);
	if (!ok) { free(px); return; }
	GLuint tex;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 960, 544, 0, GL_RGB, GL_UNSIGNED_BYTE, px);
	free(px);
	/* same path the game uses: a tiny GLSL program + VBO (vitaGL's legacy
	 * glBegin/glVertex path is not set up and crashed) */
	static const char *vs_src =
		"attribute vec2 a_pos;\nattribute vec2 a_uv;\nvarying vec2 v_uv;\n"
		"void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
	static const char *fs_src =
		"precision mediump float;\nuniform sampler2D u_tex;\nvarying vec2 v_uv;\n"
		"void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
	GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
	glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs); glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "a_pos");
	glBindAttribLocation(prog, 1, "a_uv");
	glLinkProgram(prog);
	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (linked) {
		static const float quad[] = {  /* x, y, u, v as a triangle strip */
			-1.0f,  1.0f, 0.0f, 0.0f,
			 1.0f,  1.0f, 1.0f, 0.0f,
			-1.0f, -1.0f, 0.0f, 1.0f,
			 1.0f, -1.0f, 1.0f, 1.0f,
		};
		GLuint vbo;
		glGenBuffers(1, &vbo);
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
		glUseProgram(prog);
		glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glEnableVertexAttribArray(0);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
		glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
		glViewport(0, 0, SCREEN_W, SCREEN_H);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_BLEND);
		for (int i = 0; i < 3; i++) {   /* fill all three display buffers */
			glClear(GL_COLOR_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			vglSwapBuffers(GL_FALSE);
		}
		glDisableVertexAttribArray(0);
		glDisableVertexAttribArray(1);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glUseProgram(0);
		glDeleteBuffers(1, &vbo);
	} else {
		L("pantalla de carga: el shader no enlazo");
	}
	glDeleteProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &tex);
}

/* ------------------------------------------------------- diagnostics -- */
/* Hold L + R + SELECT: deliberately crash so the Vita writes a psp2core dump
 * with every thread's state (useful when the game hangs instead of crashing). */
static volatile unsigned frame_counter = 0;

static int watchdog_thread(SceSize args, void *argp) {
	unsigned last_frame = 0, still = 0;
	while (1) {
		SceCtrlData pad;
		sceCtrlPeekBufferPositive(0, &pad, 1);
		unsigned want = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT;
		if ((pad.buttons & want) == want) {
			L("Volcado manual pedido (L+R+SELECT) en frame %u", frame_counter);
			sceKernelDelayThread(200 * 1000);
			*(volatile int *)0 = 0xDEAD;
		}
		/* report if the render loop stops advancing */
		if (frame_counter == last_frame && frame_counter > 0) {
			if (++still == 50) L("El bucle de dibujado lleva 5 s sin avanzar (frame %u)", frame_counter);
		} else {
			still = 0;
		}
		last_frame = frame_counter;
		sceKernelDelayThread(100 * 1000);
	}
	return 0;
}


/* ------------------------------------------------------ save throttle -- */
/* In menus the game calls CSaveManager::RequestSave() almost every frame and
 * each save (XML + compress + encrypt + write) costs ~210 ms on the Vita,
 * dropping menus to 7 fps. Let one save through every SAVE_GAP_US; requests in
 * between are remembered and replayed when the gap ends, so nothing is lost. */
#define SAVE_GAP_US 4000000ULL
static so_hook save_hook;
static void *save_pending_this = NULL;
static int save_pending_arg = 0;
static uint64_t save_last = 0;
static unsigned save_req = 0, save_ok = 0;
static uint32_t save_callers[8];
static unsigned save_caller_n[8];

static int save_call_orig(void *self, int arg) {
	/* SO_CONTINUE spelled out: C23 treats "int(*)()" as taking no arguments */
	typedef int (*fn_t)(void *, int);
	sceClibMemcpy((void *)save_hook.addr, save_hook.orig_instr, sizeof(save_hook.orig_instr));
	kuKernelFlushCaches((void *)save_hook.addr, sizeof(save_hook.orig_instr));
	int r = ((fn_t)save_hook.addr)(self, arg);
	sceClibMemcpy((void *)save_hook.addr, save_hook.patch_instr, sizeof(save_hook.patch_instr));
	kuKernelFlushCaches((void *)save_hook.addr, sizeof(save_hook.patch_instr));
	return r;
}

static int RequestSave_hook(void *self, int arg) {
	uint32_t lr = (uint32_t)__builtin_return_address(0) - abk_mod.text_base;
	for (int i = 0; i < 8; i++) {
		if (save_callers[i] == lr) { save_caller_n[i]++; break; }
		if (!save_callers[i]) { save_callers[i] = lr; save_caller_n[i] = 1; L("RequestSave llamado desde ABK+0x%X", lr); break; }
	}
	save_req++;
	uint64_t now = sceKernelGetProcessTimeWide();
	if (save_last && now - save_last < SAVE_GAP_US) {
		save_pending_this = self;
		save_pending_arg = arg;
		return 0;
	}
	save_last = now;
	save_ok++;
	save_pending_this = NULL;
	return save_call_orig(self, arg);
}
static void save_throttle_tick(void) {
	if (save_pending_this && sceKernelGetProcessTimeWide() - save_last >= SAVE_GAP_US) {
		void *self = save_pending_this;
		save_pending_this = NULL;
		save_last = sceKernelGetProcessTimeWide();
		save_ok++;
		save_call_orig(self, save_pending_arg);
	}
}

/* -------------------------------------------------------------- main -- */
int main(void) {
	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	sceIoMkdir(DATA_PATH, 0777);
	sceIoMkdir(FILES_PATH, 0777);
	sceIoMkdir(CACHE_PATH, 0777);
	sceIoMkdir(EXTERN_PATH, 0777);
	log_init();
	sync_livearea();
	L("abgo-vita loader iniciado");
	{
		SceKernelFreeMemorySizeInfo fm = { .size = sizeof(fm) };
		sceKernelGetFreeMemorySize(&fm);
		L("Memoria libre al arrancar: user %u KB, cdram %u KB, phycont %u KB (heap newlib %u KB ya reservado)",
		  (unsigned)(fm.size_user / 1024), (unsigned)(fm.size_cdram / 1024), (unsigned)(fm.size_phycont / 1024),
		  (unsigned)(_newlib_heap_size_user / 1024));
	}

	SceAppUtilInitParam init_param = {0};
	SceAppUtilBootParam boot_param = {0};
	sceAppUtilInit(&init_param, &boot_param);

	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

	if (!file_exists("ur0:/data/libshacccg.suprx") && !file_exists("ur0:/data/external/libshacccg.suprx"))
		fatal_error("Falta libshacccg.suprx (instala ShaRKBR33D)");

	android_shims_init();

	/* Order matters: each library resolves symbols from the ones before it. */
	extern void installer_run(void);
	installer_run();   /* first run: extract + patch the player's APK */

	load_lib(&gnustl_mod, "libgnustl_shared.so", LOAD_ADDR_GNUSTL);
	load_lib(&skynest_mod, "libSkynestSDK.so", LOAD_ADDR_SKYNEST);
	load_lib(&abk_mod, "libABK.so", LOAD_ADDR_ABK);

	/* Runtime patches to libABK.so (offsets of the 2.9.1 Android build) */
	{
		/* CAnalyticsMeasureManager::UpdateMeasureValue: Rovio analytics collection.
		 * Useless offline and crashes on missing device data -> return immediately. */
		uint32_t *f = (uint32_t *)(abk_mod.text_base + 0x23D65C);
		f[0] = 0xE12FFF1E; /* bx lr */
		L("Parche: analitica desactivada");
		/* CSaveManager::RequestSave(int): throttle saves (see save_throttle_tick) */
		save_hook = hook_arm(abk_mod.text_base + 0x14B9DC, (uintptr_t)&RequestSave_hook);
		L("Parche: guardado limitado a 1 cada %u s", (unsigned)(SAVE_GAP_US / 1000000));
	}

	for (int i = 0; i < loaded_modules_count; i++)
		so_flush_caches(loaded_modules[i]);

	L("Iniciando vitaGL");
	vglSetupRuntimeShaderCompiler(SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
	/* vitaGL's per-frame circular pool defaults to 32 MB (3 x 10.9 MB); the memory
	 * tracer showed it is the biggest single block. 12 MB is plenty for this game. */
	vglSetCircularPoolSize(20 * 1024 * 1024); /* the race spikes were the 64 KB offset bug, not the pool; 20 MB leaves room for the game heap */
	vglInitExtended(0, SCREEN_W, SCREEN_H, VGL_RAM_THRESHOLD, SCE_GXM_MULTISAMPLE_NONE);
	L("vitaGL listo");
	show_loading_screen();

	for (int i = 0; i < loaded_modules_count; i++)
		so_initialize(loaded_modules[i]);
	L("Constructores de las librerias ejecutados");

	gl_threads_init(); /* this thread is the only one allowed to touch vitaGL */
	jni_init();
	java_init();

	call_jni_onload(&gnustl_mod, "gnustl");
	call_jni_onload(&skynest_mod, "SkynestSDK");
	call_jni_onload(&abk_mod, "ABK");

	nContextCreated = (void *)sym(&abk_mod, NATIVE("nativeContextCreated"));
	nWindowSurfaceCreated = (void *)sym(&abk_mod, NATIVE("nativeWindowSurfaceCreated"));
	nInitialize = (void *)sym(&abk_mod, NATIVE("nativeInitialize"));
	nSurfaceCreated = (void *)sym(&abk_mod, NATIVE("nativeSurfaceCreated"));
	nSurfaceChanged = (void *)sym(&abk_mod, NATIVE("nativeSurfaceChanged"));
	nResume = (void *)sym(&abk_mod, NATIVE("nativeResume"));
	nWindowFocusChanged = (void *)sym(&abk_mod, NATIVE("nativeWindowFocusChanged"));
	nDrawFrame = (void *)sym(&abk_mod, NATIVE("nativeDrawFrame"));
	nTouch = (void *)sym(&abk_mod, NATIVE("nativeInputAddTouchEvent"));
	nBack = (void *)sym(&abk_mod, "Java_com_exient_XGS_XGSVirtualKeyboard_nativeBackButtonCallback__Z");
	if (!nInitialize || !nDrawFrame)
		fatal_error("libABK.so no tiene las funciones nativas esperadas");

	jclass clazz = jni->FindClass(&jni, "com/exient/ExientGLSurfaceView");
	jobject activity = (jobject)0xAC71;   /* fake ExientActivity */
	jobject assets = (jobject)0xA55E7;    /* fake AssetManager */

	L("nativeContextCreated");          if (nContextCreated) nContextCreated(&jni, clazz);
	L("nativeWindowSurfaceCreated");    if (nWindowSurfaceCreated) nWindowSurfaceCreated(&jni, clazz);
	L("nativeInitialize");              nInitialize(&jni, clazz, activity, assets);
	L("nativeSurfaceCreated");          if (nSurfaceCreated) nSurfaceCreated(&jni, clazz);
	L("nativeSurfaceChanged");          if (nSurfaceChanged) nSurfaceChanged(&jni, clazz, SCREEN_W, SCREEN_H);
	L("nativeResume");                  if (nResume) nResume(&jni, clazz);
	L("nativeWindowFocusChanged");      if (nWindowFocusChanged) nWindowFocusChanged(&jni, clazz, JNI_TRUE);

	SceUID wd = sceKernelCreateThread("abgo_watchdog", watchdog_thread, 0x10000100, 0x4000, 0, 0, NULL);
	if (wd >= 0) sceKernelStartThread(wd, 0, NULL);

	L("Entrando al bucle de dibujado");
	unsigned frame = 0;
	while (1) {
		uint64_t t0 = sceKernelGetProcessTimeWide();
		if (nTouch) {
			handle_touch(clazz);
			handle_buttons(clazz);
		}
		gl_process_queue(); /* GL work queued by the game's loader threads */
		save_throttle_tick();

		uint64_t t1 = sceKernelGetProcessTimeWide();
		jint keep = nDrawFrame(&jni, clazz);
		if ((frame & 15) == 0) {
			/* CXGSFE_BaseScreen::GetCurrentScreenName() returns this buffer */
			const char *scr = (const char *)(abk_mod.text_base + 0xDD0648);
			static char last_scr[64];
			if (strncmp(scr, last_scr, sizeof(last_scr) - 1)) {
				strncpy(last_scr, scr, sizeof(last_scr) - 1);
				/* race screens: names that talk about the race / in-game HUD */
				race_auto = (name_has(last_scr, "race") || name_has(last_scr, "ingame") ||
				             name_has(last_scr, "hud") || name_has(last_scr, "game")) &&
				            !name_has(last_scr, "frontend");
				mode_flip = 0;
				L("pantalla: '%s' -> controles de %s", last_scr, race_auto ? "carrera" : "menu");
			}
		}
		draw_cursor();
		uint64_t t2 = sceKernelGetProcessTimeWide();
		vglSwapBuffers(GL_FALSE);
		uint64_t t3 = sceKernelGetProcessTimeWide();
		frame++;
		frame_counter = frame;
		{
			/* frame timing: where does the time go in menus and loads? */
			static uint64_t win_start = 0, sum_q = 0, sum_d = 0, sum_s = 0;
			static unsigned win_frames = 0, max_ms = 0, slow = 0, slow_logged = 0;
			unsigned q = (unsigned)(t1 - t0), d = (unsigned)(t2 - t1), sw = (unsigned)(t3 - t2), ms = (q + d + sw) / 1000;
			if (!win_start) win_start = t0;
			sum_q += q; sum_d += d; sum_s += sw; win_frames++;
			if (ms > max_ms) max_ms = ms;
			if (ms > 50) slow++;
			if (ms > 150 && slow_logged < 60) {
				slow_logged++;
				L("frame lento %u: %u ms (cola GL %u, juego %u, swap %u)", frame, ms, q / 1000, d / 1000, sw / 1000);
			}
			if (t3 - win_start >= 5000000 && save_req && (frame % 4) == 0) {
				static unsigned last_req = 0;
				if (save_req - last_req > 20) L("guardado: %u peticiones, %u guardados reales", save_req, save_ok);
				last_req = save_req;
			}
			if (t3 - win_start >= 5000000) {
				unsigned el = (unsigned)((t3 - win_start) / 1000);
				L("tiempos: %u fps | media ms: cola %u juego %u swap %u | peor %u ms | frames >50 ms: %u",
				  win_frames * 1000 / (el ? el : 1), (unsigned)(sum_q / win_frames / 1000), (unsigned)(sum_d / win_frames / 1000),
				  (unsigned)(sum_s / win_frames / 1000), max_ms, slow);
				win_start = t3; sum_q = sum_d = sum_s = 0; win_frames = max_ms = slow = 0;
			}
		}
		if (frame == 1 || frame == 60 || (frame % 300) == 0) {
			struct mallinfo mi = mallinfo();
			L("frame %u | heap pico %u KB | heap usado %u KB libre %u KB | vitaGL libre: RAM %u KB VRAM %u KB PHYCONT %u KB", frame, (unsigned)(mi.arena / 1024),
			  (unsigned)(mi.uordblks / 1024), (unsigned)((_newlib_heap_size_user - mi.uordblks) / 1024),
			  (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024),
			  (unsigned)(vglMemFree(VGL_MEM_PHYCONT) / 1024));
		}

		if (!keep) {
			L("nativeDrawFrame pidio terminar");
			break;
		}
	}
	sceKernelExitProcess(0);
	return 0;
}
