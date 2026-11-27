#include "../api_test.hpp"
#include <chrono>
#ifdef __linux__
#include <sys/wait.h>
extern "C" void pg_test_journal_fault(int mode);
#endif
#ifndef PIGGLE_SHARED
#include "../../src/hogg_redo.hpp"
#include "../../src/archive_read.hpp"
#include "../../src/archive_wire.hpp"
#include <fcntl.h>
#include <vector>

namespace
{
using ApiHoggRedo = piggle_test::ContractTest;

enum RedoDamage {
	NO_DAMAGE,
	DAMAGED_TOKEN,
	DAMAGED_DIGEST,
	TRUNCATED_IMAGE
};

static void check_redo(bool invalid_range, int fault = 0,
	RedoDamage damage = NO_DAMAGE)
{
	pg_context *context = NULL;
	pg_archive_builder *builder = NULL;
	pg_error error;
	ASSERT_EQ(PG_OK, pg_context_open(&context, &error));
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "archive.hogg",
		PG_HOGG10, 0, &builder, &error));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "keep", "x", 1,
		NULL, &error));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, &error));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, &error));
	pg_status status = PG_OK;
	int code = 0;
	char *path = pg_native_absolute("archive.hogg", &status, &code);

	ASSERT_NE(nullptr, path);
	int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	struct stat identity;
	uint8_t header[24];

	ASSERT_GE(fd, 0);
	ASSERT_EQ(PG_OK, pg_native_writer_lease(fd, &code));
	ASSERT_EQ(0, fstat(fd, &identity));
	ASSERT_EQ(PG_OK, pg_read_span(fd, identity.st_size, 0, header,
		sizeof(header)));
	size_t table = 24 + pg_read_u16(header + 6) + pg_read_u16(header + 20);
	uint32_t files = pg_read_u32(header + 8);
	std::vector<uint8_t> image(table + files + pg_read_u32(header + 12));
	ASSERT_EQ(PG_OK, pg_read_span(fd, identity.st_size, 0, image.data(),
		image.size()));
	uint8_t *entry = image.data() + table;
	uint32_t data_slot = pg_read_u32(header + 16);

	for (uint32_t i = 0; i < files / 32; i++, entry += 32) {
		if (i != data_slot && pg_read_u32(entry + 8) != UINT32_MAX)
			break;
	}
	ASSERT_LT(entry, image.data() + table + files);
	uint32_t new_time = fault == 24 ? 0x0102032a : 42;

	pg_wire_u32(entry + 12, new_time);
	if (invalid_range)
		pg_wire_u64(entry, (uint64_t)identity.st_size);
	bool pending = fault == 20 || fault == 21 || fault == 24;
	bool applied = fault == 22 || fault == 23;
	auto commit = [&] {
		return pg_hogg_redo_commit(path, fd, &identity, image.data(),
			image.size(), (uint64_t)identity.st_size, &error);
	};

#ifdef __linux__
	if (fault == 19 || fault == 20) {
		pid_t child = fork();

		ASSERT_GE(child, 0);
		if (!child) {
			pg_test_journal_fault(fault);
			commit();
			_exit(1);
		}
		int child_status;

		ASSERT_EQ(child, waitpid(child, &child_status, 0));
		ASSERT_TRUE(WIFEXITED(child_status));
		ASSERT_EQ(0, WEXITSTATUS(child_status));
	} else if (fault) {
		pg_test_journal_fault(fault);
		status = commit();
		pg_test_journal_fault(0);
		EXPECT_EQ(applied ? PG_COMMITTED : PG_RECOVERY_REQUIRED,
			status);
		EXPECT_EQ(PG_IO, error.cause);
	} else
#endif
	{
		EXPECT_EQ(invalid_range ? PG_CORRUPT : PG_OK, commit());
	}

	off_t mtime_at = (off_t)(entry - image.data() + 12);
	uint8_t stored_time[4];

	ASSERT_EQ((ssize_t)sizeof(stored_time),
		pread(fd, stored_time, sizeof(stored_time), mtime_at));
	uint32_t observed_time = invalid_range || fault == 19 || pending ?
		0 : new_time;

	if (fault == 24)
		observed_time = new_time & 0xffff;
	EXPECT_EQ(observed_time, pg_read_u32(stored_time));
	if (damage == DAMAGED_TOKEN || fault == 23) {
		uint8_t token;

		ASSERT_EQ(1, pread(fd, &token, 1, identity.st_size));
		token ^= 0xff;
		ASSERT_EQ(1, pwrite(fd, &token, 1, identity.st_size));
	}
#ifdef __linux__
	if (damage == DAMAGED_DIGEST || damage == TRUNCATED_IMAGE) {
		int marker = open("archive.hogg.piggle-redo", O_RDWR);

		ASSERT_GE(marker, 0);
		if (damage == DAMAGED_DIGEST) {
			uint8_t digest;

			ASSERT_EQ(1, pread(marker, &digest, 1, 80));
			digest ^= 0xff;
			ASSERT_EQ(1, pwrite(marker, &digest, 1, 80));
		} else {
			struct stat sidecar;

			ASSERT_EQ(0, fstat(marker, &sidecar));
			ASSERT_EQ(0, ftruncate(marker, sidecar.st_size - 1));
		}
		EXPECT_EQ(0, close(marker));
	}
#endif
	if (fault == 23) {
		pg_wire_u32(stored_time, 99);
		ASSERT_EQ((ssize_t)sizeof(stored_time),
			pwrite(fd, stored_time, sizeof(stored_time), mtime_at));
	}
	pg_hogg_redo redo = {};

	status = pg_hogg_redo_read(path, fd, &identity, &redo, &code);
	pg_status expected = pending || applied ? PG_OK : PG_NOT_FOUND;

	if (damage != NO_DAMAGE)
		expected = damage == TRUNCATED_IMAGE ? PG_CORRUPT : PG_CHECKSUM;
	EXPECT_EQ(expected, status);
	if (status == PG_OK) {
		EXPECT_EQ(applied, redo.applied);
	}
	free(redo.image);
	free(path);
	EXPECT_EQ(0, close(fd));
	pg_source *source = NULL;
	pg_file *file = NULL;
	pg_file_info info;

	if (damage != NO_DAMAGE) {
		EXPECT_EQ(expected,
			pg_source_recover(context, "archive.hogg", &error));
		EXPECT_EQ(PG_OK, pg_context_close(&context, &error));
		return;
	}
	if (pending) {
		EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context,
			"archive.hogg", NULL, &source, &error));
		EXPECT_EQ(nullptr, source);
	}
	if (applied) {
		pg_source_options writable = {PG_HOGG10, PG_WRITE, 0};

		EXPECT_EQ(PG_OK, pg_source_open(context, "archive.hogg", NULL,
			&source, &error));
		EXPECT_EQ(PG_OK, pg_source_close(&source, &error));
		EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context,
			"archive.hogg", &writable, &source, &error));
		EXPECT_EQ(nullptr, source);
	}
	if (pending || applied) {
		ASSERT_EQ(PG_OK,
			pg_source_recover(context, "archive.hogg", &error));
		EXPECT_EQ(0, expect_absent("archive.hogg.piggle-redo"));
	}
	ASSERT_EQ(PG_OK, pg_source_open(context, "archive.hogg", NULL, &source,
		&error));
	ASSERT_EQ(PG_OK, pg_source_find(source, "keep", &file, &error));
	ASSERT_EQ(PG_OK, pg_file_inspect(file, &info, &error));
	EXPECT_EQ(fault == 23 ? 99 : invalid_range || fault == 19 ? 0 :
		new_time, info.mtime);
	EXPECT_EQ(PG_OK, pg_file_close(&file, &error));
	EXPECT_EQ(PG_OK, pg_source_close(&source, &error));
	EXPECT_EQ(PG_OK, pg_context_close(&context, &error));
}

TEST_F(ApiHoggRedo, InstallsMetadataAndRetiresRedo)
{
	check_redo(false);
}

TEST_F(ApiHoggRedo, RejectsOutputPayloadOverlappingToken)
{
	check_redo(true);
}

#ifdef __linux__
TEST_F(ApiHoggRedo, InterruptedBeforeSelectionKeepsOldMetadata)
{
	check_redo(false, 19);
}

TEST_F(ApiHoggRedo, InterruptedAfterSelectionRecoversNewMetadata)
{
	check_redo(false, 20);
}

TEST_F(ApiHoggRedo, RejectsDamagedPendingArchiveToken)
{
	check_redo(false, 20, DAMAGED_TOKEN);
}

TEST_F(ApiHoggRedo, RejectsDamagedSidecarDigest)
{
	check_redo(false, 20, DAMAGED_DIGEST);
}

TEST_F(ApiHoggRedo, RejectsTruncatedSidecarImage)
{
	check_redo(false, 20, TRUNCATED_IMAGE);
}

TEST_F(ApiHoggRedo, FailedInstallRequiresReplay)
{
	check_redo(false, 21);
}

TEST_F(ApiHoggRedo, RepairsPartiallyInstalledMetadata)
{
	check_redo(false, 24);
}

TEST_F(ApiHoggRedo, FailedSealFlushAllowsReadAndRetirement)
{
	check_redo(false, 22);
}

TEST_F(ApiHoggRedo, RetirementPreservesLaterMetadata)
{
	check_redo(false, 23);
}
#endif
}
#endif /* PIGGLE_SHARED */

namespace
{
using ApiHoggTransaction = piggle_test::ContractTest;

const pg_hogg_transaction_id transaction_id = {{1}};
const pg_hogg_transaction_id foreign_id = {{2}};
const pg_hogg_transaction_id second_id = {{3}};

static void seed_transaction_archive(pg_context *context)
{
	pg_archive_builder *builder = NULL;
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "archive.hogg",
		PG_HOGG10, 0, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
}

static pg_hogg_record transaction_record()
{
	pg_hogg_record record = {};
	record.file[8] = 3;
	memcpy(record.file + 16, "\x90\x01\x50\x98", 4);
	record.file[24] = 0xfe;
	record.file[25] = 0xff;
	memset(record.ea + 4, 0xff, 4);
	record.has_ea = 1;
	record.name = "added";
	return record;
}

static void stage_transaction(pg_context *context, bool partial,
	const pg_hogg_transaction_id *id = &transaction_id)
{
	pg_hogg_record record = transaction_record();
	pg_hogg_edit edit = {PG_HOGG_ADD, 0, &record};
	pg_hogg_batch *batch = NULL;
	pg_hogg_batch_progress progress = {};
	pg_writer *writer = NULL;
	size_t bytes;

	ASSERT_EQ(PG_OK, pg_hogg_batch_open_session(context, "archive.hogg",
		PG_CHECKSUM_LOGICAL, &edit, 1, id, &batch,
		&progress, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_batch_open_writer(batch, &writer, NULL));
	if (partial) {
		ASSERT_EQ(PG_OK, pg_writer_write(writer, "a", 1, &bytes, NULL));
		ASSERT_EQ(1u, bytes);
		ASSERT_EQ(PG_OK, pg_hogg_batch_checkpoint(batch, NULL));
	} else {
		const char entry_data[] = "abc";
		const size_t length = sizeof(entry_data) - 1;

		ASSERT_LE(progress.partial_bytes, length);
		const size_t offset = (size_t)progress.partial_bytes;
		const char *suffix = entry_data + offset;
		const size_t remaining = length - offset;

		ASSERT_EQ(PG_OK, pg_writer_write(writer, suffix, remaining,
			&bytes, NULL));
		ASSERT_EQ(remaining, bytes);
		ASSERT_EQ(PG_OK, pg_writer_finish(writer, NULL));
	}
	ASSERT_EQ(PG_OK, pg_writer_close(&writer, NULL));
	if (!partial) {
		ASSERT_EQ(PG_OK, pg_hogg_batch_prepare(batch, id, NULL));
	}
	ASSERT_EQ(PG_OK, pg_hogg_batch_close(&batch, NULL));
}

TEST_F(ApiHoggTransaction, InspectsAndAppliesTransaction)
{
	pg_context *context = NULL;
	pg_hogg_transaction_info info = {};
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_transaction_archive(context));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_ABSENT, info.state);
	EXPECT_EQ(0u, info.progress.completed);
	EXPECT_EQ(0u, info.progress.partial_bytes);
	EXPECT_EQ(0, info.unchanged_since_checkpoint);
	EXPECT_EQ(PG_NOT_FOUND, pg_hogg_transaction_discard(context,
		"archive.hogg", &transaction_id, NULL));
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, true));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, info.state);
	EXPECT_EQ(0u, info.progress.completed);
	EXPECT_EQ(1u, info.progress.partial_bytes);
#ifdef __linux__
	EXPECT_EQ(1, info.unchanged_since_checkpoint);
	const auto timestamp = std::filesystem::last_write_time("archive.hogg");

	std::filesystem::last_write_time("archive.hogg",
		timestamp - std::chrono::seconds(2));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_STAGING, info.state);
	EXPECT_EQ(0, info.unchanged_since_checkpoint);
	EXPECT_EQ(1u, info.progress.partial_bytes);
#endif
	EXPECT_EQ(PG_BUSY, pg_hogg_transaction_apply(context, "archive.hogg",
		&transaction_id, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_discard(context,
		"archive.hogg", &foreign_id, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_inspect(context,
		"archive.hogg", &foreign_id, &info, NULL));
	EXPECT_EQ(0u, info.state);
	EXPECT_EQ(0u, info.progress.partial_bytes);
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, false));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_PREPARED, info.state);
	EXPECT_EQ(0u, info.progress.completed);
	EXPECT_EQ(0u, info.progress.partial_bytes);
	EXPECT_EQ(0, info.unchanged_since_checkpoint);
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_apply(context,
		"archive.hogg", &foreign_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "archive.hogg",
		&transaction_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_ABSENT, info.state);
	pg_source *source = NULL;
	char entry_data[3];
	size_t bytes;

	ASSERT_EQ(PG_OK, pg_source_open(context, "archive.hogg", NULL,
		&source, NULL));
	ASSERT_EQ(PG_OK, pg_source_read_all(source, "added", entry_data,
		sizeof(entry_data), &bytes, NULL));
	EXPECT_EQ(sizeof(entry_data), bytes);
	EXPECT_EQ(0, memcmp(entry_data, "abc", bytes));
	ASSERT_EQ(PG_OK, pg_source_close(&source, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggTransaction, DiscardsStagingOrPreparedTransaction)
{
	pg_context *context = NULL;
	pg_hogg_transaction_info info = {};
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_transaction_archive(context));
	const auto before = std::filesystem::file_size("archive.hogg");

	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, true));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, "archive.hogg",
		&transaction_id, NULL));
	EXPECT_EQ(before, std::filesystem::file_size("archive.hogg"));
	EXPECT_EQ(0, expect_absent("archive.hogg.piggle-batch"));

	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, true, &second_id));
	/* A crash before retiring the checkpoint can leave both records. */
	std::filesystem::copy_file("archive.hogg.piggle-batch", "checkpoint");
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, false, &second_id));
	std::filesystem::rename("checkpoint", "archive.hogg.piggle-batch");
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&second_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_PREPARED, info.state);
	EXPECT_TRUE(std::filesystem::exists("archive.hogg.piggle-batch"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, "archive.hogg",
		&second_id, NULL));
	EXPECT_EQ(before, std::filesystem::file_size("archive.hogg"));
	EXPECT_EQ(0, expect_absent("archive.hogg.piggle-batch"));
	EXPECT_EQ(0, expect_absent("archive.hogg.piggle-prepared"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&second_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_ABSENT, info.state);
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggTransaction, SelectedTransactionCannotBeDiscarded)
{
	pg_context *context = NULL;
	pg_hogg_transaction_info info = {};
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_transaction_archive(context));
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, false));
#ifdef __linux__
	std::filesystem::create_hard_link("archive.hogg.piggle-prepared",
		"archive.hogg.piggle-redo");
#else
	std::filesystem::rename("archive.hogg.piggle-prepared",
		"archive.hogg.piggle-redo");
#endif
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_SELECTED, info.state);
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_inspect(context,
		"archive.hogg", &foreign_id, &info, NULL));
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_hogg_transaction_discard(context,
		"archive.hogg", &transaction_id, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "archive.hogg",
		&transaction_id, NULL));
	EXPECT_EQ(0, expect_absent("archive.hogg.piggle-prepared"));
	EXPECT_EQ(0, expect_absent("archive.hogg.piggle-redo"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&transaction_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_ABSENT, info.state);
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggTransaction, DiscardPreservesForeignCheckpoint)
{
	pg_context *context = NULL;
	pg_hogg_transaction_info info = {};
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_transaction_archive(context));
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, true));
	std::filesystem::copy_file("archive.hogg.piggle-batch", "checkpoint");
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, "archive.hogg",
		&transaction_id, NULL));
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, false, &second_id));
	std::filesystem::rename("checkpoint", "archive.hogg.piggle-batch");
	const auto size = std::filesystem::file_size("archive.hogg");

	ASSERT_EQ(PG_OK, pg_hogg_transaction_inspect(context, "archive.hogg",
		&second_id, &info, NULL));
	EXPECT_EQ(PG_HOGG_TRANSACTION_PREPARED, info.state);
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_inspect(context,
		"archive.hogg", &transaction_id, &info, NULL));
	EXPECT_EQ(PG_CONFLICT, pg_hogg_transaction_discard(context,
		"archive.hogg", &second_id, NULL));
	EXPECT_EQ(size, std::filesystem::file_size("archive.hogg"));
	EXPECT_TRUE(std::filesystem::exists("archive.hogg.piggle-batch"));
	EXPECT_TRUE(std::filesystem::exists("archive.hogg.piggle-prepared"));
	ASSERT_TRUE(std::filesystem::remove("archive.hogg.piggle-batch"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_discard(context, "archive.hogg",
		&second_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}

TEST_F(ApiHoggTransaction, MalformedRecordDoesNotFallBackToOtherState)
{
	pg_context *context = NULL;
	pg_hogg_transaction_info info = {};
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_NO_FATAL_FAILURE(seed_transaction_archive(context));
	ASSERT_NO_FATAL_FAILURE(stage_transaction(context, false));
	const auto size = std::filesystem::file_size("archive.hogg");

	ASSERT_EQ(0, put_bytes("archive.hogg.piggle-redo", "bad", 3));
	EXPECT_EQ(PG_CORRUPT, pg_hogg_transaction_inspect(context,
		"archive.hogg", &transaction_id, &info, NULL));
	EXPECT_EQ(0u, info.state);
	EXPECT_EQ(0u, info.progress.completed);
	EXPECT_EQ(PG_CORRUPT, pg_hogg_transaction_discard(context,
		"archive.hogg", &transaction_id, NULL));
	EXPECT_EQ(size, std::filesystem::file_size("archive.hogg"));
	EXPECT_TRUE(std::filesystem::exists("archive.hogg.piggle-prepared"));
	EXPECT_EQ(0, expect_bytes("archive.hogg.piggle-redo", "bad", 3));
	ASSERT_TRUE(std::filesystem::remove("archive.hogg.piggle-redo"));
	ASSERT_EQ(PG_OK, pg_hogg_transaction_apply(context, "archive.hogg",
		&transaction_id, NULL));
	ASSERT_EQ(PG_OK, pg_context_close(&context, NULL));
}
}

#ifdef __linux__
namespace
{
using ApiHoggRedoBatch = piggle_test::ContractTest;

static void check_batch_content(pg_context *context, const char *path)
{
	pg_source *source = NULL;
	pg_file *file = NULL;
	char entry_data[3];
	size_t bytes;

	ASSERT_EQ(PG_OK, pg_source_open(context, path, NULL, &source, NULL));
	ASSERT_EQ(PG_OK, pg_source_read_all(source, "keep", entry_data,
		sizeof(entry_data), &bytes, NULL));
	EXPECT_EQ(sizeof(entry_data), bytes);
	EXPECT_EQ(0, memcmp(entry_data, "new", sizeof(entry_data)));
	EXPECT_EQ(PG_NOT_FOUND, pg_source_find(source, "drop", &file, NULL));
	EXPECT_EQ(PG_OK, pg_source_close(&source, NULL));
}

TEST_F(ApiHoggRedoBatch, RecoversWholeSelectedBatchThroughPublicApi)
{
	pg_context *context = NULL;
	pg_archive_builder *builder = NULL;
	ASSERT_EQ(PG_OK, pg_context_open(&context, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_create(context, "batch.hogg",
		PG_HOGG10, 0, &builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "keep", "old",
		3, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_write_all(builder, "drop", "old",
		3, NULL, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_finish(builder, NULL));
	ASSERT_EQ(PG_OK, pg_archive_builder_close(&builder, NULL));
	pid_t child = fork();

	ASSERT_GE(child, 0);
	if (!child) {
		pg_hogg_record record = {};
		pg_hogg_batch *batch = NULL;
		pg_writer *writer = NULL;
		size_t bytes;

		record.file[8] = 3;
		memcpy(record.file + 16, "\x22\xaf\x64\x5d", 4);
		record.file[24] = 0xfe;
		record.file[25] = 0xff;
		memset(record.ea + 4, 0xff, 4);
		record.has_ea = 1;
		record.name = "keep";
		pg_hogg_edit edits[] = {{PG_HOGG_REPLACE, 0, &record},
			{PG_HOGG_REMOVE, 1, NULL}};

		if (pg_hogg_batch_begin(context, "batch.hogg",
				PG_CHECKSUM_LOGICAL, edits, ARRAY_SIZE(edits),
				&batch, NULL) != PG_OK ||
			pg_hogg_batch_open_writer(batch, &writer, NULL) !=
				PG_OK ||
			pg_writer_write(writer, "new", 3, &bytes, NULL) !=
				PG_OK || bytes != 3 ||
			pg_writer_finish(writer, NULL) != PG_OK ||
			pg_writer_close(&writer, NULL) != PG_OK)
			_exit(1);
		pg_test_journal_fault(20);
		pg_hogg_batch_commit(batch, NULL);
		_exit(3);
	}
	int child_status;

	ASSERT_EQ(child, waitpid(child, &child_status, 0));
	ASSERT_TRUE(WIFEXITED(child_status));
	ASSERT_EQ(0, WEXITSTATUS(child_status));
	pg_source *source = NULL;

	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context, "batch.hogg",
		NULL, &source, NULL));
	ASSERT_EQ(nullptr, source);
	pg_hogg_scan *scan = NULL;
	char entry_data[3];
	size_t bytes;

	ASSERT_EQ(PG_OK, pg_hogg_scan_open(context, "batch.hogg",
		PG_CHECKSUM_LOGICAL, &scan, NULL));
	ASSERT_EQ(PG_OK, pg_hogg_scan_read_stored(scan, PG_HOGG_CURRENT, 0, 0,
		entry_data, sizeof(entry_data), &bytes, NULL));
	EXPECT_EQ(sizeof(entry_data), bytes);
	EXPECT_EQ(0, memcmp(entry_data, "old", sizeof(entry_data)));
	ASSERT_EQ(PG_OK, pg_hogg_scan_read_stored(scan, PG_HOGG_REDO, 0, 0,
		entry_data, sizeof(entry_data), &bytes, NULL));
	EXPECT_EQ(sizeof(entry_data), bytes);
	EXPECT_EQ(0, memcmp(entry_data, "new", sizeof(entry_data)));
	EXPECT_EQ(PG_OK, pg_hogg_scan_close(&scan, NULL));
	pg_hogg_report report;

	ASSERT_EQ(PG_OK, pg_hogg_salvage(context, "batch.hogg", "saved.hogg",
		PG_CHECKSUM_LOGICAL, NULL, NULL, &report, NULL));
	EXPECT_EQ(PG_OK, report.redo_status);
	ASSERT_NO_FATAL_FAILURE(check_batch_content(context, "saved.hogg"));
	EXPECT_EQ(PG_RECOVERY_REQUIRED, pg_source_open(context, "batch.hogg",
		NULL, &source, NULL));
	ASSERT_EQ(nullptr, source);
	ASSERT_EQ(PG_OK, pg_source_recover(context, "batch.hogg", NULL));
	ASSERT_NO_FATAL_FAILURE(check_batch_content(context, "batch.hogg"));
	EXPECT_EQ(PG_OK, pg_context_close(&context, NULL));
}
}
#endif
