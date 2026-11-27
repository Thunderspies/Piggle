#include <piggle/piggle.h>
#include "internal.hpp"
#include "archive_read.hpp"
#include "native_path.hpp"

struct pg_storage_range {
	uint64_t begin;
	uint64_t end;
};

static int pg_storage_order(const void *a, const void *b)
{
	const pg_storage_range *left = (const pg_storage_range *)a;
	const pg_storage_range *right = (const pg_storage_range *)b;

	return left->begin < right->begin ? -1 : left->begin > right->begin;
}

static uint64_t pg_storage_union(pg_storage_range *ranges, size_t count)
{
	qsort(ranges, count, sizeof(*ranges), pg_storage_order);
	uint64_t bytes = 0, end = 0;

	for (size_t i = 0; i < count; i++) {
		uint64_t begin = ranges[i].begin > end ? ranges[i].begin : end;

		if (ranges[i].end > begin)
			bytes += ranges[i].end - begin;
		if (ranges[i].end > end)
			end = ranges[i].end;
	}
	return bytes;
}

static pg_status pg_storage_recheck(pg_source *source, int *native_code,
	bool singly_linked = false)
{
	struct stat opened, path;

	if (source->stale)
		return PG_STALE;
	if (source->recovery_required)
		return PG_RECOVERY_REQUIRED;
	if (fstat(source->fd, &opened) || lstat(source->native_path, &path)) {
		*native_code = errno;
		return errno == ENOENT ? PG_STALE : PG_IO;
	}
	if (!pg_native_stat_same(&source->identity, &opened) ||
		!pg_native_stat_same(&opened, &path))
		return PG_STALE;
	if (singly_linked && (opened.st_nlink != 1 || path.st_nlink != 1))
		return PG_CONFLICT;
	return PG_OK;
}

struct pg_hogg_storage {
	uint64_t table;
	uint64_t metadata_end;
	uint64_t live_end;
	uint32_t file_bytes;
	uint32_t data_file;
	pg_storage_range internal;
	size_t count;
};

static pg_status pg_storage_hogg_layout(int fd, uint64_t size,
	pg_hogg_storage *layout)
{
	uint8_t header[24];
	pg_status status = pg_read_span(fd, size, 0, header, sizeof(header));

	if (status != PG_OK)
		return status;
	if (pg_read_u32(header) != 0xdeadf00d || pg_read_u16(header + 4) != 10)
		return PG_UNSUPPORTED;
	uint32_t operation = pg_read_u16(header + 6);
	uint32_t file_bytes = pg_read_u32(header + 8);
	uint32_t ea_bytes = pg_read_u32(header + 12);
	uint32_t journal = pg_read_u16(header + 20);

	if (operation < 8 || journal < 12 || file_bytes % 32 || ea_bytes % 16)
		return PG_CORRUPT;
	layout->table = 24 + operation + journal;
	layout->metadata_end = layout->table + file_bytes + ea_bytes;
	layout->live_end = layout->metadata_end;
	layout->file_bytes = file_bytes;
	layout->data_file = pg_read_u32(header + 16);
	return layout->metadata_end > size ? PG_CORRUPT : PG_OK;
}

static pg_status pg_storage_hogg_ranges(int fd, uint64_t size,
	pg_hogg_storage *layout, pg_storage_range *ranges)
{
	pg_table_window window = {};

	for (uint32_t i = 0; i < layout->file_bytes / 32; ++i) {
		const uint8_t *row;
		pg_status status = pg_table_row(fd, size, layout->table,
			layout->file_bytes, 32 * (uint64_t)i, 32,
			&window, &row);

		if (status != PG_OK)
			return status;
		uint32_t length = pg_read_u32(row + 8);
		uint64_t offset = pg_read_u64(row);

		if (length == UINT32_MAX)
			continue;
		if (length && (offset < layout->metadata_end || offset > size ||
			length > size - offset))
			return PG_CORRUPT;
		/* Empty offsets may anchor EOF. Preserve the full file if a
		 * legacy empty record anchors an offset outside the file.
		 */
		uint64_t end = offset > size ? size : offset + length;

		if (end > layout->live_end)
			layout->live_end = end;
		if (!ranges || !length)
			continue;
		if (i == layout->data_file)
			layout->internal = {offset, end};
		else
			ranges[layout->count++] = {offset, end};
	}
	return PG_OK;
}

pg_status pg_hogg_live_end(int fd, uint64_t size, uint64_t *out)
{
	pg_hogg_storage layout = {};
	pg_status status = pg_storage_hogg_layout(fd, size, &layout);

	if (status == PG_OK)
		status = pg_storage_hogg_ranges(fd, size, &layout, NULL);
	if (status == PG_OK)
		*out = layout.live_end;
	return status;
}

static pg_status pg_storage_measure(
	pg_source *source, pg_source_storage_info *out)
{
	uint64_t size = (uint64_t)source->identity.st_size;
	uint64_t base = 0;
	uint32_t files = 0;
	pg_hogg_storage hogg = {};
	pg_storage_range internal = {};
	pg_status status;
	if (source->format == PG_HOGG10) {
		status = pg_storage_hogg_layout(source->fd, size, &hogg);
		if (status != PG_OK)
			return status;
		files = hogg.file_bytes / 32;
		base = hogg.metadata_end;
	} else {
		uint8_t header[16], disk[12];

		status = pg_read_span(source->fd, size, 0, header,
			sizeof(header));
		if (status != PG_OK)
			return status;
		files = pg_read_u32(header + 12);
		base = pg_read_u16(header + 8) +
			(uint64_t)files * pg_read_u16(header + 10);
		for (unsigned i = 0; i < 2; i++) {
			status = pg_read_span(source->fd, size, base, disk, 12);
			if (status != PG_OK)
				return status;
			base += 12 + pg_read_u32(disk + 8);
		}
	}
	if (base > size ||
		(uint64_t)files + 1 > SIZE_MAX / sizeof(pg_storage_range))
		return PG_CORRUPT;
	pg_storage_range *ranges = (pg_storage_range *)malloc(
		((size_t)files + 1) * sizeof(*ranges));

	if (!ranges)
		return PG_NOMEM;
	size_t count = 0;

	if (source->format == PG_HOGG10) {
		status = pg_storage_hogg_ranges(source->fd, size, &hogg,
			ranges);
		count = hogg.count;
		internal = hogg.internal;
	} else {
		for (pg_source_record *record = source->records; record;
			record = record->next) {
			uint64_t offset = record->payload_offset;
			uint64_t length = record->info.stored_size;

			if (offset < base || offset > size ||
				length > size - offset) {
				status = PG_CORRUPT;
				break;
			}
			if (length)
				ranges[count++] = {offset, offset + length};
		}
	}
	if (status == PG_OK) {
		out->physical_length = size;
		out->live_payload_bytes = pg_storage_union(ranges, count);
		if (internal.end > internal.begin)
			ranges[count++] = internal;
		uint64_t all = pg_storage_union(ranges, count);

		out->metadata_bytes = base + all - out->live_payload_bytes;
		out->unreferenced_bytes = size - base - all;
	}
	free(ranges);
	return status;
}

pg_status pg_source_storage_inspect(
	pg_source *source, pg_source_storage_info *out, pg_error *error)
{
	if (out)
		memset(out, 0, sizeof(*out));
	if (!source || !out)
		return pg_result(PG_INVALID, error);
	pg_context_lock(source->context);
	pg_source_lock(source);
	pg_source_storage_info measured = {};
	pg_cursor *cursor = NULL;
	int native_code = 0;
	pg_status status = pg_source_control_status(source, 0);

	if (status == PG_OK && source->format == PG_LOOSE)
		status = PG_UNSUPPORTED;
	if (status == PG_OK)
		status = pg_storage_recheck(source, &native_code);
	if (status == PG_OK)
		status = pg_storage_measure(source, &measured);
	if (status == PG_OK)
		status = pg_source_files(source, NULL, &cursor, NULL);
	if (status == PG_OK) {
		uint64_t capacity =
			cursor->count + 1 < 16 ? 16 : cursor->count + 1;
		uint64_t estimate = 4144 + 48 * capacity + 22;

		for (size_t i = 0; i < cursor->count; i++) {
			const pg_file_info *info = &cursor->files[i]->info;
			uint64_t entry = info->stored_size + 4 +
				strlen(info->original_name) + 1;

			if (info->cached_header_size)
				entry += 4 + info->cached_header_size;
			if (entry > UINT64_MAX - estimate) {
				status = PG_LIMIT;
				break;
			}
			estimate += entry;
		}
		measured.compacted_size = estimate;
		measured.reclaimable_bytes = measured.physical_length > estimate
			? measured.physical_length - estimate
			: 0;
	}
	if (cursor) {
		pg_status closed = pg_cursor_close(&cursor, NULL);

		if (status == PG_OK)
			status = closed;
	}
	if (status == PG_OK)
		status = pg_storage_recheck(source, &native_code);
	if (status == PG_OK)
		*out = measured;
	pg_source_unlock(source);
	pg_context_unlock(source->context);
	return pg_native_result(status, native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_trim_tail(pg_context *context,
	const char *path, uint64_t *removed_bytes, pg_error *error)
{
	if (removed_bytes)
		*removed_bytes = 0;
	if (!context || !path || !*path || !removed_bytes)
		return pg_result(PG_INVALID, error);
	pg_source_options options = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};
	pg_source *source = NULL;

	pg_context_lock(context);
	pg_status status = pg_source_open(context, path, &options, &source,
		error);

	if (status != PG_OK) {
		pg_context_unlock(context);
		return status;
	}
	int native_code = 0;
	uint64_t end = 0;
	uint64_t size = (uint64_t)source->identity.st_size;

	status = pg_storage_recheck(source, &native_code, true);
	if (status == PG_OK)
		status = pg_hogg_live_end(source->fd, size, &end);
	if (status == PG_OK)
		status = pg_storage_recheck(source, &native_code, true);
	if (status == PG_OK && end < size)
		status = pg_native_truncate(source->fd, end, &native_code);
	if (status == PG_OK && end < size) {
		*removed_bytes = size - end;
		if (fsync(source->fd)) {
			status = PG_COMMITTED;
			native_code = errno;
		}
	}
	pg_error cleanup = {};
	pg_status closed = pg_source_close(&source, &cleanup);
	pg_status cause = status == PG_COMMITTED ? PG_IO : PG_OK;

	if (status == PG_OK && closed != PG_OK) {
		status = *removed_bytes ? PG_COMMITTED : closed;
		cause = closed;
		native_code = cleanup.native_code;
	}
	pg_context_unlock(context);
	pg_native_result(status, native_code, error);
	if (error && status == PG_COMMITTED)
		error->cause = cause;
	return status;
}

pg_status pg_source_compact(pg_source *source, const char *path,
	const pg_archive_build_options *options, pg_error *error)
{
	if (!source || !path || !*path)
		return pg_result(PG_INVALID, error);
	pg_context_lock(source->context);
	pg_source_lock(source);
	pg_archive_build_options config = {
		{PG_HOGG10, 0, source->checksum_domain},
		source->staging_directory, 0};
	pg_archive_builder *builder = NULL;
	pg_cursor *cursor = NULL;
	pg_file *file = NULL;
	pg_error work_error = {};
	int native_code = 0;
	pg_status status = pg_source_control_status(source, 1);
	struct stat target;

	if (options)
		config = *options;
	if (status == PG_OK && source->format == PG_LOOSE)
		status = PG_UNSUPPORTED;
	if (status == PG_OK &&
		(config.archive.format != PG_HOGG10 ||
			config.archive.checksum_domain !=
				source->checksum_domain))
		status = PG_INVALID;
	if (status == PG_OK)
		status = pg_storage_recheck(source, &native_code);
	if (status == PG_OK && !lstat(path, &target) &&
		target.st_dev == source->identity.st_dev &&
		target.st_ino == source->identity.st_ino)
		status = PG_CONFLICT;
	if (status == PG_OK)
		status = pg_source_files(source, NULL, &cursor, &work_error);
	if (status == PG_OK) {
		if (config.hogg_user_capacity < cursor->count)
			config.hogg_user_capacity = cursor->count;
		status = pg_archive_builder_create_config(
			source->context, path, &config, &builder, &work_error);
	}
	while (status == PG_OK) {
		status = pg_cursor_next(cursor, &file, &work_error);
		if (status == PG_END) {
			status = PG_OK;
			break;
		}
		if (status != PG_OK)
			break;
		status = pg_archive_builder_copy(builder,
			file->info.canonical_name, file,
			file->info.encoding == PG_ZLIB ? PG_COMPRESS_FORCE
						: PG_COMPRESS_NEVER,
			&work_error);
		pg_status closed = pg_file_close(&file, NULL);

		if (status == PG_OK)
			status = closed;
	}
	if (cursor) {
		pg_status closed = pg_cursor_close(&cursor, NULL);

		if (status == PG_OK)
			status = closed;
	}
	if (status == PG_OK)
		status = pg_storage_recheck(source, &native_code);
	if (status == PG_OK)
		status = pg_archive_builder_finish(builder, &work_error);
	if (builder) {
		pg_status closed = pg_archive_builder_close(&builder, NULL);

		if (status == PG_OK && closed != PG_OK) {
			status = PG_COMMITTED;
			pg_result(status, &work_error);
			work_error.cause = closed;
		}
	}
	pg_source_unlock(source);
	pg_context_unlock(source->context);
	if (work_error.status == status && error)
		*error = work_error;
	else
		pg_native_result(status, native_code, error);
	return status;
}
