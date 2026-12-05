#include "catch.hpp"

#include "http/http_test_helper.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "test_helpers.hpp"

namespace duckdb {

namespace {

static idx_t CountMethodRequests(const vector<MockS3RequestObservation> &observations, const string &method) {
	idx_t count = 0;
	for (auto &observation : observations) {
		if (observation.method == method) {
			count++;
		}
	}
	return count;
}

static idx_t CountFullGets(const vector<MockS3RequestObservation> &observations) {
	idx_t count = 0;
	for (auto &observation : observations) {
		if (observation.method == "GET" && observation.range.empty()) {
			count++;
		}
	}
	return count;
}

static void Configure(DuckDB &db, Connection &con, const string &client_implementation) {
	HTTPTestHelper::Configure(db, con, 0, client_implementation);
	// Pin the plain httpfs handles; the external file cache layers its own request pattern on top
	HTTPTestHelper::RequireQueryOk(con, "SET enable_external_file_cache=false");
}

//! A whole-object sequential consumption through the FileSystem API, the way read_blob reads a file:
//! ask for the size, then read everything from offset zero
static string ConsumeWholeObject(Connection &con, FileHandle &handle) {
	auto size = NumericCast<idx_t>(handle.GetFileSize());
	string result;
	while (true) {
		auto chunk = HTTPTestHelper::ReadSequential(con, handle, size == 0 ? 65536 : size);
		if (chunk.empty()) {
			break;
		}
		result += chunk;
	}
	return result;
}

static void RunWholeObjectSingleRequest(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ConsumeWholeObject(con, *handle) == expected_data);
	REQUIRE(handle->GetFileSize() == 8192);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	REQUIRE(observations[0].method == "GET");
	REQUIRE(observations[0].range.empty());
	REQUIRE(observations[0].status == 200);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunSequentialReadInitializesMetadata(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	handle->Seek(1024);
	REQUIRE(HTTPTestHelper::ReadSequential(con, *handle, 19) == expected_data.substr(1024, 19));
	// The size came from the range response; asking for it costs no further request
	REQUIRE(handle->GetFileSize() == 8192);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=1024-1042") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunSequentialOverReadStopsAtEOF(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(100);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	// Asking past the unknown end returns the object and the next read reports EOF
	REQUIRE(HTTPTestHelper::ReadSequential(con, *handle, 65536) == expected_data);
	REQUIRE(HTTPTestHelper::ReadSequential(con, *handle, 65536).empty());
	REQUIRE(handle->GetFileSize() == 100);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-65535") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunSequentialReadPastEOFReturnsEmpty(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(100);
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	// The first contact is a read past the end: the 416's Content-Range names the size
	handle->Seek(4096);
	REQUIRE(HTTPTestHelper::ReadSequential(con, *handle, 64).empty());
	REQUIRE(handle->GetFileSize() == 100);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	REQUIRE(observations[0].status == 416);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunPositionalReadInitializesMetadata(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_DIRECT_IO);
	auto outcome = HTTPTestHelper::TryReadHandle(con, *handle, 2048, 64);
	INFO(outcome.error);
	REQUIRE_FALSE(outcome.failed);
	REQUIRE(outcome.data == expected_data.substr(2048, 64));
	REQUIRE(handle->GetFileSize() == 8192);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=2048-2111") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunMetadataDemandWithoutFallbackUsesHead(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "SET auto_fallback_to_full_download=false");
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	REQUIRE(handle->GetFileSize() == 8192);
	REQUIRE(HTTPTestHelper::ReadSequential(con, *handle, 13) == expected_data.substr(0, 13));

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 2);
	REQUIRE(observations[0].method == "HEAD");
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-12") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunRandomAccessReaderKeepsOpeningProbe(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	// Random-access readers declare themselves (parquet sets BY_READER request sizing)
	auto flags = FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_DIRECT_IO;
	flags.SetRequestSizing(RequestSizing::BY_READER);
	auto handle = fs.OpenFile(server.HTTPPath(), flags);
	REQUIRE(handle->GetFileSize() == 8192);
	auto outcome = HTTPTestHelper::TryReadHandle(con, *handle, 8192 - 64, 64);
	INFO(outcome.error);
	REQUIRE_FALSE(outcome.failed);
	REQUIRE(outcome.data == expected_data.substr(8192 - 64, 64));

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 2);
	REQUIRE(observations[0].method == "HEAD");
	REQUIRE(observations[0].status == 200);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=8128-8191") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunGetOnlyPresignedStyleObject(const string &client_implementation) {
	// A URL presigned for GET answers HEAD with 403 on real S3
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	config.metadata.head_status = 403;
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ConsumeWholeObject(con, *handle) == expected_data);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(CountMethodRequests(observations, "HEAD") == 0);
	REQUIRE(observations.size() == 1);
	REQUIRE(observations[0].method == "GET");
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunRandomAccessReaderOnHeadRejectingServer(const string &client_implementation, int head_status) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	config.metadata.head_status = head_status;
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto flags = FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_DIRECT_IO;
	flags.SetRequestSizing(RequestSizing::BY_READER);
	auto handle = fs.OpenFile(server.HTTPPath(), flags);
	// The rejected HEAD falls back to a ranged probe that provides the metadata
	REQUIRE(handle->GetFileSize() == 8192);
	auto outcome = HTTPTestHelper::TryReadHandle(con, *handle, 1024, 64);
	INFO(outcome.error);
	REQUIRE_FALSE(outcome.failed);
	REQUIRE(outcome.data == expected_data.substr(1024, 64));

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(HTTPTestHelper::CountRequests(observations, "HEAD", head_status) == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-1") == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=1024-1087") == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunReadBlobOverHTTP(const string &client_implementation, int head_status) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	config.metadata.head_status = head_status;
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);

	auto result =
	    con.Query(StringUtil::Format("SELECT content::VARCHAR, size FROM read_blob('%s')", server.HTTPPath()));
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<string>() == expected_data);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 8192);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	// The object's bytes travel once: a single range GET covering the whole object. The HEAD
	// before it comes from the external-file-cache wrapper, which probes Stats at open; it
	// disappears once that wrapper forwards the caller's sequential intent.
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-8191") == 1);
	REQUIRE(CountFullGets(observations) == 0);
	REQUIRE(CountMethodRequests(observations, "HEAD") <= 1);
}

static void RunReadTextOverHTTP(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(8192);
	auto expected_data = config.object.data;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);

	auto result = con.Query(StringUtil::Format("SELECT content FROM read_text('%s')", server.HTTPPath()));
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<string>() == expected_data);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-8191") == 1);
	REQUIRE(CountFullGets(observations) == 0);
	REQUIRE(CountMethodRequests(observations, "HEAD") <= 1);
}

static void RunReadParquetKeepsRangeReads(const string &client_implementation) {
	// Build a small parquet file and serve its bytes over HTTP
	auto parquet_path = TestCreatePath("head_skip_test.parquet");
	string parquet_bytes;
	{
		DuckDB db(nullptr);
		Connection con(db);
		auto &fs = FileSystem::GetFileSystem(*con.context);
		auto separator = parquet_path.find_last_of("/\\");
		if (separator != string::npos) {
			auto parquet_dir = parquet_path.substr(0, separator);
			if (!fs.DirectoryExists(parquet_dir)) {
				fs.CreateDirectoriesRecursive(parquet_dir);
			}
		}
		HTTPTestHelper::RequireQueryOk(
		    con, StringUtil::Format("COPY (SELECT range AS i FROM range(1000)) TO '%s' (FORMAT parquet)", parquet_path));
		auto handle = fs.OpenFile(parquet_path, FileFlags::FILE_FLAGS_READ);
		parquet_bytes.resize(NumericCast<idx_t>(handle->GetFileSize()));
		handle->Read(QueryContext(*con.context), &parquet_bytes[0], parquet_bytes.size(), 0);
	}

	MockS3ServerConfig config;
	config.object.key = "object.parquet";
	config.object.data = parquet_bytes;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);

	auto result = con.Query(StringUtil::Format("SELECT count(*), sum(i) FROM read_parquet('%s')", server.HTTPPath()));
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1000);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 499500);

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	// The parquet reader keeps its opening probe and ranged reads: no whole-object download
	REQUIRE_FALSE(observations.empty());
	REQUIRE(observations[0].method == "HEAD");
	REQUIRE(CountFullGets(observations) == 0);
	REQUIRE(HTTPTestHelper::CountRangeRequests(observations, 206) >= 1);
}

static void RunFileExistsProbes(const string &client_implementation) {
	MockS3ServerConfig config;
	config.object.data = HTTPTestHelper::CreateObjectData(128);
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	Configure(db, con, client_implementation);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto &fs = FileSystem::GetFileSystem(*con.context);
	REQUIRE(fs.FileExists(server.HTTPPath()));
	REQUIRE_FALSE(fs.FileExists(server.Endpoint() + "/refresh-bucket/no-such-object.bin"));

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	// Existence checks answer from the probe without downloading the object
	REQUIRE(CountFullGets(observations) == 0);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

} // namespace

TEST_CASE("HTTP whole-object reads skip the HEAD request", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client << " size then read to EOF is one GET") {
			RunWholeObjectSingleRequest(client);
		}
		DYNAMIC_SECTION(client << " sequential read initializes metadata") {
			RunSequentialReadInitializesMetadata(client);
		}
		DYNAMIC_SECTION(client << " over-long sequential read stops at EOF") {
			RunSequentialOverReadStopsAtEOF(client);
		}
		DYNAMIC_SECTION(client << " sequential read past EOF returns empty") {
			RunSequentialReadPastEOFReturnsEmpty(client);
		}
		DYNAMIC_SECTION(client << " positional read initializes metadata") {
			RunPositionalReadInitializesMetadata(client);
		}
		DYNAMIC_SECTION(client << " metadata demand without full-download fallback uses HEAD") {
			RunMetadataDemandWithoutFallbackUsesHead(client);
		}
	}
}

TEST_CASE("HTTP random-access readers keep their opening probe", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client) {
			RunRandomAccessReaderKeepsOpeningProbe(client);
		}
	}
}

TEST_CASE("GET-only presigned-style URLs never see a HEAD on the sequential path", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client) {
			RunGetOnlyPresignedStyleObject(client);
		}
	}
}

TEST_CASE("HEAD-rejecting servers fall back to a ranged probe for random-access readers",
          "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client << " 403") {
			RunRandomAccessReaderOnHeadRejectingServer(client, 403);
		}
		DYNAMIC_SECTION(client << " 405") {
			RunRandomAccessReaderOnHeadRejectingServer(client, 405);
		}
		DYNAMIC_SECTION(client << " 501") {
			RunRandomAccessReaderOnHeadRejectingServer(client, 501);
		}
	}
}

TEST_CASE("read_blob and read_text work over HTTP with minimal requests", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client << " read_blob") {
			RunReadBlobOverHTTP(client, 0);
		}
		DYNAMIC_SECTION(client << " read_blob GET-only object") {
			RunReadBlobOverHTTP(client, 403);
		}
		DYNAMIC_SECTION(client << " read_text") {
			RunReadTextOverHTTP(client);
		}
	}
}

TEST_CASE("read_parquet over HTTP keeps its probe and ranged reads", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client) {
			RunReadParquetKeepsRangeReads(client);
		}
	}
}

TEST_CASE("FileExists over HTTP stays a metadata probe", "[httpfs][head-skip]") {
	for (auto &client : {"curl", "httplib"}) {
		DYNAMIC_SECTION(client) {
			RunFileExistsProbes(client);
		}
	}
}

} // namespace duckdb
