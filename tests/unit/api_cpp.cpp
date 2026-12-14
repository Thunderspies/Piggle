#define PIGGLE_TEST_NO_TRACKING
#include "../support.hpp"
#include <piggle/piggle.hpp>

namespace {

#define CHECK_IMPORT(name)                                             \
	static_assert(&piggle::name == &::name,                        \
		#name " must import the C API")

CHECK_IMPORT(pg_archive_builder_create);
CHECK_IMPORT(pg_archive_builder_create_options);
CHECK_IMPORT(pg_archive_builder_create_config);
CHECK_IMPORT(pg_archive_builder_create_session);
CHECK_IMPORT(pg_archive_builder_resume);
CHECK_IMPORT(pg_archive_builder_checkpoint);
CHECK_IMPORT(pg_archive_builder_suspend);
CHECK_IMPORT(pg_archive_builder_visit_inventory);
CHECK_IMPORT(pg_archive_builder_discard);
CHECK_IMPORT(pg_source_set_staging_directory);
CHECK_IMPORT(pg_source_storage_inspect);
CHECK_IMPORT(pg_source_compact);
CHECK_IMPORT(pg_archive_builder_write_all);
CHECK_IMPORT(pg_archive_builder_import);
CHECK_IMPORT(pg_archive_builder_copy);
CHECK_IMPORT(pg_archive_builder_finish);
CHECK_IMPORT(pg_archive_builder_close);
CHECK_IMPORT(pg_tree_watch);
CHECK_IMPORT(pg_tree_unwatch);
CHECK_IMPORT(pg_tree_poll);
CHECK_IMPORT(pg_context_open);
CHECK_IMPORT(pg_context_close);
CHECK_IMPORT(pg_name_normalize);
CHECK_IMPORT(pg_buffer_free);
CHECK_IMPORT(pg_file_read_all);
CHECK_IMPORT(pg_file_read_all_alloc);
CHECK_IMPORT(pg_file_write_all);
CHECK_IMPORT(pg_tree_manage);
CHECK_IMPORT(pg_tree_unmanage);
CHECK_IMPORT(pg_file_update_metadata);
CHECK_IMPORT(pg_file_export);
CHECK_IMPORT(pg_file_inspect);
CHECK_IMPORT(pg_cursor_next);
CHECK_IMPORT(pg_file_verify);
CHECK_IMPORT(pg_file_delete);
CHECK_IMPORT(pg_file_close);
CHECK_IMPORT(pg_cursor_close);
CHECK_IMPORT(pg_writer_open_archive_builder_stored);
CHECK_IMPORT(pg_reader_open_source);
CHECK_IMPORT(pg_reader_open_tree);
CHECK_IMPORT(pg_reader_open);
CHECK_IMPORT(pg_reader_open_native);
CHECK_IMPORT(pg_reader_inspect);
CHECK_IMPORT(pg_reader_seek);
CHECK_IMPORT(pg_reader_tell);
CHECK_IMPORT(pg_source_discover);
CHECK_IMPORT(pg_tree_discover);
CHECK_IMPORT(pg_source_entries);
CHECK_IMPORT(pg_tree_entries);
CHECK_IMPORT(pg_entry_cursor_next);
CHECK_IMPORT(pg_entry_cursor_close);
CHECK_IMPORT(pg_reader_read);
CHECK_IMPORT(pg_reader_close);
CHECK_IMPORT(pg_writer_open_source);
CHECK_IMPORT(pg_writer_open_source_stored);
CHECK_IMPORT(pg_hogg_batch_begin);
CHECK_IMPORT(pg_hogg_batch_begin_named);
CHECK_IMPORT(pg_hogg_batch_open_named_session);
CHECK_IMPORT(pg_hogg_batch_open_view_session);
CHECK_IMPORT(pg_hogg_view_save);
CHECK_IMPORT(pg_hogg_scan_open_prepared);
CHECK_IMPORT(pg_hogg_view_prepare);
CHECK_IMPORT(pg_hogg_views_forget);
CHECK_IMPORT(pg_hogg_batch_open_writer);
CHECK_IMPORT(pg_hogg_batch_read_staged);
CHECK_IMPORT(pg_hogg_batch_commit);
CHECK_IMPORT(pg_hogg_batch_prepare);
CHECK_IMPORT(pg_hogg_transaction_inspect);
CHECK_IMPORT(pg_hogg_transaction_apply);
CHECK_IMPORT(pg_hogg_transaction_discard);
CHECK_IMPORT(pg_hogg_trim_tail);
static_assert(sizeof(piggle::pg_hogg_transaction_id) == 16,
	"transaction ID ABI");
CHECK_IMPORT(pg_hogg_batch_close);
CHECK_IMPORT(pg_hogg_batch_apply);
CHECK_IMPORT(pg_hogg_scan_open);
CHECK_IMPORT(pg_hogg_scan_next);
CHECK_IMPORT(pg_hogg_scan_record);
CHECK_IMPORT(pg_hogg_scan_verify);
CHECK_IMPORT(pg_hogg_scan_read_stored);
CHECK_IMPORT(pg_hogg_scan_close);
CHECK_IMPORT(pg_hogg_check);
CHECK_IMPORT(pg_hogg_salvage);
CHECK_IMPORT(pg_hogg_mark_corrupt_free);
CHECK_IMPORT(pg_writer_open_file);
CHECK_IMPORT(pg_writer_open_archive_builder);
CHECK_IMPORT(pg_writer_open_native);
CHECK_IMPORT(pg_unpack_target_open);
CHECK_IMPORT(pg_writer_open_unpack);
CHECK_IMPORT(pg_unpack_target_close);
CHECK_IMPORT(pg_writer_write);
CHECK_IMPORT(pg_writer_finish);
CHECK_IMPORT(pg_writer_close);
CHECK_IMPORT(pg_source_open);
CHECK_IMPORT(pg_source_inspect);
CHECK_IMPORT(pg_source_read_all);
CHECK_IMPORT(pg_source_read_all_alloc);
CHECK_IMPORT(pg_source_write_all);
CHECK_IMPORT(pg_source_import);
CHECK_IMPORT(pg_source_copy);
CHECK_IMPORT(pg_source_export);
CHECK_IMPORT(pg_source_pack);
CHECK_IMPORT(pg_source_unpack);
CHECK_IMPORT(pg_source_find);
CHECK_IMPORT(pg_source_files);
CHECK_IMPORT(pg_source_request_subtree);
CHECK_IMPORT(pg_source_rescan);
CHECK_IMPORT(pg_source_validate);
CHECK_IMPORT(pg_source_recover);
CHECK_IMPORT(pg_source_delete);
CHECK_IMPORT(pg_source_close);
CHECK_IMPORT(pg_tree_create);
CHECK_IMPORT(pg_tree_inspect);
CHECK_IMPORT(pg_tree_open);
CHECK_IMPORT(pg_tree_attach);
CHECK_IMPORT(pg_tree_detach);
CHECK_IMPORT(pg_tree_source);
CHECK_IMPORT(pg_tree_read_all);
CHECK_IMPORT(pg_tree_read_all_alloc);
CHECK_IMPORT(pg_tree_export);
CHECK_IMPORT(pg_tree_pack);
CHECK_IMPORT(pg_tree_unpack);
CHECK_IMPORT(pg_tree_find);
CHECK_IMPORT(pg_tree_files);
CHECK_IMPORT(pg_tree_request_subtree);
CHECK_IMPORT(pg_tree_rescan);
CHECK_IMPORT(pg_tree_close);
CHECK_IMPORT(pg_write_options_init);
CHECK_IMPORT(pg_header_cache_classify);
CHECK_IMPORT(pg_header_cache_probe);
CHECK_IMPORT(pg_header_cache_extract);
CHECK_IMPORT(pg_header_cache_decode);
CHECK_IMPORT(pg_header_cache_count);
CHECK_IMPORT(pg_header_cache_get);
CHECK_IMPORT(pg_header_cache_encode);
CHECK_IMPORT(pg_header_cache_close);

#undef CHECK_IMPORT

static int cpp_contract()
{
	piggle::context *context = 0;
	piggle::error error;
	if (piggle::pg_context_open(&context, &error) != piggle::PG_OK)
		return 1;
	piggle_test::retain(context, ::pg_context_close);
	piggle::context *owned = context;
	if (piggle::pg_context_close(&context, &error) != piggle::PG_OK)
		return 1;
	piggle_test::forget(owned);
	return 0;
}

using ApiCpp = piggle_test::ContractTest;

TEST_F(ApiCpp, api_cpp_linkage)
{
	ASSERT_EQ(0, cpp_contract());
}

} // namespace
