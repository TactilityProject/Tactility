#include "doctest.h"

#include <Tactility/app/shell/Shell.h>

#include <tactility/concurrent/thread.h>
#include <tactility/filesystem/fs.h>
#include <tactility/paths.h>

extern "C" {
#include <Tactility/app/shell/shell/sh_port.h>
}

#include <cstdio>
#include <cstring>
#include <string>

extern "C" FILE** sh_stream(int fd);

TEST_CASE("shell: sessions don't share their state") {
    sh_state first;
    sh_state second;
    Shell::init(first);
    Shell::init(second);

    Shell::execute(first, "X=1; f() { X=called; }");
    Shell::execute(second, "X=2; f 2> /dev/null; exit 3");
    CHECK_EQ(strcmp(sh_get(&first, "X"), "1"), 0);
    CHECK_EQ(strcmp(sh_get(&second, "X"), "2"), 0);
    CHECK_EQ(first.exiting, 0);
    CHECK_EQ(second.exiting, 1);
    CHECK_EQ(second.exit_code, 3);

    // The first one still works after the second one ended
    sh_state_free(&second);
    Shell::execute(first, "f");
    CHECK_EQ(strcmp(sh_get(&first, "X"), "called"), 0);
    sh_state_free(&first);
}

TEST_CASE("shell: scripts see the home directory of the session") {
    sh_state session;
    Shell::init(session);
    Shell::execute(session, "HOME=/somewhere");

    // Fails when HOME is different
    char name[] = "sh";
    char* arguments[] = { name };
    CHECK_EQ(Shell::runScriptSource("test \"$HOME\" = /somewhere", 1, arguments), 0);
    sh_state_free(&session);
}

TEST_CASE("shell: redirection only affects the shell's own thread") {
    char temp[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_temp_path(temp, sizeof(temp)), ERROR_NONE);
    directory_make(temp, true);
    const std::string path = std::string(temp) + "/redirected";
    FILE* const original = stdout;

    const sh_redir_rt item = { .fd = 1, .op = SH_RD_OUT, .path = path.c_str(), .dupfd = 0 };
    sh_redir_saved saved;
    REQUIRE_EQ(sh_redir_apply(&item, 1, &saved), 0);
    CHECK_NE(*sh_stream(1), original);
    CHECK_EQ(stdout, original);

    FILE* other = nullptr;
    Thread* thread = thread_alloc_full("other_shell", 4096, [](void* context) -> int32_t {
        *static_cast<FILE**>(context) = *sh_stream(1);
        return 0;
    }, &other, tskNO_AFFINITY);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    REQUIRE_EQ(thread_join(thread, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
    thread_free(thread);
    CHECK_EQ(other, original);

    sh_redir_restore(&saved);
    CHECK_EQ(*sh_stream(1), original);
    std::remove(path.c_str());
}
