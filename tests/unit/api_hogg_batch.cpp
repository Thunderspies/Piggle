#include "../api_test.hpp"
#include <chrono>
#include <fstream>
#ifdef __linux__
#include <sys/wait.h>
#include <unistd.h>
extern "C" void pg_test_journal_fault(int mode);
#endif

using ApiHoggBatch = piggle_test::ContractTest;

static void seed_batch_archive(pg_context *context, const char *path)
{
	pg_archive_builder *builder = NULL;

	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, path, PG_HOGG10,
		0, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "keep", "old",
		3, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "remove", "rm",
		2, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
}

TEST_F(ApiHoggBatch, StagedBytesHaveOnePublicationPoint)
{
	static const uint8_t encoded[] = {0x78, 0x01, 0x01, 0x03, 0x00,
		0xfc, 0xff, 'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};
	const std::string header(4096, 'H');
	pg_context *context = NULL;
	pg_source *source = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_hogg_record compressed = {};
	pg_hogg_record opaque = {};
	size_t count = 0;

	compressed.file[8] = sizeof(encoded);
	memcpy(compressed.file + 16, "\x90\x01\x50\x98", 4);
	compressed.file[24] = 0xfe;
	compressed.file[25] = 0xff;
	compressed.ea[8] = 3;
	compressed.ea[12] = 8;
	compressed.has_ea = 1;
	compressed.name = "Keep";
	compressed.cached_header = header.data();
	compressed.cached_header_size = header.size();
	opaque.file[8] = 3;
	memcpy(opaque.file + 16, "\x90\x01\x50\x98", 4);
	memcpy(opaque.file + 24, "opaqueXX", 8);
	pg_hogg_edit edits[] = {{PG_HOGG_REPLACE, 0, &compressed},
		{PG_HOGG_REMOVE, 1, NULL}, {PG_HOGG_ADD, 0, &opaque}};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits), &batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, encoded, sizeof(encoded),
		&count, NULL));
	EXPECT_EQ(sizeof(encoded), count);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	EXPECT_EQ(PG_BUSY, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", NULL,
		&source, NULL));
	char bytes[3];

	ASSERT_EQ(PG_OK, pg_source_read_all(source, "keep", bytes,
		sizeof(bytes), &count, NULL));
	EXPECT_EQ(0, memcmp(bytes, "old", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));

	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits), &batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, encoded, sizeof(encoded),
		&count, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &count, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_END, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", NULL,
		&source, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	pg_file *file = NULL;
	pg_file_info info = {};

	EXPECT_EQ(PG_NOT_FOUND, pg_source_find(source, "remove", &file, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "keep", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	EXPECT_STREQ("Keep", info.original_name);
	ASSERT_EQ(header.size(), info.cached_header_size);
	EXPECT_EQ(0, memcmp(header.data(), info.cached_header, header.size()));
	pg_reader *reader = NULL;
	uint8_t stored[sizeof(encoded)];

	ASSERT_EQ(PG_OK, pg_reader_open(file, PG_READ_STORED, &reader, NULL));
	ASSERT_EQ(PG_OK, pg_reader_read(reader, stored, sizeof(stored),
		&count, NULL));
	ASSERT_EQ(sizeof(encoded), count);
	EXPECT_EQ(0, memcmp(stored, encoded, count));
	ASSERT_EQ(PG_OK, pg_reader_close(&reader, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));

	pg_hogg_scan *scan = NULL;
	pg_hogg_candidate candidate = {};

	ASSERT_EQ(PG_OK, pg_hogg_scan_open(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, &scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_record(scan, PG_HOGG_CURRENT, 1,
		&candidate, NULL));
	EXPECT_EQ(0, candidate.record.has_ea);
	EXPECT_EQ(0, memcmp(candidate.record.file + 24, "opaqueXX", 8));
	ASSERT_EQ(PG_OK, pg_hogg_scan_close(&scan, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, DonorCopyGrowsTablesAndKeepsOldPayloads)
{
	static const uint8_t encoded[] = {0x78, 0x01, 0x01, 0x03, 0x00,
		0xfc, 0xff, 'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};
	static const char header[] = {'A', '\0', 'B'};
	pg_context *context = NULL;
	pg_archive_builder *builder = NULL;
	pg_source *source = NULL;
	pg_archive_options build = {PG_HOGG10, 0, PG_CHECKSUM_STORED};
	pg_source_options open = {PG_HOGG10, PG_READ, PG_CHECKSUM_STORED};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_create_options(context, "full",
		&build, &builder, NULL));
	for (unsigned i = 0; i < 15; i++) {
		char name[16];

		snprintf(name, sizeof(name), "old-%u", i);
		ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, name,
			&name[4], strlen(&name[4]), NULL, NULL));
	}
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));

	pg_stored_write_options options = {};
	pg_writer *writer = NULL;
	size_t bytes;

	options.logical_size = 3;
	options.stored_size = sizeof(encoded);
	options.encoding = PG_ZLIB;
	options.checksum_domain = PG_CHECKSUM_STORED;
	options.digest_kind = PG_DIGEST_MD5_32;
	memcpy(options.digest, "\x95\x17\xde\x0c", 4);
	options.cached_header = header;
	options.cached_header_size = sizeof(header);
	ASSERT_EQ(PG_OK, pg_archive_builder_create_options(context, "donor",
		&build, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_writer_open_archive_builder_stored(builder,
		"donated", &options, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, encoded, sizeof(encoded),
		&bytes, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));

	pg_hogg_transfer change = {PG_HOGG_ADD, 0, 0};

	ASSERT_EQ(PG_OK, pg_hogg_batch_apply(context, "full", "donor",
		PG_CHECKSUM_STORED, &change, 1, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "full", &open, &source, NULL));
	ASSERT_EQ(PG_OK, pg_source_validate(source, NULL));
	for (unsigned i = 0; i < 15; i++) {
		char name[16], content[2];

		snprintf(name, sizeof(name), "old-%u", i);
		ASSERT_EQ(PG_OK, pg_source_read_all(source, name, content,
			sizeof(content), &bytes, NULL));
		EXPECT_EQ(std::to_string(i), std::string(content, bytes));
	}
	pg_file *file = NULL;
	pg_file_info info = {};

	ASSERT_EQ(PG_OK, pg_source_find(source, "donated", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	EXPECT_EQ(16u, info.archive_record);
	EXPECT_EQ(PG_ZLIB, info.encoding);
	EXPECT_EQ(0, memcmp(info.digest, options.digest, 4));
	ASSERT_EQ(sizeof(header), info.cached_header_size);
	EXPECT_EQ(0, memcmp(info.cached_header, header, sizeof(header)));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, UntaggedGrowthPreservesOrdinaryWrites)
{
	pg_context *context = NULL;
	pg_archive_builder *builder = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_source *source = NULL;
	pg_hogg_record opaque = {};
	pg_hogg_edit edit = {PG_HOGG_ADD, 0, &opaque};
	pg_source_options write = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};
	size_t count = 0;

	opaque.file[8] = 3;
	memcpy(opaque.file + 16, "\x90\x01\x50\x98", 4);
	memcpy(opaque.file + 24, "opaqueXX", 8);
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "full.hogg",
		PG_HOGG10, 0, &builder, NULL));
	for (unsigned i = 0; i < 15; i++) {
		char name[16];

		snprintf(name, sizeof(name), "old-%u", i);
		ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, name,
			"x", 1, NULL, NULL));
	}
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, "full.hogg",
		PG_CHECKSUM_LOGICAL, &edit, 1, &batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &count, NULL));
	ASSERT_EQ(3u, count);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));

	ASSERT_EQ(PG_OK, pg_source_open(context, "full.hogg", &write, &source,
		NULL));
	ASSERT_EQ(PG_OK, pg_source_write_all(source, "ordinary", "new", 3,
		NULL, NULL));
	char content[3];

	ASSERT_EQ(PG_OK, pg_source_read_all(source, "ordinary", content,
		sizeof(content), &count, NULL));
	EXPECT_EQ("new", std::string(content, count));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, MarkFreeReverifiesAndPreservesSharedEa)
{
	pg_context *context = NULL;
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_source_options options = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "shared.hogg"));
	std::ifstream input("shared.hogg", std::ios::binary);
	std::string archive((std::istreambuf_iterator<char>(input)),
		std::istreambuf_iterator<char>());
	input.close();
	const size_t first = 4144;
	const size_t second = first + 32;

	ASSERT_GT(archive.size(), second + 32);
	size_t data_offset = (unsigned char)archive[second] +
		256u * (unsigned char)archive[second + 1];

	ASSERT_LT(data_offset, archive.size());
	archive.replace(second + 28, 4, archive.substr(first + 28, 4));
	archive[data_offset] ^= 1;
	ASSERT_EQ(0, put_bytes("shared.hogg", archive.data(), archive.size()));
	ASSERT_EQ(PG_OK, pg_source_open(context, "shared.hogg", &options,
		&source, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "keep", &file, NULL));
	EXPECT_EQ(PG_CHECKSUM, pg_file_verify(file, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_mark_corrupt_free(file, NULL));
	EXPECT_EQ(PG_STALE, pg_hogg_mark_corrupt_free(file, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "keep", &file, NULL));
	EXPECT_EQ(PG_OK, pg_file_verify(file, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_mark_corrupt_free(file, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "shared.hogg", NULL,
		&source, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

namespace
{
constexpr pg_hogg_transaction_id prepared_id = {{0x38, 0x13}};
constexpr pg_hogg_transaction_id other_id = {{0x38, 0x14}};

struct stored_fixture {
	uint8_t stored[14];
	uint8_t digest[4];
	char header[3];
};

constexpr stored_fixture entry_a = {
	{0x78, 0x01, 0x01, 0x03, 0x00, 0xfc, 0xff,
		'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27},
	{0x90, 0x01, 0x50, 0x98}, {'A', '\0', 'a'}
};
constexpr stored_fixture entry_b = {
	{0x78, 0x01, 0x01, 0x03, 0x00, 0xfc, 0xff,
		'x', 'y', 'z', 0x02, 0xd7, 0x01, 0x6c},
	{0xd1, 0x6f, 0xb3, 0x6f}, {'B', '\0', 'b'}
};

static void seed_stored(pg_context *context, const char *path,
	const stored_fixture &entry)
{
	pg_archive_builder *builder = NULL;
	pg_writer *writer = NULL;
	pg_stored_write_options options = {};
	size_t bytes = 0;

	options.logical_size = 3;
	options.stored_size = sizeof(entry.stored);
	options.encoding = PG_ZLIB;
	options.digest_kind = PG_DIGEST_MD5_32;
	memcpy(options.digest, entry.digest, sizeof(entry.digest));
	options.cached_header = entry.header;
	options.cached_header_size = sizeof(entry.header);
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, path, PG_HOGG10,
		0, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_writer_open_archive_builder_stored(builder,
		"item", &options, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, entry.stored,
		sizeof(entry.stored), &bytes, NULL));
	ASSERT_EQ(sizeof(entry.stored), bytes);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
}

static void check_prepared_contents(pg_context *context, const char *path,
	const stored_fixture &entry)
{
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_reader *reader = NULL;
	pg_file_info info = {};
	uint8_t actual[sizeof(entry.stored)];
	size_t bytes = 0;

	ASSERT_EQ(PG_OK, pg_source_open(context, path, NULL, &source, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "item", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	ASSERT_EQ(sizeof(entry.header), info.cached_header_size);
	EXPECT_EQ(0, memcmp(info.cached_header, entry.header,
		sizeof(entry.header)));
	ASSERT_EQ(PG_OK, pg_reader_open(file, PG_READ_STORED, &reader, NULL));
	ASSERT_EQ(PG_OK, pg_reader_read(reader, actual, sizeof(actual),
		&bytes, NULL));
	ASSERT_EQ(sizeof(actual), bytes);
	EXPECT_EQ(0, memcmp(actual, entry.stored, sizeof(actual)));
	EXPECT_EQ(PG_OK, pg_reader_close(&reader, NULL));
	EXPECT_EQ(PG_OK, pg_file_close(&file, NULL));
	EXPECT_EQ(PG_OK, pg_source_close(&source, NULL));
}

static void fill_batch(pg_context *context, const char *destination,
	const char *donor, pg_hogg_batch **batch)
{
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_file_info info = {};
	pg_reader *reader = NULL;
	pg_writer *writer = NULL;
	pg_hogg_record record = {};

	ASSERT_EQ(PG_OK, pg_source_open(context, donor, NULL, &source, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "item", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	ASSERT_LT(info.stored_size, 256u);
	record.file[8] = (uint8_t)info.stored_size;
	memcpy(record.file + 16, info.digest, 4);
	record.file[24] = 0xfe;
	record.file[25] = 0xff;
	record.ea[8] = 3;
	record.has_ea = 1;
	record.name = "item";
	record.cached_header = info.cached_header;
	record.cached_header_size = info.cached_header_size;
	const pg_hogg_edit edit = {PG_HOGG_REPLACE, 0, &record};

	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, destination,
		PG_CHECKSUM_LOGICAL, &edit, 1, batch, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_prepare(*batch, &prepared_id,
		NULL));
	ASSERT_EQ(PG_OK, pg_reader_open(file, PG_READ_STORED, &reader, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(*batch, &writer, NULL));
	for (uint64_t total = 0; total < info.stored_size;) {
		uint8_t chunk[2];
		size_t read, written;

		ASSERT_EQ(PG_OK, pg_reader_read(reader, chunk, sizeof(chunk),
			&read, NULL));
		ASSERT_GT(read, 0u);
		ASSERT_EQ(PG_OK, pg_writer_write(writer, chunk, read, &written,
			NULL));
		ASSERT_EQ(read, written);
		total += read;
	}
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	EXPECT_EQ(PG_BUSY, pg_hogg_batch_prepare(*batch, &prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_reader_close(&reader, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
}

static void prepare_swap_entry(pg_context *context, const char *destination,
	const char *donor)
{
	pg_hogg_batch *batch = NULL;

	ASSERT_NO_FATAL_FAILURE(
		fill_batch(context, destination, donor, &batch));
	const pg_hogg_transaction_id invalid_id = {};

	EXPECT_EQ(PG_INVALID, pg_hogg_batch_prepare(batch, NULL, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_prepare(batch, &invalid_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &prepared_id, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_prepare(batch, &prepared_id, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
}
}

TEST_F(ApiHoggBatch, ReopensPreparedArchivesAndCompletesSwap)
{
	pg_context *context = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "b.hogg", "a.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "b.hogg",
		entry_b));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_b));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "b.hogg",
		entry_b));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "b.hogg",
		&prepared_id, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "b.hogg",
		entry_a));
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-prepared"));
	EXPECT_EQ(0, expect_absent("b.hogg.piggle-prepared"));
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-redo"));
	EXPECT_EQ(0, expect_absent("b.hogg.piggle-redo"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, ReplaysSelectedPreparedRecordAfterReopen)
{
	pg_context *context = NULL;
	pg_source *source = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
	std::filesystem::rename("a.hogg.piggle-prepared", "a.hogg.piggle-redo");

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context, "a.hogg",
		NULL, &source, NULL));
	EXPECT_EQ(nullptr, source);
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_hogg_transaction_discard(context,
		"a.hogg", &prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_source_recover(context, "a.hogg", NULL));
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-redo"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_b));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PrepareSuffixDoesNotReserveLooseFiles)
{
	std::ofstream("loose", std::ios::binary) << "old";
	std::ofstream("loose.piggle-prepared", std::ios::binary) << "sibling";
	pg_context *context = NULL;
	pg_writer *writer = NULL;
	pg_write_options options;
	size_t written = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	pg_write_options_init(&options, 3);
	ASSERT_EQ(PG_OK, pg_writer_open_native(context, "loose", &options,
		PG_OVERWRITE, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "new", 3, &written, NULL));
	EXPECT_EQ(3u, written);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(7u, std::filesystem::file_size("loose.piggle-prepared"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PreparedArchiveReservesWritesAndDiscardsOnlyMatchingId)
{
	pg_context *context = NULL;
	pg_source *source = NULL;
	pg_source_options write = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};
	uint64_t removed;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	const auto original_size = std::filesystem::file_size("a.hogg");

	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	EXPECT_GT(std::filesystem::file_size("a.hogg"), original_size);
	EXPECT_EQ(PG_BUSY, pg_source_open(context, "a.hogg", &write, &source,
		NULL));
	EXPECT_EQ(nullptr, source);
	EXPECT_EQ(PG_BUSY,
		pg_hogg_trim_tail(context, "a.hogg", &removed, NULL));
	EXPECT_EQ(0u, removed);
	EXPECT_EQ(PG_BUSY, pg_source_recover(context, "a.hogg", NULL));
	pg_archive_builder *builder = NULL;

	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "a.hogg", PG_HOGG10,
		PG_OVERWRITE, &builder, NULL));
	EXPECT_EQ(PG_BUSY, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_apply(context, "a.hogg",
		&other_id, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_discard(context, "a.hogg",
		&other_id, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_discard(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(std::filesystem::file_size("a.hogg"), original_size);
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-prepared"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_source_open(context, "a.hogg", &write, &source,
		NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PreparedEditRejectsReplacementArchiveIdentity)
{
	pg_context *context = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	ASSERT_EQ(0, rename("a.hogg", "original.hogg"));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	const auto size = std::filesystem::file_size("a.hogg");

	EXPECT_EQ(PG_STALE, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(PG_STALE, pg_hogg_transaction_discard(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(size, std::filesystem::file_size("a.hogg"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, ClosingUnpreparedBatchReclaimsItsAppend)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	const auto original_size = std::filesystem::file_size("a.hogg");

	ASSERT_NO_FATAL_FAILURE(
		fill_batch(context, "a.hogg", "b.hogg", &batch));
	EXPECT_GT(std::filesystem::file_size("a.hogg"), original_size);
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	EXPECT_EQ(original_size, std::filesystem::file_size("a.hogg"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PreparedEditRejectsChangedMetadataAtSameIdentity)
{
	pg_context *context = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	const auto prepared_time = std::filesystem::last_write_time("a.hogg");
	const auto prepared_size = std::filesystem::file_size("a.hogg");
	std::fstream archive("a.hogg",
		std::ios::binary | std::ios::in | std::ios::out);

	ASSERT_TRUE(archive.is_open());
	archive.seekp(4144 + 12);
	archive.put(42);
	archive.close();
	ASSERT_TRUE(archive.good());
	std::filesystem::last_write_time("a.hogg", prepared_time);
	EXPECT_EQ(PG_STALE, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(PG_STALE, pg_hogg_transaction_discard(context, "a.hogg",
		&prepared_id, NULL));
	EXPECT_EQ(prepared_size, std::filesystem::file_size("a.hogg"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

#ifdef __linux__
namespace
{
enum prepared_step {
	PREPARE,
	APPLY,
	DISCARD
};

static void interrupt_prepared_step(pg_context *context, prepared_step step,
	int fault)
{
	pid_t child = fork();

	ASSERT_GE(child, 0);
	if (!child) {
		pg_hogg_batch *batch = NULL;

		if (step == PREPARE)
			fill_batch(context, "a.hogg", "b.hogg", &batch);
		if (::testing::Test::HasFatalFailure())
			_exit(2);
		pg_test_journal_fault(fault);
		if (step == PREPARE)
			pg_hogg_batch_prepare(batch, &prepared_id, NULL);
		else if (step == APPLY)
			pg_hogg_transaction_apply(context, "a.hogg",
				&prepared_id, NULL);
		else
			pg_hogg_transaction_discard(context, "a.hogg",
				&prepared_id, NULL);
		_exit(3);
	}
	int status;

	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
}
}

TEST_F(ApiHoggBatch, InterruptedPrepareBeforePublicationLeavesTrimmableTail)
{
	pg_context *context = NULL;
	uint64_t removed;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	const auto original_size = std::filesystem::file_size("a.hogg");

	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, PREPARE, 25));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	const auto appended_size = std::filesystem::file_size("a.hogg");

	ASSERT_GT(appended_size, original_size);
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "a.hogg", &removed, NULL));
	EXPECT_EQ(appended_size - original_size, removed);
	EXPECT_EQ(original_size, std::filesystem::file_size("a.hogg"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, InterruptedPrepareAndSelectionResumeById)
{
	pg_context *context = NULL;
	pg_source *source = NULL;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, PREPARE, 26));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));

	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, APPLY, 19));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, APPLY, 20));
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context, "a.hogg", NULL,
		&source, NULL));
	ASSERT_EQ(nullptr, source);
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_hogg_transaction_discard(context,
		"a.hogg", &prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_b));
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-prepared"));
	EXPECT_EQ(0, expect_absent("a.hogg.piggle-redo"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, InterruptedDiscardLeavesTrimmableTail)
{
	pg_context *context = NULL;
	uint64_t removed;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	const auto original_size = std::filesystem::file_size("a.hogg");

	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, DISCARD, 27));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	const auto appended_size = std::filesystem::file_size("a.hogg");

	ASSERT_GT(appended_size, original_size);
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "a.hogg", &removed, NULL));
	EXPECT_EQ(appended_size - original_size, removed);
	EXPECT_EQ(original_size, std::filesystem::file_size("a.hogg"));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PrepareRequiresDataFlushBeforePublication)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_error error = {};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		fill_batch(context, "a.hogg", "b.hogg", &batch));

	pg_test_journal_fault(28);
	pg_status status = pg_hogg_batch_prepare(batch, &prepared_id, &error);
	pg_test_journal_fault(0);
	EXPECT_EQ(PG_IO, status);
	EXPECT_EQ(EIO, error.native_code);
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_a));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, PartialPreparedPublicationRecoversThroughSourceApi)
{
	pg_context *context = NULL;
	pg_error error = {};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "a.hogg", entry_a));
	ASSERT_NO_FATAL_FAILURE(seed_stored(context, "b.hogg", entry_b));
	ASSERT_NO_FATAL_FAILURE(
		prepare_swap_entry(context, "a.hogg", "b.hogg"));

	pg_test_journal_fault(24);
	pg_status status = pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, &error);
	pg_test_journal_fault(0);
	EXPECT_EQ(PG_RECOVERY_REQUIRED, status);
	EXPECT_EQ(PG_IO, error.cause);
	ASSERT_EQ(PG_OK, pg_source_recover(context, "a.hogg", NULL));
	ASSERT_NO_FATAL_FAILURE(check_prepared_contents(context, "a.hogg",
		entry_b));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_apply(context, "a.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}
#endif

static pg_hogg_record session_record(const char *name, bool deferred = false)
{
	pg_hogg_record entry = {};

	entry.file[8] = 3;
	memcpy(entry.file + 16, "\x90\x01\x50\x98", 4);
	entry.file[24] = 0xfe;
	entry.file[25] = 0xff;
	if (deferred)
		entry.cached_header_size = 4;
	else
		memset(entry.ea + 4, 0xff, 4);
	entry.has_ea = 1;
	entry.name = name;
	return entry;
}

TEST_F(ApiHoggBatch, ReadsAcceptedOrdinaryPayloadsInWriterOrder)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_hogg_record a = session_record("keep");
	pg_hogg_record b = session_record("added");
	pg_hogg_edit edits[] = {{PG_HOGG_REMOVE, 1, NULL},
		{PG_HOGG_REPLACE, 0, &a}, {PG_HOGG_ADD, 0, &b}};
	size_t size = 99;
	char bytes[3];

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits), &batch, NULL));
	EXPECT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 0, 0, NULL, 0,
		&size, NULL));
	EXPECT_EQ(0u, size);
	EXPECT_EQ(PG_END, pg_hogg_batch_read_staged(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	EXPECT_EQ(0u, size);
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_batch_read_staged(batch, 1, 0,
		bytes, sizeof(bytes), &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "ab", 2, &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 0, 1, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(1u, size);
	EXPECT_EQ('b', bytes[0]);
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_read_staged(batch, 0, 3, bytes,
		sizeof(bytes), &size, NULL));
	EXPECT_EQ(0u, size);
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_END, pg_hogg_batch_read_staged(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(sizeof(bytes), size);
	EXPECT_EQ(0, memcmp(bytes, "abc", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "a", 1, &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(sizeof(bytes), size);
	EXPECT_EQ(0, memcmp(bytes, "abc", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 1, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(1u, size);
	EXPECT_EQ('a', bytes[0]);
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "bc", 2, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_batch_read_staged(batch, 2, 0,
		bytes, sizeof(bytes), &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 1, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(sizeof(bytes), size);
	EXPECT_EQ(0, memcmp(bytes, "abc", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_read_staged(batch, 0, 0,
		bytes, sizeof(bytes), &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, OrdinaryDeferredHeadersRequiredForFinishedEntries)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_hogg_record a = session_record("keep", true);
	pg_hogg_record b = session_record("added", true);
	pg_hogg_edit edits[] = {{PG_HOGG_REPLACE, 0, &a},
		{PG_HOGG_ADD, 0, &b}};
	size_t size = 0;

	b.cached_header = "TAIL";
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_begin(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits), &batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_set_cached_header(batch, "OLD!", 4,
		NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	EXPECT_EQ(PG_INVALID, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_set_cached_header(batch, "bad",
		3, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_set_cached_header(batch, "HEAD", 4,
		NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", NULL, &source,
		NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	const char *names[] = {"keep", "added"};
	const char *headers[] = {"HEAD", "TAIL"};

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		pg_file_info info = {};

		ASSERT_EQ(PG_OK, pg_source_find(source, names[i], &file, NULL));
		ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
		ASSERT_EQ(4u, info.cached_header_size);
		EXPECT_EQ(0, memcmp(headers[i], info.cached_header, 4));
		ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	}
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, CheckpointsPartialStoredWritesAndDeferredHeaders)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	pg_hogg_record a = session_record("keep", true);
	pg_hogg_record b = session_record("added", true);
	pg_hogg_edit edits[] = {{PG_HOGG_REPLACE, 0, &a},
		{PG_HOGG_ADD, 0, &b}};
	pg_writer *writer = NULL;
	pg_source *source = NULL;
	pg_file *file = NULL;
	size_t size = 0;
	char bytes[3];

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, 2, &prepared_id, &batch, &progress,
		NULL));
	EXPECT_EQ(0u, progress.completed);
	EXPECT_EQ(0u, progress.partial_bytes);
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_set_cached_header(batch, "HEAD", 4,
		NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	EXPECT_EQ(PG_INVALID, pg_hogg_batch_set_cached_header(batch, "NOPE",
		4, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "a", 1, &size, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_checkpoint(batch, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "X", 1, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	EXPECT_EQ(PG_BUSY, pg_source_recover(context, "batch.hogg", NULL));
	pg_hogg_transaction_info transaction = {};

	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "batch.hogg",
		&prepared_id, &transaction, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, transaction.state);
	EXPECT_EQ(1u, transaction.progress.completed);
	EXPECT_EQ(1u, transaction.progress.partial_bytes);
	EXPECT_EQ(0, transaction.unchanged_since_checkpoint);

	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", NULL,
		&source, NULL));
	ASSERT_EQ(PG_OK, pg_source_read_all(source, "keep", bytes,
		sizeof(bytes), &size, NULL));
	EXPECT_EQ(0, memcmp(bytes, "old", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, edits, 2, &prepared_id, &batch, &progress,
		NULL));
	EXPECT_EQ(1u, progress.completed);
	EXPECT_EQ(1u, progress.partial_bytes);
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(sizeof(bytes), size);
	EXPECT_EQ(0, memcmp(bytes, "abc", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, 1, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(1u, size);
	EXPECT_EQ('a', bytes[0]);
	EXPECT_EQ(PG_END, pg_hogg_batch_read_staged(batch, 1, 1, bytes,
		sizeof(bytes), &size, NULL));
	EXPECT_EQ(0u, size);
	ASSERT_EQ(PG_OK, pg_hogg_batch_read_original(batch, 0, 0, bytes,
		sizeof(bytes), &size, NULL));
	ASSERT_EQ(sizeof(bytes), size);
	EXPECT_EQ(0, memcmp(bytes, "old", sizeof(bytes)));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "bc", 2, &size, NULL));
	EXPECT_EQ(PG_INVALID, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_set_cached_header(batch, "TAIL", 4,
		NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_batch_prepare(batch, &other_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	EXPECT_EQ(0, expect_absent("batch.hogg.piggle-batch"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "batch.hogg",
		&prepared_id, &transaction, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_PREPARED, transaction.state);
	EXPECT_EQ(0u, transaction.progress.completed);
	EXPECT_EQ(0u, transaction.progress.partial_bytes);
	EXPECT_EQ(0, transaction.unchanged_since_checkpoint);
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "batch.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", NULL, &source,
		NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	const char *names[] = {"keep", "added"};
	const char *headers[] = {"HEAD", "TAIL"};

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		pg_file_info info = {};

		ASSERT_EQ(PG_OK, pg_source_find(source, names[i], &file, NULL));
		ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
		ASSERT_EQ(4u, info.cached_header_size);
		EXPECT_EQ(0, memcmp(headers[i], info.cached_header, 4));
		ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	}
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, SessionDiscardsAndRejectsChangedPlanAndId)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	pg_hogg_record a = session_record("keep");
	pg_hogg_edit edit = {PG_HOGG_REPLACE, 0, &a};
	pg_hogg_transaction_id wrong_id = {{9}};
	pg_source *source = NULL;
	pg_writer *writer = NULL;
	size_t size = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	const auto before = std::filesystem::file_size("batch.hogg");

	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id, &batch, &progress,
		NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "x", 1, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_restart_entry(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	pg_hogg_transaction_info transaction = {};

	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "batch.hogg",
		&prepared_id, &transaction, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, transaction.state);
	EXPECT_EQ(0u, transaction.progress.completed);
	EXPECT_EQ(0u, transaction.progress.partial_bytes);
#ifdef __linux__
	EXPECT_EQ(1, transaction.unchanged_since_checkpoint);
	const auto timestamp = std::filesystem::last_write_time("batch.hogg");
	struct stat checkpoint;

	ASSERT_EQ(0, stat("batch.hogg", &checkpoint));
	std::filesystem::last_write_time("batch.hogg",
		timestamp - std::chrono::seconds(2));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "batch.hogg",
		&prepared_id, &transaction, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, transaction.state);
	EXPECT_EQ(0, transaction.unchanged_since_checkpoint);
	std::filesystem::last_write_time("batch.hogg", timestamp);
	struct stat restored;

	ASSERT_EQ(0, stat("batch.hogg", &restored));
	ASSERT_EQ(checkpoint.st_mtim.tv_sec, restored.st_mtim.tv_sec);
	ASSERT_EQ(checkpoint.st_mtim.tv_nsec, restored.st_mtim.tv_nsec);
	/* A filesystem can timestamp both writes in the same clock tick. */
	const int same_change_time =
		checkpoint.st_ctim.tv_sec == restored.st_ctim.tv_sec &&
		checkpoint.st_ctim.tv_nsec == restored.st_ctim.tv_nsec;

	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "batch.hogg",
		&prepared_id, &transaction, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, transaction.state);
	EXPECT_EQ(same_change_time, transaction.unchanged_since_checkpoint);
#endif
	pg_source_options options = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};

	EXPECT_EQ(PG_BUSY, pg_source_open(context, "batch.hogg", &options,
		&source, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_batch_open_session(context,
		"batch.hogg", PG_CHECKSUM_LOGICAL, &edit, 1, &wrong_id, &batch,
		&progress, NULL));
	a.name = "different";
	EXPECT_EQ(PG_CONFLICT, pg_hogg_batch_open_session(context,
		"batch.hogg", PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id,
		&batch, &progress, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_discard(context,
		"batch.hogg", &wrong_id, NULL));
	EXPECT_EQ(PG_OK, pg_hogg_transaction_discard(context,
		"batch.hogg", &prepared_id, NULL));
	EXPECT_EQ(before, std::filesystem::file_size("batch.hogg"));
	EXPECT_EQ(0, expect_absent("batch.hogg.piggle-batch"));
	ASSERT_EQ(PG_OK, pg_source_open(context, "batch.hogg", &options,
		&source, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

#ifdef __linux__
TEST_F(ApiHoggBatch, RecoversDurablePartialPrefixAfterProcessExit)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	pg_hogg_record a = session_record("keep");
	pg_hogg_edit edit = {PG_HOGG_REPLACE, 0, &a};
	pg_writer *writer = NULL;
	size_t size = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	pid_t child = fork();

	ASSERT_GE(child, 0);
	if (!child) {
		if (pg_hogg_batch_open_session(context, "batch.hogg",
				PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id,
				&batch, &progress, NULL) != PG_OK ||
			pg_hogg_batch_open_writer(batch, &writer, NULL) !=
				PG_OK ||
			pg_writer_write(writer, "ab", 2, &size, NULL) !=
				PG_OK ||
			pg_hogg_batch_checkpoint(batch, NULL) != PG_OK ||
			pg_writer_write(writer, "X", 1, &size, NULL) != PG_OK)
			_exit(7);
		_exit(0);
	}
	int status;

	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id, &batch, &progress,
		NULL));
	ASSERT_EQ(0u, progress.completed);
	ASSERT_EQ(2u, progress.partial_bytes);
	char prefix[2];

	ASSERT_EQ(PG_OK, pg_hogg_batch_read_staged(batch, progress.completed,
		0, prefix, sizeof(prefix), &size, NULL));
	ASSERT_EQ(sizeof(prefix), size);
	EXPECT_EQ(0, memcmp("ab", prefix, sizeof(prefix)));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "c", 1, &size, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "batch.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, ResumingSessionReapsOnlyItsInterruptedPrepare)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	pg_hogg_record a = session_record("keep");
	pg_hogg_edit edit = {PG_HOGG_REPLACE, 0, &a};
	pg_writer *writer = NULL;
	size_t size = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "batch.hogg"));
	std::ofstream(".piggle-redo-unrelated") << "other";
	pid_t child = fork();

	ASSERT_GE(child, 0);
	if (!child) {
		if (pg_hogg_batch_open_session(context, "batch.hogg",
				PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id,
				&batch, &progress, NULL) != PG_OK ||
			pg_hogg_batch_open_writer(batch, &writer, NULL) !=
				PG_OK ||
			pg_writer_write(writer, "abc", 3, &size, NULL) !=
				PG_OK ||
			pg_writer_finish(writer, NULL) != PG_OK ||
			pg_writer_close(&writer, NULL) != PG_OK ||
			pg_hogg_batch_checkpoint(batch, NULL) != PG_OK)
			_exit(7);
		pg_test_journal_fault(25);
		pg_hogg_batch_prepare(batch, &prepared_id, NULL);
		_exit(8);
	}
	int status;

	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	std::filesystem::path abandoned;

	for (const auto &item : std::filesystem::directory_iterator(".")) {
		auto name = item.path().filename().string();

		if (name.rfind(".piggle-redo-", 0) == 0 &&
		    name != ".piggle-redo-unrelated")
			abandoned = item.path();
	}
	ASSERT_FALSE(abandoned.empty());
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, &edit, 1, &prepared_id, &batch, &progress,
		NULL));
	EXPECT_FALSE(std::filesystem::exists(abandoned));
	EXPECT_TRUE(std::filesystem::exists(".piggle-redo-unrelated"));
	EXPECT_EQ(1u, progress.completed);
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "batch.hogg",
		&prepared_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}
#endif

TEST_F(ApiHoggBatch, ReusesUnreferencedSpaceAcrossSessionReplacements)
{
	pg_context *context = NULL;
	pg_archive_builder *builder = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_hogg_batch_progress progress = {};
	const std::string a(65536, 'a');
	const std::string b(65536, 'b');
	pg_entry_options entry = {};

	entry.compression = PG_COMPRESS_NEVER;
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "space.hogg",
		PG_HOGG10, 0, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "item",
		a.data(), a.size(), &entry, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
	const auto initial = std::filesystem::file_size("space.hogg");

	for (unsigned i = 0; i < 8; i++) {
		const std::string &data = i % 2 ? a : b;
		pg_hogg_record record = session_record("item");
		pg_hogg_edit edit = {PG_HOGG_REPLACE, 0, &record};
		pg_hogg_transaction_id id = {{(uint8_t)(i + 1)}};
		pg_hogg_batch_usage usage = {};
		size_t written = 0;
		const auto before = std::filesystem::file_size("space.hogg");

		record.file[8] = 0;
		record.file[10] = 1;
		memcpy(record.file + 16, i % 2 ? "\x2d\x61\xaa\x54" :
			"\xe2\xb7\xb6\x0d", 4);
		ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context,
			"space.hogg", PG_CHECKSUM_LOGICAL, &edit, 1, &id,
			&batch, &progress, NULL));
		EXPECT_EQ(before, std::filesystem::file_size("space.hogg"));
		ASSERT_EQ(PG_OK, pg_hogg_batch_measure(batch, &usage, NULL));
		EXPECT_EQ(0u, usage.relocated_bytes);
		ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer,
			NULL));
		ASSERT_EQ(PG_OK, pg_writer_write(writer, data.data(),
			data.size(), &written, NULL));
		ASSERT_EQ(data.size(), written);
		ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
		ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &id, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context,
			"space.hogg", &id, NULL));
		EXPECT_EQ(before + usage.archive_growth,
			std::filesystem::file_size("space.hogg"));
	}
	EXPECT_LE(std::filesystem::file_size("space.hogg"),
		initial + a.size() + 2048);
	pg_source *source = NULL;

	ASSERT_EQ(PG_OK, pg_source_open(context, "space.hogg", NULL, &source,
		NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

static pg_stored_write_options named_batch_options()
{
	pg_stored_write_options options = {};

	options.logical_size = 3;
	options.stored_size = 3;
	options.digest_kind = PG_DIGEST_MD5_32;
	memcpy(options.digest, "\x90\x01\x50\x98", 4);
	return options;
}

TEST_F(ApiHoggBatch, NamedEditsPreserveSpellingAndStoredMetadata)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_file_info info = {};
	pg_stored_write_options replace = named_batch_options();
	pg_stored_write_options add = replace;
	const char header[] = "abc";
	static const uint8_t encoded[] = {0x78, 0x01, 0x01, 0x03, 0x00,
		0xfc, 0xff, 'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};

	add.mtime = -42;
	add.encoding = PG_ZLIB;
	add.stored_size = sizeof(encoded);
	add.original_name = "Assets\\New.bin";
	add.cached_header = header;
	add.cached_header_size = 3;
	const pg_hogg_named_edit edits[] = {
		{PG_HOGG_REPLACE, "KEEP", &replace},
		{PG_HOGG_REMOVE, "Remove", NULL},
		{PG_HOGG_ADD, "assets/NEW.BIN", &add}};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "named.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_begin_named(context, "named.hogg",
		PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits), &batch, NULL));
	size_t count = 0;

	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &count, NULL));
	EXPECT_EQ(3u, count);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, encoded, sizeof(encoded),
		&count, NULL));
	EXPECT_EQ(sizeof(encoded), count);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	EXPECT_EQ(PG_END, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_source_open(context, "named.hogg", NULL,
		&source, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_source_find(source, "remove", &file, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "keep", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	EXPECT_STREQ("keep", info.original_name);
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(source, "assets/new.bin", &file, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	EXPECT_STREQ("Assets/New.bin", info.original_name);
	EXPECT_EQ(-42, info.mtime);
	EXPECT_EQ(PG_ZLIB, info.encoding);
	EXPECT_EQ(3u, info.logical_size);
	EXPECT_EQ(sizeof(encoded), info.stored_size);
	ASSERT_EQ(3u, info.cached_header_size);
	EXPECT_EQ(0, memcmp(header, info.cached_header, 3));
	EXPECT_EQ(PG_OK, pg_file_verify(file, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, NamedPlanValidationRejectsConflictsAndBadMetadata)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	const pg_hogg_transaction_id id = {{42}};
	pg_stored_write_options options = named_batch_options();
	pg_hogg_named_edit edit = {PG_HOGG_ADD, "KEEP", &options};

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "named.hogg"));
	const auto before = std::filesystem::file_size("named.hogg");
	auto begin = [&](pg_status expected) {
		EXPECT_EQ(expected, pg_hogg_batch_begin_named(context,
			"named.hogg", PG_CHECKSUM_LOGICAL, &edit, 1,
			&batch, NULL));
		EXPECT_EQ(nullptr, batch);
	};

	begin(PG_EXISTS);
	edit = {PG_HOGG_REPLACE, "missing", &options};
	begin(PG_NOT_FOUND);
	edit = {PG_HOGG_REMOVE, "missing", NULL};
	begin(PG_NOT_FOUND);
	edit = {PG_HOGG_REMOVE, "remove", &options};
	begin(PG_INVALID);
	edit = {PG_HOGG_ADD, "new", NULL};
	begin(PG_INVALID);
	edit.options = &options;
	options.original_name = "different";
	begin(PG_INVALID);
	edit = {PG_HOGG_REPLACE, "keep", &options};
	options.original_name = "KEEP";
	begin(PG_INVALID);
	edit = {PG_HOGG_ADD, "new", &options};
	options.original_name = NULL;
	options.digest[4] = 1;
	begin(PG_INVALID);
	options.digest[4] = 0;
	options.stored_size = UINT32_MAX;
	options.logical_size = UINT32_MAX;
	begin(PG_LIMIT);
	options = named_batch_options();
	options.checksum_domain = PG_CHECKSUM_STORED;
	begin(PG_INVALID);
	options = named_batch_options();
	const pg_hogg_named_edit duplicates[] = {
		{PG_HOGG_ADD, "asset/new", &options},
		{PG_HOGG_ADD, "Asset\\new", &options}};

	EXPECT_EQ(PG_INVALID, pg_hogg_batch_open_named_session(context,
		"named.hogg", PG_CHECKSUM_LOGICAL, duplicates,
		ARRAY_SIZE(duplicates), &id, &batch, &progress, NULL));
	EXPECT_EQ(nullptr, batch);
	EXPECT_EQ(0u, progress.completed);
	EXPECT_EQ(0u, progress.partial_bytes);
	EXPECT_FALSE(std::filesystem::exists("named.hogg.piggle-batch"));
	EXPECT_EQ(before, std::filesystem::file_size("named.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, NamedSessionResumesEquivalentPlan)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_hogg_batch_progress progress = {};
	pg_stored_write_options options = named_batch_options();
	pg_hogg_named_edit edit = {PG_HOGG_REPLACE, "KEEP", &options};
	const pg_hogg_transaction_id id = {{43}};
	size_t count = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "named.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_named_session(context,
		"named.hogg", PG_CHECKSUM_LOGICAL, &edit, 1, &id, &batch,
		&progress, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "a", 1, &count, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_checkpoint(batch, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	edit.name = "keep";
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_named_session(context,
		"named.hogg", PG_CHECKSUM_LOGICAL, &edit, 1, &id, &batch,
		&progress, NULL));
	EXPECT_EQ(0u, progress.completed);
	EXPECT_EQ(1u, progress.partial_bytes);
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "bc", 2, &count, NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "named.hogg", &id,
		NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, NamedEditsPermitFileDirectoryTransitions)
{
	pg_context *context = NULL;
	pg_stored_write_options options = named_batch_options();
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_source *source = NULL;
	pg_file *file = NULL;
	size_t written = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "named.hogg"));
	const char *names[] = {"keep", "keep/leaf", "keep"};

	for (size_t i = 0; i < 2; i++) {
		const pg_hogg_named_edit edits[] = {
			{PG_HOGG_REMOVE, names[i], NULL},
			{PG_HOGG_ADD, names[i + 1], &options}};

		ASSERT_EQ(PG_OK, pg_hogg_batch_begin_named(context,
			"named.hogg", PG_CHECKSUM_LOGICAL, edits,
			ARRAY_SIZE(edits), &batch, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer,
			NULL));
		ASSERT_EQ(PG_OK, pg_writer_write(writer, "abc", 3, &written,
			NULL));
		ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
		ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_batch_commit(batch, NULL));
		ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
		ASSERT_EQ(PG_OK, pg_source_open(context, "named.hogg", NULL,
			&source, NULL));
		ASSERT_EQ(PG_OK, pg_source_find(source, names[i + 1], &file,
			NULL));
		EXPECT_EQ(PG_OK, pg_file_verify(file, NULL));
		ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
		ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	}
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, NamedSessionResumesPreviousPhysicalPlan)
{
	pg_context *context = NULL;
	pg_hogg_batch *batch = NULL;
	pg_writer *writer = NULL;
	pg_hogg_batch_progress progress = {};
	pg_hogg_record record = session_record("keep", true);
	const pg_hogg_edit physical = {PG_HOGG_REPLACE, 0, &record};
	pg_stored_write_options options = named_batch_options();
	options.cached_header_size = 4;
	const pg_hogg_named_edit named = {PG_HOGG_REPLACE, "keep", &options};
	const pg_hogg_transaction_id id = {{44}};
	size_t written = 0;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, "named.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "named.hogg",
		PG_CHECKSUM_LOGICAL, &physical, 1, &id, &batch, &progress,
		NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "a", 1, &written, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_checkpoint(batch, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_named_session(context,
		"named.hogg", PG_CHECKSUM_LOGICAL, &named, 1, &id, &batch,
		&progress, NULL));
	EXPECT_EQ(0u, progress.completed);
	EXPECT_EQ(1u, progress.partial_bytes);
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, "bc", 2, &written, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_set_cached_header(batch, "HEAD", 4,
		NULL));
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "named.hogg", &id,
		NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggBatch, RetainedViewsSurviveSwitchAndRefuseRetiredEpoch)
{
	const char *archive = "game.hogg";
	pg_context *context = nullptr;
	pg_source *source = nullptr;
	const pg_hogg_transaction_id change = {{1}}, restore = {{2}};
	const pg_hogg_named_edit remove = {PG_HOGG_REMOVE, "remove", nullptr};
	pg_hogg_batch *batch = nullptr;
	pg_hogg_batch_progress progress{};
	ASSERT_EQ(PG_OK, pg_context_open(&context, nullptr));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, archive));
	ASSERT_EQ(PG_OK, pg_hogg_view_save(context, archive, "one", nullptr));
	EXPECT_EQ(PG_EXISTS, pg_hogg_view_save(context, archive, "one",
		nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_view_session(context, archive,
		PG_CHECKSUM_LOGICAL, &remove, 1, &change, &batch, &progress,
		nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &change, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, nullptr));
	pg_hogg_scan *ordinary = nullptr;
	EXPECT_EQ(PG_UNSUPPORTED, pg_hogg_scan_open_prepared(context, archive,
		PG_CHECKSUM_LOGICAL, &change, &ordinary, nullptr));
	EXPECT_EQ(PG_BUSY, pg_hogg_views_forget(context, archive, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, archive,
		&change, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_view_save(context, archive, "two", nullptr));
	auto restore_one = [&]() {
		return pg_hogg_view_prepare(context, archive, "one", &restore,
			nullptr);
	};
	ASSERT_EQ(PG_OK, restore_one());
	pg_hogg_scan *scan = nullptr;
	EXPECT_EQ(PG_CONFLICT, pg_hogg_scan_open_prepared(context, archive,
		PG_CHECKSUM_LOGICAL, &change, &scan, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_scan_open_prepared(context, archive,
		PG_CHECKSUM_LOGICAL, &restore, &scan, nullptr));
	EXPECT_EQ(PG_BUSY, pg_hogg_transaction_apply(context, archive,
		&restore, nullptr));
	pg_hogg_candidate candidate{};
	size_t matches = 0;
	pg_status status;
	while ((status = pg_hogg_scan_next(scan, &candidate, nullptr)) ==
		PG_OK) {
		ASSERT_EQ(PG_HOGG_REDO, candidate.view);
		if (std::string(candidate.record.name) != "remove")
			continue;
		uint32_t slot = candidate.slot;
		ASSERT_EQ(PG_OK, pg_hogg_scan_record(scan, PG_HOGG_REDO,
			slot, &candidate, nullptr));
		char buffer[2];
		size_t bytes = 0;
		ASSERT_EQ(PG_OK, pg_hogg_scan_read_stored(scan, PG_HOGG_REDO,
			slot, 0, buffer, sizeof(buffer), &bytes, nullptr));
		EXPECT_EQ("rm", std::string(buffer, bytes));
		++matches;
	}
	EXPECT_EQ(PG_END, status);
	EXPECT_EQ(1u, matches);
	ASSERT_EQ(PG_OK, pg_hogg_scan_close(&scan, nullptr));
	ASSERT_EQ(PG_OK, pg_context_close(&context, nullptr));
	ASSERT_EQ(PG_OK, pg_context_open(&context, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, archive,
		&restore, nullptr));
	ASSERT_EQ(PG_OK, restore_one());
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, archive,
		&restore, nullptr));
	ASSERT_EQ(PG_OK, pg_source_open(context, archive, nullptr, &source,
		nullptr));
	char bytes[2];
	size_t count = 0;
	ASSERT_EQ(PG_OK, pg_source_read_all(source, "remove", bytes, 2,
		&count, nullptr));
	EXPECT_EQ(2u, count);
	EXPECT_EQ("rm", std::string(bytes, count));
	ASSERT_EQ(PG_OK, pg_source_close(&source, nullptr));
	/* External edits invalidate stored extents even on the same inode. */
	std::ofstream(archive, std::ios::binary | std::ios::app).put('!');
	EXPECT_EQ(PG_STALE, restore_one());
	EXPECT_EQ(PG_STALE, pg_hogg_batch_open_view_session(context, archive,
		PG_CHECKSUM_LOGICAL, &remove, 1, &change, &batch, &progress,
		nullptr));
	uint64_t reclaimed = 0;
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, archive, &reclaimed,
		nullptr));
	EXPECT_EQ(PG_NOT_FOUND, restore_one());
	ASSERT_EQ(PG_OK, pg_hogg_view_save(context, archive, "three", nullptr));
	EXPECT_EQ(PG_STALE, restore_one());
	EXPECT_EQ(PG_OK, pg_hogg_views_forget(context, archive, nullptr));
	EXPECT_EQ(PG_OK, pg_hogg_views_forget(context, archive, nullptr));
	EXPECT_EQ(PG_OK, pg_context_close(&context, nullptr));
}

TEST_F(ApiHoggBatch, RetainedMarkerCollisionsPreserveForeignObjects)
{
	const char *archive = "other.hogg";
	const char *marker = "other.hogg.piggle-views";
	pg_context *context = nullptr;
	ASSERT_EQ(PG_OK, pg_context_open(&context, nullptr));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, archive));
	auto verify_collision = [&]() {
		pg_source *opened = nullptr;
		pg_source_options access{PG_HOGG10, PG_WRITE,
			PG_CHECKSUM_LOGICAL};
		EXPECT_EQ(PG_CONFLICT, pg_hogg_view_save(context, archive,
			"view", nullptr));
		EXPECT_EQ(PG_OK, pg_hogg_views_forget(context, archive,
			nullptr));
		ASSERT_EQ(PG_OK, pg_source_open(context, archive, &access,
			&opened, nullptr));
		EXPECT_EQ(PG_OK, pg_source_close(&opened, nullptr));
	};
	std::string unrelated(128, 'X');
	unrelated.replace(0, 8, "PGVEPO\1\0", 8);
	std::ofstream(marker, std::ios::binary).write(unrelated.data(), 128);
	ASSERT_NO_FATAL_FAILURE(verify_collision());
	EXPECT_EQ(128u, std::filesystem::file_size(marker));
	std::filesystem::remove(marker);
	std::filesystem::create_directory(marker);
	ASSERT_NO_FATAL_FAILURE(verify_collision());
	EXPECT_TRUE(std::filesystem::is_directory(marker));
#ifdef __linux__
	std::filesystem::remove(marker);
	std::filesystem::create_symlink(archive, marker);
	ASSERT_NO_FATAL_FAILURE(verify_collision());
	EXPECT_TRUE(std::filesystem::is_symlink(marker));
	std::filesystem::remove(marker);
	std::ofstream("marker-target") << unrelated;
	std::filesystem::create_hard_link("marker-target", marker);
	ASSERT_NO_FATAL_FAILURE(verify_collision());
	EXPECT_EQ(2u, std::filesystem::hard_link_count(marker));
#endif
	EXPECT_EQ(PG_OK, pg_context_close(&context, nullptr));
}

#ifdef __linux__
TEST_F(ApiHoggBatch, RetainedViewsRecoverAtPrepareApplyAndDiscardBoundaries)
{
	const char *archive = "a.hogg";
	pg_context *context = nullptr;
	pg_hogg_batch *batch = nullptr;
	pg_hogg_batch_progress progress{};
	const pg_hogg_named_edit remove = {PG_HOGG_REMOVE, "remove", nullptr};
	ASSERT_EQ(PG_OK, pg_context_open(&context, nullptr));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, archive));
	ASSERT_EQ(PG_OK, pg_hogg_view_save(context, archive, "base", nullptr));
	auto original = std::filesystem::file_size(archive);
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_view_session(context, archive,
		PG_CHECKSUM_LOGICAL, &remove, 1, &prepared_id, &batch,
		&progress, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, &prepared_id, nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, nullptr));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, DISCARD, 27));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, DISCARD, 29));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, archive,
		&prepared_id, nullptr));
	EXPECT_EQ(original, std::filesystem::file_size(archive));
	auto prepare = [&]() {
		return pg_hogg_view_prepare(context, archive, "base",
			&prepared_id, nullptr);
	};
	pid_t child = fork();
	ASSERT_GE(child, 0);
	if (!child) {
		pg_test_journal_fault(25);
		prepare();
		_exit(3);
	}
	int status;
	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	ASSERT_EQ(PG_OK, prepare());
	EXPECT_EQ(original, std::filesystem::file_size(archive));
	for (const auto &item : std::filesystem::directory_iterator(".")) {
		auto name = item.path().filename().string();
		EXPECT_NE(0u, name.find(".piggle-redo-"));
	}
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, APPLY, 29));
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, APPLY, 30));
	ASSERT_EQ(PG_OK, prepare());
	ASSERT_NO_FATAL_FAILURE(interrupt_prepared_step(context, DISCARD, 27));
	EXPECT_EQ(PG_OK, prepare());
	EXPECT_EQ(PG_OK, pg_hogg_transaction_discard(context, archive,
		&prepared_id, nullptr));
	EXPECT_EQ(original, std::filesystem::file_size(archive));
	EXPECT_EQ(PG_OK, pg_context_close(&context, nullptr));
}
#endif

#ifdef __linux__
TEST_F(ApiHoggBatch, PreparedViewRejectsExternalWriteWithRestoredMtime)
{
	const char *archive = "game.hogg";
	pg_context *context = nullptr;
	ASSERT_EQ(PG_OK, pg_context_open(&context, nullptr));
	ASSERT_NO_FATAL_FAILURE(seed_batch_archive(context, archive));
	ASSERT_EQ(PG_OK, pg_hogg_view_save(context, archive, "view", nullptr));
	ASSERT_EQ(PG_OK, pg_hogg_view_prepare(context, archive, "view",
		&prepared_id, nullptr));
	auto accepted = std::filesystem::last_write_time(archive);
	std::ifstream input(archive, std::ios::binary);
	std::string bytes((std::istreambuf_iterator<char>(input)), {});
	auto at = bytes.find("old");
	ASSERT_NE(std::string::npos, at);
	input.close();
	std::fstream output(archive, std::ios::binary | std::ios::out |
		std::ios::in);
	output.seekp(at);
	output.write("bad", 3);
	output.close();
	std::filesystem::last_write_time(archive, accepted);
	EXPECT_EQ(PG_STALE, pg_hogg_transaction_apply(context, archive,
		&prepared_id, nullptr));
	EXPECT_EQ(PG_OK, pg_context_close(&context, nullptr));
}
#endif
