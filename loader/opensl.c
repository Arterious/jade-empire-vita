#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bionic.h"
#include "log.h"
#include "opensl.h"
#include "plat.h"
#include "so_util.h"

#define SL_RESULT_SUCCESS            0
#define SL_RESULT_PARAMETER_INVALID  2
#define SL_RESULT_BUFFER_INSUFFICIENT 7
#define SL_RESULT_FEATURE_UNSUPPORTED 12

#define SL_OBJECT_STATE_REALIZED     2
#define SL_PLAYSTATE_STOPPED         1
#define SL_PLAYSTATE_PLAYING         3
#define SL_DATAFORMAT_PCM            2

#define QUEUE_SIZE 16

typedef enum { KIND_ENGINE = 0, KIND_OUTPUTMIX = 1, KIND_PLAYER = 2 } sl_kind_t;

typedef void (*sl_queue_callback_t)(void *queue_itf, void *context);

typedef struct {
	const void *data;
	uint32_t size;
} sl_buffer_t;

typedef struct sl_object {
	const void *itf_object;                      /* SLObjectItf */
	const void *itf_engine;
	const void *itf_play;
	const void *itf_queue;                       /* SLAndroidSimpleBufferQueueItf / SLBufferQueueItf */
	const void *itf_volume;
	int kind;
	int realized;
	int rate;                                    /* source rate in Hz */
	int channels;
	int bits;
	int play_state;
	sl_queue_callback_t callback;
	void *callback_context;
	sl_buffer_t queue[QUEUE_SIZE];
	int head;
	int count;                                   /* buffers waiting */
	int played;                                  /* buffers finished since creation */
	plat_mutex_t lock;                           /* guards head, count, played */
	int port;                                    /* audio port, negative when none */
	int port_rate;                               /* rate of the port */
	volatile int stop;                           /* asks the thread to leave */
	short volume_level;                          /* millibel */
	short pad;
	int mute;
	int id;
} sl_object_t;

#define OBJ_FROM_ITF(self, off) ((sl_object_t *)((char *)(self) - (off)))
#define OBJ_FROM_OBJECT(self)   OBJ_FROM_ITF(self, offsetof(sl_object_t, itf_object))
#define OBJ_FROM_ENGINE(self)   OBJ_FROM_ITF(self, offsetof(sl_object_t, itf_engine))
#define OBJ_FROM_PLAY(self)     OBJ_FROM_ITF(self, offsetof(sl_object_t, itf_play))
#define OBJ_FROM_QUEUE(self)    OBJ_FROM_ITF(self, offsetof(sl_object_t, itf_queue))
#define OBJ_FROM_VOLUME(self)   OBJ_FROM_ITF(self, offsetof(sl_object_t, itf_volume))

/* ---- interface ids: the game links against these data symbols ---- */

typedef struct {
	uint32_t id[4];
} sl_iid_t;

static const sl_iid_t iid_engine       = { { 1, 0, 0, 0 } };
static const sl_iid_t iid_play         = { { 2, 0, 0, 0 } };
static const sl_iid_t iid_android_bq   = { { 5, 0, 0, 0 } };
static const sl_iid_t iid_bufferqueue  = { { 3, 0, 0, 0 } };
static const sl_iid_t iid_volume       = { { 4, 0, 0, 0 } };
static const sl_iid_t iid_outputmix    = { { 6, 0, 0, 0 } };

const void *je_SL_IID_ENGINE = &iid_engine;
const void *je_SL_IID_PLAY = &iid_play;
const void *je_SL_IID_BUFFERQUEUE = &iid_bufferqueue;
const void *je_SL_IID_VOLUME = &iid_volume;
const void *je_SL_IID_ANDROIDSIMPLEBUFFERQUEUE = &iid_android_bq;
const void *je_SL_IID_OUTPUTMIX = &iid_outputmix;

static const char *iid_name(const void *iid) {
	if (iid == &iid_engine)
		return "ENGINE";
	if (iid == &iid_play)
		return "PLAY";
	if (iid == &iid_bufferqueue)
		return "BUFFERQUEUE";
	if (iid == &iid_volume)
		return "VOLUME";
	if (iid == &iid_android_bq)
		return "ANDROIDSIMPLEBUFFERQUEUE";
	if (iid == &iid_outputmix)
		return "OUTPUTMIX";
	return "unknown";
}

/* ---- state shared by all players ---- */

static int paused;                               /* the player threads output nothing */
static unsigned enqueue_logged;
static unsigned state_logged;
static int next_player_id;

void opensl_set_paused(int value) {
	paused = value;
}

/* ---- the buffer queue ---- */

static int queue_clear(void *self) {
	sl_object_t *o = OBJ_FROM_QUEUE(self);
	plat_mutex_lock(&o->lock);
	o->count = 0;
	o->head = 0;
	plat_mutex_unlock(&o->lock);
	return SL_RESULT_SUCCESS;
}

static int queue_enqueue(void *self, const void *data, uint32_t size) {
	sl_object_t *o = OBJ_FROM_QUEUE(self);
	plat_mutex_lock(&o->lock);
	if (o->count >= QUEUE_SIZE) {
		plat_mutex_unlock(&o->lock);
		return SL_RESULT_BUFFER_INSUFFICIENT;
	}
	int slot = (o->head + o->count) % QUEUE_SIZE;
	o->queue[slot].data = data;
	o->queue[slot].size = size;
	o->count++;
	plat_mutex_unlock(&o->lock);
	if (enqueue_logged++ < 5 || (enqueue_logged - 1) % 1024 == 0)
		log_printf("[sl] player %d Enqueue(%u bytes)", o->id, size);
	return SL_RESULT_SUCCESS;
}

static int queue_get_state(void *self, uint32_t *state) {
	sl_object_t *o = OBJ_FROM_QUEUE(self);
	state[0] = o->count;
	state[1] = o->played;
	return SL_RESULT_SUCCESS;
}

static int queue_register_callback(void *self, sl_queue_callback_t cb, void *context) {
	sl_object_t *o = OBJ_FROM_QUEUE(self);
	o->callback = cb;
	o->callback_context = context;
	log_printf("[sl] player %d buffer-queue callback %p", o->id, (void *)cb);
	return SL_RESULT_SUCCESS;
}

/* ---- the player thread ---- */

/* Feeds the audio port with the queued buffers, resampled to the port's rate
 * with a 16.16 step (nearest sample), and silence when nothing is queued. */
static void player_thread(void *arg) {
	sl_object_t *o = arg;
	int grain = plat_audio_grain();
	int16_t (*out)[2] = malloc(grain * 4);

	uint32_t src_rate = o->rate;
	uint32_t dst_rate = o->port_rate ? (uint32_t)o->port_rate : src_rate;
	log_printf("[sl] player %d thread: %d Hz -> port %d at %d Hz, %d ch, %d bit",
	           o->id, o->rate, o->port, o->port_rate, o->channels, o->bits);

	if (!o->stop) {
		uint32_t step = (uint32_t)(((uint64_t)src_rate << 16) / dst_rate);
		uint32_t frac = 0;                       /* 16.16 fraction of the source position */
		uint32_t pos = 0;                        /* source frame in the current buffer */
		int fill = 0;                            /* frames written to `out` */

		do {
			while (o->play_state != SL_PLAYSTATE_PLAYING || paused || o->port < 0) {
				plat_sleep_us(5000);
				if (o->stop)
					goto done;
			}

			plat_mutex_lock(&o->lock);
			if (o->count == 0) {
				plat_mutex_unlock(&o->lock);
				memset(&out[fill], 0, (grain - fill) * 4);
				plat_audio_output(o->port, out);
				fill = 0;
				continue;
			}
			const int16_t *src = o->queue[o->head].data;
			uint32_t size = o->queue[o->head].size;
			plat_mutex_unlock(&o->lock);

			int channels = o->channels;
			uint32_t frames = size / (channels * 2);
			while (fill < grain && pos < frames) {
				const int16_t *frame = src + pos * channels;
				frac += step;
				pos += frac >> 16;
				frac &= 0xffff;
				out[fill][0] = frame[0];
				out[fill][1] = channels == 2 ? frame[1] : frame[0];
				fill++;
			}

			if (pos >= frames) {
				/* The buffer is used up: pop it and tell the game. */
				plat_mutex_lock(&o->lock);
				if (o->count != 0) {
					o->head = (o->head + 1) % QUEUE_SIZE;
					o->count--;
					o->played++;
				}
				plat_mutex_unlock(&o->lock);
				if (o->callback)
					o->callback(&o->itf_queue, o->callback_context);
				pos = 0;
			}
			if (fill == grain) {
				fill = 0;
				plat_audio_output(o->port, out);
			}
		} while (!o->stop);
	}
done:
	if (o->port >= 0)
		plat_audio_close(o->port);
	free(out);
	log_printf("[sl] player %d thread exit", o->id);
}

/* ---- the play interface ---- */

static int play_set_state(void *self, uint32_t state) {
	sl_object_t *o = OBJ_FROM_PLAY(self);
	if ((int)state_logged < 20 || (state_logged & 0x3ff) == 0)
		log_printf("[sl] player %d SetPlayState(%u)", o->id, state);
	state_logged++;
	o->play_state = state;
	if (state == SL_PLAYSTATE_STOPPED) {
		/* Stopping rewinds: the queue is emptied (the played count stays). */
		plat_mutex_lock(&o->lock);
		o->count = 0;
		o->head = 0;
		plat_mutex_unlock(&o->lock);
	}
	return SL_RESULT_SUCCESS;
}

static int play_get_state(void *self, uint32_t *state) {
	*state = OBJ_FROM_PLAY(self)->play_state;
	return SL_RESULT_SUCCESS;
}

static int play_get_duration(void *self, uint32_t *duration) {
	(void)self;
	*duration = 0xffffffff;                      /* SL_TIME_UNKNOWN */
	return SL_RESULT_SUCCESS;
}

static void play_get_position(void *self, uint32_t *position) {
	(void)self;
	*position = 0;
}

static int sl_ok(void) {
	return SL_RESULT_SUCCESS;
}

static void sl_get_zero32(void *self, uint32_t *value) {
	(void)self;
	*value = 0;
}

static void sl_get_zero16(void *self, int16_t *value) {
	(void)self;
	*value = 0;
}

/* ---- the volume interface ---- */

/* Millibel to a linear gain: 10^(mB / 2000). */
static void apply_volume(sl_object_t *o) {
	float gain = 0.0f;
	if (!o->mute)
		gain = powf(10.0f, o->volume_level / 2000.0f);
	plat_audio_volume(o->port, gain);
}

static int volume_set_level(void *self, int16_t level) {
	sl_object_t *o = OBJ_FROM_VOLUME(self);
	o->volume_level = level;
	apply_volume(o);
	return SL_RESULT_SUCCESS;
}

static int volume_get_level(void *self, int16_t *level) {
	*level = OBJ_FROM_VOLUME(self)->volume_level;
	return SL_RESULT_SUCCESS;
}

static int volume_set_mute(void *self, int mute) {
	sl_object_t *o = OBJ_FROM_VOLUME(self);
	o->mute = mute;
	apply_volume(o);
	return SL_RESULT_SUCCESS;
}

static int volume_get_mute(void *self, uint32_t *mute) {
	*mute = OBJ_FROM_VOLUME(self)->mute;
	return SL_RESULT_SUCCESS;
}

/* ---- the object interface ---- */

static int object_realize(void *self, int async) {
	(void)async;
	OBJ_FROM_OBJECT(self)->realized = 1;
	return SL_RESULT_SUCCESS;
}

static int object_get_state(void *self, uint32_t *state) {
	(void)self;
	*state = SL_OBJECT_STATE_REALIZED;
	return SL_RESULT_SUCCESS;
}

static void object_abort(void *self) {
	(void)self;
}

static void object_get_priority(void *self, int *priority, int *preemptable) {
	(void)self;
	*priority = 0;
	*preemptable = 0;
}

static int object_get_interface(void *self, const void *iid, void **itf) {
	sl_object_t *o = OBJ_FROM_OBJECT(self);
	int kind = o->kind;
	void *found = NULL;

	if (iid == &iid_engine) {
		if (kind == KIND_ENGINE)
			found = &o->itf_engine;
	} else if (iid == &iid_play) {
		if (kind == KIND_PLAYER)
			found = &o->itf_play;
	} else if (iid == &iid_bufferqueue || iid == &iid_android_bq) {
		if (kind == KIND_PLAYER)
			found = &o->itf_queue;
	} else if (iid == &iid_volume) {
		if (kind == KIND_PLAYER)
			found = &o->itf_volume;
	}
	if (found) {
		*itf = found;
		return SL_RESULT_SUCCESS;
	}
	log_printf("[sl] GetInterface(%s) on object kind %d: unsupported", iid_name(iid), kind);
	*itf = NULL;
	return SL_RESULT_FEATURE_UNSUPPORTED;
}

static void object_destroy(void *self) {
	sl_object_t *o = OBJ_FROM_OBJECT(self);
	log_printf("[sl] destroy object kind %d (player %d)", o->kind, o->id);
	if (o->kind != KIND_PLAYER) {
		free(o);
		return;
	}
	/* A player is not freed: its thread may still run for a moment. */
	o->stop = 1;
	plat_sleep_us(50000);
}

/* ---- function tables ---- */

static const void *object_itf_table[] = {
	object_realize,          /* Realize */
	sl_ok,                   /* Resume */
	object_get_state,        /* GetState */
	object_get_interface,    /* GetInterface */
	sl_ok,                   /* RegisterCallback */
	object_abort,            /* AbortAsyncOperation */
	object_destroy,          /* Destroy */
	sl_ok,                   /* SetPriority */
	object_get_priority,     /* GetPriority */
	sl_ok,                   /* SetLossOfControlInterfaces */
};

static const void *play_itf_table[] = {
	play_set_state,          /* SetPlayState */
	play_get_state,          /* GetPlayState */
	play_get_duration,       /* GetDuration */
	play_get_position,       /* GetPosition */
	sl_ok,                   /* RegisterCallback */
	sl_ok,                   /* SetCallbackEventsMask */
	sl_get_zero32,           /* GetCallbackEventsMask */
	sl_ok,                   /* SetMarkerPosition */
	sl_ok,                   /* ClearMarkerPosition */
	sl_get_zero32,           /* GetMarkerPosition */
	sl_ok,                   /* SetPositionUpdatePeriod */
	sl_get_zero32,           /* GetPositionUpdatePeriod */
};

static const void *queue_itf_table[] = {
	queue_enqueue,
	queue_clear,
	queue_get_state,
	queue_register_callback,
};

static const void *volume_itf_table[] = {
	volume_set_level,        /* SetVolumeLevel */
	volume_get_level,        /* GetVolumeLevel */
	sl_get_zero16,           /* GetMaxVolumeLevel */
	volume_set_mute,         /* SetMute */
	volume_get_mute,         /* GetMute */
	sl_ok,                   /* EnableStereoPosition */
	sl_get_zero32,           /* IsEnabledStereoPosition */
	sl_ok,                   /* SetStereoPosition */
	sl_get_zero16,           /* GetStereoPosition */
};

/* ---- the engine ---- */

static int engine_unsupported(void) {
	log_printf("[sl] unsupported engine call");
	return SL_RESULT_FEATURE_UNSUPPORTED;
}

static int engine_create_output_mix(void *self, void **mix, uint32_t n, const void **ids, const uint32_t *req) {
	(void)self; (void)n; (void)ids; (void)req;
	sl_object_t *o = calloc(1, sizeof(*o));
	o->itf_object = object_itf_table;
	o->kind = KIND_OUTPUTMIX;
	*mix = o;
	log_printf("[sl] CreateOutputMix");
	return SL_RESULT_SUCCESS;
}

/* source: { locator, format }; sink is ignored. */
static int engine_create_audio_player(void *self, void **player, const uint32_t *const *source,
                                      const void *sink, uint32_t n, const void **ids, const uint32_t *req) {
	(void)self; (void)sink; (void)req;
	uint32_t locator_type = 0, format_type = 0;
	const uint32_t *locator = NULL, *format = NULL;

	if (source) {
		locator = source[0];
		format = source[1];
		if (locator)
			locator_type = locator[0];
		if (format)
			format_type = format[0];
	}
	if (!locator || !format || format_type != SL_DATAFORMAT_PCM) {
		log_printf("[sl] CreateAudioPlayer: unsupported source (loc %u fmt %u)", locator_type, format_type);
		return SL_RESULT_PARAMETER_INVALID;
	}

	/* PCM format: { type, channels, samplesPerSec (milliHz), bitsPerSample } */
	sl_object_t *o = calloc(1, sizeof(*o));
	o->kind = KIND_PLAYER;
	o->channels = format[1];
	o->rate = format[2] / 1000;
	o->bits = format[3];
	o->id = next_player_id++;
	o->itf_object = object_itf_table;
	o->itf_play = play_itf_table;
	o->itf_queue = queue_itf_table;
	o->itf_volume = volume_itf_table;
	o->play_state = SL_PLAYSTATE_STOPPED;
	plat_mutex_init(&o->lock, "je_slplayer");

	for (uint32_t i = 0; i < n; i++)
		log_printf("[sl]   wants interface %s", iid_name(ids[i]));
	log_printf("[sl] CreateAudioPlayer #%d: loc 0x%x (%u buffers), %d Hz, %d ch, %d bit",
	           o->id, locator[0], locator[1], o->rate, o->channels, o->bits);
	if (o->bits != 16) {
		log_printf("[sl] only 16-bit PCM is supported");
		return SL_RESULT_PARAMETER_INVALID;
	}

	o->port = plat_audio_open(o->rate, &o->port_rate);
	if (o->port < 0)
		log_printf("[sl] no audio port for player %d, it will be silent", o->id);
	*player = o;
	plat_thread_start("je_slplayer", player_thread, o, 0x80000, 1);
	return SL_RESULT_SUCCESS;
}

static const void *engine_itf_table[] = {
	engine_unsupported,                  /* CreateLEDDevice */
	engine_unsupported,                  /* CreateVibraDevice */
	engine_create_audio_player,
	engine_unsupported,                  /* CreateAudioRecorder */
	engine_unsupported,                  /* CreateMidiPlayer */
	engine_unsupported,                  /* CreateListener */
	engine_unsupported,                  /* Create3DGroup */
	engine_create_output_mix,
	engine_unsupported,                  /* CreateMetadataExtractor */
	engine_unsupported,                  /* CreateExtensionObject */
	engine_unsupported,                  /* QueryNumSupportedInterfaces */
	engine_unsupported,                  /* QuerySupportedInterfaces */
	engine_unsupported,                  /* QueryNumSupportedExtensions */
	engine_unsupported,                  /* QuerySupportedExtension */
	engine_unsupported,                  /* IsExtensionSupported */
};

int je_slCreateEngine(void **engine) {
	sl_object_t *o = calloc(1, sizeof(*o));
	o->kind = KIND_ENGINE;
	*engine = o;
	o->itf_object = object_itf_table;
	o->itf_engine = engine_itf_table;
	log_printf("[sl] slCreateEngine");
	return SL_RESULT_SUCCESS;
}

const so_override_t opensl_overrides[] = {
#include "tables/opensl.inc"
};
const int opensl_override_count = sizeof(opensl_overrides) / sizeof(opensl_overrides[0]);
