#include <piggle/piggle.h>
#include "internal.hpp"
#include "archive_read.hpp"
#include "hogg_redo.hpp"

#include <fcntl.h>
#ifndef _WIN32
#include <sys/file.h>
#endif

struct pg_source_sync {
#ifdef _WIN32
	CRITICAL_SECTION lock;
#else
	pthread_mutex_t lock;
#endif
};

pg_status pg_context_sync_create(pg_context *context)
{
#ifdef _WIN32
	InitializeCriticalSection(&context->coordination);
#else
	pthread_mutexattr_t attributes;
	int code = pthread_mutexattr_init(&attributes);

	if (code)
		return PG_IO;
	code = pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
	if (!code)
		code = pthread_mutex_init(&context->coordination, &attributes);
	pthread_mutexattr_destroy(&attributes);
	if (code)
		return PG_IO;
#endif
	return PG_OK;
}

void pg_context_sync_destroy(pg_context *context)
{
#ifdef _WIN32
	DeleteCriticalSection(&context->coordination);
#else
	pthread_mutex_destroy(&context->coordination);
#endif
}

void pg_context_lock(pg_context *context)
{
	if (!context)
		return;
#ifdef _WIN32
	EnterCriticalSection(&context->coordination);
#else
	pthread_mutex_lock(&context->coordination);
#endif
}

void pg_context_unlock(pg_context *context)
{
	if (!context)
		return;
#ifdef _WIN32
	LeaveCriticalSection(&context->coordination);
#else
	pthread_mutex_unlock(&context->coordination);
#endif
}

pg_status pg_source_sync_create(pg_source *source)
{
	source->sync = (pg_source_sync *)calloc(1, sizeof(*source->sync));
	if (!source->sync)
		return PG_NOMEM;
#ifdef _WIN32
	InitializeCriticalSection(&source->sync->lock);
#else
	pthread_mutexattr_t attributes;
	int code = pthread_mutexattr_init(&attributes);

	if (!code) {
		code = pthread_mutexattr_settype(&attributes,
			PTHREAD_MUTEX_RECURSIVE);
		if (!code)
			code = pthread_mutex_init(&source->sync->lock,
				&attributes);
		pthread_mutexattr_destroy(&attributes);
	}
	if (code) {
		free(source->sync);
		source->sync = NULL;
		return PG_IO;
	}
#endif
	return PG_OK;
}

void pg_source_sync_destroy(pg_source *source)
{
	if (!source->sync)
		return;
#ifdef _WIN32
	DeleteCriticalSection(&source->sync->lock);
#else
	pthread_mutex_destroy(&source->sync->lock);
#endif
	free(source->sync);
}

void pg_source_lock(pg_source *source)
{
	if (!source || !source->sync)
		return;
#ifdef _WIN32
	EnterCriticalSection(&source->sync->lock);
#else
	pthread_mutex_lock(&source->sync->lock);
#endif
}

void pg_source_unlock(pg_source *source)
{
	if (!source || !source->sync)
		return;
#ifdef _WIN32
	LeaveCriticalSection(&source->sync->lock);
#else
	pthread_mutex_unlock(&source->sync->lock);
#endif
}

/* The descriptor owns the lease; close releases it, including process exit. */
pg_status pg_native_writer_lease(int fd, int *native_code)
{
#ifdef _WIN32
	OVERLAPPED range = {};

	/* No supported archive payload can occupy this byte. */
	range.Offset = 0xffffffffu;
	range.OffsetHigh = 0x7fffffffu;
	if (LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK |
		LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range))
		return PG_OK;
	*native_code = (int)GetLastError();
	return *native_code == ERROR_LOCK_VIOLATION ? PG_BUSY : PG_IO;
#else
	if (!flock(fd, LOCK_EX | LOCK_NB))
		return PG_OK;
	*native_code = errno;
	return errno == EWOULDBLOCK || errno == EAGAIN ? PG_BUSY : PG_IO;
#endif
}

pg_status pg_hogg_mutation_guard(const char *path, int *native_code,
	bool allow_session)
{
	pg_status status = pg_hogg_redo_probe(path, native_code);

	if (status != PG_NOT_FOUND)
		return status == PG_OK ? PG_RECOVERY_REQUIRED : status;
	status = pg_hogg_prepared_probe(path, native_code);
	if (status == PG_NOT_FOUND && !allow_session)
		status = pg_hogg_session_probe(path, native_code);
	if (status == PG_NOT_FOUND)
		return PG_OK;
	return status == PG_OK ? PG_BUSY : status;
}

static pg_status pg_native_target_guard(const char *path, int fd,
	int *native_code)
{
	pg_status blocked = pg_hogg_mutation_guard(path, native_code);

	if (blocked != PG_BUSY && blocked != PG_RECOVERY_REQUIRED)
		return blocked;
	struct stat identity;

	if (fstat(fd, &identity)) {
		*native_code = errno;
		return PG_IO;
	}
	uint8_t magic[6];
	if (identity.st_size >= (off_t)sizeof(magic)) {
		pg_status status = pg_read_span(fd, (uint64_t)identity.st_size,
			0, magic, sizeof(magic));

		if (status != PG_OK)
			return status;
		if (pg_read_u32(magic) == 0xdeadf00d &&
			pg_read_u16(magic + 4) == 10)
			return blocked;
	}
	if (blocked == PG_RECOVERY_REQUIRED) {
		pg_hogg_redo redo = {};
		pg_status status = pg_hogg_redo_read(path, fd, &identity,
			&redo, native_code);

		free(redo.image);
		if (status == PG_OK)
			return PG_RECOVERY_REQUIRED;
		if (status == PG_IO || status == PG_NOMEM || status == PG_LIMIT)
			return status;
	}
	/* Loose output can legitimately have similarly named siblings. */
	*native_code = 0;
	return PG_OK;
}

/* Existing native replacements participate in HOGG writer ownership. */
pg_status pg_native_target_lease(const char *path, int exists, int *out,
		int *native_code)
{
	*out = -1;
	if (!exists)
		return PG_OK;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0) {
		*native_code = errno;
		return errno == ENOENT ? PG_STALE : PG_IO;
	}
	pg_status status = pg_native_writer_lease(fd, native_code);

	if (status == PG_OK)
		status = pg_native_target_guard(path, fd, native_code);
	if (status != PG_OK)
		close(fd);
	else
		*out = fd;
	return status;
}
