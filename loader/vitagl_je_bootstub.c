#include <stdint.h>
#include <vitaGL.h>
#include <psp2/gxm.h>

volatile uint8_t vgl_je_stage;
int vgl_je_tex_levels;

uint32_t vgl_je_bufdata_calls, vgl_je_buf_alloc_fails, vgl_je_bufsub_appended, vgl_je_bufsub_copied,
	vgl_je_bufsub_in_place;
uint64_t vgl_je_bufdata_bytes, vgl_je_bufsub_bytes, vgl_je_bufsub_copied_bytes;
uint64_t vgl_je_cva_borrowed_bytes, vgl_je_cva_copied_bytes, vgl_je_cva_scanned_indices;
uint64_t vgl_je_cva_below_low_bytes, vgl_je_cva_repeat_bytes, vgl_je_cva_samefr_bytes;
unsigned char vgl_je_range_copy = 1;
unsigned char vgl_je_vcache_on = 1;
uint64_t vgl_je_cva_vc_hit_bytes, vgl_je_cva_vc_new_bytes, vgl_je_cva_vc_full;
void *(*vgl_je_shader_cache_get)(const char *fname, uint32_t *size);
GLuint vgl_je_static_buffer(const void *data, uint32_t size, void **gpu_data) { (void)data; (void)size; (void)gpu_data; return 0; }
/* The GL thread needs the real ones: boot test builds run with GLThread=0. */
void vgl_je_draw_hint(GLboolean on, uint32_t low, uint32_t top) { (void)on; (void)low; (void)top; }
uint32_t vgl_je_stat_hint_used, vgl_je_stat_hint_checks, vgl_je_stat_hint_wrong;
uint32_t vgl_je_attrib_offset_swap(GLuint index, uint32_t offset) { (void)index; (void)offset; return 0; }
uint32_t vgl_je_program_attr_mask(GLuint prog) { (void)prog; return 0; }
GLint vgl_je_attrib_cur_size(GLuint index) { (void)index; return -1; }
uint32_t vgl_je_cva_scanned_client, vgl_je_cva_max_remembered, vgl_je_cva_checks, vgl_je_cva_wrong,
	vgl_je_cva_scanned_buffer;
uint32_t vgl_je_flips, vgl_je_flip_fails, vgl_je_flip_last_error, vgl_je_rt_reused, vgl_je_rt_new,
	vgl_je_gc_overflows, vgl_je_depth_reused, vgl_je_depth_new, vgl_je_swaps, vgl_je_splash_dropped;
void *vgl_je_last_flip;

/* Stock vitaGL 464876a, source/shared.h: the framebuffer object. */
typedef struct {
	GLboolean active;
	GLboolean is_float;
	uint8_t depthbuffer_state;
	SceGxmRenderTarget *target;
	SceGxmColorSurface colorbuffer;
	SceGxmDepthStencilSurface depthbuffer;
	SceGxmDepthStencilSurface *depthbuffer_ptr;
	SceGxmTextureFormat format;
	int width;
	int height;
	int stride;
	void *data;
	void *tex;
} stock_framebuffer;

extern stock_framebuffer *active_write_fb;
extern int DISPLAY_WIDTH, DISPLAY_HEIGHT;

void vglJeWriteTargetSize(int *w, int *h)
{
	if (active_write_fb) {
		*w = active_write_fb->width;
		*h = active_write_fb->height;
	} else {
		*w = DISPLAY_WIDTH;
		*h = DISPLAY_HEIGHT;
	}
}

int vglJeTextureInfo(GLuint tex, uint32_t *w, uint32_t *h, uint32_t *fmt)
{
	(void)tex;
	*w = *h = *fmt = 0;
	return 0;
}

void vglJeProgramGxp(GLuint prog, const SceGxmProgram **vp, const SceGxmProgram **fp)
{
	(void)prog;
	*vp = NULL;
	*fp = NULL;
}
