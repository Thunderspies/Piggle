#ifndef PIGGLE_HOGG_REDO_HPP
#define PIGGLE_HOGG_REDO_HPP

#include "internal.hpp"

enum { PG_HOGG_REDO_TOKEN_SIZE = 32 };

struct pg_hogg_redo {
	uint8_t *image;
	size_t size;
	int applied;
};

/* Read and validate the selected sibling redo file for this archive.
 * A missing redo file returns PG_NOT_FOUND. PG_OK transfers the image.
 */
pg_status pg_hogg_redo_read(const char *path, int fd,
	const struct stat *identity, pg_hogg_redo *out, int *native_code);

/* The caller holds the archive writer lease. Publish a final HOGG metadata
 * prefix after flushing the staged payloads and the token at token_at.
 */
pg_status pg_hogg_redo_commit(const char *path, int fd,
	const struct stat *identity, const uint8_t *image, size_t image_size,
	uint64_t token_at, pg_error *error);

/* Replay or retire a selected redo file with the archive writer lease held.
 * A missing redo file returns PG_NOT_FOUND.
 */
pg_status pg_hogg_redo_recover(const char *path, int fd,
	const struct stat *identity, pg_error *error);

#endif
