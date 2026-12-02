// `ymh workspace log`: the sanctioned read of `<workspace>/.ymh/host.log`.
// The shell guard keeps `.ymh` closed to commands, so a crash/spin diagnosis
// must go through this CLI command.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "test_support.hpp"

#include "ymh/registry/workspace_cli.hpp"

namespace {

namespace fs = std::filesystem;

void write_host_log(const fs::path& root, const std::string& contents) {
    fs::create_directories(root / ".ymh");
    std::ofstream out{root / ".ymh" / "host.log"};
    out << contents;
}

} // namespace

TEST(WorkspaceLog, PrintsTheRequestedTail) {
    ymh_test::TempWorkspace workspace;
    write_host_log(workspace.root, "line 1\nline 2\nline 3\nline 4\nline 5\n");

    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(ymh::run_workspace_log({"log", workspace.root.string()}, 2, out, err), 0);
    EXPECT_EQ(out.str(), "line 4\nline 5\n");
    EXPECT_TRUE(err.str().empty());
}

TEST(WorkspaceLog, ZeroLinesPrintsEverything) {
    ymh_test::TempWorkspace workspace;
    write_host_log(workspace.root, "one\ntwo\nthree\n");

    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(ymh::run_workspace_log({"log", workspace.root.string()}, 0, out, err), 0);
    EXPECT_EQ(out.str(), "one\ntwo\nthree\n");
}

TEST(WorkspaceLog, MissingLogIsAnError) {
    ymh_test::TempWorkspace workspace;

    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(ymh::run_workspace_log({"log", workspace.root.string()}, 10, out, err), 1);
    EXPECT_TRUE(out.str().empty());
    EXPECT_NE(err.str().find("host log not found"), std::string::npos);
}
