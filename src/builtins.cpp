// builtins.cpp - commands implemented inside the shell.
//
// These can't be separate programs: `cd` has to change the shell's own
// directory, `exit` has to end the shell, and fg/bg/jobs operate on the
// shell's job table.
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>

#include "shell.hpp"

extern char** environ;

namespace jsh {

namespace {

std::string current_dir() {
    std::error_code ec;
    return std::filesystem::current_path(ec).string();
}

bool is_valid_name(const std::string& name) {
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0]))) return false;
    for (char c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    return true;
}

}  // namespace

const std::map<std::string, Shell::Builtin>& Shell::builtins() {
    static const std::map<std::string, Builtin> table = {
        {"cd", &Shell::builtin_cd},         {"exit", &Shell::builtin_exit},
        {"jobs", &Shell::builtin_jobs},     {"fg", &Shell::builtin_fg},
        {"bg", &Shell::builtin_bg},         {"wait", &Shell::builtin_wait},
        {"export", &Shell::builtin_export}, {"unset", &Shell::builtin_unset},
        {"help", &Shell::builtin_help},
    };
    return table;
}

int Shell::run_builtin(const Args& argv) { return (this->*builtins().at(argv[0]))(argv); }

// A builtin run by the shell itself can still have redirections (`jobs > f`).
// We apply them to the shell's own stdin/stdout, run the builtin, then put the
// original fds back from saved copies.
int Shell::run_builtin_in_shell(const Command& command) {
    std::cout.flush();
    // F_DUPFD_CLOEXEC: copy to an fd >= 10 that no child process will inherit.
    const int saved_in = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
    const int saved_out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);

    const int status = apply_redirects(command) ? run_builtin(command.argv) : 1;

    std::cout.flush();
    if (saved_in >= 0) { dup2(saved_in, STDIN_FILENO); close(saved_in); }
    if (saved_out >= 0) { dup2(saved_out, STDOUT_FILENO); close(saved_out); }
    return status;
}

// cd [dir | -]
int Shell::builtin_cd(const Args& argv) {
    if (argv.size() > 2) {
        std::cerr << "jsh: cd: too many arguments\n";
        return 1;
    }
    std::string target;
    const bool to_previous = argv.size() == 2 && argv[1] == "-";
    const char* var = argv.size() < 2 ? "HOME" : to_previous ? "OLDPWD" : nullptr;
    if (var) {
        const char* value = std::getenv(var);
        if (!value) {
            std::cerr << "jsh: cd: " << var << " not set\n";
            return 1;
        }
        target = value;
    } else {
        target = argv[1];
    }

    const std::string previous = current_dir();
    if (chdir(target.c_str()) < 0) {
        std::cerr << "jsh: cd: " << target << ": " << std::strerror(errno) << '\n';
        return 1;
    }
    const std::string now = current_dir();
    setenv("OLDPWD", previous.c_str(), 1);
    setenv("PWD", now.c_str(), 1);
    if (to_previous) std::cout << now << '\n';
    return 0;
}

// exit [status]
int Shell::builtin_exit(const Args& argv) {
    if (jobs_.has_stopped() && !warned_about_stopped_jobs_) {
        std::cerr << "jsh: there are stopped jobs (type exit again to quit)\n";
        warned_about_stopped_jobs_ = true;
        return 1;
    }
    int code = last_status_;
    if (argv.size() > 1) {
        char* end = nullptr;
        code = static_cast<int>(std::strtol(argv[1].c_str(), &end, 10));
        if (*end != '\0' || argv[1].empty()) {
            std::cerr << "jsh: exit: " << argv[1] << ": numeric argument required\n";
            code = 2;
        }
    }
    exit_requested_ = true;
    exit_status_ = code & 0xff;  // exit statuses are 8 bits
    return exit_status_;
}

// jobs: list jobs; finished ones are shown once and then forgotten.
int Shell::builtin_jobs(const Args&) {
    jobs_.reap();
    const Job* current = jobs_.newest();
    for (auto& entry : jobs_.all()) std::cout << entry.second.describe(&entry.second == current) << '\n';
    forget_finished_jobs();
    return 0;
}

// Finds the job named by "%N" or "N", or the current job if no argument.
Job* Shell::job_from_args(const Args& argv, const char* builtin_name) {
    if (!job_control_) {
        std::cerr << "jsh: " << builtin_name << ": no job control\n";
        return nullptr;
    }
    jobs_.reap();
    if (argv.size() < 2) {
        Job* job = jobs_.current();
        if (!job) std::cerr << "jsh: " << builtin_name << ": no current job\n";
        return job;
    }
    std::string spec = argv[1];
    if (!spec.empty() && spec[0] == '%') spec.erase(0, 1);
    char* end = nullptr;
    const long id = std::strtol(spec.c_str(), &end, 10);
    Job* job = (*end == '\0' && !spec.empty()) ? jobs_.find(static_cast<int>(id)) : nullptr;
    if (!job || job->state() == State::Done) {
        std::cerr << "jsh: " << builtin_name << ": " << argv[1] << ": no such job\n";
        return nullptr;
    }
    return job;
}

// fg [%N]: continue a job in the foreground and wait for it.
int Shell::builtin_fg(const Args& argv) {
    Job* job = job_from_args(argv, "fg");
    if (!job) return 1;
    std::cout << job->command << '\n' << std::flush;
    return put_in_foreground(*job, true);
}

// bg [%N]: continue a stopped job in the background.
int Shell::builtin_bg(const Args& argv) {
    Job* job = job_from_args(argv, "bg");
    if (!job) return 1;
    if (job->state() != State::Stopped) {
        std::cerr << "jsh: bg: job " << job->id << " already in background\n";
        return 0;
    }
    for (Process& p : job->procs)
        if (p.state == State::Stopped) p.state = State::Running;
    job->background = true;
    if (kill(-job->pgid, SIGCONT) < 0) std::perror("jsh: kill (SIGCONT)");
    std::cout << '[' << job->id << "]+ " << job->command << " &\n";
    return 0;
}

// wait: block until every running job has finished.
int Shell::builtin_wait(const Args&) {
    for (auto& entry : jobs_.all()) wait_for_job(entry.second);
    forget_finished_jobs();
    return 0;
}

void Shell::forget_finished_jobs() {
    auto& all = jobs_.all();
    for (auto it = all.begin(); it != all.end();)
        it = it->second.state() == State::Done ? all.erase(it) : std::next(it);
}

// export NAME=value ...   (with no arguments: list the environment)
int Shell::builtin_export(const Args& argv) {
    if (argv.size() == 1) {
        for (char** var = environ; *var; ++var) std::cout << "export " << *var << '\n';
        return 0;
    }
    int status = 0;
    for (size_t i = 1; i < argv.size(); ++i) {
        const size_t eq = argv[i].find('=');
        const std::string name = argv[i].substr(0, eq);
        if (!is_valid_name(name)) {
            std::cerr << "jsh: export: '" << argv[i] << "': not a valid identifier\n";
            status = 1;
        } else if (eq != std::string::npos) {
            setenv(name.c_str(), argv[i].c_str() + eq + 1, 1);
        }
    }
    return status;
}

// unset NAME ...
int Shell::builtin_unset(const Args& argv) {
    for (size_t i = 1; i < argv.size(); ++i) unsetenv(argv[i].c_str());
    return 0;
}

int Shell::builtin_help(const Args&) {
    std::cout << "jsh - a small Unix shell\n"
                 "Syntax:   cmd args | cmd ... [< in] [> out | >> out] [&] [; ...]\n"
                 "Builtins: cd [dir|-]  exit [n]  jobs  fg [%n]  bg [%n]  wait\n"
                 "          export NAME=value  unset NAME  help\n";
    return 0;
}

}  // namespace jsh
