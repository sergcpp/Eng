#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace glslx {

enum class ePPTokType : uint8_t {
    Eof,        // stream exhausted
    EndOfLine,  // a line terminator
    Whitespace, // ' ', '\t', '\v', '\f'
    Comment,    // //... or /*...*/
    Identifier,
    Number, // pp-number, exact spelling kept
    String, // "...", a single token, so macros never expand inside it
    Punct,  // everything else, including '#' and '##'
    EmptyArg // never produced by the lexer; expansion placeholder for an empty macro argument
};

struct pp_token_t {
    ePPTokType type = ePPTokType::Eof;
    std::string_view text;
    uint32_t disable = 0; // disable-chain node, 0 = empty
    int line = 0;         // physical line of the token start

    [[nodiscard]] bool is(const ePPTokType t) const { return type == t; }
    bool is_punct(const char *p) const { return type == ePPTokType::Punct && text == p; }
    [[nodiscard]] bool is_trivia() const { return type == ePPTokType::Whitespace || type == ePPTokType::Comment; }
};

// Phase-1 line splicing ('\' + newline). out_removed_at_eol[i] counts spliced newlines folded
// into logical line i; the size is (real newline count + 1), for the final unterminated line.
void SpliceLines(std::string_view raw, std::string &out, std::vector<int> &out_removed_at_eol);

// Scans pre-spliced text into pp-tokens. Trivia are tokens, so output can be re-emitted verbatim.
class PPLexer {
    std::string_view text_;
    size_t pos_ = 0;
    int line_ = 1; // 1-based logical line of the current position
    bool unterminated_ = false;

public:
    explicit PPLexer(std::string_view spliced_text);

    [[nodiscard]] pp_token_t Next();
    [[nodiscard]] int line() const { return line_; }
    [[nodiscard]] bool exhausted() const { return pos_ >= text_.size(); }
    [[nodiscard]] bool unterminated() const { return unterminated_; }
};
} // namespace glslx
