#ifndef VBSIM_GLTHREAD_H
#define VBSIM_GLTHREAD_H
#include <stdint.h>
int gt_active(void);
void gt_sync_loader(const char *reason);
void gt_unbind_array_buffer(uint32_t id);
void gt_delete_buffer(uint32_t id);
#endif
