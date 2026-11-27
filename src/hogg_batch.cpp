#include <piggle/piggle.h>
#include "internal.hpp"
#include "archive_read.hpp"
#include "archive_wire.hpp"
#include "hogg_redo.hpp"
#include "native_path.hpp"

struct pg_hogg_range {
	uint64_t begin;
	uint64_t end;
	uint64_t destination;
};

struct pg_hogg_batch_payload {
	uint64_t offset;
	uint32_t size;
};

struct pg_hogg_batch {
	pg_source *source;
	uint8_t *image;
	size_t image_size;
	uint8_t *data;
	uint32_t data_size;
	uint64_t data_offset;
	uint64_t staged_length;
	pg_hogg_range *moves;
	size_t move_count;
	pg_hogg_batch_payload *payloads;
	size_t count;
	size_t next;
	int live_writer;
	int finished;
};

struct pg_hogg_batch_layout {
	uint32_t files;
	uint32_t eas;
	uint32_t data_file;
	uint64_t table;
	uint64_t ea_table;
	uint64_t end;
};

struct pg_hogg_batch_base {
	pg_hogg_batch_layout layout;
	uint8_t *image;
	uint8_t *data;
	uint8_t *actions;
	pg_pool_value *slots;
	uint32_t slot_count;
	uint32_t *references;
	uint8_t *edited;
};

static uint8_t *pg_batch_file(uint8_t *image,
	const pg_hogg_batch_layout *layout, uint32_t slot)
{
	return image + layout->table + 32 * (size_t)slot;
}

static uint8_t *pg_batch_ea(uint8_t *image,
	const pg_hogg_batch_layout *layout, uint32_t slot)
{
	return image + layout->ea_table + 16 * (size_t)slot;
}

static uint32_t pg_batch_ea_id(const uint8_t *file)
{
	return pg_read_u16(file + 24) == 0xfffe
		? pg_read_u32(file + 28) : UINT32_MAX;
}

static pg_status pg_batch_apply_actions(pg_hogg_batch_base *base,
	uint32_t length)
{
	for (uint32_t at = 0; at < length;) {
		uint8_t opcode = base->actions[at++];

		if (length - at < 4)
			return PG_CORRUPT;
		uint32_t id = pg_read_u32(base->actions + at);
		at += 4;
		if (id > INT32_MAX)
			return PG_CORRUPT;
		if (opcode == 2) {
			if (id < base->slot_count)
				base->slots[id] = {};
			continue;
		}
		if (opcode != 1 || length - at < 4)
			return PG_CORRUPT;
		uint32_t size = pg_read_u32(base->actions + at);
		at += 4;
		if (!size || size > length - at)
			return PG_CORRUPT;
		if (id >= base->slot_count) {
			uint64_t count = (uint64_t)id + 1;

			if (count > SIZE_MAX / sizeof(*base->slots))
				return PG_LIMIT;
			pg_pool_value *grown = (pg_pool_value *)realloc(
				base->slots, (size_t)count * sizeof(*grown));

			if (!grown)
				return PG_NOMEM;
			base->slots = grown;
			memset(grown + base->slot_count, 0,
				((size_t)count - base->slot_count) *
					sizeof(*grown));
			base->slot_count = (uint32_t)count;
		}
		base->slots[id] = {base->actions + at, size};
		at += size;
	}
	return PG_OK;
}

static pg_status pg_batch_load(pg_source *source, pg_hogg_batch_base *base)
{
	uint8_t header[24];
	uint64_t size = (uint64_t)source->identity.st_size;
	pg_status status = pg_read_span(source->fd, size, 0, header,
		sizeof(header));

	if (status != PG_OK)
		return status;
	pg_hogg_batch_layout *layout = &base->layout;
	uint32_t files = pg_read_u32(header + 8);
	uint32_t eas = pg_read_u32(header + 12);
	uint32_t op = pg_read_u16(header + 6);
	uint32_t dl = pg_read_u16(header + 20);

	if (pg_read_u32(header) != 0xdeadf00du ||
		pg_read_u16(header + 4) != 10 || files % 32 || eas % 16 ||
		op < 8 || dl < 12)
		return PG_CORRUPT;
	layout->files = files / 32;
	layout->eas = eas / 16;
	layout->data_file = pg_read_u32(header + 16);
	layout->table = 24 + op + dl;
	layout->ea_table = layout->table + files;
	layout->end = layout->ea_table + eas;
	if (layout->end > size)
		return PG_CORRUPT;
	if (layout->end > SIZE_MAX)
		return PG_LIMIT;
	base->image = (uint8_t *)malloc((size_t)layout->end);
	base->references = (uint32_t *)calloc(
		layout->eas ? layout->eas : 1, sizeof(*base->references));
	base->edited = (uint8_t *)calloc(layout->files ? layout->files : 1, 1);
	if (!base->image || !base->references || !base->edited)
		return PG_NOMEM;
	status = pg_read_span(source->fd, size, 0, base->image,
		(size_t)layout->end);
	if (status != PG_OK)
		return status;
	status = pg_hogg_data(source, layout->table, layout->ea_table,
		layout->end, layout->files, layout->eas, layout->data_file,
		&base->data, &base->slots, &base->slot_count);
	if (status != PG_OK)
		return status;
	uint8_t *journal = base->image + 24 + op;
	uint32_t selected = pg_read_u32(journal)
		? pg_read_u32(journal + 8) : pg_read_u32(journal + 4);

	if (selected > dl - 12)
		return PG_CORRUPT;
	base->actions = journal + 12;
	return pg_batch_apply_actions(base, selected);
}

static pg_status pg_batch_validate_input(pg_context *context,
	const pg_hogg_record *record)
{
	if (!record || (record->has_ea != 0 && record->has_ea != 1) ||
		pg_read_u32(record->file + 8) == UINT32_MAX)
		return PG_INVALID;
	int tagged_ea = pg_batch_ea_id(record->file) != UINT32_MAX;

	if (tagged_ea != record->has_ea)
		return PG_INVALID;
	if (record->cached_header_size > UINT32_MAX)
		return PG_LIMIT;
	if (!record->has_ea)
		return record->name || record->cached_header_size
			? PG_INVALID : PG_OK;
	if ((pg_read_u32(record->ea + 12) & 1) ||
		(pg_read_u32(record->ea + 8) &&
			!pg_read_u32(record->file + 8)) ||
		(pg_read_u32(record->ea) != UINT32_MAX) != !!record->name ||
		(pg_read_u32(record->ea + 4) != UINT32_MAX) !=
			!!record->cached_header_size ||
		(record->cached_header_size && !record->cached_header))
		return PG_INVALID;
	if (!record->name)
		return PG_OK;
	size_t length = strlen(record->name);
	size_t needed = 0;

	if (!length || record->name[length - 1] == '/' ||
		record->name[length - 1] == '\\')
		return PG_INVALID;
	if (length >= UINT32_MAX)
		return PG_LIMIT;
	pg_status status = pg_name_normalize(context, record->name,
		NULL, 0, &needed, NULL);

	if (status != PG_CAPACITY)
		return status;
	char reserved[sizeof("?datalist")];

	if (needed == sizeof(reserved)) {
		status = pg_name_normalize(context, record->name, reserved,
			sizeof(reserved), &needed, NULL);
		if (status != PG_OK || !strcmp(reserved, "?datalist"))
			return status == PG_OK ? PG_CONFLICT : status;
	}
	return PG_OK;
}

static void pg_batch_release_ea(pg_hogg_batch_base *base, uint32_t ea)
{
	if (ea != UINT32_MAX && !--base->references[ea]) {
		uint8_t *row = pg_batch_ea(base->image, &base->layout, ea);

		pg_wire_u32(row + 12, 1);
	}
}

static pg_status pg_batch_capacity(uint32_t old, uint64_t needed,
	uint32_t *out)
{
	const uint32_t limit = UINT32_MAX / 32;

	if (old > limit || needed > limit)
		return PG_LIMIT;
	uint64_t capacity = old;

	while (capacity < needed) {
		capacity = capacity < 16 ? 16 : 2 * capacity;
		if (capacity > limit)
			capacity = limit;
	}
	*out = (uint32_t)capacity;
	return PG_OK;
}

static pg_status pg_batch_plan(pg_hogg_batch *batch, pg_hogg_batch_base *base,
	const pg_hogg_edit *edits, size_t count, pg_hogg_batch_layout *layout,
	uint8_t *data_ea)
{
	const pg_hogg_batch_layout *old = &base->layout;
	uint64_t files = 0;
	uint64_t eas = 1;
	uint64_t new_values = old->data_file == UINT32_MAX ? 1 : 0;

	for (uint32_t i = 0; i < old->files; i++) {
		uint8_t *file = pg_batch_file(base->image, old, i);

		if (pg_read_u32(file + 8) == UINT32_MAX)
			continue;
		uint32_t ea = pg_batch_ea_id(file);

		if (ea != UINT32_MAX) {
			if (ea >= old->eas ||
				(pg_read_u32(pg_batch_ea(base->image, old, ea) +
					12) & 1))
				return PG_CORRUPT;
			base->references[ea]++;
		}
		files++;
	}
	if (old->data_file != UINT32_MAX) {
		uint32_t ea = pg_batch_ea_id(
			pg_batch_file(base->image, old, old->data_file));

		memcpy(data_ea, pg_batch_ea(base->image, old, ea), 16);
		pg_batch_release_ea(base, ea);
	} else {
		files++;
		pg_wire_u32(data_ea + 4, UINT32_MAX);
	}
	pg_wire_u32(data_ea + 8, 0);
	for (size_t i = 0; i < count; i++) {
		const pg_hogg_edit *edit = edits + i;
		uint32_t slot = edit->destination_slot;

		if (edit->kind > PG_HOGG_REMOVE)
			return PG_INVALID;
		if (edit->kind != PG_HOGG_ADD) {
			if (slot >= old->files || slot == old->data_file ||
				base->edited[slot])
				return PG_INVALID;
			uint8_t *file = pg_batch_file(base->image, old, slot);

			if (pg_read_u32(file + 8) == UINT32_MAX)
				return PG_NOT_FOUND;
			base->edited[slot] = 1;
			pg_batch_release_ea(base, pg_batch_ea_id(file));
			if (edit->kind == PG_HOGG_REMOVE) {
				memset(file, 0, 32);
				pg_wire_u32(file + 8, UINT32_MAX);
				files--;
				continue;
			}
		} else {
			files++;
		}
		const pg_hogg_record *record = edit->record;
		pg_status status = pg_batch_validate_input(
			batch->source->context, record);

		if (status != PG_OK)
			return status;
		batch->count++;
		eas += record->has_ea;
		new_values += !!record->name + !!record->cached_header_size;
	}
	for (uint32_t i = 0; i < old->eas; i++) {
		uint8_t *row = pg_batch_ea(base->image, old, i);

		eas += !(pg_read_u32(row + 12) & 1);
	}
	/* Ordinary HOGG writers require matching file and EA capacities. */
	uint32_t old_capacity = old->files > old->eas ? old->files : old->eas;
	uint64_t needed = files > eas ? files : eas;
	pg_status status = pg_batch_capacity(old_capacity, needed,
		&layout->files);

	if (status != PG_OK)
		return status;
	layout->eas = layout->files;
	layout->data_file = old->data_file;
	layout->table = old->table;
	layout->ea_table = layout->table + 32 * (uint64_t)layout->files;
	layout->end = layout->ea_table + 16 * (uint64_t)layout->eas;
	uint64_t slots = base->slot_count + new_values;

	if (layout->end > SIZE_MAX || layout->end > UINT32_MAX ||
		slots > INT32_MAX || slots > SIZE_MAX / sizeof(*base->slots))
		return PG_LIMIT;
	if (new_values) {
		pg_pool_value *grown = (pg_pool_value *)realloc(
			base->slots, (size_t)slots * sizeof(*grown));

		if (!grown)
			return PG_NOMEM;
		base->slots = grown;
	}
	batch->image_size = (size_t)layout->end;
	batch->image = (uint8_t *)calloc(1, batch->image_size);
	batch->payloads = (pg_hogg_batch_payload *)calloc(
		batch->count ? batch->count : 1, sizeof(*batch->payloads));
	if (!batch->image || !batch->payloads)
		return PG_NOMEM;
	memcpy(batch->image, base->image, 24);
	memcpy(batch->image + layout->table, base->image + old->table,
		32 * (size_t)old->files);
	memcpy(batch->image + layout->ea_table, base->image + old->ea_table,
		16 * (size_t)old->eas);
	for (uint32_t i = old->files; i < layout->files; i++)
		pg_wire_u32(pg_batch_file(batch->image, layout, i) + 8,
			UINT32_MAX);
	for (uint32_t i = old->eas; i < layout->eas; i++)
		pg_wire_u32(pg_batch_ea(batch->image, layout, i) + 12, 1);
	pg_wire_u32(batch->image + 8, layout->files * 32);
	pg_wire_u32(batch->image + 12, layout->eas * 16);
	return PG_OK;
}

static int pg_batch_range_order(const void *a, const void *b)
{
	const pg_hogg_range *left = (const pg_hogg_range *)a;
	const pg_hogg_range *right = (const pg_hogg_range *)b;

	return left->begin < right->begin ? -1 : left->begin > right->begin;
}

static pg_status pg_batch_advance(uint64_t *offset, uint64_t size)
{
	if (size > INT64_MAX - *offset)
		return PG_LIMIT;
	*offset += size;
	return PG_OK;
}

static pg_status pg_batch_relocations(pg_hogg_batch *batch,
	const pg_hogg_batch_base *base, const pg_hogg_batch_layout *layout,
	uint64_t *cursor)
{
	const pg_hogg_batch_layout *old = &base->layout;

	if (old->end == layout->end)
		return PG_OK;
	if (old->files > SIZE_MAX / sizeof(*batch->moves))
		return PG_LIMIT;
	batch->moves = (pg_hogg_range *)calloc(old->files ? old->files : 1,
		sizeof(*batch->moves));
	if (!batch->moves)
		return PG_NOMEM;
	size_t count = 0;

	for (uint32_t i = 0; i < old->files; i++) {
		if (i == old->data_file || base->edited[i])
			continue;
		uint8_t *file = pg_batch_file(batch->image, layout, i);
		uint32_t size = pg_read_u32(file + 8);
		uint64_t at = pg_read_u64(file);

		if (size && size != UINT32_MAX)
			batch->moves[count++] = {at, at + size, 0};
	}
	qsort(batch->moves, count, sizeof(*batch->moves), pg_batch_range_order);
	/* Coalesce overlaps so aliasing records still point to the same bytes
	 * after relocating a range covered by the expanded tables.
	 */
	size_t moves = 0;

	for (size_t i = 0; i < count; i++) {
		pg_hogg_range range = batch->moves[i];

		if (moves && range.begin < batch->moves[moves - 1].end) {
			if (range.end > batch->moves[moves - 1].end)
				batch->moves[moves - 1].end = range.end;
		} else if (range.begin >= layout->end) {
			break;
		} else {
			batch->moves[moves++] = range;
		}
	}
	batch->move_count = moves;
	for (size_t i = 0; i < moves; i++) {
		pg_hogg_range *range = batch->moves + i;

		range->destination = *cursor;
		pg_status status = pg_batch_advance(cursor,
			range->end - range->begin);

		if (status != PG_OK)
			return status;
	}
	for (uint32_t i = 0; i < old->files; i++) {
		if (i == old->data_file || base->edited[i])
			continue;
		uint8_t *file = pg_batch_file(batch->image, layout, i);
		uint32_t size = pg_read_u32(file + 8);
		uint64_t at = pg_read_u64(file);
		size_t low = 0, high = moves;

		if (!size || size == UINT32_MAX)
			continue;
		while (low < high) {
			size_t mid = low + (high - low) / 2;

			if (batch->moves[mid].end <= at)
				low = mid + 1;
			else
				high = mid;
		}
		if (low < moves && batch->moves[low].begin <= at) {
			const pg_hogg_range *range = batch->moves + low;

			pg_wire_u64(file, range->destination +
				at - range->begin);
		}
	}
	return PG_OK;
}

static uint32_t pg_batch_value(pg_hogg_batch_base *base,
	const void *data, uint32_t length)
{
	if (!length)
		return UINT32_MAX;
	uint32_t id = base->slot_count++;

	base->slots[id] = {(void *)data, length};
	return id;
}

static uint32_t pg_batch_free_file(pg_hogg_batch *batch,
	const pg_hogg_batch_layout *layout, uint32_t *next)
{
	while (pg_read_u32(pg_batch_file(batch->image, layout, *next) + 8) !=
		UINT32_MAX)
		++*next;
	return (*next)++;
}

static uint32_t pg_batch_free_ea(pg_hogg_batch *batch,
	const pg_hogg_batch_layout *layout, uint32_t *next)
{
	uint8_t *row = pg_batch_ea(batch->image, layout, *next);

	while (!(pg_read_u32(row + 12) & 1)) {
		++*next;
		row += 16;
	}
	return (*next)++;
}

struct pg_hogg_batch_frame {
	const pg_pool_value *slots;
	uint8_t *write_at;
};

static pg_status pg_batch_frame_span(void *state, uint32_t id,
	pg_header_cache_span *span)
{
	const pg_hogg_batch_frame *frame = (const pg_hogg_batch_frame *)state;

	span->data = frame->slots[id].data;
	span->size = frame->slots[id].size;
	return PG_OK;
}

static pg_status pg_batch_frame_write(void *state, const void *data,
	size_t size)
{
	pg_hogg_batch_frame *frame = (pg_hogg_batch_frame *)state;

	if (size)
		memcpy(frame->write_at, data, size);
	frame->write_at += size;
	return PG_OK;
}

static pg_status pg_batch_prepare_image(pg_hogg_batch *batch,
	pg_hogg_batch_base *base, pg_hogg_batch_layout *layout,
	const pg_hogg_edit *edits, size_t count, uint8_t *data_ea,
	uint64_t cursor)
{
	uint32_t next_file = 0, next_ea = 0;
	size_t payload = 0;

	if (layout->data_file == UINT32_MAX) {
		layout->data_file =
			pg_batch_free_file(batch, layout, &next_file);
		pg_wire_u32(data_ea, pg_batch_value(base, "?DataList", 10));
	}
	uint32_t data_ea_id = pg_batch_free_ea(batch, layout, &next_ea);

	memcpy(pg_batch_ea(batch->image, layout, data_ea_id), data_ea, 16);
	pg_wire_u32(batch->image + 16, layout->data_file);
	for (size_t i = 0; i < count; i++) {
		const pg_hogg_edit *edit = edits + i;

		if (edit->kind == PG_HOGG_REMOVE)
			continue;
		const pg_hogg_record *record = edit->record;
		uint32_t slot = edit->kind == PG_HOGG_ADD
			? pg_batch_free_file(batch, layout, &next_file)
			: edit->destination_slot;
		uint8_t *file = pg_batch_file(batch->image, layout, slot);
		uint32_t size = pg_read_u32(record->file + 8);

		memcpy(file, record->file, 32);
		pg_wire_u64(file, cursor);
		batch->payloads[payload++] = {cursor, size};
		pg_status status = pg_batch_advance(&cursor, size);

		if (status != PG_OK)
			return status;
		if (record->has_ea) {
			uint32_t id = pg_batch_free_ea(batch, layout, &next_ea);
			uint8_t *ea = pg_batch_ea(batch->image, layout, id);
			uint32_t name_size = record->name
				? (uint32_t)strlen(record->name) + 1 : 0;

			memcpy(ea, record->ea, 16);
			pg_wire_u32(file + 28, id);
			pg_wire_u32(ea, pg_batch_value(base, record->name,
				name_size));
			pg_wire_u32(ea + 4, pg_batch_value(base,
				record->cached_header,
				(uint32_t)record->cached_header_size));
		}
	}
	pg_hogg_batch_frame frame = {base->slots, NULL};
	uint64_t size = 0;
	pg_status status = pg_cache_frame_measure(PG_HEADER_CACHE_HOGG_DATALIST,
		0, base->slot_count, pg_batch_frame_span, &frame, &size);

	if (status != PG_OK)
		return status;
	if (size >= UINT32_MAX || size > SIZE_MAX ||
		size + PG_HOGG_REDO_TOKEN_SIZE > INT64_MAX - cursor)
		return PG_LIMIT;
	batch->data_offset = cursor;
	batch->data_size = (uint32_t)size;
	batch->data = (uint8_t *)malloc((size_t)size);
	if (!batch->data)
		return PG_NOMEM;
	frame.write_at = batch->data;
	status = pg_cache_frame_emit(PG_HEADER_CACHE_HOGG_DATALIST, 0,
		base->slot_count, pg_batch_frame_span, &frame,
		pg_batch_frame_write, &frame);
	if (status != PG_OK)
		return status;
	uint8_t *file = pg_batch_file(batch->image, layout, layout->data_file);
	pg_md5 hash;
	uint8_t digest[16];

	pg_md5_init(&hash);
	pg_md5_update(&hash, batch->data, size);
	pg_md5_finish(&hash, digest);
	pg_wire_u64(file, cursor);
	pg_wire_u32(file + 8, (uint32_t)size);
	memcpy(file + 16, digest, 4);
	pg_wire_u16(file + 24, 0xfffe);
	pg_wire_u32(file + 28, data_ea_id);
	return PG_OK;
}

static pg_status pg_batch_prepare(pg_hogg_batch *batch,
	const pg_hogg_edit *edits, size_t count)
{
	pg_hogg_batch_base base = {};
	pg_hogg_batch_layout layout = {};
	uint8_t data_ea[16] = {};
	pg_status status = pg_batch_load(batch->source, &base);

	if (status == PG_OK)
		status = pg_batch_plan(batch, &base, edits, count, &layout,
			data_ea);
	uint64_t cursor = (uint64_t)batch->source->identity.st_size;

	if (cursor < layout.end)
		cursor = layout.end;
	if (status == PG_OK)
		status = pg_batch_relocations(batch, &base, &layout, &cursor);
	if (status == PG_OK)
		status = pg_batch_prepare_image(batch, &base, &layout, edits,
			count, data_ea, cursor);
	free(base.slots);
	free(base.data);
	free(base.image);
	free(base.references);
	free(base.edited);
	return status;
}

static void pg_batch_dispose(pg_hogg_batch *batch)
{
	free(batch->payloads);
	free(batch->moves);
	free(batch->data);
	free(batch->image);
	free(batch);
}

struct pg_hogg_named_target {
	char *canonical;
	size_t index;
};

static int pg_named_target_order(const void *left, const void *right)
{
	const auto *a = (const pg_hogg_named_target *)left;
	const auto *b = (const pg_hogg_named_target *)right;

	return strcmp(a->canonical, b->canonical);
}

static pg_status pg_batch_named_record(pg_source *source,
	const pg_hogg_named_edit *named, const char *canonical,
	pg_hogg_edit *edit, pg_hogg_record *record)
{
	pg_source_record *selected = NULL;
	pg_status status = pg_source_record_find(source, canonical, &selected);

	if (status != PG_OK)
		return status;
	edit->kind = named->kind;
	if (selected) {
		if (named->kind == PG_HOGG_ADD)
			return PG_EXISTS;
		edit->destination_slot =
			(uint32_t)selected->info.archive_record;
	} else if (named->kind != PG_HOGG_ADD) {
		return PG_NOT_FOUND;
	}
	if (named->kind == PG_HOGG_REMOVE)
		return PG_OK;
	const pg_stored_write_options *options = named->options;

	status = pg_stored_options_check(options, source->format,
		source->checksum_domain, false);
	if (status != PG_OK)
		return status;
	if (selected) {
		if (options->original_name)
			return PG_INVALID;
		record->name = selected->info.original_name;
	} else {
		const char *spelling = named->name;

		if (options->original_name) {
			char *original = NULL;

			status = pg_normalize_owned(source->context,
				options->original_name, &original);
			if (status == PG_OK && strcmp(canonical, original))
				status = PG_INVALID;
			free(original);
			if (status != PG_OK)
				return status;
			spelling = options->original_name;
		}
		record->name = pg_display_owned(spelling);
		if (!record->name)
			return PG_NOMEM;
	}
	record->has_ea = 1;
	record->cached_header = options->cached_header;
	record->cached_header_size = options->cached_header_size;
	pg_wire_u32(record->file + 8, (uint32_t)options->stored_size);
	pg_wire_u32(record->file + 12, (uint32_t)options->mtime);
	memcpy(record->file + 16, options->digest, 4);
	pg_wire_u16(record->file + 24, 0xfffe);
	if (!options->cached_header_size)
		pg_wire_u32(record->ea + 4, UINT32_MAX);
	if (options->encoding == PG_ZLIB)
		pg_wire_u32(record->ea + 8, (uint32_t)options->logical_size);
	edit->record = record;
	return PG_OK;
}

static pg_status pg_batch_prepare_named(pg_hogg_batch *batch,
	const pg_hogg_named_edit *named, size_t count)
{
	if (count > SIZE_MAX / sizeof(pg_hogg_named_target) ||
		count > SIZE_MAX / sizeof(pg_hogg_edit) ||
		count > SIZE_MAX / sizeof(pg_hogg_record))
		return PG_LIMIT;
	auto *targets = (pg_hogg_named_target *)calloc(count,
		sizeof(pg_hogg_named_target));
	auto *edits = (pg_hogg_edit *)calloc(count, sizeof(pg_hogg_edit));
	auto *records = (pg_hogg_record *)calloc(count, sizeof(pg_hogg_record));

	pg_status status = targets && edits && records ? PG_OK : PG_NOMEM;
	for (size_t i = 0; status == PG_OK && i < count; i++) {
		const auto *edit = &named[i];

		if (edit->kind > PG_HOGG_REMOVE ||
			(edit->kind == PG_HOGG_REMOVE && edit->options) ||
			(edit->kind != PG_HOGG_REMOVE && !edit->options)) {
			status = PG_INVALID;
			break;
		}
		targets[i].index = i;
		status = pg_normalize_owned(batch->source->context, edit->name,
			&targets[i].canonical);
		if (status == PG_OK && !strcmp(targets[i].canonical,
			"?datalist"))
			status = PG_CONFLICT;
	}
	if (status == PG_OK) {
		qsort(targets, count, sizeof(*targets), pg_named_target_order);
		for (size_t i = 1; i < count; i++) {
			if (strcmp(targets[i - 1].canonical,
				targets[i].canonical))
				continue;
			status = PG_INVALID;
			break;
		}
	}
	for (size_t i = 0; status == PG_OK && i < count; i++) {
		size_t index = targets[i].index;

		status = pg_batch_named_record(batch->source, &named[index],
			targets[i].canonical, &edits[index], &records[index]);
	}
	if (status == PG_OK)
		status = pg_batch_prepare(batch, edits, count);
	for (size_t i = 0; i < count; i++) {
		if (targets)
			free(targets[i].canonical);
		if (records && named[i].kind == PG_HOGG_ADD)
			free((void *)records[i].name);
	}
	free(records);
	free(edits);
	free(targets);
	return status;
}

static pg_status pg_batch_begin(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_edit *edits, const pg_hogg_named_edit *named,
	size_t count, pg_hogg_batch **out, pg_error *error)
{
	if (out)
		*out = NULL;
	if (!context || !archive || !*archive || (!edits && !named) ||
		!count || !out || checksum_domain > PG_CHECKSUM_STORED)
		return pg_result(PG_INVALID, error);
	if (count > UINT32_MAX / 32)
		return pg_result(PG_LIMIT, error);
	pg_source_options options = {PG_HOGG10, PG_WRITE, checksum_domain};
	pg_source *source = NULL;
	pg_status status = pg_source_open(context, archive, &options, &source,
		error);

	if (status != PG_OK)
		return status;
	pg_hogg_batch *batch = NULL;

	if (source->identity.st_nlink != 1) {
		status = pg_result(PG_CONFLICT, error);
		goto done;
	}
	batch = (pg_hogg_batch *)calloc(1, sizeof(*batch));
	if (!batch) {
		status = pg_result(PG_NOMEM, error);
		goto done;
	}
	batch->source = source;
	batch->staged_length = (uint64_t)source->identity.st_size;
	status = pg_result(named ? pg_batch_prepare_named(batch, named, count) :
		pg_batch_prepare(batch, edits, count), error);
	if (status == PG_OK) {
		pg_context_lock(context);
		source->live_writers++;
		pg_context_unlock(context);
		*out = batch;
		return PG_OK;
	}
	pg_batch_dispose(batch);
done:
	pg_source_close(&source, NULL);
	return status;
}

PG_API pg_status PG_CALL pg_hogg_batch_begin(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_edit *edits, size_t count, pg_hogg_batch **out,
	pg_error *error)
{
	return pg_batch_begin(context, archive, checksum_domain, edits, NULL,
		count, out, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_begin_named(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_named_edit *edits, size_t count, pg_hogg_batch **out,
	pg_error *error)
{
	return pg_batch_begin(context, archive, checksum_domain, NULL, edits,
		count, out, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_open_writer(pg_hogg_batch *batch,
	pg_writer **out, pg_error *error)
{
	if (out)
		*out = NULL;
	if (!batch || !out || batch->finished)
		return pg_result(PG_INVALID, error);
	if (batch->live_writer)
		return pg_result(PG_BUSY, error);
	if (batch->next == batch->count)
		return pg_result(PG_END, error);
	pg_writer *writer = (pg_writer *)calloc(1, sizeof(*writer));

	if (!writer)
		return pg_result(PG_NOMEM, error);
	writer->context = batch->source->context;
	writer->hogg_batch = batch;
	writer->kind = PG_WRITER_HOGG_BATCH;
	writer->options.input_size = batch->payloads[batch->next].size;
	batch->live_writer = 1;
	*out = writer;
	return pg_result(PG_OK, error);
}

static pg_status pg_batch_write_at(int fd, uint64_t offset,
	const void *buffer, size_t size, size_t *bytes, int *native_code)
{
	const uint8_t *at = (const uint8_t *)buffer;

	*bytes = 0;
	while (*bytes < size) {
		size_t length = size - *bytes;

		if (length > INT_MAX)
			length = INT_MAX;
		ssize_t written = pwrite(fd, at + *bytes, length,
			(off_t)(offset + *bytes));

		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0) {
			*native_code = written < 0 ? errno : EIO;
			return PG_IO;
		}
		*bytes += (size_t)written;
	}
	return PG_OK;
}

pg_status pg_hogg_batch_write(pg_writer *writer, const void *buffer,
	size_t size, size_t *bytes, pg_error *error)
{
	pg_hogg_batch *batch = writer->hogg_batch;
	uint64_t offset =
		batch->payloads[batch->next].offset + writer->accepted;
	int native_code = 0;
	pg_status status = pg_batch_write_at(batch->source->fd, offset,
		buffer, size, bytes, &native_code);

	writer->accepted += *bytes;
	if (*bytes && offset + *bytes > batch->staged_length)
		batch->staged_length = offset + *bytes;
	if (status != PG_OK)
		writer->state = PG_WRITER_CLOSE_ONLY;
	return pg_native_result(status, native_code, error);
}

pg_status pg_hogg_batch_finish_writer(pg_writer *writer, pg_error *error)
{
	if (writer->accepted != writer->options.input_size)
		return pg_result(PG_INVALID, error);
	writer->hogg_batch->next++;
	writer->state = PG_WRITER_FINISHED;
	return pg_result(PG_OK, error);
}

void pg_hogg_batch_close_writer(pg_writer *writer)
{
	writer->hogg_batch->live_writer = 0;
}

static pg_status pg_batch_stage_metadata(pg_hogg_batch *batch,
	int *native_code)
{
	pg_source *source = batch->source;
	uint8_t buffer[65536];
	size_t written;

	for (size_t i = 0; i < batch->move_count; i++) {
		const pg_hogg_range *move = batch->moves + i;

		for (uint64_t at = move->begin; at < move->end;) {
			uint64_t left = move->end - at;
			size_t amount = left < sizeof(buffer)
				? (size_t)left : sizeof(buffer);
			pg_status status = pg_read_span(source->fd,
				(uint64_t)source->identity.st_size,
				at, buffer, amount);

			if (status != PG_OK)
				return status;
			status = pg_batch_write_at(source->fd,
				move->destination + at - move->begin, buffer,
				amount, &written, native_code);
			if (status != PG_OK)
				return status;
			at += amount;
		}
	}
	return pg_batch_write_at(source->fd, batch->data_offset,
		batch->data, batch->data_size, &written, native_code);
}

static pg_status pg_batch_observe(pg_hogg_batch *batch, struct stat *current,
	int *native_code)
{
	pg_source *source = batch->source;
	struct stat path;

	if (fstat(source->fd, current) || lstat(source->native_path, &path)) {
		*native_code = errno;
		return PG_IO;
	}
	if (!pg_native_stat_same(current, &path) ||
		current->st_dev != source->identity.st_dev ||
		current->st_ino != source->identity.st_ino ||
		current->st_nlink != 1 ||
		(uint64_t)current->st_size != batch->staged_length)
		return PG_STALE;
	return PG_OK;
}

static pg_status pg_batch_publish(pg_hogg_batch *batch,
	const pg_hogg_transaction_id *id, pg_error *error)
{
	if (!batch || batch->finished)
		return pg_result(PG_INVALID, error);
	if (batch->live_writer)
		return pg_result(PG_BUSY, error);
	if (batch->next != batch->count)
		return pg_result(PG_INVALID, error);
	batch->finished = 1;
	pg_source *source = batch->source;
	struct stat current;
	int native_code = 0;
	pg_status status = pg_batch_observe(batch, &current, &native_code);

	if (status == PG_OK)
		status = pg_batch_stage_metadata(batch, &native_code);
	if (status != PG_OK)
		return pg_native_result(status, native_code, error);
	if (fstat(source->fd, &current))
		return pg_native_result(PG_IO, errno, error);
	uint64_t end = batch->data_offset + batch->data_size;

	if (id)
		return pg_hogg_prepare_save(source->native_path, source->fd,
			&current, (uint64_t)source->identity.st_size,
			batch->image, batch->image_size, end, id, error);
	return pg_hogg_redo_commit(source->native_path, source->fd, &current,
		batch->image, batch->image_size, end, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_commit(pg_hogg_batch *batch,
	pg_error *error)
{
	return pg_batch_publish(batch, NULL, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_prepare(pg_hogg_batch *batch,
	const pg_hogg_transaction_id *id, pg_error *error)
{
	const pg_hogg_transaction_id empty = {};

	if (!id || !memcmp(id->bytes, empty.bytes, sizeof(empty.bytes)))
		return pg_result(PG_INVALID, error);
	return pg_batch_publish(batch, id, error);
}

static pg_status pg_batch_reclaim(pg_hogg_batch *batch, pg_error *error)
{
	pg_source *source = batch->source;
	uint64_t original_length = (uint64_t)source->identity.st_size;

	if (batch->finished || batch->staged_length == original_length)
		return PG_OK;
	struct stat current;
	int native_code = 0;
	pg_status status = pg_batch_observe(batch, &current, &native_code);
	uint64_t live_end = 0;

	if (status == PG_OK)
		status = pg_hogg_mutation_guard(source->native_path,
			&native_code);
	if (status == PG_OK)
		status = pg_hogg_live_end(source->fd, batch->staged_length,
			&live_end);
	if (status == PG_OK && live_end > original_length)
		status = PG_STALE;
	if (status == PG_OK)
		status = pg_batch_observe(batch, &current, &native_code);
	if (status == PG_OK)
		status = pg_native_truncate(source->fd, original_length,
			&native_code);
	if (status == PG_OK && fsync(source->fd)) {
		pg_native_result(PG_COMMITTED, errno, error);
		if (error)
			error->cause = PG_IO;
		return PG_COMMITTED;
	}
	return pg_native_result(status, native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_close(pg_hogg_batch **batch,
	pg_error *error)
{
	if (!batch)
		return pg_result(PG_INVALID, error);
	if (!*batch)
		return pg_result(PG_OK, error);
	pg_hogg_batch *owned = *batch;

	if (owned->live_writer)
		return pg_result(PG_BUSY, error);
	*batch = NULL;
	pg_context *context = owned->source->context;

	pg_context_lock(context);
	pg_status status = pg_batch_reclaim(owned, error);
	owned->source->live_writers--;
	pg_status closed = pg_source_close(&owned->source,
		status == PG_OK ? error : NULL);

	pg_context_unlock(context);
	pg_batch_dispose(owned);
	return status == PG_OK ? closed : status;
}

static pg_status pg_batch_transfer(pg_hogg_scan *donor, uint32_t slot,
	pg_writer *writer, pg_error *error)
{
	uint8_t buffer[65536];

	for (uint64_t at = 0;;) {
		size_t bytes, written;
		pg_status status = pg_hogg_scan_read_stored(donor,
			PG_HOGG_CURRENT, slot, at, buffer, sizeof(buffer),
			&bytes, error);

		if (status == PG_END)
			return pg_writer_finish(writer, error);
		if (status != PG_OK)
			return status;
		status = pg_writer_write(writer, buffer, bytes, &written,
			error);
		if (status != PG_OK)
			return status;
		at += written;
	}
}

PG_API pg_status PG_CALL pg_hogg_batch_apply(pg_context *context,
	const char *archive, const char *donor, uint32_t checksum_domain,
	const pg_hogg_transfer *edits, size_t count, pg_error *error)
{
	if (!context || !archive || !*archive || !edits || !count ||
		checksum_domain > PG_CHECKSUM_STORED)
		return pg_result(PG_INVALID, error);
	if (count > UINT32_MAX / 32 ||
		count > SIZE_MAX / sizeof(pg_hogg_candidate))
		return pg_result(PG_LIMIT, error);
	pg_hogg_edit *plan = (pg_hogg_edit *)calloc(count, sizeof(*plan));
	pg_hogg_candidate *records = (pg_hogg_candidate *)calloc(
		count, sizeof(*records));
	pg_hogg_scan *scan = NULL;
	pg_hogg_batch *batch = NULL;
	pg_status status = PG_OK;

	if (!plan || !records)
		status = pg_result(PG_NOMEM, error);
	for (size_t i = 0; status == PG_OK && i < count; i++) {
		plan[i].kind = edits[i].kind;
		plan[i].destination_slot = edits[i].destination_slot;
		if (edits[i].kind > PG_HOGG_REMOVE) {
			status = pg_result(PG_INVALID, error);
			break;
		}
		if (edits[i].kind == PG_HOGG_REMOVE)
			continue;
		if (!scan)
			status = pg_hogg_scan_open(context, donor,
				checksum_domain, &scan, error);
		if (status != PG_OK)
			break;
		pg_hogg_candidate *record = records + i;

		status = pg_hogg_scan_record(scan, PG_HOGG_CURRENT,
			edits[i].donor_slot, record, error);
		if (status != PG_OK)
			break;
		if (record->payload_status != PG_OK ||
			(record->name_status != PG_OK &&
				record->name_status != PG_NOT_FOUND) ||
			(record->header_status != PG_OK &&
				record->header_status != PG_NOT_FOUND)) {
			status = pg_result(PG_CORRUPT, error);
			break;
		}
		plan[i].record = &record->record;
	}
	if (status == PG_OK)
		status = pg_hogg_batch_begin(context, archive, checksum_domain,
			plan, count, &batch, error);
	for (size_t i = 0; status == PG_OK && i < count; i++) {
		if (edits[i].kind == PG_HOGG_REMOVE)
			continue;
		pg_writer *writer = NULL;

		status = pg_hogg_batch_open_writer(batch, &writer, error);
		if (status == PG_OK)
			status = pg_batch_transfer(scan, edits[i].donor_slot,
				writer, error);
		pg_writer_close(&writer, NULL);
	}
	if (status == PG_OK)
		status = pg_hogg_scan_close(&scan, error);
	if (status == PG_OK)
		status = pg_hogg_batch_commit(batch, error);
	pg_error cleanup = {};
	pg_status closed = pg_hogg_batch_close(&batch, &cleanup);

	if (status == PG_OK && closed != PG_OK) {
		status = pg_result(PG_COMMITTED, error);
		if (error) {
			error->cause = closed;
			error->native_code = cleanup.native_code;
		}
	}
	pg_hogg_scan_close(&scan, NULL);
	free(records);
	free(plan);
	return status;
}
