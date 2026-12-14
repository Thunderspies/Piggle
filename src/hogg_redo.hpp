#ifndef PIGGLE_HOGG_REDO_HPP
#define PIGGLE_HOGG_REDO_HPP

#include <piggle/hogg.h>
#include "internal.hpp"

enum {
	PG_HOGG_REDO_TOKEN_SIZE = 32,
	PG_HOGG_PREPARE_FILE_OVERHEAD = 168,
	PG_HOGG_SESSION_FILE_OVERHEAD = 296
};

struct pg_hogg_redo {
	uint8_t *image;
	size_t size;
	int applied;
};

/* Presence checks. PG_OK means a named entry exists. */
pg_status pg_hogg_redo_probe(const char *path, int *native_code);
pg_status pg_hogg_prepared_probe(const char *path, int *native_code);
pg_status pg_hogg_session_probe(const char *path, int *native_code);

struct pg_hogg_session {
	pg_hogg_transaction_id id;
	uint8_t plan[16];
	uint64_t original_length;
	uint64_t length;
	uint64_t sequence;
	uint64_t completed;
	uint64_t partial;
	uint64_t metadata_capacity;
	uint64_t metadata_length;
	uint64_t stamp[4];
	bool stamp_valid;
	struct stat marker;
};

/* Call with a held archive writer lease. */
pg_status pg_hogg_session_load(const char *path, int fd,
	const struct stat *identity, const pg_hogg_transaction_id *id,
	pg_hogg_session *out, int *native_code);
pg_status pg_hogg_session_create(const char *path, int fd,
	const struct stat *identity, pg_hogg_session *session,
	int *native_code);
pg_status pg_hogg_session_checkpoint(const char *path, int fd,
	const struct stat *identity, pg_hogg_session *session,
	const void *metadata, int *native_code);
pg_status pg_hogg_session_metadata(const char *path,
	const pg_hogg_session *session, void *buffer, int *native_code);
pg_status pg_hogg_session_remove(const char *path, int fd,
	const struct stat *identity, const pg_hogg_transaction_id *id,
	int *native_code);
pg_status pg_hogg_session_reap_prepare(const char *path, int fd,
	const struct stat *identity, const pg_hogg_session *session,
	int *native_code);

extern "C" pg_status pg_source_open_hogg_session(
	pg_context *context, const char *path,
	const pg_source_options *options, pg_source **out, pg_error *error,
	bool preserve_views = false);

pg_status pg_hogg_view_session_guard(const char *path, int fd,
	const struct stat *identity, const pg_hogg_session *session, int *code);
pg_status pg_hogg_view_revoke(const char *archive,
	const struct stat *identity, int *native_code);

/* Read and validate the selected sibling redo file for this archive.
 * A missing redo file returns PG_NOT_FOUND. PG_OK transfers the image.
 */
pg_status pg_hogg_redo_read(const char *path, int fd,
	const struct stat *identity, pg_hogg_redo *out, int *native_code,
	const pg_hogg_transaction_id *prepared = NULL);

/* The caller holds the archive writer lease. Publish a final HOGG metadata
 * prefix after flushing the staged payloads and the token at token_at.
 */
pg_status pg_hogg_redo_commit(const char *path, int fd,
	const struct stat *identity, const uint8_t *image, size_t image_size,
	uint64_t token_at, pg_error *error);

/* Save the successor outside the selected redo name. The writer lease
 * covers both the appends and publication of the prepare record. */
pg_status pg_hogg_prepare_save(const char *path, int fd,
	const struct stat *identity, uint64_t original_eof,
	const uint8_t *image, size_t image_size, uint64_t token_at,
	const pg_hogg_transaction_id *id, pg_error *error);

/* Replay or retire a selected redo file with the archive writer lease held.
 * A missing redo file returns PG_NOT_FOUND.
 */
pg_status pg_hogg_redo_recover(const char *path, int fd,
	const struct stat *identity, pg_error *error);

#endif
