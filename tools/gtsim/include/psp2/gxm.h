/* gtsim: the few GXM types vitaGL.h and the loader headers name */
#ifndef GTSIM_GXM_H
#define GTSIM_GXM_H
#include <stdint.h>
typedef struct SceGxmTexture { uint32_t w[4]; } SceGxmTexture;
typedef struct SceGxmProgram SceGxmProgram;
typedef struct SceGxmProgramParameter SceGxmProgramParameter;
typedef struct SceGxmContext SceGxmContext;
typedef struct SceGxmColorSurface { uint32_t w[8]; } SceGxmColorSurface;
typedef int SceGxmMultisampleMode;
typedef enum {
	SCE_GXM_ATTRIBUTE_FORMAT_U8 = 0, SCE_GXM_ATTRIBUTE_FORMAT_S8, SCE_GXM_ATTRIBUTE_FORMAT_U16,
	SCE_GXM_ATTRIBUTE_FORMAT_S16, SCE_GXM_ATTRIBUTE_FORMAT_U8N, SCE_GXM_ATTRIBUTE_FORMAT_S8N,
	SCE_GXM_ATTRIBUTE_FORMAT_U16N, SCE_GXM_ATTRIBUTE_FORMAT_S16N, SCE_GXM_ATTRIBUTE_FORMAT_F16,
	SCE_GXM_ATTRIBUTE_FORMAT_F32
} SceGxmAttributeFormat;
#endif
