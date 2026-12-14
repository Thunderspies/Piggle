/* HOGG v10 batch editing, physical inspection, and salvage. */
#ifndef PIGGLE_HOGG_H
#define PIGGLE_HOGG_H
#include <piggle/archive_builder.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct pg_hogg_batch pg_hogg_batch;
typedef struct pg_hogg_scan pg_hogg_scan;

/* Opaque nonzero identifier supplied by the caller. Do not reuse an ID for
 * another transaction on the same archive. */
typedef struct pg_hogg_transaction_id {
	uint8_t bytes[16];
} pg_hogg_transaction_id;

/* Little-endian wire rows. has_ea is 0 or 1. name is the resolved original
 * spelling, or NULL for an unnamed record. An empty cached header is absent.
 * For input, supply resolved values when the donor rows reference them.
 * Batch creation copies the rows and spans and assigns all destination IDs
 * and offsets. The rows determine lengths, encoding, timestamp, and digest.
 * Batch plans may declare a cached header size and leave its pointer NULL
 * to supply those bytes before finishing the corresponding writer.
 */
typedef struct pg_hogg_record {
	uint8_t file[32];
	uint8_t ea[16];
	int has_ea;
	const char *name;
	const void *cached_header;
	size_t cached_header_size;
} pg_hogg_record;

enum { PG_HOGG_ADD = 0, PG_HOGG_REPLACE, PG_HOGG_REMOVE };
typedef struct pg_hogg_edit {
	uint32_t kind;
	uint32_t destination_slot; /* Ignored for ADD. */
	const pg_hogg_record *record; /* Required except for REMOVE. */
} pg_hogg_edit;

/* Named edits select the pre-batch winner for a normalized file name under
 * the writer lease.
 * ADD requires an absent name; REPLACE and REMOVE require an existing name.
 * Match exact file names; implied directories do not occupy a file name.
 * Duplicate normalized names are INVALID. REMOVE requires NULL options;
 * other edits require stored-write options with the archive checksum domain.
 * Replacement preserves original_name; an override is INVALID. ADD may
 * supply an original_name normalizing to name. A nonzero cached_header_size
 * with NULL bytes declares a deferred header for the corresponding writer.
 * The ordinary stored-write metadata and format limits apply. Caller accepts
 * the stored payload. Physical edits remain available for exact slot selection.
 */
typedef struct pg_hogg_named_edit {
	uint32_t kind;
	const char *name;
	const pg_stored_write_options *options;
} pg_hogg_named_edit;

/* Open an existing HOGG v10 for one batch of physical edits. Requires a
 * regular, singly linked destination and an exclusive writer lease. The
 * caller keeps other HOGG consumers out through commit or recovery.
 * Edits, count (>0), and out are required. Copy all descriptors; clear out
 * on failure. Use the archive's checksum domain for all input records.
 * Targets refer to the pre-batch table. Duplicate targets are INVALID.
 * ADD uses free slots after removals. Destination metadata stays live until
 * commit. Serialize access to the batch and each owned writer.
 */
PG_API pg_status PG_CALL pg_hogg_batch_begin(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_edit *edits, size_t count, pg_hogg_batch **out,
		pg_error *error);

/* Begin an ordinary batch using named edits. The same lease, ownership,
 * ordering, and publication contracts apply as for pg_hogg_batch_begin.
 * Descriptors are copied; out is NULL on failure. ADD on an occupied name
 * returns EXISTS; absent REPLACE or REMOVE returns NOT_FOUND.
 */
PG_API pg_status PG_CALL pg_hogg_batch_begin_named(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_named_edit *edits, size_t count,
		pg_hogg_batch **out, pg_error *error);

/* The completed count excludes removals. partial_bytes describes the
 * durable prefix of the next stored payload, or zero at the end.
 */
typedef struct pg_hogg_batch_progress {
	size_t completed;
	uint64_t partial_bytes;
} pg_hogg_batch_progress;

/* Create or resume an unselected session. A resume must supply the same
 * ID and an equivalent ordered edit plan. The existing archive and an
 * adjacent progress record bind the session; foreign state is rejected.
 * Requires an exclusive writer lease as for ordinary begin. Out is NULL
 * and progress is zero on error. Ordinary begin and normal writers return
 * BUSY when a session exists. Leave all other writers out, even between
 * resumptions.
 */
PG_API pg_status PG_CALL pg_hogg_batch_open_session(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_edit *edits, size_t count,
		const pg_hogg_transaction_id *id, pg_hogg_batch **out,
		pg_hogg_batch_progress *progress, pg_error *error);

/* Create or resume a persistent batch using named edits. Names and metadata
 * follow pg_hogg_batch_begin_named; the persistent ID, equivalent ordered
 * plan, lease, progress and output contracts follow open_session.
 */
PG_API pg_status PG_CALL pg_hogg_batch_open_named_session(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_named_edit *edits, size_t count,
		const pg_hogg_transaction_id *id, pg_hogg_batch **out,
		pg_hogg_batch_progress *progress, pg_error *error);

/* Optional views preserve the stored extents of previously accepted HOGGs.
 * Save captures the metadata of a clean batch-compatible HOGG. view_path
 * must be a new file in caller-controlled storage. Keep the archive and
 * its adjacent .piggle-views marker together. Delete an unwanted view
 * file to drop it. Forget revokes every saved view of this installation.
 * Ordinary writable source opens retire the marker before granting access.
 * All operations require an exclusive lease; exclude external writers and
 * forget views on external change. These APIs do not hash game payloads.
 */
#define PG_HOGG_RETAINED_VIEWS 1
PG_API pg_status PG_CALL pg_hogg_view_save(pg_context *context,
		const char *archive, const char *view_path, pg_error *error);
PG_API pg_status PG_CALL pg_hogg_views_forget(pg_context *context,
		const char *archive, pg_error *error);

/* Stage a saved table for existing transaction_apply/discard. An absent
 * or revoked epoch or replaced archive cannot restore an old view. An
 * unexplained length or native change-stamp mismatch returns STALE.
 * Unchanged table geometry and a regular, singly linked file are required.
 */
PG_API pg_status PG_CALL pg_hogg_view_prepare(pg_context *context,
		const char *archive, const char *view_path,
		const pg_hogg_transaction_id *id, pg_error *error);

/* Like open_named_session, reserving prior payloads and DataLists.
 * New payloads append; table growth returns UNSUPPORTED. The caller can
 * forget old views and use an ordinary session to change the geometry.
 */
PG_API pg_status PG_CALL pg_hogg_batch_open_view_session(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_named_edit *edits, size_t count,
		const pg_hogg_transaction_id *id, pg_hogg_batch **out,
		pg_hogg_batch_progress *progress, pg_error *error);

enum {
	PG_HOGG_TRANSACTION_ABSENT = 0,
	PG_HOGG_TRANSACTION_STAGING,
	PG_HOGG_TRANSACTION_PREPARED,
	PG_HOGG_TRANSACTION_SELECTED
};

/* Progress and unchanged_since_checkpoint describe a staging transaction.
 * unchanged_since_checkpoint is one only when native length and change/
 * modification timestamps match. Zero indicates additional writes or an
 * observation that cannot establish stability. Other states report zero
 * for both fields. Neither field verifies payload integrity.
 */
typedef struct pg_hogg_transaction_info {
	uint32_t state;
	pg_hogg_batch_progress progress;
	int unchanged_since_checkpoint;
} pg_hogg_transaction_info;

/* Inspect a pending transaction on a regular, singly linked HOGG under a
 * short exclusive writer lease. No record returns OK with ABSENT. Matching
 * prepared or selected records take precedence over a staging checkpoint.
 * A different ID returns CONFLICT. Malformed records return their validation
 * error. A selected redo without a transaction ID returns RECOVERY_REQUIRED.
 * No publication or cleanup. out required and zeroed on error, other inputs
 * borrow through return. Observation and progress do not verify payloads.
 */
PG_API pg_status PG_CALL pg_hogg_transaction_inspect(pg_context *context,
		const char *archive, const pg_hogg_transaction_id *id,
		pg_hogg_transaction_info *out, pg_error *error);

typedef struct pg_hogg_batch_usage {
	uint64_t archive_growth;
	uint64_t relocated_bytes;
	uint64_t metadata_bytes;
} pg_hogg_batch_usage;

/* Measure the planned logical growth, copied original extent bytes and
 * maximum adjacent session/redo file bytes. archive_growth includes the
 * publication token. metadata_bytes excludes metadata in the archive.
 * Outputs do not predict filesystem block allocation. out is required.
 */
PG_API pg_status PG_CALL pg_hogg_batch_measure(const pg_hogg_batch *batch,
		pg_hogg_batch_usage *out, pg_error *error);

/* Sync writes and commit one progress checkpoint. A current writer may
 * be open. INDETERMINATE requires closing and reopening the session.
 * Completed payloads have the same caller verification contract as
 * ordinary batch writes. A partial payload must be verified before
 * finishing it. Closing a session retains its last durable checkpoint.
 */
PG_API pg_status PG_CALL pg_hogg_batch_checkpoint(pg_hogg_batch *batch,
		pg_error *error);

/* Read accepted stored bytes from an available staged payload. Index counts
 * non-removal edits in writer order. Completed payloads expose their full
 * stored size; the next exposes its accepted prefix (ordinary batches only
 * while its writer is open). Future or out-of-range indices return NOT_FOUND.
 * Offset is payload-relative, at most the accepted length. Positive read
 * at end returns END; zero capacity permits NULL buffer and returns OK.
 * bytes required and cleared on error. Serialize with the batch and writer;
 * the operation performs no payload integrity verification.
 */
PG_API pg_status PG_CALL pg_hogg_batch_read_staged(pg_hogg_batch *batch,
		size_t payload_index, uint64_t offset, void *buffer,
		size_t capacity, size_t *bytes, pg_error *error);

/* Reset the next payload to zero and checkpoint the new progress. Close
 * its writer before calling. Earlier completed entries are retained.
 */
PG_API pg_status PG_CALL pg_hogg_batch_restart_entry(pg_hogg_batch *batch,
		pg_error *error);

/* Supply a deferred cached header for the current batch writer. Exactly
 * the declared size is required. Data borrows only through return. Repeat
 * after reopening a partial entry. Completed entries retain their headers
 * with their durable progress; prepare requires all entries finished.
 */
PG_API pg_status PG_CALL pg_hogg_batch_set_cached_header(pg_hogg_batch *batch,
		const void *data, size_t size, pg_error *error);

/* Read stored bytes from a live pre-batch physical slot under its lease.
 * Offset is payload-relative. A positive read at end returns END. bytes
 * is required. Slot data is not checked against a digest.
 */
PG_API pg_status PG_CALL pg_hogg_batch_read_original(pg_hogg_batch *batch,
		uint32_t slot, uint64_t offset, void *buffer, size_t capacity,
		size_t *bytes, pg_error *error);

/* Open the next non-removal edit in input order. Payload bytes are already
 * accepted by the caller, as for the stored builder writer. Use ordinary
 * write/finish/close. Finish seals exactly the declared stored size. Close
 * without finish permits retry of that entry. Session writers retain the
 * accepted prefix and reopen at its end. Close before opening another
 * writer. END means every payload was staged. out is NULL on failure/END.
 */
PG_API pg_status PG_CALL pg_hogg_batch_open_writer(pg_hogg_batch *batch,
		pg_writer **out, pg_error *error);

/* Commit an ordinary batch; persistent sessions use prepare and
 * pg_hogg_transaction_apply (commit returns CONFLICT for a session).
 * Require all payloads sealed and the writer closed. Make the redo durable,
 * install the entire batch and complete the redo. After an accepted commit
 * attempt, only close is allowed. RECOVERY_REQUIRED means the batch must
 * roll forward, INDETERMINATE means redo selection was uncertain, and
 * COMMITTED means installation succeeded with a later cleanup error.
 */
PG_API pg_status PG_CALL pg_hogg_batch_commit(pg_hogg_batch *batch,
		pg_error *error);

/* Seal a durable, unpublished batch. Require all payloads finished and the
 * writer closed. Borrow id through return. Old metadata remains readable.
 * An ordinary batch requires a nonzero ID. A persistent session accepts
 * NULL to use its own ID, or the matching explicit ID; a different ID
 * returns CONFLICT. Preparing a session retires its checkpoint.
 * An accepted attempt leaves batch close-only, including on failure.
 * Close releases the lease. After INDETERMINATE, resolve the ID using the
 * caller's durable decision. Apply or discard the prepare explicitly. */
PG_API pg_status PG_CALL pg_hogg_batch_prepare(pg_hogg_batch *batch,
		const pg_hogg_transaction_id *id, pg_error *error);

/* Release ownership, without implicit commit. A live writer returns BUSY.
 * NULL *batch succeeds. Before a publication attempt, reclaim the batch's
 * append if the archive still matches, except in a persistent session.
 * Cleanup can report an error after consuming the handle. Prepared data
 * and session checkpoints survive close.
 */
PG_API pg_status PG_CALL pg_hogg_batch_close(pg_hogg_batch **batch,
		pg_error *error);

/* Publish a matching prepared transaction or recover a matching selected
 * transaction. Require a regular, singly linked HOGG and its exclusive
 * writer lease. Borrow inputs through return. Retire the record after
 * successful apply. Staging -> BUSY; absent -> NOT_FOUND. Verify archive
 * contents when the record is absent to determine whether an earlier apply
 * finished. Different ID -> CONFLICT. Selection makes the edit irrevocable.
 * The caller must coordinate any other archives.
 */
PG_API pg_status PG_CALL pg_hogg_transaction_apply(pg_context *context,
		const char *archive, const pg_hogg_transaction_id *id,
		pg_error *error);

/* Discard a matching unselected staging or prepared transaction and reclaim
 * its unpublished tail. An absent transaction returns NOT_FOUND. Selected
 * work returns RECOVERY_REQUIRED; a different ID returns CONFLICT. Require
 * a regular, singly linked HOGG and its exclusive writer lease. Borrow inputs
 * through return. If prepared retirement succeeds and reclamation fails,
 * use pg_hogg_trim_tail after recovery.
 */
PG_API pg_status PG_CALL pg_hogg_transaction_discard(pg_context *context,
		const char *archive, const pg_hogg_transaction_id *id,
		pg_error *error);

/* Truncate unreferenced space beyond the last live physical extent. Require
 * an exclusive lease on a regular, singly linked HOGG. Preserve all live
 * rows, the DataList, and zero-length anchors. BUSY for prepared work,
 * RECOVERY_REQUIRED for selected redo. removed_bytes is required and zero
 * until truncation succeeds. An error after truncation can report the bytes
 * removed. Interior holes are untouched. */
PG_API pg_status PG_CALL pg_hogg_trim_tail(pg_context *context,
		const char *archive, uint64_t *removed_bytes, pg_error *error);

typedef struct pg_hogg_transfer {
	uint32_t kind;
	uint32_t destination_slot; /* Ignored for ADD. */
	uint32_t donor_slot; /* Ignored for REMOVE. */
} pg_hogg_transfer;

/* Read physical slots from one separate HOGG and apply the batch. Both
 * archives use checksum_domain. The caller accepts the donor payloads.
 * Borrow paths and edits through return. donor may be NULL for removals
 * only. Otherwise the donor must have a readable current view.
 */
PG_API pg_status PG_CALL pg_hogg_batch_apply(pg_context *context,
		const char *archive, const char *donor,
		uint32_t checksum_domain, const pg_hogg_transfer *edits,
		size_t count, pg_error *error);

enum { PG_HOGG_CURRENT = 0, PG_HOGG_REDO };
typedef struct pg_hogg_candidate {
	pg_hogg_record record;
	uint32_t view;
	uint32_t slot;
	pg_status name_status;
	pg_status header_status;
	pg_status payload_status;
} pg_hogg_candidate;

/* A path-based scan pins a regular file with a lease. It accepts damaged
 * HOGGs, including failed normal opens. Inspect available current and
 * pending batch redo views. Checksum domain is explicit. Candidate spans
 * borrow the scan lifetime. Serialize access to the scan.
 */
PG_API pg_status PG_CALL pg_hogg_scan_open(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		pg_hogg_scan **out, pg_error *error);

/* Inspect only the matching unselected retained view as PG_HOGG_REDO.
 * An ordinary prepared batch returns UNSUPPORTED.
 * Reading or verifying candidates holds the archive lease until scan_close.
 * A selected redo needs recovery. A different prepared ID returns CONFLICT.
 */
PG_API pg_status PG_CALL pg_hogg_scan_open_prepared(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		const pg_hogg_transaction_id *id, pg_hogg_scan **out,
		pg_error *error);

/* Visit live user slots in physical order, current view first. END means
 * exhaustion. Candidate statuses here describe metadata and range validity.
 * NOT_FOUND for a name or header denotes an absent value.
 */
PG_API pg_status PG_CALL pg_hogg_scan_next(pg_hogg_scan *scan,
		pg_hogg_candidate *out, pg_error *error);

/* Fetch one candidate without advancing iteration. */
PG_API pg_status PG_CALL pg_hogg_scan_record(pg_hogg_scan *scan,
		uint32_t view, uint32_t slot, pg_hogg_candidate *out,
		pg_error *error);

/* Check encoding, lengths and digest for this payload. NO_CHECKSUM means
 * the encoding and lengths passed and the archive digest was absent.
 */
PG_API pg_status PG_CALL pg_hogg_scan_verify(pg_hogg_scan *scan,
		uint32_t view, uint32_t slot, pg_error *error);

/* Read the bounded stored range starting at a payload-relative offset.
 * This supplies bytes for independent verification. Positive reads at
 * end return END. bytes is required and initialized to zero.
 */
PG_API pg_status PG_CALL pg_hogg_scan_read_stored(pg_hogg_scan *scan,
		uint32_t view, uint32_t slot, uint64_t offset, void *buffer,
		size_t capacity, size_t *bytes, pg_error *error);

/* Release a scan and its lease. NULL *scan succeeds. */
PG_API pg_status PG_CALL pg_hogg_scan_close(pg_hogg_scan **scan,
		pg_error *error);

typedef struct pg_hogg_report {
	pg_status current_status;
	pg_status redo_status; /* NOT_FOUND when no pending batch exists. */
	uint64_t verified;
	uint64_t damaged;
	uint64_t unverified;
	uint64_t unnamed;
	uint64_t missing_headers;
	uint64_t saved;
	uint64_t omitted;
} pg_hogg_report;

/* A report visitor receives fully checked payload status. Spans borrow
 * through return. Return PG_OK to continue or an error to stop.
 */
typedef pg_status(PG_CALL *pg_hogg_visit_fn)(
		void *state, const pg_hogg_candidate *entry);

/* Verify the available views and report all findings. A successful scan
 * returns PG_OK even when findings indicate damage. report is required,
 * visit is optional. A visitor may stop the scan with an error status.
 */
PG_API pg_status PG_CALL pg_hogg_check(pg_context *context,
		const char *archive, uint32_t checksum_domain,
		pg_hogg_visit_fn visit, void *state, pg_hogg_report *report,
		pg_error *error);

/* Build a separate exclusive HOGG from verified, named visible entries.
 * Prefer valid pending redo metadata. Preserve available cached headers.
 * Report omissions and publish a useful subset with PG_PARTIAL. A clean
 * empty view can publish an empty HOGG. Source is retained for inspection.
 * report is required and visit is optional.
 */
PG_API pg_status PG_CALL pg_hogg_salvage(pg_context *context,
		const char *archive, const char *destination,
		uint32_t checksum_domain, pg_hogg_visit_fn visit, void *state,
		pg_hogg_report *report, pg_error *error);

/* Reverify this captured HOGG file under its writable source lease. Free
 * its file slot after a checksum or codec failure, retaining EA and payload
 * bytes for other references. Healthy -> CONFLICT, no digest -> NO_CHECKSUM.
 * Reuse the normal durable delete and publication status contract.
 */
PG_API pg_status PG_CALL pg_hogg_mark_corrupt_free(pg_file *file,
		pg_error *error);

#ifdef __cplusplus
}
#endif
#endif
