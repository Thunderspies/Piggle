#include "../api_test.hpp"
#include <fstream>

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

	EXPECT_EQ(PG_INVALID, pg_hogg_batch_begin_named(context,
		"named.hogg", PG_CHECKSUM_LOGICAL, duplicates,
		ARRAY_SIZE(duplicates), &batch, NULL));
	EXPECT_EQ(nullptr, batch);
	EXPECT_EQ(before, std::filesystem::file_size("named.hogg"));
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
