// main.cpp - entry point.
//
//   jsh               interactive shell (or reads a script from stdin if it isn't a terminal)
//   jsh -c 'command'  run one command line and exit
#include <cstring>
#include <iostream>

#include "shell.hpp"

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "-c") == 0) {
        jsh::Shell shell(/*allow_interactive=*/false);
        shell.run_line(argv[2]);
        return shell.exit_status();
    }
    if (argc != 1) {
        std::cerr << "usage: jsh [-c command]\n";
        return 2;
    }
    jsh::Shell shell;
    return shell.run_repl();
}
