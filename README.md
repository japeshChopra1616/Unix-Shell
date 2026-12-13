# jsh: a Unix shell in C++

`jsh` is a small Unix shell written from scratch in C++17 on top of the raw
POSIX process APIs: `fork`, `execvp`, `pipe`, `dup2`, `waitpid`, `setpgid`,
`tcsetpgrp` and signals. It runs multi-stage pipelines, redirects input and
output, runs jobs in the background, and has full job control (`jobs`, `fg`,
`bg`, Ctrl-Z, Ctrl-C).

It is about 1,000 lines of commented C++, and comes with 39 end-to-end
integration tests that run under AddressSanitizer and LeakSanitizer and check
for memory leaks, file-descriptor leaks and zombie processes.

```text
jsh> printf 'b\na\nb\n' | sort | uniq -c > counts.txt
jsh> cat < counts.txt
      1 a
      2 b
jsh> sleep 30
^Z
[1]+  Stopped                 sleep 30
jsh> bg
[1]+ sleep 30 &
jsh> jobs
[1]+  Running                 sleep 30 &
jsh> fg %1
sleep 30
^C
jsh> echo $?
130
```

## Features

| Area | What works |
| --- | --- |
| Pipelines | Any number of stages: `a \| b \| c \| d` |
| Redirection | `< file`, `> file`, `>> file`, on any command in a pipeline, builtins included |
| Lists | `cmd1; cmd2`, and `cmd &` to run in the background |
| Job control | `jobs`, `fg [%n]`, `bg [%n]`, `wait`, Ctrl-Z to stop, Ctrl-C to interrupt; finished jobs are reported at the next prompt |
| Signals | Ctrl-C and Ctrl-Z reach only the foreground job, never the shell or background jobs |
| Quoting | `'single'`, `"double"`, and `\` escapes |
| Expansion | `$VAR`, `${VAR}`, `$?`, `$$`, `$!`, `~`, and globs like `*.txt` |
| Builtins | `cd [dir\|-]`, `exit [n]`, `jobs`, `fg`, `bg`, `wait`, `export`, `unset`, `help` |
| Modes | Interactive (on a terminal, with job control), scripts on stdin, `jsh -c 'command'` |

## Build and run

Needs Linux, CMake 3.16 or newer, and a C++17 compiler (GCC or Clang).

```sh
cmake -S . -B build
cmake --build build
./build/jsh
```

### Run the tests under AddressSanitizer

```sh
cmake -S . -B build-asan -DJSH_SANITIZE=ON
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure
# or, to see each test:  ./build-asan/integration_tests build-asan/jsh [name-filter]
```

The same thing runs in GitHub Actions on every push, with both GCC and Clang.

## How it works

```text
          line of input
               |
     +---------v---------+   quotes, \escapes, $VAR, ~        src/lexer.cpp
     |       Lexer       |   one pipeline at a time
     +---------+---------+
               | tokens
     +---------v---------+   commands, redirects, '&', globs  src/parser.cpp
     |       Parser      |
     +---------+---------+
               | Pipeline { Command, Command, ... }
     +---------v---------+   fork / pipe / dup2 / execvp      src/shell.cpp
     |      Executor     |   process groups, tcsetpgrp
     +---------+---------+
               | Job (pgid + pids)
     +---------v---------+   waitpid, state of every job      src/jobs.cpp
     |     Job table     |   jobs / fg / bg                   src/builtins.cpp
     +-------------------+
```

| File | Role |
| --- | --- |
| `src/lexer.*` | Splits a line into tokens. Does quote removal and variable expansion as it goes. Stops after each `;` or `&`, so `false; echo $?` prints `1`. |
| `src/parser.*` | Turns tokens into a `Pipeline` of `Command`s (argv plus redirections) and expands globs. Reports syntax errors such as `ls \|`. |
| `src/shell.*` | The read-eval loop, running pipelines, and job control. |
| `src/jobs.*` | The job table: one entry per pipeline, with a state for each process. |
| `src/builtins.cpp` | `cd`, `exit`, `jobs`, `fg`, `bg`, `wait`, `export`, `unset`, `help`. |
| `tests/integration_tests.cpp` | Runs the real binary through pipes and through a pseudo-terminal. |

### Running a pipeline

For `cmd0 | cmd1 | cmd2` the shell creates a pipe between each pair of
neighbours and forks one child per command. Each child uses `dup2` to put the
pipe ends on its stdin and stdout, applies its own `<`/`>` redirections, and
calls `execvp`. The parent closes its copy of every pipe end straight away; if
it didn't, the last reader would never see end-of-file and the pipeline would
hang. Every pipe and file is opened with `O_CLOEXEC`, so a forgotten descriptor
is still closed when a child calls `exec`.

Builtins that change the shell itself (`cd`, `exit`, `fg`, ...) run inside the
shell process. When they have a redirection, the shell saves its own
stdin/stdout with `fcntl(F_DUPFD_CLOEXEC)`, redirects, runs the builtin, and
puts the originals back. Inside a pipeline (`jobs | grep sleep`) a builtin runs
in a forked child like any other command.

### Job control

This follows the classic design from the GNU C Library manual:

1. At startup the interactive shell puts itself in its own process group, takes
   the terminal with `tcsetpgrp`, and ignores `SIGTSTP`, `SIGTTIN`, `SIGTTOU`
   and `SIGQUIT`. Ctrl-C at the prompt just prints a fresh prompt.
2. Each pipeline gets a new process group whose id is the first child's pid.
   Both parent and child call `setpgid`, so the group exists whichever runs
   first.
3. A foreground job is given the terminal. The terminal sends the signals for
   Ctrl-C and Ctrl-Z to its foreground process group, so they reach only that
   job. Children restore default signal handling before `exec`.
4. The shell waits with `waitpid(-1, ..., WUNTRACED)` until every process of
   the job has exited or stopped, then takes the terminal back and saves the
   job's terminal modes, so that `fg` can restore them later.
5. `fg` and `bg` send `SIGCONT` to the whole group with `kill(-pgid, SIGCONT)`.

### No zombies

A finished child stays a zombie until its parent calls `waitpid` on it. `jsh`
reaps in two places: while it waits for a foreground job (`waitpid(-1)` also
collects any background job that finishes meanwhile), and before every prompt
(`waitpid(-1, WNOHANG | WUNTRACED | WCONTINUED)` in a loop). The test
`no_zombies_after_background_jobs` uses `ps` to check that no zombie children
are left.

## Tests

`tests/integration_tests.cpp` has 39 tests, in two kinds:

- **Script tests** pipe commands into `jsh` and compare its stdout, stderr and
  exit code. They cover quoting, expansion, globs, pipelines (including 200,000
  lines through a pipeline and `yes | head`), all redirections, builtins, syntax
  errors, background jobs, `$!`, signal exit codes and zombies.
- **Terminal tests** start `jsh` on a pseudo-terminal with `forkpty`, so it runs
  with job control, and type real keystrokes: Ctrl-Z, `jobs`, `bg`, `fg`, Ctrl-C,
  Ctrl-C with a background job running, and `exit` with stopped jobs.

Checks that run on every test:

- **Memory:** with `-DJSH_SANITIZE=ON`, any AddressSanitizer, LeakSanitizer or
  UBSan report fails the test.
- **File descriptors:** `ls /proc/self/fd` run from `jsh`, directly, in a
  pipeline and with redirections, must show only 0, 1, 2 (and `ls`'s own fd).
  `ls /proc/$$/fd` after 100 pipelines must show that the shell itself holds
  only 0, 1 and 2.

## Limitations

These are left out on purpose to keep the code small: `&&` and `||`, `2>` and
`2>&1`, subshells and `$(...)`, here-documents, shell variables that are not
environment variables (use `export`), word splitting of `$VAR`, line editing and
history. Syntax errors are found one pipeline at a time, so in `echo a; ls |`
the `echo` still runs.
