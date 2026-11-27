#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

#include "fakejni.h"
#include "log.h"
#include "main.h"
#include "usercfg.h"
#include "tables/jni_stubs.inc"

#define JOBJ_MAGIC 0x4a4f424a

typedef struct {
	uint32_t magic;
	const char *cls;    /* class name; "java/lang/Class" for class objects */
	void *data;         /* string bytes, array elements, or a class object's name */
	int len;            /* string length or element count */
	int elem;           /* array element size */
} jobj_t;

/* Method and field IDs. */
typedef struct {
	const char *cls;
	char *name;
	char *sig;
	int is_static;
} jmember_t;

typedef union {
	uint8_t z;
	int8_t b;
	uint16_t c;
	int16_t s;
	int32_t i;
	int64_t j;
	float f;
	double d;
	void *l;
} jval_t;

#define ENV_SLOTS 233
#define VM_SLOTS 8

static void *env_table[ENV_SLOTS];
static void *vm_table[VM_SLOTS];
static void *vm_ptr;      /* JavaVM: points at vm_table */
static void *env_ptr;     /* JNIEnv: points at env_table */

/* Calls are logged until 4000 lines have been written. */
static int jni_log_on = 1;
static int jni_log_budget = 4000;
#define JLOG(...) do { \
	if (jni_log_on && jni_log_budget > 0) { \
		jni_log_budget--; \
		log_printf(__VA_ARGS__); \
	} \
} while (0)

static int jni_language;   /* getCurrentLanguage: 0 is English */

static int valid(const jobj_t *o) {
	return (uintptr_t)o > 0xfff && o->magic == JOBJ_MAGIC;
}

static const char *class_name(const jobj_t *o) {
	if (!valid(o))
		return "?";
	if (strcmp(o->cls, "java/lang/Class") == 0)
		return o->data;
	return o->cls;
}

static jobj_t *new_obj(const char *cls) {
	jobj_t *o = calloc(1, sizeof(*o));
	o->magic = JOBJ_MAGIC;
	o->cls = cls;
	return o;
}

static jobj_t *new_string(const char *s) {
	jobj_t *o = new_obj("java/lang/String");
	if (!s)
		s = "";
	o->len = strlen(s);
	o->data = strdup(s);
	return o;
}

static jobj_t *new_array(const char *cls, int n, int elem) {
	jobj_t *o = new_obj(cls);
	o->len = n;
	o->elem = elem;
	o->data = calloc(n ? n : 1, elem);
	return o;
}

/* ---- objects that stand for the activity, the window manager and so on ---- */

static char *named_cls[32];
static jobj_t *named_obj[32];

void *jni_object(const char *cls) {
	for (int i = 0; i < 32; i++) {
		if (!named_cls[i]) {
			named_cls[i] = strdup(cls);
			named_obj[i] = new_obj(named_cls[i]);
			return named_obj[i];
		}
		if (strcmp(named_cls[i], cls) == 0)
			return named_obj[i];
	}
	return new_obj(cls);
}

void *jni_new_string(const char *s) {
	return new_string(s);
}

/* ---- classes and members ---- */

static struct {
	char *name;
	jobj_t *obj;
} classes[64];

static void *jni_FindClass(void *env, const char *name) {
	(void)env;
	for (int i = 0; i < 64; i++) {
		if (!classes[i].name) {
			char *n = strdup(name);
			classes[i].name = n;
			jobj_t *o = new_obj("java/lang/Class");
			o->data = n;
			classes[i].obj = o;
			JLOG("[jni] FindClass(%s)", name);
			return o;
		}
		if (strcmp(classes[i].name, name) == 0)
			return classes[i].obj;
	}
	return NULL;
}

static void *jni_GetObjectClass(void *env, jobj_t *obj) {
	return jni_FindClass(env, class_name(obj));
}

static jmember_t *get_member(jobj_t *clazz, const char *name, const char *sig, int is_static) {
	jmember_t *m = calloc(1, sizeof(*m));
	m->cls = class_name(clazz);
	m->name = strdup(name ? name : "?");
	m->sig = strdup(sig ? sig : "?");
	m->is_static = is_static;
	JLOG("[jni] Get%sMethodID(%s.%s %s)", is_static ? "Static" : "", m->cls, m->name, m->sig);
	return m;
}

static void *jni_GetMethodID(void *env, jobj_t *c, const char *name, const char *sig) {
	(void)env;
	return get_member(c, name, sig, 0);
}

static void *jni_GetStaticMethodID(void *env, jobj_t *c, const char *name, const char *sig) {
	(void)env;
	return get_member(c, name, sig, 1);
}

static void *jni_GetFieldID(void *env, jobj_t *c, const char *name, const char *sig) {
	(void)env;
	return get_member(c, name, sig, 0);
}

static void *jni_GetStaticFieldID(void *env, jobj_t *c, const char *name, const char *sig) {
	(void)env;
	return get_member(c, name, sig, 1);
}

/* ---- method calls ---- */

static const char *string_arg(va_list ap) {
	jobj_t *s = va_arg(ap, jobj_t *);
	if (!valid(s) || !s->data)
		return "null";
	return s->data;
}

static const char *const ignored_methods[] = {
	"showCSCorruptPopup", "showWindow", "openGameServiceFragment", "SynchCloudSave", "WriteCloudSave",
	"WriteMultiFileCloudSave", "SetScreenLockTimeoutEnabled", "SetHighResolution",
};

static jval_t call_method(const jmember_t *m, va_list ap) {
	const char *name = m ? m->name : "?";
	int r = 0;
	if (!strcmp(name, "getCurrentLanguage")) {
		r = jni_language;
	} else if (!strcmp(name, "IsTV")) {
		r = 0;
	} else if (!strcmp(name, "IsPhone") || !strcmp(name, "HasTouchScreen")) {
		r = 1;
	} else if (!strcmp(name, "isAmazon")) {
		r = 0;
	} else if (!strcmp(name, "GetHighResolution")) {
		r = 1;
	} else if (!strcmp(name, "GetScreenHeightPixel")) {
		r = g_screen_h;
	} else if (!strcmp(name, "GetScreenWidthPixel")) {
		r = g_screen_w;
	} else if (!strcmp(name, "GetScreenHeightInch")) {
		r = 0x401e147b;     /* 2.47f */
	} else if (!strcmp(name, "GetScreenWidthInch")) {
		r = 0x408b3333;     /* 4.35f */
	} else if (!strcmp(name, "checkAchievement")) {
		r = 0;
	} else if (!strcmp(name, "unlockAchievement") || !strcmp(name, "AspyrAnalyticsTrackScreen") ||
	           !strcmp(name, "launchURL")) {
		log_printf("[java] %s(%s)", name, string_arg(ap));
	} else if (!strcmp(name, "submitScore")) {
		log_printf("[java] submitScore(%s)", string_arg(ap));
	} else if (!strcmp(name, "showQuitPopup")) {
		log_printf("[java] showQuitPopup -> confirming quit");
		main_quit_async();
	} else if (!strcmp(name, "showFatalQuitPopup")) {
		log_printf("[java] showFatalQuitPopup -> the game hit a fatal error");
		main_fatal_data();
	} else {
		int ignored = 0;
		for (unsigned i = 0; i < sizeof(ignored_methods) / sizeof(ignored_methods[0]); i++)
			if (!strcmp(name, ignored_methods[i]))
				ignored = 1;
		if (ignored)
			log_printf("[java] %s (ignored)", name);
		else if (!strcmp(name, "getContext"))
			r = (int)jni_object("com/aspyr/jadeempire/JADEEMPIRE");
		else if (!strcmp(name, "getWindowManager"))
			r = (int)jni_object("android/view/WindowManager");
		else if (!strcmp(name, "getDefaultDisplay"))
			r = (int)jni_object("android/view/Display");
		else if (!strcmp(name, "getMetrics"))
			r = 0;
		else if (!strcmp(name, "getAssets"))
			r = (int)jni_object("android/content/res/AssetManager");
		else if (!strcmp(name, "getResources"))
			r = (int)jni_object("android/content/res/Resources");
		else
			log_printf("[jni] call to unemulated method %s.%s %s -> 0", m ? m->cls : "?", name, m ? m->sig : "?");
	}
	JLOG("[jni] call %s -> 0x%x", name, r);
	jval_t v;
	v.j = 0;
	v.i = r;
	return v;
}

#define CALL_FUNCS(Type, ctype, field) \
	static ctype jni_Call##Type##Method(void *env, void *obj, jmember_t *m, ...) { \
		(void)env; (void)obj; \
		va_list ap; \
		va_start(ap, m); \
		jval_t v = call_method(m, ap); \
		va_end(ap); \
		return v.field; \
	} \
	static ctype jni_Call##Type##MethodV(void *env, void *obj, jmember_t *m, va_list ap) { \
		(void)env; (void)obj; \
		return call_method(m, ap).field; \
	} \
	static ctype jni_CallStatic##Type##Method(void *env, void *cls, jmember_t *m, ...) { \
		(void)env; (void)cls; \
		va_list ap; \
		va_start(ap, m); \
		jval_t v = call_method(m, ap); \
		va_end(ap); \
		return v.field; \
	} \
	static ctype jni_CallStatic##Type##MethodV(void *env, void *cls, jmember_t *m, va_list ap) { \
		(void)env; (void)cls; \
		return call_method(m, ap).field; \
	}

CALL_FUNCS(Object, void *, l)
CALL_FUNCS(Boolean, uint8_t, z)
CALL_FUNCS(Byte, int8_t, b)
CALL_FUNCS(Char, uint16_t, c)
CALL_FUNCS(Short, int16_t, s)
CALL_FUNCS(Int, int32_t, i)
CALL_FUNCS(Long, int64_t, j)
CALL_FUNCS(Float, float, f)
CALL_FUNCS(Double, double, d)

static void jni_CallVoidMethod(void *env, void *obj, jmember_t *m, ...) {
	(void)env; (void)obj;
	va_list ap;
	va_start(ap, m);
	call_method(m, ap);
	va_end(ap);
}

static void jni_CallVoidMethodV(void *env, void *obj, jmember_t *m, va_list ap) {
	(void)env; (void)obj;
	call_method(m, ap);
}

static void jni_CallStaticVoidMethod(void *env, void *cls, jmember_t *m, ...) {
	(void)env; (void)cls;
	va_list ap;
	va_start(ap, m);
	call_method(m, ap);
	va_end(ap);
}

static void jni_CallStaticVoidMethodV(void *env, void *cls, jmember_t *m, va_list ap) {
	(void)env; (void)cls;
	call_method(m, ap);
}

/* ---- fields: what DisplayMetrics and Build report ---- */

static int jni_GetIntField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	const char *name = f ? f->name : "?";
	int r;
	if (f && !strcmp(name, "widthPixels"))
		r = g_screen_w;
	else if (f && !strcmp(name, "heightPixels"))
		r = g_screen_h;
	else if (f && !strcmp(name, "densityDpi"))
		r = 220;
	else if (!strcmp(name, "SDK_INT"))
		r = 19;
	else
		r = 0;
	JLOG("[jni] GetIntField(%s) -> %d", name, r);
	return r;
}

static int jni_GetStaticIntField(void *env, void *cls, jmember_t *f) {
	(void)cls;
	return jni_GetIntField(env, NULL, f);
}

static float jni_GetFloatField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	const char *name = f ? f->name : "?";
	float r;
	if (f && (!strcmp(name, "xdpi") || !strcmp(name, "ydpi")))
		r = 220.0f;
	else if (f && !strcmp(name, "density"))
		r = 1.5f;
	else if (!strcmp(name, "scaledDensity"))
		r = 1.5f;
	else
		r = 1.0f;
	JLOG("[jni] GetFloatField(%s) -> %d/100", name, (int)(r * 100.0f));
	return r;
}

static void *jni_GetStaticObjectField(void *env, void *cls, jmember_t *f) {
	(void)env; (void)cls;
	const char *name = f ? f->name : "?";
	const char *s;
	if (f && (!strcmp(name, "MANUFACTURER") || !strcmp(name, "BRAND")))
		s = "Sony";
	else if (f && !strcmp(name, "MODEL"))
		s = "PlayStation Vita";
	else if (!strcmp(name, "DISPLAY"))
		s = "PSVita";
	else if (!strcmp(name, "DEVICE") || !strcmp(name, "PRODUCT"))
		s = "vita";
	else {
		JLOG("[jni] GetStaticObjectField(%s) -> %s", name, "null");
		return NULL;
	}
	JLOG("[jni] GetStaticObjectField(%s) -> %s", name, s);
	return new_string(s);
}

static void *jni_GetObjectField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	JLOG("[jni] GetObjectField(%s) -> null", f ? f->name : "?");
	return NULL;
}

static int jni_GetBooleanField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	JLOG("[jni] GetBooleanField(%s) -> 0", f ? f->name : "?");
	return 0;
}

static int64_t jni_GetLongField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	JLOG("[jni] GetLongField(%s) -> 0", f ? f->name : "?");
	return 0;
}

/* Every Set[Static]<Type>Field: the value is dropped. */
static void jni_SetField(void *env, void *obj, jmember_t *f) {
	(void)env; (void)obj;
	JLOG("[jni] Set*Field(%s) ignored", f ? f->name : "?");
}

/* ---- strings ---- */

static void *jni_NewStringUTF(void *env, const char *s) {
	(void)env;
	return new_string(s);
}

/* UTF-16 in, 8-bit out: anything outside ASCII becomes '?'. */
static void *jni_NewString(void *env, const uint16_t *chars, int len) {
	(void)env;
	char *tmp = malloc(len + 1);
	for (int i = 0; i < len; i++)
		tmp[i] = chars[i] > 0x7f ? '?' : (char)chars[i];
	tmp[len] = 0;
	jobj_t *o = new_string(tmp);
	free(tmp);
	return o;
}

static int jni_GetStringLength(void *env, jobj_t *s) {
	(void)env;
	return valid(s) ? s->len : 0;
}

static uint16_t *jni_GetStringChars(void *env, jobj_t *s, uint8_t *is_copy) {
	(void)env;
	if (is_copy)
		*is_copy = 1;
	if (!valid(s)) {
		uint16_t *r = malloc(2);
		*r = 0;
		return r;
	}
	int n = s->len;
	uint16_t *r = malloc((n + 1) * 2);
	for (int i = 0; i < n; i++)
		r[i] = ((uint8_t *)s->data)[i];
	r[n] = 0;
	return r;
}

static void jni_ReleaseStringChars(void *env, jobj_t *s, uint16_t *chars) {
	(void)env; (void)s;
	free(chars);
}

static int jni_GetStringUTFLength(void *env, jobj_t *s) {
	(void)env;
	return valid(s) ? s->len : 0;
}

static const char *jni_GetStringUTFChars(void *env, jobj_t *s, uint8_t *is_copy) {
	(void)env;
	if (is_copy)
		*is_copy = 0;
	if (valid(s))
		return s->data ? s->data : "";
	return "";
}

static void jni_ReleaseStringUTFChars(void) {
}

static void jni_GetStringUTFRegion(void *env, jobj_t *s, int start, int len, char *buf) {
	(void)env;
	if (valid(s) && s->data) {
		memcpy(buf, (char *)s->data + start, len);
		buf[len] = 0;
	}
}

/* ---- arrays ---- */

static void *jni_NewObjectArray(void *env, int n, void *cls, void *init) {
	(void)env; (void)cls; (void)init;
	return new_array("[L", n, 4);
}

static void *jni_NewByteArray(void *env, int n) {
	(void)env;
	return new_array("[B", n, 1);
}

static void *jni_NewIntArray(void *env, int n) {
	(void)env;
	return new_array("[I", n, 4);
}

static void *jni_NewFloatArray(void *env, int n) {
	(void)env;
	return new_array("[F", n, 4);
}

static int jni_GetArrayLength(void *env, jobj_t *a) {
	(void)env;
	return valid(a) ? a->len : 0;
}

static void *jni_GetObjectArrayElement(void *env, jobj_t *a, int i) {
	(void)env;
	return valid(a) ? ((void **)a->data)[i] : NULL;
}

static void jni_SetObjectArrayElement(void *env, jobj_t *a, int i, void *v) {
	(void)env;
	if (valid(a))
		((void **)a->data)[i] = v;
}

/* Get<Type>ArrayElements and GetPrimitiveArrayCritical: the array itself. */
static void *jni_GetArrayElements(void *env, jobj_t *a, uint8_t *is_copy) {
	(void)env;
	if (is_copy)
		*is_copy = 0;
	return valid(a) ? a->data : NULL;
}

static void jni_ReleaseArrayElements(void) {
}

static void jni_GetArrayRegion(void *env, jobj_t *a, int start, int len, void *buf) {
	(void)env;
	if (valid(a))
		memcpy(buf, (char *)a->data + a->elem * start, a->elem * len);
}

static void jni_SetArrayRegion(void *env, jobj_t *a, int start, int len, const void *buf) {
	(void)env;
	if (valid(a))
		memcpy((char *)a->data + a->elem * start, buf, a->elem * len);
}

/* ---- everything else ---- */

static int jni_GetVersion(void) {
	return 0x10006;
}

static void *jni_NewRef(void *env, void *obj) {
	(void)env;
	return obj;
}

static void jni_DeleteRef(void) {
}

static int jni_IsSameObject(void *env, void *a, void *b) {
	(void)env;
	return a == b;
}

static int jni_IsInstanceOf(void) {
	return 1;
}

static int jni_return0(void) {
	return 0;
}

static void jni_nothing(void) {
}

static void *jni_PopLocalFrame(void *env, void *result) {
	(void)env;
	return result;
}

static int jni_GetObjectRefType(void) {
	return 1;
}

static int jni_GetJavaVM(void *env, void **vm) {
	(void)env;
	*vm = &vm_ptr;
	return 0;
}

static int jni_ThrowNew(void *env, jobj_t *cls, const char *msg) {
	(void)env;
	log_printf("[jni] ThrowNew(%s: %s)", class_name(cls), msg ? msg : "");
	return 0;
}

static void jni_FatalError(void *env, const char *msg) {
	(void)env;
	log_fatal("JNI FatalError: %s", msg ? msg : "");
}

static int jni_RegisterNatives(void *env, jobj_t *cls, const void *methods, int n) {
	(void)env; (void)methods;
	log_printf("[jni] RegisterNatives(%s, %d)", class_name(cls), n);
	return 0;
}

static void *jni_NewObjectV(void *env, jobj_t *cls, jmember_t *m, va_list ap) {
	(void)env; (void)m; (void)ap;
	const char *name = class_name(cls);
	JLOG("[jni] NewObject(%s)", name);
	return new_obj(name);
}

static void *jni_NewObject(void *env, jobj_t *cls, jmember_t *m, ...) {
	(void)env; (void)m;
	const char *name = class_name(cls);
	JLOG("[jni] NewObject(%s)", name);
	return new_obj(name);
}

/* ---- the slots nobody implemented ---- */

#define X(slot, name) \
	static int jni_stub_##name(void) { \
		log_printf("[jni] UNIMPLEMENTED JNIEnv::%s (slot %d) called from %p -> 0", #name, slot, \
		           __builtin_return_address(0)); \
		return 0; \
	}
JNI_STUB_SLOTS(X)
#undef X

/* ---- JavaVM ---- */

static int vm_GetEnv(void *vm, void **env, int version) {
	(void)vm; (void)version;
	*env = &env_ptr;
	return 0;
}

static int vm_AttachCurrentThread(void *vm, void **env, void *args) {
	(void)vm; (void)args;
	*env = &env_ptr;
	return 0;
}

/* ---- the table ---- */

typedef struct {
	int slot;
	void *fn;
} slot_t;

static const slot_t env_slots[] = {
	{ 4, jni_GetVersion },
	{ 6, jni_FindClass },
	{ 14, jni_ThrowNew },
	{ 15, jni_return0 },              /* ExceptionOccurred */
	{ 16, jni_nothing },              /* ExceptionDescribe */
	{ 17, jni_nothing },              /* ExceptionClear */
	{ 18, jni_FatalError },
	{ 19, jni_return0 },              /* PushLocalFrame */
	{ 20, jni_PopLocalFrame },
	{ 21, jni_NewRef },               /* NewGlobalRef */
	{ 22, jni_DeleteRef },            /* DeleteGlobalRef */
	{ 23, jni_DeleteRef },            /* DeleteLocalRef */
	{ 24, jni_IsSameObject },
	{ 25, jni_NewRef },               /* NewLocalRef */
	{ 26, jni_return0 },              /* EnsureLocalCapacity */
	{ 28, jni_NewObject },
	{ 29, jni_NewObjectV },
	{ 31, jni_GetObjectClass },
	{ 32, jni_IsInstanceOf },
	{ 33, jni_GetMethodID },
	{ 34, jni_CallObjectMethod },
	{ 35, jni_CallObjectMethodV },
	{ 37, jni_CallBooleanMethod },
	{ 38, jni_CallBooleanMethodV },
	{ 40, jni_CallByteMethod },
	{ 41, jni_CallByteMethodV },
	{ 43, jni_CallCharMethod },
	{ 44, jni_CallCharMethodV },
	{ 46, jni_CallShortMethod },
	{ 47, jni_CallShortMethodV },
	{ 49, jni_CallIntMethod },
	{ 50, jni_CallIntMethodV },
	{ 52, jni_CallLongMethod },
	{ 53, jni_CallLongMethodV },
	{ 55, jni_CallFloatMethod },
	{ 56, jni_CallFloatMethodV },
	{ 58, jni_CallDoubleMethod },
	{ 59, jni_CallDoubleMethodV },
	{ 61, jni_CallVoidMethod },
	{ 62, jni_CallVoidMethodV },
	{ 94, jni_GetFieldID },
	{ 95, jni_GetObjectField },
	{ 96, jni_GetBooleanField },
	{ 100, jni_GetIntField },
	{ 101, jni_GetLongField },
	{ 102, jni_GetFloatField },
	{ 104, jni_SetField }, { 105, jni_SetField }, { 106, jni_SetField },
	{ 107, jni_SetField }, { 108, jni_SetField }, { 109, jni_SetField },
	{ 110, jni_SetField }, { 111, jni_SetField }, { 112, jni_SetField },
	{ 113, jni_GetStaticMethodID },
	{ 114, jni_CallStaticObjectMethod },
	{ 115, jni_CallStaticObjectMethodV },
	{ 117, jni_CallStaticBooleanMethod },
	{ 118, jni_CallStaticBooleanMethodV },
	{ 120, jni_CallStaticByteMethod },
	{ 121, jni_CallStaticByteMethodV },
	{ 123, jni_CallStaticCharMethod },
	{ 124, jni_CallStaticCharMethodV },
	{ 126, jni_CallStaticShortMethod },
	{ 127, jni_CallStaticShortMethodV },
	{ 129, jni_CallStaticIntMethod },
	{ 130, jni_CallStaticIntMethodV },
	{ 132, jni_CallStaticLongMethod },
	{ 133, jni_CallStaticLongMethodV },
	{ 135, jni_CallStaticFloatMethod },
	{ 136, jni_CallStaticFloatMethodV },
	{ 138, jni_CallStaticDoubleMethod },
	{ 139, jni_CallStaticDoubleMethodV },
	{ 141, jni_CallStaticVoidMethod },
	{ 142, jni_CallStaticVoidMethodV },
	{ 144, jni_GetStaticFieldID },
	{ 145, jni_GetStaticObjectField },
	{ 150, jni_GetStaticIntField },
	{ 154, jni_SetField }, { 155, jni_SetField }, { 156, jni_SetField },
	{ 157, jni_SetField }, { 158, jni_SetField }, { 159, jni_SetField },
	{ 160, jni_SetField }, { 161, jni_SetField }, { 162, jni_SetField },
	{ 163, jni_NewString },
	{ 164, jni_GetStringLength },
	{ 165, jni_GetStringChars },
	{ 166, jni_ReleaseStringChars },
	{ 167, jni_NewStringUTF },
	{ 168, jni_GetStringUTFLength },
	{ 169, jni_GetStringUTFChars },
	{ 170, jni_ReleaseStringUTFChars },
	{ 171, jni_GetArrayLength },
	{ 172, jni_NewObjectArray },
	{ 173, jni_GetObjectArrayElement },
	{ 174, jni_SetObjectArrayElement },
	{ 176, jni_NewByteArray },
	{ 179, jni_NewIntArray },
	{ 181, jni_NewFloatArray },
	{ 183, jni_GetArrayElements }, { 184, jni_GetArrayElements }, { 185, jni_GetArrayElements },
	{ 186, jni_GetArrayElements }, { 187, jni_GetArrayElements }, { 188, jni_GetArrayElements },
	{ 189, jni_GetArrayElements }, { 190, jni_GetArrayElements },
	{ 191, jni_ReleaseArrayElements }, { 192, jni_ReleaseArrayElements }, { 193, jni_ReleaseArrayElements },
	{ 194, jni_ReleaseArrayElements }, { 195, jni_ReleaseArrayElements }, { 196, jni_ReleaseArrayElements },
	{ 197, jni_ReleaseArrayElements }, { 198, jni_ReleaseArrayElements },
	{ 199, jni_GetArrayRegion }, { 200, jni_GetArrayRegion }, { 201, jni_GetArrayRegion },
	{ 202, jni_GetArrayRegion }, { 203, jni_GetArrayRegion }, { 204, jni_GetArrayRegion },
	{ 205, jni_GetArrayRegion }, { 206, jni_GetArrayRegion },
	{ 207, jni_SetArrayRegion }, { 208, jni_SetArrayRegion }, { 209, jni_SetArrayRegion },
	{ 210, jni_SetArrayRegion }, { 211, jni_SetArrayRegion }, { 212, jni_SetArrayRegion },
	{ 213, jni_SetArrayRegion }, { 214, jni_SetArrayRegion },
	{ 215, jni_RegisterNatives },
	{ 217, jni_return0 },             /* MonitorEnter */
	{ 218, jni_return0 },             /* MonitorExit */
	{ 219, jni_GetJavaVM },
	{ 221, jni_GetStringUTFRegion },
	{ 222, jni_GetArrayElements },    /* GetPrimitiveArrayCritical */
	{ 223, jni_ReleaseArrayElements },/* ReleasePrimitiveArrayCritical */
	{ 226, jni_NewRef },              /* NewWeakGlobalRef */
	{ 227, jni_DeleteRef },           /* DeleteWeakGlobalRef */
	{ 228, jni_return0 },             /* ExceptionCheck */
	{ 232, jni_GetObjectRefType },
};

void jni_init(void) {
#define X(slot, name) env_table[slot] = (void *)jni_stub_##name;
	JNI_STUB_SLOTS(X)
#undef X
	for (unsigned i = 0; i < sizeof(env_slots) / sizeof(env_slots[0]); i++)
		env_table[env_slots[i].slot] = env_slots[i].fn;

	vm_table[0] = vm_table[1] = vm_table[2] = (void *)jni_stub_reserved0;
	vm_table[3] = (void *)jni_return0;              /* DestroyJavaVM */
	vm_table[4] = (void *)vm_AttachCurrentThread;
	vm_table[5] = (void *)jni_return0;              /* DetachCurrentThread */
	vm_table[6] = (void *)vm_GetEnv;
	vm_table[7] = (void *)vm_AttachCurrentThread;   /* AttachCurrentThreadAsDaemon */

	env_ptr = env_table;
	vm_ptr = vm_table;
	log_printf("[jni] fake JNIEnv at %p, JavaVM at %p", (void *)&env_ptr, (void *)&vm_ptr);
}

void *jni_env(void) {
	return &env_ptr;
}

void *jni_vm(void) {
	return &vm_ptr;
}
