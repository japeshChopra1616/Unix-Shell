// lexer.hpp - turns a line of input into tokens.
//
// The lexer does quote removal and variable expansion at the same time it
// splits words, the same way a real shell does:
//
//   echo "hi $USER" 'no $expansion' a\ b   ->   [echo] [hi japesh] [no $expansion] [a b]
//
// It hands out one pipeline at a time (stopping after ';' or '&') so that
// "$?" in `false; echo $?` sees the status of `false`, not the status from
// before the line started.
#pragma once

#include <stdexcept>
#include <string>
#include <sys/types.h>
#include <vector>

namespace jsh {

enum class TokenType {
    Word,            // a command name, argument or file name
    Pipe,            // |
    RedirectIn,      // <
    RedirectOut,     // >
    RedirectAppend,  // >>
    Background,      // &
    Semicolon,       // ;
};

struct Token {
    TokenType type;
    std::string text;       // the final word (quotes removed, $vars expanded) or the operator itself
    bool may_glob = false;  // word contains an unquoted *, ? or [ and should be glob-expanded
};

// Everything the lexer needs to expand the special variables.
struct ExpansionContext {
    int last_status = 0;  // $?
    pid_t shell_pid = 0;  // $$
    pid_t last_bg_pid = 0;  // $!
};

// Thrown for malformed input such as an unterminated quote or `ls |`.
struct SyntaxError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Lexer {
public:
    explicit Lexer(std::string line) : line_(std::move(line)) {}

    bool done() const { return pos_ >= line_.size(); }

    // Tokens of the next pipeline, ending with its ';' or '&' if it has one.
    // May return an empty vector (blank line, comment).
    std::vector<Token> next_pipeline(const ExpansionContext& ctx);

private:
    void read_single_quoted(std::string& word);
    void read_double_quoted(std::string& word, const ExpansionContext& ctx);
    void expand_dollar(std::string& word, const ExpansionContext& ctx);

    std::string line_;
    size_t pos_ = 0;
};

}  // namespace jsh
