#ifndef JE_FAKEJNI_H
#define JE_FAKEJNI_H

void jni_init(void);
void *jni_env(void);                     /* the JNIEnv * to pass to native entry points */
void *jni_vm(void);                      /* the JavaVM * for JNI_OnLoad */
void *jni_object(const char *cls);       /* one shared object per class name */
void *jni_new_string(const char *s);     /* a java/lang/String */

#endif
