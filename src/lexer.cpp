// lexer.cpp - see lexer.hpp for the overview.
#include "lexer.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace jsh {

namespace {

std::string env_or_empty(const std::string& name) {
    const char* value = std::getenv(name.c_str());
    return value ? value : "";
}

bool is_name_start(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool is_name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

}  // namespace

std::vector<Token> Lexer::next_pipeline(const ExpansionContext& ctx) {
    std::vector<Token> tokens;
    std::string word;
    bool in_word = false;   // true once we've seen any part of a word, so "" still makes an (empty) word
    bool may_glob = false;

    auto flush_word = [&] {
        if (in_word) tokens.push_back({TokenType::Word, word, may_glob});
        word.clear();
        in_word = false;
        may_glob = false;
    };
    auto emit = [&](TokenType type, const char* text) {
        flush_word();
        tokens.push_back({type, text});
        pos_ += std::strlen(text);
    };

    while (pos_ < line_.size()) {
        const char c = line_[pos_];
        const char next = pos_ + 1 < line_.size() ? line_[pos_ + 1] : '\0';

        switch (c) {
        case ' ': case '\t': case '\r': case '\n':
            flush_word();
            ++pos_;
            continue;
        case '|': emit(TokenType::Pipe, "|"); continue;
        case '<': emit(TokenType::RedirectIn, "<"); continue;
        case '>':
            if (next == '>') emit(TokenType::RedirectAppend, ">>");
            else emit(TokenType::RedirectOut, ">");
            continue;
        // ';' and '&' end a pipeline: hand it back so it can run before we expand the rest.
        case ';': emit(TokenType::Semicolon, ";"); return tokens;
        case '&': emit(TokenType::Background, "&"); return tokens;
        case '#':
            if (!in_word) {  // a comment runs to the end of the line
                pos_ = line_.size();
                continue;
            }
            break;
        case '\\':  // backslash makes the next character literal
            in_word = true;
            if (next != '\0') word += next;
            pos_ += 2;
            continue;
        case '\'': in_word = true; read_single_quoted(word); continue;
        case '"': in_word = true; read_double_quoted(word, ctx); continue;
        case '$': in_word = true; expand_dollar(word, ctx); continue;
        case '~':  // ~ or ~/path at the start of a word means $HOME
            if (!in_word && (next == '\0' || next == '/' || std::isspace(static_cast<unsigned char>(next)))) {
                const char* home = std::getenv("HOME");
                word += home ? home : "~";
                in_word = true;
                ++pos_;
                continue;
            }
            break;
        case '*': case '?': case '[':
            may_glob = true;  // only unquoted wildcards get here
            break;
        default:
            break;
        }
        in_word = true;
        word += c;
        ++pos_;
    }
    flush_word();
    return tokens;
}

// 'text' : everything up to the next single quote is literal.
void Lexer::read_single_quoted(std::string& word) {
    const size_t close = line_.find('\'', pos_ + 1);
    if (close == std::string::npos) throw SyntaxError("unterminated single quote");
    word.append(line_, pos_ + 1, close - pos_ - 1);
    pos_ = close + 1;
}

// "text" : literal except for $expansions and the escapes \" \\ \$.
void Lexer::read_double_quoted(std::string& word, const ExpansionContext& ctx) {
    ++pos_;  // opening quote
    while (true) {
        if (pos_ >= line_.size()) throw SyntaxError("unterminated double quote");
        const char c = line_[pos_];
        if (c == '"') {
            ++pos_;
            return;
        }
        if (c == '\\' && pos_ + 1 < line_.size() && std::strchr("\"\\$", line_[pos_ + 1])) {
            word += line_[pos_ + 1];
            pos_ += 2;
            continue;
        }
        if (c == '$') {
            expand_dollar(word, ctx);
            continue;
        }
        word += c;
        ++pos_;
    }
}

// Expands $?, $$, $!, $NAME and ${NAME}. pos_ points at the '$'.
void Lexer::expand_dollar(std::string& word, const ExpansionContext& ctx) {
    const size_t start = pos_ + 1;
    if (start >= line_.size()) {  // a lone '$' at the end is just a dollar sign
        word += '$';
        pos_ = start;
        return;
    }
    const char c = line_[start];
    if (c == '?' || c == '$' || c == '!') {
        const long value = c == '?' ? ctx.last_status : c == '$' ? ctx.shell_pid : ctx.last_bg_pid;
        word += std::to_string(value);
        pos_ = start + 1;
    } else if (c == '{') {
        const size_t close = line_.find('}', start);
        if (close == std::string::npos) throw SyntaxError("missing '}' in ${...}");
        word += env_or_empty(line_.substr(start + 1, close - start - 1));
        pos_ = close + 1;
    } else if (is_name_start(c)) {
        size_t end = start;
        while (end < line_.size() && is_name_char(line_[end])) ++end;
        word += env_or_empty(line_.substr(start, end - start));
        pos_ = end;
    } else {  // "$5" or "$ " etc: not a variable, keep the '$'
        word += '$';
        pos_ = start;
    }
}

}  // namespace jsh
