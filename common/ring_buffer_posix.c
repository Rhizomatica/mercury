/* Buffer code for use in IPC via shared memory
 *
 * Copyright (C) 2020-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@rhizomatica.org>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "ring_buffer_posix.h"
#include "shm_posix.h"


#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <stdbool.h>
#include <string.h>

#include <time.h>
#if defined(__APPLE__)
/* macOS has no <malloc.h>, memalign(3), or SHMLBA.  The shared-memory path
 * below (the -x shm backend) is Linux-only at runtime, but still has to
 * compile.  posix_memalign(3) from <stdlib.h> is the portable equivalent. */
#include <unistd.h>
#ifndef SHMLBA
#define SHMLBA sysconf(_SC_PAGESIZE)
#endif
static inline void *memalign(size_t alignment, size_t size)
{
    void *p = NULL;
    return posix_memalign(&p, alignment, size) == 0 ? p : NULL;
}
#else
#include <malloc.h>
#endif

#include "os_interop.h"

// Private functions

static bool format_shm_name(char *dst, size_t dst_size, const char *base_name, const char *suffix)
{
    if (!base_name)
    {
        fprintf(stderr, "ERROR: SHM base name is NULL\n");
        return false;
    }
    int n = snprintf(dst, dst_size, "%s%s", base_name, suffix);
    if (n < 0 || (size_t)n >= dst_size)
    {
        fprintf(stderr, "ERROR: SHM name too long (%zu >= %zu): %s%s\n",
                n < 0 ? dst_size : (size_t)n, dst_size, base_name, suffix);
        return false;
    }
    return true;
}

#if !defined(_WIN32)
/* The ring lock, with priority inheritance where the platform has it and
 * the caller asks for it (the _rt init variants).
 *
 * The audio I/O threads run SCHED_FIFO (common/audio_rt.h) and take the
 * capture and playback ring locks against normal-priority threads: the TX
 * thread copies a whole burst into playback_buffer under one, rx_thread
 * drains capture_buffer under the other.  Should such a holder be preempted
 * inside its copy by any other normal thread, the audio thread waits on it
 * for as long as the scheduler likes -- priority inversion, and the device
 * buffer is only 30 ms.  With inheritance the holder runs at the waiter's
 * priority until it unlocks.
 *
 * Only those two rings ask for it.  A PI mutex has no userspace fast path
 * under contention (every contended lock and unlock is a futex syscall), so
 * the rings no real-time thread touches -- ARQ, the TCP interfaces,
 * broadcast -- keep the ordinary lock.
 *
 * Best effort: where PI is unsupported, or refused for this combination of
 * attributes, the lock is created exactly as before. */
static void ring_mutex_init(pthread_mutex_t *m, bool pshared, bool prio_inherit)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    if (pshared)
        pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
#if defined(_POSIX_THREAD_PRIO_INHERIT) && _POSIX_THREAD_PRIO_INHERIT > 0
    if (prio_inherit &&
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) == 0 &&
        pthread_mutex_init(m, &attr) == 0)
    {
        pthread_mutexattr_destroy(&attr);
        return;
    }
    if (prio_inherit)
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_NONE);
#else
    (void) prio_inherit;
#endif
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}
#endif

static void advance_pointer_n(cbuf_handle_t cbuf, size_t len)
{
    assert(cbuf);

    // fprintf(stderr, "head = %ld\n", cbuf->internal->head);

    if(cbuf->internal->full)
    {
        cbuf->internal->tail = (cbuf->internal->tail + len) % cbuf->internal->max;
    }

    cbuf->internal->head = (cbuf->internal->head + len) % cbuf->internal->max;

    // We mark full because we will advance tail on the next time around
    cbuf->internal->full = (cbuf->internal->head == cbuf->internal->tail);
}

static void advance_pointer(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    if(cbuf->internal->full)
    {
        cbuf->internal->tail = (cbuf->internal->tail + 1) % cbuf->internal->max;
    }

    cbuf->internal->head = (cbuf->internal->head + 1) % cbuf->internal->max;

    // We mark full because we will advance tail on the next time around
    cbuf->internal->full = (cbuf->internal->head == cbuf->internal->tail);
}

static void retreat_pointer_n(cbuf_handle_t cbuf, size_t len)
{
    assert(cbuf && cbuf->internal);

    cbuf->internal->full = false;
    cbuf->internal->tail = (cbuf->internal->tail + len) % cbuf->internal->max;
}

static void retreat_pointer(cbuf_handle_t cbuf)
{
    assert(cbuf->internal);

    cbuf->internal->full = false;
    cbuf->internal->tail = (cbuf->internal->tail + 1) % cbuf->internal->max;
}

size_t circular_buf_size_internal(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    size_t size = cbuf->internal->max;

    if(!cbuf->internal->full)
    {
        if(cbuf->internal->head >= cbuf->internal->tail)
        {
            size = (cbuf->internal->head - cbuf->internal->tail);
        }
        else
        {
            size = (cbuf->internal->max + cbuf->internal->head - cbuf->internal->tail);
        }

    }

    // fprintf(stderr, "size = %ld\n", size);
    return size;
}

size_t circular_buf_free_size_internal(cbuf_handle_t cbuf)
{
    assert(cbuf->internal);

    size_t size = 0;

    if(!cbuf->internal->full)
    {
        if(cbuf->internal->head >= cbuf->internal->tail)
        {
            size = cbuf->internal->max - (cbuf->internal->head - cbuf->internal->tail);
        }
        else
        {
            size = (cbuf->internal->tail - cbuf->internal->head);
        }

    }

    return size;
}


// !! Public User APIs !! //


static cbuf_handle_t ring_init_shm(size_t size, char *base_name, bool prio_inherit)
{
    assert(size);
    char tmp[MAX_POSIX_SHM_NAME];
    int fd1, fd2;

#if !defined(_WIN32)
    cbuf_handle_t cbuf = (cbuf_handle_t) memalign(SHMLBA, sizeof(struct circular_buf_t));
#else
    cbuf_handle_t cbuf = (cbuf_handle_t) malloc(sizeof(struct circular_buf_t));
#endif
    assert(cbuf);

#if defined(_WIN32)
    /* The named mutex and event are called after the "-2" segment name.
     * Check both names fit before creating anything, so a long base name
     * fails here, before any segment exists, instead of overflowing the
     * name buffers later. */
    char mtx_name[MAX_POSIX_SHM_NAME];
    char cond_name[MAX_POSIX_SHM_NAME];
    if (!format_shm_name(tmp, sizeof(tmp), base_name, "-2") ||
        !format_shm_name(mtx_name, sizeof(mtx_name), "Global\\HERMES_Mtx", tmp + 1) ||
        !format_shm_name(cond_name, sizeof(cond_name), "Global\\HERMES_Cond", tmp + 1))
    {
        free(cbuf);
        return NULL;
    }
#endif

    if (!format_shm_name(tmp, sizeof(tmp), base_name, "-1"))
    {
        free(cbuf);
        return NULL;
    }
    fd1 = shm_create_and_get_fd(tmp, size);
    cbuf->buffer = (uint8_t *) shm_map(fd1, size);

    // TODO: should we close it on Windows?
#if !defined(_WIN32)
    close(fd1);
#endif

    assert(cbuf->buffer);


    if (!format_shm_name(tmp, sizeof(tmp), base_name, "-2"))
    {
#if !defined(_WIN32)
        shm_unmap(cbuf->buffer, size);
#endif
        free(cbuf);
        return NULL;
    }
    fd2 = shm_create_and_get_fd(tmp, sizeof(struct circular_buf_t_aux));
    cbuf->internal = (struct circular_buf_t_aux *) shm_map(fd2, sizeof(struct circular_buf_t_aux));
#if !defined(_WIN32)
    close(fd2);
#endif

    assert(cbuf->internal);

    cbuf->internal->max = size;

#if defined(_WIN32)
    cbuf->internal->mutex = CreateMutex(
					NULL,              // default security attributes
					FALSE,             // initially not owned
					mtx_name);         // named mutex

    cbuf->internal->cond = CreateEvent(
				       NULL,
				       FALSE,
				       FALSE,
				       cond_name
				       );

#else

    pthread_condattr_t cond_attr;
    pthread_condattr_init(&cond_attr);
    pthread_condattr_setpshared(&cond_attr, PTHREAD_PROCESS_SHARED);

    ring_mutex_init( &cbuf->internal->mutex, true, prio_inherit);
    pthread_cond_init( &cbuf->internal->cond, &cond_attr);

    pthread_condattr_destroy(&cond_attr);

#endif

    circular_buf_reset(cbuf);

    assert(circular_buf_empty(cbuf));

    return cbuf;
}

cbuf_handle_t circular_buf_init_shm(size_t size, char *base_name)
{
    return ring_init_shm(size, base_name, false);
}

cbuf_handle_t circular_buf_init_shm_rt(size_t size, char *base_name)
{
    return ring_init_shm(size, base_name, true);
}

cbuf_handle_t circular_buf_connect_shm(size_t size, char *base_name)
{
    assert(size);
    char tmp[MAX_POSIX_SHM_NAME];
    int fd1, fd2;

#if !defined(_WIN32)
    cbuf_handle_t cbuf = (cbuf_handle_t) memalign(SHMLBA, sizeof(struct circular_buf_t));
#else
    cbuf_handle_t cbuf = (cbuf_handle_t) malloc(sizeof(struct circular_buf_t));
#endif
    assert(cbuf);

    if (!format_shm_name(tmp, sizeof(tmp), base_name, "-1"))
    {
        free(cbuf);
        return NULL;
    }

    fd1 = shm_open_and_get_fd(tmp);

    if (fd1 < 0)
    {
        free(cbuf);
        return NULL;
    }
    cbuf->buffer = (uint8_t *) shm_map(fd1, size);
    close(fd1);

    assert(cbuf->buffer);


    if (!format_shm_name(tmp, sizeof(tmp), base_name, "-2"))
    {
#if !defined(_WIN32)
        shm_unmap(cbuf->buffer, size);
#endif
        free(cbuf);
        return NULL;
    }
    fd2 = shm_open_and_get_fd(tmp);
    if (fd2 < 0)
    {
#if !defined(_WIN32)
        shm_unmap(cbuf->buffer, size);
#endif
        free(cbuf);
        return NULL;
    }
    cbuf->internal = (struct circular_buf_t_aux *) shm_map(fd2, sizeof(struct circular_buf_t_aux));
    close(fd2);

    assert(cbuf->internal);

    assert (cbuf->internal->max == size);

    return cbuf;
}

void circular_buf_disconnect_shm(cbuf_handle_t cbuf, size_t size)
{
    assert(cbuf && cbuf->internal && cbuf->buffer);
#if !defined(_WIN32)
    shm_unmap(cbuf->buffer, size);
    shm_unmap(cbuf->internal, sizeof(struct circular_buf_t_aux));
#endif
}

void circular_buf_free_shm(cbuf_handle_t cbuf)
{
    free(cbuf);
}

void circular_buf_destroy_shm(cbuf_handle_t cbuf, size_t size, char *base_name)
{
    assert(cbuf && cbuf->internal && cbuf->buffer);

    // TODO: wire up the shutdown for windows stuff...
#if !defined(_WIN32)
    char tmp[MAX_POSIX_SHM_NAME];
    shm_unmap(cbuf->buffer, size);
    shm_unmap(cbuf->internal, sizeof(struct circular_buf_t_aux));

    if (format_shm_name(tmp, sizeof(tmp), base_name, "-1"))
        shm_unlink(tmp);

    if (format_shm_name(tmp, sizeof(tmp), base_name, "-2"))
        shm_unlink(tmp);
#endif
}

void circular_buf_reset(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    cbuf->internal->head = 0;
    cbuf->internal->tail = 0;
    cbuf->internal->full = false;

    MUTEX_UNLOCK( &cbuf->internal->mutex );
}

size_t size_buffer(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    size_t size = cbuf->internal->max;
    bool is_full = cbuf->internal->full;

    if(!is_full)
    {
        if(cbuf->internal->head >= cbuf->internal->tail)
        {
            size = (cbuf->internal->head - cbuf->internal->tail);
        }
        else
        {
            size = (cbuf->internal->max + cbuf->internal->head - cbuf->internal->tail);
        }
    }

    MUTEX_UNLOCK( &cbuf->internal->mutex );

    // fprintf(stderr, "size = %ld\n", size);
    return size;
}

void clear_buffer(cbuf_handle_t cbuf)
{
    assert(cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    cbuf->internal->full = 0;
    cbuf->internal->head = 0;
    cbuf->internal->tail = 0;

    COND_SIGNAL( &cbuf->internal->cond );
    MUTEX_UNLOCK( &cbuf->internal->mutex );
}

size_t circular_buf_free_size(cbuf_handle_t cbuf)
{
    assert(cbuf->internal);

    size_t size = 0;

    MUTEX_LOCK( &cbuf->internal->mutex );

    if(!cbuf->internal->full)
    {
        if(cbuf->internal->head >= cbuf->internal->tail)
        {
            size = cbuf->internal->max - (cbuf->internal->head - cbuf->internal->tail);
        }
        else
        {
            size = (cbuf->internal->tail - cbuf->internal->head);
        }

    }

    MUTEX_UNLOCK( &cbuf->internal->mutex );

    return size;
}

size_t circular_buf_capacity(cbuf_handle_t cbuf)
{
    assert(cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    size_t capacity = cbuf->internal->max;

    MUTEX_UNLOCK( &cbuf->internal->mutex );

    return capacity;
}

int circular_buf_put(cbuf_handle_t cbuf, uint8_t data)
{
    assert(cbuf && cbuf->internal && cbuf->buffer);

    int r = -1;

try_again_put:
    MUTEX_LOCK( &cbuf->internal->mutex );

    bool is_full = cbuf->internal->full;

    if(!is_full)
    {
        cbuf->buffer[cbuf->internal->head] = data;
        advance_pointer(cbuf);
        r = 0;

        COND_SIGNAL( &cbuf->internal->cond );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_put;
    }

    return r;
}

int circular_buf_get(cbuf_handle_t cbuf, uint8_t * data)
{
    assert(cbuf && data && cbuf->internal && cbuf->buffer);

    int r = -1;

try_again_get:
    MUTEX_LOCK( &cbuf->internal->mutex );

    bool is_empty = !cbuf->internal->full && (cbuf->internal->head == cbuf->internal->tail);

    if(!is_empty)
    {
        *data = cbuf->buffer[cbuf->internal->tail];
        retreat_pointer(cbuf);
        r = 0;

        COND_SIGNAL( &cbuf->internal->cond );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_get;
    }

    return r;
}

bool circular_buf_empty(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    bool is_empty = !cbuf->internal->full && (cbuf->internal->head == cbuf->internal->tail);

    MUTEX_UNLOCK( &cbuf->internal->mutex );

    return is_empty;
}

bool circular_buf_full(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);

    MUTEX_LOCK( &cbuf->internal->mutex );

    bool is_full = cbuf->internal->full;

    MUTEX_UNLOCK( &cbuf->internal->mutex );

    return is_full;
}

size_t read_buffer_all(cbuf_handle_t cbuf, uint8_t *data)
{
    assert(cbuf && data && cbuf->internal && cbuf->buffer);

    size_t size = 0;
    size_t len = 0;

 try_again_read:
    MUTEX_LOCK( &cbuf->internal->mutex );

    size = cbuf->internal->max;
    len = circular_buf_size_internal(cbuf);

    if(len > 0)
    {
        if ( ((cbuf->internal->tail + len) % size) > cbuf->internal->tail)
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, len);
        }
        else
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, size - cbuf->internal->tail);
            memcpy(data + (size - cbuf->internal->tail), cbuf->buffer, len - (size - cbuf->internal->tail));
        }
        retreat_pointer_n(cbuf, len);

        COND_SIGNAL( &cbuf->internal->cond );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_read;
    }

    return len;
}

#if 0
int buffer_retreat_and_unlock(cbuf_handle_t cbuf, size_t len)
{
    assert(cbuf && len);

    size_t size = cbuf->internal->max;

    retreat_pointer_n(cbuf, len);

    COND_SIGNAL( &cbuf->internal->cond );
    MUTEX_UNLOCK( &cbuf->internal->mutex );

    return 0;
}

int read_buffer_no_retreat_and_lock(cbuf_handle_t cbuf, uint8_t *data, size_t len)
{
    assert(cbuf && data && cbuf->internal && cbuf->buffer);

    int r = -1;

 try_again_read:
    MUTEX_LOCK( &cbuf->internal->mutex );

    size_t size = cbuf->internal->max;

    if(circular_buf_size_internal(cbuf) >= len)
    {
        if ( ((cbuf->internal->tail + len) % size) > cbuf->internal->tail)
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, len);
        }
        else
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, size - cbuf->internal->tail);
            memcpy(data + (size - cbuf->internal->tail), cbuf->buffer, len - (size - cbuf->internal->tail));
        }
        r = 0;

        // COND_SIGNAL( &cbuf->internal->cond );
        // MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_read;
    }

    return r;
}
#endif

int read_buffer(cbuf_handle_t cbuf, uint8_t *data, size_t len)
{
    assert(cbuf && data && cbuf->internal && cbuf->buffer);

    if (len == 0) return 0;

    int r = -1;

 try_again_read:
    MUTEX_LOCK( &cbuf->internal->mutex );

    size_t size = cbuf->internal->max;

    if(circular_buf_size_internal(cbuf) >= len)
    {
        if ( ((cbuf->internal->tail + len) % size) > cbuf->internal->tail)
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, len);
        }
        else
        {
            memcpy(data, cbuf->buffer + cbuf->internal->tail, size - cbuf->internal->tail);
            memcpy(data + (size - cbuf->internal->tail), cbuf->buffer, len - (size - cbuf->internal->tail));
        }
        retreat_pointer_n(cbuf, len);
        r = 0;

        COND_SIGNAL( &cbuf->internal->cond );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_read;
    }

    return r;
}

int write_buffer(cbuf_handle_t cbuf, uint8_t * data, size_t len)
{
    assert(cbuf && cbuf->internal && cbuf->buffer);

    if (len == 0) return 0;

    int r = -1;

try_again_write:
    MUTEX_LOCK( &cbuf->internal->mutex );

    size_t size = cbuf->internal->max;

    if(circular_buf_free_size_internal(cbuf) >= len)
    {
        if ( ((cbuf->internal->head + len) % size) > cbuf->internal->head)
        {
            memcpy(cbuf->buffer + cbuf->internal->head, data, len);
        }
        else
        {
            memcpy(cbuf->buffer + cbuf->internal->head, data, size - cbuf->internal->head);
            memcpy(cbuf->buffer, data + (size - cbuf->internal->head), len - (size - cbuf->internal->head));
        }
        advance_pointer_n(cbuf, len);
        r = 0;

        COND_SIGNAL( &cbuf->internal->cond );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
    }
    else
    {
        COND_WAIT( &cbuf->internal->cond, &cbuf->internal->mutex );
        MUTEX_UNLOCK( &cbuf->internal->mutex );
        goto try_again_write;
    }

    return r;
}


// this is the variant without inter-process shm, use these to init and free
// user needs to allocate buffer
static cbuf_handle_t ring_init(uint8_t* buffer, size_t size, bool prio_inherit)
{
    assert(buffer && size);

#if defined(_WIN32)
    cbuf_handle_t cbuf = (cbuf_handle_t) malloc(sizeof(struct circular_buf_t));
    assert(cbuf);
    cbuf->internal = (struct circular_buf_t_aux *) malloc(sizeof(struct circular_buf_t_aux));
    assert(cbuf->internal);
#else
    cbuf_handle_t cbuf = (cbuf_handle_t) memalign(SHMLBA, sizeof(struct circular_buf_t));
    assert(cbuf);
    cbuf->internal = (struct circular_buf_t_aux *) memalign(SHMLBA, sizeof(struct circular_buf_t_aux));
    assert(cbuf->internal);
#endif

    cbuf->buffer = buffer;
    cbuf->internal->max = size;

#if defined(_WIN32)
    cbuf->internal->mutex = CreateMutex(
					NULL,              // default security attributes
					FALSE,             // initially not owned
					NULL);       // named mutex

    cbuf->internal->cond = CreateEvent(
				       NULL,
				       FALSE,
				       FALSE,
				       NULL
				       );
#else
    ring_mutex_init( &cbuf->internal->mutex, false, prio_inherit);
    pthread_cond_init( &cbuf->internal->cond, NULL );
#endif
    
    circular_buf_reset(cbuf);
    assert(circular_buf_empty(cbuf));


    return cbuf;
}

cbuf_handle_t circular_buf_init(uint8_t* buffer, size_t size)
{
    return ring_init(buffer, size, false);
}

cbuf_handle_t circular_buf_init_rt(uint8_t* buffer, size_t size)
{
    return ring_init(buffer, size, true);
}

// user needs to free previosly allocated buffer
void circular_buf_free(cbuf_handle_t cbuf)
{
    assert(cbuf && cbuf->internal);
    free(cbuf->internal);
    free(cbuf);
}
