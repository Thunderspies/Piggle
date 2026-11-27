#ifndef PIGGLE_INTERNAL_HPP
#define PIGGLE_INTERNAL_HPP

#include <piggle/types.h>
#include "digest.hpp"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include "win_posix.hpp"
#else
#include <unistd.h>
#include <pthread.h>
#endif

static inline size_t pg_atomic_load(const size_t *value)
{
#ifdef _WIN64
	return (size_t)InterlockedCompareExchange64(
		(volatile LONG64 *)value, 0, 0);
#elif defined(_WIN32)
	return (size_t)InterlockedCompareExchange(
		(volatile LONG *)value, 0, 0);
#else
	return __atomic_load_n(value, __ATOMIC_ACQUIRE);
#endif
}

static inline void pg_atomic_increment(size_t *value)
{
#ifdef _WIN64
	InterlockedIncrement64((volatile LONG64 *)value);
#elif defined(_WIN32)
	InterlockedIncrement((volatile LONG *)value);
#else
	__atomic_add_fetch(value, 1, __ATOMIC_ACQ_REL);
#endif
}

static inline size_t pg_atomic_decrement(size_t *value)
{
#ifdef _WIN64
	return (size_t)InterlockedDecrement64((volatile LONG64 *)value);
#elif defined(_WIN32)
	return (size_t)InterlockedDecrement((volatile LONG *)value);
#else
	return __atomic_sub_fetch(value, 1, __ATOMIC_ACQ_REL);
#endif
}

static inline int pg_atomic_compare_exchange(size_t *value,
		size_t *expected, size_t desired)
{
#ifdef _WIN32
	size_t before = *expected;
#ifdef _WIN64
	size_t found = (size_t)InterlockedCompareExchange64(
		(volatile LONG64 *)value, (LONG64)desired, (LONG64)before);
#else
	size_t found = (size_t)InterlockedCompareExchange(
		(volatile LONG *)value, (LONG)desired, (LONG)before);
#endif
	*expected = found;
	return found == before;
#else
	return __atomic_compare_exchange_n(value, expected, desired, 0,
		__ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
#endif
}

struct pg_context {
	uint64_t next_id;
	size_t children;
	pg_source *sources;
#ifdef _WIN32
	CRITICAL_SECTION coordination;
#else
	pthread_mutex_t coordination;
#endif
};

/* Coordinate cached views and references before taking source locks. */
pg_status pg_context_sync_create(pg_context *context);
void pg_context_sync_destroy(pg_context *context);
void pg_context_lock(pg_context *context);
void pg_context_unlock(pg_context *context);

static inline size_t pg_context_children(const pg_context *context)
{
	return pg_atomic_load(&context->children);
}

static inline void pg_context_child_add(pg_context *context)
{
	pg_atomic_increment(&context->children);
}

static inline void pg_context_child_drop(pg_context *context)
{
	pg_atomic_decrement(&context->children);
}

/* Header snapshots share immutable bytes under the context lock. */
struct pg_header_blob {
	size_t references;
};

static inline pg_header_blob *pg_header_copy(const void *data, size_t size)
{
	if (size > SIZE_MAX - sizeof(pg_header_blob))
		return NULL;
	pg_header_blob *blob =
		(pg_header_blob *)malloc(sizeof(*blob) + size);

	if (blob) {
		blob->references = 1;
		memcpy(blob + 1, data, size);
	}
	return blob;
}

static inline void pg_header_release(pg_header_blob *blob, const void *data)
{
	if (blob) {
		if (!--blob->references)
			free(blob);
	} else {
		free((void *)data);
	}
}

struct pg_source_record;
struct pg_source_child {
	char *name;
	size_t parent_size;
	size_t members;
	size_t descendants;
	pg_source_record *record;
};

struct pg_source_record {
	pg_source_child *child_patch;
	size_t child_patch_count;
	pg_header_blob *header_blob;
	pg_source_record *next;
	pg_source_record *previous;
	uint32_t attributes;
	pg_file_info info;
	uint64_t payload_offset;
	char *native_path;
	struct stat identity;
};

/* Archive records own their metadata in the local-master representation. */
static inline pg_source_record *pg_record_archive_new()
{
	return (pg_source_record *)calloc(1, sizeof(pg_source_record));
}

static inline void pg_record_release(pg_source_record *record)
{
	for (size_t i = 0; i < record->child_patch_count; i++)
		free(record->child_patch[i].name);
	free(record->child_patch);
	free((void *)record->info.canonical_name);
	free((void *)record->info.original_name);
	pg_header_release(record->header_blob, record->info.cached_header);
	free(record->native_path);
	free(record);
}

/* Order a name against the contiguous prefix/ descendant range. */
static inline int pg_descendant_order(const char *name, const char *prefix)
{
	size_t length = strlen(prefix);
	int order = strncmp(name, prefix, length);

	return order ? order : (unsigned char)name[length] - '/';
}

/* A shallow scope includes the prefix itself and its immediate children. */
static inline int pg_name_in_scope(const char *name, const char *prefix,
		int recursive)
{
	const char *relative = name;

	if (prefix && *prefix) {
		size_t length = strlen(prefix);

		if (strncmp(name, prefix, length))
			return 0;
		if (!name[length])
			return 1;
		if (name[length] != '/')
			return 0;
		relative += length + 1;
	}
	return recursive || !strchr(relative, '/');
}

extern "C" pg_status pg_source_files_depth(pg_source *source,
	const char *prefix,
		int recursive, pg_cursor **out, pg_error *error);
extern "C" pg_status pg_tree_files_depth(pg_tree *tree, const char *prefix,
		int recursive, pg_cursor **out, pg_error *error);
extern "C" pg_status pg_source_discover_tree(pg_source *source,
	const char *prefix,
		uint32_t depth, pg_error *error);

extern "C" pg_status pg_source_name_kind(pg_source *source, const char *name);
extern "C" pg_status pg_source_writer_name_check(pg_source *source,
		const char *name);
extern "C" pg_status pg_source_request_tree_subtree(pg_source *source,
		const char *prefix, pg_error *error);

struct pg_source_request {
	pg_source_request *next;
	char *name;
};

struct pg_source_sync;

struct pg_builder_entry;
struct pg_hogg_cache {
	uint8_t header[24];
	uint8_t *files;
	uint8_t *eas;
	pg_source_record **records;
	uint32_t file_count;
	uint32_t ea_count;
	uint32_t data_file;
	uint32_t data_count;
	uint32_t free_file;
	uint32_t free_ea;
};

struct pg_source {
	pg_source_sync *sync;
	int internal_mutation;
	uint64_t full_reconciliations;
	pg_hogg_cache *hogg_cache;
	const pg_builder_entry *mutation_entry;
	uint64_t changed_record;
	pg_context *context;
	pg_source *next_in_context;
	char *native_path;
	char *staging_directory;
	pg_source_record *records;
	pg_source_child *children;
	size_t child_count;
	size_t child_capacity;
	pg_source_record **slot_index;
	size_t slot_capacity;
	pg_source_record **record_index;
	size_t record_count;
	size_t record_capacity;
	pg_source_request *exact_requests;
	pg_source_request *prefix_requests;
	pg_source_request *shallow_requests;
	struct stat identity;
	pg_id id;
	uint64_t generation;
	size_t refs;
	size_t live_readers;
	size_t live_writers;
	uint32_t format;
	uint32_t access;
	uint32_t checksum_domain;
	int fd;
	int stale;
	int recovery_required;
	int loose_root_requested;
	int scan_shallow;
	int watch_wd;
#ifdef _WIN32
	HANDLE native_watch;
	HANDLE native_event;
	int native_armed;
	OVERLAPPED native_overlapped;
	uint8_t native_buffer[8192];
#endif
	struct pg_tree *attached;
};

static inline pg_source_record *pg_source_copy_record(pg_source *source,
	uint64_t slot, pg_id copy_id)
{
	pg_source_record *record = slot < source->slot_capacity
		? source->slot_index[slot] : NULL;

	return record && record->info.copy_id == copy_id ? record : NULL;
}

/* Prepare physical lookup before publishing an archive inventory. */
static inline pg_status pg_source_slots_reserve(pg_source *source,
		size_t capacity)
{
	if (capacity <= source->slot_capacity)
		return PG_OK;
	if (capacity > SIZE_MAX / sizeof(*source->slot_index))
		return PG_LIMIT;
	pg_source_record **items = (pg_source_record **)realloc(
		source->slot_index, capacity * sizeof(*items));

	if (!items)
		return PG_NOMEM;
	memset(items + source->slot_capacity, 0,
		(capacity - source->slot_capacity) * sizeof(*items));
	source->slot_index = items;
	source->slot_capacity = capacity;
	return PG_OK;
}

static inline pg_status pg_source_slots_prepare(pg_source *source)
{
	size_t capacity = 0;

	if (source->format == PG_LOOSE)
		return PG_OK;
	for (pg_source_record *r = source->records; r; r = r->next) {
		if (r->info.archive_record >= SIZE_MAX)
			return PG_LIMIT;
		size_t required = (size_t)r->info.archive_record + 1;

		if (capacity < required)
			capacity = required;
	}
	pg_status status = pg_source_slots_reserve(source, capacity);

	if (status != PG_OK)
		return status;
	for (pg_source_record *r = source->records; r; r = r->next)
		source->slot_index[r->info.archive_record] = r;
	return PG_OK;
}

static inline void pg_source_slots_take(pg_source *source, pg_source *probe)
{
	free(source->slot_index);
	source->slot_index = probe->slot_index;
	source->slot_capacity = probe->slot_capacity;
	probe->slot_index = NULL;
	probe->slot_capacity = 0;
}

static inline void pg_source_index_clear(pg_source *source)
{
	for (size_t i = 0; i < source->child_count; i++)
		free(source->children[i].name);
	free(source->children);
	source->children = NULL;
	source->child_count = 0;
	source->child_capacity = 0;
	free(source->record_index);
	source->record_index = NULL;
	source->record_count = 0;
	source->record_capacity = 0;
}

static inline int pg_source_child_directory(const pg_source_child *child)
{
	return child->descendants || (child->record &&
		S_ISDIR(child->record->identity.st_mode));
}

pg_status pg_source_children_prepare(pg_source *source);
pg_status pg_source_children_prepare_cut(pg_source *probe, pg_source *source,
		const char *prefix, int recursive);
pg_status pg_source_children_scope(pg_source *source, const char *prefix,
		pg_source_child **out, size_t *count);
static inline void pg_source_children_take(pg_source *source, pg_source *probe)
{
	source->children = probe->children;
	source->child_count = probe->child_count;
	source->child_capacity = probe->child_capacity;
	probe->children = NULL;
	probe->child_count = 0;
	probe->child_capacity = 0;
}

void pg_source_hogg_cache_clear(pg_source *source);

pg_status pg_source_record_find(pg_source *source, const char *name,
	pg_source_record **out);

pg_status pg_normalize_owned(pg_context *context, const char *name,
	char **out);
char *pg_display_owned(const char *name);
pg_status pg_stored_options_check(const pg_stored_write_options *stored,
	uint32_t format, uint32_t checksum_domain, bool deferred_header);

pg_status pg_source_records_scope(pg_source *source, const char *prefix,
		pg_source_record ***out, size_t *count);

pg_status pg_source_sync_create(pg_source *source);
void pg_source_sync_destroy(pg_source *source);
void pg_source_lock(pg_source *source);
void pg_source_unlock(pg_source *source);
pg_status pg_native_writer_lease(int fd, int *native_code);
/* Check archive sidecars after acquiring a native writer lease. */
pg_status pg_hogg_mutation_guard(const char *path, int *native_code,
	bool allow_session = false);
pg_status pg_native_target_lease(const char *path, int exists, int *out,
		int *native_code);

struct pg_tree_source_state {
	pg_source_child *children;
	size_t child_count;
	size_t child_capacity;
	pg_source_record **slot_index;
	size_t slot_capacity;
	pg_source_record *records;
	const char *prefix;
	int scoped;
	int recursive;
	pg_source_request *exact_requests;
	pg_source_request *prefix_requests;
	pg_source_request *shallow_requests;
	struct stat identity;
	uint64_t generation;
	int loose_root_requested;
	int captured;
};

struct pg_root_binding {
	pg_root_binding *next;
	pg_source *source;
	pg_source_record *records;
	struct stat identity;
	uint64_t generation;
	int fd;
};

struct pg_managed_scope {
	pg_managed_scope *next;
	char *prefix;
	uint32_t depth;
};

struct pg_source_edit {
	pg_source *source;
	const char *name;
	pg_source_record *old;
	pg_source_record *record;
};

pg_status pg_source_exact_stage(pg_source *source, const char *name,
		pg_source_record **out, pg_error *error);
pg_status pg_source_exact_reserve(pg_source *source,
		pg_source_edit *edits, size_t count);
void pg_source_exact_publish(pg_source_edit *edit);
pg_status pg_tree_exact_changes(pg_tree *tree, int *handled, pg_error *error);

struct pg_native_hint {
	pg_native_hint *next;
	pg_source *source;
	char *name;
	int subtree;
	int processed;
};

struct pg_native_watch {
	pg_native_watch *next;
	pg_source *source;
	char *relative;
	int wd;
};

struct pg_tree {
	pg_context *context;
	pg_source **sources;
	struct pg_tree_scope *scopes;
	pg_managed_scope *managed;
	pg_native_hint *hints;
	pg_native_watch *watches;
	struct pg_tree_batch *pending_head;
	struct pg_tree_batch *pending_tail;
	size_t count;
	size_t capacity;
	uint64_t next_sequence;
	uint32_t watch_mode;
	int polling;
	int reconciling;
	int loss_reported;
	int loss_pending;
	int native_dirty;
	const char *query_name;
	int partial_changes;
	int native_repair;
	int native_fd;
	size_t refs;
	int closed;
#ifdef _WIN32
	DWORD control_thread;
#else
	pthread_t control_thread;
#endif
};

struct pg_tree_batch {
	pg_tree_batch *next;
	char *invalid_name;
	char *invalid_scope;
	pg_cursor *before;
	pg_cursor *after;
	pg_cursor *replacement;
	pg_tree_scope *scope;
	size_t before_index;
	size_t after_index;
};

struct pg_tree_scope {
	pg_tree_scope *next;
	char *prefix;
	pg_cursor *baseline;
	size_t reader_refs;
	int exact;
	int shallow;
	int managed;
	int dirty;
};

pg_status pg_tree_retain(pg_tree *tree);
void pg_tree_release(pg_tree *tree);
void pg_tree_scope_lock(pg_tree *tree);
void pg_tree_scope_unlock(pg_tree *tree);
int pg_tree_on_control_thread(const pg_tree *tree);
pg_status pg_tree_control_status(const pg_tree *tree, int mutation);
pg_status pg_source_control_status(const pg_source *source, int mutation);
pg_status pg_hogg_live_end(int fd, uint64_t size, uint64_t *out);

struct pg_file {
	pg_header_blob *header_blob;
	pg_source *source;
	uint32_t attributes;
	pg_tree *origin_tree;
	pg_file_info info;
	uint64_t payload_offset;
	struct stat source_identity;
	char *native_path;
};

struct pg_cursor {
	pg_context *context;
	pg_source *source;
	pg_file **files;
	size_t count;
	size_t position;
};

pg_status pg_indexed_directories(pg_source **sources, size_t count,
		const char *prefix, int recursive, const char ***out,
		size_t *size);
int pg_directory_names_contain(const char **names, size_t count,
		const char *name);

struct pg_unpack_item {
	pg_source *source;
	pg_file *selection;
	char *name;
	pg_id copy_id;
	uint64_t copy_generation;
	struct stat parent_identity;
	struct stat target_identity;
	int target_exists;
};

struct pg_unpack_target {
	pg_context *context;
	char *root_path;
	int root_fd;
	struct stat root_identity;
	pg_unpack_item *items;
	size_t count;
	size_t live_writers;
	uint32_t flags;
};

pg_status pg_source_retain(pg_source *source);
pg_status pg_source_release(pg_source *source, int *native_code);

struct pg_reader {
	pg_md5 hash;
	void *verifier;
	int sequential;
	pg_status verification_status;
	pg_header_blob *header_blob;
	pg_context *context;
	pg_source *source;
	pg_tree *watch_tree;
	pg_tree_scope *watch_scope;
	char *native_path;
	pg_reader_info info;
	pg_file_info file_info;
	struct stat identity;
	uint64_t position;
	uint64_t payload_offset;
	void *decoder;
	uint32_t representation;
	int fd;
	int failed;
	int verified;
};

extern "C" pg_status pg_tree_reader_scope_add(pg_tree *tree, pg_file *file,
		pg_tree_scope **out, pg_error *error);
extern "C" void pg_tree_reader_scope_remove(pg_tree *tree,
		pg_tree_scope *scope);
extern "C" void pg_tree_reader_scope_sweep(pg_tree *tree);
extern "C" pg_status pg_tree_scope_snapshot(pg_tree *tree,
		pg_tree_scope *scope, pg_cursor **out,
		pg_error *error);
extern "C" pg_status pg_tree_cursor_clone(pg_cursor *source,
		pg_cursor **out);
pg_status pg_tree_queue_changes(pg_tree *tree, pg_error *error);
pg_status pg_tree_queue_topology(pg_tree *tree, pg_error *error);
extern "C" pg_status pg_source_find_fresh(pg_source *source, const char *name,
		pg_file **out, pg_error *error);
int pg_tree_manages(pg_tree *tree, const char *name);
pg_status pg_tree_observe_name(pg_tree *tree, const char *name,
		pg_error *error);
pg_status pg_tree_manage_scan(pg_tree *tree, pg_error *error);
void pg_tree_manage_discard(pg_tree *tree);
pg_status pg_tree_hint_add(pg_tree *tree, pg_source *source,
		const char *name, int subtree);
void pg_tree_hint_discard(pg_tree *tree, pg_source *source);
pg_status pg_tree_hints_reconcile(pg_tree *tree, pg_error *error);
pg_status pg_tree_invalidate_managed(pg_tree *tree);
pg_status pg_tree_entry_snapshot(pg_tree *tree, pg_tree_scope *scope,
		pg_cursor **out, pg_error *error);
extern "C" pg_status pg_source_rebind_root(pg_source *source,
		int *changed, pg_root_binding **saved, pg_error *error);
extern "C" void pg_source_rebind_finish(pg_root_binding *saved, int commit);
extern "C" pg_status pg_source_select(pg_source *source,
		pg_source_record *selected, pg_file **out, pg_error *error);
extern "C" pg_status pg_source_refresh_name(pg_source *source,
		const char *name, int recursive, pg_error *error);
pg_status pg_tree_native_reconcile(pg_tree *tree, pg_error *error);
void pg_tree_pending_discard(pg_tree *tree);
extern "C" pg_status pg_tree_sources_save(pg_tree *tree,
		pg_tree_source_state **out);
extern "C" pg_status pg_tree_rescan_scopes(pg_tree *tree,
		pg_error *error);
extern "C" void pg_tree_sources_restore(pg_tree *tree,
		pg_tree_source_state *saved);
extern "C" void pg_tree_sources_discard(pg_tree *tree,
		pg_tree_source_state *saved);

struct pg_builder_entry {
	pg_builder_entry *next;
	pg_builder_entry *left;
	pg_builder_entry *right;
	unsigned height;
	char *canonical_name;
	char *original_name;
	void *cached_header;
	size_t cached_header_size;
	uint64_t stage_offset;
	uint64_t logical_size;
	uint64_t stored_size;
	int64_t mtime;
	uint32_t encoding;
	uint8_t digest[16];
};

struct pg_archive_builder {
	pg_context *context;
	char *native_path;
	char *leaf;
	int parent_fd;
	FILE *staging;
	char *staging_directory;
	char *staging_path;
	int staging_parent_fd;
	char *staging_leaf;
	int private_hogg;
	char *session_path;
	int session_fd;
	int session_lock;
	int discard_session;
	int retain_staging;
	int published;
	int visiting;
	uint64_t original_stage_device;
	uint64_t original_stage_inode;
	uint64_t payload_copied_bytes;
	uint64_t whole_archive_copied_bytes;
	uint64_t relocated_bytes;
	uint64_t growth_events;
	uint64_t metadata_reserved;
	pg_builder_entry *entries;
	pg_builder_entry *entries_tail;
	pg_builder_entry *name_index;
	uint64_t entry_count;
	uint64_t hogg_user_capacity;
	uint64_t name_comparisons;
	struct stat target;
	uint32_t format;
	uint32_t flags;
	uint32_t checksum_domain;
	size_t live_writers;
	int target_exists;
	int finished;
};

pg_builder_entry *pg_builder_name_find(pg_archive_builder *builder,
	const char *name);
void pg_builder_entry_insert(pg_archive_builder *builder,
	pg_builder_entry *entry);

pg_status pg_session_publication_prepare(pg_archive_builder *builder,
	const struct stat *created, pg_error *error);

enum pg_writer_kind {
	PG_WRITER_BUILDER = 1,
	PG_WRITER_NATIVE = 2,
	PG_WRITER_SOURCE_ARCHIVE = 3,
	PG_WRITER_HOGG_BATCH = 4
};

enum pg_writer_state {
	PG_WRITER_ACTIVE = 0,
	PG_WRITER_CLOSE_ONLY,
	PG_WRITER_FINISHED
};

struct pg_hogg_batch;

struct pg_writer {
	pg_archive_builder *builder;
	pg_hogg_batch *hogg_batch;
	pg_builder_entry *pending_entry;
	pg_context *context;
	pg_source *source;
	pg_unpack_target *unpack_target;
	FILE *input;
	char *native_path;
	char *leaf;
	int parent_fd;
	struct stat target;
	struct stat archive_identity;
	pg_id target_copy_id;
	uint64_t target_copy_generation;
	uint64_t target_record;
	int named_target;
	int metadata_only;
	int stored_unchecked;
	uint32_t flags;
	int target_exists;
	char *canonical_name;
	char *original_name;
	void *cached_header;
	pg_write_options options;
	uint64_t accepted;
	uint32_t kind;
	uint32_t state;
};

extern "C" pg_status pg_writer_open_native_for_source(pg_context *context,
		pg_source *source,
		const char *native_path, const pg_write_options *options,
		uint32_t flags, pg_writer **out, pg_error *error);

pg_status pg_transfer_bytes(pg_reader *reader, pg_writer *writer,
		pg_error *error);
pg_status pg_pack_cursor(pg_cursor **cursor, const char *native_archive,
		uint32_t format, const pg_pack_options *options,
		pg_error *error);

pg_status pg_unpack_cursor(pg_cursor *cursor, pg_context *context,
		const char *native_directory, uint32_t flags,
		pg_error *error);

pg_status pg_hogg_batch_write(pg_writer *writer, const void *buffer,
	size_t size, size_t *bytes, pg_error *error);
pg_status pg_hogg_batch_finish_writer(pg_writer *writer, pg_error *error);
void pg_hogg_batch_close_writer(pg_writer *writer);

pg_status pg_source_hogg_delete(pg_file *file, int keep_ea, pg_error *error);
pg_status pg_source_pigg_delete(pg_file *file, pg_error *error);
pg_status pg_source_archive_finish(pg_writer *writer, pg_error *error);
struct pg_metadata_options;
pg_status pg_source_update_metadata(pg_file *file,
		const pg_metadata_options *options, pg_error *error);

pg_status pg_tree_native_add_source(pg_tree *tree, pg_source *source,
		int *native_code);
void pg_tree_native_remove_source(pg_tree *tree, pg_source *source);

static inline pg_status pg_result(pg_status status, pg_error *error)
{
	if (error) {
		memset(error, 0, sizeof(*error));
		error->status = status;
		error->cause = status;
		error->offset = UINT64_MAX;
	}
	return status;
}

static inline pg_status pg_native_result(pg_status status, int native_code,
		pg_error *error)
{
	pg_result(status, error);
	if (error)
		error->native_code = native_code;
	return status;
}

static inline const char *pg_native_basename(const char *path)
{
	const char *leaf = path;

	for (; *path; path++) {
		if (*path == '/'
#ifdef _WIN32
			|| *path == '\\'
#endif
			)
			leaf = path + 1;
	}
	return leaf;
}

char *pg_native_absolute(const char *path, pg_status *status,
		int *native_code);

pg_status pg_staging_resolve(const char *directory, char **out,
	int *native_code);
FILE *pg_staging_open(const char *directory, char **named_path);

#endif
