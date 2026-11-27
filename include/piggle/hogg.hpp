#ifndef PIGGLE_HOGG_HPP
#define PIGGLE_HOGG_HPP
#include <piggle/hogg.h>

namespace piggle
{
using ::PG_HOGG_ADD;
using ::PG_HOGG_REPLACE;
using ::PG_HOGG_REMOVE;
using ::PG_HOGG_CURRENT;
using ::PG_HOGG_REDO;
using ::pg_hogg_batch;
using ::pg_hogg_scan;
using ::pg_hogg_transaction_id;
using ::pg_hogg_record;
using ::pg_hogg_edit;
using ::pg_hogg_named_edit;
using ::pg_hogg_transfer;
using ::pg_hogg_candidate;
using ::pg_hogg_report;
using ::pg_hogg_visit_fn;
using ::pg_hogg_batch_begin;
using ::pg_hogg_batch_begin_named;
using ::pg_hogg_batch_open_writer;
using ::pg_hogg_batch_commit;
using ::pg_hogg_batch_prepare;
using ::pg_hogg_batch_close;
using ::PG_HOGG_TRANSACTION_ABSENT;
using ::PG_HOGG_TRANSACTION_PREPARED;
using ::PG_HOGG_TRANSACTION_SELECTED;
using ::pg_hogg_transaction_info;
using ::pg_hogg_transaction_inspect;
using ::pg_hogg_transaction_apply;
using ::pg_hogg_transaction_discard;
using ::pg_hogg_trim_tail;
using ::pg_hogg_batch_apply;
using ::pg_hogg_scan_open;
using ::pg_hogg_scan_next;
using ::pg_hogg_scan_record;
using ::pg_hogg_scan_verify;
using ::pg_hogg_scan_read_stored;
using ::pg_hogg_scan_close;
using ::pg_hogg_check;
using ::pg_hogg_salvage;
using ::pg_hogg_mark_corrupt_free;
} /* namespace piggle */
#endif
