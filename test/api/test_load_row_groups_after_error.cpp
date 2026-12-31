#include "catch.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "test_helpers.hpp"

#include <atomic>

using namespace duckdb;

namespace {

//! Serves failing-read://<name> from a local file and fails one read
class FailingReadFileSystem : public LocalFileSystem {
public:
	FailingReadFileSystem() : local_prefix(TestCreatePath("failing_read_")) {
	}

	static const string &Prefix() {
		static const string prefix = "failing-read://";
		return prefix;
	}

	string MapPath(const string &path) const {
		return StringUtil::StartsWith(path, Prefix()) ? local_prefix + path.substr(Prefix().size()) : path;
	}

	string GetName() const override {
		return "FailingReadFileSystem";
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, Prefix());
	}

	bool FileExists(Context &context, const string &path) override {
		return LocalFileSystem::FileExists(context, MapPath(path));
	}

	void MoveFile(Context &context, const string &source, const string &target) override {
		LocalFileSystem::MoveFile(context, MapPath(source), MapPath(target));
	}

	void RemoveFile(Context &context, const string &path) override {
		LocalFileSystem::RemoveFile(context, MapPath(path));
	}

	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		return LocalFileSystem::OpenFile(context, MapPath(path), flags);
	}

	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		if (remaining_reads > 0 && --remaining_reads == 0) {
			throw IOException("injected read failure");
		}
		LocalFileSystem::Read(handle, buffer, nr_bytes, location);
	}

	//! Fails the n-th read from now on
	void FailRead(idx_t n) {
		remaining_reads = n;
	}

private:
	const string local_prefix;
	std::atomic<idx_t> remaining_reads {0};
};

} // namespace

TEST_CASE("A table stays readable when a read fails while its row groups are loaded", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto failing_fs = make_uniq<FailingReadFileSystem>();
	auto &control = *failing_fs;
	db.GetFileSystem().RegisterSubSystem(std::move(failing_fs));

	// small blocks and many columns, so that the list of row groups spans several blocks
	string columns = "i";
	for (idx_t c = 0; c < 160; c++) {
		columns += ", i AS c" + to_string(c);
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + control.MapPath("failing-read://t.db") +
	                          "' AS s (BLOCK_SIZE 16384, ROW_GROUP_SIZE 2048)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.t AS SELECT " + columns + " FROM range(40960) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.other(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("DETACH s"));

	// the first reads load the row groups
	for (idx_t read = 1; read <= 10; read++) {
		REQUIRE_NO_FAIL(con.Query("ATTACH 'failing-read://t.db' AS s"));
		control.FailRead(read);
		auto result = con.Query("SELECT sum(i) FROM s.t");
		REQUIRE_FAIL(result);
		result = con.Query("SELECT count(*), sum(i) FROM s.t");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {40960}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(838840320)}));
		// this checkpoint keeps the metadata of the unchanged table, the next round reads it
		REQUIRE_NO_FAIL(con.Query("INSERT INTO s.other VALUES (1)"));
		REQUIRE_NO_FAIL(con.Query("DETACH s"));
	}
}
