#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/io/fcntl.h>
#include <vitaGL.h>

#include "config.h"
#include "guicache.h"
#include "log.h"
#include "plat.h"
#include "usercfg.h"

#define GC_TRIAL_PATH   DATA_PATH "/guicache_trial"
#define GC_TRIAL_FRAMES 300

extern uint32_t vgl_framecount;    /* vitaGL: frames since start, one per swap */

static int gc_every = 1;
static int gc_failed;
static int gc_capture;
static int gc_valid;
static GLuint gc_fbo, gc_tex;
static GLsizei gc_w, gc_h;
static float gc_dt;
static uint32_t gc_last_frame = 0xffffffffu, gc_frame_n;
static uint32_t st_drawn, st_shown, rp_drawn, rp_shown;
static int gc_trial;               /* the trial file is there */
static uint32_t gc_overlays;

static GLuint gc_screen_fb;
static uint32_t st_redirected, st_other_binds, rp_redirected, rp_other_binds;
static GLuint gc_other_fb[4];

/* The blend factors the game set last (glBlendFunc sets all four). */
static GLenum g_src = GL_ONE, g_dst = GL_ZERO, g_src_a = GL_ONE, g_dst_a = GL_ZERO;

void guicache_init(void) {
	gc_every = cfg_get_int("GuiEvery", 1);
	if (gc_every < 1)
		gc_every = 1;
	if (gc_every > 3)
		gc_every = 3;
	if (gc_every > 1 && plat_trial_found(GC_TRIAL_PATH)) {
		log_printf("[patch] HUD and menus: drawn every frame this time: the game stopped during the first "
		           "seconds of the HUD copy last time (GuiEvery stays %d for the next start)", gc_every);
		gc_every = 1;
		return;
	}
	if (gc_every > 1)
		log_printf("[patch] HUD and menus: drawn every %d frames into a texture shown every frame", gc_every);
}

int guicache_every(void) {
	return gc_every;
}

int guicache_capturing(void) {
	return gc_capture;
}

unsigned guicache_fbo(void) {
	return gc_fbo;
}

unsigned guicache_bind_target(unsigned fb) {
	if (!gc_capture)
		return fb;
	if (fb == 0 || fb == gc_screen_fb) {
		st_redirected++;
		return gc_fbo;
	}
	st_other_binds++;
	for (int i = 0; i < 4; i++) {
		if (gc_other_fb[i] == fb)
			break;
		if (gc_other_fb[i] == 0) {
			gc_other_fb[i] = fb;
			log_printf("[gui] the HUD also draws into framebuffer %u (the frame's is %u)", fb, gc_screen_fb);
			break;
		}
	}
	return fb;
}

unsigned guicache_reported_fbo(unsigned fb) {
	return gc_capture && fb == gc_fbo ? gc_screen_fb : fb;
}

static void alpha_factors(GLenum s, GLenum d, GLenum *as, GLenum *ad) {
	if (d == GL_ONE || (s == GL_DST_COLOR && d == GL_ZERO) || (s == GL_ZERO && d == GL_SRC_COLOR) ||
	    (s == GL_ZERO && d == GL_ONE_MINUS_SRC_COLOR)) {
		*as = GL_ZERO;              /* adds light or darkens: no coverage */
		*ad = GL_ONE;
	} else {
		*as = GL_ONE;               /* covers what is behind by its alpha */
		*ad = GL_ONE_MINUS_SRC_ALPHA;
	}
}

static void apply_capture_blend(void) {
	GLenum as, ad;
	alpha_factors(g_src, g_dst, &as, &ad);
	glBlendFuncSeparate(g_src, g_dst, as, ad);
}

void guicache_blend_func(unsigned src, unsigned dst) {
	g_src = g_src_a = src;
	g_dst = g_dst_a = dst;
	if (gc_capture)
		apply_capture_blend();
	else
		glBlendFunc(src, dst);
}

void guicache_blend_func_separate(unsigned src, unsigned dst, unsigned src_a, unsigned dst_a) {
	g_src = src;
	g_dst = dst;
	g_src_a = src_a;
	g_dst_a = dst_a;
	if (gc_capture)
		apply_capture_blend();
	else
		glBlendFuncSeparate(src, dst, src_a, dst_a);
}

/* ---- GL state the overlay touches ---- */

typedef struct {
	GLint fbo, program, active, tex0, viewport[4];
	GLboolean blend, depth, cull, scissor, stencil, depth_mask, color_mask[4];
} gl_state_t;

static void state_save(gl_state_t *s) {
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s->fbo);
	glGetIntegerv(GL_CURRENT_PROGRAM, &s->program);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &s->active);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tex0);
	glActiveTexture((GLenum)s->active);     /* the game draws on with its own unit */
	glGetIntegerv(GL_VIEWPORT, s->viewport);
	s->blend = glIsEnabled(GL_BLEND);
	s->depth = glIsEnabled(GL_DEPTH_TEST);
	s->cull = glIsEnabled(GL_CULL_FACE);
	s->scissor = glIsEnabled(GL_SCISSOR_TEST);
	s->stencil = glIsEnabled(GL_STENCIL_TEST);
	glGetBooleanv(GL_DEPTH_WRITEMASK, &s->depth_mask);
	glGetBooleanv(GL_COLOR_WRITEMASK, s->color_mask);
}

static void set_cap(GLenum cap, GLboolean on) {
	if (on)
		glEnable(cap);
	else
		glDisable(cap);
}

static void state_restore(const gl_state_t *s) {
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)s->fbo);
	glUseProgram((GLuint)s->program);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, (GLuint)s->tex0);
	glActiveTexture((GLenum)s->active);
	glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
	set_cap(GL_BLEND, s->blend);
	glBlendFuncSeparate(g_src, g_dst, g_src_a, g_dst_a);
	set_cap(GL_DEPTH_TEST, s->depth);
	set_cap(GL_CULL_FACE, s->cull);
	set_cap(GL_SCISSOR_TEST, s->scissor);
	set_cap(GL_STENCIL_TEST, s->stencil);
	glDepthMask(s->depth_mask);
	glColorMask(s->color_mask[0], s->color_mask[1], s->color_mask[2], s->color_mask[3]);
}

static int create_target(const gl_state_t *s) {
	gc_w = s->viewport[2] > 0 ? s->viewport[2] : 960;
	gc_h = s->viewport[3] > 0 ? s->viewport[3] : 544;
	glGenTextures(1, &gc_tex);
	glBindTexture(GL_TEXTURE_2D, gc_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, gc_w, gc_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenFramebuffers(1, &gc_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, gc_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gc_tex, 0);
	GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	state_restore(s);
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		log_printf("[gui] the HUD's texture could not be drawn to (0x%04x): HUD drawn every frame", status);
		return 0;
	}
	log_printf("[gui] HUD texture %dx%d ready", gc_w, gc_h);
	return 1;
}

/* The texture over whatever is bound now (the screen), premultiplied. */
static void overlay(void) {
	glUseProgram(0);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, gc_tex);
	glEnable(GL_TEXTURE_2D);
	glEnable(GL_BLEND);
	glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_STENCIL_TEST);
	glDepthMask(GL_FALSE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glViewport(0, 0, gc_w, gc_h);
	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glLoadIdentity();
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
	glBegin(GL_TRIANGLE_STRIP);
	glTexCoord2f(0.0f, 0.0f);
	glVertex2f(-1.0f, -1.0f);
	glTexCoord2f(1.0f, 0.0f);
	glVertex2f(1.0f, -1.0f);
	glTexCoord2f(0.0f, 1.0f);
	glVertex2f(-1.0f, 1.0f);
	glTexCoord2f(1.0f, 1.0f);
	glVertex2f(1.0f, 1.0f);
	glEnd();
	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glPopMatrix();
	glDisable(GL_TEXTURE_2D);
}

void guicache_draw(void (*real)(void *, float), void *gui, float dt) {
	if (gc_every <= 1 || gc_failed) {
		real(gui, dt);
		return;
	}
	uint32_t frame = vgl_framecount;
	if (frame == gc_last_frame) {
		gc_failed = 1;              /* drawn twice in one frame: not the case this was made for */
		log_printf("[gui] CGuiManager::Draw ran twice in one frame: HUD drawn every frame from now on");
		real(gui, dt);
		return;
	}
	gc_last_frame = frame;

	if (!gc_trial && gc_overlays == 0) {
		plat_trial_begin(GC_TRIAL_PATH);
		gc_trial = 1;
	}
	gl_state_t s;
	state_save(&s);
	if (gc_fbo == 0 && !create_target(&s)) {
		gc_failed = 1;
		real(gui, dt);
		return;
	}
	gc_dt += dt;
	int draw = !gc_valid || (gc_frame_n++ % (uint32_t)gc_every) == 0;
	gc_screen_fb = (GLuint)s.fbo == gc_fbo ? 0 : (GLuint)s.fbo;
	if (draw) {
		GLfloat clear[4];
		glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
		glBindFramebuffer(GL_FRAMEBUFFER, gc_fbo);
		glViewport(0, 0, gc_w, gc_h);
		glDisable(GL_SCISSOR_TEST);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
		glClearColor(clear[0], clear[1], clear[2], clear[3]);
		/* back to the game's own state, but drawing into the texture */
		glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
		set_cap(GL_SCISSOR_TEST, s.scissor);
		glColorMask(s.color_mask[0], s.color_mask[1], s.color_mask[2], s.color_mask[3]);
		gc_capture = 1;
		apply_capture_blend();
		real(gui, gc_dt);
		gc_capture = 0;
		gc_dt = 0.0f;
		gc_valid = 1;
		st_drawn++;
		/* what the GUI left behind is what the game expects from here on */
		state_save(&s);
		if ((GLuint)s.fbo == gc_fbo)
			s.fbo = (GLint)gc_screen_fb;
	} else {
		st_shown++;
	}
	/* the copy goes where the GUI would have drawn */
	glBindFramebuffer(GL_FRAMEBUFFER, gc_screen_fb);
	overlay();
	state_restore(&s);
	if (++gc_overlays == GC_TRIAL_FRAMES && gc_trial) {
		sceIoRemove(GC_TRIAL_PATH);
		gc_trial = 0;
		log_printf("[gui] HUD copy fine for %d frames", GC_TRIAL_FRAMES);
	}
}

int guicache_report(char *out, int size) {
	if (gc_every <= 1)
		return 0;
	uint32_t d = st_drawn - rp_drawn, sh = st_shown - rp_shown;
	uint32_t red = st_redirected - rp_redirected, oth = st_other_binds - rp_other_binds;
	rp_drawn = st_drawn;
	rp_shown = st_shown;
	rp_redirected = st_redirected;
	rp_other_binds = st_other_binds;
	return snprintf(out, size, " | HUD drawn %u times, shown from its copy %u times (into framebuffer %u; "
	                "%u binds of it turned to the copy, %u binds of others)%s",
	                d, sh, gc_screen_fb, red, oth, gc_failed ? " (off: see the [gui] line)" : "");
}
