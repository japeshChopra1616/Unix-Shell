// integration_tests.cpp - end-to-end tests for jsh.
//
// Every test runs the real jsh binary in a fresh temporary directory:
//
//  * Script tests feed commands on stdin through a pipe and compare stdout,
//    stderr and the exit code.
//  * Terminal tests start jsh on a pseudo-terminal (forkpty) so it runs in
//    interactive mode with job control, then type keys like Ctrl-Z and Ctrl-C.
//
// Build with -DJSH_SANITIZE=ON and every test also fails if AddressSanitizer
// or LeakSanitizer reports anything. File-descriptor leaks are checked by
// listing /proc/<pid>/fd from inside the shell.
//
// Usage: integration_tests <path-to-jsh> [name-filter]
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <iostream>
#include <poll.h>
#include <pty.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

std::string g_shell;  // absolute path of the jsh binary under test

// ---------------------------------------------------------------- helpers

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

void write_all(int fd, const std::string& data) {
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;  // the shell may have exited early (e.g. `exit 7`)
        done += static_cast<size_t>(n);
    }
}

// In a freshly forked child: close every fd above 2 that we may have inherited
// from whoever launched the tests (ctest does leave some open). The fd-leak
// tests can then blame jsh for any extra fd they see.
void close_inherited_fds() {
    for (int fd = 3; fd < 1024; ++fd) close(fd);
}

int ms_left(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    return left.count() > 0 ? static_cast<int>(left.count()) : 0;
}

// Collects failures for one test.
struct T {
    std::vector<std::string> failures;

    void eq(const std::string& what, const std::string& actual, const std::string& expected) {
        if (actual != expected)
            failures.push_back(what + ": expected [" + expected + "] got [" + actual + "]");
    }
    void eq(const std::string& what, int actual, int expected) {
        eq(what, std::to_string(actual), std::to_string(expected));
    }
    void has(const std::string& what, const std::string& text, const std::string& needle) {
        if (!contains(text, needle))
            failures.push_back(what + ": expected to contain [" + needle + "] in [" + text + "]");
    }
    void check(bool ok, const std::string& message) {
        if (!ok) failures.push_back(message);
    }
};

// Fails the test if a sanitizer complained.
void check_sanitizers(T& t, const std::string& output) {
    t.check(!contains(output, "Sanitizer"), "sanitizer report:\n" + output);
    t.check(!contains(output, "runtime error:"), "UBSan report:\n" + output);
}

// ---------------------------------------------------------------- script mode

struct Result {
    std::string out, err;
    int exit_code = -1;
};

// Runs jsh with `script` on stdin (or with extra args, e.g. -c).
Result run(T& t, const std::string& script, const std::vector<std::string>& args = {}) {
    int in[2], out[2], err[2];
    if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0 || pipe2(err, O_CLOEXEC) < 0) {
        std::perror("pipe2");
        std::exit(2);
    }
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(err[1], 2);
        close_inherited_fds();
        std::signal(SIGPIPE, SIG_DFL);  // the harness ignores SIGPIPE; don't pass that on
        std::vector<char*> argv{const_cast<char*>(g_shell.c_str())};
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    close(err[1]);
    write_all(in[1], script);  // scripts are small, so this can't fill the pipe and block
    close(in[1]);              // EOF tells jsh the script is over

    // Read stdout and stderr together so neither pipe can fill up and stall jsh.
    Result r;
    pollfd fds[2] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}};
    std::string* sinks[2] = {&r.out, &r.err};
    const auto deadline = Clock::now() + std::chrono::seconds(15);
    int open_count = 2;
    while (open_count > 0) {
        if (poll(fds, 2, ms_left(deadline)) <= 0) {
            t.failures.push_back("timed out waiting for jsh");
            kill(pid, SIGKILL);
            break;
        }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP))) continue;
            char buf[4096];
            const ssize_t n = read(fds[i].fd, buf, sizeof buf);
            if (n > 0) {
                sinks[i]->append(buf, static_cast<size_t>(n));
            } else {
                close(fds[i].fd);
                fds[i].fd = -1;
                --open_count;
            }
        }
    }
    for (auto& f : fds)
        if (f.fd >= 0) close(f.fd);
    int status = 0;
    waitpid(pid, &status, 0);
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    check_sanitizers(t, r.err);
    return r;
}

// ---------------------------------------------------------------- terminal mode

// jsh running on a pseudo-terminal, as if a person were typing into it.
class Terminal {
public:
    explicit Terminal(T& t) : t_(t) {
        pid_ = forkpty(&master_, nullptr, nullptr, nullptr);
        if (pid_ < 0) {
            std::perror("forkpty");
            std::exit(2);
        }
        if (pid_ == 0) {
            close_inherited_fds();
            std::signal(SIGPIPE, SIG_DFL);
            execl(g_shell.c_str(), g_shell.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        fcntl(master_, F_SETFD, FD_CLOEXEC);
    }
    ~Terminal() {
        if (pid_ > 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
        }
        close(master_);
    }

    void type(const std::string& keys) { write_all(master_, keys); }

    // Waits until `text` shows up on the screen after what earlier expect()s matched.
    bool expect(const std::string& text, int timeout_ms = 8000) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            const size_t at = screen_.find(text, cursor_);
            if (at != std::string::npos) {
                cursor_ = at + text.size();
                return true;
            }
            pollfd p{master_, POLLIN, 0};
            if (poll(&p, 1, ms_left(deadline)) <= 0 || !read_some()) {
                t_.failures.push_back("never saw [" + text + "]; screen was:\n" + screen_);
                return false;
            }
        }
    }

    // Types `exit`, waits for jsh to quit and returns its exit status.
    int quit() {
        type("exit\n");
        const auto deadline = Clock::now() + std::chrono::seconds(8);
        int status = 0;
        while (waitpid(pid_, &status, WNOHANG) == 0) {
            if (ms_left(deadline) == 0) {
                t_.failures.push_back("jsh did not exit");
                return -1;
            }
            pollfd p{master_, POLLIN, 0};
            if (poll(&p, 1, 50) > 0) read_some();
        }
        pid_ = -1;
        while (read_some()) {}  // drain anything printed at exit (e.g. a leak report)
        check_sanitizers(t_, screen_);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

private:
    bool read_some() {
        pollfd p{master_, POLLIN, 0};
        if (poll(&p, 1, 0) <= 0 && pid_ < 0) return false;
        char buf[4096];
        const ssize_t n = read(master_, buf, sizeof buf);
        if (n <= 0) return false;  // EIO once jsh has exited
        screen_.append(buf, static_cast<size_t>(n));
        return true;
    }

    T& t_;
    int master_ = -1;
    pid_t pid_ = -1;
    std::string screen_;
    size_t cursor_ = 0;
};

void pause_ms(int ms) { usleep(static_cast<useconds_t>(ms) * 1000); }

// ---------------------------------------------------------------- the tests

struct TestCase {
    const char* name;
    std::function<void(T&)> body;
};

const std::string kFds = "0\n1\n2\n3\n";  // what `ls /proc/self/fd` should print: stdio + ls's own dir fd

std::vector<TestCase> all_tests() {
    return {
        // ---- basics, quoting, expansion
        {"echo", [](T& t) {
            Result r = run(t, "echo hello world\n");
            t.eq("stdout", r.out, "hello world\n");
            t.eq("exit code", r.exit_code, 0);
        }},
        {"quoting", [](T& t) {
            Result r = run(t, "echo 'a  b' \"c  d\" e\\ f '' end\n");
            t.eq("stdout", r.out, "a  b c  d e f  end\n");
        }},
        {"variables", [](T& t) {
            Result r = run(t, "export FOO=bar\necho $FOO ${FOO}x \"[$FOO]\" '$FOO' $NOPE_UNSET.\nunset FOO\necho [$FOO]\n");
            t.eq("stdout", r.out, "bar barx [bar] $FOO .\n[]\n");
        }},
        {"exit_status_variable", [](T& t) {
            Result r = run(t, "false; echo $?; true; echo $?\n");
            t.eq("stdout", r.out, "1\n0\n");
        }},
        {"tilde_expands_to_home", [](T& t) {
            Result r = run(t, "export HOME=/tmp\necho ~ ~/x a~\n");
            t.eq("stdout", r.out, "/tmp /tmp/x a~\n");
        }},
        {"glob", [](T& t) {
            Result r = run(t, "touch b.txt a.txt c.log\necho *.txt\necho '*.txt'\necho *.none\n");
            t.eq("stdout", r.out, "a.txt b.txt\n*.txt\n*.none\n");
        }},
        {"comments_and_blank_lines", [](T& t) {
            Result r = run(t, "\n   \n# a comment\necho a # trailing comment\necho b#c\n");
            t.eq("stdout", r.out, "a\nb#c\n");
        }},
        {"command_not_found", [](T& t) {
            Result r = run(t, "no_such_command_xyz\necho $?\n");
            t.eq("stdout", r.out, "127\n");
            t.has("stderr", r.err, "no_such_command_xyz: command not found");
        }},
        {"dash_c_mode", [](T& t) {
            Result r = run(t, "", {"-c", "echo hi | tr a-z A-Z; exit 3"});
            t.eq("stdout", r.out, "HI\n");
            t.eq("exit code", r.exit_code, 3);
        }},
        {"exit_builtin_stops_script", [](T& t) {
            Result r = run(t, "echo before\nexit 7\necho after\n");
            t.eq("stdout", r.out, "before\n");
            t.eq("exit code", r.exit_code, 7);
        }},

        // ---- pipelines
        {"pipeline_two_stages", [](T& t) {
            Result r = run(t, "printf 'b\\na\\nc\\n' | sort\n");
            t.eq("stdout", r.out, "a\nb\nc\n");
        }},
        {"pipeline_many_stages", [](T& t) {
            Result r = run(t, "printf 'x\\ny\\nx\\nz\\nx\\n' | sort | uniq -c | sort -rn | head -n 1 | tr -s ' '\n");
            t.eq("stdout", r.out, " 3 x\n");
        }},
        {"pipeline_status_is_last_command", [](T& t) {
            Result r = run(t, "true | false\necho $?\nfalse | true\necho $?\n");
            t.eq("stdout", r.out, "1\n0\n");
        }},
        {"pipeline_large_data_no_deadlock", [](T& t) {
            Result r = run(t, "seq 1 200000 | cat | wc -l\n");
            t.eq("stdout", r.out, "200000\n");
        }},
        {"pipeline_early_reader_exit", [](T& t) {
            // `head` quits early; `yes` must die of SIGPIPE instead of running forever.
            Result r = run(t, "yes | head -n 2\necho $?\n");
            t.eq("stdout", r.out, "y\ny\n0\n");
        }},

        // ---- redirection
        {"redirect_output", [](T& t) {
            Result r = run(t, "echo hi > out.txt\ncat out.txt\n");
            t.eq("stdout", r.out, "hi\n");
        }},
        {"redirect_truncates", [](T& t) {
            Result r = run(t, "echo first > f\necho 2nd > f\ncat f\n");
            t.eq("stdout", r.out, "2nd\n");
        }},
        {"redirect_append", [](T& t) {
            Result r = run(t, "echo a > f\necho b >> f\necho c>>f\ncat f\n");
            t.eq("stdout", r.out, "a\nb\nc\n");
        }},
        {"redirect_input", [](T& t) {
            Result r = run(t, "echo zzz > f\ntr z y < f\n");
            t.eq("stdout", r.out, "yyy\n");
        }},
        {"redirect_with_pipeline", [](T& t) {
            Result r = run(t, "printf '3\\n1\\n2\\n' > nums\nsort < nums | head -n 1 > top\ncat top\n");
            t.eq("stdout", r.out, "1\n");
        }},
        {"redirect_missing_input_file", [](T& t) {
            Result r = run(t, "cat < does_not_exist\necho $?\n");
            t.eq("stdout", r.out, "1\n");
            t.has("stderr", r.err, "does_not_exist: No such file or directory");
        }},
        {"builtin_with_redirect_restores_stdout", [](T& t) {
            Result r = run(t, "help > help.txt\necho visible\ngrep -c Builtins help.txt\n");
            t.eq("stdout", r.out, "visible\n1\n");
        }},

        // ---- builtins
        {"cd_and_pwd", [](T& t) {
            Result r = run(t, "cd /\npwd\ncd /usr\necho $PWD\ncd -\npwd\n");
            t.eq("stdout", r.out, "/\n/usr\n/\n/\n");
        }},
        {"cd_errors", [](T& t) {
            Result r = run(t, "cd /no/such/dir\necho $?\n");
            t.eq("stdout", r.out, "1\n");
            t.has("stderr", r.err, "No such file or directory");
        }},
        {"builtin_inside_pipeline", [](T& t) {
            Result r = run(t, "help | grep -c fg\n");
            t.eq("stdout", r.out, "1\n");
        }},
        {"fg_without_job_control", [](T& t) {
            Result r = run(t, "fg\n");
            t.has("stderr", r.err, "no job control");
        }},

        // ---- syntax errors
        {"syntax_errors_are_reported_and_survived", [](T& t) {
            Result r = run(t, "| ls\nls |\necho >\necho 'open\necho \"open\necho ok $?\n");
            t.eq("stdout", r.out, "ok 2\n");
            t.has("stderr", r.err, "unexpected token '|'");
            t.has("stderr", r.err, "unexpected token 'newline'");
            t.has("stderr", r.err, "unterminated single quote");
            t.has("stderr", r.err, "unterminated double quote");
        }},

        // ---- background jobs, reaping, signals
        {"background_job_does_not_block", [](T& t) {
            const auto start = Clock::now();
            Result r = run(t, "sleep 0.5 &\njobs\nwait\njobs\necho end\n");
            t.eq("stdout", r.out, "[1]+  Running                 sleep 0.5 &\nend\n");
            t.check(Clock::now() - start < std::chrono::seconds(5), "took too long");
        }},
        {"dollar_bang_is_last_background_pid", [](T& t) {
            Result r = run(t, "sleep 5 &\nkill $!\nwait\necho waited\n");
            t.eq("stdout", r.out, "waited\n");
        }},
        {"no_zombies_after_background_jobs", [](T& t) {
            // Three background jobs finish while a foreground job runs; afterwards
            // the shell must have no zombie (state Z) children left.
            Result r = run(t, "sleep 0.1 &\nsleep 0.1 | cat &\ntrue &\nsleep 0.6\n"
                              "ps -o stat= --ppid $$ > states\ngrep -c Z states\n");
            t.eq("zombie count", r.out, "0\n");
        }},
        {"killed_by_signal_status", [](T& t) {
            Result r = run(t, "sh -c 'kill -9 $$'\necho $?\n");
            t.eq("stdout", r.out, "137\n");
            t.has("stderr", r.err, "Killed");
        }},

        // ---- file descriptor leaks
        {"no_fd_leak_into_children", [](T& t) {
            Result r = run(t, "ls /proc/self/fd\n");
            t.eq("fds", r.out, kFds);
        }},
        {"no_fd_leak_through_pipes_and_redirects", [](T& t) {
            Result r = run(t, "echo x > f\nls /proc/self/fd < f | cat | cat\nls /proc/self/fd > out\ncat out\n");
            t.eq("fds", r.out, kFds + kFds);
        }},
        {"no_fd_leak_in_shell_itself", [](T& t) {
            std::string script;
            for (int i = 0; i < 50; ++i) script += "echo x | cat | cat > /dev/null\nhelp > /dev/null\n";
            script += "cat < /no/such/file\nls /proc/$$/fd\n";
            Result r = run(t, script);
            t.eq("shell fds", r.out, "0\n1\n2\n");
        }},

        // ---- interactive job control (pseudo-terminal)
        {"tty_ctrl_z_jobs_bg_fg_ctrl_c", [](T& t) {
            Terminal term(t);
            term.expect("jsh> ");
            term.type("sleep 30\n");
            term.expect("sleep 30\r\n");
            pause_ms(300);           // let sleep start and take the terminal
            term.type("\x1a");       // Ctrl-Z
            term.expect("Stopped                 sleep 30");
            term.expect("jsh> ");
            term.type("jobs\n");
            term.expect("[1]+  Stopped                 sleep 30");
            term.type("bg\n");
            term.expect("[1]+ sleep 30 &");
            term.type("jobs\n");
            term.expect("[1]+  Running                 sleep 30 &");
            term.type("fg %1\n");
            term.expect("sleep 30\r\n");
            pause_ms(300);
            term.type("\x03");       // Ctrl-C kills the foreground job...
            term.expect("jsh> ");
            term.type("echo status=$?\n");
            term.expect("status=130");  // ...which died of SIGINT (128 + 2)
            t.eq("exit code", term.quit(), 0);
        }},
        {"tty_ctrl_c_only_hits_foreground_job", [](T& t) {
            Terminal term(t);
            term.expect("jsh> ");
            term.type("sleep 30 &\n");
            term.expect("[1] ");
            term.type("sleep 30\n");
            term.expect("sleep 30\r\n");
            pause_ms(300);
            term.type("\x03");
            term.expect("jsh> ");
            term.type("jobs\n");
            term.expect("[1]+  Running                 sleep 30 &");  // background job survived
            term.type("kill $!\n");
            term.expect("jsh> ");
            pause_ms(200);
            term.type("\n");  // the next prompt reports that the killed job is gone
            term.expect("[1]+  Done                    sleep 30");
            term.quit();
        }},
        {"tty_ctrl_c_and_ctrl_z_at_prompt_dont_kill_shell", [](T& t) {
            Terminal term(t);
            term.expect("jsh> ");
            term.type("\x03");
            term.expect("jsh> ");
            term.type("\x1a");
            term.type("echo still here\n");
            term.expect("still here\r\n");
            t.eq("exit code", term.quit(), 0);
        }},
        {"tty_background_job_reports_done", [](T& t) {
            Terminal term(t);
            term.expect("jsh> ");
            term.type("sleep 0.2 &\n");
            term.expect("[1] ");
            pause_ms(500);
            term.type("\n");  // next prompt reports the finished job
            term.expect("[1]+  Done                    sleep 0.2");
            term.quit();
        }},
        {"tty_exit_warns_about_stopped_jobs", [](T& t) {
            Terminal term(t);
            term.expect("jsh> ");
            term.type("cat\n");
            term.expect("cat\r\n");
            pause_ms(300);
            term.type("\x1a");
            term.expect("Stopped");
            term.type("exit\n");
            term.expect("there are stopped jobs");
            t.eq("exit code", term.quit(), 1);  // status of the refused first `exit`
        }},
    };
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: " << argv[0] << " <path-to-jsh> [name-filter]\n";
        return 2;
    }
    g_shell = fs::absolute(argv[1]).string();
    const std::string filter = argc > 2 ? argv[2] : "";
    std::signal(SIGPIPE, SIG_IGN);
    setenv("ASAN_OPTIONS", "detect_leaks=1", 0);
    unsetenv("OLDPWD");

    const fs::path home = fs::current_path();
    int passed = 0, failed = 0;
    for (const TestCase& test : all_tests()) {
        if (!filter.empty() && !contains(test.name, filter)) continue;

        // Each test gets its own empty directory.
        std::string tmpl = (fs::temp_directory_path() / "jsh-test-XXXXXX").string();
        if (!mkdtemp(tmpl.data())) {
            std::perror("mkdtemp");
            return 2;
        }
        fs::current_path(tmpl);

        T t;
        const auto start = Clock::now();
        test.body(t);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();

        fs::current_path(home);
        fs::remove_all(tmpl);

        if (t.failures.empty()) {
            ++passed;
            std::cout << "[ PASS ] " << test.name << " (" << ms << " ms)\n";
        } else {
            ++failed;
            std::cout << "[ FAIL ] " << test.name << '\n';
            for (const auto& f : t.failures) std::cout << "         " << f << '\n';
        }
    }
    std::cout << '\n' << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
