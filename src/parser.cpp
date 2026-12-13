// parser.cpp - see parser.hpp for the grammar.
#include "parser.hpp"

#include <glob.h>

namespace jsh {

namespace {

// Appends a word to argv, expanding wildcards like *.txt into matching file names.
// If nothing matches, the pattern is kept as-is (GLOB_NOCHECK), which is what bash does.
void add_word(const Token& token, std::vector<std::string>& argv) {
    if (!token.may_glob) {
        argv.push_back(token.text);
        return;
    }
    glob_t matches{};
    if (glob(token.text.c_str(), GLOB_NOCHECK, nullptr, &matches) == 0) {
        for (size_t i = 0; i < matches.gl_pathc; ++i) argv.emplace_back(matches.gl_pathv[i]);
    } else {
        argv.push_back(token.text);
    }
    globfree(&matches);  // glob() allocates; forgetting this would be a leak ASan catches
}

bool is_redirect(TokenType type) {
    return type == TokenType::RedirectIn || type == TokenType::RedirectOut ||
           type == TokenType::RedirectAppend;
}

}  // namespace

std::optional<Pipeline> parse_pipeline(const std::vector<Token>& tokens) {
    if (tokens.empty()) return std::nullopt;

    Pipeline pipeline;
    Command command;

    // Called at '|' and at the end: the command we just read must not be empty.
    auto end_command = [&](const std::string& next_token) {
        if (command.argv.empty())
            throw SyntaxError("syntax error near unexpected token '" + next_token + "'");
        pipeline.commands.push_back(std::move(command));
        command = Command{};
    };

    std::string end_token = "newline";  // what to blame if the line ends too early
    for (size_t i = 0; i < tokens.size(); ++i) {
        const Token& token = tokens[i];

        if (token.type == TokenType::Word) {
            add_word(token, command.argv);
        } else if (token.type == TokenType::Pipe) {
            end_command("|");
        } else if (is_redirect(token.type)) {
            // A redirect operator must be followed by a file name.
            if (i + 1 >= tokens.size() || tokens[i + 1].type != TokenType::Word)
                throw SyntaxError("syntax error near unexpected token '" +
                                  (i + 1 < tokens.size() ? tokens[i + 1].text : "newline") + "'");
            const std::string& target = tokens[++i].text;
            if (token.type == TokenType::RedirectIn) {
                command.input_file = target;
            } else {
                command.output_file = target;
                command.append = token.type == TokenType::RedirectAppend;
            }
            pipeline.text += token.text + " " + target + " ";
            continue;
        } else {  // ';' or '&': the lexer guarantees this is the last token
            pipeline.background = token.type == TokenType::Background;
            end_token = token.text;
            continue;
        }
        pipeline.text += token.text + " ";
    }
    end_command(end_token);

    if (!pipeline.text.empty()) pipeline.text.pop_back();  // trailing space
    return pipeline;
}

}  // namespace jsh
