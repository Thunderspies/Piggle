#include "../api_test.hpp"
#include <piggle/hogg.h>
#include "../../src/archive_read.hpp"
#include "../../src/archive_wire.hpp"
#include <fstream>

namespace
{
using ApiHoggScan = piggle_test::ContractTest;

const uint8_t cached[] = {0, 'H', 0xff};
const uint8_t stored[] = {0x78, 0x01, 0x01, 0x03, 0x00, 0xfc, 0xff,
	'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};

void build_archive(pg_context *context)
{
	pg_archive_builder *builder = NULL;
	pg_writer *writer = NULL;
	pg_entry_options raw = {};
	pg_stored_write_options zipped = {};
	size_t written;

	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "original.hogg",
		PG_HOGG10, 0, &builder, NULL));
	raw.cached_header_policy = PG_HEADER_CACHE_EXPLICIT;
	raw.cached_header = cached;
	raw.cached_header_size = sizeof(cached);
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "Keep/Raw",
		"raw", 3, &raw, NULL));
	zipped.logical_size = 3;
	zipped.stored_size = sizeof(stored);
	zipped.encoding = PG_ZLIB;
	zipped.digest_kind = PG_DIGEST_MD5_32;
	memcpy(zipped.digest, "\x90\x01\x50\x98", 4);
	zipped.cached_header = cached;
	zipped.cached_header_size = sizeof(cached);
	ASSERT_EQ(PG_OK, pg_writer_open_archive_builder_stored(builder,
		"Keep/Zip", &zipped, &writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_write(writer, stored, sizeof(stored),
		&written, NULL));
	ASSERT_EQ(sizeof(stored), written);
	ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "Broken",
		"bad", 3, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
}

std::string archive_bytes(const char *path)
{
	std::ifstream input(path, std::ios::binary);

	return std::string(std::istreambuf_iterator<char>(input), {});
}

TEST_F(ApiHoggScan, TrimsTailWithoutTouchingPublishedBytes)
{
	pg_context *context = NULL;
	pg_source *source = NULL;
	uint64_t removed = UINT64_MAX;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string original = archive_bytes("original.hogg");
	std::string padded = original + std::string(32768, 'x');

	ASSERT_EQ(0, put_bytes("original.hogg", padded.data(), padded.size()));
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(32768u, removed);
	EXPECT_EQ(original, archive_bytes("original.hogg"));
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(0u, removed);
	ASSERT_EQ(PG_OK, pg_source_open(context, "original.hogg", NULL,
		&source, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(source, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, TrimKeepsUnnamedRangesAndEmptyAnchors)
{
	pg_context *context = NULL;
	uint64_t removed = UINT64_MAX;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");
	uint64_t unnamed = image.size() + 8;
	uint64_t anchor = unnamed + 23;

	image.resize(anchor + 17, 'x');
	uint8_t *rows = (uint8_t *)image.data() + 4144;
	uint8_t *unnamed_record = rows + 4 * 32;
	uint8_t *empty_record = rows + 5 * 32;

	ASSERT_EQ(UINT32_MAX, pg_read_u32(unnamed_record + 8));
	ASSERT_EQ(UINT32_MAX, pg_read_u32(empty_record + 8));
	memset(unnamed_record, 0, 32);
	pg_wire_u64(unnamed_record, unnamed);
	pg_wire_u32(unnamed_record + 8, 5);
	memset(empty_record, 0, 32);
	pg_wire_u64(empty_record, anchor);
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(17u, removed);
	image.resize(anchor);
	EXPECT_EQ(image, archive_bytes("original.hogg"));

	/* Clear the empty file slot to isolate the unnamed payload bound. */
	pg_wire_u32((uint8_t *)image.data() + 4144 + 5 * 32 + 8, UINT32_MAX);
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(18u, removed);
	image.resize(unnamed + 5);
	EXPECT_EQ(image, archive_bytes("original.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, TrimPreservesAnArchiveWithAnOutOfBoundsEmptyOffset)
{
	pg_context *context = NULL;
	uint64_t removed = UINT64_MAX;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");

	image.append(32, 'x');
	uint8_t *empty = (uint8_t *)image.data() + 4144 + 4 * 32;

	ASSERT_EQ(UINT32_MAX, pg_read_u32(empty + 8));
	memset(empty, 0, 32);
	pg_wire_u64(empty, UINT64_MAX);
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_hogg_trim_tail(context, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(0u, removed);
	EXPECT_EQ(image, archive_bytes("original.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, TrimRequiresTheWriterLease)
{
	pg_context *context = NULL;
	pg_context *other = NULL;
	pg_source *writer = NULL;
	pg_source_options options = {PG_HOGG10, PG_WRITE, PG_CHECKSUM_LOGICAL};
	uint64_t removed = UINT64_MAX;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg") + "discardable";

	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_source_open(context, "original.hogg", &options,
		&writer, NULL));
	ASSERT_EQ(PG_OK, pg_context_open(&other, NULL));
	EXPECT_EQ(PG_BUSY, pg_hogg_trim_tail(other, "original.hogg", &removed,
		NULL));
	EXPECT_EQ(0u, removed);
	EXPECT_EQ(image, archive_bytes("original.hogg"));
	ASSERT_EQ(PG_OK, pg_source_close(&writer, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&other, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, ReportsDamageAndSalvagesExactStoredBytes)
{
	pg_context *context = NULL;
	pg_hogg_scan *scan = NULL;
	pg_source *saved = NULL;
	pg_file *file = NULL;
	pg_reader *reader = NULL;
	pg_hogg_candidate candidate;
	pg_hogg_report report;
	uint8_t bytes[sizeof(stored)];
	size_t count;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");
	const uint8_t *rows = (const uint8_t *)image.data() + 4144;
	uint64_t broken_offset = pg_read_u64(rows + 2 * 32);

	ASSERT_LT(broken_offset, image.size());
	image[broken_offset] = 'x';
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_hogg_scan_open(context, "original.hogg",
		PG_CHECKSUM_LOGICAL, &scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_record(scan, PG_HOGG_CURRENT, 1,
		&candidate, NULL));
	EXPECT_STREQ("Keep/Zip", candidate.record.name);
	EXPECT_EQ(PG_OK, candidate.name_status);
	EXPECT_EQ(PG_OK, candidate.header_status);
	ASSERT_EQ(sizeof(cached), candidate.record.cached_header_size);
	EXPECT_EQ(0, memcmp(cached, candidate.record.cached_header,
		sizeof(cached)));
	ASSERT_EQ(PG_OK, pg_hogg_scan_read_stored(scan, PG_HOGG_CURRENT, 1,
		1, bytes, sizeof(bytes), &count, NULL));
	ASSERT_EQ(sizeof(stored) - 1, count);
	EXPECT_EQ(0, memcmp(stored + 1, bytes, count));
	EXPECT_EQ(PG_OK,
		pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 1, NULL));
	EXPECT_EQ(PG_CHECKSUM,
		pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 2, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_close(&scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_check(context, "original.hogg",
		PG_CHECKSUM_LOGICAL, NULL, NULL, &report, NULL));
	EXPECT_EQ(PG_OK, report.current_status);
	EXPECT_EQ(PG_NOT_FOUND, report.redo_status);
	EXPECT_EQ(2u, report.verified);
	EXPECT_EQ(1u, report.damaged);
	ASSERT_EQ(PG_PARTIAL, pg_hogg_salvage(context, "original.hogg",
		"salvaged.hogg", PG_CHECKSUM_LOGICAL, NULL, NULL, &report,
		NULL));
	EXPECT_EQ(2u, report.saved);
	EXPECT_EQ(1u, report.omitted);
	EXPECT_EQ(image, archive_bytes("original.hogg"));
	ASSERT_EQ(PG_OK, pg_source_open(context, "salvaged.hogg", NULL,
		&saved, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(saved, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_source_find(saved, "broken", &file, NULL));
	ASSERT_EQ(PG_OK, pg_source_find(saved, "keep/zip", &file, NULL));
	pg_file_info info;

	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, NULL));
	EXPECT_STREQ("Keep/Zip", info.original_name);
	ASSERT_EQ(sizeof(cached), info.cached_header_size);
	EXPECT_EQ(0, memcmp(cached, info.cached_header, sizeof(cached)));
	ASSERT_EQ(PG_OK, pg_reader_open(file, PG_READ_STORED, &reader, NULL));
	ASSERT_EQ(PG_OK, pg_reader_read(reader, bytes, sizeof(bytes), &count,
		NULL));
	ASSERT_EQ(sizeof(stored), count);
	EXPECT_EQ(0, memcmp(stored, bytes, count));
	EXPECT_EQ(PG_END, pg_reader_read(reader, bytes, sizeof(bytes), &count,
		NULL));
	ASSERT_EQ(PG_OK, pg_reader_close(&reader, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&file, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&saved, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, ScansNameHeaderAndPayloadIndependently)
{
	pg_context *context = NULL;
	pg_hogg_scan *scan = NULL;
	pg_source *saved = NULL;
	pg_hogg_candidate candidate;
	pg_hogg_report report;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");
	uint8_t *header = (uint8_t *)image.data();
	size_t eas = 4144 + pg_read_u32(header + 8);

	ASSERT_LT(eas + 2 * 16, image.size());
	pg_wire_u32(header + eas + 4, UINT32_MAX - 1);
	pg_wire_u32(header + eas + 16, UINT32_MAX - 1);
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	EXPECT_EQ(PG_CORRUPT, pg_source_open(context, "original.hogg", NULL,
		&saved, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_open(context, "original.hogg",
		PG_CHECKSUM_LOGICAL, &scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_next(scan, &candidate, NULL));
	EXPECT_STREQ("Keep/Raw", candidate.record.name);
	EXPECT_EQ(PG_CORRUPT, candidate.header_status);
	EXPECT_EQ(0u, candidate.record.cached_header_size);
	EXPECT_EQ(PG_OK, pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 0, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_next(scan, &candidate, NULL));
	EXPECT_EQ(PG_CORRUPT, candidate.name_status);
	EXPECT_EQ(nullptr, candidate.record.name);
	EXPECT_EQ(PG_OK, candidate.header_status);
	EXPECT_EQ(PG_OK, pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 1, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_close(&scan, NULL));
	ASSERT_EQ(PG_PARTIAL, pg_hogg_salvage(context, "original.hogg",
		"salvaged.hogg", PG_CHECKSUM_LOGICAL, NULL, NULL, &report,
		NULL));
	EXPECT_EQ(2u, report.saved);
	EXPECT_EQ(1u, report.omitted);
	EXPECT_EQ(1u, report.missing_headers);
	ASSERT_EQ(PG_OK, pg_source_open(context, "salvaged.hogg", NULL,
		&saved, NULL));
	pg_file *retained = NULL;
	pg_file_info info;

	ASSERT_EQ(PG_OK, pg_source_find(saved, "keep/raw", &retained, NULL));
	ASSERT_EQ(PG_OK, pg_file_inspect(retained, &info, NULL));
	EXPECT_EQ(0u, info.cached_header_size);
	EXPECT_EQ(PG_OK, pg_file_verify(retained, NULL));
	ASSERT_EQ(PG_OK, pg_file_close(&retained, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&saved, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, UnreadableDataListDoesNotMakePayloadsUnverifiable)
{
	pg_context *context = NULL;
	pg_hogg_scan *scan = NULL;
	pg_hogg_candidate candidate;
	pg_hogg_report report;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");
	uint8_t *bytes = (uint8_t *)image.data();
	uint32_t data_slot = pg_read_u32(bytes + 16);
	uint64_t data_offset = pg_read_u64(bytes + 4144 + 32 * data_slot);

	ASSERT_LT(data_offset, image.size());
	image[data_offset] = 1;
	memset(bytes + 4144 + 2 * 32 + 16, 0, 4);
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_OK, pg_hogg_scan_open(context, "original.hogg",
		PG_CHECKSUM_LOGICAL, &scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_next(scan, &candidate, NULL));
	EXPECT_EQ(PG_CHECKSUM, candidate.name_status);
	EXPECT_EQ(PG_OK, pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 0, NULL));
	EXPECT_EQ(PG_NO_CHECKSUM,
		pg_hogg_scan_verify(scan, PG_HOGG_CURRENT, 2, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_close(&scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_check(context, "original.hogg",
		PG_CHECKSUM_LOGICAL, NULL, NULL, &report, NULL));
	EXPECT_EQ(PG_CHECKSUM, report.current_status);
	EXPECT_EQ(2u, report.verified);
	EXPECT_EQ(1u, report.unverified);
	EXPECT_EQ(3u, report.unnamed);
	EXPECT_EQ(PG_CHECKSUM, pg_hogg_salvage(context, "original.hogg",
		"salvaged.hogg", PG_CHECKSUM_LOGICAL, NULL, NULL, &report,
		NULL));
	EXPECT_EQ(0u, report.saved);
	EXPECT_EQ(3u, report.omitted);
	EXPECT_EQ(0, expect_absent("salvaged.hogg"));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggScan, DamagedWinnerDoesNotExposeHiddenCopy)
{
	pg_context *context = NULL;
	pg_source *saved = NULL;
	pg_file *file = NULL;
	pg_hogg_report report;

	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(build_archive(context));
	std::string image = archive_bytes("original.hogg");
	size_t name_at = image.find("Keep/Zip");

	ASSERT_NE(std::string::npos, name_at);
	memcpy(image.data() + name_at, "KEEP/RAW", 8);
	uint8_t *bytes = (uint8_t *)image.data();
	uint8_t *data = bytes + 4144 + 32 * pg_read_u32(bytes + 16);
	uint64_t data_offset = pg_read_u64(data);
	uint32_t data_size = pg_read_u32(data + 8);
	pg_md5 hash;
	uint8_t digest[16];

	ASSERT_LE(data_offset + data_size, image.size());
	pg_md5_init(&hash);
	pg_md5_update(&hash, bytes + data_offset, data_size);
	pg_md5_finish(&hash, digest);
	memcpy(data + 16, digest, 4);
	uint64_t zip_offset = pg_read_u64(bytes + 4144 + 32);

	ASSERT_LT(zip_offset, image.size());
	image[zip_offset] = 0;
	ASSERT_EQ(0, put_bytes("original.hogg", image.data(), image.size()));
	ASSERT_EQ(PG_PARTIAL, pg_hogg_salvage(context, "original.hogg",
		"salvaged.hogg", PG_CHECKSUM_LOGICAL, NULL, NULL, &report,
		NULL));
	EXPECT_EQ(1u, report.saved);
	EXPECT_EQ(2u, report.omitted);
	ASSERT_EQ(PG_OK, pg_source_open(context, "salvaged.hogg", NULL,
		&saved, NULL));
	EXPECT_EQ(PG_NOT_FOUND, pg_source_find(saved, "keep/raw", &file, NULL));
	EXPECT_EQ(PG_OK, pg_source_validate(saved, NULL));
	ASSERT_EQ(PG_OK, pg_source_close(&saved, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

} // namespace
