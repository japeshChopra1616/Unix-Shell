// jobs.cpp - see jobs.hpp.
#include "jobs.hpp"

#include <iomanip>
#include <sstream>
#include <sys/wait.h>

namespace jsh {

State Job::state() const {
    bool any_stopped = false;
    for (const Process& p : procs) {
        if (p.state == State::Running) return State::Running;
        if (p.state == State::Stopped) any_stopped = true;
    }
    return any_stopped ? State::Stopped : State::Done;
}

int Job::exit_status() const {
    if (procs.empty()) return 0;
    const int status = procs.back().wait_status;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 0;
}

std::string Job::describe(bool is_current) const {
    const State s = state();
    const char* name = s == State::Running ? "Running" : s == State::Stopped ? "Stopped" : "Done";
    std::ostringstream out;
    out << '[' << id << ']' << (is_current ? '+' : ' ') << "  " << std::left << std::setw(24) << name
        << command << (s == State::Running && background ? " &" : "");
    return out.str();
}

Job& JobTable::add(pid_t pgid, std::vector<Process> procs, std::string command, bool background) {
    const int id = jobs_.empty() ? 1 : jobs_.rbegin()->first + 1;
    Job& job = jobs_[id];
    job.id = id;
    job.pgid = pgid;
    job.procs = std::move(procs);
    job.command = std::move(command);
    job.background = background;
    return job;
}

Job* JobTable::find(int id) {
    auto it = jobs_.find(id);
    return it == jobs_.end() ? nullptr : &it->second;
}

Job* JobTable::current() {
    for (auto it = jobs_.rbegin(); it != jobs_.rend(); ++it)
        if (it->second.state() != State::Done) return &it->second;
    return nullptr;
}

const Job* JobTable::newest() const { return jobs_.empty() ? nullptr : &jobs_.rbegin()->second; }

bool JobTable::has_stopped() const {
    for (const auto& entry : jobs_)
        if (entry.second.state() == State::Stopped) return true;
    return false;
}

void JobTable::remove(int id) { jobs_.erase(id); }

void JobTable::record(pid_t pid, int status) {
    for (auto& entry : jobs_) {
        Job& job = entry.second;
        for (Process& p : job.procs) {
            if (p.pid != pid) continue;
            if (WIFSTOPPED(status)) {
                p.state = State::Stopped;
                job.notified = false;
            } else if (WIFCONTINUED(status)) {
                p.state = State::Running;
            } else {  // exited or killed: the process is gone (and now reaped)
                p.state = State::Done;
                p.wait_status = status;
            }
            return;
        }
    }
}

void JobTable::reap() {
    int status = 0;
    pid_t pid;
    // WNOHANG: don't block. WUNTRACED/WCONTINUED: also report stop/continue events.
    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0) record(pid, status);
}

}  // namespace jsh
