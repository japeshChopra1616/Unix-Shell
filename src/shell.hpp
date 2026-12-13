// shell.hpp - the shell: read a line, parse it, run it, manage jobs.
#pragma once

#include <map>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

#include "jobs.hpp"
#include "parser.hpp"

namespace jsh {

class Shell {
public:
    // allow_interactive=false forces script mode (used by `jsh -c`).
    // Job control is turned on only when stdin is a terminal.
    explicit Shell(bool allow_interactive = true);

    // Read-eval loop until EOF or `exit`. Returns the shell's exit status.
    int run_repl();
    // Run one line of input. Returns the status of the last pipeline.
    int run_line(const std::string& line);

    int exit_status() const { return exit_requested_ ? exit_status_ : last_status_; }

private:
    using Args = std::vector<std::string>;
    using Builtin = int (Shell::*)(const Args&);

    // --- running commands (shell.cpp) ---
    int execute(const Pipeline& pipeline);
    void setup_child(pid_t pgid, bool foreground) const;
    int put_in_foreground(Job& job, bool resume);
    void wait_for_job(Job& job);
    void notify_jobs();
    void hang_up_jobs();

    // --- builtins (builtins.cpp) ---
    static const std::map<std::string, Builtin>& builtins();
    static bool is_builtin(const std::string& name) { return builtins().count(name) != 0; }
    int run_builtin(const Args& argv);
    int run_builtin_in_shell(const Command& command);
    Job* job_from_args(const Args& argv, const char* builtin_name);
    void forget_finished_jobs();

    int builtin_cd(const Args& argv);
    int builtin_exit(const Args& argv);
    int builtin_jobs(const Args& argv);
    int builtin_fg(const Args& argv);
    int builtin_bg(const Args& argv);
    int builtin_wait(const Args& argv);
    int builtin_export(const Args& argv);
    int builtin_unset(const Args& argv);
    int builtin_help(const Args& argv);

    JobTable jobs_;
    bool job_control_ = false;        // interactive mode: process groups + terminal handoff
    int terminal_ = STDIN_FILENO;
    pid_t shell_pgid_ = 0;
    termios shell_tmodes_{};          // the shell's own terminal settings, restored after each job
    int last_status_ = 0;             // $?
    pid_t last_bg_pid_ = 0;           // $!
    bool exit_requested_ = false;
    int exit_status_ = 0;
    bool warned_about_stopped_jobs_ = false;
};

// Applies a command's < > >> redirections to this process's stdin/stdout.
// Prints an error and returns false if a file can't be opened.
bool apply_redirects(const Command& command);

}  // namespace jsh
