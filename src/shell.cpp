// shell.cpp - the read/eval loop, pipeline execution and job control.
//
// The job-control design follows the classic one from the GNU C Library
// manual ("Implementing a Job Control Shell"):
//
//  * The shell puts itself in its own process group and owns the terminal.
//  * It ignores SIGTSTP/SIGTTIN/SIGTTOU/SIGQUIT, so Ctrl-Z can't stop the shell.
//  * Every pipeline gets a new process group. The foreground one is given the
//    terminal with tcsetpgrp(), so the kernel delivers Ctrl-C (SIGINT) and
//    Ctrl-Z (SIGTSTP) only to that group, never to the shell or to background jobs.
//  * When the foreground job exits or stops, the shell takes the terminal back.
#include "shell.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/wait.h>

namespace jsh {

namespace {

constexpr char kPrompt[] = "jsh> ";

// Ctrl-C while the shell itself owns the terminal (i.e. at the prompt):
// just move to a fresh prompt. Only async-signal-safe calls are allowed in a
// signal handler, so we use write(), not std::cout.
void on_sigint(int) {
    const char text[] = "\njsh> ";
    const ssize_t ignored = write(STDOUT_FILENO, text, sizeof text - 1);
    (void)ignored;
}

// Replaces the current (child) process with the program in argv. Never returns.
[[noreturn]] void exec_command(const std::vector<std::string>& argv) {
    std::vector<char*> args;
    for (const std::string& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);

    execvp(args[0], args.data());  // only returns on failure

    const int err = errno;
    if (err == ENOENT) std::cerr << "jsh: " << argv[0] << ": command not found\n";
    else std::cerr << "jsh: " << argv[0] << ": " << std::strerror(err) << '\n';
    _exit(err == ENOENT ? 127 : 126);  // _exit: don't run the parent's atexit/static destructors
}

// Opens `path` and moves it onto `target_fd` (0 or 1).
bool redirect(const std::string& path, int flags, int target_fd) {
    // O_CLOEXEC on every fd we open: anything we forget to close is closed by exec anyway.
    const int fd = open(path.c_str(), flags | O_CLOEXEC, 0644);
    if (fd < 0) {
        std::cerr << "jsh: " << path << ": " << std::strerror(errno) << '\n';
        return false;
    }
    dup2(fd, target_fd);  // dup2 clears O_CLOEXEC on the copy, so target_fd survives exec
    close(fd);
    return true;
}

}  // namespace

bool apply_redirects(const Command& command) {
    if (!command.input_file.empty() && !redirect(command.input_file, O_RDONLY, STDIN_FILENO))
        return false;
    if (!command.output_file.empty()) {
        const int flags = O_WRONLY | O_CREAT | (command.append ? O_APPEND : O_TRUNC);
        if (!redirect(command.output_file, flags, STDOUT_FILENO)) return false;
    }
    return true;
}

Shell::Shell(bool allow_interactive) {
    job_control_ = allow_interactive && isatty(terminal_);
    if (!job_control_) return;

    // If we were started in the background (e.g. `jsh &` from another shell),
    // stop ourselves until someone puts us in the foreground.
    while (tcgetpgrp(terminal_) != (shell_pgid_ = getpgrp())) kill(-shell_pgid_, SIGTTIN);

    // Job-control signals must not stop or kill the shell itself.
    std::signal(SIGQUIT, SIG_IGN);
    std::signal(SIGTSTP, SIG_IGN);
    std::signal(SIGTTIN, SIG_IGN);
    std::signal(SIGTTOU, SIG_IGN);  // lets us call tcsetpgrp() while not in the foreground
    struct sigaction sa {};
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;  // a Ctrl-C at the prompt must not make the pending read() fail
    sigaction(SIGINT, &sa, nullptr);

    // Become a process group leader (a session leader already is one), then take the terminal.
    shell_pgid_ = getpid();
    if (getpgrp() != shell_pgid_ && setpgid(shell_pgid_, shell_pgid_) < 0) {
        std::perror("jsh: setpgid");
        std::exit(1);
    }
    tcsetpgrp(terminal_, shell_pgid_);
    tcgetattr(terminal_, &shell_tmodes_);
}

int Shell::run_repl() {
    std::string line;
    while (!exit_requested_) {
        notify_jobs();  // reap finished background jobs before every prompt
        if (job_control_) std::cout << kPrompt << std::flush;
        if (!std::getline(std::cin, line)) {  // EOF (Ctrl-D)
            if (job_control_) std::cout << "exit\n";
            break;
        }
        run_line(line);
    }
    hang_up_jobs();
    return exit_status();
}

int Shell::run_line(const std::string& line) {
    Lexer lexer(line);
    try {
        while (!lexer.done() && !exit_requested_) {
            // Expand each pipeline just before running it, so $? is up to date.
            const ExpansionContext ctx{last_status_, getpid(), last_bg_pid_};
            if (auto pipeline = parse_pipeline(lexer.next_pipeline(ctx)))
                last_status_ = execute(*pipeline);
        }
    } catch (const SyntaxError& e) {
        std::cerr << "jsh: " << e.what() << '\n';
        last_status_ = 2;
    }
    return last_status_;
}

// Runs one pipeline: cmd0 | cmd1 | ... | cmdN
//
// For each command we fork a child. Between neighbours we create a pipe:
//
//      cmd0 --stdout--> [pipe 0] --stdin--> cmd1 --stdout--> [pipe 1] --stdin--> cmd2
//
// The parent must close its copies of every pipe end; otherwise the reader
// never sees end-of-file and the pipeline hangs (and the fds leak).
int Shell::execute(const Pipeline& pipeline) {
    const std::vector<Command>& commands = pipeline.commands;

    // A lone builtin (cd, exit, fg, ...) must run inside the shell process itself:
    // `cd` in a child process would change the child's directory, not ours.
    if (commands.size() == 1 && is_builtin(commands[0].argv[0]) && !pipeline.background)
        return run_builtin_in_shell(commands[0]);

    std::cout.flush();  // don't let children inherit (and re-print) buffered output

    std::vector<Process> procs;
    pid_t pgid = 0;       // set to the first child's pid
    int prev_read = -1;   // read end of the pipe feeding the current command

    for (size_t i = 0; i < commands.size(); ++i) {
        const bool last = i + 1 == commands.size();
        int fds[2] = {-1, -1};
        if (!last && pipe2(fds, O_CLOEXEC) < 0) {
            std::perror("jsh: pipe");
            break;
        }

        const pid_t pid = fork();
        if (pid < 0) {
            std::perror("jsh: fork");
            if (!last) { close(fds[0]); close(fds[1]); }
            break;
        }

        if (pid == 0) {  // ---------------- child ----------------
            setup_child(pgid, !pipeline.background);
            if (prev_read != -1) dup2(prev_read, STDIN_FILENO);
            if (!last) dup2(fds[1], STDOUT_FILENO);
            // All the original pipe fds are O_CLOEXEC, so exec closes them for us.

            // A background job in a script must not read the script's own stdin.
            if (pipeline.background && !job_control_ && i == 0 && commands[i].input_file.empty())
                redirect("/dev/null", O_RDONLY, STDIN_FILENO);
            if (!apply_redirects(commands[i])) _exit(1);

            if (is_builtin(commands[i].argv[0])) {  // e.g. `jobs | grep sleep`
                const int status = run_builtin(commands[i].argv);
                std::cout.flush();
                _exit(status);
            }
            exec_command(commands[i].argv);
        }

        // ---------------- parent ----------------
        if (pgid == 0) pgid = pid;
        // Set the child's group here too: whichever of parent/child runs first,
        // the group is in place before anyone relies on it.
        if (job_control_) setpgid(pid, pgid);
        procs.push_back(Process{pid});

        if (prev_read != -1) close(prev_read);
        if (!last) {
            close(fds[1]);       // only the child writes here
            prev_read = fds[0];  // the next child reads from here
        }
    }
    if (prev_read != -1) close(prev_read);  // only left open if a fork failed midway
    if (procs.empty()) return 1;

    Job& job = jobs_.add(pgid, std::move(procs), pipeline.text, pipeline.background);
    if (pipeline.background) {
        last_bg_pid_ = job.procs.back().pid;
        if (job_control_) std::cout << '[' << job.id << "] " << job.pgid << '\n';
        return 0;
    }
    return put_in_foreground(job, false);
}

// Runs in the child between fork() and exec().
void Shell::setup_child(pid_t pgid, bool foreground) const {
    if (job_control_) {
        const pid_t pid = getpid();
        if (pgid == 0) pgid = pid;  // first process of the pipeline leads the group
        setpgid(pid, pgid);
        if (foreground) tcsetpgrp(terminal_, pgid);  // works because SIGTTOU is still ignored here
    }
    // Undo the shell's signal settings: the program should get Ctrl-C / Ctrl-Z normally.
    for (int sig : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU}) std::signal(sig, SIG_DFL);
}

// Gives `job` the terminal and waits until it exits or stops (Ctrl-Z).
int Shell::put_in_foreground(Job& job, bool resume) {
    job.background = false;
    if (job_control_) tcsetpgrp(terminal_, job.pgid);
    if (resume) {  // `fg` on a stopped job
        if (job_control_ && job.has_tmodes) tcsetattr(terminal_, TCSADRAIN, &job.tmodes);
        for (Process& p : job.procs)
            if (p.state == State::Stopped) p.state = State::Running;
        if (kill(-job.pgid, SIGCONT) < 0) std::perror("jsh: kill (SIGCONT)");
    }

    wait_for_job(job);

    if (job_control_) {
        // Take the terminal back, remember the job's terminal modes (e.g. an
        // editor's raw mode) for a later `fg`, and restore our own.
        tcsetpgrp(terminal_, shell_pgid_);
        job.has_tmodes = tcgetattr(terminal_, &job.tmodes) == 0;
        tcsetattr(terminal_, TCSADRAIN, &shell_tmodes_);
    }

    if (job.state() == State::Stopped) {
        std::cout << '\n' << job.describe(true) << '\n';
        job.notified = true;
        return 128 + SIGTSTP;  // same as bash: 148
    }

    // Tell the user if the job died from a signal (except Ctrl-C and broken pipes).
    const int status = job.procs.back().wait_status;
    if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        if (sig == SIGINT) {
            if (job_control_) std::cout << '\n';
        } else if (sig != SIGPIPE) {
            std::cerr << strsignal(sig) << (WCOREDUMP(status) ? " (core dumped)" : "") << '\n';
        }
    }
    const int exit_code = job.exit_status();
    jobs_.remove(job.id);
    return exit_code;
}

// Blocks until no process of `job` is still running. waitpid(-1) also collects
// any background job that finishes meanwhile, so it can't become a zombie.
void Shell::wait_for_job(Job& job) {
    while (job.state() == State::Running) {
        int status = 0;
        const pid_t pid = waitpid(-1, &status, WUNTRACED);
        if (pid < 0) {
            if (errno == EINTR) continue;
            break;  // ECHILD: no children left to wait for
        }
        jobs_.record(pid, status);
    }
}

// Called before each prompt: reap children, report finished or newly stopped
// background jobs, and drop finished ones from the table.
void Shell::notify_jobs() {
    jobs_.reap();
    const Job* current = jobs_.newest();
    auto& all = jobs_.all();
    for (auto it = all.begin(); it != all.end();) {
        Job& job = it->second;
        const State s = job.state();
        if (s == State::Done) {
            if (job_control_) std::cout << job.describe(&job == current) << '\n';
            it = all.erase(it);
            continue;
        }
        if (s == State::Stopped && !job.notified) {
            if (job_control_) std::cout << job.describe(&job == current) << '\n';
            job.notified = true;
        }
        ++it;
    }
}

// On exit: send SIGHUP to remaining jobs. Stopped jobs also need SIGCONT,
// otherwise they would sit stopped forever with nobody to continue them.
void Shell::hang_up_jobs() {
    if (!job_control_) return;
    for (auto& entry : jobs_.all()) {
        Job& job = entry.second;
        const State s = job.state();
        if (s == State::Done) continue;
        kill(-job.pgid, SIGHUP);
        if (s == State::Stopped) kill(-job.pgid, SIGCONT);
    }
}

}  // namespace jsh
