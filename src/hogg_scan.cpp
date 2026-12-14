#include <piggle/hogg.h>
#include "internal.hpp"
#include "archive_read.hpp"
#include "hogg_redo.hpp"
#include "native_path.hpp"

#include <fcntl.h>

struct pg_hogg_scan_action {
	pg_pool_value value;
	uint32_t id;
	uint32_t order;
};

struct pg_hogg_scan_view {
	const uint8_t *image;
	size_t image_size;
	uint64_t table;
	uint64_t ea_base;
	uint64_t metadata_end;
	uint32_t file_bytes;
	uint32_t ea_bytes;
	uint32_t data_file;
	pg_status status;
	pg_status data_status;
	uint8_t *data;
	pg_pool_value *slots;
	uint32_t slot_count;
	uint8_t *journal;
	pg_hogg_scan_action *actions;
	uint32_t action_count;
};

struct pg_hogg_scan {
	pg_context *context;
	char *path;
	int fd;
	uint32_t domain;
	struct stat identity;
	pg_hogg_redo redo;
	pg_hogg_scan_view views[2];
	pg_table_window tables[2];
	uint32_t next_view;
	uint32_t next_slot;
	bool prepared;
};

static uint64_t pg_hogg_scan_size(const pg_hogg_scan *scan)
{
	return (uint64_t)scan->identity.st_size;
}

static pg_status pg_hogg_scan_span(const pg_hogg_scan *scan,
	const pg_hogg_scan_view *view, uint64_t at, void *out, size_t size)
{
	if (!view->image)
		return pg_read_span(scan->fd, pg_hogg_scan_size(scan), at,
			out, size);
	if (at > view->image_size || size > view->image_size - at)
		return PG_CORRUPT;
	memcpy(out, view->image + (size_t)at, size);
	return PG_OK;
}

static pg_status pg_hogg_scan_row(pg_hogg_scan *scan,
	const pg_hogg_scan_view *view, uint32_t slot, int ea, void *out)
{
	uint64_t base = ea ? view->ea_base : view->table;
	uint32_t bytes = ea ? view->ea_bytes : view->file_bytes;
	size_t stride = ea ? 16 : 32;
	uint64_t at = (uint64_t)slot * stride;

	if (at >= bytes)
		return PG_CORRUPT;
	if (view->image)
		return pg_hogg_scan_span(scan, view, base + at, out, stride);
	const uint8_t *row;
	pg_status status = pg_table_row(scan->fd, pg_hogg_scan_size(scan),
		base, bytes, at, stride, &scan->tables[ea], &row);

	if (status == PG_OK)
		memcpy(out, row, stride);
	return status;
}

static pg_status pg_hogg_scan_recheck(const pg_hogg_scan *scan,
	int *native_code)
{
	struct stat current, path;

	if (fstat(scan->fd, &current) || lstat(scan->path, &path)) {
		*native_code = errno;
		return errno == ENOENT || errno == ENOTDIR ? PG_STALE : PG_IO;
	}
	if (!pg_native_stat_same(&scan->identity, &current) ||
		!pg_native_stat_same(&current, &path))
		return PG_STALE;
	return PG_OK;
}

static pg_status pg_hogg_scan_layout(const pg_hogg_scan *scan,
	pg_hogg_scan_view *view, uint64_t *journal_at, uint32_t *journal_size)
{
	uint8_t header[24];
	pg_status status = pg_hogg_scan_span(scan, view, 0, header, 4);

	if (status != PG_OK)
		return status == PG_CORRUPT ? PG_UNSUPPORTED : status;
	if (pg_read_u32(header) != 0xdeadf00d)
		return PG_UNSUPPORTED;
	status = pg_hogg_scan_span(scan, view, 0, header, sizeof(header));
	if (status != PG_OK)
		return status;
	if (pg_read_u16(header + 4) != 10)
		return PG_UNSUPPORTED;
	uint32_t op_size = pg_read_u16(header + 6);
	uint32_t dl_size = pg_read_u16(header + 20);
	uint64_t file_size = pg_hogg_scan_size(scan);

	if (op_size < 8 || dl_size < 12 || 24 + op_size + dl_size > file_size)
		return PG_CORRUPT;
	uint8_t word[4];

	status = pg_hogg_scan_span(scan, view, 24, word, sizeof(word));
	if (status != PG_OK)
		return status;
	uint32_t frame = pg_read_u32(word);

	if (frame && frame <= op_size - 8) {
		status = pg_hogg_scan_span(scan, view, 28 + frame, word,
			sizeof(word));
		if (status != PG_OK)
			return status;
		if (pg_read_u32(word) == 0xdeabac05)
			return PG_RECOVERY_REQUIRED;
	}
	view->file_bytes = pg_read_u32(header + 8);
	view->ea_bytes = pg_read_u32(header + 12);
	view->data_file = pg_read_u32(header + 16);
	*journal_at = 24 + op_size;
	*journal_size = dl_size;
	view->table = *journal_at + dl_size;
	view->ea_base = view->table + view->file_bytes;
	view->metadata_end = view->ea_base + view->ea_bytes;
	if (view->file_bytes % 32 || view->ea_bytes % 16 ||
		view->metadata_end > file_size ||
		(view->image && view->metadata_end != view->image_size) ||
		(view->data_file != UINT32_MAX &&
			view->data_file >= view->file_bytes / 32))
		return PG_CORRUPT;
	return PG_OK;
}

static pg_status pg_hogg_scan_range(const pg_hogg_scan *scan,
	const pg_hogg_scan_view *view, const uint8_t *file)
{
	uint64_t at = pg_read_u64(file);
	uint32_t size = pg_read_u32(file + 8);
	uint64_t physical = pg_hogg_scan_size(scan);

	if (size && (at < view->metadata_end || at > physical ||
			size > physical - at))
		return PG_CORRUPT;
	return PG_OK;
}

static pg_status pg_hogg_scan_data(pg_hogg_scan *scan,
	pg_hogg_scan_view *view)
{
	if (view->data_file == UINT32_MAX)
		return PG_OK;
	uint8_t file[32], ea[16];
	pg_status status = pg_hogg_scan_row(scan, view, view->data_file, 0,
		file);

	if (status != PG_OK)
		return status;
	if (pg_read_u32(file + 8) == UINT32_MAX ||
		pg_read_u16(file + 24) != 0xfffe ||
		pg_hogg_scan_range(scan, view, file) != PG_OK)
		return PG_CORRUPT;
	status = pg_hogg_scan_row(scan, view, pg_read_u32(file + 28), 1, ea);
	if (status != PG_OK)
		return status;
	if (pg_read_u32(ea + 12) & 1)
		return PG_CORRUPT;
	return pg_hogg_data_payload(scan->fd, pg_hogg_scan_size(scan),
		pg_read_u64(file), pg_read_u32(file + 8), pg_read_u32(ea + 8),
		file + 16, &view->data, &view->slots, &view->slot_count);
}

static int pg_hogg_scan_action_order(const void *a, const void *b)
{
	const pg_hogg_scan_action *left = (const pg_hogg_scan_action *)a;
	const pg_hogg_scan_action *right = (const pg_hogg_scan_action *)b;

	if (left->id != right->id)
		return left->id < right->id ? -1 : 1;
	return left->order < right->order ? -1 : left->order > right->order;
}

/* Keep journal IDs sparse. A damaged journal can claim a very large ID
 * without providing a correspondingly large DataList.
 */
static pg_status pg_hogg_scan_journal(const pg_hogg_scan *scan,
	pg_hogg_scan_view *view, uint64_t at, uint32_t capacity)
{
	uint8_t head[12];
	pg_status status = pg_hogg_scan_span(scan, view, at, head,
		sizeof(head));

	if (status != PG_OK)
		return status;
	uint32_t size = pg_read_u32(head) ? pg_read_u32(head + 8)
		: pg_read_u32(head + 4);

	if (!size)
		return PG_OK;
	if (size > capacity - 12 || size < 5)
		return PG_CORRUPT;
	view->journal = (uint8_t *)malloc(size);
	view->actions = (pg_hogg_scan_action *)calloc(size / 5,
		sizeof(*view->actions));
	if (!view->journal || !view->actions)
		return PG_NOMEM;
	status = pg_hogg_scan_span(scan, view, at + 12, view->journal, size);
	if (status != PG_OK)
		return status;
	for (uint32_t pos = 0; pos < size;) {
		if (size - pos < 5)
			return PG_CORRUPT;
		uint8_t op = view->journal[pos++];
		pg_hogg_scan_action *action =
			view->actions + view->action_count;

		action->id = pg_read_u32(view->journal + pos);
		action->order = view->action_count++;
		pos += 4;
		if (action->id > INT32_MAX)
			return PG_CORRUPT;
		if (op == 2)
			continue;
		if (op != 1)
			return PG_UNSUPPORTED;
		if (size - pos < 4)
			return PG_CORRUPT;
		uint32_t length = pg_read_u32(view->journal + pos);

		pos += 4;
		if (!length || length > size - pos)
			return PG_CORRUPT;
		action->value = {view->journal + pos, length};
		pos += length;
	}
	qsort(view->actions, view->action_count, sizeof(*view->actions),
		pg_hogg_scan_action_order);
	return PG_OK;
}

static pg_status pg_hogg_scan_value(const pg_hogg_scan_view *view,
	uint32_t id, pg_pool_value *out)
{
	*out = {};
	if (id == UINT32_MAX)
		return PG_NOT_FOUND;
	if (view->data_status != PG_OK)
		return view->data_status;
	uint32_t low = 0, high = view->action_count;

	while (low < high) {
		uint32_t mid = low + (high - low) / 2;

		if (view->actions[mid].id <= id)
			low = mid + 1;
		else
			high = mid;
	}
	if (low && view->actions[low - 1].id == id)
		*out = view->actions[low - 1].value;
	else if (id < view->slot_count)
		*out = view->slots[id];
	return out->size ? PG_OK : PG_CORRUPT;
}

static int pg_hogg_scan_fatal(pg_status status)
{
	return status == PG_IO || status == PG_NOMEM || status == PG_LIMIT ||
		status == PG_RETRY;
}

static pg_status pg_hogg_scan_load(pg_hogg_scan *scan,
	pg_hogg_scan_view *view)
{
	uint64_t at;
	uint32_t size;

	view->status = pg_hogg_scan_layout(scan, view, &at, &size);
	if (view->status != PG_OK)
		return view->status;
	view->data_status = pg_hogg_scan_data(scan, view);
	if (view->data_status == PG_OK)
		view->data_status = pg_hogg_scan_journal(scan, view, at, size);
	return view->data_status;
}

static void pg_hogg_scan_dispose(pg_hogg_scan *scan)
{
	for (pg_hogg_scan_view &view : scan->views) {
		free(view.data);
		free(view.slots);
		free(view.journal);
		free(view.actions);
	}
	free(scan->redo.image);
	free(scan->path);
	free(scan);
}

static pg_status pg_hogg_scan_open_impl(pg_context *context,
	const char *archive, uint32_t checksum_domain, pg_hogg_scan **out,
	const pg_hogg_transaction_id *prepared, pg_error *error)
{
	if (out)
		*out = NULL;
	if (!context || !archive || !*archive || !out ||
		checksum_domain > PG_CHECKSUM_STORED)
		return pg_result(PG_INVALID, error);
	struct stat before;

	if (lstat(archive, &before))
		return pg_native_result(errno == ENOENT || errno == ENOTDIR
			? PG_NOT_FOUND : PG_IO, errno, error);
	if (!S_ISREG(before.st_mode))
		return pg_result(PG_CONFLICT, error);
	pg_hogg_scan *scan = (pg_hogg_scan *)calloc(1, sizeof(*scan));

	if (!scan)
		return pg_result(PG_NOMEM, error);
	int native_code = 0;
	pg_status status;

	scan->fd = -1;
	scan->context = context;
	scan->domain = checksum_domain;
	scan->prepared = prepared != NULL;
	scan->path = pg_native_absolute(archive, &status, &native_code);
	if (!scan->path)
		goto fail;
	scan->fd = open(scan->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (scan->fd < 0 || fstat(scan->fd, &scan->identity)) {
		native_code = errno;
		status = PG_IO;
		goto fail;
	}
	if (!pg_native_stat_same(&before, &scan->identity)) {
		status = PG_STALE;
		goto fail;
	}
	status = pg_native_writer_lease(scan->fd, &native_code);
	if (status != PG_OK)
		goto fail;
	{
		pg_hogg_scan_view *redo = &scan->views[PG_HOGG_REDO];

		redo->status = pg_hogg_redo_read(scan->path, scan->fd,
			&scan->identity, &scan->redo, &native_code, prepared);
		if (pg_hogg_scan_fatal(redo->status) ||
			(prepared && redo->status != PG_OK)) {
			status = redo->status;
			goto fail;
		}
		if (redo->status == PG_OK && !scan->redo.applied) {
			redo->image = scan->redo.image;
			redo->image_size = scan->redo.size;
			status = pg_hogg_scan_load(scan, redo);
			if (pg_hogg_scan_fatal(status) ||
				(prepared && status != PG_OK))
				goto fail;
		} else if (redo->status == PG_OK) {
			redo->status = PG_NOT_FOUND;
		}
		pg_hogg_scan_view *current = &scan->views[PG_HOGG_CURRENT];

		if (prepared) {
			current->status = PG_NOT_FOUND;
			scan->next_view = PG_HOGG_REDO;
		} else {
			native_code = 0;
			status = pg_hogg_scan_load(scan, current);
			if (pg_hogg_scan_fatal(status) ||
				(current->status == PG_UNSUPPORTED &&
					redo->status == PG_NOT_FOUND))
				goto fail;
		}
	}
	status = pg_hogg_scan_recheck(scan, &native_code);
	if (status != PG_OK)
		goto fail;
	pg_context_lock(context);
	if (pg_context_children(context) == SIZE_MAX) {
		pg_context_unlock(context);
		status = PG_LIMIT;
		goto fail;
	}
	pg_context_child_add(context);
	pg_context_unlock(context);
	*out = scan;
	return pg_result(PG_OK, error);

fail:
	if (status == PG_IO && !native_code)
		native_code = errno;
	if (scan->fd >= 0)
		close(scan->fd);
	pg_hogg_scan_dispose(scan);
	return pg_native_result(status, native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_scan_open(pg_context *context,
	const char *archive, uint32_t checksum_domain, pg_hogg_scan **out,
	pg_error *error)
{
	return pg_hogg_scan_open_impl(context, archive, checksum_domain, out,
		NULL, error);
}

PG_API pg_status PG_CALL pg_hogg_scan_open_prepared(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_transaction_id *id, pg_hogg_scan **out, pg_error *error)
{
	if (!id) {
		if (out)
			*out = NULL;
		return pg_result(PG_INVALID, error);
	}
	return pg_hogg_scan_open_impl(context, archive, checksum_domain, out,
		id, error);
}

static pg_status pg_hogg_scan_name(pg_context *context,
	const pg_hogg_scan_view *view, uint32_t id, const char **out,
	char **canonical)
{
	pg_pool_value value;
	pg_status status = pg_hogg_scan_value(view, id, &value);

	if (status != PG_OK)
		return status;
	const char *name = (const char *)value.data;

	if (value.size < 2 || name[value.size - 1] ||
		memchr(name, 0, value.size - 1) ||
		name[value.size - 2] == '/' || name[value.size - 2] == '\\')
		return PG_CORRUPT;
	char *key = (char *)malloc(value.size);

	if (!key)
		return PG_NOMEM;
	size_t required;

	status = pg_name_normalize(context, name, key, value.size, &required,
		NULL);
	if (status == PG_OK && !strcmp(key, "?datalist"))
		status = PG_CORRUPT;
	if (status == PG_OK) {
		*out = name;
		if (canonical) {
			*canonical = key;
			return PG_OK;
		}
	}
	free(key);
	return status == PG_INVALID ? PG_CORRUPT : status;
}

static pg_status pg_hogg_scan_file(pg_hogg_scan *scan, uint32_t which,
	uint32_t slot, uint8_t file[32])
{
	const pg_hogg_scan_view *view = &scan->views[which];

	if (view->status != PG_OK || slot >= view->file_bytes / 32 ||
		slot == view->data_file)
		return PG_NOT_FOUND;
	pg_status status = pg_hogg_scan_row(scan, view, slot, 0, file);

	if (status == PG_OK && pg_read_u32(file + 8) == UINT32_MAX)
		return PG_NOT_FOUND;
	return status;
}

static pg_status pg_hogg_scan_at(pg_hogg_scan *scan, uint32_t which,
	uint32_t slot, pg_hogg_candidate *out, char **canonical)
{
	const pg_hogg_scan_view *view = &scan->views[which];

	memset(out, 0, sizeof(*out));
	if (canonical)
		*canonical = NULL;
	pg_hogg_candidate entry = {};
	pg_status status = pg_hogg_scan_file(scan, which, slot,
		entry.record.file);

	if (status != PG_OK)
		return status;
	entry.view = which;
	entry.slot = slot;
	entry.name_status = PG_NOT_FOUND;
	entry.header_status = PG_NOT_FOUND;
	entry.payload_status = pg_hogg_scan_range(scan, view,
		entry.record.file);
	uint32_t ea = pg_read_u32(entry.record.file + 28);

	if (pg_read_u16(entry.record.file + 24) == 0xfffe && ea != UINT32_MAX) {
		status = pg_hogg_scan_row(scan, view, ea, 1, entry.record.ea);
		if (pg_hogg_scan_fatal(status))
			return status;
		entry.record.has_ea = status == PG_OK;
		if (status != PG_OK ||
			(pg_read_u32(entry.record.ea + 12) & 1)) {
			entry.name_status = PG_CORRUPT;
			entry.header_status = PG_CORRUPT;
			entry.payload_status = PG_CORRUPT;
		} else {
			entry.name_status = pg_hogg_scan_name(scan->context,
				view, pg_read_u32(entry.record.ea),
				&entry.record.name, canonical);
			if (pg_hogg_scan_fatal(entry.name_status))
				return entry.name_status;
			pg_pool_value value;

			entry.header_status = pg_hogg_scan_value(view,
				pg_read_u32(entry.record.ea + 4), &value);
			entry.record.cached_header = value.data;
			entry.record.cached_header_size = value.size;
			if (pg_read_u32(entry.record.ea + 8) &&
				!pg_read_u32(entry.record.file + 8))
				entry.payload_status = PG_CORRUPT;
		}
	}
	*out = entry;
	return PG_OK;
}

PG_API pg_status PG_CALL pg_hogg_scan_next(pg_hogg_scan *scan,
	pg_hogg_candidate *out, pg_error *error)
{
	if (out)
		memset(out, 0, sizeof(*out));
	if (!scan || !out)
		return pg_result(PG_INVALID, error);
	int native_code = 0;
	pg_status status = PG_OK;
	if (!scan->prepared || scan->next_slot % 1024 == 0)
		status = pg_hogg_scan_recheck(scan, &native_code);

	if (status != PG_OK)
		return pg_native_result(status, native_code, error);
	for (; scan->next_view <= PG_HOGG_REDO; scan->next_view++) {
		const pg_hogg_scan_view *view = &scan->views[scan->next_view];

		if (view->status == PG_OK) {
			while (scan->next_slot < view->file_bytes / 32) {
				status = pg_hogg_scan_at(scan, scan->next_view,
					scan->next_slot, out, NULL);
				if (status != PG_NOT_FOUND && status != PG_OK)
					return pg_native_result(status,
						status == PG_IO ? errno : 0,
						error);
				scan->next_slot++;
				if (status == PG_OK)
					return pg_result(PG_OK, error);
			}
		}
		scan->next_slot = 0;
	}
	if (scan->prepared) {
		status = pg_hogg_scan_recheck(scan, &native_code);
		if (status != PG_OK)
			return pg_native_result(status, native_code, error);
	}
	return pg_result(PG_END, error);
}

PG_API pg_status PG_CALL pg_hogg_scan_record(pg_hogg_scan *scan,
	uint32_t view, uint32_t slot, pg_hogg_candidate *out, pg_error *error)
{
	if (out)
		memset(out, 0, sizeof(*out));
	if (!scan || view > PG_HOGG_REDO || !out)
		return pg_result(PG_INVALID, error);
	int native_code = 0;
	pg_status status = pg_hogg_scan_recheck(scan, &native_code);

	if (status == PG_OK) {
		status = pg_hogg_scan_at(scan, view, slot, out, NULL);
		if (status == PG_IO)
			native_code = errno;
	}
	return pg_native_result(status, native_code, error);
}

static pg_file_info pg_hogg_scan_info(const pg_hogg_scan *scan,
	const pg_hogg_record *record)
{
	uint32_t unpacked = record->has_ea ? pg_read_u32(record->ea + 8) : 0;
	pg_file_info info = {};

	info.stored_size = pg_read_u32(record->file + 8);
	info.logical_size = unpacked ? unpacked : info.stored_size;
	info.mtime = (int32_t)pg_read_u32(record->file + 12);
	info.encoding = unpacked ? PG_ZLIB : PG_LOGICAL;
	info.digest_kind = PG_DIGEST_MD5_32;
	memcpy(info.digest, record->file + 16, 4);
	info.checksum_domain = scan->domain;
	return info;
}

static pg_status pg_hogg_scan_verify_entry(const pg_hogg_scan *scan,
	const pg_hogg_candidate *entry)
{
	if (entry->payload_status != PG_OK)
		return entry->payload_status;
	pg_file_info info = pg_hogg_scan_info(scan, &entry->record);

	return pg_archive_verify_payload(scan->fd, pg_hogg_scan_size(scan),
		&info, pg_read_u64(entry->record.file), 1);
}

PG_API pg_status PG_CALL pg_hogg_scan_verify(pg_hogg_scan *scan,
	uint32_t view, uint32_t slot, pg_error *error)
{
	pg_hogg_candidate entry;
	pg_status status = pg_hogg_scan_record(scan, view, slot, &entry, error);

	if (status != PG_OK)
		return status;
	status = pg_hogg_scan_verify_entry(scan, &entry);
	int native_code = status == PG_IO ? errno : 0;
	pg_status recheck = pg_hogg_scan_recheck(scan, &native_code);

	return pg_native_result(recheck == PG_OK ? status : recheck,
		native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_scan_read_stored(pg_hogg_scan *scan,
	uint32_t view, uint32_t slot, uint64_t offset, void *buffer,
	size_t capacity, size_t *bytes, pg_error *error)
{
	if (bytes)
		*bytes = 0;
	if (!scan || view > PG_HOGG_REDO || !bytes || (capacity && !buffer))
		return pg_result(PG_INVALID, error);
	uint8_t file[32];
	int native_code = 0;
	pg_status status = pg_hogg_scan_recheck(scan, &native_code);

	if (status != PG_OK)
		return pg_native_result(status, native_code, error);
	status = pg_hogg_scan_file(scan, view, slot, file);
	if (status != PG_OK)
		return pg_native_result(status, status == PG_IO ? errno : 0,
			error);
	uint32_t size = pg_read_u32(file + 8);

	if (offset > size)
		return pg_result(PG_INVALID, error);
	status = pg_hogg_scan_range(scan, &scan->views[view], file);
	if (status != PG_OK)
		return pg_result(status, error);
	if (!capacity)
		return pg_result(PG_OK, error);
	if (offset == size)
		return pg_result(PG_END, error);
	size_t count = size - offset < capacity ? (size_t)(size - offset)
		: capacity;

	status = pg_read_span(scan->fd, pg_hogg_scan_size(scan),
		pg_read_u64(file) + offset, buffer, count);
	native_code = status == PG_IO ? errno : 0;

	if (status == PG_OK)
		status = pg_hogg_scan_recheck(scan, &native_code);
	if (status == PG_OK)
		*bytes = count;
	return pg_native_result(status, native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_scan_close(pg_hogg_scan **scan,
	pg_error *error)
{
	if (!scan)
		return pg_result(PG_INVALID, error);
	if (!*scan)
		return pg_result(PG_OK, error);
	pg_hogg_scan *owned = *scan;

	*scan = NULL;
	int closed = close(owned->fd);
	int native_code = closed ? errno : 0;
	pg_context *context = owned->context;

	pg_hogg_scan_dispose(owned);
	if (context) {
		pg_context_lock(context);
		pg_context_child_drop(context);
		pg_context_unlock(context);
	}
	return pg_native_result(closed ? PG_IO : PG_OK, native_code, error);
}

static pg_status pg_hogg_scan_view_status(const pg_hogg_scan_view *view)
{
	return view->status == PG_OK ? view->data_status : view->status;
}

static void pg_hogg_report_init(pg_hogg_report *report)
{
	*report = {};
	report->current_status = PG_NOT_FOUND;
	report->redo_status = PG_NOT_FOUND;
}

static pg_status pg_hogg_report_entry(pg_hogg_report *report,
	pg_hogg_visit_fn visit, void *state, const pg_hogg_candidate *entry)
{
	if (entry->payload_status == PG_OK)
		report->verified++;
	else if (entry->payload_status == PG_NO_CHECKSUM)
		report->unverified++;
	else
		report->damaged++;
	if (entry->name_status != PG_OK)
		report->unnamed++;
	if (entry->header_status != PG_OK &&
		entry->header_status != PG_NOT_FOUND)
		report->missing_headers++;
	return visit ? visit(state, entry) : PG_OK;
}

static pg_status pg_hogg_scan_report_open(pg_context *context,
	const char *archive, uint32_t domain, pg_hogg_scan **out,
	pg_hogg_report *report, pg_error *error)
{
	pg_hogg_report_init(report);
	pg_status status = pg_hogg_scan_open(context, archive, domain, out,
		error);

	if (status == PG_OK) {
		const pg_hogg_scan_view *views = (*out)->views;

		report->current_status =
			pg_hogg_scan_view_status(&views[PG_HOGG_CURRENT]);
		report->redo_status =
			pg_hogg_scan_view_status(&views[PG_HOGG_REDO]);
	}
	return status;
}

static pg_status pg_hogg_report_close(pg_hogg_scan **scan, pg_status status,
	pg_error *error, pg_error *work_error)
{
	if (status == PG_OK) {
		int native_code = 0;

		status = pg_hogg_scan_recheck(*scan, &native_code);
		if (status != PG_OK)
			pg_native_result(status, native_code, work_error);
	}
	pg_error close_error;
	pg_status closed = pg_hogg_scan_close(scan, &close_error);

	if (status == PG_OK && closed != PG_OK) {
		status = closed;
		*work_error = close_error;
	}
	if (error)
		*error = *work_error;
	return status;
}

PG_API pg_status PG_CALL pg_hogg_check(pg_context *context,
	const char *archive, uint32_t checksum_domain, pg_hogg_visit_fn visit,
	void *state, pg_hogg_report *report, pg_error *error)
{
	if (!report)
		return pg_result(PG_INVALID, error);
	pg_hogg_scan *scan = NULL;
	pg_error work_error;
	pg_status status = pg_hogg_scan_report_open(context, archive,
		checksum_domain, &scan, report, &work_error);

	if (status != PG_OK) {
		if (error)
			*error = work_error;
		return status;
	}
	for (;;) {
		pg_hogg_candidate entry;

		status = pg_hogg_scan_next(scan, &entry, &work_error);
		if (status == PG_END) {
			status = pg_result(PG_OK, &work_error);
			break;
		}
		if (status != PG_OK)
			break;
		entry.payload_status = pg_hogg_scan_verify_entry(scan, &entry);
		if (pg_hogg_scan_fatal(entry.payload_status)) {
			status = pg_native_result(entry.payload_status,
				entry.payload_status == PG_IO ? errno : 0,
				&work_error);
			break;
		}
		status = pg_hogg_report_entry(report, visit, state, &entry);
		if (status != PG_OK) {
			pg_result(status, &work_error);
			break;
		}
	}
	return pg_hogg_report_close(&scan, status, error, &work_error);
}

struct pg_hogg_salvage_name {
	char *name;
	uint32_t slot;
};

static int pg_hogg_salvage_name_order(const void *a, const void *b)
{
	const pg_hogg_salvage_name *left = (const pg_hogg_salvage_name *)a;
	const pg_hogg_salvage_name *right = (const pg_hogg_salvage_name *)b;
	int order = strcmp(left->name, right->name);

	if (order)
		return order;
	return left->slot < right->slot ? -1 : left->slot > right->slot;
}

static int pg_hogg_salvage_directory(const pg_hogg_salvage_name *names,
	size_t count, const char *name)
{
	size_t length = strlen(name);
	size_t low = 0, high = count;

	while (low < high) {
		size_t mid = low + (high - low) / 2;
		const char *candidate = names[mid].name;
		int order = strncmp(candidate, name, length);

		if (!order)
			order = (unsigned char)candidate[length] - '/';
		if (order < 0)
			low = mid + 1;
		else
			high = mid;
	}
	return low < count && !strncmp(names[low].name, name, length) &&
		names[low].name[length] == '/';
}

/* Determine visibility before checking payloads. A damaged winner must not
 * cause an unrelated, formerly hidden copy to appear under the same name.
 */
static pg_status pg_hogg_salvage_select(pg_hogg_scan *scan, uint32_t view,
	uint8_t **out)
{
	uint32_t slots = scan->views[view].file_bytes / 32;
	pg_hogg_salvage_name *names = NULL;
	size_t count = 0, capacity = 0;
	uint8_t *winners = (uint8_t *)calloc(slots ? slots : 1, 1);
	pg_status status = PG_OK;

	if (!winners)
		return PG_NOMEM;
	for (uint32_t slot = 0; slot < slots; slot++) {
		pg_hogg_candidate entry;
		char *name;

		status = pg_hogg_scan_at(scan, view, slot, &entry, &name);
		if (status == PG_NOT_FOUND) {
			status = PG_OK;
			continue;
		}
		if (status != PG_OK)
			break;
		if (!name)
			continue;
		if (count == capacity) {
			size_t next = capacity ? capacity * 2 : 16;
			pg_hogg_salvage_name *grown = NULL;

			if (next >= capacity &&
				next <= SIZE_MAX / sizeof(*names))
				grown = (pg_hogg_salvage_name *)realloc(names,
					next * sizeof(*names));
			if (!grown) {
				free(name);
				status = PG_NOMEM;
				break;
			}
			names = grown;
			capacity = next;
		}
		names[count++] = {name, slot};
	}
	if (status == PG_OK && count) {
		qsort(names, count, sizeof(*names), pg_hogg_salvage_name_order);
		for (size_t i = 0; i < count; i++) {
			const char *name = names[i].name;

			if (i + 1 < count && !strcmp(name, names[i + 1].name))
				continue;
			if (!pg_hogg_salvage_directory(names, count, name))
				winners[names[i].slot] = 1;
		}
	}
	for (size_t i = 0; i < count; i++)
		free(names[i].name);
	free(names);
	if (status == PG_OK)
		*out = winners;
	else
		free(winners);
	return status;
}

static pg_status pg_hogg_salvage_stage(pg_hogg_scan *scan,
	pg_archive_builder *builder, const pg_hogg_candidate *entry,
	pg_error *error)
{
	pg_file_info info = pg_hogg_scan_info(scan, &entry->record);
	pg_write_options options = {};
	pg_writer *writer = NULL;

	options.logical_size = info.logical_size;
	options.input_size = info.stored_size;
	options.encoding = info.encoding;
	options.entry.mtime = info.mtime;
	options.entry.compression = PG_COMPRESS_NEVER;
	options.entry.digest_kind = info.digest_kind;
	options.entry.expected_digest_domain = scan->domain;
	memcpy(options.entry.expected_digest, info.digest, sizeof(info.digest));
	options.entry.cached_header_policy = PG_HEADER_CACHE_EXPLICIT;
	options.entry.cached_header = entry->record.cached_header;
	options.entry.cached_header_size = entry->record.cached_header_size;
	pg_status status = pg_writer_open_archive_builder(builder,
		entry->record.name, &options, &writer, error);
	uint8_t data[65536];
	uint64_t remaining = info.stored_size;
	uint64_t at = pg_read_u64(entry->record.file);

	while (status == PG_OK && remaining) {
		size_t count = remaining < sizeof(data) ? (size_t)remaining
			: sizeof(data);

		status = pg_read_span(scan->fd, pg_hogg_scan_size(scan), at,
			data, count);
		if (status != PG_OK) {
			pg_native_result(status, status == PG_IO ? errno : 0,
				error);
			break;
		}
		size_t accepted;

		status = pg_writer_write(writer, data, count, &accepted, error);
		at += count;
		remaining -= count;
	}
	if (status == PG_OK)
		status = pg_writer_finish(writer, error);
	pg_error close_error;
	pg_status closed = pg_writer_close(&writer, &close_error);

	if (status == PG_OK && closed != PG_OK) {
		status = closed;
		*error = close_error;
	}
	return status;
}

static pg_status pg_hogg_salvage_entries(pg_hogg_scan *scan, uint32_t view,
	const uint8_t *winners, pg_archive_builder *builder,
	pg_hogg_visit_fn visit, void *state, pg_hogg_report *report,
	uint64_t *saved, pg_status *omission, pg_error *error)
{
	uint32_t slots = scan->views[view].file_bytes / 32;

	for (uint32_t slot = 0; slot < slots; slot++) {
		pg_hogg_candidate entry;
		pg_status status = pg_hogg_scan_at(scan, view, slot, &entry,
			NULL);

		if (status == PG_NOT_FOUND)
			continue;
		if (status != PG_OK)
			return pg_native_result(status,
				status == PG_IO ? errno : 0, error);
		int staged = 0;

		if (winners[slot] && entry.payload_status == PG_OK &&
			memcmp(entry.record.file + 16, "\0\0\0\0", 4)) {
			status = pg_hogg_salvage_stage(scan, builder, &entry,
				error);
			if (status != PG_OK && status != PG_CORRUPT &&
				status != PG_CHECKSUM)
				return status;
			staged = status == PG_OK;
		} else {
			status = pg_hogg_scan_verify_entry(scan, &entry);
			if (pg_hogg_scan_fatal(status))
				return pg_native_result(status,
					status == PG_IO ? errno : 0, error);
		}
		entry.payload_status = status;
		status = pg_hogg_report_entry(report, visit, state, &entry);
		if (status != PG_OK)
			return pg_result(status, error);
		if (staged) {
			(*saved)++;
			if (*omission == PG_OK &&
				entry.header_status != PG_OK &&
				entry.header_status != PG_NOT_FOUND)
				*omission = entry.header_status;
		} else {
			report->omitted++;
			if (*omission == PG_OK) {
				if (entry.payload_status != PG_OK)
					*omission = entry.payload_status;
				else if (entry.name_status != PG_OK)
					*omission = entry.name_status;
				else
					*omission = PG_CONFLICT;
			}
		}
	}
	return pg_result(PG_OK, error);
}

PG_API pg_status PG_CALL pg_hogg_salvage(pg_context *context,
	const char *archive, const char *destination, uint32_t checksum_domain,
	pg_hogg_visit_fn visit, void *state, pg_hogg_report *report,
	pg_error *error)
{
	if (!report)
		return pg_result(PG_INVALID, error);
	if (!destination || !*destination) {
		pg_hogg_report_init(report);
		return pg_result(PG_INVALID, error);
	}
	pg_hogg_scan *scan = NULL;
	pg_error work_error;
	pg_status status = pg_hogg_scan_report_open(context, archive,
		checksum_domain, &scan, report, &work_error);

	if (status != PG_OK) {
		if (error)
			*error = work_error;
		return status;
	}
	uint32_t view = report->redo_status == PG_OK ? PG_HOGG_REDO
		: PG_HOGG_CURRENT;
	pg_archive_builder *builder = NULL;
	uint8_t *winners = NULL;
	uint64_t saved = 0;
	pg_status omission = PG_OK;
	struct stat target;

	if (scan->views[view].status != PG_OK)
		status = pg_result(scan->views[view].status, &work_error);
	if (status == PG_OK && !lstat(destination, &target) &&
		target.st_dev == scan->identity.st_dev &&
		target.st_ino == scan->identity.st_ino)
		status = pg_result(PG_CONFLICT, &work_error);
	if (status == PG_OK) {
		status = pg_hogg_salvage_select(scan, view, &winners);
		pg_native_result(status, status == PG_IO ? errno : 0,
			&work_error);
	}
	if (status == PG_OK) {
		pg_archive_options options = {PG_HOGG10, 0, checksum_domain};

		status = pg_archive_builder_create_options(context, destination,
			&options, &builder, &work_error);
	}
	if (status == PG_OK)
		status = pg_hogg_salvage_entries(scan, view, winners, builder,
			visit, state, report, &saved, &omission, &work_error);
	if (status == PG_OK && !saved && report->omitted)
		status = pg_result(omission, &work_error);
	if (status == PG_OK && !saved && scan->views[view].data_status != PG_OK)
		status = pg_result(scan->views[view].data_status, &work_error);
	if (status == PG_OK) {
		int native_code = 0;

		status = pg_hogg_scan_recheck(scan, &native_code);
		if (status != PG_OK)
			pg_native_result(status, native_code, &work_error);
	}
	if (status == PG_OK) {
		status = pg_archive_builder_finish(builder, &work_error);
		if (status == PG_OK || status == PG_COMMITTED)
			report->saved = saved;
		if (status == PG_OK && omission != PG_OK) {
			status = pg_result(PG_PARTIAL, &work_error);
			work_error.cause = omission;
		}
	}
	pg_error close_error;
	pg_status closed = pg_archive_builder_close(&builder, &close_error);

	if ((status == PG_OK || status == PG_PARTIAL) && closed != PG_OK) {
		status = pg_native_result(PG_COMMITTED, close_error.native_code,
			&work_error);
		work_error.cause = closed;
	}
	free(winners);
	closed = pg_hogg_scan_close(&scan, &close_error);
	if ((status == PG_OK || status == PG_PARTIAL) && closed != PG_OK) {
		status = pg_native_result(PG_COMMITTED, close_error.native_code,
			&work_error);
		work_error.cause = closed;
	}
	if (error)
		*error = work_error;
	return status;
}
