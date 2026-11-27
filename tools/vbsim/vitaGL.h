#include <stdint.h>
#include <stddef.h>
typedef unsigned int GLuint; typedef unsigned int GLenum;
#define GL_ARRAY_BUFFER 0x8892
typedef enum { VGL_MEM_VRAM, VGL_MEM_RAM } vglMemType;
size_t vglMemFree(vglMemType t);
GLuint vgl_je_static_buffer(const void *data, uint32_t size, void **gpu_data);
void glBindBuffer(GLenum t, GLuint b);
void glDeleteBuffers(int n, const GLuint *b);
