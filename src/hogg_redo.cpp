#include "hogg_redo.hpp"
#include "archive_read.hpp"
#include "archive_wire.hpp"
#include "native_path.hpp"

#ifdef _WIN32
#include <ntsecapi.h>
#endif

enum {
	PG_REDO_HEADER_SIZE = 96,
	PG_REDO_DIGEST_AT = 80,
	PG_PREPARE_ID_AT = 80,
	PG_PREPARE_ORIGINAL_EOF_AT = 96,
	PG_PREPARE_ORIGINAL_HASH_AT = 104,
	PG_PREPARE_MTIME_AT = 120,
	PG_PREPARE_MTIME_NSEC_AT = 128,
	PG_PREPARE_RESERVED_AT = 132,
	PG_PREPARE_DIGEST_AT = 136,
	PG_PREPARE_HEADER_SIZE = 152,
	PG_REDO_SEAL_SIZE = 16
};

static_assert(PG_PREPARE_HEADER_SIZE + PG_REDO_SEAL_SIZE ==
	PG_HOGG_PREPARE_FILE_OVERHEAD);

static const uint8_t pg_redo_magic[8] = {'P', 'G', 'H', 'R', 'E', 'D', 'O'};

/* The header binds the record to a native file and appended token. It is
 * followed by the complete new metadata prefix and an optional applied
 * seal. The digest covers the header fields and prefix. A truncated seal
 * leaves the transaction pending, so recovery can repeat installation.
 */

struct pg_redo_location {
	int parent;
	char *archive;
	char *marker;
};

struct pg_redo_record {
	int fd;
	uint64_t seal_at;
	uint8_t seal[PG_REDO_SEAL_SIZE];
	bool prepared;
	pg_hogg_transaction_id id;
	uint64_t original_eof;
};

static pg_status pg_redo_io(int *native_code)
{
	*native_code = errno;
	return PG_IO;
}

static pg_status pg_redo_name(const char *path, char **out, bool prepared)
{
	const char *suffix = prepared ? ".piggle-prepared" : ".piggle-redo";
	size_t suffix_size = strlen(suffix) + 1;
	size_t length = strlen(path);

	if (length > SIZE_MAX - suffix_size)
		return PG_LIMIT;
	*out = (char *)malloc(length + suffix_size);
	if (!*out)
		return PG_NOMEM;
	memcpy(*out, path, length);
	memcpy(*out + length, suffix, suffix_size);
	return PG_OK;
}

/* A regular archive can be read without directory listing permission.
 * Avoid opening its parent when no selected sidecar exists.
 */
static pg_status pg_redo_probe(const char *path, int *native_code,
	bool prepared)
{
	char *marker = NULL;
	pg_status status = pg_redo_name(path, &marker, prepared);

	if (status != PG_OK)
		return status;
	struct stat named;
	int found = lstat(marker, &named);
	int code = errno;

	free(marker);
	if (!found)
		return PG_OK;
	if (code == ENOENT || code == ENAMETOOLONG)
		return PG_NOT_FOUND;
	*native_code = code;
	return PG_IO;
}

pg_status pg_hogg_redo_probe(const char *path, int *native_code)
{
	return pg_redo_probe(path, native_code, false);
}

pg_status pg_hogg_prepared_probe(const char *path, int *native_code)
{
	return pg_redo_probe(path, native_code, true);
}

static pg_status pg_redo_open_location(const char *path,
	pg_redo_location *location, int *native_code, bool prepared = false)
{
	char *absolute = realpath(path, NULL);

	if (!absolute)
		return errno == ENOENT ? PG_STALE : pg_redo_io(native_code);
	pg_status status = pg_native_parent_open(absolute, 0,
		&location->parent, &location->archive, native_code);

	free(absolute);
	return status == PG_OK ? pg_redo_name(location->archive,
		&location->marker, prepared) : status;
}

static pg_status pg_redo_close(const pg_redo_location *location, int fd,
	pg_status status, int *native_code)
{
	if (fd >= 0 && close(fd) && status == PG_OK)
		status = pg_redo_io(native_code);
	if (location->parent >= 0 && close(location->parent) && status == PG_OK)
		status = pg_redo_io(native_code);
	free(location->archive);
	free(location->marker);
	return status;
}

static pg_status pg_redo_target(const pg_redo_location *location, int fd,
	const struct stat *identity, struct stat *current, int *native_code)
{
	struct stat named;

	if (fstat(fd, current))
		return pg_redo_io(native_code);
	if (fstatat(location->parent, location->archive, &named,
			AT_SYMLINK_NOFOLLOW))
		return errno == ENOENT ? PG_STALE : pg_redo_io(native_code);
	if (!S_ISREG(current->st_mode) || current->st_size < 0 ||
		current->st_dev != identity->st_dev ||
		current->st_ino != identity->st_ino ||
		!pg_native_stat_same(current, &named))
		return PG_STALE;
	return PG_OK;
}

static pg_status pg_redo_write(int fd, uint64_t offset, const void *data,
	size_t size, int *native_code)
{
	const uint8_t *bytes = (const uint8_t *)data;

	if (offset > INT64_MAX || size > (uint64_t)INT64_MAX - offset)
		return PG_LIMIT;
	while (size) {
		size_t amount = size > INT_MAX ? INT_MAX : size;
		ssize_t count = pwrite(fd, bytes, amount, (off_t)offset);

		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0) {
			*native_code = count < 0 ? errno : EIO;
			return PG_IO;
		}
		bytes += count;
		offset += (uint64_t)count;
		size -= (size_t)count;
	}
	return PG_OK;
}

static pg_status pg_redo_read_bytes(int fd, uint64_t file_size, uint64_t at,
	void *bytes, size_t size, int *native_code)
{
	pg_status status = pg_read_span(fd, file_size, at, bytes, size);

	if (status == PG_IO)
		*native_code = errno;
	return status;
}

static pg_status pg_redo_random(uint8_t *token, int *native_code)
{
#ifdef _WIN32
	if (RtlGenRandom(token, PG_HOGG_REDO_TOKEN_SIZE))
		return PG_OK;
	*native_code = (int)GetLastError();
	return PG_IO;
#else
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return pg_redo_io(native_code);
	size_t remaining = PG_HOGG_REDO_TOKEN_SIZE;
	pg_status status = PG_OK;

	while (remaining) {
		ssize_t amount = read(fd, token, remaining);

		if (amount < 0 && errno == EINTR)
			continue;
		if (amount <= 0) {
			*native_code = amount < 0 ? errno : EIO;
			status = PG_IO;
			break;
		}
		token += amount;
		remaining -= (size_t)amount;
	}
	if (close(fd) && status == PG_OK)
		status = pg_redo_io(native_code);
	return status;
#endif
}

static pg_status pg_redo_datalist(int fd, uint64_t token_at,
	const uint8_t *record, uint32_t *slots, int *native_code)
{
	uint64_t at = pg_read_u64(record);
	uint32_t remaining = pg_read_u32(record + 8);
	uint8_t frame[8];
	pg_status status = pg_redo_read_bytes(fd, token_at, at, frame,
		sizeof(frame), native_code);

	if (status != PG_OK)
		return status;
	*slots = pg_read_u32(frame + 4);
	if (pg_read_u32(frame) || *slots > (remaining - 8) / 4)
		return PG_CORRUPT;
	pg_md5 hash;
	uint8_t bytes[65536], digest[16];

	pg_md5_init(&hash);
	while (remaining) {
		size_t amount = remaining < sizeof(bytes) ? remaining :
			sizeof(bytes);
		status = pg_redo_read_bytes(fd, token_at, at, bytes, amount,
			native_code);
		if (status != PG_OK)
			return status;
		pg_md5_update(&hash, bytes, amount);
		at += amount;
		remaining -= (uint32_t)amount;
	}
	pg_md5_finish(&hash, digest);
	return memcmp(digest, record + 16, 4) ? PG_CHECKSUM : PG_OK;
}

struct pg_redo_geometry {
	size_t table;
	uint32_t files;
	uint32_t eas;
	uint32_t data;
};

static pg_status pg_redo_parse_geometry(const uint8_t *header, uint64_t size,
	uint64_t token_at, pg_redo_geometry *geometry)
{
	if (size < 24 || size > UINT32_MAX || size > token_at ||
		pg_read_u32(header) != 0xdeadf00d)
		return PG_CORRUPT;
	if (pg_read_u16(header + 4) != 10)
		return PG_UNSUPPORTED;
	uint32_t op = pg_read_u16(header + 6);
	uint32_t dl = pg_read_u16(header + 20);
	uint32_t files = pg_read_u32(header + 8);
	uint32_t eas = pg_read_u32(header + 12);
	uint32_t data = pg_read_u32(header + 16);
	size_t table = 24 + op + dl;

	if (op < 8 || dl < 12 || files % 32 || eas % 16 ||
		data >= files / 32 || (uint64_t)table + files + eas != size)
		return PG_CORRUPT;
	*geometry = {table, files, eas, data};
	return PG_OK;
}

/* Verify the entire destination prefix before writing it at offset zero. */
static pg_status pg_redo_validate_image(int fd, const uint8_t *image,
	size_t size, uint64_t token_at, int *native_code)
{
	pg_redo_geometry geometry;
	pg_status status = pg_redo_parse_geometry(image, size, token_at,
		&geometry);

	if (status != PG_OK)
		return status;
	for (size_t at = 24; at < geometry.table; at++)
		if (image[at])
			return PG_CORRUPT;

	const uint8_t *records = image + geometry.table;
	const uint8_t *data_record = records + 32 * (size_t)geometry.data;
	const uint8_t *attributes = records + geometry.files;
	uint32_t data_size = pg_read_u32(data_record + 8);
	uint32_t data_ea = pg_read_u32(data_record + 28);
	uint64_t data_at = pg_read_u64(data_record);

	if (data_size < 8 || data_size == UINT32_MAX ||
		data_at < size || data_at > token_at ||
		data_size > token_at - data_at ||
		pg_read_u16(data_record + 24) != 0xfffe ||
		data_ea >= geometry.eas / 16)
		return PG_CORRUPT;
	const uint8_t *data_attr = attributes + 16 * (size_t)data_ea;

	if (pg_read_u32(data_attr + 12) & 1)
		return PG_CORRUPT;
	if (pg_read_u32(data_attr + 8))
		return PG_UNSUPPORTED;
	uint32_t slots;
	status = pg_redo_datalist(fd, token_at, data_record, &slots,
		native_code);

	if (status != PG_OK)
		return status;
	for (uint32_t i = 0; i < geometry.files / 32; i++) {
		const uint8_t *record = records + 32 * (size_t)i;
		uint64_t at = pg_read_u64(record);
		uint32_t stored = pg_read_u32(record + 8);
		uint32_t ea = pg_read_u32(record + 28);

		if (stored == UINT32_MAX)
			continue;
		if (stored && (at < size || at > token_at ||
			stored > token_at - at))
			return PG_CORRUPT;
		if (pg_read_u16(record + 24) != 0xfffe || ea == UINT32_MAX)
			continue;
		if (ea >= geometry.eas / 16)
			return PG_CORRUPT;
		const uint8_t *attr = attributes + 16 * (size_t)ea;
		uint32_t name = pg_read_u32(attr);
		uint32_t header = pg_read_u32(attr + 4);

		if ((pg_read_u32(attr + 12) & 1) ||
			(name != UINT32_MAX && name >= slots) ||
			(header != UINT32_MAX && header >= slots))
			return PG_CORRUPT;
	}
	return PG_OK;
}

static pg_status pg_redo_original_hash(int fd, uint64_t original_eof,
	uint8_t digest[16], int *native_code)
{
	uint8_t header[24];
	pg_status status = pg_redo_read_bytes(fd, original_eof, 0, header,
		sizeof(header), native_code);

	if (status != PG_OK)
		return status;
	uint32_t op = pg_read_u16(header + 6);
	uint32_t dl = pg_read_u16(header + 20);
	uint32_t files = pg_read_u32(header + 8);
	uint32_t eas = pg_read_u32(header + 12);
	uint64_t end = 24 + op + dl + (uint64_t)files + eas;

	if (pg_read_u32(header) != 0xdeadf00d ||
		pg_read_u16(header + 4) != 10 || op < 8 || dl < 12 ||
		files % 32 || eas % 16 || end > original_eof)
		return PG_CORRUPT;
	pg_table_window window = {};

	for (uint64_t at = 0; at < files; at += 32) {
		const uint8_t *row;

		status = pg_table_row(fd, original_eof, 24 + op + dl,
			files, at, 32, &window, &row);
		if (status != PG_OK) {
			if (status == PG_IO)
				*native_code = errno;
			return status;
		}
		uint64_t offset = pg_read_u64(row);
		uint32_t length = pg_read_u32(row + 8);

		if (length && length != UINT32_MAX &&
			(offset < end || offset > original_eof ||
				length > original_eof - offset))
			return PG_CORRUPT;
	}
	pg_md5 hash;
	uint8_t bytes[65536];

	pg_md5_init(&hash);
	for (uint64_t at = 0; at < end;) {
		uint64_t left = end - at;
		size_t amount = left > sizeof(bytes) ? sizeof(bytes) : left;

		status = pg_redo_read_bytes(fd, original_eof, at, bytes,
			amount, native_code);
		if (status != PG_OK)
			return status;
		pg_md5_update(&hash, bytes, amount);
		at += amount;
	}
	pg_md5_finish(&hash, digest);
	return PG_OK;
}

static uint32_t pg_redo_mtime_nsec(const struct stat *identity)
{
#if defined(__linux__)
	return (uint32_t)identity->st_mtim.tv_nsec;
#elif defined(__APPLE__)
	return (uint32_t)identity->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
	return identity->st_mtime_nsec;
#else
	(void)identity;
	return 0;
#endif
}

static bool pg_transaction_id_valid(const pg_hogg_transaction_id *id)
{
	static const pg_hogg_transaction_id zero = {};

	return id && memcmp(id->bytes, zero.bytes, sizeof(id->bytes));
}

static void pg_redo_digest(const uint8_t *header, size_t digest_at,
	const uint8_t *image, size_t size, uint8_t digest[16])
{
	pg_md5 hash;

	pg_md5_init(&hash);
	pg_md5_update(&hash, header, digest_at);
	pg_md5_update(&hash, image, size);
	pg_md5_finish(&hash, digest);
}

static void pg_redo_seal(const uint8_t digest[16], uint8_t seal[16])
{
	static const char tag[] = "applied";
	pg_md5 hash;

	pg_md5_init(&hash);
	pg_md5_update(&hash, tag, sizeof(tag));
	pg_md5_update(&hash, digest, 16);
	pg_md5_finish(&hash, seal);
}

static pg_status pg_redo_load(const pg_redo_location *location, int fd,
	const struct stat *identity, int flags, pg_redo_record *record,
	pg_hogg_redo *out, int *native_code, bool unselected = false)
{
	flags |= O_NOFOLLOW | O_CLOEXEC;
#ifdef O_NONBLOCK
	flags |= O_NONBLOCK;
#endif
	record->fd = openat(location->parent, location->marker, flags);
	if (record->fd < 0) {
		if (errno == ENOENT)
			return PG_NOT_FOUND;
		return errno == ELOOP ? PG_CONFLICT : pg_redo_io(native_code);
	}
	struct stat sidecar, target;

	if (fstat(record->fd, &sidecar))
		return pg_redo_io(native_code);
	if (!S_ISREG(sidecar.st_mode) || sidecar.st_size < PG_REDO_HEADER_SIZE)
		return PG_CORRUPT;
	pg_status status = pg_redo_target(location, fd, identity, &target,
		native_code);

	if (status != PG_OK)
		return status;
	uint8_t header[PG_PREPARE_HEADER_SIZE];
	uint64_t physical = (uint64_t)sidecar.st_size;

	status = pg_redo_read_bytes(record->fd, physical, 0, header,
		PG_REDO_HEADER_SIZE, native_code);
	if (status != PG_OK)
		return status;
	if (memcmp(header, pg_redo_magic, sizeof(pg_redo_magic)) ||
		pg_read_u32(header + 12))
		return PG_CORRUPT;
	uint32_t version = pg_read_u32(header + 8);

	if (version != 1 && version != 2)
		return PG_UNSUPPORTED;
	record->prepared = version == 2;
	if (unselected && !record->prepared)
		return PG_CORRUPT;
	if (record->prepared && (flags & O_RDWR) && target.st_nlink != 1)
		return PG_CONFLICT;
	size_t header_size = record->prepared ? PG_PREPARE_HEADER_SIZE :
		PG_REDO_HEADER_SIZE;
	size_t digest_at = record->prepared ? PG_PREPARE_DIGEST_AT :
		PG_REDO_DIGEST_AT;

	if (record->prepared) {
		status = pg_redo_read_bytes(record->fd, physical,
			PG_REDO_HEADER_SIZE, header + PG_REDO_HEADER_SIZE,
			header_size - PG_REDO_HEADER_SIZE, native_code);
		if (status != PG_OK)
			return status;
		memcpy(record->id.bytes, header + PG_PREPARE_ID_AT,
			sizeof(record->id.bytes));
		if (!pg_transaction_id_valid(&record->id) ||
			pg_read_u32(header + PG_PREPARE_RESERVED_AT))
			return PG_CORRUPT;
		record->original_eof =
			pg_read_u64(header + PG_PREPARE_ORIGINAL_EOF_AT);
	}
	if (pg_read_u64(header + 16) != (uint64_t)target.st_dev ||
		pg_read_u64(header + 24) != (uint64_t)target.st_ino)
		return PG_STALE;
	uint64_t token_at = pg_read_u64(header + 32);
	uint64_t image_size = pg_read_u64(header + 40);
	uint64_t available = physical - header_size;

	if (image_size < 24 || image_size > UINT32_MAX ||
		image_size > token_at || image_size > available ||
		available - image_size > PG_REDO_SEAL_SIZE ||
		(unselected && available != image_size) ||
		(record->prepared && record->original_eof > token_at))
		return PG_CORRUPT;
	if (image_size > SIZE_MAX)
		return PG_LIMIT;
	uint8_t geometry_header[24];
	pg_redo_geometry geometry;

	status = pg_redo_read_bytes(record->fd, physical, header_size,
		geometry_header, sizeof(geometry_header), native_code);
	if (status != PG_OK)
		return status;
	status = pg_redo_parse_geometry(geometry_header, image_size, token_at,
		&geometry);
	if (status != PG_OK)
		return status;
	uint8_t *image = (uint8_t *)malloc((size_t)image_size);

	if (!image)
		return PG_NOMEM;
	memcpy(image, geometry_header, sizeof(geometry_header));
	bool applied = false;
	auto validate = [&]() -> pg_status {
		pg_status checked = pg_redo_read_bytes(record->fd, physical,
			header_size + sizeof(geometry_header),
			image + sizeof(geometry_header),
			(size_t)image_size - sizeof(geometry_header),
			native_code);

		if (checked != PG_OK)
			return checked;
		uint8_t digest[16];

		pg_redo_digest(header, digest_at, image, (size_t)image_size,
			digest);
		if (memcmp(digest, header + digest_at, sizeof(digest)))
			return PG_CHECKSUM;
		record->seal_at = header_size + image_size;
		pg_redo_seal(digest, record->seal);
		if (available - image_size == PG_REDO_SEAL_SIZE) {
			uint8_t seal[PG_REDO_SEAL_SIZE];

			checked = pg_redo_read_bytes(record->fd, physical,
				record->seal_at, seal, sizeof(seal),
				native_code);
			if (checked != PG_OK)
				return checked;
			if (memcmp(seal, record->seal, sizeof(seal)))
				return PG_CHECKSUM;
			applied = true;
			return PG_OK;
		}
		uint64_t target_size = (uint64_t)target.st_size;
		uint8_t token[PG_HOGG_REDO_TOKEN_SIZE];

		if (target_size < sizeof(token) ||
			token_at != target_size - sizeof(token))
			return PG_STALE;
		checked = pg_redo_read_bytes(fd, target_size, token_at, token,
			sizeof(token), native_code);
		if (checked != PG_OK)
			return checked;
		if (memcmp(token, header + 48, sizeof(token)))
			return PG_CHECKSUM;
		if (unselected) {
			if (pg_read_u64(header + PG_PREPARE_MTIME_AT) !=
					(uint64_t)target.st_mtime ||
				pg_read_u32(
					header + PG_PREPARE_MTIME_NSEC_AT) !=
					pg_redo_mtime_nsec(&target))
				return PG_STALE;
			uint8_t original[16];

			checked = pg_redo_original_hash(fd,
				record->original_eof, original, native_code);
			if (checked != PG_OK)
				return checked;
			if (memcmp(original,
					header + PG_PREPARE_ORIGINAL_HASH_AT,
					sizeof(original)))
				return PG_STALE;
		}
		return pg_redo_validate_image(fd, image, (size_t)image_size,
			token_at, native_code);
	};
	status = validate();
	if (status != PG_OK) {
		free(image);
		return status;
	}
	out->image = image;
	out->size = (size_t)image_size;
	out->applied = applied;
	return PG_OK;
}

static pg_status pg_redo_result(pg_status status, pg_status cause,
	int native_code, pg_error *error)
{
	pg_native_result(status, native_code, error);
	if (error)
		error->cause = cause;
	return status;
}

static pg_status pg_redo_apply(const pg_redo_location *location,
	const pg_redo_record *record, int fd, const pg_hogg_redo *redo,
	int *native_code, pg_status *cause)
{
	if (!redo->applied) {
		pg_status status = pg_redo_write(fd, 0, redo->image, redo->size,
			native_code);

		if (status != PG_OK || fsync(fd)) {
			*cause = status == PG_OK ? pg_redo_io(native_code) :
				status;
			return PG_RECOVERY_REQUIRED;
		}
		status = pg_redo_write(record->fd, record->seal_at,
			record->seal, sizeof(record->seal), native_code);
		if (status != PG_OK) {
			*cause = status;
			return PG_COMMITTED;
		}
	}
	/* A resurrected sealed sidecar is cleanup only. A failed earlier
	 * flush may have left a complete seal, so flush before every unlink.
	 */
	if (fsync(record->fd)) {
		*cause = pg_redo_io(native_code);
		return PG_COMMITTED;
	}
	struct stat opened, named;

	if (fstat(record->fd, &opened) ||
		fstatat(location->parent, location->marker, &named,
			AT_SYMLINK_NOFOLLOW)) {
		*cause = pg_redo_io(native_code);
		return PG_COMMITTED;
	}
	if (!pg_native_stat_same(&opened, &named)) {
		*cause = PG_STALE;
		return PG_COMMITTED;
	}
	if (unlinkat(location->parent, location->marker, 0) ||
		fsync(location->parent)) {
		*cause = pg_redo_io(native_code);
		return PG_COMMITTED;
	}
	return PG_OK;
}

pg_status pg_hogg_redo_read(const char *path, int fd,
	const struct stat *identity, pg_hogg_redo *out, int *native_code)
{
	*out = {};
	*native_code = 0;
	pg_status status = pg_hogg_redo_probe(path, native_code);

	if (status != PG_OK)
		return status;
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	record.fd = -1;

	status = pg_redo_open_location(path, &location, native_code);
	if (status == PG_OK)
		status = pg_redo_load(&location, fd, identity, O_RDONLY,
			&record, out, native_code);
	status = pg_redo_close(&location, record.fd, status, native_code);
	if (status != PG_OK) {
		free(out->image);
		*out = {};
	}
	return status;
}

static int pg_redo_select(int parent, const char *temp, const char *marker)
{
#ifdef _WIN32
	char *from = pg_win_at_path(parent, temp);
	char *to = pg_win_at_path(parent, marker);
	WCHAR *old_path = from ? pg_win_utf16(from) : NULL;
	WCHAR *new_path = to ? pg_win_utf16(to) : NULL;
	int result = -1;

	if (old_path && new_path) {
		if (MoveFileExW(old_path, new_path, MOVEFILE_WRITE_THROUGH))
			result = 0;
		else
			pg_win_errno(GetLastError());
	}
	free(old_path);
	free(new_path);
	free(from);
	free(to);
	return result;
#else
	return linkat(parent, temp, parent, marker, 0);
#endif
}

static pg_status pg_redo_select_record(const pg_redo_location *location,
	const char *from, pg_redo_record *record, int *native_code)
{
	struct stat expected;

	if (fstat(record->fd, &expected))
		return pg_redo_io(native_code);
	if (pg_redo_select(location->parent, from, location->marker)) {
		int code = errno;
		struct stat named;

		*native_code = code;
		if (!fstatat(location->parent, location->marker, &named,
				AT_SYMLINK_NOFOLLOW) &&
			pg_native_stat_same(&expected, &named))
			return PG_INDETERMINATE;
		return code == EEXIST ? PG_EXISTS : PG_IO;
	}
	struct stat named;

	if (fstatat(location->parent, location->marker, &named,
			AT_SYMLINK_NOFOLLOW)) {
		*native_code = errno;
		return PG_INDETERMINATE;
	}
	if (!pg_native_stat_same(&expected, &named))
		return PG_INDETERMINATE;
#ifdef _WIN32
	/* The renamed handle can retain a stale volume identity. */
	int selected = openat(location->parent, location->marker,
		O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	struct stat opened;

	if (selected < 0) {
		*native_code = errno;
		return PG_INDETERMINATE;
	}
	if (fstat(selected, &opened)) {
		*native_code = errno;
		close(selected);
		return PG_INDETERMINATE;
	}
	if (!pg_native_stat_same(&expected, &opened)) {
		close(selected);
		return PG_INDETERMINATE;
	}
	int previous = record->fd;

	record->fd = selected;
	if (close(previous)) {
		*native_code = errno;
		return PG_INDETERMINATE;
	}
#endif
	return PG_OK;
}

static pg_status pg_redo_present_at(const pg_redo_location *location,
	const char *name, int *native_code)
{
	struct stat ignored;

	if (!fstatat(location->parent, name, &ignored, AT_SYMLINK_NOFOLLOW))
		return PG_OK;
	return errno == ENOENT ? PG_NOT_FOUND : pg_redo_io(native_code);
}

static pg_status pg_redo_check_available(const pg_redo_location *location,
	bool prepare, int *native_code)
{
	char *other = NULL;
	pg_status status = pg_redo_name(location->archive, &other, !prepare);

	if (status != PG_OK)
		return status;
	status = pg_redo_present_at(location,
		prepare ? other : location->marker, native_code);
	if (status == PG_OK)
		status = PG_RECOVERY_REQUIRED;
	else if (status == PG_NOT_FOUND) {
		status = pg_redo_present_at(location,
			prepare ? location->marker : other, native_code);
		if (status == PG_OK)
			status = PG_BUSY;
		else if (status == PG_NOT_FOUND)
			status = PG_OK;
	}
	free(other);
	return status;
}

static pg_status pg_redo_save(const char *path, int fd,
	const struct stat *identity, const uint8_t *image, size_t image_size,
	uint64_t token_at, uint64_t original_eof,
	const pg_hogg_transaction_id *id, pg_error *error)
{
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	record.fd = -1;
	int native_code = 0, temp_cleanup = 0;
	pg_status cause = PG_OK;
	char temp[sizeof(".piggle-redo-") + 32] = ".piggle-redo-";
	bool temp_created = false;
	auto commit = [&]() -> pg_status {
		pg_status status = pg_redo_open_location(path, &location,
			&native_code, id != NULL);

		if (status != PG_OK)
			return status;
		struct stat target;

		status = pg_redo_target(&location, fd, identity, &target,
			&native_code);
		if (status != PG_OK)
			return status;
		if (target.st_nlink != 1)
			return PG_CONFLICT;
		status = pg_redo_check_available(&location, id != NULL,
			&native_code);
		if (status != PG_OK)
			return status;
		if (token_at != (uint64_t)target.st_size)
			return PG_STALE;
		status = pg_redo_validate_image(fd, image, image_size, token_at,
			&native_code);
		if (status != PG_OK)
			return status;
		uint8_t header[PG_PREPARE_HEADER_SIZE] = {};
		size_t header_size = id ? PG_PREPARE_HEADER_SIZE :
			PG_REDO_HEADER_SIZE;
		size_t digest_at = id ? PG_PREPARE_DIGEST_AT :
			PG_REDO_DIGEST_AT;

		memcpy(header, pg_redo_magic, sizeof(pg_redo_magic));
		pg_wire_u32(header + 8, id ? 2 : 1);
		pg_wire_u64(header + 16, (uint64_t)target.st_dev);
		pg_wire_u64(header + 24, (uint64_t)target.st_ino);
		pg_wire_u64(header + 32, token_at);
		pg_wire_u64(header + 40, image_size);
		status = pg_redo_random(header + 48, &native_code);
		if (status != PG_OK)
			return status;
		for (size_t i = 0; i < 16; i++) {
			static const char hex[] = "0123456789abcdef";
			uint8_t byte = header[48 + i];
			size_t at = sizeof(".piggle-redo-") - 1 + 2 * i;

			temp[at] = hex[byte >> 4];
			temp[at + 1] = hex[byte & 15];
		}
		int flags = O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;

		record.fd = openat(location.parent, temp, flags, 0600);
		if (record.fd < 0)
			return pg_redo_io(&native_code);
		temp_created = true;
		if (id) {
			memcpy(header + PG_PREPARE_ID_AT, id->bytes,
				sizeof(id->bytes));
			pg_wire_u64(header + PG_PREPARE_ORIGINAL_EOF_AT,
				original_eof);
			status = pg_redo_original_hash(fd, original_eof,
				header + PG_PREPARE_ORIGINAL_HASH_AT,
				&native_code);
			if (status == PG_OK)
				status = pg_redo_write(fd, token_at,
					header + 48,
					PG_HOGG_REDO_TOKEN_SIZE, &native_code);
			if (status != PG_OK)
				return status;
			if (fsync(fd))
				return pg_redo_io(&native_code);
			status = pg_redo_target(&location, fd, identity,
				&target, &native_code);
			if (status != PG_OK)
				return status;
			pg_wire_u64(header + PG_PREPARE_MTIME_AT,
				(uint64_t)target.st_mtime);
			pg_wire_u32(header + PG_PREPARE_MTIME_NSEC_AT,
				pg_redo_mtime_nsec(&target));
		}
		pg_redo_digest(header, digest_at, image, image_size,
			header + digest_at);
		pg_redo_seal(header + digest_at, record.seal);
		record.seal_at = header_size + image_size;
		status = pg_redo_write(record.fd, 0, header, header_size,
			&native_code);
		if (status == PG_OK)
			status = pg_redo_write(record.fd, header_size, image,
				image_size, &native_code);
		if (status == PG_OK && !id)
			status = pg_redo_write(fd, token_at, header + 48,
				PG_HOGG_REDO_TOKEN_SIZE, &native_code);
		if (status != PG_OK)
			return status;
		if ((!id && fsync(fd)) || fsync(record.fd))
			return pg_redo_io(&native_code);
		struct stat ready;

		status = pg_redo_target(&location, fd, identity, &ready,
			&native_code);
		if (status != PG_OK)
			return status;
		if (ready.st_nlink != 1)
			return PG_CONFLICT;
		if ((uint64_t)ready.st_size !=
			token_at + PG_HOGG_REDO_TOKEN_SIZE ||
			(id && !pg_native_stat_same(&target, &ready)))
			return PG_STALE;
		status = pg_redo_select_record(&location, temp, &record,
			&native_code);
		if (status != PG_OK) {
			if (status == PG_INDETERMINATE)
				cause = PG_IO;
			if (status == PG_EXISTS)
				return id ? PG_BUSY : PG_RECOVERY_REQUIRED;
			return status;
		}
#ifndef _WIN32
		if (unlinkat(location.parent, temp, 0))
			temp_cleanup = errno;
#endif
		temp_created = false;
		if (fsync(location.parent)) {
			cause = pg_redo_io(&native_code);
			return PG_INDETERMINATE;
		}
		if (id)
			return PG_OK;
		pg_hogg_redo redo = {(uint8_t *)image, image_size, 0};

		return pg_redo_apply(&location, &record, fd, &redo,
			&native_code, &cause);
	};
	pg_status status = commit();

	if (temp_created)
		unlinkat(location.parent, temp, 0);
	pg_status closed = pg_redo_close(&location, record.fd, status,
		&native_code);

	if (status == PG_OK && closed != PG_OK) {
		cause = PG_IO;
		status = id ? PG_INDETERMINATE : PG_COMMITTED;
	}
	if (status == PG_OK && temp_cleanup) {
		native_code = temp_cleanup;
		cause = PG_IO;
		status = id ? PG_INDETERMINATE : PG_COMMITTED;
	}
	return pg_redo_result(status, cause == PG_OK ? status : cause,
		native_code, error);
}

pg_status pg_hogg_redo_commit(const char *path, int fd,
	const struct stat *identity, const uint8_t *image, size_t image_size,
	uint64_t token_at, pg_error *error)
{
	return pg_redo_save(path, fd, identity, image, image_size, token_at,
		0, NULL, error);
}

pg_status pg_hogg_prepare_save(const char *path, int fd,
	const struct stat *identity, uint64_t original_eof,
	const uint8_t *image, size_t image_size, uint64_t token_at,
	const pg_hogg_transaction_id *id, pg_error *error)
{
	if (!pg_transaction_id_valid(id) || original_eof > token_at)
		return pg_result(PG_INVALID, error);
	return pg_redo_save(path, fd, identity, image, image_size, token_at,
		original_eof, id, error);
}

static pg_status pg_redo_check_named_record(const pg_redo_location *location,
	const char *name, const pg_redo_record *record, int *native_code)
{
	struct stat opened, named;

	if (fstat(record->fd, &opened))
		return pg_redo_io(native_code);
	if (fstatat(location->parent, name, &named, AT_SYMLINK_NOFOLLOW))
		return errno == ENOENT ? PG_NOT_FOUND : pg_redo_io(native_code);
	return pg_native_stat_same(&opened, &named) ? PG_OK : PG_STALE;
}

/* POSIX selection creates a second link. The selected name must be durable
 * before we drop the prepare name or touch live metadata. */
static pg_status pg_redo_drop_prepared_alias(const pg_redo_location *location,
	const pg_redo_record *record, int *native_code)
{
	if (!record->prepared)
		return PG_OK;
	char *name = NULL;
	pg_status status = pg_redo_name(location->archive, &name, true);

	if (status != PG_OK)
		return status;
	status = pg_redo_check_named_record(location, name, record,
		native_code);
	if (status == PG_OK && unlinkat(location->parent, name, 0))
		status = pg_redo_io(native_code);
	free(name);
	return status == PG_NOT_FOUND ? PG_OK : status;
}

static pg_status pg_redo_apply_selected(const pg_redo_location *location,
	const pg_redo_record *record, int fd, const pg_hogg_redo *redo,
	bool newly_selected, int *native_code, pg_status *cause)
{
	if (!redo->applied && fsync(location->parent)) {
		*cause = pg_redo_io(native_code);
		return newly_selected ? PG_INDETERMINATE : PG_RECOVERY_REQUIRED;
	}
	*cause = pg_redo_drop_prepared_alias(location, record, native_code);
	if (*cause != PG_OK)
		return redo->applied ? PG_COMMITTED : PG_RECOVERY_REQUIRED;
	return pg_redo_apply(location, record, fd, redo, native_code, cause);
}

pg_status pg_hogg_redo_recover(const char *path, int fd,
	const struct stat *identity, pg_error *error)
{
	int native_code = 0;
	pg_status status = pg_hogg_redo_probe(path, &native_code);

	if (status != PG_OK)
		return pg_native_result(status, native_code, error);
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	record.fd = -1;
	pg_hogg_redo redo = {};
	pg_status cause = PG_OK;

	status = pg_redo_open_location(path, &location, &native_code);
	if (status == PG_OK)
		status = pg_redo_load(&location, fd, identity, O_RDWR,
			&record, &redo, &native_code);
	if (status == PG_OK)
		status = pg_redo_apply_selected(&location, &record, fd, &redo,
			false, &native_code, &cause);
	free(redo.image);
	pg_status closed = pg_redo_close(&location, record.fd, status,
		&native_code);

	if (status == PG_OK && closed != PG_OK) {
		cause = PG_IO;
		status = PG_COMMITTED;
	}
	return pg_redo_result(status, cause == PG_OK ? status : cause,
		native_code, error);
}

static pg_status pg_prepared_lock(pg_context *context, const char *path,
	pg_redo_location *location, int *fd, struct stat *identity,
	int *native_code)
{
	pg_status status = PG_OK;
	char *absolute = pg_native_absolute(path, &status, native_code);

	if (!absolute)
		return status;
	status = pg_native_parent_open(absolute, 0, &location->parent,
		&location->archive, native_code);
	free(absolute);
	if (status != PG_OK)
		return status;
	status = pg_redo_name(location->archive, &location->marker, false);
	if (status != PG_OK)
		return status;
	struct stat named;

	if (fstatat(location->parent, location->archive, &named,
			AT_SYMLINK_NOFOLLOW))
		return errno == ENOENT ? PG_NOT_FOUND : pg_redo_io(native_code);
	if (!S_ISREG(named.st_mode) || named.st_nlink != 1)
		return PG_CONFLICT;
	int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC;
#ifdef O_NONBLOCK
	flags |= O_NONBLOCK;
#endif
	*fd = openat(location->parent, location->archive, flags);
	if (*fd < 0) {
		*native_code = errno;
		return errno == EACCES || errno == EROFS ? PG_READ_ONLY : PG_IO;
	}
	if (fstat(*fd, identity))
		return pg_redo_io(native_code);
	if (!pg_native_stat_same(&named, identity))
		return PG_STALE;
	for (pg_source *source = context->sources; source;
			source = source->next_in_context) {
		if (source->identity.st_dev == identity->st_dev &&
			source->identity.st_ino == identity->st_ino)
			return PG_BUSY;
	}
	status = pg_native_writer_lease(*fd, native_code);
	if (status != PG_OK)
		return status;
	struct stat locked;

	status = pg_redo_target(location, *fd, identity, &locked, native_code);
	if (status != PG_OK)
		return status;
	if (!pg_native_stat_same(identity, &locked))
		return PG_STALE;
	return locked.st_nlink == 1 ? PG_OK : PG_CONFLICT;
}

static pg_status pg_prepared_discard_locked(
	const pg_redo_location *location, const pg_redo_record *record,
	int fd, const struct stat *identity, int *native_code, pg_status *cause)
{
	if (unlinkat(location->parent, location->marker, 0))
		return pg_redo_io(native_code);
	if (fsync(location->parent)) {
		*cause = pg_redo_io(native_code);
		return PG_INDETERMINATE;
	}
	struct stat current;

	*cause = pg_redo_target(location, fd, identity, &current, native_code);
	if (*cause == PG_OK && !pg_native_stat_same(identity, &current))
		*cause = PG_STALE;
	if (*cause == PG_OK && current.st_nlink != 1)
		*cause = PG_CONFLICT;
	if (*cause == PG_OK)
		*cause = pg_native_truncate(fd, record->original_eof,
			native_code);
	if (*cause == PG_OK && fsync(fd))
		*cause = pg_redo_io(native_code);
	return *cause == PG_OK ? PG_OK : PG_COMMITTED;
}

enum pg_transaction_action { PG_APPLY, PG_DISCARD, PG_CHECK };

static pg_status pg_prepared_finish_locked(const char *path,
	const pg_redo_location *location, int fd, const struct stat *identity,
	const pg_hogg_transaction_id *id, pg_transaction_action action,
	pg_redo_record *record, pg_hogg_redo *redo,
	int *native_code, pg_status *cause, pg_hogg_transaction_info *info)
{
	pg_status status = pg_redo_load(location, fd, identity, O_RDWR,
		record, redo, native_code);

	if (status == PG_OK) {
		if (!record->prepared)
			return PG_RECOVERY_REQUIRED;
		if (memcmp(record->id.bytes, id->bytes, sizeof(id->bytes)))
			return PG_CONFLICT;
		if (action == PG_CHECK) {
			info->state = PG_HOGG_TRANSACTION_SELECTED;
			return PG_OK;
		}
		return action == PG_APPLY ? pg_redo_apply_selected(location,
			record, fd, redo, false, native_code, cause) :
			PG_RECOVERY_REQUIRED;
	}
	if (status != PG_NOT_FOUND)
		return status;
	char *name = NULL;

	status = pg_redo_name(location->archive, &name, true);
	if (status != PG_OK)
		return status;
	pg_redo_location prepared = {
		location->parent, location->archive, name};
	status = pg_redo_load(&prepared, fd, identity, O_RDWR, record, redo,
		native_code, true);
	if (status == PG_OK &&
		memcmp(record->id.bytes, id->bytes, sizeof(id->bytes)))
		status = PG_CONFLICT;
	if (status == PG_OK)
		status = pg_redo_check_named_record(&prepared, name, record,
			native_code);
	struct stat current = {};

	if (status == PG_OK)
		status = pg_redo_target(location, fd, identity, &current,
			native_code);
	if (status == PG_OK && !pg_native_stat_same(identity, &current))
		status = PG_STALE;
	if (status == PG_OK && current.st_nlink != 1)
		status = PG_CONFLICT;
	if (status == PG_OK && action == PG_CHECK)
		info->state = PG_HOGG_TRANSACTION_PREPARED;
	if (status == PG_OK && action != PG_CHECK) {
		status = pg_hogg_session_remove(path, fd, identity, id,
			native_code);
		if (status == PG_NOT_FOUND)
			status = PG_OK;
	}
	if (status == PG_OK && action == PG_DISCARD)
		status = pg_prepared_discard_locked(&prepared, record, fd,
			identity, native_code, cause);
	else if (status == PG_OK && action == PG_APPLY) {
		status = pg_redo_select_record(location, name, record,
			native_code);
		if (status == PG_OK)
			status = pg_redo_apply_selected(location, record, fd,
				redo, true, native_code, cause);
		else if (status == PG_INDETERMINATE)
			*cause = PG_IO;
		else if (status == PG_EXISTS)
			status = PG_RECOVERY_REQUIRED;
	}
	free(name);
	return status;
}

static pg_status pg_session_finish_locked(const char *path,
	const pg_redo_location *location, int fd, const struct stat *identity,
	const pg_hogg_transaction_id *id, pg_transaction_action action,
	pg_hogg_transaction_info *info, int *native_code);

static pg_status pg_transaction_finish(pg_context *context, const char *path,
	const pg_hogg_transaction_id *id, pg_transaction_action action,
	pg_hogg_transaction_info *info, pg_error *error)
{
	if (!context || !path || !*path || !pg_transaction_id_valid(id))
		return pg_result(PG_INVALID, error);
	pg_context_lock(context);
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	record.fd = -1;
	pg_hogg_redo redo = {};
	struct stat identity;
	int fd = -1, native_code = 0;
	pg_status cause = PG_OK;
	pg_status status = pg_prepared_lock(context, path, &location, &fd,
		&identity, &native_code);

	if (status == PG_OK) {
		status = pg_prepared_finish_locked(path, &location, fd,
			&identity, id, action, &record, &redo, &native_code,
			&cause, info);
		/* Only fall back when neither publication record was opened. */
		if (status == PG_NOT_FOUND && record.fd < 0)
			status = pg_session_finish_locked(path, &location, fd,
				&identity, id, action, info, &native_code);
	}
	free(redo.image);
	if (fd >= 0 && close(fd) && status == PG_OK) {
		cause = pg_redo_io(&native_code);
		status = action == PG_CHECK ? PG_IO : PG_COMMITTED;
	}
	pg_status closed = pg_redo_close(&location, record.fd, status,
		&native_code);

	if (status == PG_OK && closed != PG_OK) {
		cause = closed;
		status = action == PG_CHECK ? closed : PG_COMMITTED;
	}
	pg_context_unlock(context);
	return pg_redo_result(status, cause == PG_OK ? status : cause,
		native_code, error);
}

enum {
	PG_SESSION_HEADER = 104,
	PG_SESSION_RECORD = 96,
	PG_SESSION_SIZE = PG_SESSION_HEADER + 2 * PG_SESSION_RECORD
};

static_assert((int)PG_SESSION_SIZE == (int)PG_HOGG_SESSION_FILE_OVERHEAD);

static const char pg_session_suffix[] = ".piggle-batch";
static const uint8_t pg_session_magic[8] = {'P', 'G', 'H', 'B', 'A', 'T', 3};

static pg_status pg_session_name(const char *path, char **out)
{
	size_t length = strlen(path);

	if (length > SIZE_MAX - sizeof(pg_session_suffix))
		return PG_LIMIT;
	*out = (char *)malloc(length + sizeof(pg_session_suffix));
	if (!*out)
		return PG_NOMEM;
	memcpy(*out, path, length);
	memcpy(*out + length, pg_session_suffix, sizeof(pg_session_suffix));
	return PG_OK;
}

pg_status pg_hogg_session_probe(const char *path, int *native_code)
{
	char *name = NULL;
	pg_status status = pg_session_name(path, &name);

	if (status != PG_OK)
		return status;
	struct stat ignored;
	int found = lstat(name, &ignored);
	int saved = errno;

	free(name);
	if (!found)
		return PG_OK;
	if (saved == ENOENT || saved == ENAMETOOLONG)
		return PG_NOT_FOUND;
	*native_code = saved;
	return PG_IO;
}

static pg_status pg_session_location(const char *path,
	pg_redo_location *location, int *native_code)
{
	pg_status status = pg_redo_open_location(path, location, native_code);

	if (status != PG_OK)
		return status;
	free(location->marker);
	location->marker = NULL;
	return pg_session_name(location->archive, &location->marker);
}

static void pg_session_pack(uint8_t *row, const uint8_t *header,
	const pg_hogg_session *session, uint64_t sequence)
{
	pg_wire_u64(row, sequence);
	pg_wire_u64(row + 8, session->length);
	pg_wire_u64(row + 16, session->completed);
	pg_wire_u64(row + 24, session->partial);
	pg_wire_u64(row + 32, session->metadata_length);
	pg_wire_u64(row + 40, session->stamp_valid);
	for (size_t i = 0; i < 4; i++)
		pg_wire_u64(row + 48 + 8 * i, session->stamp[i]);
	pg_redo_digest(header, PG_SESSION_HEADER, row, 80, row + 80);
}

static pg_status pg_session_open(const pg_redo_location *location,
	int flags, int *fd, uint8_t *bytes, struct stat *marker,
	int *native_code)
{
	flags |= O_NOFOLLOW | O_CLOEXEC;
#ifdef O_NONBLOCK
	flags |= O_NONBLOCK;
#endif
	*fd = openat(location->parent, location->marker, flags);
	if (*fd < 0) {
		if (errno == ENOENT)
			return PG_NOT_FOUND;
		return errno == ELOOP ? PG_CONFLICT : pg_redo_io(native_code);
	}
	if (fstat(*fd, marker))
		return pg_redo_io(native_code);
	if (!S_ISREG(marker->st_mode) || marker->st_size < PG_SESSION_SIZE)
		return PG_CORRUPT;
	return pg_redo_read_bytes(*fd, PG_SESSION_SIZE, 0, bytes,
		PG_SESSION_SIZE, native_code);
}

static pg_status pg_session_decode(const uint8_t *bytes,
	const struct stat *identity, const pg_hogg_transaction_id *id,
	pg_hogg_session *out)
{
	uint8_t checksum[16];

	if (memcmp(bytes, pg_session_magic, sizeof(pg_session_magic)))
		return PG_CORRUPT;
	pg_redo_digest(bytes, 88, bytes, 0, checksum);
	if (memcmp(checksum, bytes + 88, sizeof(checksum)))
		return PG_CHECKSUM;
	if (memcmp(bytes + 8, id->bytes, sizeof(id->bytes)))
		return PG_CONFLICT;
	if (pg_read_u64(bytes + 24) != (uint64_t)identity->st_dev ||
		pg_read_u64(bytes + 32) != (uint64_t)identity->st_ino)
		return PG_STALE;
	out->id = *id;
	out->original_length = pg_read_u64(bytes + 40);
	memcpy(out->plan, bytes + 64, sizeof(out->plan));
	out->metadata_capacity = pg_read_u64(bytes + 80);
	uint64_t available = (uint64_t)out->marker.st_size - PG_SESSION_SIZE;

	if (available > out->metadata_capacity)
		return PG_CORRUPT;
	for (size_t i = 0; i < 2; i++) {
		const uint8_t *row = bytes + PG_SESSION_HEADER +
			i * PG_SESSION_RECORD;
		uint64_t version = pg_read_u64(row);

		if (version <= out->sequence || (version - 1) % 2 != i)
			continue;
		pg_redo_digest(bytes, PG_SESSION_HEADER, row, 80, checksum);
		if (memcmp(checksum, row + 80, sizeof(checksum)))
			continue;
		uint64_t metadata = pg_read_u64(row + 32);
		uint64_t valid = pg_read_u64(row + 40);

		if (metadata > available || valid > 1)
			continue;
		out->sequence = version;
		out->length = pg_read_u64(row + 8);
		out->completed = pg_read_u64(row + 16);
		out->partial = pg_read_u64(row + 24);
		out->metadata_length = metadata;
		out->stamp_valid = valid != 0;
		for (size_t n = 0; n < 4; n++)
			out->stamp[n] = pg_read_u64(row + 48 + 8 * n);
	}
	if (!out->sequence || out->length < out->original_length)
		return PG_CORRUPT;
	return out->length <= (uint64_t)identity->st_size ? PG_OK : PG_STALE;
}

pg_status pg_hogg_session_load(const char *path, int fd,
	const struct stat *identity, const pg_hogg_transaction_id *id,
	pg_hogg_session *out, int *native_code)
{
	pg_redo_location location = {-1, NULL, NULL};
	pg_status status = pg_session_location(path, &location, native_code);
	int marker = -1;
	uint8_t bytes[PG_SESSION_SIZE];
	struct stat current;

	*out = {};
	if (status == PG_OK)
		status = pg_redo_target(&location, fd, identity, &current,
			native_code);
	if (status == PG_OK)
		status = pg_session_open(&location, O_RDONLY, &marker, bytes,
			&out->marker, native_code);
	if (status == PG_OK)
		status = pg_session_decode(bytes, &current, id, out);
	if (status == PG_OK) {
		uint8_t original[16];

		status = pg_redo_original_hash(fd, out->original_length,
			original, native_code);
		if (status == PG_OK && memcmp(original, bytes + 48,
				sizeof(original)))
			status = PG_STALE;
	}
	return pg_redo_close(&location, marker, status, native_code);
}

static bool pg_session_stamp(int fd, const struct stat *file,
	uint64_t stamp[4])
{
#ifdef _WIN32
	FILE_BASIC_INFO basic;

	if (!GetFileInformationByHandleEx((HANDLE)_get_osfhandle(fd),
			FileBasicInfo, &basic, sizeof(basic)))
		return false;
	stamp[0] = (uint64_t)basic.LastWriteTime.QuadPart;
	stamp[1] = 0;
	stamp[2] = (uint64_t)basic.ChangeTime.QuadPart;
	stamp[3] = 0;
#elif defined(__linux__)
	stamp[0] = (uint64_t)file->st_mtim.tv_sec;
	stamp[1] = (uint64_t)file->st_mtim.tv_nsec;
	stamp[2] = (uint64_t)file->st_ctim.tv_sec;
	stamp[3] = (uint64_t)file->st_ctim.tv_nsec;
#elif defined(__APPLE__)
	stamp[0] = (uint64_t)file->st_mtimespec.tv_sec;
	stamp[1] = (uint64_t)file->st_mtimespec.tv_nsec;
	stamp[2] = (uint64_t)file->st_ctimespec.tv_sec;
	stamp[3] = (uint64_t)file->st_ctimespec.tv_nsec;
#else
	(void)stamp;
	return false;
#endif
	(void)fd;
	(void)file;
	return stamp[0] && stamp[2];
}

pg_status pg_hogg_session_create(const char *path, int fd,
	const struct stat *identity, pg_hogg_session *session, int *native_code)
{
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	pg_status status = pg_session_location(path, &location, native_code);
	struct stat current = {};
	char temp[sizeof(".piggle-batch-") + 32] = ".piggle-batch-";
	uint8_t random[PG_HOGG_REDO_TOKEN_SIZE];
	uint8_t bytes[PG_SESSION_SIZE] = {};
	bool created = false;

	record.fd = -1;
	if (status == PG_OK)
		status = pg_redo_target(&location, fd, identity, &current,
			native_code);
	if (status == PG_OK && (!pg_native_stat_same(&current, identity) ||
			current.st_nlink != 1))
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_redo_original_hash(fd, session->original_length,
			bytes + 48, native_code);
	if (status == PG_OK)
		status = pg_redo_random(random, native_code);
	if (status == PG_OK) {
		for (size_t i = 0; i < 16; i++) {
			static const char hex[] = "0123456789abcdef";
			size_t at = sizeof(".piggle-batch-") - 1 + 2 * i;

			temp[at] = hex[random[i] >> 4];
			temp[at + 1] = hex[random[i] & 15];
		}
		record.fd = openat(location.parent, temp,
			O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC,
			0600);
		if (record.fd < 0)
			status = pg_redo_io(native_code);
		else
			created = true;
	}
	if (status == PG_OK) {
		memcpy(bytes, pg_session_magic, sizeof(pg_session_magic));
		memcpy(bytes + 8, session->id.bytes, sizeof(session->id.bytes));
		pg_wire_u64(bytes + 24, (uint64_t)current.st_dev);
		pg_wire_u64(bytes + 32, (uint64_t)current.st_ino);
		pg_wire_u64(bytes + 40, session->original_length);
		memcpy(bytes + 64, session->plan, sizeof(session->plan));
		pg_wire_u64(bytes + 80, session->metadata_capacity);
		pg_redo_digest(bytes, 88, bytes, 0, bytes + 88);
		session->stamp_valid =
			pg_session_stamp(fd, &current, session->stamp);
		pg_session_pack(bytes + PG_SESSION_HEADER, bytes, session, 1);
		status = pg_redo_write(record.fd, 0, bytes, sizeof(bytes),
			native_code);
		if (status == PG_OK && fsync(record.fd))
			status = pg_redo_io(native_code);
	}
	if (status == PG_OK) {
		status = pg_redo_select_record(&location, temp, &record,
			native_code);
		if (status == PG_EXISTS)
			status = PG_BUSY;
	}
	if (created)
		unlinkat(location.parent, temp, 0);
	if (status == PG_OK) {
		session->sequence = 1;
		if (fstat(record.fd, &session->marker) ||
			fsync(location.parent)) {
			*native_code = errno;
			status = PG_INDETERMINATE;
		}
	}
	return pg_redo_close(&location, record.fd, status, native_code);
}

pg_status pg_hogg_session_checkpoint(const char *path, int fd,
	const struct stat *identity, pg_hogg_session *session,
	const void *metadata, int *native_code)
{
	if (session->sequence == UINT64_MAX)
		return PG_LIMIT;
	pg_redo_location location = {-1, NULL, NULL};
	pg_status status = pg_session_location(path, &location, native_code);
	pg_hogg_session previous = {};
	int marker = -1;
	uint8_t bytes[PG_SESSION_SIZE];
	struct stat current = {};

	if (status == PG_OK)
		status = pg_redo_target(&location, fd, identity, &current,
			native_code);
	if (status == PG_OK && (current.st_nlink != 1 ||
	    !pg_native_stat_same(&current, identity)))
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_session_open(&location, O_RDWR, &marker, bytes,
			&previous.marker, native_code);
	if (status == PG_OK &&
		(previous.marker.st_dev != session->marker.st_dev ||
			previous.marker.st_ino != session->marker.st_ino))
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_session_decode(bytes, &current, &session->id,
			&previous);
	if (status == PG_OK && (previous.sequence != session->sequence ||
		session->length > (uint64_t)current.st_size ||
		previous.original_length != session->original_length ||
		memcmp(previous.plan, session->plan, sizeof(previous.plan)) ||
		session->metadata_length > previous.metadata_capacity))
		status = PG_STALE;
	if (status == PG_OK &&
		session->metadata_length > previous.metadata_length) {
		uint64_t additional =
			session->metadata_length - previous.metadata_length;

		if (!metadata || additional > SIZE_MAX ||
			previous.metadata_length > SIZE_MAX)
			status = PG_INVALID;
		else
			status = pg_redo_write(marker,
				PG_SESSION_SIZE + previous.metadata_length,
				(const uint8_t *)metadata +
					(size_t)previous.metadata_length,
				(size_t)additional, native_code);
		if (status == PG_OK && fsync(marker))
			status = pg_redo_io(native_code);
	}
	if (status == PG_OK && fsync(fd))
		status = pg_redo_io(native_code);
	if (status == PG_OK)
		status = pg_redo_target(&location, fd, identity, &current,
			native_code);
#ifdef _WIN32
	/* Flushing our own staged writes can advance LastWriteTime. */
	if (status == PG_OK && (current.st_nlink != 1 ||
	    current.st_size != identity->st_size))
		status = PG_STALE;
#else
	if (status == PG_OK && !pg_native_stat_same(&current, identity))
		status = PG_STALE;
#endif
	if (status == PG_OK) {
		uint8_t row[PG_SESSION_RECORD];
		uint64_t sequence = session->sequence + 1;
		uint64_t offset = PG_SESSION_HEADER +
			((sequence - 1) % 2) * PG_SESSION_RECORD;

		session->stamp_valid = session->length ==
			(uint64_t)current.st_size &&
			pg_session_stamp(fd, &current, session->stamp);
		pg_session_pack(row, bytes, session, sequence);
		status = pg_redo_write(marker, offset, row, sizeof(row),
			native_code);
		if (status != PG_OK || fsync(marker)) {
			if (status == PG_OK)
				*native_code = errno;
			status = PG_INDETERMINATE;
		} else {
			session->sequence = sequence;
		}
	}
	return pg_redo_close(&location, marker, status, native_code);
}

static pg_status pg_session_observe(const pg_redo_location *location,
	int fd, const struct stat *identity, const pg_hogg_session *session,
	int *stable, int *native_code)
{
	struct stat current;
	pg_status status = pg_redo_target(location, fd, identity, &current,
		native_code);

	*stable = 0;
	if (status == PG_OK && session->stamp_valid &&
		session->length == (uint64_t)current.st_size) {
		uint64_t stamp[4];

		*stable = pg_session_stamp(fd, &current, stamp) &&
			!memcmp(stamp, session->stamp, sizeof(stamp));
	}
	return status;
}

pg_status pg_hogg_session_metadata(const char *path,
	const pg_hogg_session *session, void *buffer, int *native_code)
{
	if (!session->metadata_length)
		return PG_OK;
	if (!buffer || session->metadata_length > SIZE_MAX)
		return PG_INVALID;
	pg_redo_location location = {-1, NULL, NULL};
	pg_status status = pg_session_location(path, &location, native_code);
	int marker = -1;
	uint8_t bytes[PG_SESSION_SIZE];
	struct stat current = {};

	if (status == PG_OK)
		status = pg_session_open(&location, O_RDONLY, &marker, bytes,
			&current, native_code);
	if (status == PG_OK && !pg_native_stat_same(&session->marker, &current))
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_redo_read_bytes(marker, (uint64_t)current.st_size,
			PG_SESSION_SIZE, buffer,
			(size_t)session->metadata_length, native_code);
	return pg_redo_close(&location, marker, status, native_code);
}

pg_status pg_hogg_session_remove(const char *path, int fd,
	const struct stat *identity, const pg_hogg_transaction_id *id,
	int *native_code)
{
	pg_redo_location location = {-1, NULL, NULL};
	pg_status status = pg_session_location(path, &location, native_code);
	pg_hogg_session session = {};
	int marker = -1;
	uint8_t bytes[PG_SESSION_SIZE];
	struct stat current = {};

	if (status == PG_OK)
		status = pg_redo_target(&location, fd, identity, &current,
			native_code);
	if (status == PG_OK && current.st_nlink != 1)
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_session_open(&location, O_RDONLY, &marker, bytes,
			&session.marker, native_code);
	if (status == PG_OK)
		status = pg_session_decode(bytes, &current, id, &session);
	if (status == PG_OK) {
		pg_redo_record record = {};

		record.fd = marker;
		status = pg_redo_check_named_record(&location, location.marker,
			&record, native_code);
	}
	if (status == PG_OK && unlinkat(location.parent, location.marker, 0))
		status = pg_redo_io(native_code);
	if (status == PG_OK && fsync(location.parent)) {
		*native_code = errno;
		status = PG_INDETERMINATE;
	}
	return pg_redo_close(&location, marker, status, native_code);
}

/* An interrupted prepare can leave a synced but unselected redo file.
 * Its path nonce comes from the archive's unpublished tail, which will
 * be reclaimed. Retire only its native-bound, same-ID candidate first.
 */
pg_status pg_hogg_session_reap_prepare(const char *path, int fd,
	const struct stat *identity, const pg_hogg_session *session,
	int *native_code)
{
	uint64_t length = (uint64_t)identity->st_size;
	uint8_t token[PG_HOGG_REDO_TOKEN_SIZE];

	if (length < sizeof(token) || length - sizeof(token) < session->length)
		return PG_OK;
	pg_status status = pg_redo_read_bytes(fd, length,
		length - sizeof(token), token, sizeof(token), native_code);

	if (status != PG_OK)
		return status;
	char temp[sizeof(".piggle-redo-") + 32] = ".piggle-redo-";

	for (size_t i = 0; i < 16; i++) {
		static const char hex[] = "0123456789abcdef";
		size_t at = sizeof(".piggle-redo-") - 1 + 2 * i;

		temp[at] = hex[token[i] >> 4];
		temp[at + 1] = hex[token[i] & 15];
	}
	pg_redo_location location = {-1, NULL, NULL};
	pg_redo_record record = {};
	struct stat marker = {};

	record.fd = -1;
	status = pg_redo_open_location(path, &location, native_code);
	if (status == PG_OK) {
		int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC;

#ifdef O_NONBLOCK
		flags |= O_NONBLOCK;
#endif
		record.fd = openat(location.parent, temp, flags);
		if (record.fd < 0 && errno != ENOENT && errno != ELOOP)
			status = pg_redo_io(native_code);
	}
	if (status == PG_OK && record.fd >= 0 && fstat(record.fd, &marker))
		status = pg_redo_io(native_code);
	if (status == PG_OK && record.fd >= 0 && S_ISREG(marker.st_mode) &&
		marker.st_nlink == 1 &&
		marker.st_size >= PG_PREPARE_HEADER_SIZE) {
		uint8_t header[PG_PREPARE_HEADER_SIZE];
		uint64_t device = (uint64_t)identity->st_dev;
		uint64_t inode = (uint64_t)identity->st_ino;

		status = pg_redo_read_bytes(record.fd, (uint64_t)marker.st_size,
			0, header, sizeof(header), native_code);
		if (status == PG_OK &&
			!memcmp(header, pg_redo_magic, sizeof(pg_redo_magic)) &&
			pg_read_u32(header + 8) == 2 &&
			pg_read_u64(header + 16) == device &&
			pg_read_u64(header + 24) == inode &&
			pg_read_u64(header + 32) == length - sizeof(token) &&
			!memcmp(header + 48, token, sizeof(token)) &&
			!memcmp(header + PG_PREPARE_ID_AT, session->id.bytes,
				sizeof(session->id.bytes))) {
			status = pg_redo_check_named_record(&location, temp,
				&record, native_code);
			if (status == PG_OK &&
				(unlinkat(location.parent, temp, 0) ||
				 fsync(location.parent)))
				status = pg_redo_io(native_code);
		}
	}
	return pg_redo_close(&location, record.fd, status, native_code);
}

static pg_status pg_session_discard_locked(const char *path, int fd,
	const struct stat *identity, pg_hogg_session *session, int *native_code)
{
	pg_status status = PG_OK;

	if ((uint64_t)identity->st_size > session->length)
		status = pg_hogg_session_reap_prepare(path, fd, identity,
			session, native_code);
	if (status == PG_OK) {
		session->length = session->original_length;
		session->completed = 0;
		session->partial = 0;
		session->metadata_length = 0;
		status = pg_hogg_session_checkpoint(path, fd, identity, session,
			NULL, native_code);
	}
	if (status == PG_OK)
		status = pg_native_truncate(fd, session->original_length,
			native_code);
	if (status == PG_OK && fsync(fd))
		status = pg_redo_io(native_code);
	if (status == PG_OK)
		status = pg_hogg_session_remove(path, fd, identity,
			&session->id, native_code);
	return status;
}

static pg_status pg_session_finish_locked(const char *path,
	const pg_redo_location *location, int fd, const struct stat *identity,
	const pg_hogg_transaction_id *id, pg_transaction_action action,
	pg_hogg_transaction_info *info, int *native_code)
{
	pg_hogg_session session = {};
	pg_status status = pg_hogg_session_load(path, fd, identity, id,
		&session, native_code);

	if (status == PG_NOT_FOUND && action == PG_CHECK)
		return PG_OK;
	if (status != PG_OK)
		return status;
	if (action == PG_APPLY)
		return PG_BUSY;
	if (action == PG_DISCARD)
		return pg_session_discard_locked(path, fd, identity, &session,
			native_code);
	if (session.completed > SIZE_MAX)
		return PG_LIMIT;
	info->state = PG_HOGG_TRANSACTION_STAGING;
	info->progress.completed = (size_t)session.completed;
	info->progress.partial_bytes = session.partial;
	return pg_session_observe(location, fd, identity, &session,
		&info->unchanged_since_checkpoint, native_code);
}

PG_API pg_status PG_CALL pg_hogg_transaction_inspect(pg_context *context,
	const char *path, const pg_hogg_transaction_id *id,
	pg_hogg_transaction_info *out, pg_error *error)
{
	if (!out)
		return pg_result(PG_INVALID, error);
	*out = {};
	pg_hogg_transaction_info info = {};
	pg_status status = pg_transaction_finish(context, path, id, PG_CHECK,
		&info, error);

	if (status == PG_OK)
		*out = info;
	return status;
}

PG_API pg_status PG_CALL pg_hogg_transaction_discard(pg_context *context,
	const char *path, const pg_hogg_transaction_id *id, pg_error *error)
{
	return pg_transaction_finish(context, path, id, PG_DISCARD, NULL,
		error);
}

PG_API pg_status PG_CALL pg_hogg_transaction_apply(pg_context *context,
	const char *path, const pg_hogg_transaction_id *id, pg_error *error)
{
	return pg_transaction_finish(context, path, id, PG_APPLY, NULL, error);
}
