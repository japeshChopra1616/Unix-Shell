// parser.hpp - builds a Pipeline out of the lexer's tokens.
//
// Grammar (one pipeline at a time; the lexer already split on ';' and '&'):
//
//   pipeline := command ( '|' command )* [ ';' | '&' ]
//   command  := ( WORD | redirect )+
//   redirect := ( '<' | '>' | '>>' ) WORD
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "lexer.hpp"

namespace jsh {

// One program in a pipeline, e.g. `sort -r < in.txt`.
struct Command {
    std::vector<std::string> argv;  // argv[0] is the program (or builtin) name
    std::string input_file;         // from '<'  (empty = inherit stdin)
    std::string output_file;        // from '>' or '>>' (empty = inherit stdout)
    bool append = false;            // true for '>>'
};

// `cmd1 | cmd2 | ... [&]`
struct Pipeline {
    std::vector<Command> commands;
    bool background = false;  // ended with '&'
    std::string text;         // human-readable form, shown by `jobs`
};

// Returns std::nullopt for an empty token list (blank line or comment).
// Throws SyntaxError for things like `| ls`, `ls |` or `echo >`.
std::optional<Pipeline> parse_pipeline(const std::vector<Token>& tokens);

}  // namespace jsh
