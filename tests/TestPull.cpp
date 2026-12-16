#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "common/Hash.hpp"
#include "domain/Types.hpp"
#include "infrastructure/download/PullComparison.hpp"
#include "infrastructure/download/SafePull.hpp"

namespace {
namespace fs = std::filesystem;
using utx::app::domain::DeployTarget;
using utx::app::domain::TargetKind;
using utx::app::infrastructure::download::PullAction;
using utx::app::infrastructure::download::classify_pull_target;
using utx::app::infrastructure::download::read_local_file_nofollow;

struct TempProject : testing::Test {
    fs::path root = fs::temp_directory_path() / ("utx-pull-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    void SetUp() override { fs::create_directories(root); }
    void TearDown() override { std::error_code ec; fs::remove_all(root, ec); }
};

std::expected<std::optional<std::string>, std::string> present(std::string bytes) {
    return std::optional<std::string>(std::move(bytes));
}

TEST(PullComparison, EqualBytesAreUpToDateEvenWhenStaged) {
    const std::string bytes = "same";
    const DeployTarget t{.path="file.txt", .chain="chain", .kind=TargetKind::Graph,
        .last_synced_hash=utx::common::md5_hex(bytes)};
    EXPECT_EQ(classify_pull_target(t, t, false, present(bytes), bytes).action,
              PullAction::UpToDate);
    EXPECT_EQ(classify_pull_target(t, t, true, present(bytes), bytes).action,
              PullAction::UpToDate);
}

TEST(PullComparison, ChangesFromRemoteCanUpdateOnlyCleanUnstagedFile) {
    const std::string last = "before";
    const DeployTarget t{.path="file.txt", .chain="chain", .kind=TargetKind::Graph,
        .last_synced_hash=utx::common::md5_hex(last)};
    EXPECT_EQ(classify_pull_target(t, t, false, present(last), "after").action,
              PullAction::Update);
    EXPECT_EQ(classify_pull_target(t, t, true, present(last), "after").action,
              PullAction::Conflict);
    EXPECT_EQ(classify_pull_target(t, t, false, present("edited"), "after").action,
              PullAction::Conflict);
}

TEST(PullComparison, NeverOverwritesUnknownOrDivergentLocalFiles) {
    const DeployTarget remote{.path="new.txt", .chain="chain", .kind=TargetKind::Graph};
    const DeployTarget local{.path="new.txt", .chain="other", .kind=TargetKind::Graph,
        .last_synced_hash=utx::common::md5_hex("local")};
    const DeployTarget no_baseline{.path="new.txt", .chain="chain", .kind=TargetKind::Graph};
    EXPECT_EQ(classify_pull_target(std::nullopt, remote, false, present("local"), "remote").action,
              PullAction::Conflict);
    EXPECT_EQ(classify_pull_target(local, remote, false, present("local"), "remote").action,
              PullAction::Conflict);
    EXPECT_EQ(classify_pull_target(no_baseline, remote, false, present("local"), "remote").action,
              PullAction::Conflict);
}

TEST(PullComparison, MissingPathsRestoreUnlessStagedForDeletion) {
    const DeployTarget remote{.path="file.txt", .chain="chain", .kind=TargetKind::Graph};
    const std::expected<std::optional<std::string>, std::string> missing =
        std::optional<std::string>{};
    EXPECT_EQ(classify_pull_target(std::nullopt, remote, false, missing, "bytes").action,
              PullAction::Restore);
    EXPECT_EQ(classify_pull_target(remote, remote, false, missing, "bytes").action,
              PullAction::Restore);
    EXPECT_EQ(classify_pull_target(remote, remote, true, missing, "bytes").action,
              PullAction::Conflict);
}

TEST(PullComparison, FilesystemErrorsFailClosed) {
    const DeployTarget t{.path="file.txt", .chain="chain", .kind=TargetKind::Graph};
    const std::expected<std::optional<std::string>, std::string> unsafe =
        std::unexpected("symlink");
    EXPECT_EQ(classify_pull_target(t, t, false, unsafe, "bytes").action,
              PullAction::Error);
}

TEST_F(TempProject, SafeReaderDistinguishesMissingRegularAndSymlinks) {
    std::ofstream(root / "file") << "hello";
    const auto normal = read_local_file_nofollow(root, "file");
    ASSERT_TRUE(normal.has_value());
    ASSERT_TRUE(normal->has_value());
    EXPECT_EQ(**normal, "hello");

    const auto missing = read_local_file_nofollow(root, "missing");
    ASSERT_TRUE(missing.has_value());
    EXPECT_FALSE(missing->has_value());

    fs::create_symlink(root / "file", root / "link");
    const auto link = read_local_file_nofollow(root, "link");
    EXPECT_FALSE(link.has_value());

    fs::create_directories(root / "sub");
    fs::create_symlink(root / "sub", root / "linked-dir");
    EXPECT_FALSE(read_local_file_nofollow(root, "linked-dir/child"));
    EXPECT_FALSE(read_local_file_nofollow(root, "../escape"));
    EXPECT_FALSE(read_local_file_nofollow(root, ".utx/config.json"));
}


TEST_F(TempProject, AtomicRestoreCreatesOnlyMissingFiles) {
    ASSERT_TRUE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, "nested/page.txt", std::nullopt, "new"));
    std::ifstream in(root / "nested/page.txt");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "new");
    EXPECT_FALSE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, "nested/page.txt", std::nullopt, "overwrite"));
    std::ifstream again(root / "nested/page.txt");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(again), {}), "new");
}

TEST_F(TempProject, AtomicUpdateRequiresExactOldBytesAndRejectsSymlinks) {
    std::ofstream(root / "file") << "before";
    ASSERT_TRUE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, "file", std::optional<std::string>{"before"}, "after"));
    std::ifstream in(root / "file");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "after");
    EXPECT_FALSE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, "file", std::optional<std::string>{"before"}, "clobber"));
    fs::create_symlink(root / "file", root / "link");
    EXPECT_FALSE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, "link", std::optional<std::string>{"after"}, "clobber"));
    std::ifstream after(root / "file");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), "after");
}

TEST_F(TempProject, AtomicUpdateAcceptsLocalManifestButNeverPrivateConfig) {
    std::ofstream(root / ".utx.deploy.json") << "original";
    ASSERT_TRUE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, ".utx.deploy.json", std::optional<std::string>{"original"}, "updated"));
    EXPECT_FALSE(utx::app::infrastructure::download::install_pulled_file_if_unchanged(
        root, ".utx/config.json", std::nullopt, "secret"));
    std::ifstream in(root / ".utx.deploy.json");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "updated");
}

} // namespace
