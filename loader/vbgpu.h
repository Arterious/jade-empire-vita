#ifndef JE_VBGPU_H
#define JE_VBGPU_H

#include "so_util.h"

void vbgpu_install(so_module_t *core);

/* Once per presented frame, on the game thread (gl_frame_end). */
void vbgpu_frame(void);
/* GL thread on: the uploads asked for during the frame, before the swap is queued. */
void vbgpu_before_swap(void);
/* D3DThread: the GL thread presents the frames from now on (d3dq.c). */
void vbgpu_set_gl_thread(int tid);

/* " | vertex buffers on the GPU: ..." for the [speed] line. */
int vbgpu_report(char *out, int size);

#endif
