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
	uint32_t frame_header;
	uint32_t header_size;
	size_t checkpoint_header;
};

struct pg_hogg_batch {
	pg_source *source;
	uint8_t *image;
	size_t image_size;
	uint8_t *data;
	uint32_t data_size;
	uint64_t data_offset;
	uint64_t payload_end;
	uint64_t final_length;
	uint64_t original_length;
	uint64_t original_table;
	uint64_t original_offset;
	uint32_t original_files;
	uint32_t original_data_file;
	uint32_t original_slot;
	uint32_t original_size;
	uint64_t staged_length;
	pg_hogg_range *moves;
	size_t move_count;
	pg_hogg_batch_payload *payloads;
	uint8_t *headers;
	size_t headers_size;
	size_t header_progress;
	size_t count;
	size_t next;
	uint64_t partial;
	pg_hogg_session session;
	bool persistent;
	bool preserve_views;
	bool header_ready;
	pg_writer *live_writer;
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
	uint8_t *slot_used;
	uint32_t next_value;
	uint32_t *references;
	uint8_t *edited;
	pg_hogg_range *gaps;
	size_t gap_count;
	size_t next_gap;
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

static pg_status pg_batch_load(pg_source *source, uint64_t size,
	pg_hogg_batch_base *base)
{
	uint8_t header[24];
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
			!!record->cached_header_size)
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

static void pg_batch_mark_values(pg_hogg_batch_base *base, const uint8_t *ea)
{
	for (size_t i = 0; i < 2; i++) {
		uint32_t id = pg_read_u32(ea + 4 * i);

		if (id < base->slot_count)
			base->slot_used[id] = 1;
	}
}

static pg_status pg_batch_reuse_values(pg_hogg_batch_base *base,
	const uint8_t *data_ea)
{
	size_t count = base->slot_count ? base->slot_count : 1;

	base->slot_used = (uint8_t *)calloc(count, 1);
	if (!base->slot_used)
		return PG_NOMEM;
	if (base->layout.data_file != UINT32_MAX)
		pg_batch_mark_values(base, data_ea);
	for (uint32_t i = 0; i < base->layout.eas; i++) {
		const uint8_t *ea = pg_batch_ea(base->image, &base->layout, i);

		if (!(pg_read_u32(ea + 12) & 1))
			pg_batch_mark_values(base, ea);
	}
	for (uint32_t i = 0; i < base->slot_count; i++)
		if (!base->slot_used[i])
			base->slots[i] = {};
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
		if (record->cached_header_size && !record->cached_header) {
			if (batch->headers_size > SIZE_MAX - 16 ||
				record->cached_header_size >
					SIZE_MAX - 16 - batch->headers_size)
				return PG_LIMIT;
			batch->headers_size += record->cached_header_size + 16;
		}
		batch->count++;
		eas += record->has_ea;
		new_values += !!record->name + !!record->cached_header_size;
	}
	for (uint32_t i = 0; i < old->eas; i++) {
		uint8_t *row = pg_batch_ea(base->image, old, i);

		eas += !(pg_read_u32(row + 12) & 1);
	}
	if (batch->persistent) {
		pg_status status = pg_batch_reuse_values(base, data_ea);

		if (status != PG_OK)
			return status;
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
	if (batch->headers_size) {
		batch->headers = (uint8_t *)calloc(1, batch->headers_size);
		if (!batch->headers)
			return PG_NOMEM;
	}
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

/* Build the complement of all live original extents, including members
 * the pending edit will replace or remove. Those remain readable.
 */
static pg_status pg_batch_gaps(pg_hogg_batch_base *base, uint64_t size)
{
	size_t files = base->layout.files;

	if (files >= SIZE_MAX / sizeof(*base->gaps))
		return PG_LIMIT;
	base->gaps = (pg_hogg_range *)calloc(files + 1,
		sizeof(*base->gaps));
	if (!base->gaps)
		return PG_NOMEM;
	size_t count = 0;

	for (uint32_t i = 0; i < base->layout.files; i++) {
		const uint8_t *row = pg_batch_file(base->image, &base->layout,
			i);
		uint32_t length = pg_read_u32(row + 8);
		uint64_t offset = pg_read_u64(row);

		if (!length || length == UINT32_MAX)
			continue;
		if (offset < base->layout.end || offset > size ||
			length > size - offset)
			return PG_CORRUPT;
		base->gaps[count++] = {offset, offset + length, 0};
	}
	qsort(base->gaps, count, sizeof(*base->gaps), pg_batch_range_order);
	uint64_t cursor = base->layout.end;

	for (size_t i = 0; i < count; i++) {
		pg_hogg_range occupied = base->gaps[i];

		if (cursor < occupied.begin)
			base->gaps[base->gap_count++] =
				{cursor, occupied.begin, 0};
		if (occupied.end > cursor)
			cursor = occupied.end;
	}
	if (cursor < size)
		base->gaps[base->gap_count++] = {cursor, size, 0};
	return PG_OK;
}

static pg_status pg_batch_reserve(pg_hogg_batch_base *base,
	uint64_t table_end, uint64_t size, uint64_t *cursor, uint64_t *offset)
{
	if (size) {
		while (base->next_gap < base->gap_count) {
			auto *gap = &base->gaps[base->next_gap];
			uint64_t begin = gap->begin < table_end ? table_end :
				gap->begin;

			if (begin <= gap->end && size <= gap->end - begin) {
				*offset = begin;
				gap->begin = begin + size;
				return PG_OK;
			}
			base->next_gap++;
		}
	}
	*offset = *cursor;
	return pg_batch_advance(cursor, size);
}

static pg_status pg_batch_relocations(pg_hogg_batch *batch,
	const pg_hogg_batch_base *base, const pg_hogg_batch_layout *layout,
	uint64_t *cursor)
{
	const pg_hogg_batch_layout *old = &base->layout;

	if (old->end == layout->end)
		return PG_OK;
	size_t files = old->files;

	if (files > SIZE_MAX / sizeof(*batch->moves))
		return PG_LIMIT;
	batch->moves = (pg_hogg_range *)calloc(files ? files : 1,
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
	uint32_t id;

	if (base->slot_used) {
		while (base->next_value < base->slot_count &&
			base->slot_used[base->next_value])
			base->next_value++;
		id = base->next_value++;
		if (id == base->slot_count)
			base->slot_count++;
	} else {
		id = base->slot_count++;
	}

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
	pg_hogg_batch *batch;
	size_t next_header;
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

	if (frame->batch->headers) {
		pg_hogg_batch *batch = frame->batch;

		while (frame->next_header < batch->count &&
			!batch->payloads[frame->next_header].header_size)
			frame->next_header++;
		if (frame->next_header < batch->count) {
			auto *payload = &batch->payloads[frame->next_header];
			auto *header = batch->headers +
				payload->checkpoint_header;

			if (data == header) {
				size_t offset = frame->write_at - batch->data;

				payload->frame_header = (uint32_t)offset;
				frame->next_header++;
			}
		}
	}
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
	size_t payload = 0, header_frontier = 0;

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
		pg_hogg_batch_payload *planned = &batch->payloads[payload++];

		pg_status status = pg_batch_reserve(base, layout->end, size,
			&cursor, &planned->offset);

		if (status != PG_OK)
			return status;
		pg_wire_u64(file, planned->offset);
		planned->size = size;
		const void *cached = record->cached_header;

		if (record->cached_header_size && !cached) {
			planned->header_size =
				(uint32_t)record->cached_header_size;
			planned->checkpoint_header = header_frontier;
			cached = batch->headers + header_frontier;
			header_frontier += planned->header_size + (size_t)16;
		}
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
				cached,
				(uint32_t)record->cached_header_size));
		}
	}
	pg_hogg_batch_frame frame = {base->slots, NULL, batch, 0};
	uint64_t size = 0;
	pg_status status = pg_cache_frame_measure(PG_HEADER_CACHE_HOGG_DATALIST,
		0, base->slot_count, pg_batch_frame_span, &frame, &size);

	if (status != PG_OK)
		return status;
	if (size >= UINT32_MAX || size > SIZE_MAX)
		return PG_LIMIT;
	batch->payload_end = cursor;
	base->next_gap = 0;
	status = pg_batch_reserve(base, layout->end, size, &cursor,
		&batch->data_offset);
	if (status != PG_OK || PG_HOGG_REDO_TOKEN_SIZE > INT64_MAX - cursor)
		return PG_LIMIT;
	batch->final_length = cursor;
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
	pg_wire_u64(file, batch->data_offset);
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
	pg_status status = pg_batch_load(batch->source, batch->original_length,
		&base);

	if (status == PG_OK) {
		batch->original_table = base.layout.table;
		batch->original_files = base.layout.files;
		batch->original_data_file = base.layout.data_file;
		batch->original_slot = UINT32_MAX;
	}
	if (status == PG_OK && batch->persistent && !batch->preserve_views)
		status = pg_batch_gaps(&base, batch->original_length);
	if (status == PG_OK)
		status = pg_batch_plan(batch, &base, edits, count, &layout,
			data_ea);
	if (status == PG_OK && batch->preserve_views &&
		layout.end != base.layout.end)
		status = PG_UNSUPPORTED;
	uint64_t cursor = batch->original_length;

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
	free(base.gaps);
	free(base.slot_used);
	return status;
}

static void pg_batch_dispose(pg_hogg_batch *batch)
{
	free(batch->headers);
	free(batch->payloads);
	free(batch->moves);
	free(batch->data);
	free(batch->image);
	free(batch);
}

static size_t pg_batch_header_frontier(const pg_hogg_batch *batch,
	size_t completed)
{
	if (!batch->headers)
		return 0;
	while (completed) {
		const auto *payload = &batch->payloads[--completed];

		if (payload->header_size)
			return payload->checkpoint_header +
				payload->header_size + 16;
	}
	return 0;
}

static void pg_batch_header_digest(const uint8_t *data, size_t size,
	uint8_t digest[16])
{
	pg_md5 hash;

	pg_md5_init(&hash);
	pg_md5_update(&hash, data, size);
	pg_md5_finish(&hash, digest);
}

static void pg_batch_plan_digest(const pg_hogg_batch *batch, uint8_t *digest)
{
	pg_md5 hash;
	uint8_t domain[4];

	pg_wire_u32(domain, batch->source->checksum_domain);
	pg_md5_init(&hash);
	pg_md5_update(&hash, domain, sizeof(domain));
	pg_md5_update(&hash, batch->image, batch->image_size);
	pg_md5_update(&hash, batch->data, batch->data_size);
	pg_md5_finish(&hash, digest);
}

static pg_status pg_batch_resume(pg_hogg_batch *batch, int *native_code)
{
	const pg_hogg_session *session = &batch->session;
	uint8_t digest[16];

	pg_batch_plan_digest(batch, digest);
	if (memcmp(digest, session->plan, sizeof(digest)))
		return PG_CONFLICT;
	if (session->completed > batch->count ||
		(session->completed == batch->count && session->partial))
		return PG_CORRUPT;
	if (session->completed < batch->count &&
		session->partial > batch->payloads[session->completed].size)
		return PG_CORRUPT;
	if (session->metadata_capacity != batch->headers_size ||
		session->metadata_length != pg_batch_header_frontier(batch,
			(size_t)session->completed))
		return PG_CORRUPT;
	pg_status status = pg_hogg_session_metadata(batch->source->native_path,
		session, batch->headers, native_code);

	if (status != PG_OK)
		return status;
	uint64_t minimum = batch->original_length;

	for (size_t i = 0; i < session->completed; i++) {
		uint64_t end = batch->payloads[i].offset +
			batch->payloads[i].size;

		if (batch->payloads[i].size && end > minimum)
			minimum = end;
		const auto *payload = &batch->payloads[i];

		if (payload->header_size) {
			uint8_t header_digest[16];
			const uint8_t *data = batch->headers +
				payload->checkpoint_header;

			pg_batch_header_digest(data, payload->header_size,
				header_digest);
			if (memcmp(header_digest, data + payload->header_size,
					sizeof(header_digest)))
				return PG_CHECKSUM;
		}
	}
	if (session->partial) {
		uint64_t end = batch->payloads[session->completed].offset +
			session->partial;

		if (end > minimum)
			minimum = end;
	}
	if (session->length < minimum ||
		session->length > batch->payload_end ||
		batch->staged_length > batch->final_length +
			PG_HOGG_REDO_TOKEN_SIZE)
		return PG_STALE;
	if (batch->staged_length != session->length) {
		auto *source = batch->source;

		status = pg_hogg_session_reap_prepare(source->native_path,
			source->fd, &source->identity, session, native_code);
		if (status == PG_OK)
			status = pg_native_truncate(source->fd, session->length,
				native_code);
		if (status != PG_OK)
			return status;
		batch->staged_length = session->length;
	}
	batch->next = (size_t)session->completed;
	batch->partial = session->partial;
	batch->header_progress = (size_t)session->metadata_length;
	return PG_OK;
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
		source->checksum_domain, true);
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
	size_t count,
	const pg_hogg_transaction_id *id, pg_hogg_batch **out,
	pg_hogg_batch_progress *progress,
	pg_error *error, bool preserve_views = false)
{
	if (out)
		*out = NULL;
	if (!context || !archive || !*archive || (!edits && !named) ||
		!count || !out ||
		checksum_domain > PG_CHECKSUM_STORED)
		return pg_result(PG_INVALID, error);
	if (count > UINT32_MAX / 32)
		return pg_result(PG_LIMIT, error);
	pg_source_options options = {PG_HOGG10, PG_WRITE, checksum_domain};
	pg_source *source = NULL;
	pg_status status = id ? pg_source_open_hogg_session(context, archive,
		&options, &source, error, preserve_views) :
		pg_source_open(context, archive,
		&options, &source, error);

	if (status != PG_OK)
		return status;
	pg_hogg_batch *batch = NULL;
	int native_code = 0;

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
	batch->original_length = batch->staged_length;
	batch->persistent = id != NULL;
	batch->preserve_views = preserve_views;
	if (id) {
		status = pg_hogg_session_load(source->native_path, source->fd,
			&source->identity, id, &batch->session, &native_code);
		if (status == PG_OK)
			batch->original_length = batch->session.original_length;
		else if (status == PG_NOT_FOUND)
			status = PG_OK;
	}
	if (status == PG_OK && preserve_views)
		status = pg_hogg_view_session_guard(source->native_path,
			source->fd, &source->identity, &batch->session,
			&native_code);
	if (status == PG_OK)
		status = named ? pg_batch_prepare_named(batch, named, count) :
			pg_batch_prepare(batch, edits, count);
	if (status == PG_OK && id && batch->session.sequence)
		status = pg_batch_resume(batch, &native_code);
	else if (status == PG_OK && id) {
		batch->session.id = *id;
		batch->session.original_length = batch->original_length;
		batch->session.length = batch->original_length;
		batch->session.metadata_capacity = batch->headers_size;
		pg_batch_plan_digest(batch, batch->session.plan);
		status = pg_hogg_session_create(source->native_path, source->fd,
			&source->identity, &batch->session, &native_code);
	}
	if (status == PG_OK) {
		pg_context_lock(context);
		source->live_writers++;
		pg_context_unlock(context);
		if (progress)
			*progress = {batch->next, batch->partial};
		*out = batch;
		return pg_result(PG_OK, error);
	}
	status = pg_native_result(status, native_code, error);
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
		count, NULL, out, NULL, error);
}

static pg_status pg_batch_open_session(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_edit *edits, const pg_hogg_named_edit *named,
	size_t count,
	const pg_hogg_transaction_id *id, pg_hogg_batch **out,
	pg_hogg_batch_progress *progress, pg_error *error,
	bool preserve_views = false)
{
	const pg_hogg_transaction_id empty = {};

	if (out)
		*out = NULL;
	if (progress)
		*progress = {};
	if (!progress || !id || !memcmp(id->bytes, empty.bytes,
			sizeof(id->bytes)))
		return pg_result(PG_INVALID, error);
	return pg_batch_begin(context, archive, checksum_domain, edits, named,
		count, id, out, progress, error, preserve_views);
}

PG_API pg_status PG_CALL pg_hogg_batch_open_session(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_edit *edits, size_t count,
	const pg_hogg_transaction_id *id, pg_hogg_batch **out,
	pg_hogg_batch_progress *progress, pg_error *error)
{
	return pg_batch_open_session(context, archive, checksum_domain, edits,
		NULL, count, id, out, progress, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_begin_named(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_named_edit *edits, size_t count, pg_hogg_batch **out,
	pg_error *error)
{
	return pg_batch_begin(context, archive, checksum_domain, NULL, edits,
		count, NULL, out, NULL, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_open_named_session(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_named_edit *edits, size_t count,
	const pg_hogg_transaction_id *id, pg_hogg_batch **out,
	pg_hogg_batch_progress *progress, pg_error *error)
{
	return pg_batch_open_session(context, archive, checksum_domain, NULL,
		edits, count, id, out, progress, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_open_view_session(pg_context *context,
	const char *archive, uint32_t checksum_domain,
	const pg_hogg_named_edit *edits, size_t count,
	const pg_hogg_transaction_id *id, pg_hogg_batch **out,
	pg_hogg_batch_progress *progress, pg_error *error)
{
	return pg_batch_open_session(context, archive, checksum_domain, NULL,
		edits, count, id, out, progress, error, true);
}

PG_API pg_status PG_CALL pg_hogg_batch_measure(const pg_hogg_batch *batch,
	pg_hogg_batch_usage *out, pg_error *error)
{
	if (out)
		*out = {};
	if (!batch || !out)
		return pg_result(PG_INVALID, error);
	out->archive_growth = batch->final_length - batch->original_length +
		PG_HOGG_REDO_TOKEN_SIZE;
	for (size_t i = 0; i < batch->move_count; i++)
		out->relocated_bytes += batch->moves[i].end -
			batch->moves[i].begin;
	out->metadata_bytes = (uint64_t)batch->image_size +
		PG_HOGG_PREPARE_FILE_OVERHEAD;
	if (batch->persistent)
		out->metadata_bytes += PG_HOGG_SESSION_FILE_OVERHEAD +
			(uint64_t)batch->headers_size;
	return pg_result(PG_OK, error);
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
	writer->accepted = batch->partial;
	batch->live_writer = writer;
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
	if (batch->persistent)
		batch->partial = writer->accepted;
	if (*bytes && offset + *bytes > batch->staged_length)
		batch->staged_length = offset + *bytes;
	if (status != PG_OK)
		writer->state = PG_WRITER_CLOSE_ONLY;
	return pg_native_result(status, native_code, error);
}

pg_status pg_hogg_batch_finish_writer(pg_writer *writer, pg_error *error)
{
	pg_hogg_batch *batch = writer->hogg_batch;
	const auto *payload = &batch->payloads[batch->next];

	if (writer->accepted != writer->options.input_size ||
		(payload->header_size && !batch->header_ready))
		return pg_result(PG_INVALID, error);
	if (payload->header_size)
		batch->header_progress = payload->checkpoint_header +
			payload->header_size + 16;
	batch->next++;
	batch->partial = 0;
	batch->header_ready = false;
	writer->state = PG_WRITER_FINISHED;
	return pg_result(PG_OK, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_set_cached_header(pg_hogg_batch *batch,
	const void *data, size_t size, pg_error *error)
{
	if (!batch || batch->finished ||
		!batch->live_writer || batch->next == batch->count ||
		batch->live_writer->state != PG_WRITER_ACTIVE ||
		!data || !size ||
		size != batch->payloads[batch->next].header_size)
		return pg_result(PG_INVALID, error);
	uint8_t *header = batch->headers +
		batch->payloads[batch->next].checkpoint_header;

	memcpy(header, data, size);
	if (batch->persistent)
		pg_batch_header_digest(header, size, header + size);
	batch->header_ready = true;
	return pg_result(PG_OK, error);
}

void pg_hogg_batch_close_writer(pg_writer *writer)
{
	writer->hogg_batch->live_writer = NULL;
	writer->hogg_batch->header_ready = false;
}

static pg_status pg_batch_stage_metadata(pg_hogg_batch *batch,
	int *native_code)
{
	pg_source *source = batch->source;
	uint8_t buffer[65536];
	size_t written;

	if (batch->headers) {
		for (size_t i = 0; i < batch->count; i++) {
			const auto *payload = &batch->payloads[i];

			if (payload->header_size) {
				const auto *header = batch->headers +
					payload->checkpoint_header;

				memcpy(batch->data + payload->frame_header,
					header, payload->header_size);
			}
		}
		uint8_t digest[16];
		size_t table = 24 + pg_read_u16(batch->image + 6) +
			pg_read_u16(batch->image + 20);
		uint32_t slot = pg_read_u32(batch->image + 16);

		pg_batch_header_digest(batch->data, batch->data_size, digest);
		size_t checksum = table + 32 * (size_t)slot + 16;

		memcpy(batch->image + checksum, digest, 4);
	}
	for (size_t i = 0; i < batch->move_count; i++) {
		const pg_hogg_range *move = batch->moves + i;

		for (uint64_t at = move->begin; at < move->end;) {
			uint64_t left = move->end - at;
			size_t amount = left < sizeof(buffer)
				? (size_t)left : sizeof(buffer);
			pg_status status = pg_read_span(source->fd,
				batch->original_length,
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

PG_API pg_status PG_CALL pg_hogg_batch_checkpoint(pg_hogg_batch *batch,
	pg_error *error)
{
	if (!batch || !batch->persistent || batch->finished)
		return pg_result(PG_INVALID, error);
	struct stat current;
	int native_code = 0;
	pg_status status = pg_batch_observe(batch, &current, &native_code);

	if (status == PG_OK) {
		pg_source *source = batch->source;

		batch->session.length = batch->staged_length;
		batch->session.completed = batch->next;
		batch->session.partial = batch->partial;
		batch->session.metadata_length = batch->header_progress;
		status = pg_hogg_session_checkpoint(source->native_path,
			source->fd, &current, &batch->session, batch->headers,
			&native_code);
	}
	if (status == PG_INDETERMINATE)
		batch->finished = 1;
	return pg_native_result(status, native_code, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_restart_entry(pg_hogg_batch *batch,
	pg_error *error)
{
	if (!batch || !batch->persistent || batch->finished ||
		batch->next == batch->count)
		return pg_result(PG_INVALID, error);
	if (batch->live_writer)
		return pg_result(PG_BUSY, error);
	batch->partial = 0;
	batch->header_ready = false;
	return pg_hogg_batch_checkpoint(batch, error);
}

static pg_status pg_batch_read(pg_hogg_batch *batch, uint64_t length,
	uint64_t start, uint64_t size, uint64_t offset, void *buffer,
	size_t capacity, size_t *bytes, pg_error *error)
{
	if (offset > size)
		return pg_result(PG_INVALID, error);
	if (offset == size && capacity)
		return pg_result(PG_END, error);
	size_t take = size - offset < capacity ? (size_t)(size - offset) :
		capacity;
	if (!take)
		return pg_result(PG_OK, error);
	pg_status status = pg_read_span(batch->source->fd, length,
		start + offset, buffer, take);

	if (status == PG_OK)
		*bytes = take;
	return pg_result(status, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_read_staged(pg_hogg_batch *batch,
	size_t payload_index, uint64_t offset, void *buffer, size_t capacity,
	size_t *bytes, pg_error *error)
{
	if (bytes)
		*bytes = 0;
	if (!batch || batch->finished || !bytes || (capacity && !buffer))
		return pg_result(PG_INVALID, error);
	if (payload_index >= batch->count || payload_index > batch->next)
		return pg_result(PG_NOT_FOUND, error);
	const auto *payload = &batch->payloads[payload_index];
	uint64_t size = payload->size;

	if (payload_index == batch->next) {
		size = batch->partial;
		if (!batch->persistent && batch->live_writer &&
			batch->live_writer->state != PG_WRITER_FINISHED)
			size = batch->live_writer->accepted;
	}
	return pg_batch_read(batch, batch->staged_length, payload->offset,
		size, offset, buffer, capacity, bytes, error);
}

PG_API pg_status PG_CALL pg_hogg_batch_read_original(pg_hogg_batch *batch,
	uint32_t slot, uint64_t offset, void *buffer, size_t capacity,
	size_t *bytes, pg_error *error)
{
	if (bytes)
		*bytes = 0;
	if (!batch || batch->finished || !bytes || (capacity && !buffer))
		return pg_result(PG_INVALID, error);
	if (slot >= batch->original_files ||
		slot == batch->original_data_file)
		return pg_result(PG_NOT_FOUND, error);
	if (batch->original_slot != slot) {
		uint8_t row[32];
		pg_status status = pg_read_span(batch->source->fd,
			batch->original_length,
			batch->original_table + 32 * (uint64_t)slot,
			row, sizeof(row));

		if (status != PG_OK)
			return pg_result(status, error);
		batch->original_slot = slot;
		batch->original_offset = pg_read_u64(row);
		batch->original_size = pg_read_u32(row + 8);
	}
	if (batch->original_size == UINT32_MAX)
		return pg_result(PG_NOT_FOUND, error);
	return pg_batch_read(batch, batch->original_length,
		batch->original_offset, batch->original_size, offset, buffer,
		capacity, bytes, error);
}

static pg_status pg_batch_publish(pg_hogg_batch *batch,
	const pg_hogg_transaction_id *id, pg_error *error)
{
	if (!batch || batch->finished)
		return pg_result(PG_INVALID, error);
	if (batch->persistent && (!id || memcmp(id->bytes,
			batch->session.id.bytes, sizeof(id->bytes))))
		return pg_result(PG_CONFLICT, error);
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
	uint64_t end = batch->final_length;

	if (id) {
		status = pg_hogg_prepare_save(source->native_path, source->fd,
			&current, batch->original_length, batch->image,
			batch->image_size, end, id, error);
		if (status != PG_OK || !batch->persistent)
			return status;
		status = pg_hogg_session_remove(source->native_path, source->fd,
			&current, id, &native_code);
		if (status == PG_OK)
			return pg_result(PG_OK, error);
		pg_native_result(PG_INDETERMINATE, native_code, error);
		if (error)
			error->cause = status;
		return PG_INDETERMINATE;
	}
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

	if (!id && batch && batch->persistent)
		id = &batch->session.id;
	if (!id || !memcmp(id->bytes, empty.bytes, sizeof(empty.bytes)))
		return pg_result(PG_INVALID, error);
	return pg_batch_publish(batch, id, error);
}

static pg_status pg_batch_reclaim(pg_hogg_batch *batch, pg_error *error)
{
	pg_source *source = batch->source;
	uint64_t original_length = (uint64_t)source->identity.st_size;

	if (batch->persistent || batch->finished ||
		batch->staged_length == original_length)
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
