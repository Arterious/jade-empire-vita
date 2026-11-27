#ifndef JE_GUICACHE_H
#define JE_GUICACHE_H

/* The HUD and menus drawn every other frame (guicache.c, GuiEvery). */

void guicache_init(void);
/* In place of CGuiManager::Draw(gui, dt): `real` is the game's. */
void guicache_draw(void (*real)(void *, float), void *gui, float dt);
/* While the HUD draws into its texture: framebuffer 0 means that texture's. */
int guicache_capturing(void);
int guicache_every(void);           /* GuiEvery as in use (1: off) */
unsigned guicache_fbo(void);
/* The framebuffer to bind when the game binds `fb` (the copy's while the HUD
 * draws and fb is the frame's own), and what to report for a binding query. */
unsigned guicache_bind_target(unsigned fb);
unsigned guicache_reported_fbo(unsigned fb);
/* The game's glBlendFunc and glBlendFuncSeparate (gl_glue.c overrides). */
void guicache_blend_func(unsigned src, unsigned dst);
void guicache_blend_func_separate(unsigned src, unsigned dst, unsigned src_a, unsigned dst_a);
/* " | HUD drawn ..." for the [speed] line; 0 when off. */
int guicache_report(char *out, int size);

#endif
