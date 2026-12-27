/*
 * SPDX-License-Identifier: MIT
 *
 * oneios_camera_feed.h. Two threads while a stream runs: one waits in the kernel for the camera's frames, one gives
 * black pictures to the streams that got none for a while.
 */
#include "oneios_camera_feed.h"
#include "OneiOSCamera.h"
#include "oneios_camera_reader.h"
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#define STREAMS 8
#ifndef FEED_QUIET_MS
#define FEED_QUIET_MS 700       /* without a frame for so long: black pictures (a camera takes 300-500 ms to open) */
#endif
#ifndef FEED_BLACK_MS
#define FEED_BLACK_MS 66
#endif
#ifndef FEED_RETRY_MS
#define FEED_RETRY_MS 1000      /* a camera that was refused or ended is asked for again so often */
#endif

struct entry {
	void *stream;                   /* NULL: free */
	uint32_t role, width, height;
	oneios_feed_give give;
	uint64_t order;                 /* the later start has the higher one */
	uint64_t given_ms, time;        /* of the last picture */
	bool busy;                      /* a call of `give` is under way, on `thread` */
	pthread_t thread;
};

static pthread_mutex_t change = PTHREAD_MUTEX_INITIALIZER;      /* one start or stop at a time */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;        /* everything below; never held in a call out */
static pthread_cond_t news = PTHREAD_COND_INITIALIZER;
static struct entry entries[STREAMS];
static uint64_t starts;
static struct {
	pthread_t thread;
	bool made;
	unsigned turn;                  /* a thread goes on while this is what it was at its start */
	uint32_t role, width, height;
	oneios_camera_reader reader;
	bool open;                      /* `reader` may be cancelled */
} camera;
static struct {
	pthread_t thread;
	bool made;
	unsigned turn;
} filler;

static uint64_t
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint64_t
now_time(void)
{
#ifdef __APPLE__
	return mach_absolute_time();
#else
	return now_ms() * 1000000;
#endif
}

/* Waits for news or `ms`, `lock` held. */
static void
wait_ms(unsigned ms)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += (long)(ms % 1000) * 1000000;
	t.tv_sec += ms / 1000 + t.tv_nsec / 1000000000;
	t.tv_nsec %= 1000000000;
	pthread_cond_timedwait(&news, &lock, &t);
}

/* Gives one picture to an entry that is not busy; `lock` held, let go during the call. */
static void
give(struct entry *e, struct oneios_camera_frame header, const uint8_t *picture, bool black)
{
	void *stream = e->stream;
	oneios_feed_give fn = e->give;

	if (header.time <= e->time) {
		header.time = e->time + 1;
	}
	e->time = header.time;
	e->busy = true;
	e->thread = pthread_self();
	if (!black) {
		e->given_ms = now_ms();
	}
	pthread_mutex_unlock(&lock);
	fn(stream, &header, picture, black);
	pthread_mutex_lock(&lock);
	e->busy = false;
	pthread_cond_broadcast(&news);
}

static void
all_get(unsigned turn, const struct oneios_camera_frame *header, const uint8_t *picture)
{
	pthread_mutex_lock(&lock);
	for (int i = 0; i < STREAMS; i++) {
		struct entry *e = &entries[i];

		while (camera.turn == turn && e->stream != NULL && e->role == camera.role && e->busy) {
			wait_ms(100);
		}
		if (camera.turn == turn && e->stream != NULL && e->role == camera.role) {
			give(e, *header, picture, false);
		}
	}
	pthread_mutex_unlock(&lock);
}

static void *
camera_thread(void *my_turn)
{
	unsigned refusals = 0;
	uint64_t frames = 0;
	/* From who made it: a stop that comes before this thread runs has already raised the shared one. */
	unsigned turn = (unsigned)(uintptr_t)my_turn;

#ifdef __APPLE__
	pthread_setname_np("oneios-camera");
#endif
	pthread_mutex_lock(&lock);
	while (camera.turn == turn) {
		uint32_t role = camera.role, width = camera.width, height = camera.height;
		oneios_camera_reader reader;
		int e;

		pthread_mutex_unlock(&lock);
		if ((e = oneios_camera_reader_open(&reader, NULL)) == 0) {
			pthread_mutex_lock(&lock);
			if (camera.turn == turn) {
				camera.reader = reader;
				camera.open = true;
			}
			pthread_mutex_unlock(&lock);
			e = oneios_camera_reader_select(&reader, role, width, height, 30);
			while (e == 0 || e == -EAGAIN) {
				struct oneios_camera_frame header;
				const uint8_t *picture;

				pthread_mutex_lock(&lock);
				if (camera.turn != turn) {
					pthread_mutex_unlock(&lock);
					break;
				}
				if (e == -EAGAIN) {
					wait_ms(10);            /* the kernel has waited itself; never spin on one that does not */
				}
				pthread_mutex_unlock(&lock);
				if ((e = oneios_camera_reader_next(&reader, &header, &picture)) == 0) {
					if (frames++ == 0) {
						oneios_camera_say("camera %u: the first frame: %ux%u, upright after %u degrees", role, header.width,
						    header.height, header.orientation);
					}
					refusals = 0;
					all_get(turn, &header, picture);
				}
			}
			pthread_mutex_lock(&lock);
			if (camera.turn == turn) {
				camera.open = false;
			}
			pthread_mutex_unlock(&lock);
			oneios_camera_reader_close(&reader);
		}
		pthread_mutex_lock(&lock);
		if (camera.turn == turn) {
			if (refusals++ % 30 == 0) {
				oneios_camera_say("camera %u: no frames: %s; black pictures, asked for again", role, strerror(e < 0 ? -e : EIO));
			}
			wait_ms(FEED_RETRY_MS);
		}
	}
	pthread_mutex_unlock(&lock);
	oneios_camera_say("camera: closed (%llu frames)", (unsigned long long)frames);
	return NULL;
}

/* 16 x 16, black: Y 0, CbCr 128 (full range). */
static void *
filler_thread(void *my_turn)
{
	static uint8_t picture[16 * 16 * 3 / 2];
	struct oneios_camera_frame header = { .header_bytes = sizeof(header), .width = 16, .height = 16, .stride = 16,
		                              .format = ONEIOS_CAMERA_NV12, .fps = 30 };
	/* From who made it: a stop that comes before this thread runs has already raised the shared one. */
	unsigned turn = (unsigned)(uintptr_t)my_turn;

#ifdef __APPLE__
	pthread_setname_np("oneios-camera-black");
#endif
	memcpy(header.magic, ONEIOS_CAMERA_MAGIC, 8);
	memset(picture + 16 * 16, 128, 16 * 8);
	pthread_mutex_lock(&lock);
	while (filler.turn == turn) {
		for (int i = 0; i < STREAMS; i++) {
			struct entry *e = &entries[i];

			if (e->stream != NULL && !e->busy && now_ms() - e->given_ms >= FEED_QUIET_MS) {
				header.time = now_time();
				header.sequence++;
				give(e, header, picture, true);
			}
		}
		wait_ms(FEED_BLACK_MS);
	}
	pthread_mutex_unlock(&lock);
	return NULL;
}

/* `change` and `lock` held. */
static void
camera_end(void)
{
	if (!camera.made) {
		return;
	}
	camera.turn++;
	if (camera.open) {
		oneios_camera_reader_cancel(&camera.reader);    /* stops the camera and wakes the read */
		camera.open = false;
	}
	pthread_cond_broadcast(&news);
	camera.made = false;
	pthread_mutex_unlock(&lock);
	if (pthread_equal(pthread_self(), camera.thread)) {
		pthread_detach(camera.thread);
	} else {
		pthread_join(camera.thread, NULL);
	}
	pthread_mutex_lock(&lock);
}

/* The camera and the black pictures as the streams need them now; `change` and `lock` held. */
static bool
settle(void)
{
	const struct entry *want = NULL;

	for (int i = 0; i < STREAMS; i++) {
		if (entries[i].stream != NULL && (want == NULL || entries[i].order > want->order)) {
			want = &entries[i];
		}
	}
	if (camera.made && (want == NULL || want->role != camera.role)) {
		camera_end();
	}
	if (want == NULL) {
		if (filler.made) {
			filler.turn++;
			filler.made = false;
			pthread_cond_broadcast(&news);
			pthread_mutex_unlock(&lock);
			if (pthread_equal(pthread_self(), filler.thread)) {
				pthread_detach(filler.thread);
			} else {
				pthread_join(filler.thread, NULL);
			}
			pthread_mutex_lock(&lock);
		}
		return true;
	}
	if (!filler.made) {
		filler.made = pthread_create(&filler.thread, NULL, filler_thread, (void *)(uintptr_t)filler.turn) == 0;
	}
	if (!camera.made) {
		camera.role = want->role;
		camera.width = want->width;
		camera.height = want->height;
		camera.made = pthread_create(&camera.thread, NULL, camera_thread, (void *)(uintptr_t)camera.turn) == 0;
	}
	return filler.made && camera.made;
}

bool
oneios_feed_start(void *stream, uint32_t role, uint32_t width, uint32_t height, oneios_feed_give give_fn)
{
	struct entry *e = NULL;
	bool ok = false;

	pthread_mutex_lock(&change);
	pthread_mutex_lock(&lock);
	for (int i = 0; i < STREAMS; i++) {
		if (entries[i].stream == stream) {
			e = &entries[i];
			break;
		}
		if (entries[i].stream == NULL && !entries[i].busy && e == NULL) {
			e = &entries[i];
		}
	}
	if (e != NULL) {
		if (e->stream == NULL) {
			*e = (struct entry){ .stream = stream };
		}
		e->given_ms = now_ms();
		e->role = role;
		e->width = width;
		e->height = height;
		e->give = give_fn;
		e->order = ++starts;
		ok = settle();
		if (!ok) {
			e->stream = NULL;
			(void)settle();
		}
	}
	pthread_mutex_unlock(&lock);
	pthread_mutex_unlock(&change);
	return ok;
}

void
oneios_feed_stop(void *stream)
{
	pthread_mutex_lock(&change);
	pthread_mutex_lock(&lock);
	for (int i = 0; i < STREAMS; i++) {
		struct entry *e = &entries[i];

		if (e->stream != stream) {
			continue;
		}
		e->stream = NULL;
		while (e->busy && !pthread_equal(e->thread, pthread_self())) {
			wait_ms(100);
		}
		(void)settle();
		break;
	}
	pthread_mutex_unlock(&lock);
	pthread_mutex_unlock(&change);
}
