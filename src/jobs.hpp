// jobs.hpp - the job table.
//
// A "job" is one pipeline the user typed, e.g. `cat log | grep err | wc -l`.
// All its processes share one process group (pgid), so the shell can stop,
// continue or signal the whole pipeline at once with kill(-pgid, sig), and
// can give the whole pipeline the terminal with tcsetpgrp().
#pragma once

#include <map>
#include <string>
#include <sys/types.h>
#include <termios.h>
#include <vector>

namespace jsh {

enum class State { Running, Stopped, Done };

struct Process {
    pid_t pid = 0;
    State state = State::Running;
    int wait_status = 0;  // raw status from waitpid(), meaningful once Done
};

struct Job {
    int id = 0;                   // the N in %N
    pid_t pgid = 0;               // process group id (= pid of the first process)
    std::string command;          // text shown by `jobs`
    std::vector<Process> procs;
    bool background = false;
    bool notified = false;        // already told the user it stopped?
    termios tmodes{};             // terminal settings saved when the job was stopped
    bool has_tmodes = false;

    // Running if any process runs; Stopped if none runs but some are stopped; Done otherwise.
    State state() const;
    // Exit status of the pipeline = status of its last process (128+N if killed by signal N).
    int exit_status() const;
    // One line in the format of `jobs`, e.g. "[1]+  Stopped                 sleep 30".
    std::string describe(bool is_current) const;
};

class JobTable {
public:
    Job& add(pid_t pgid, std::vector<Process> procs, std::string command, bool background);
    Job* find(int id);
    Job* current();             // the job fg/bg act on by default: the newest unfinished one
    const Job* newest() const;  // the job marked '+' in listings
    bool has_stopped() const;
    void remove(int id);

    // Store a status returned by waitpid() in the process it belongs to.
    void record(pid_t pid, int status);
    // Collect every child that changed state, without blocking. This is what
    // stops finished background jobs from lingering as zombies.
    void reap();

    std::map<int, Job>& all() { return jobs_; }

private:
    std::map<int, Job> jobs_;  // std::map: references stay valid while other jobs are added/removed
};

}  // namespace jsh
